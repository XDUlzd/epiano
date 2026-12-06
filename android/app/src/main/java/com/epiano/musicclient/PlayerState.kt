package com.epiano.musicclient

import android.content.Context
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateListOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.media3.common.MediaItem
import androidx.media3.common.Player
import androidx.media3.exoplayer.ExoPlayer
import kotlin.random.Random

data class Song(val fileName: String, val title: String, val artist: String, val sizeMb: Double)

/* 文件名解析：“歌手 - 歌名”，无分隔则整体视为歌名 */
fun parseSong(fn: String): Song {
    val base = fn.replace(Regex("\\.(flac|mp3|ogg)$"), "")
    val i = base.indexOf(" - ")
    if (i > 0) return Song(fn, base.substring(i + 3).trim(), base.substring(0, i).trim(), 0.0)
    val j = base.indexOf('-')
    if (j > 0) return Song(fn, base.substring(j + 1).trim(), base.substring(0, j).trim(), 0.0)
    return Song(fn, base, "未知歌手", 0.0)
}

enum class PlayMode(val label: String) {
    LIST_LOOP("列表循环"), ORDER("顺序播放"), SHUFFLE("随机播放"), ONE_LOOP("单曲循环")
}

/* 全局播放器：单例持有 ExoPlayer 与可观察状态，UI 层直接读写 */
object PlayerState {
    var player: ExoPlayer? = null
    val songs = mutableStateListOf<Song>()
    var serverUrl by mutableStateOf("")
    var currentIndex by mutableStateOf(-1)
    var mode by mutableStateOf(PlayMode.LIST_LOOP)
    var playing by mutableStateOf(false)
    var status by mutableStateOf("")

    fun init(ctx: Context) {
        if (player != null) return
        val prefs = ctx.getSharedPreferences("mc_settings", Context.MODE_PRIVATE)
        serverUrl = prefs.getString("server", "") ?: ""
        val p = ExoPlayer.Builder(ctx).build()
        p.addListener(object : Player.Listener {
            override fun onPlaybackStateChanged(state: Int) {
                if (state == Player.STATE_ENDED) next()
            }
            override fun onIsPlayingChanged(isPlaying: Boolean) {
                playing = isPlaying
            }
        })
        player = p
    }

    fun saveServer(ctx: Context, url: String) {
        ctx.getSharedPreferences("mc_settings", Context.MODE_PRIVATE)
            .edit().putString("server", url).apply()
    }

    /* 拉取歌单：成功返回 null（songs 已更新），失败返回错误消息 */
    suspend fun fetchList(): String? =
        kotlinx.coroutines.withContext(kotlinx.coroutines.Dispatchers.IO) {
            try {
                val conn = java.net.URL("$serverUrl/api/music/list").openConnection()
                        as java.net.HttpURLConnection
                conn.connectTimeout = 3000
                conn.readTimeout = 5000
                val body = conn.inputStream.bufferedReader().readText()
                conn.disconnect()
                val arr = org.json.JSONObject(body).getJSONArray("files")
                songs.clear()
                for (k in 0 until arr.length()) {
                    val o = arr.getJSONObject(k)
                    val ps = parseSong(o.getString("name"))
                    songs.add(Song(o.getString("name"), ps.title, ps.artist,
                                   o.optDouble("size_mb", 0.0)))
                }
                status = "加载成功，共 ${songs.size} 首"
                null
            } catch (e: Exception) { e.message ?: "网络错误" }
        }

    fun streamUrl(song: Song): String =
        "$serverUrl/api/stream?file=" + java.net.URLEncoder.encode(song.fileName, "UTF-8")

    fun playAt(index: Int) {
        val p = player ?: return
        if (index < 0 || index >= songs.size) return
        currentIndex = index
        p.setMediaItem(MediaItem.fromUri(streamUrl(songs[index])))
        p.prepare()
        p.play()
    }

    fun togglePause() {
        val p = player ?: return
        if (p.isPlaying) p.pause() else p.play()
    }

    fun next() {
        if (songs.isEmpty()) return
        when (mode) {
            PlayMode.ONE_LOOP -> playAt(currentIndex)                  /* 重播当前 */
            PlayMode.SHUFFLE -> {
                if (songs.size == 1) playAt(0)
                else { var n = Random.nextInt(songs.size - 1); if (n >= currentIndex) n++; playAt(n) }
            }
            PlayMode.ORDER -> {
                if (currentIndex + 1 < songs.size) playAt(currentIndex + 1)
                else { stop(); status = "顺序播放结束" }                /* 到尾停止 */
            }
            PlayMode.LIST_LOOP -> playAt((currentIndex + 1) % songs.size)
        }
    }

    fun prev() {
        if (songs.isEmpty()) return
        when (mode) {
            PlayMode.SHUFFLE -> {
                var n = Random.nextInt(songs.size - 1); if (n >= currentIndex) n++; playAt(n)
            }
            else -> playAt(if (currentIndex > 0) currentIndex - 1 else songs.size - 1)
        }
    }

    fun stop() {
        player?.stop()
        currentIndex = -1
        playing = false
    }
}
