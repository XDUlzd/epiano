package com.epiano.musicclient

import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Slider
import androidx.compose.material3.SliderDefaults
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import kotlinx.coroutines.delay
import kotlin.math.roundToInt

fun fmtTime(sec: Long): String {
    val s = if (sec < 0) 0 else sec.toInt()
    return "${s / 60}:${(s % 60).toString().padStart(2, '0')}"
}

/* 按歌名生成固定渐变（同款歌名颜色恒定） */
fun artBrush(title: String): Brush {
    var h = 5381
    for (ch in title) h = ((h * 33) xor ch.code) and 0x7FFFFFFF
    val h1 = (h % 360).toFloat(); val h2 = ((h / 97) % 360).toFloat()
    val c1 = android.graphics.Color.HSVToColor(floatArrayOf(h1, 0.52f, 0.40f))
    val c2 = android.graphics.Color.HSVToColor(floatArrayOf(h2, 0.58f, 0.26f))
    return Brush.linearGradient(listOf(Color(c1), Color(c2)))
}

@Composable
fun PlayerScreen(onClose: () -> Unit) {
    val song = PlayerState.songs.getOrNull(PlayerState.currentIndex)
    var pos by remember { mutableStateOf(0L) }
    var dragging by remember { mutableStateOf(false) }
    var dragPos by remember { mutableStateOf(0f) }
    val context = LocalContext.current

    /* 进度轮询：每 500ms 刷新（拖动时不刷新） */
    LaunchedEffect(PlayerState.currentIndex) {
        while (true) {
            val p = PlayerState.player
            if (p != null && !dragging) pos = p.currentPosition
            delay(500)
        }
    }

    val dur = PlayerState.player?.duration?.takeIf { it > 0 } ?: 0L
    val shownPos = if (dragging) (dragPos * dur).roundToInt().toLong() else pos

    Column(modifier = Modifier
        .fillMaxSize()
        .background(Color(0xFF121317))
        .padding(24.dp),
        horizontalAlignment = Alignment.CenterHorizontally,
        verticalArrangement = Arrangement.spacedBy(14.dp)) {

        Row(modifier = Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically) {
            Text("▾", color = Color(0xFF9aa0a6),
                 modifier = Modifier.clickable { onClose() }.padding(6.dp))
            Spacer(Modifier.weight(1f))
            Text(PlayerState.mode.label, style = MaterialTheme.typography.bodySmall,
                 color = Color(0xFF31c27c))
            Spacer(Modifier.weight(1f))
            Spacer(Modifier.width(24.dp))
        }

        Spacer(Modifier.weight(1f))

        /* 大封面：按歌名生成的渐变 */
        Box(modifier = Modifier
            .height(240.dp)
            .fillMaxWidth()
            .background(brush = artBrush(song?.title ?: ""), shape = RoundedCornerShape(20.dp)),
            contentAlignment = Alignment.Center) {
            Text("♪", color = Color.White.copy(alpha = 0.9f), fontSize = 52.sp)
        }

        Spacer(Modifier.weight(1f))

        Text(song?.title ?: "未播放", style = MaterialTheme.typography.titleLarge,
             fontWeight = FontWeight.Bold, color = Color(0xFFe6e8ec), maxLines = 1)
        Text(song?.artist ?: "—", style = MaterialTheme.typography.bodyMedium,
             color = Color(0xFF9aa0a6), maxLines = 1)

        /* 进度条 */
        Slider(
            value = if (dur > 0) (shownPos.toFloat() / dur) else 0f,
            onValueChange = { dragging = true; dragPos = it },
            onValueChangeFinished = {
                PlayerState.player?.seekTo((dragPos * dur).roundToInt().toLong())
                dragging = false
            },
            colors = SliderDefaults.colors(
                thumbColor = Color.White,
                activeTrackColor = Color(0xFF31c27c),
                inactiveTrackColor = Color(0x22ffffff)),
            modifier = Modifier.fillMaxWidth()
        )
        Row(modifier = Modifier.fillMaxWidth()) {
            Text(fmtTime(shownPos / 1000), color = Color(0xFF9aa0a6),
                 style = MaterialTheme.typography.labelSmall)
            Spacer(Modifier.weight(1f))
            Text(fmtTime(dur / 1000), color = Color(0xFF9aa0a6),
                 style = MaterialTheme.typography.labelSmall)
        }

        /* 控制区：模式 / 上一首 / 播放暂停 / 下一首 / 停止 */
        Row(modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.Center,
            verticalAlignment = Alignment.CenterVertically) {
            Text(PlayerState.mode.label, color = Color(0xFF9aa0a6),
                 style = MaterialTheme.typography.bodySmall,
                 modifier = Modifier
                     .clickable {
                         val vs = PlayMode.entries
                         PlayerState.mode =
                             vs[(vs.indexOf(PlayerState.mode) + 1) % vs.size]
                     }
                     .padding(8.dp))
            Spacer(Modifier.width(18.dp))
            Text("⏮", color = Color(0xFFe6e8ec), fontSize = 26.sp,
                 modifier = Modifier.clickable { PlayerState.prev() }.padding(8.dp))
            Spacer(Modifier.width(18.dp))
            Box(modifier = Modifier
                .height(64.dp).width(64.dp)
                .background(Color(0xFF31c27c), CircleShape)
                .clickable { PlayerState.togglePause() },
                contentAlignment = Alignment.Center) {
                Text(if (PlayerState.playing) "❚❚" else "▶",
                     color = Color.White, fontSize = 22.sp)
            }
            Spacer(Modifier.width(18.dp))
            Text("⏭", color = Color(0xFFe6e8ec), fontSize = 26.sp,
                 modifier = Modifier.clickable { PlayerState.next() }.padding(8.dp))
            Spacer(Modifier.width(18.dp))
            Text("⏹", color = Color(0xFF9aa0a6), fontSize = 22.sp,
                 modifier = Modifier.clickable { PlayerState.stop() }.padding(8.dp))
        }
        Spacer(Modifier.height(10.dp))
    }
}
