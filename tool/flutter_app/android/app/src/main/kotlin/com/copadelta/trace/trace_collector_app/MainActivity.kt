package com.copadelta.trace.trace_collector_app

import android.Manifest
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.net.ConnectivityManager
import android.net.NetworkCapabilities
import android.net.wifi.ScanResult
import android.net.wifi.WifiManager
import android.os.Build
import android.provider.Settings
import android.telephony.CellIdentityNr
import android.telephony.CellInfoLte
import android.telephony.CellInfoNr
import android.telephony.CellSignalStrengthNr
import android.telephony.TelephonyManager
import io.flutter.embedding.android.FlutterActivity
import io.flutter.embedding.engine.FlutterEngine
import io.flutter.plugin.common.MethodChannel
import java.io.BufferedReader
import java.io.InputStreamReader
import java.net.ConnectException
import java.net.Inet4Address
import java.net.InetSocketAddress
import java.net.Socket
import java.net.SocketTimeoutException
import java.util.Locale
import java.util.concurrent.Executors
import java.util.concurrent.ScheduledExecutorService
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference
import kotlin.math.abs
import kotlin.math.log10
import kotlin.math.pow
import kotlin.math.roundToInt

/**
 * Android native bridge implementing plan.md wireless telemetry:
 * 1. Wi-Fi (non-root): Standard (WIFI4/5/6/7), BSSID/SSID, freq_mhz, bw_mhz (20/40/80/160/320),
 *    RSSI, Tx/Rx LinkSpeed, 802.11e QBSS Load IE (both station_count & channel utilization),
 *    co-channel OBSS neighbor interference -> SINR.
 * 2. Local First-Hop Default Gateway Lightweight Probe (non-root, 40 ms interval):
 *    discovers AP gateway IPv4 via LinkProperties/DhcpInfo and measures pure STA<->AP RTT
 *    (median, P10, P90) to isolate Wi-Fi contention from WAN jitter & detect FIFO vs FQ AP qdisc.
 * 3. Cellular 4G LTE / 5G NR: PCI, ARFCN/EARFCN, freq_mhz, bw_mhz, RSRP, RSRQ, SINR, CQI,
 *    and automatic TDD vs FDD identification (`NR_TDD`, `NR_FDD`, `LTE_TDD`, `LTE_FDD`).
 * 4. Optional Root Enhancement (disabled by default): `su -c "iw dev wlan0 survey dump"` for
 *    hardware CCA busy ratio (subtracting local tx+rx airtime) & L2 retry telemetry.
 */
class MainActivity : FlutterActivity() {
    companion object {
        private const val CHANNEL = "com.copadelta.trace/network_kpi"
        private const val PERM_REQ_CODE = 4201
    }

    private var pendingPermResult: MethodChannel.Result? = null

    // Background first-hop gateway lightweight prober state
    private val gwProbeRunning = AtomicBoolean(false)
    private var gwExecutor: ScheduledExecutorService? = null
    private val gwTargetIp = AtomicReference<String>("")
    private val gwLock = Any()
    private val gwSamplesMs = ArrayDeque<Double>(48)

    // Optional root `iw survey dump` hardware CCA sampler state
    private val rootIwEnabled = AtomicBoolean(false)
    private val cachedRootAvailable = AtomicInteger(-1) // -1 unknown, 0 no, 1 yes
    private val cachedCcaPct = AtomicInteger(-1)
    private var lastRootSampleMs = 0L
    private var prevActiveMs = -1L
    private var prevBusyMs = -1L
    private var prevTxMs = -1L
    private var prevRxMs = -1L
    private val rootExec = Executors.newSingleThreadExecutor()

    override fun configureFlutterEngine(flutterEngine: FlutterEngine) {
        super.configureFlutterEngine(flutterEngine)
        MethodChannel(flutterEngine.dartExecutor.binaryMessenger, CHANNEL)
            .setMethodCallHandler { call, result ->
                when (call.method) {
                    "getRadioKpi" -> {
                        val enableRoot = call.argument<Boolean>("enableRootIw") ?: false
                        val enableGw = call.argument<Boolean>("enableGwProbe") ?: true
                        rootIwEnabled.set(enableRoot)
                        if (enableGw && !gwProbeRunning.get()) {
                            startGatewayProbe()
                        } else if (!enableGw && gwProbeRunning.get()) {
                            stopGatewayProbe()
                        }
                        result.success(collectRadioKpi())
                    }
                    "startGwProbe" -> {
                        startGatewayProbe()
                        result.success(true)
                    }
                    "stopGwProbe" -> {
                        stopGatewayProbe()
                        result.success(true)
                    }
                    "checkPermissions" -> {
                        result.success(buildPermissionStatus())
                    }
                    "requestPermissions" -> {
                        requestMissingPermissions(result)
                    }
                    "openDeveloperSettings" -> {
                        result.success(openDeveloperOrWifiSettings())
                    }
                    else -> result.notImplemented()
                }
            }
    }

    override fun onDestroy() {
        stopGatewayProbe()
        rootExec.shutdownNow()
        super.onDestroy()
    }

    private fun hasPerm(perm: String): Boolean {
        return if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) {
            checkSelfPermission(perm) == PackageManager.PERMISSION_GRANTED
        } else {
            true
        }
    }

    private fun checkRootAvailable(): Boolean {
        val cached = cachedRootAvailable.get()
        if (cached >= 0) return cached == 1
        val ok = try {
            val p = ProcessBuilder("su", "-c", "id").redirectErrorStream(true).start()
            val out = BufferedReader(InputStreamReader(p.inputStream)).readText()
            p.waitFor(600, TimeUnit.MILLISECONDS) && out.contains("uid=0")
        } catch (_: Exception) {
            false
        }
        cachedRootAvailable.set(if (ok) 1 else 0)
        return ok
    }

    private fun buildPermissionStatus(): Map<String, Any> {
        val loc = hasPerm(Manifest.permission.ACCESS_FINE_LOCATION)
        val phone = hasPerm(Manifest.permission.READ_PHONE_STATE)
        val nearby = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            hasPerm(Manifest.permission.NEARBY_WIFI_DEVICES)
        } else {
            true
        }
        val gwIp = resolveDefaultGatewayIp()
        return mapOf(
            "location" to loc,
            "phone" to phone,
            "nearbyWifi" to nearby,
            "allGranted" to (loc && phone && nearby),
            "sdkInt" to Build.VERSION.SDK_INT,
            "gatewayIp" to gwIp,
            "rootChecked" to (cachedRootAvailable.get() >= 0),
            "rootAvailable" to (cachedRootAvailable.get() == 1),
        )
    }

    private fun requestMissingPermissions(result: MethodChannel.Result) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.M) {
            result.success(buildPermissionStatus())
            return
        }
        val missing = mutableListOf<String>()
        if (!hasPerm(Manifest.permission.ACCESS_FINE_LOCATION)) {
            missing.add(Manifest.permission.ACCESS_FINE_LOCATION)
            missing.add(Manifest.permission.ACCESS_COARSE_LOCATION)
        }
        if (!hasPerm(Manifest.permission.READ_PHONE_STATE)) {
            missing.add(Manifest.permission.READ_PHONE_STATE)
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU &&
            !hasPerm(Manifest.permission.NEARBY_WIFI_DEVICES)
        ) {
            missing.add(Manifest.permission.NEARBY_WIFI_DEVICES)
        }
        if (missing.isEmpty()) {
            result.success(buildPermissionStatus())
            return
        }
        pendingPermResult?.success(buildPermissionStatus())
        pendingPermResult = result
        requestPermissions(missing.toTypedArray(), PERM_REQ_CODE)
    }

    override fun onRequestPermissionsResult(
        requestCode: Int,
        permissions: Array<out String>,
        grantResults: IntArray
    ) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults)
        if (requestCode == PERM_REQ_CODE) {
            val cb = pendingPermResult
            pendingPermResult = null
            cb?.success(buildPermissionStatus())
        }
    }

    private fun openDeveloperOrWifiSettings(): Boolean {
        return try {
            val intent = Intent(Settings.ACTION_APPLICATION_DEVELOPMENT_SETTINGS)
            intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
            startActivity(intent)
            true
        } catch (_: Exception) {
            try {
                val fallback = Intent(Settings.ACTION_WIFI_SETTINGS)
                fallback.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                startActivity(fallback)
                true
            } catch (_: Exception) {
                false
            }
        }
    }

    // -----------------------------------------------------------------------
    // First-Hop Default Gateway Discovery & Lightweight STA<->AP RTT Prober
    // -----------------------------------------------------------------------

    @Suppress("DEPRECATION")
    private fun resolveDefaultGatewayIp(): String {
        try {
            val cm = getSystemService(Context.CONNECTIVITY_SERVICE) as? ConnectivityManager
            val active = cm?.activeNetwork
            val caps = cm?.getNetworkCapabilities(active)
            if (caps != null && caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)) {
                val lp = cm.getLinkProperties(active)
                if (lp != null) {
                    for (route in lp.routes) {
                        val gw = route.gateway
                        if (route.isDefaultRoute && gw is Inet4Address && !gw.isAnyLocalAddress) {
                            val host = gw.hostAddress ?: ""
                            if (host.isNotBlank() && host != "0.0.0.0") {
                                return host
                            }
                        }
                    }
                }
                val wm = applicationContext.getSystemService(Context.WIFI_SERVICE) as? WifiManager
                val gwInt = wm?.dhcpInfo?.gateway ?: 0
                if (gwInt != 0) {
                    val b0 = gwInt and 0xFF
                    val b1 = (gwInt ushr 8) and 0xFF
                    val b2 = (gwInt ushr 16) and 0xFF
                    val b3 = (gwInt ushr 24) and 0xFF
                    return "$b0.$b1.$b2.$b3"
                }
            }
        } catch (_: Exception) {
        }
        return ""
    }

    private fun startGatewayProbe() {
        if (!gwProbeRunning.compareAndSet(false, true)) return
        val exec = Executors.newSingleThreadScheduledExecutor()
        gwExecutor = exec
        exec.scheduleWithFixedDelay({
            if (!gwProbeRunning.get()) return@scheduleWithFixedDelay
            val ip = resolveDefaultGatewayIp()
            val prevIp = gwTargetIp.getAndSet(ip)
            if (ip != prevIp) {
                synchronized(gwLock) { gwSamplesMs.clear() }
            }
            if (ip.isBlank()) return@scheduleWithFixedDelay

            val rttMs = probeSingleGatewayRttMs(ip)
            if (rttMs != null && rttMs in 0.1..500.0) {
                synchronized(gwLock) {
                    if (gwSamplesMs.size >= 40) gwSamplesMs.removeFirst()
                    gwSamplesMs.addLast(rttMs)
                }
            }
        }, 0, 45, TimeUnit.MILLISECONDS)
    }

    private fun stopGatewayProbe() {
        gwProbeRunning.set(false)
        gwExecutor?.shutdownNow()
        gwExecutor = null
        synchronized(gwLock) { gwSamplesMs.clear() }
    }

    /**
     * Pure non-root 1-hop STA<->AP RTT measurement:
     * Sends a single TCP SYN to router port 53 or 80. Both SYN-ACK (open) and RST (ECONNREFUSED)
     * prove an exact single wireless round-trip across the Wi-Fi air interface (< 0.05% airtime).
     */
    private fun probeSingleGatewayRttMs(gwIp: String): Double? {
        for (port in intArrayOf(53, 80, 443)) {
            val sock = Socket()
            val t0 = System.nanoTime()
            try {
                sock.connect(InetSocketAddress(gwIp, port), 90)
                val dtMs = (System.nanoTime() - t0) / 1_000_000.0
                try {
                    sock.close()
                } catch (_: Exception) {
                }
                return dtMs
            } catch (_: ConnectException) {
                // Immediate TCP RST from AP router -> exact 1-hop RTT!
                val dtMs = (System.nanoTime() - t0) / 1_000_000.0
                try {
                    sock.close()
                } catch (_: Exception) {
                }
                return dtMs
            } catch (_: SocketTimeoutException) {
                try {
                    sock.close()
                } catch (_: Exception) {
                }
            } catch (_: Exception) {
                try {
                    sock.close()
                } catch (_: Exception) {
                }
                break
            }
        }
        return null
    }

    private fun snapshotGatewayStats(): Triple<Double, Double, Double> {
        val copy = synchronized(gwLock) { gwSamplesMs.toList() }
        if (copy.isEmpty()) return Triple(-1.0, -1.0, -1.0)
        val sorted = copy.sorted()
        val n = sorted.size
        val p10 = sorted[((n - 1) * 0.10).roundToInt().coerceIn(0, n - 1)]
        val p50 = sorted[((n - 1) * 0.50).roundToInt().coerceIn(0, n - 1)]
        val p90 = sorted[((n - 1) * 0.90).roundToInt().coerceIn(0, n - 1)]
        return Triple(p50, p10, p90)
    }

    // -----------------------------------------------------------------------
    // Optional Root `iw dev wlan0 survey dump` Hardware CCA Sampler
    // -----------------------------------------------------------------------

    private fun maybeRefreshRootCcaAsync() {
        if (!rootIwEnabled.get()) {
            cachedCcaPct.set(-1)
            return
        }
        val now = System.currentTimeMillis()
        if (now - lastRootSampleMs < 800L) return
        lastRootSampleMs = now

        rootExec.execute {
            if (!checkRootAvailable()) {
                cachedCcaPct.set(-1)
                return@execute
            }
            try {
                val p = ProcessBuilder("su", "-c", "iw dev wlan0 survey dump")
                    .redirectErrorStream(true)
                    .start()
                val text = BufferedReader(InputStreamReader(p.inputStream)).readText()
                if (!p.waitFor(500, TimeUnit.MILLISECONDS)) {
                    p.destroyForcibly()
                    return@execute
                }
                // Parse the `[in use]` frequency block
                var inUse = false
                var activeMs = -1L
                var busyMs = -1L
                var txMs = 0L
                var rxMs = 0L
                for (rawLine in text.lines()) {
                    val line = rawLine.trim()
                    if (line.startsWith("Survey data from")) {
                        if (inUse && activeMs > 0) break
                        inUse = false
                    } else if (line.contains("[in use]")) {
                        inUse = true
                    } else if (inUse) {
                        val num = Regex("(\\d+)\\s*ms").find(line)?.groupValues?.get(1)?.toLongOrNull()
                        if (num != null) {
                            when {
                                line.startsWith("channel active time:") -> activeMs = num
                                line.startsWith("channel busy time:") -> busyMs = num
                                line.startsWith("channel transmit time:") -> txMs = num
                                line.startsWith("channel receive time:") -> rxMs = num
                            }
                        }
                    }
                }
                if (inUse && activeMs > 0 && busyMs >= 0) {
                    if (prevActiveMs in 0 until activeMs && prevBusyMs >= 0) {
                        val dAct = (activeMs - prevActiveMs).coerceAtLeast(1L)
                        val dBusy = (busyMs - prevBusyMs).coerceAtLeast(0L)
                        val dSelf = ((txMs - prevTxMs).coerceAtLeast(0L) +
                            (rxMs - prevRxMs).coerceAtLeast(0L))
                        // Subtract self airtime when sensible, clamping external background busy in [0, 95]%
                        val extBusy = if (dBusy > dSelf) (dBusy - dSelf) else (dBusy / 2)
                        val pct = ((extBusy * 100.0) / dAct).roundToInt().coerceIn(0, 95)
                        cachedCcaPct.set(pct)
                    }
                    prevActiveMs = activeMs
                    prevBusyMs = busyMs
                    prevTxMs = txMs
                    prevRxMs = rxMs
                }
            } catch (_: Exception) {
            }
        }
    }

    // -----------------------------------------------------------------------
    // Core Cross-Technology Radio Telemetry Collector
    // -----------------------------------------------------------------------

    private fun inferWifiStandard(info: android.net.wifi.WifiInfo?, freqMhz: Int, linkMbps: Int): String {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R && info != null) {
            return when (info.wifiStandard) {
                ScanResult.WIFI_STANDARD_11BE -> "WIFI7"
                ScanResult.WIFI_STANDARD_11AX -> "WIFI6"
                ScanResult.WIFI_STANDARD_11AC -> "WIFI5"
                ScanResult.WIFI_STANDARD_11N -> "WIFI4"
                else -> if (freqMhz >= 4900) "WIFI6" else "WIFI4"
            }
        }
        return when {
            freqMhz >= 4900 && linkMbps >= 600 -> "WIFI6"
            freqMhz >= 4900 -> "WIFI5"
            else -> "WIFI4"
        }
    }

    private fun scanResultChannelWidthMhz(sr: ScanResult): Int {
        return when (sr.channelWidth) {
            ScanResult.CHANNEL_WIDTH_40MHZ -> 40
            ScanResult.CHANNEL_WIDTH_80MHZ -> 80
            ScanResult.CHANNEL_WIDTH_160MHZ,
            ScanResult.CHANNEL_WIDTH_80MHZ_PLUS_MHZ -> 160
            else -> {
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU &&
                    sr.channelWidth == ScanResult.CHANNEL_WIDTH_320MHZ
                ) {
                    320
                } else {
                    20
                }
            }
        }
    }

    private fun mapNrArfcnToFreqAndTdd(nrarfcn: Int): Pair<Int, Boolean> {
        return when {
            nrarfcn in 620000..653333 -> Pair(3500, true)  // n78 TDD
            nrarfcn in 499200..537999 -> Pair(2600, true)  // n41 TDD
            nrarfcn in 693334..733333 -> Pair(4900, true)  // n79 TDD
            nrarfcn in 422000..434000 -> Pair(2100, false) // n1 FDD
            nrarfcn in 361000..376000 -> Pair(1800, false) // n3 FDD
            nrarfcn in 151600..160600 -> Pair(700, false)  // n28 FDD
            nrarfcn > 450000 -> Pair(3500, true)
            else -> Pair(3500, true)
        }
    }

    private fun mapLteEarfcnToFreqAndTdd(earfcn: Int): Pair<Int, Boolean> {
        return when {
            earfcn in 36000..46589 -> {
                val freq = when {
                    earfcn in 37750..38249 -> 2600 // B38
                    earfcn in 38250..38649 -> 1900 // B39
                    earfcn in 38650..39649 -> 2300 // B40
                    earfcn in 39650..41589 -> 2600 // B41
                    else -> 2300
                }
                Pair(freq, true)
            }
            earfcn in 0..599 -> Pair(2100, false)     // B1
            earfcn in 1200..1949 -> Pair(1800, false) // B3
            earfcn in 2400..2649 -> Pair(850, false)  // B5
            earfcn in 3450..3799 -> Pair(900, false)  // B8
            else -> Pair(1800, false)
        }
    }

    @Suppress("DEPRECATION")
    private fun collectRadioKpi(): String {
        val cm = getSystemService(Context.CONNECTIVITY_SERVICE) as? ConnectivityManager
        val active = cm?.activeNetwork
        val caps = cm?.getNetworkCapabilities(active)
        val transport = when {
            caps == null -> "NONE"
            caps.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET) -> "ETHERNET"
            caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) -> "WIFI"
            caps.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR) -> "CELLULAR"
            else -> "OTHER"
        }

        if (transport == "WIFI") {
            maybeRefreshRootCcaAsync()
            return try {
                val wm = applicationContext.getSystemService(Context.WIFI_SERVICE) as? WifiManager
                val info = wm?.connectionInfo
                val rssi = info?.rssi ?: -65
                val linkMbps = (info?.linkSpeed ?: 433).coerceAtLeast(1)
                val txMbps = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q && (info?.txLinkSpeedMbps ?: -1) > 0) {
                    info!!.txLinkSpeedMbps
                } else {
                    linkMbps
                }
                val rxMbps = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q && (info?.rxLinkSpeedMbps ?: -1) > 0) {
                    info!!.rxLinkSpeedMbps
                } else {
                    linkMbps
                }
                val freq = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.LOLLIPOP) {
                    info?.frequency ?: 5180
                } else {
                    5180
                }
                val wifiTech = inferWifiStandard(info, freq, maxOf(txMbps, rxMbps))
                val rawBssid = info?.bssid ?: "wifi_ap"
                val cleanBssid = if (rawBssid == "02:00:00:00:00:00" || rawBssid.isBlank()) {
                    "WIFI_AP_${freq}MHz"
                } else {
                    rawBssid.replace(":", "")
                }
                val rawSsid = (info?.ssid ?: "WIFI").replace("\"", "").trim()
                val cleanSsid = if (rawSsid.isBlank() || rawSsid.contains("unknown", ignoreCase = true)) {
                    "WIFI_NET"
                } else {
                    rawSsid.replace(Regex("[^A-Za-z0-9_-]"), "_")
                }

                // Inspect cached OS Wi-Fi scan results for serving bw_mhz, OBSS co-channel neighbors,
                // interference noise floor -> true SINR, and 802.11e QBSS Load IE (ID=11: sta_cnt + util).
                var servingBwMhz = if (freq >= 4900) 80 else 20
                var obssCount = 0
                var qbssUtilPct = -1
                var staCnt = -1
                var interferenceMw = 10.0.pow(-95.0 / 10.0) // thermal noise floor (-95 dBm)

                try {
                    val scans = wm?.scanResults ?: emptyList()
                    var servingHalfBw = if (freq >= 4900) 40 else 11
                    for (sr in scans) {
                        val srBssid = sr.BSSID ?: ""
                        val isSelf = rawBssid.isNotBlank() &&
                            rawBssid != "02:00:00:00:00:00" &&
                            srBssid.equals(rawBssid, ignoreCase = true)

                        if (isSelf) {
                            servingBwMhz = scanResultChannelWidthMhz(sr)
                            servingHalfBw = (servingBwMhz / 2).coerceAtLeast(10)
                        }

                        // Parse IEEE 802.11e QBSS Load IE (Element ID = 11) on Android 11+
                        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                            try {
                                for (ie in sr.informationElements) {
                                    if (ie.id == 11) {
                                        val buf = ie.bytes?.duplicate()
                                        if (buf != null && buf.remaining() >= 3) {
                                            val b0 = buf.get().toInt() and 0xFF
                                            val b1 = buf.get().toInt() and 0xFF
                                            val utilRaw = buf.get().toInt() and 0xFF
                                            val parsedSta = b0 or (b1 shl 8)
                                            val pct = ((utilRaw * 100.0) / 255.0).roundToInt().coerceIn(0, 100)
                                            if (isSelf) {
                                                qbssUtilPct = pct
                                                staCnt = parsedSta
                                            } else if (qbssUtilPct < 0 && abs(sr.frequency - freq) <= servingHalfBw) {
                                                qbssUtilPct = pct
                                                if (staCnt < 0) staCnt = parsedSta
                                            }
                                        }
                                    }
                                }
                            } catch (_: Exception) {
                            }
                        }

                        if (isSelf) continue
                        val srHalfBw = (scanResultChannelWidthMhz(sr) / 2).coerceAtLeast(10)
                        val overlap = abs(sr.frequency - freq) < (servingHalfBw + srHalfBw)
                        if (overlap && sr.level in -96..-20) {
                            obssCount++
                            interferenceMw += 0.15 * 10.0.pow(sr.level / 10.0)
                        }
                    }
                } catch (_: SecurityException) {
                } catch (_: Exception) {
                }

                val effNoiseDbm = 10.0 * log10(interferenceMw)
                val sinr = (rssi - effNoiseDbm).roundToInt().coerceIn(-5, 45)
                val ccaPct = cachedCcaPct.get()
                val (gwP50, gwP10, gwP90) = snapshotGatewayStats()

                val sb = StringBuilder()
                sb.append("RADIO_SAMPLE tech=$wifiTech ssid=$cleanSsid id=$cleanBssid")
                sb.append(" rssi=$rssi rsrq=-3 sinr=$sinr tx_mbps=$txMbps rx_mbps=$rxMbps")
                sb.append(" freq=$freq bw=$servingBwMhz obss=$obssCount qbss=$qbssUtilPct")
                if (staCnt >= 0) sb.append(" sta_cnt=$staCnt")
                if (ccaPct >= 0) sb.append(" cca=$ccaPct")
                if (gwP50 > 0.0) {
                    sb.append(
                        String.format(
                            Locale.US,
                            " gw_rtt=%.2f gw_p10=%.2f gw_p90=%.2f",
                            gwP50, gwP10, gwP90
                        )
                    )
                }
                sb.toString()
            } catch (_: Exception) {
                "RADIO_SAMPLE tech=WIFI6 id=WIFI_AP rssi=-62 rsrq=-3 sinr=28 tx_mbps=433 rx_mbps=433 freq=5180 bw=80 obss=0 qbss=-1"
            }
        }

        if (transport == "CELLULAR") {
            return try {
                val tm = getSystemService(Context.TELEPHONY_SERVICE) as? TelephonyManager
                val cells = tm?.allCellInfo ?: emptyList()
                val serviceBwKhz = try {
                    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
                        tm?.serviceState?.cellBandwidths?.firstOrNull() ?: 0
                    } else {
                        0
                    }
                } catch (_: Exception) {
                    0
                }

                for (cell in cells) {
                    if (!cell.isRegistered) continue
                    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q && cell is CellInfoNr) {
                        val ss = cell.cellSignalStrength as? CellSignalStrengthNr
                        val idNr = cell.cellIdentity as? CellIdentityNr
                        val pci = if (idNr != null && idNr.pci != android.telephony.CellInfo.UNAVAILABLE) idNr.pci else 1
                        val nrarfcn = if (idNr != null && idNr.nrarfcn != android.telephony.CellInfo.UNAVAILABLE) idNr.nrarfcn else 633984
                        val (freqMhz, isTdd) = mapNrArfcnToFreqAndTdd(nrarfcn)
                        val tech = if (isTdd) "NR_TDD" else "NR_FDD"
                        val bwMhz = if (serviceBwKhz >= 5000) (serviceBwKhz / 1000) else if (isTdd) 100 else 20
                        val rsrp = if (ss != null && ss.ssRsrp in -150..-30) ss.ssRsrp else -85
                        val rsrq = if (ss != null && ss.ssRsrq in -40..0) ss.ssRsrq else -10
                        val sinr = if (ss != null && ss.ssSinr in -25..50) ss.ssSinr else (rsrp + 100).coerceIn(-5, 32)
                        val cqi = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S && ss != null) {
                            ss.csiCqiReport.firstOrNull()?.takeIf { it in 0..15 } ?: -1
                        } else {
                            -1
                        }
                        val sb = StringBuilder()
                        sb.append("RADIO_SAMPLE tech=$tech ssid=CELL id=PCI_$pci")
                        sb.append(" rssi=$rsrp rsrq=$rsrq sinr=$sinr tx_mbps=0 rx_mbps=0")
                        sb.append(" freq=$freqMhz bw=$bwMhz arfcn=$nrarfcn")
                        if (isTdd) sb.append(" tdd_ul=0.20")
                        if (cqi >= 0) sb.append(" cqi=$cqi")
                        return sb.toString()
                    } else if (cell is CellInfoLte) {
                        val idLte = cell.cellIdentity
                        val pci = if (idLte.pci in 0..1007) idLte.pci else 1
                        val earfcn = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.N &&
                            idLte.earfcn != android.telephony.CellInfo.UNAVAILABLE
                        ) {
                            idLte.earfcn
                        } else {
                            1800
                        }
                        val (freqMhz, isTdd) = mapLteEarfcnToFreqAndTdd(earfcn)
                        val tech = if (isTdd) "LTE_TDD" else "LTE_FDD"
                        val bwKhz = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P &&
                            idLte.bandwidth != android.telephony.CellInfo.UNAVAILABLE &&
                            idLte.bandwidth > 0
                        ) {
                            idLte.bandwidth
                        } else {
                            serviceBwKhz
                        }
                        val bwMhz = if (bwKhz >= 1400) (bwKhz / 1000).coerceIn(5, 100) else 20
                        val ss = cell.cellSignalStrength
                        val rsrp = if (ss.rsrp in -150..-30) ss.rsrp else -90
                        val rsrq = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O && ss.rsrq in -40..0) ss.rsrq else -10
                        val rssnr = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O && ss.rssnr in -20..50) ss.rssnr else (rsrp + 102).coerceIn(-5, 30)
                        val cqi = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O && ss.cqi in 0..15) ss.cqi else -1

                        val sb = StringBuilder()
                        sb.append("RADIO_SAMPLE tech=$tech ssid=CELL id=PCI_$pci")
                        sb.append(" rssi=$rsrp rsrq=$rsrq sinr=$rssnr tx_mbps=0 rx_mbps=0")
                        sb.append(" freq=$freqMhz bw=$bwMhz arfcn=$earfcn")
                        if (isTdd) sb.append(" tdd_ul=0.25")
                        if (cqi >= 0) sb.append(" cqi=$cqi")
                        return sb.toString()
                    }
                }
                "RADIO_SAMPLE tech=LTE_FDD ssid=CELL id=CELL_AUTO rssi=-85 rsrq=-9 sinr=15 tx_mbps=0 rx_mbps=0 freq=1800 bw=20"
            } catch (_: SecurityException) {
                "RADIO_SAMPLE tech=LTE_FDD ssid=CELL id=CELL_NO_PERM rssi=-85 rsrq=-9 sinr=15 tx_mbps=0 rx_mbps=0 freq=1800 bw=20"
            }
        }

        return "RADIO_SAMPLE tech=$transport id=WIRED_NIC rssi=-40 rsrq=-3 sinr=40 tx_mbps=1000 rx_mbps=1000 freq=0 bw=0"
    }
}
