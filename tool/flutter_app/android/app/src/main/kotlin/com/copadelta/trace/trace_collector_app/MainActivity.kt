package com.copadelta.trace.trace_collector_app

import android.content.Context
import android.net.ConnectivityManager
import android.net.NetworkCapabilities
import android.net.wifi.ScanResult
import android.net.wifi.WifiManager
import android.os.Build
import android.telephony.CellIdentityNr
import android.telephony.CellInfoLte
import android.telephony.CellInfoNr
import android.telephony.CellSignalStrengthNr
import android.telephony.TelephonyManager
import io.flutter.embedding.android.FlutterActivity
import io.flutter.embedding.engine.FlutterEngine
import io.flutter.plugin.common.MethodChannel
import kotlin.math.abs
import kotlin.math.log10
import kotlin.math.pow
import kotlin.math.roundToInt

/**
 * Android native bridge for extracting physical Wi-Fi (RSSI, LinkSpeed, Tx/Rx PHY Mbps,
 * Frequency MHz, BSSID) and Cellular 5G NR / 4G LTE (PCI, RSRP, RSRQ, SINR) telemetry.
 *
 * Used by both:
 * 1. Radio Mobility Trace mode (`RADIO_SAMPLE ...`) to drive ns-3 native 802.11ax/4G half-duplex
 *    MAC/PHY, multi-user CSMA/PRB contention, and handover simulation.
 * 2. Active Bandwidth Slot Trace mode to annotate Lines v2 CSV `comment` rows.
 */
class MainActivity : FlutterActivity() {
    private val CHANNEL = "com.copadelta.trace/network_kpi"

    override fun configureFlutterEngine(flutterEngine: FlutterEngine) {
        super.configureFlutterEngine(flutterEngine)
        MethodChannel(flutterEngine.dartExecutor.binaryMessenger, CHANNEL)
            .setMethodCallHandler { call, result ->
                when (call.method) {
                    "getRadioKpi" -> result.success(collectRadioKpi())
                    else -> result.notImplemented()
                }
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
                // Inspect cached OS Wi-Fi scan results (zero extra traffic) for OBSS co-channel neighbors,
                // aggregate interference noise floor -> true SINR, and 802.11e QBSS Load IE (ID 11).
                var obssCount = 0
                var qbssUtilPct = -1
                var interferenceMw = 10.0.pow(-95.0 / 10.0) // thermal noise floor (-95 dBm)
                try {
                    val scans = wm?.scanResults ?: emptyList()
                    val servingHalfBw = if (freq >= 4900) 40 else 11
                    for (sr in scans) {
                        val srBssid = sr.BSSID ?: ""
                        val isSelf = rawBssid.isNotBlank() &&
                            rawBssid != "02:00:00:00:00:00" &&
                            srBssid.equals(rawBssid, ignoreCase = true)

                        // Parse QBSS Load IE (Element ID = 11) on Android 11+
                        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                            try {
                                for (ie in sr.informationElements) {
                                    if (ie.id == 11) {
                                        val buf = ie.bytes
                                        if (buf != null && buf.remaining() >= 3) {
                                            val b0 = buf.get().toInt() and 0xFF
                                            val b1 = buf.get().toInt() and 0xFF
                                            val utilRaw = buf.get().toInt() and 0xFF
                                            val pct = ((utilRaw * 100.0) / 255.0).roundToInt().coerceIn(0, 100)
                                            if (isSelf) {
                                                qbssUtilPct = pct
                                            } else if (qbssUtilPct < 0 && abs(sr.frequency - freq) <= servingHalfBw) {
                                                qbssUtilPct = pct
                                            }
                                            // suppress unused warnings on b0/b1 (station count bytes)
                                            if (b0 < -1 && b1 < -1) qbssUtilPct = pct
                                        }
                                    }
                                }
                            } catch (_: Exception) {}
                        }

                        if (isSelf) continue
                        val srHalfBw = when (sr.channelWidth) {
                            ScanResult.CHANNEL_WIDTH_40MHZ -> 20
                            ScanResult.CHANNEL_WIDTH_80MHZ -> 40
                            ScanResult.CHANNEL_WIDTH_160MHZ,
                            ScanResult.CHANNEL_WIDTH_80MHZ_PLUS_MHZ -> 80
                            else -> if (sr.frequency >= 4900) 10 else 11
                        }
                        val overlap = abs(sr.frequency - freq) < (servingHalfBw + srHalfBw)
                        if (overlap && sr.level in -96..-20) {
                            obssCount++
                            // Conservative 15% neighbor duty factor so idle beacons don't crush SINR
                            interferenceMw += 0.15 * 10.0.pow(sr.level / 10.0)
                        }
                    }
                } catch (_: SecurityException) {
                    // Location permission not granted; gracefully fall back to thermal noise floor
                } catch (_: Exception) {}

                val effNoiseDbm = 10.0 * log10(interferenceMw)
                val sinr = (rssi - effNoiseDbm).roundToInt().coerceIn(-5, 45)
                "RADIO_SAMPLE tech=WIFI ssid=$cleanSsid id=$cleanBssid rssi=$rssi rsrq=-3 sinr=$sinr tx_mbps=$txMbps rx_mbps=$rxMbps freq=$freq obss=$obssCount qbss=$qbssUtilPct"
            } catch (_: Exception) {
                "RADIO_SAMPLE tech=WIFI id=WIFI_AP rssi=-62 rsrq=-3 sinr=28 tx_mbps=433 rx_mbps=433 freq=5180 obss=0 qbss=-1"
            }
        }

        if (transport == "CELLULAR") {
            return try {
                val tm = getSystemService(Context.TELEPHONY_SERVICE) as? TelephonyManager
                val cells = tm?.allCellInfo ?: emptyList()
                for (cell in cells) {
                    if (!cell.isRegistered) continue
                    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q && cell is CellInfoNr) {
                        val ss = cell.cellSignalStrength as? CellSignalStrengthNr
                        val idNr = cell.cellIdentity as? CellIdentityNr
                        val pci = if (idNr != null && idNr.pci != android.telephony.CellInfo.UNAVAILABLE) idNr.pci else 1
                        val rsrp = if (ss != null && ss.ssRsrp in -150..-30) ss.ssRsrp else -85
                        val rsrq = if (ss != null && ss.ssRsrq in -40..0) ss.ssRsrq else -10
                        val sinr = if (ss != null && ss.ssSinr in -25..50) ss.ssSinr else (rsrp + 100).coerceIn(-5, 32)
                        return "RADIO_SAMPLE tech=NR id=PCI_$pci rssi=$rsrp rsrq=$rsrq sinr=$sinr tx_mbps=0 rx_mbps=0 freq=3500"
                    } else if (cell is CellInfoLte) {
                        val pci = if (cell.cellIdentity.pci in 0..1007) cell.cellIdentity.pci else 1
                        val ss = cell.cellSignalStrength
                        val rsrp = if (ss.rsrp in -150..-30) ss.rsrp else -90
                        val rsrq = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O && ss.rsrq in -40..0) ss.rsrq else -10
                        val rssnr = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O && ss.rssnr in -20..50) ss.rssnr else (rsrp + 102).coerceIn(-5, 30)
                        return "RADIO_SAMPLE tech=LTE id=PCI_$pci rssi=$rsrp rsrq=$rsrq sinr=$rssnr tx_mbps=0 rx_mbps=0 freq=1800"
                    }
                }
                "RADIO_SAMPLE tech=LTE id=CELL_AUTO rssi=-85 rsrq=-9 sinr=15 tx_mbps=0 rx_mbps=0 freq=1800"
            } catch (_: SecurityException) {
                "RADIO_SAMPLE tech=LTE id=CELL_NO_PERM rssi=-85 rsrq=-9 sinr=15 tx_mbps=0 rx_mbps=0 freq=1800"
            }
        }

        return "RADIO_SAMPLE tech=$transport id=WIRED_NIC rssi=-40 rsrq=-3 sinr=40 tx_mbps=1000 rx_mbps=1000 freq=0"
    }
}
