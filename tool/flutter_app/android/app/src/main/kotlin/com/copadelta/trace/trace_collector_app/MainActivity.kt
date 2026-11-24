package com.copadelta.trace.trace_collector_app

import android.content.Context
import android.net.ConnectivityManager
import android.net.NetworkCapabilities
import android.os.Build
import android.telephony.CellInfoLte
import android.telephony.CellInfoNr
import android.telephony.CellSignalStrengthNr
import android.telephony.TelephonyManager
import io.flutter.embedding.android.FlutterActivity
import io.flutter.embedding.engine.FlutterEngine
import io.flutter.plugin.common.MethodChannel

/**
 * Android native bridge for extracting physical cellular (5G NR / 4G LTE PCI & RSRP),
 * Wi-Fi, and USB Ethernet transport state to annotate Lines v2 CSV `comment` rows.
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

    private fun collectRadioKpi(): String {
        val cm = getSystemService(Context.CONNECTIVITY_SERVICE) as? ConnectivityManager
        val active = cm?.activeNetwork
        val caps = cm?.getNetworkCapabilities(active)
        val transport = when {
            caps == null -> "NONE"
            caps.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET) -> "USB_ETHERNET"
            caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) -> "WIFI"
            caps.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR) -> "CELLULAR"
            else -> "OTHER"
        }

        if (transport != "CELLULAR") {
            return "transport=$transport"
        }

        return try {
            val tm = getSystemService(Context.TELEPHONY_SERVICE) as? TelephonyManager
            val cells = tm?.allCellInfo ?: emptyList()
            for (cell in cells) {
                if (!cell.isRegistered) continue
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q && cell is CellInfoNr) {
                    val ss = cell.cellSignalStrength as? CellSignalStrengthNr
                    val rsrp = ss?.ssRsrp ?: -999
                    val sinr = ss?.ssSinr ?: -999
                    return "5G_NR rsrp=${rsrp}dBm sinr=${sinr}dB"
                } else if (cell is CellInfoLte) {
                    val pci = cell.cellIdentity.pci
                    val rsrp = cell.cellSignalStrength.rsrp
                    return "4G_LTE pci=$pci rsrp=${rsrp}dBm"
                }
            }
            "transport=CELLULAR"
        } catch (_: SecurityException) {
            "transport=CELLULAR"
        }
    }
}
