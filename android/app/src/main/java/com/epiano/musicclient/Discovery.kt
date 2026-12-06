package com.epiano.musicclient

import android.content.Context
import android.net.wifi.WifiManager
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.Inet4Address
import java.net.InetAddress
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicReference
import kotlin.concurrent.thread

/* 取 wlan/eth 接口的 IPv4（优先无线口） */
private fun localIPv4(): Inet4Address? {
    for (nif in java.net.NetworkInterface.getNetworkInterfaces()) {
        val name = nif.name?.lowercase() ?: continue
        for (a in nif.inetAddresses)
            if (a is Inet4Address && !a.isLoopbackAddress &&
                (name.startsWith("wlan") || name.startsWith("eth"))) return a
    }
    for (nif in java.net.NetworkInterface.getNetworkInterfaces())
        for (a in nif.inetAddresses)
            if (a is Inet4Address && !a.isLoopbackAddress) return a
    return null
}

/**
 * UDP 服务发现（三层组合，兼容各类国产 ROM）：
 * 1. 受限广播 255.255.255.255
 * 2. 子网定向广播（按本机 IP 推算广播地址）
 * 3. 本机 /24 子网逐 IP 扫描（兜底，必中）
 * 收到树莓派 "EPIANO_HERE" 应答即返回 http://IP:8080
 */
fun discoverServer(context: Context): String? {
    val wifi = context.getSystemService(Context.WIFI_SERVICE) as WifiManager
    val mlock = try {
        wifi.createMulticastLock("epiano_disc").also {
            it.setReferenceCounted(false); it.acquire()
        }
    } catch (_: Exception) { null }   /* 无权限时降级：继续发现流程，不闪退 */

    val result = AtomicReference<String?>(null)
    val latch = CountDownLatch(1)
    val sock = DatagramSocket()
    sock.broadcast = true
    sock.reuseAddress = true

    /* 应答接收线程 */
    val rx = thread(isDaemon = true) {
        val buf = ByteArray(64)
        val pkt = DatagramPacket(buf, buf.size)
        try {
            while (latch.count > 0) {
                sock.receive(pkt)
                if (String(buf, 0, pkt.length).startsWith("EPIANO_HERE") &&
                    result.compareAndSet(null, "http://${pkt.address.hostAddress}:8080"))
                    latch.countDown()
            }
        } catch (_: Exception) {}
    }

    /* 发送目标集合 */
    val targets = mutableListOf<InetAddress>()
    try { targets.add(InetAddress.getByName("255.255.255.255")) } catch (_: Exception) {}
    val local = localIPv4()
    if (local != null) {
        val b = local.address
        /* 子网定向广播：假设 /24（手机热点与家用路由均为 /24） */
        try {
            val bc = byteArrayOf(b[0], b[1], b[2], 0xFF.toByte())
            targets.add(InetAddress.getByAddress(bc))
        } catch (_: Exception) {}
        /* 兜底：整段逐 IP（跳过本机与 .0/.255） */
        for (i in 1..254) {
            try {
                val t = byteArrayOf(b[0], b[1], b[2], i.toByte())
                if (!t.contentEquals(b)) targets.add(InetAddress.getByAddress(t))
            } catch (_: Exception) {}
        }
    }

    /* 快速并发发出全部探测包 */
    val data = "EPIANO_DISCOVER".toByteArray()
    for (t in targets) {
        try { sock.send(DatagramPacket(data, data.size, t, 8089)) } catch (_: Exception) {}
    }

    latch.await(3, TimeUnit.SECONDS)
    sock.close()
    rx.interrupt()
    try { mlock?.release() } catch (_: Exception) {}
    return result.get()
}
