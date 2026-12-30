package com.cranibox.android

import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.util.Log

/**
 * Restarts [NodeService] automatically after an in-place APK upgrade completes so the
 * upgraded phone node comes back online and confirms its new version to remote peers.
 */
class PackageReplacedReceiver : BroadcastReceiver() {
    override fun onReceive(context: Context, intent: Intent?) {
        if (intent?.action != Intent.ACTION_MY_PACKAGE_REPLACED) return
        if (!ApkUpdater.consumeAutoRestart(context)) return
        runCatching {
            context.startForegroundService(Intent(context, NodeService::class.java))
            Log.i("CraniboxUpdater", "Restarted NodeService after APK upgrade")
        }.onFailure {
            Log.w("CraniboxUpdater", "Could not auto-restart NodeService after upgrade: ${it.message}", it)
        }
    }
}
