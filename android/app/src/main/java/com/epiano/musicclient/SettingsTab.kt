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
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.json.JSONObject
import java.net.HttpURLConnection
import java.net.URL

/* ===== 设置页：服务器地址配置 + 关于 ===== */

/* 服务端的布尔字段用数字 1/0 表示（"ok":1、"bt":1），而 org.json 的 optBoolean
 * 只认布尔值或字符串 "true"/"false"，遇到数字一律返回默认 false——
 * 曾经导致请求明明成功（树莓派状态已变）却显示"未响应"。这里自己兼容三种形式 */
private fun JSONObject.flag(name: String): Boolean {
    return when (val v = opt(name)) {
        is Boolean -> v
        is Int -> v != 0
        is String -> v.equals("true", ignoreCase = true) || v == "1"
        else -> false
    }
}

@Composable
fun SettingsTab() {
    val ctx = LocalContext.current
    val scope = rememberCoroutineScope()
    var url by remember { mutableStateOf(PlayerState.serverUrl) }
    var busy by remember { mutableStateOf(false) }
    var err by remember { mutableStateOf("") }

    /* 树莓派音频输出（音箱 USB / 蓝牙耳机）状态与切换 */
    var curOut by remember { mutableStateOf("usb") }
    var btName by remember { mutableStateOf("") }
    var btUp by remember { mutableStateOf(false) }
    var outErr by remember { mutableStateOf("") }

    /* 走手机热点时链路抖动大（手机忙/省电停顿），超时要放宽：连接 5s、读 8s */
    suspend fun refreshAudioOut(silent: Boolean) {
        try {
            val raw = withContext(Dispatchers.IO) {
                val c = URL("${PlayerState.serverUrl}/api/audio-out")
                    .openConnection() as HttpURLConnection
                c.connectTimeout = 5000
                c.readTimeout = 8000
                val b = c.inputStream.bufferedReader().readText()
                c.disconnect()
                b
            }
            val o = JSONObject(raw)
            if (o.flag("ok")) {
                curOut = o.optString("out", "usb")
                btUp = o.flag("bt")
                btName = o.optString("name", "")
                outErr = ""
            } else if (!silent) outErr = o.optString("err", "查询失败")
        } catch (e: Exception) {
            /* 周期轮询失败不报错：保留上次状态，下一次轮询会自动跟上 */
            if (!silent) outErr = "查询失败：${e.message}"
        }
    }
    suspend fun switchAudioOut(dev: String) {
        try {
            val raw = withContext(Dispatchers.IO) {
                var lastErr: Exception? = null
                repeat(2) {          /* 切换是幂等操作：偶发超时后重试一次 */
                    try {
                        val c = URL("${PlayerState.serverUrl}/api/audio-out?dev=$dev")
                            .openConnection() as HttpURLConnection
                        c.connectTimeout = 5000
                        c.readTimeout = 8000
                        val b = c.inputStream.bufferedReader().readText()
                        c.disconnect()
                        return@withContext b
                    } catch (e: Exception) { lastErr = e; delay(500) }
                }
                throw lastErr!!
            }
            val o = JSONObject(raw)
            if (o.flag("ok")) refreshAudioOut(true)
            else outErr = o.optString("err", "切换失败")
        } catch (e: Exception) {
            outErr = "切换失败：${e.message}"
        }
    }

    /* 内容超出屏幕（音效卡片、关于卡片在下方），必须可滚动 */
    Column(modifier = Modifier
        .fillMaxSize()
        .background(AppColors.Bg)
        .verticalScroll(rememberScrollState())
        .padding(20.dp),
        verticalArrangement = Arrangement.spacedBy(14.dp)) {

        Text("设置", style = MaterialTheme.typography.headlineSmall,
             fontWeight = FontWeight.Bold, color = AppColors.Text)

        /* 服务器配置卡片 */
        Column(modifier = Modifier
            .fillMaxWidth()
            .background(AppColors.Card, RoundedCornerShape(14.dp))
            .padding(16.dp),
            verticalArrangement = Arrangement.spacedBy(12.dp)) {

            Text("服务器", style = MaterialTheme.typography.titleMedium,
                 fontWeight = FontWeight.SemiBold, color = AppColors.Text)

            OutlinedTextField(
                value = url,
                onValueChange = { url = it.trim() },
                label = { Text("服务器地址") },
                placeholder = { Text("http://192.168.x.x:8080") },
                singleLine = true,
                keyboardOptions = androidx.compose.foundation.text.KeyboardOptions(
                    keyboardType = androidx.compose.ui.text.input.KeyboardType.Uri),
                colors = androidx.compose.material3.OutlinedTextFieldDefaults.colors(
                    focusedBorderColor = AppColors.Green,
                    unfocusedBorderColor = Color(0x22ffffff),
                    focusedTextColor = AppColors.Text,
                    unfocusedTextColor = AppColors.Text,
                    cursorColor = AppColors.Green),
                modifier = Modifier.fillMaxWidth()
            )

            Button(onClick = {
                if (url.isBlank()) { err = "地址不能为空"; return@Button }
                busy = true; err = ""
                scope.launch {
                    PlayerState.serverUrl = url.trim().trimEnd('/')
                    val e = PlayerState.fetchList()
                    busy = false
                    if (e == null) {
                        PlayerState.saveServer(ctx, PlayerState.serverUrl)
                        err = ""
                        PlayerState.status = "连接成功"
                    } else err = "连接失败：$e"
                }
            }, enabled = !busy,
               colors = ButtonDefaults.buttonColors(containerColor = AppColors.Green),
               modifier = Modifier.fillMaxWidth().height(46.dp)) {
                if (busy) CircularProgressIndicator(color = Color.White,
                    modifier = Modifier.size(22.dp))
                else Text("连接并加载歌单", fontSize = 14.sp, fontWeight = FontWeight.SemiBold)
            }

            if (err.isNotEmpty()) Text(err, fontSize = 12.sp, color = Color(0xFFe57373))
            Text("提示：手机需与树莓派处于同一网络；启动时会自动发现服务器，此页用于手动指定地址。",
                 fontSize = 11.sp, color = AppColors.Dim, lineHeight = androidx.compose.ui.unit.TextUnit.Unspecified)
        }

        /* 树莓派音频输出卡片（音箱 / 蓝牙耳机），仅已连接时显示 */
        if (PlayerState.serverUrl.isNotBlank()) {
            /* 蓝牙耳机的连接状态随时会变（连接/断开），且首次进入时树莓派可能还没连上；
             * 页面可见期间周期刷新，离开页面时协程自动取消 */
            LaunchedEffect(PlayerState.serverUrl) {
                var first = true
                while (true) {
                    refreshAudioOut(!first)   /* 首次查询失败要报错；轮询失败静默，保留上次状态 */
                    first = false
                    delay(3000)
                }
            }
            Column(modifier = Modifier
                .fillMaxWidth()
                .background(AppColors.Card, RoundedCornerShape(14.dp))
                .padding(16.dp),
                verticalArrangement = Arrangement.spacedBy(12.dp)) {

                Text("音频输出（树莓派）", style = MaterialTheme.typography.titleMedium,
                     fontWeight = FontWeight.SemiBold, color = AppColors.Text)

                Row(horizontalArrangement = Arrangement.spacedBy(10.dp)) {
                    listOf("usb" to "音箱（USB）", "bt" to "蓝牙耳机").forEach { (key, label) ->
                        val selected = curOut == key
                        Box(modifier = Modifier
                            .weight(1f)
                            .background(if (selected) AppColors.GreenDim else Color(0xFF1e2026),
                                        RoundedCornerShape(12.dp))
                            .clickable {
                                if (key == "bt" && !btUp) {
                                    outErr = "蓝牙耳机未连接：请先在树莓派上完成配对连接"
                                } else {
                                    scope.launch { switchAudioOut(key) }
                                }
                            }
                            .padding(12.dp),
                            contentAlignment = Alignment.Center) {
                            Text(label,
                                 color = if (selected) AppColors.Green else AppColors.Sub,
                                 fontSize = 13.sp,
                                 fontWeight = if (selected) FontWeight.Bold else FontWeight.Normal)
                        }
                    }
                }

                Text(if (btUp) "蓝牙：已连接 $btName" else "蓝牙：未连接耳机",
                     fontSize = 11.sp, color = AppColors.Sub)
                if (outErr.isNotEmpty()) Text(outErr, fontSize = 12.sp,
                                              color = Color(0xFFe57373))
                Text("切换即时生效：网页播放、示范曲与音游的树莓派发声都将走所选输出。蓝牙耳机断开时自动回到音箱。",
                     fontSize = 11.sp, color = AppColors.Dim)
            }
        }

        /* 树莓派音效预置卡片（预置名称表来自服务端），仅已连接且服务端支持时显示 */
        if (PlayerState.serverUrl.isNotBlank()) {
            var fxNames by remember { mutableStateOf(listOf<String>()) }
            var curFx by remember { mutableStateOf(0) }
            var fxFetched by remember { mutableStateOf(false) }
            var fxErr by remember { mutableStateOf("") }

            suspend fun fxGet(query: String): JSONObject? {
                /* 切音效走手机热点时偶发超时：放宽到 5s/8s，失败时（set）由调用方重试一次 */
                var lastErr: Exception? = null
                repeat(2) {
                    try {
                        return withContext(Dispatchers.IO) {
                            val c = URL("${PlayerState.serverUrl}/api/fx$query")
                                .openConnection() as HttpURLConnection
                            c.connectTimeout = 5000
                            c.readTimeout = 8000
                            val raw = c.inputStream.bufferedReader().readText()
                            c.disconnect()
                            JSONObject(raw)
                        }
                    } catch (e: Exception) { lastErr = e; if (query.isEmpty()) return null; delay(500) }
                }
                return null
            }

            LaunchedEffect(PlayerState.serverUrl) {
                fxGet("")?.let { o ->
                    val a = o.optJSONArray("names")
                    fxNames = if (a == null) emptyList() else List(a.length()) { a.optString(it) }
                    curFx = o.optInt("cur", 0)
                    fxFetched = fxNames.isNotEmpty()
                }
            }

            if (fxFetched) Column(modifier = Modifier
                .fillMaxWidth()
                .background(AppColors.Card, RoundedCornerShape(14.dp))
                .padding(16.dp),
                verticalArrangement = Arrangement.spacedBy(12.dp)) {

                Text("音效（树莓派）", style = MaterialTheme.typography.titleMedium,
                     fontWeight = FontWeight.SemiBold, color = AppColors.Text)

                Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    fxNames.indices.chunked(2).forEach { row ->
                        Row(horizontalArrangement = Arrangement.spacedBy(10.dp)) {
                            row.forEach { i ->
                                val selected = curFx == i
                                Box(modifier = Modifier
                                    .weight(1f)
                                    .background(if (selected) AppColors.GreenDim else Color(0xFF1e2026),
                                                RoundedCornerShape(12.dp))
                                    .clickable {
                                        scope.launch {
                                            val o = fxGet("?set=$i")
                                            if (o != null && o.flag("ok")) { curFx = i; fxErr = "" }
                                            else fxErr = "切换失败：树莓派未响应"
                                        }
                                    }
                                    .padding(12.dp),
                                    contentAlignment = Alignment.Center) {
                                    Text(fxNames[i],
                                         color = if (selected) AppColors.Green else AppColors.Sub,
                                         fontSize = 13.sp,
                                         fontWeight = if (selected) FontWeight.Bold else FontWeight.Normal)
                                }
                            }
                            if (row.size == 1) Spacer(Modifier.weight(1f))
                        }
                    }
                }
                if (fxErr.isNotEmpty()) Text(fxErr, fontSize = 12.sp, color = Color(0xFFe57373))
                Text("对树莓派发出的全部声音生效（琴声、音乐、示范曲），切换平滑无咔声。玩音游时建议选“关闭”，混响会让节奏音拖尾。",
                     fontSize = 11.sp, color = AppColors.Dim)
            }
        }

        /* 关于卡片 */
        Column(modifier = Modifier
            .fillMaxWidth()
            .background(AppColors.Card, RoundedCornerShape(14.dp))
            .padding(16.dp),
            verticalArrangement = Arrangement.spacedBy(10.dp)) {

            Text("关于", style = MaterialTheme.typography.titleMedium,
                 fontWeight = FontWeight.SemiBold, color = AppColors.Text)

            Row(verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(12.dp)) {
                Box(modifier = Modifier
                    .size(38.dp)
                    .background(androidx.compose.ui.graphics.Brush.linearGradient(
                        listOf(Color(0xFF35cf82), Color(0xFF1fa465))), CircleShape),
                    contentAlignment = Alignment.Center) {
                    Text("♪", color = Color.White, fontSize = 18.sp)
                }
                Column {
                    Text("ePiano 音乐客户端", fontWeight = FontWeight.SemiBold,
                         color = AppColors.Text, fontSize = 13.sp)
                    Text("树莓派音乐服务器 · 流式播放", fontSize = 11.sp, color = AppColors.Sub)
                }
            }

            HorizontalDivider(color = AppColors.Line)

            Text("当前播放模式：${PlayerState.mode.label}\n" +
                 "在播放页点击模式文字可切换：列表循环 / 顺序播放 / 随机播放 / 单曲循环",
                 fontSize = 11.sp, color = AppColors.Sub, lineHeight = androidx.compose.ui.unit.TextUnit.Unspecified)
        }
    }
}
