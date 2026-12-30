package com.cranibox.android

import android.content.Context
import android.net.ConnectivityManager
import android.net.Network
import android.net.NetworkCapabilities
import com.cranibox.android.api.Device
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.asStateFlow

enum class VpnWarningLevel { NONE, ACTIVE, DETOUR }

data class VpnAdvisory(
    val level: VpnWarningLevel,
    val worstRttMs: Long? = null,
    val affectedPeerName: String? = null,
)

/**
 * Assesses whether an active Android VPN covering this app is likely detouring CraniBox traffic.
 *
 * When a user adds `com.cranibox.node` to the VPN client's per-app bypass list, Android excludes
 * `TRANSPORT_VPN` from this app's default network, so [vpnActiveForApp] becomes false and no
 * warning is shown.
 */
fun assessVpnDetour(vpnActiveForApp: Boolean, devices: List<Device>): VpnAdvisory {
    if (!vpnActiveForApp) return VpnAdvisory(VpnWarningLevel.NONE)
    val remoteOnline = devices.filter { !it.isThis && it.online }
    val worstSlow = remoteOnline
        .filter { (it.rttMs ?: 0L) >= VPN_DETOUR_RTT_MS }
        .maxByOrNull { it.rttMs ?: 0L }
    if (worstSlow != null) {
        return VpnAdvisory(
            level = VpnWarningLevel.DETOUR,
            worstRttMs = worstSlow.rttMs,
            affectedPeerName = worstSlow.name.ifBlank { worstSlow.nodeId },
        )
    }
    val relayed = remoteOnline.firstOrNull {
        it.path.equals("relay", ignoreCase = true) && it.via?.startsWith("device:") != true
    }
    if (relayed != null) {
        return VpnAdvisory(
            level = VpnWarningLevel.DETOUR,
            worstRttMs = relayed.rttMs,
            affectedPeerName = relayed.name.ifBlank { relayed.nodeId },
        )
    }
    return VpnAdvisory(VpnWarningLevel.ACTIVE)
}

const val VPN_DETOUR_RTT_MS: Long = 220L

class VpnMonitor(context: Context) {
    private val connectivity = context.getSystemService(ConnectivityManager::class.java)
    private val mutableVpnActive = MutableStateFlow(false)
    val vpnActive = mutableVpnActive.asStateFlow()

    private val mutableDismissed = MutableStateFlow(false)
    val dismissed = mutableDismissed.asStateFlow()

    private val callback = object : ConnectivityManager.NetworkCallback() {
        override fun onAvailable(network: Network) = refresh()
        override fun onLost(network: Network) = refresh()
        override fun onCapabilitiesChanged(network: Network, caps: NetworkCapabilities) {
            update(caps.hasTransport(NetworkCapabilities.TRANSPORT_VPN))
        }
    }

    init {
        refresh()
        runCatching { connectivity?.registerDefaultNetworkCallback(callback) }
    }

    fun refresh() {
        val active = connectivity?.activeNetwork
        val caps = active?.let { runCatching { connectivity.getNetworkCapabilities(it) }.getOrNull() }
        update(caps?.hasTransport(NetworkCapabilities.TRANSPORT_VPN) == true)
    }

    fun dismissBanner() {
        mutableDismissed.value = true
    }

    private fun update(isVpn: Boolean) {
        val prev = mutableVpnActive.value
        mutableVpnActive.value = isVpn
        if (!isVpn || !prev) {
            // Reset banner dismissal when VPN turns off or turns back on.
            mutableDismissed.value = false
        }
    }
}
