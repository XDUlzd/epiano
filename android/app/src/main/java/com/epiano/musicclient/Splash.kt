package com.epiano.musicclient

import androidx.compose.animation.core.RepeatMode
import androidx.compose.animation.core.animateFloat
import androidx.compose.animation.core.infiniteRepeatable
import androidx.compose.animation.core.rememberInfiniteTransition
import androidx.compose.animation.core.tween
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.offset
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.scale
import androidx.compose.ui.draw.shadow
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp

/* ===== 启动屏：呼吸 Logo + 三圆点加载 + 状态文字 ===== */
@Composable
fun Splash(status: String) {
    val inf = rememberInfiniteTransition(label = "splash")
    val logoScale by inf.animateFloat(
        0.92f, 1.08f,
        infiniteRepeatable(tween(900), RepeatMode.Reverse), label = "logo")
    /* 三圆点错相跳动 */
    val d0 by inf.animateFloat(0f, -10f,
        infiniteRepeatable(tween(450), RepeatMode.Reverse), label = "d0")
    val d1 by inf.animateFloat(0f, -10f,
        infiniteRepeatable(tween(450, delayMillis = 150), RepeatMode.Reverse), label = "d1")
    val d2 by inf.animateFloat(0f, -10f,
        infiniteRepeatable(tween(450, delayMillis = 300), RepeatMode.Reverse), label = "d2")

    Column(modifier = Modifier
        .fillMaxSize()
        .background(Brush.verticalGradient(listOf(
            Color(0xFF101116), Color(0xFF14161c), Color(0xFF191b22)))),
        horizontalAlignment = Alignment.CenterHorizontally) {

        Spacer(Modifier.weight(1f))

        /* 品牌 Logo：绿色渐变圆 + 音符，呼吸缩放 */
        Box(modifier = Modifier
            .size(96.dp)
            .scale(logoScale)
            .background(Brush.linearGradient(listOf(Color(0xFF35cf82), Color(0xFF1fa465))),
                        CircleShape)
            .shadow(12.dp, CircleShape),
            contentAlignment = Alignment.Center) {
            Text("♪", color = Color.White, fontSize = 40.sp, fontWeight = FontWeight.Bold)
        }
        Spacer(Modifier.height(16.dp))
        Text("ePiano 音乐客户端", fontSize = 20.sp, fontWeight = FontWeight.Bold,
             color = Color(0xFFeaecef))
        Spacer(Modifier.height(26.dp))

        /* 三圆点加载 */
        Row(horizontalArrangement = Arrangement.spacedBy(10.dp),
            verticalAlignment = Alignment.CenterVertically) {
            Box(Modifier.size(10.dp).offset(y = d0.dp).background(
                Color(0xFF31c27c), CircleShape))
            Box(Modifier.size(10.dp).offset(y = d1.dp).background(
                Color(0xFF31c27c), CircleShape))
            Box(Modifier.size(10.dp).offset(y = d2.dp).background(
                Color(0xFF31c27c), CircleShape))
        }

        Spacer(Modifier.height(22.dp))
        Text(status, fontSize = 13.sp, color = Color(0xFF9aa0a8))

        Spacer(Modifier.weight(1f))
        Text("ePiano · 树莓派音乐服务", fontSize = 10.sp, color = Color(0xFF5f6570),
             letterSpacing = 2.sp)
        Spacer(Modifier.height(22.dp))
    }
}
