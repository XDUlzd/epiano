package com.epiano.musicclient

import android.content.Context
import android.media.AudioAttributes
import android.media.SoundPool
import java.io.BufferedOutputStream
import java.io.DataOutputStream
import java.io.File
import java.io.FileOutputStream
import kotlin.concurrent.thread

/* ===== 程序化钢琴音源：合成 37 个音符波形 → WAV → SoundPool ===== */
object PianoSource {
    private var pool: SoundPool? = null
    private val ids = mutableMapOf<Int, Int>()   /* MIDI 音高 → soundId */
    private var ready = false

    val PITCH_LO = 48
    val PITCH_HI = 84

    /* 合成一段钢琴音色：基频+5 谐波，指数衰减（高次谐波衰减更快）+ 快速起音 */
    private fun synthPiano(pitch: Int, rate: Int = 44100, durSec: Float = 1.1f): ShortArray {
        val freq = 440.0 * Math.pow(2.0, (pitch - 69) / 12.0)
        val n = (rate * durSec).toInt()
        val pcm = ShortArray(n)
        val harmonics = floatArrayOf(1.0f, 0.55f, 0.34f, 0.2f, 0.12f, 0.07f)
        val decay = 4.2f
        val twoPi = 2.0 * Math.PI
        for (i in 0 until n) {
            val t = i.toDouble() / rate
            var v = 0.0
            for (h in harmonics.indices) {
                val hf = freq * (h + 1)
                if (hf >= rate / 2) break
                val env = Math.exp(-decay * t * (1 + h * 0.55))
                v += harmonics[h] * env * Math.sin(twoPi * hf * t)
            }
            val atk = if (i < 200) i / 200.0 else 1.0      /* 4.5ms 起音防爆音 */
            val sample = v * 0.24 * atk
            pcm[i] = sample.coerceIn(-1.0, 1.0).times(32767).toInt().toShort()
        }
        return pcm
    }

    private fun writeWav(f: File, pcm: ShortArray, rate: Int = 44100) {
        DataOutputStream(BufferedOutputStream(FileOutputStream(f))).use { out ->
            fun le32(v: Int) { out.write(v and 0xff); out.write((v shr 8) and 0xff)
                                out.write((v shr 16) and 0xff); out.write((v shr 24) and 0xff) }
            fun le16(v: Int) { out.write(v and 0xff); out.write((v shr 8) and 0xff) }
            val dataLen = pcm.size * 2
            out.writeBytes("RIFF"); le32(36 + dataLen); out.writeBytes("WAVE")
            out.writeBytes("fmt "); le32(16); le16(1); le16(1)
            le32(rate); le32(rate * 2); le16(2); le16(16)
            out.writeBytes("data"); le32(dataLen)
            for (smp in pcm) le16(smp.toInt() and 0xFFFF)
        }
    }

    /* 初始化：后台合成+加载（完成后 ready=true） */
    fun init(ctx: Context) {
        if (pool != null || ready) return
        pool = SoundPool.Builder()
            .setMaxStreams(8)
            .setAudioAttributes(AudioAttributes.Builder()
                .setUsage(android.media.AudioAttributes.USAGE_GAME)
                .setContentType(android.media.AudioAttributes.CONTENT_TYPE_MUSIC)
                .build())
            .build()
        thread(isDaemon = true) {
            val dir = File(ctx.cacheDir, "piano").apply { mkdirs() }
            for (pitch in PITCH_LO..PITCH_HI) {
                try {
                    val f = File(dir, "p_$pitch.wav")
                    if (!f.exists()) writeWav(f, synthPiano(pitch))
                    val id = pool?.load(f.absolutePath, 1)
                    if (id != null) ids[pitch] = id
                } catch (_: Exception) {}
            }
            ready = true
        }
    }

    /* 播放音符（可多音叠加） */
    fun play(pitch: Int, volume: Float = 1f) {
        val id = ids[pitch] ?: return
        pool?.play(id, volume, volume, 1, 0, 1f)
    }
}
