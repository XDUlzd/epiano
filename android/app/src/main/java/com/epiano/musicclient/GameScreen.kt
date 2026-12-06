package com.epiano.musicclient

import androidx.compose.foundation.Canvas
import androidx.compose.foundation.background
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateListOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.CornerRadius
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.drawText
import androidx.compose.ui.text.rememberTextMeasurer
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import org.json.JSONObject
import java.net.HttpURLConnection
import java.net.URL
import kotlin.concurrent.thread

/* 异步触发树莓派音符（远程声源） */
fun noteHttp(server: String, pitch: Int, on: Boolean) {
    thread(isDaemon = true) {
        try {
            val c = URL("$server/api/note?n=$pitch&on=${if (on) 1 else 0}")
                .openConnection() as HttpURLConnection
            c.connectTimeout = 1500
            c.readTimeout = 1500
            c.responseCode
            c.disconnect()
        } catch (_: Exception) {}
    }
}

/* ===== 音游（白底黑块 · 时间窗判定 · 旋律+自动和声双层 · 点击冒泡反馈） ===== */

/* 旋律抽取：450ms 窗口 + 音高连续性贪心（跟踪旋律跨声部轮转） */
class GBlock(
    val tMs: Long,
    val durMs: Long,
    val track: Int,
    val pitches: List<Int>,
    val auto: Boolean = false      /* true = 自动和声块（淡色流过，不判定） */
) {
    var judged = false
    var hit = false
    var hitAt = 0L                 /* 命中时刻（淡出动画） */
    var offSent = false            /* 命中块：时值结束已收音 */
    var played = false             /* auto 块：已发声 */
    var offDone = false            /* auto 块：已收音 */
}

/* 全部为点按格子：无长条、无按住判定 */
object GameCfg {
    const val JUDGE_WINDOW = 350L
    const val MISS_AFTER = 420L
    const val LEAD_IN = 2000L
    const val SCROLL_MS = 650f     /* 下落时长 */
}

/* 点击反馈特效：扩散圆环 + 判定文字浮现 */
class GameFx(val x: Float, val y: Float, val ok: Boolean, val label: String, val t0: Long)

@Composable
fun GameScreen(scoreIndex: Int, soundSource: String, onExit: () -> Unit) {
    val ctx = LocalContext.current
    val server = PlayerState.serverUrl
    /* 音游可离线游玩：remote 声源在未连接树莓派时自动降级为本地发声 */
    val soundMode = if (soundSource == "remote" && server.isBlank()) "local" else soundSource
    var state by remember { mutableStateOf("loading") }
    var err by remember { mutableStateOf("") }
    var songName by remember { mutableStateOf("") }
    var blockCount by remember { mutableIntStateOf(0) }
    val blocks = remember { mutableStateListOf<GBlock>() }
    val fxList = remember { mutableStateListOf<GameFx>() }
    var elapsed by remember { mutableStateOf(0L) }
    var score by remember { mutableIntStateOf(0) }
    var combo by remember { mutableIntStateOf(0) }
    var maxCombo by remember { mutableIntStateOf(0) }
    var perfect by remember { mutableIntStateOf(0) }
    var good by remember { mutableIntStateOf(0) }
    var miss by remember { mutableIntStateOf(0) }
    val textMeasurer = rememberTextMeasurer()

    /* 加载谱面：优先服务器（与服务端同步），未连接/超时回退内置离线谱面
     * 之后旋律抽取（450ms 连续性贪心）+ 剩余音符 → 自动和声块（120ms 聚类） */
    LaunchedEffect(Unit) {
        try {
            var raw: String? = null
            if (server.isNotBlank()) {
                raw = try {
                    withContext(Dispatchers.IO) {
                        val c = URL("$server/api/score?i=$scoreIndex")
                            .openConnection() as HttpURLConnection
                        c.connectTimeout = 2500
                        c.readTimeout = 6000
                        val b = c.inputStream.bufferedReader().readText()
                        c.disconnect()
                        b
                    }
                } catch (_: Exception) { null }
            }
            if (raw == null) {
                raw = withContext(Dispatchers.IO) {
                    ctx.assets.open("score_$scoreIndex.json").bufferedReader().readText()
                }
            }
            val obj = JSONObject(raw)
            songName = obj.optString("name", "")
            val arr = obj.getJSONArray("notes")
            val all = mutableListOf<Triple<Int, Long, Long>>()
            for (k in 0 until arr.length()) {
                val o = arr.getJSONObject(k)
                all.add(Triple(o.getInt("n"), o.getLong("t"), o.getLong("d")))
            }
            val sorted = all.sortedBy { it.second }
            val lo = all.minOf { it.first }
            val hi = all.maxOf { it.first }
            val melodyGap = 4500L      /* 450ms 窗口（谱面 0.1ms 单位） */
            val melodyIdx = mutableListOf<Int>()
            var lastPitch = Int.MIN_VALUE
            var i = 0
            while (i < sorted.size) {
                val wEnd = sorted[i].second + melodyGap
                var bestJ = i
                var bestC = if (lastPitch == Int.MIN_VALUE) Int.MAX_VALUE else Int.MIN_VALUE
                var j = i
                while (j < sorted.size && sorted[j].second < wEnd) {
                    val closeness = if (lastPitch == Int.MIN_VALUE) sorted[j].first
                                    else -Math.abs(sorted[j].first - lastPitch)
                    if (closeness > bestC) { bestC = closeness; bestJ = j }
                    j++
                }
                melodyIdx.add(bestJ)
                lastPitch = sorted[bestJ].first
                i = bestJ + 1
            }
            val melodySet = melodyIdx.toSet()
            /* 剩余音符 → 自动和声块（120ms 聚类齐鸣） */
            val harmonyRaw = (0 until sorted.size).filter { it !in melodySet }
            val harmonyGroups = mutableListOf<MutableList<Int>>()
            var gStart = -1L
            var cur = mutableListOf<Int>()
            for (k in harmonyRaw) {
                val t = sorted[k].second
                if (gStart == -1L || t < gStart + 1200L) {
                    if (cur.isEmpty()) gStart = t
                    cur.add(k)
                } else {
                    harmonyGroups.add(cur)
                    cur = mutableListOf(k)
                    gStart = t
                }
            }
            if (cur.isNotEmpty()) harmonyGroups.add(cur)
            /* 构建块：轨道分配 = 音高趋势定向 + 左右轮换 + 越界反弹
             * 相邻格子必不同轨（避免密集挤同一音轨），整体走向跟随旋律起伏 */
            var lastTrack = 1
            var prevPitch = Int.MIN_VALUE
            var flip = false
            for (mi in melodyIdx) {
                val n = sorted[mi]
                val pitch = n.first
                val dir = if (prevPitch == Int.MIN_VALUE) 0
                          else if (pitch > prevPitch) 1
                          else if (pitch < prevPitch) -1 else 0
                flip = !flip
                val step = when {
                    dir > 0 -> if (flip) 1 else 2      /* 音高上行 → 往右移 */
                    dir < 0 -> if (flip) -1 else -2    /* 音高下行 → 往左移 */
                    else -> if (flip) 1 else -1        /* 持平 → 左右交替 */
                }
                var track = lastTrack + step
                if (track > 3) track = 3 - (track - 3)  /* 到最右轨反弹回来 */
                if (track < 0) track = -track
                track = track.coerceIn(0, 3)
                blocks.add(GBlock(n.second / 10, n.third / 10, track,
                                  listOf(n.first)))
                lastTrack = track
                prevPitch = pitch
            }
            for (grp in harmonyGroups) {
                if (grp.isEmpty()) continue
                val pitches = grp.map { sorted[it].first }
                val avg = pitches.average().toInt()
                val track = ((avg - lo) * 4 / (hi - lo + 1)).coerceIn(0, 3)
                val t = sorted[grp.first()].second
                val maxEnd = grp.maxOf { sorted[it].second + sorted[it].third }
                blocks.add(GBlock(t / 10, (maxEnd - t) / 10, track, pitches,
                                  auto = true))
            }
            blocks.sortBy { it.tMs }
            blockCount = melodyIdx.size
            PianoSource.init(ctx)
            state = "ready"
        } catch (e: Exception) {
            err = e.message ?: "加载失败"
            state = "error"
        }
    }

    fun blockOn(b: GBlock) {
        for (p in b.pitches) {
            if (soundMode == "remote") noteHttp(server, p, true)
            else PianoSource.play(p)
        }
    }
    fun blockOff(b: GBlock) {
        if (soundMode == "remote") {
            for (p in b.pitches) noteHttp(server, p, false)
        }
    }
    fun addComboScore(base: Int, perfectHit: Boolean) {
        combo++
        if (combo > maxCombo) maxCombo = combo
        if (perfectHit) { score += base + 400; perfect++ }
        else { score += base + combo * 5; good++ }
    }

    fun trackPress(track: Int, x: Float, y: Float) {
        if (state != "playing") return
        var bestIdx = -1
        var bestDelta = Long.MAX_VALUE
        for ((idx, b) in blocks.withIndex()) {
            if (b.judged || b.auto || b.track != track) continue
            val d = Math.abs(b.tMs - elapsed)
            if (d < bestDelta) { bestDelta = d; bestIdx = idx }
        }
        if (bestIdx < 0 || bestDelta > GameCfg.JUDGE_WINDOW) {
            fxList.add(GameFx(x, y, false, "空", System.currentTimeMillis()))
            return
        }
        val b = blocks[bestIdx]
        b.judged = true
        b.hit = true
        b.hitAt = elapsed
        blockOn(b)
        val precise = bestDelta <= 140
        fxList.add(GameFx(x, y, true, if (precise) "完美" else "不错",
                          System.currentTimeMillis()))
        addComboScore(600, precise)
    }

    /* 游戏循环 */
    LaunchedEffect(state) {
        if (state != "playing") return@LaunchedEffect
        var t0 = -1L
        val LEAD_IN = 2000L
        while (true) {
            androidx.compose.runtime.withFrameNanos { f ->
                if (t0 < 0) t0 = f
                elapsed = (f - t0) / 1_000_000 - LEAD_IN
                var pending = false
                for (b in blocks) {
                    if (b.auto) {
                        if (!b.played && b.tMs <= elapsed) {
                            b.played = true
                            blockOn(b)
                        }
                        if (b.played && !b.offDone && b.tMs + b.durMs <= elapsed) {
                            b.offDone = true
                            blockOff(b)
                        }
                        continue
                    }
                    if (b.judged) {
                        /* 点按块：时值结束自动收音 */
                        if (b.hit && !b.offSent && b.tMs + b.durMs <= elapsed) {
                            b.offSent = true
                            blockOff(b)
                        }
                    } else if (b.tMs + GameCfg.MISS_AFTER < elapsed) {
                        b.judged = true
                        combo = 0
                        miss++
                    } else pending = true
                }
                fxList.removeAll { System.currentTimeMillis() - it.t0 > 320 }
                if (blocks.isNotEmpty() && !pending) state = "ended"
            }
        }
    }

    Box(modifier = Modifier.fillMaxSize().background(Color.White)) {
        when (state) {
            "loading" -> Column(modifier = Modifier.fillMaxSize(),
                horizontalAlignment = Alignment.CenterHorizontally,
                verticalArrangement = Arrangement.Center) {
                Text("加载谱面中…", color = Color(0xFF5e6672))
                if (err.isNotEmpty()) Text(err, color = Color(0xFFe57373), fontSize = 12.sp,
                    modifier = Modifier.padding(16.dp))
            }

            "error" -> Column(modifier = Modifier.fillMaxSize(),
                horizontalAlignment = Alignment.CenterHorizontally,
                verticalArrangement = Arrangement.Center) {
                Text("谱面加载失败", color = Color(0xFFe57373), fontSize = 16.sp)
                Button(onClick = onExit, modifier = Modifier.padding(16.dp)) { Text("返回") }
            }

            "ready" -> Column(modifier = Modifier.fillMaxSize(),
                horizontalAlignment = Alignment.CenterHorizontally,
                verticalArrangement = Arrangement.Center) {
                Text(songName, fontSize = 26.sp, fontWeight = FontWeight.Bold,
                     color = Color(0xFF262b31))
                Spacer(Modifier.height(10.dp))
                Text("完整乐谱 · $blockCount 个旋律块 · 4 轨道", color = Color(0xFF5e6672),
                     fontSize = 13.sp)
                Spacer(Modifier.height(26.dp))
                Text("点击屏幕任意位置开始", color = Color(0xFF1fa465), fontSize = 15.sp)
                Text("黑块落到灰色判定线时，及时点击它所在的轨道", color = Color(0xFF5e6672),
                     fontSize = 12.sp, modifier = Modifier.padding(10.dp))
                Text("所有格子都只需点按一次（长格子也是点一下）", color = Color(0xFF5e6672),
                     fontSize = 12.sp)
                Spacer(Modifier.height(16.dp))
                Text(if (soundMode == "remote") "声音将经由树莓派音箱播放"
                     else "声音将从手机扬声器发出",
                     color = Color(0xFF9aa0a8), fontSize = 11.sp)
                Box(modifier = Modifier.fillMaxSize()
                    .pointerInput(Unit) { detectTapGestures { state = "playing" } })
            }

            "ended" -> Column(modifier = Modifier.fillMaxSize(),
                horizontalAlignment = Alignment.CenterHorizontally,
                verticalArrangement = Arrangement.Center) {
                Text("演奏结束", fontSize = 24.sp, fontWeight = FontWeight.Bold,
                     color = Color(0xFF262b31))
                Spacer(Modifier.height(24.dp))
                Text("$score", fontSize = 46.sp, fontWeight = FontWeight.Bold,
                     color = Color(0xFF1fa465))
                Text("分数", color = Color(0xFF5e6672), fontSize = 12.sp)
                Spacer(Modifier.height(24.dp))
                Row(horizontalArrangement = Arrangement.spacedBy(28.dp)) {
                    Column(horizontalAlignment = Alignment.CenterHorizontally) {
                        Text("$perfect", color = Color(0xFF1fa465), fontSize = 20.sp)
                        Text("Perfect", color = Color(0xFF5e6672), fontSize = 11.sp)
                    }
                    Column(horizontalAlignment = Alignment.CenterHorizontally) {
                        Text("$good", color = Color(0xFFd99a2b), fontSize = 20.sp)
                        Text("Good", color = Color(0xFF5e6672), fontSize = 11.sp)
                    }
                    Column(horizontalAlignment = Alignment.CenterHorizontally) {
                        Text("$miss", color = Color(0xFFe57373), fontSize = 20.sp)
                        Text("Miss", color = Color(0xFF5e6672), fontSize = 11.sp)
                    }
                    Column(horizontalAlignment = Alignment.CenterHorizontally) {
                        Text("$maxCombo", color = Color(0xFF262b31), fontSize = 20.sp)
                        Text("最大连击", color = Color(0xFF5e6672), fontSize = 11.sp)
                    }
                }
                Spacer(Modifier.height(30.dp))
                Button(onClick = onExit, colors = ButtonDefaults.buttonColors(
                    containerColor = Color(0xFF1fa465))) { Text("返回") }
            }

            "playing" -> {
                /* HUD */
                Row(modifier = Modifier.align(Alignment.TopCenter).padding(14.dp),
                    horizontalArrangement = Arrangement.spacedBy(24.dp)) {
                    Text("分数 $score", color = Color(0xFF262b31), fontSize = 15.sp,
                         fontWeight = FontWeight.Bold)
                    Text("连击 $combo", color = Color(0xFF1fa465), fontSize = 15.sp)
                    Text("Miss $miss", color = Color(0xFFe57373), fontSize = 14.sp)
                }
                /* 连击大字（钢琴块 2 标志性 UI）：断连自动隐藏 */
                if (combo >= 5) {
                    Text("$combo",
                        modifier = Modifier.align(Alignment.TopCenter).padding(top = 42.dp),
                        color = Color(0xFFe53935), fontSize = 50.sp,
                        fontWeight = FontWeight.Bold)
                }
                /* 渲染层（手势独立在下方四轨道触摸层） */
                Canvas(modifier = Modifier.fillMaxSize()) {
                    val w = size.width
                    val h = size.height
                    val trackW = w / 4f
                    val judgeY = h - 550f   /* 判定线抬高（约底部 550px），下方留大可视缓冲 */
                    val scrollMs = GameCfg.SCROLL_MS
                    val fallSpan = judgeY - 60f
                    /* 白底轨道 */
                    drawRect(color = Color.White, topLeft = Offset(0f, 0f), size = Size(w, h))
                    /* 判定区 */
                    drawRect(color = Color(0x10000000), topLeft = Offset(0f, judgeY),
                             size = Size(w, h - judgeY))
                    drawLine(Color(0xFF424242), Offset(0f, judgeY), Offset(w, judgeY),
                             strokeWidth = 3f)
                    /* 轨道分界线：贯穿全屏（判定线下方同样清晰） */
                    for (t in 1..3) {
                        drawLine(Color(0x38000000), Offset(t * trackW, 0f),
                                 Offset(t * trackW, h), strokeWidth = 2.5f)
                    }
                    /* 块：和声块（淡绿细条）+ 旋律块（黑块，命中淡出）+ 长块按住消耗 */
                    for (b in blocks) {
                        if (b.auto) {
                            if (b.played && !b.offDone) {
                                val topY = judgeY - (b.tMs - elapsed) / scrollMs * fallSpan
                                val bl = (b.durMs / scrollMs * fallSpan).coerceAtLeast(24f)
                                drawRoundRect(color = Color(0x4031c27c),
                                    topLeft = Offset(b.track * trackW + 10f, topY),
                                    size = Size(trackW - 20f, bl.coerceAtMost(judgeY - topY)),
                                    cornerRadius = CornerRadius(6f, 6f))
                            }
                            continue
                        }
                        if (b.judged) {
                            /* 命中后淡出缩小（150ms） */
                            val dt = elapsed - b.hitAt
                            if (b.hit && dt in 0..150) {
                                val a = 1f - dt / 150f
                                val y = judgeY - (b.tMs - elapsed) / scrollMs * fallSpan
                                drawRoundRect(color = Color(0xFF1c1c1e).copy(alpha = a * 0.6f),
                                    topLeft = Offset(b.track * trackW + 14f,
                                        y - 30f * a),
                                    size = Size(trackW - 28f, 30f * a + 8f),
                                    cornerRadius = CornerRadius(8f, 8f))
                            }
                            continue
                        }
                        /* 点按格子：高度按时值示意（封顶，避免长音占满一屏） */
                        val topY = judgeY - (b.tMs - elapsed) / scrollMs * fallSpan
                        val len = (b.durMs / scrollMs * fallSpan).coerceIn(70f, 300f)
                        if (topY + len <= 0f || topY >= h) continue
                        drawRoundRect(color = Color(0xFF1c1c1e),
                            topLeft = Offset(b.track * trackW + 5f, topY),
                            size = Size(trackW - 10f, len),
                            cornerRadius = CornerRadius(10f, 10f))
                    }
                    /* 点击冒泡特效 */
                    val nowMs = System.currentTimeMillis()
                    fxList.removeAll { nowMs - it.t0 > 320 }
                    for (fx in fxList) {
                        val pr = (nowMs - fx.t0) / 320f
                        val r = 10f + pr * 40f
                        drawCircle(
                            color = (if (fx.ok) Color(0x881fa465) else Color(0x88e57373)),
                            radius = r, center = Offset(fx.x, fx.y),
                            style = Stroke(3f))
                        drawText(
                            textMeasurer = textMeasurer,
                            text = fx.label,
                            topLeft = Offset(fx.x - 30f, fx.y - r - 34f),
                            style = TextStyle(
                                color = if (fx.ok) Color(0xFF1fa465) else Color(0xFFe57373),
                                fontSize = 14.sp, fontWeight = FontWeight.Bold))
                    }
                }

                /* 触摸层：四轨道各自独立手势，支持多指同时按不同轨道 */
                Row(modifier = Modifier.fillMaxSize()) {
                    for (t in 0..3) {
                        Box(modifier = Modifier
                            .weight(1f)
                            .fillMaxSize()
                            .pointerInput(t) {
                                detectTapGestures { off ->
                                    trackPress(t, off.x, off.y)
                                }
                            })
                    }
                }
            }
        }
    }
}
