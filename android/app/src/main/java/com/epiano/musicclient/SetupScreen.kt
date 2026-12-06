package com.epiano.musicclient

import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import kotlinx.coroutines.launch

/* ===== 手动地址页：自动发现超时后的兜底入口 ===== */
@Composable
fun SetupScreen(onConnected: () -> Unit) {
    val ctx = LocalContext.current
    val scope = rememberCoroutineScope()
    var url by remember { mutableStateOf(PlayerState.serverUrl) }
    var busy by remember { mutableStateOf(false) }
    var err by remember { mutableStateOf("") }

    Column(modifier = Modifier
        .fillMaxSize()
        .background(Brush.verticalGradient(listOf(
            Color(0xFFdcebf0), Color(0xFFf0ead9), Color(0xFFf6e6d4))))
        .padding(28.dp),
        horizontalAlignment = Alignment.CenterHorizontally) {

        Spacer(Modifier.weight(0.9f))

        Text("未自动找到树莓派", fontSize = 18.sp, fontWeight = FontWeight.Bold,
             color = Color(0xFF262b31))
        Spacer(Modifier.height(8.dp))
        Text("请输入服务器地址进行连接（手机需与树莓派处于同一网络）",
             fontSize = 12.sp, color = Color(0xFF5e6672), textAlign = androidx.compose.ui.text.style.TextAlign.Center)

        Spacer(Modifier.height(26.dp))

        OutlinedTextField(
            value = url,
            onValueChange = { url = it.trim() },
            label = { Text("服务器地址") },
            placeholder = { Text("http://192.168.x.x:8080") },
            singleLine = true,
            keyboardOptions = KeyboardOptions(keyboardType = androidx.compose.ui.text.input.KeyboardType.Uri),
            modifier = Modifier.fillMaxWidth()
        )
        Spacer(Modifier.height(14.dp))

        Button(
            onClick = {
                if (url.isBlank()) { err = "地址不能为空"; return@Button }
                busy = true; err = ""
                scope.launch {
                    PlayerState.serverUrl = url.trim().trimEnd('/')
                    val e = PlayerState.fetchList()
                    busy = false
                    if (e == null) {
                        PlayerState.saveServer(ctx, PlayerState.serverUrl)
                        onConnected()
                    } else err = "连接失败：$e"
                }
            },
            enabled = !busy,
            colors = ButtonDefaults.buttonColors(containerColor = Color(0xFF1fa465)),
            modifier = Modifier.fillMaxWidth().height(48.dp)
        ) {
            if (busy) CircularProgressIndicator(color = Color.White, modifier = Modifier.height(22.dp).width(22.dp))
            else Text("连接服务器", fontSize = 14.sp, fontWeight = FontWeight.SemiBold)
        }

        if (err.isNotEmpty()) {
            Spacer(Modifier.height(10.dp))
            Text(err, fontSize = 12.sp, color = Color(0xFFb3261e))
        }

        Spacer(Modifier.weight(1.2f))
        Text("格式示例：http://192.168.43.1:8080", fontSize = 11.sp,
             color = Color(0xFF9aa0a6))
    }
}
