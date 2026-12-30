package com.cranibox.android

import com.cranibox.android.api.Device
import kotlin.test.Test
import kotlin.test.assertEquals
import kotlin.test.assertNull

class VpnMonitorTest {
    private fun device(
        id: String,
        name: String,
        online: Boolean = true,
        path: String = "direct",
        rttMs: Long? = 45,
        via: String? = null,
        isThis: Boolean = false,
    ) = Device(
        nodeId = id,
        name = name,
        online = online,
        path = path,
        rttMs = rttMs,
        via = via,
        badges = if (isThis) listOf("this") else emptyList(),
    )

    @Test
    fun noWarningWhenVpnNotActiveForApp() {
        val peers = listOf(device("n1", "Mac Mini", path = "direct", rttMs = 560))
        val result = assessVpnDetour(vpnActiveForApp = false, devices = peers)
        assertEquals(VpnWarningLevel.NONE, result.level)
        assertNull(result.worstRttMs)
    }

    @Test
    fun activeWarningWhenVpnEnabledWithoutSlowPeers() {
        val peers = listOf(
            device("self", "OPPO", isThis = true, rttMs = 999),
            device("n1", "MacBook Pro", path = "direct", rttMs = 12),
            device("n2", "Offline PC", online = false, path = "direct", rttMs = 800),
        )
        val result = assessVpnDetour(vpnActiveForApp = true, devices = peers)
        assertEquals(VpnWarningLevel.ACTIVE, result.level)
        assertNull(result.affectedPeerName)
    }

    @Test
    fun detourWarningWhenVpnEnabledAndPeerHasHighDirectRtt() {
        val peers = listOf(
            device("n1", "MacBook Pro", path = "direct", rttMs = 18),
            device("n2", "Mac Mini", path = "direct", rttMs = 554),
            device("n3", "WIN-FNOS", path = "direct", rttMs = 420),
        )
        val result = assessVpnDetour(vpnActiveForApp = true, devices = peers)
        assertEquals(VpnWarningLevel.DETOUR, result.level)
        assertEquals(554L, result.worstRttMs)
        assertEquals("Mac Mini", result.affectedPeerName)
    }

    @Test
    fun detourWarningWhenVpnEnabledAndPeerStuckOnPublicRelay() {
        val peers = listOf(
            device("n1", "Mac Mini", path = "relay", rttMs = 180, via = "aps1-1.relay.n0.iroh.link"),
        )
        val result = assessVpnDetour(vpnActiveForApp = true, devices = peers)
        assertEquals(VpnWarningLevel.DETOUR, result.level)
        assertEquals("Mac Mini", result.affectedPeerName)
    }

    @Test
    fun fastDeviceHopDoesNotTriggerFalseDetourBeyondActiveNotice() {
        val peers = listOf(
            device("n1", "Mac Mini", path = "relay", rttMs = 61, via = "device:node-mbp"),
        )
        val result = assessVpnDetour(vpnActiveForApp = true, devices = peers)
        assertEquals(VpnWarningLevel.ACTIVE, result.level)
    }
}
