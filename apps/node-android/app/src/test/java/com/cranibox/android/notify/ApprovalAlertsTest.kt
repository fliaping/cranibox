package com.cranibox.android.notify

import com.cranibox.android.api.AccessOperation
import com.cranibox.android.api.AccessRequest
import com.cranibox.android.api.ApprovalCard
import com.cranibox.android.api.RemoteDevice
import com.cranibox.android.api.RemotePending
import kotlin.test.Test
import kotlin.test.assertEquals
import kotlin.test.assertTrue

class ApprovalAlertsTest {
    @Test fun keepsOnlyActionableAlertsAndOmitsPrivateDetails() {
        val queue = ApprovalAlerts()
        val card = ApprovalCard("pair", "pairing", detail = "private code", expiresAt = 5)
        val request = AccessRequest("id", name = "Laptop", capability = "exec", expiresAt = 8,
            operation = AccessOperation(summary = "sensitive command"))
        val peers = listOf("A", "B").map { RemoteDevice(it, it, online = true, requests = listOf(RemotePending(request))) }
        val first = queue.active(listOf(card), listOf(request), peers, 1)
        assertEquals(listOf("核对新设备", "Laptop · 命令", "A · 命令", "B · 命令"), first.values.toList())
        val offline = listOf(peers.first().copy(online = false, requests = emptyList()), peers.last().copy(requests = emptyList()))
        assertEquals(mapOf("remote:A:id" to "A · 命令"), queue.active(listOf(card), emptyList(), offline, 5))
        assertTrue(queue.active(listOf(card), listOf(request), offline, 8).isEmpty())
    }
}
