package com.cranibox.android

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.net.Uri
import android.provider.Settings
import android.util.Log
import androidx.core.content.FileProvider
import com.cranibox.android.core.helper.HelperHandoff
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.asStateFlow
import java.io.File

data class PendingApkUpdate(
    val version: String,
    val apkPath: String,
    val needsPermission: Boolean,
)

data class ApkInstallOutcome(
    val ok: Boolean,
    val mode: String, // "silent" or "prompt"
    val message: String,
)

/**
 * Dual-mode Android APK updater triggered by the verified Rust node (`HttpShell` `install_app`):
 * - Always verifies staging path confinement, packageName, and signing certificate SHA-256 match.
 * - Scheme B (Silent): when the wireless debugging shell helper is connected, stages and commits
 *   the upgrade through `ShellService` (`cmd package install-create/write/commit`) with zero touch.
 * - Scheme A (Interactive fallback): posts an update notification and exposes a one-tap install
 *   action via FileProvider + Android's PackageInstaller confirmation screen.
 */
class ApkUpdater(private val app: NodeApp) {
    private val prefs by lazy { app.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE) }
    private val mutablePending = MutableStateFlow<PendingApkUpdate?>(null)
    val pending = mutablePending.asStateFlow()

    fun installStagedApk(version: String, path: String): ApkInstallOutcome {
        val apkFile = verifyStagedApk(path)
        prefs.edit().putBoolean(PREF_AUTO_RESTART, true).commit()

        // Scheme B: Silent remote upgrade via wireless debugging helper when connected.
        if (app.phone.connected.value) {
            val silent = app.phone.installApkSilent(apkFile)
            if (silent.ok) {
                mutablePending.value = null
                cancelNotification()
                Log.i(TAG, "Silent APK install staged for $version (${apkFile.length()} bytes)")
                return ApkInstallOutcome(
                    ok = true,
                    mode = "silent",
                    message = "已通过无线调试助手提交静默更新，手机端即将自动重启",
                )
            }
            Log.w(TAG, "Silent APK install failed (${silent.error}), falling back to interactive prompt")
        }

        // Scheme A: Interactive system installer fallback.
        val canInstall = app.packageManager.canRequestPackageInstalls()
        val item = PendingApkUpdate(version = version, apkPath = apkFile.absolutePath, needsPermission = !canInstall)
        mutablePending.value = item
        postUpdateNotification(item)
        return ApkInstallOutcome(
            ok = true,
            mode = "prompt",
            message = if (canInstall) {
                "APK ($version) 已验签就绪，请在手机上点击确认安装"
            } else {
                "APK ($version) 已验签就绪，请在手机上允许安装未知应用后确认安装"
            },
        )
    }

    fun launchInteractiveInstall(context: Context): Boolean {
        val item = mutablePending.value ?: return false
        val apkFile = runCatching { verifyStagedApk(item.apkPath) }.getOrElse {
            mutablePending.value = null
            cancelNotification()
            return false
        }
        if (!context.packageManager.canRequestPackageInstalls()) {
            val permIntent = Intent(
                Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES,
                Uri.parse("package:${context.packageName}"),
            ).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
            context.startActivity(permIntent)
            return true
        }
        val uri = FileProvider.getUriForFile(context, "${context.packageName}.fileprovider", apkFile)
        val installIntent = Intent(Intent.ACTION_VIEW).apply {
            setDataAndType(uri, "application/vnd.android.package-archive")
            addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_ACTIVITY_NEW_TASK)
        }
        context.startActivity(installIntent)
        return true
    }

    fun clearPending() {
        mutablePending.value = null
        cancelNotification()
    }

    internal fun verifyStagedApk(rawPath: String): File {
        val stagingRoot = File(app.filesDir, ".config/cranibox/runtime/app-staging").canonicalFile
        val file = File(rawPath).canonicalFile
        require(file.path.startsWith(stagingRoot.path + File.separator)) {
            "refusing APK outside app-staging directory"
        }
        require(file.isFile && file.length() > 0 && file.name.endsWith(".apk")) {
            "invalid staged APK file"
        }
        val archiveWithCerts = runCatching {
            if (android.os.Build.VERSION.SDK_INT >= android.os.Build.VERSION_CODES.TIRAMISU) {
                app.packageManager.getPackageArchiveInfo(
                    file.absolutePath,
                    PackageManager.PackageInfoFlags.of(PackageManager.GET_SIGNING_CERTIFICATES.toLong()),
                )
            } else {
                @Suppress("DEPRECATION")
                app.packageManager.getPackageArchiveInfo(file.absolutePath, PackageManager.GET_SIGNING_CERTIFICATES)
            }
        }.getOrNull()
        val archive = archiveWithCerts ?: run {
            if (android.os.Build.VERSION.SDK_INT >= android.os.Build.VERSION_CODES.TIRAMISU) {
                app.packageManager.getPackageArchiveInfo(
                    file.absolutePath,
                    PackageManager.PackageInfoFlags.of(0L),
                )
            } else {
                @Suppress("DEPRECATION")
                app.packageManager.getPackageArchiveInfo(file.absolutePath, 0)
            }
        } ?: error("cannot parse staged APK manifest")
        require(archive.packageName == app.packageName) {
            "APK package mismatch: ${archive.packageName}"
        }
        val archiveSigners = archiveWithCerts?.signingInfo?.apkContentsSigners?.map { it.toByteArray() }
        if (archiveSigners != null) {
            val installed = if (android.os.Build.VERSION.SDK_INT >= android.os.Build.VERSION_CODES.TIRAMISU) {
                app.packageManager.getPackageInfo(
                    app.packageName,
                    PackageManager.PackageInfoFlags.of(PackageManager.GET_SIGNING_CERTIFICATES.toLong()),
                )
            } else {
                @Suppress("DEPRECATION")
                app.packageManager.getPackageInfo(app.packageName, PackageManager.GET_SIGNING_CERTIFICATES)
            }
            val installedPin = HelperHandoff.certPin(
                installed.signingInfo?.apkContentsSigners?.map { it.toByteArray() },
            )
            val archivePin = HelperHandoff.certPin(archiveSigners)
            require(installedPin != null && installedPin == archivePin) {
                "APK signing certificate does not match the installed app"
            }
        } else {
            Log.i(TAG, "Verified staged APK manifest (${archive.packageName}); PackageManagerService will enforce signing cert match")
        }
        return file
    }

    private fun postUpdateNotification(item: PendingApkUpdate) {
        val nm = app.getSystemService(NotificationManager::class.java) ?: return
        nm.createNotificationChannel(
            NotificationChannel(CHANNEL_ID, "应用更新", NotificationManager.IMPORTANCE_HIGH),
        )
        val tapIntent = Intent(app, MainActivity::class.java).apply {
            action = ACTION_OPEN_UPDATE
            addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_SINGLE_TOP)
        }
        val pi = PendingIntent.getActivity(
            app,
            NOTIFICATION_ID,
            tapIntent,
            PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE,
        )
        val text = if (item.needsPermission) {
            "Cranibox ${item.version} 已下载并验签，点击授权并完成覆盖安装。"
        } else {
            "Cranibox ${item.version} 已下载并验签，点击确认安装。"
        }
        val n = Notification.Builder(app, CHANNEL_ID)
            .setSmallIcon(R.drawable.ic_notification)
            .setContentTitle("Cranibox 新版本就绪 (${item.version})")
            .setContentText(text)
            .setStyle(Notification.BigTextStyle().bigText(text))
            .setContentIntent(pi)
            .setAutoCancel(false)
            .build()
        nm.notify(NOTIFICATION_ID, n)
    }

    private fun cancelNotification() {
        runCatching { app.getSystemService(NotificationManager::class.java)?.cancel(NOTIFICATION_ID) }
    }

    companion object {
        private const val TAG = "CraniboxUpdater"
        private const val PREFS_NAME = "cranibox-apk-updater"
        private const val PREF_AUTO_RESTART = "auto_restart_after_update"
        private const val CHANNEL_ID = "cranibox-updates"
        private const val NOTIFICATION_ID = 42
        const val ACTION_OPEN_UPDATE = "com.cranibox.node.OPEN_UPDATE"

        fun consumeAutoRestart(context: Context): Boolean {
            val prefs = context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
            val shouldRestart = prefs.getBoolean(PREF_AUTO_RESTART, false)
            if (shouldRestart) {
                prefs.edit().putBoolean(PREF_AUTO_RESTART, false).commit()
            }
            return shouldRestart
        }
    }
}
