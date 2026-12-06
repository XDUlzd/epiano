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
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp

/* ===== 音游设置页：选曲目 + 选声音来源 ===== */
@Composable
fun GameSetup(onStart: (Int, String) -> Unit) {
    /* 顺序与树莓派 g_songs[] 一致：0=花之舞 1=卡农 2=致爱丽丝 3=克罗地亚狂想曲 */
    val songs = listOf("花之舞", "卡农", "致爱丽丝", "克罗地亚狂想曲")
    var selSong by remember { mutableIntStateOf(1) }        /* 默认卡农(index 1) */
    var soundSource by remember { mutableStateOf("local") } /* local / remote */
    val connected = PlayerState.serverUrl.isNotBlank()      /* 音游可离线，remote 需连接 */

    Column(modifier = Modifier
        .fillMaxSize()
        .background(Color(0xFF121316))
        .padding(24.dp),
        verticalArrangement = Arrangement.spacedBy(18.dp)) {

        Text("音游模式", style = MaterialTheme.typography.headlineSmall,
             fontWeight = FontWeight.Bold, color = Color(0xFFeaecef))

        /* 曲目选择 */
        Text("选择曲目", color = Color(0xFF9aa0a8), fontSize = 13.sp)
        Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
            songs.forEachIndexed { idx, name ->
                val selected = selSong == idx
                Row(modifier = Modifier
                    .fillMaxWidth()
                    .background(if (selected) Color(0x2331c27c) else Color(0xFF1e2026),
                                RoundedCornerShape(12.dp))
                    .clickable { selSong = idx }
                    .padding(14.dp),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(12.dp)) {
                    Box(modifier = Modifier
                        .size(14.dp)
                        .background(if (selected) Color(0xFF31c27c) else Color(0xFF5f6570),
                                    CircleShape))
                    Text(name, color = if (selected) Color(0xFF31c27c) else Color(0xFFeaecef),
                         fontWeight = if (selected) FontWeight.Bold else FontWeight.Normal)
                }
            }
        }

        /* 声音来源 */
        Text("声音来源", color = Color(0xFF9aa0a8), fontSize = 13.sp)
        Row(horizontalArrangement = Arrangement.spacedBy(10.dp)) {
            val srcOpts = listOf("local" to "手机本地发声", "remote" to "树莓派音箱发声")
            srcOpts.forEach { (key, label) ->
                val remoteOff = key == "remote" && !connected
                val selected = soundSource == key
                Box(modifier = Modifier
                    .weight(1f)
                    .background(if (selected) Color(0x2331c27c) else Color(0xFF1e2026),
                                RoundedCornerShape(12.dp))
                    .clickable(enabled = !remoteOff) { soundSource = key }
                    .padding(12.dp),
                    contentAlignment = Alignment.Center) {
                    Text(label,
                         color = when {
                             remoteOff -> Color(0xFF4a4f58)
                             selected -> Color(0xFF31c27c)
                             else -> Color(0xFF9aa0a8)
                         },
                         fontSize = 13.sp,
                         fontWeight = if (selected) FontWeight.Bold else FontWeight.Normal)
                }
            }
        }
        if (!connected) {
            Text("未连接树莓派：音游可离线游玩（内置谱面 + 手机发声），连接后可选树莓派音箱",
                 fontSize = 11.sp, color = Color(0xFF5f6570))
        }

        Spacer(Modifier.weight(1f))

        Button(onClick = { onStart(selSong, soundSource) },
            colors = ButtonDefaults.buttonColors(containerColor = Color(0xFF31c27c)),
            modifier = Modifier.fillMaxWidth().height(50.dp)) {
            Text("开始游戏", fontSize = 15.sp, fontWeight = FontWeight.Bold)
        }
        Text("提示：音游常驻 App，无需连接树莓派即可游玩；声音选树莓派音箱时需已连接",
             fontSize = 11.sp, color = Color(0xFF5f6570))
    }
}
