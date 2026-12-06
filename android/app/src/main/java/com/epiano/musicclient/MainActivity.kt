package com.epiano.musicclient

import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.NavigationBar
import androidx.compose.material3.NavigationBarItem
import androidx.compose.material3.Icon
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.withContext

/* ===== 深色主题色板（主流音乐 App 风格） ===== */
object AppColors {
    val Bg = Color(0xFF121316)
    val Card = Color(0xFF1e2026)
    val Text = Color(0xFFeaecef)
    val Sub = Color(0xFF9aa0a8)
    val Dim = Color(0xFF5f6570)
    val Green = Color(0xFF31c27c)
    val GreenDim = Color(0x2331c27c)
    val Line = Color(0x1Affffff)
}

class MainActivity : ComponentActivity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        enableEdgeToEdge()
        PlayerState.init(applicationContext)
        setContent {
            MaterialTheme(colorScheme = MaterialTheme.colorScheme.copy(
                background = AppColors.Bg, surface = AppColors.Card,
                onBackground = AppColors.Text, onSurface = AppColors.Text,
                primary = AppColors.Green, onPrimary = Color.White)) {
                AppRoot()
            }
        }
    }
}

@Composable
fun AppRoot() {
    val ctx = LocalContext.current
    var phase by remember { mutableStateOf("splash") }   /* splash / main */
    var splashStatus by remember { mutableStateOf("正在寻找树莓派…") }
    var tab by remember { mutableIntStateOf(0) }         /* 0=歌曲 1=设置 */
    var gsStarted by remember { mutableStateOf(false) }  /* 音游进行中（隐藏底部导航） */

    /* ===== 启动流程：启动屏保底 2 秒；记住的地址 → 自动发现 → 设置页 ===== */
    LaunchedEffect(Unit) {
        val t0 = System.currentTimeMillis()
        suspend fun padMinDuration() {
            val used = System.currentTimeMillis() - t0
            if (used < 2000) delay(2000 - used)
        }
        if (PlayerState.serverUrl.isNotBlank()) {
            splashStatus = "正在连接上次的地址…"
            if (PlayerState.fetchList() == null) { padMinDuration(); phase = "main"; return@LaunchedEffect }
        }
        splashStatus = "正在自动发现树莓派…"
        val found = withContext(Dispatchers.IO) { discoverServer(ctx) }
        if (found != null) {
            PlayerState.serverUrl = found
            PlayerState.saveServer(ctx, found)
            splashStatus = "已连接，正在加载歌单…"
            if (PlayerState.fetchList() == null) { padMinDuration(); phase = "main"; return@LaunchedEffect }
        }
        splashStatus = "未发现树莓派，请手动配置地址"
        padMinDuration()
        phase = "main"
        tab = 1   /* 直接落到设置页，引导用户填写地址 */
    }

    Box(modifier = Modifier.fillMaxSize()) {
        when (phase) {
            "splash" -> Splash(splashStatus)
            else -> {
                val inGame = tab == 2 && gsStarted
                Box(modifier = Modifier.fillMaxSize()
                    .padding(bottom = if (inGame) 0.dp else 64.dp)) {
                    when (tab) {
                        2 -> {
                            var gsSong by remember { mutableIntStateOf(1) }
                            var gsSound by remember { mutableStateOf("local") }
                            if (gsStarted) {
                                GameScreen(scoreIndex = gsSong, soundSource = gsSound,
                                           onExit = { gsStarted = false; tab = 0 })
                            } else {
                                GameSetup(onStart = { idx, src ->
                                    gsSong = idx; gsSound = src; gsStarted = true
                                })
                            }
                        }
                        0 -> {
                            var playerOpen by remember { mutableStateOf(false) }
                            Column(modifier = Modifier.fillMaxSize()) {
                                Box(modifier = Modifier.weight(1f)) {
                                    ListScreen(onOpenPlayer = { playerOpen = true },
                                               onOpenSetup = { tab = 1 })

                                    /* 底部迷你播放条 */
                                    val cur = PlayerState.songs.getOrNull(PlayerState.currentIndex)
                                    if (cur != null) {
                                        Row(modifier = Modifier
                                            .align(androidx.compose.ui.Alignment.BottomCenter)
                                            .fillMaxWidth()
                                            .padding(10.dp)
                                            .background(androidx.compose.ui.graphics.Brush.horizontalGradient(
                                                listOf(Color(0xEE1e2026), Color(0xEE23252d))),
                                                androidx.compose.foundation.shape.RoundedCornerShape(16.dp))
                                            .clickable { playerOpen = true }
                                            .padding(10.dp),
                                            verticalAlignment = androidx.compose.ui.Alignment.CenterVertically,
                                            horizontalArrangement = androidx.compose.foundation.layout.Arrangement.spacedBy(12.dp)) {
                                            Box(modifier = Modifier
                                                .background(brush = artBrush(cur.title),
                                                            shape = androidx.compose.foundation.shape.RoundedCornerShape(8.dp))
                                                .padding(10.dp)) {
                                                Text("♪", color = Color.White, fontSize = 16.sp)
                                            }
                                            Column(modifier = Modifier.weight(1f)) {
                                                Text(cur.title, color = AppColors.Text,
                                                     fontWeight = androidx.compose.ui.text.font.FontWeight.SemiBold, maxLines = 1)
                                                Text(cur.artist, color = AppColors.Sub, maxLines = 1,
                                                     style = MaterialTheme.typography.bodySmall)
                                            }
                                            Text(if (PlayerState.playing) "❚❚" else "▶",
                                                 color = AppColors.Text, fontSize = 18.sp,
                                                 modifier = Modifier
                                                     .clickable { PlayerState.togglePause() }
                                                     .padding(6.dp))
                                            Text("⏭", color = AppColors.Sub, fontSize = 16.sp,
                                                 modifier = Modifier
                                                     .clickable { PlayerState.next() }
                                                     .padding(6.dp))
                                        }
                                    }
                                }

                                /* 全屏播放页（覆盖歌单区，保留底部导航） */
                                if (playerOpen && PlayerState.currentIndex >= 0) {
                                    PlayerScreen(onClose = { playerOpen = false })
                                }
                            }
                        }
                        else -> SettingsTab()
                    }
                }

                if (!inGame) {
                    NavigationBar(containerColor = Color(0xFF17181d),
                                  contentColor = AppColors.Text,
                                  modifier = Modifier.align(androidx.compose.ui.Alignment.BottomCenter)) {
                    NavigationBarItem(selected = tab == 0, onClick = { tab = 0 },
                        icon = { Icon(painter = androidx.compose.ui.res.painterResource(
                            android.R.drawable.ic_btn_speak_now), contentDescription = null) },
                        label = { Text("歌曲") })
                    NavigationBarItem(selected = tab == 1, onClick = { tab = 2 },
                        icon = { Icon(painter = androidx.compose.ui.res.painterResource(
                            android.R.drawable.ic_menu_manage), contentDescription = null) },
                        label = { Text("音游") })
                    NavigationBarItem(selected = tab == 2, onClick = { tab = 1 },
                        icon = { Icon(painter = androidx.compose.ui.res.painterResource(
                            android.R.drawable.ic_menu_preferences), contentDescription = null) },
                        label = { Text("设置") })
                    }
                }
            }
        }
    }
}
