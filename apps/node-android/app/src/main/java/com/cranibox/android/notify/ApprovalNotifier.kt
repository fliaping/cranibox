package com.cranibox.android.notify

import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.content.Context
import android.content.Intent
import android.app.Notification
import com.cranibox.android.MainActivity
import com.cranibox.android.R
import com.cranibox.android.api.AccessRequest
import com.cranibox.android.api.ApprovalCard
import com.cranibox.android.api.Copy
import com.cranibox.android.api.RemoteDevice

// A notification carries only a device and a category. Commands, pairing codes,
// tool arguments and recovery details stay inside the unlocked approval sheet.
internal class ApprovalAlerts(private val english: Boolean = false) {
    private var peers = emptyMap<String, List<AccessRequest>>()

    fun active(cards: List<ApprovalCard>, local: List<AccessRequest>, devices: List<RemoteDevice>, now: Long): Map<String, String> {
        val alerts = linkedMapOf<String, String>()
        for (card in cards) {
            if (card.expiresAt == null || card.expiresAt > now) alerts["inbox:${card.id}"] = Copy.approvalTitle(card.kind, english)
        }
        for (request in local) {
            if (request.expiresAt > now) alerts["access:${request.id}"] = label(request.name, request)
        }
        // Carry an unreachable device only until its original requests expire.
        peers = devices.associate { device ->
            val requests = if (device.online && device.error == null) {
                device.requests.map { it.request }
            } else {
                peers[device.node].orEmpty()
            }
            val active = requests.filter { it.expiresAt > now }
            for (request in active) {
                alerts["remote:${device.node}:${request.id}"] = label(device.name, request)
            }
            device.node to active
        }
        return alerts
    }

    private fun label(device: String, request: AccessRequest) =
        listOf(device, Copy.capabilityName(request.capability, english)).filter { it.isNotBlank() }.joinToString(" · ")
}

class ApprovalNotifier(private val context: Context) {
    private val manager = context.getSystemService(NotificationManager::class.java)
    private fun newAlerts() = ApprovalAlerts(context.resources.configuration.locales[0].language == "en")
    private var alerts = newAlerts()
    private var posted = emptyMap<String, String>()

    init {
        manager.createNotificationChannel(
            NotificationChannel(CHANNEL, context.getString(R.string.channel_approvals), NotificationManager.IMPORTANCE_HIGH)
                .apply { description = context.getString(R.string.channel_approvals_desc) },
        )
    }

    @Synchronized
    fun reset() {
        alerts = newAlerts()
        posted = emptyMap()
        manager.cancel(ID)
    }

    @Synchronized
    fun publish(cards: List<ApprovalCard>, local: List<AccessRequest>, devices: List<RemoteDevice>) {
        val current = alerts.active(cards, local, devices, System.currentTimeMillis() / 1000)
        if (!enabled(context)) {
            posted = emptyMap()
            return
        }
        if (current == posted) return
        val fresh = current.keys.any { it !in posted }
        if (!fresh && (current.isEmpty() || manager.activeNotifications.none { it.id == ID })) {
            posted = current
            manager.cancel(ID)
            return
        }
        val titles = current.values.take(6)
        val text = when {
            current.size == 1 -> titles.first()
            else -> context.getString(R.string.approvals_section) + " · " + current.size
        }
        val open = PendingIntent.getActivity(
            context, 2,
            Intent(context, MainActivity::class.java)
                .setAction(MainActivity.ACTION_APPROVALS)
                .addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP or Intent.FLAG_ACTIVITY_CLEAR_TOP),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
        )
        val notification = Notification.Builder(context, CHANNEL)
            .setSmallIcon(R.drawable.ic_notification)
            .setContentTitle(context.getString(R.string.approvals_section))
            .setContentText(text)
            .setStyle(Notification.BigTextStyle().bigText(titles.joinToString("\n").ifBlank { text }))
            .setContentIntent(open)
            .setCategory(Notification.CATEGORY_REMINDER)
            .setVisibility(Notification.VISIBILITY_PRIVATE)
            .setNumber(current.size)
            .setOnlyAlertOnce(!fresh)
            .setAutoCancel(true)
            .build()
        try {
            manager.notify(ID, notification)
            posted = current
        } catch (_: SecurityException) {
            // Permission can change between checking the channel and posting.
            posted = emptyMap()
        }
    }

    companion object {
        const val CHANNEL = "cranibox-approvals"
        private const val ID = 2
        fun enabled(context: Context): Boolean {
            val manager = context.getSystemService(NotificationManager::class.java)
            return manager.areNotificationsEnabled() &&
                manager.getNotificationChannel(CHANNEL)?.importance != NotificationManager.IMPORTANCE_NONE
        }
    }
}
