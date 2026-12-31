package com.cranibox.android.ui.phone

import android.app.Application
import android.app.AlertDialog
import android.content.Context
import android.content.Intent
import android.net.Uri
import android.os.PowerManager
import android.provider.Settings
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Button
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.SnackbarHostState
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.TopAppBar
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.unit.dp
import androidx.compose.ui.viewinterop.AndroidView
import androidx.lifecycle.AndroidViewModel
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleEventObserver
import androidx.lifecycle.compose.LocalLifecycleOwner
import androidx.lifecycle.viewmodel.compose.viewModel
import kotlinx.coroutines.launch
import com.cranibox.android.AgentScreenView
import com.cranibox.android.AndroidCompatibility
import com.cranibox.android.BuildConfig
import com.cranibox.android.NodeApp
import com.cranibox.android.NodeService
import com.cranibox.android.R
import com.cranibox.android.StatusTone
import com.cranibox.android.Tone
import com.cranibox.android.VpnWarningLevel
import com.cranibox.android.assessVpnDetour

class PhoneViewModel(application: Application) : AndroidViewModel(application) {
    val app = application as NodeApp
    val paused = app.bridge.pausedState
}

@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun PhoneScreen(onPreview: () -> Unit, snackbar: SnackbarHostState, model: PhoneViewModel = viewModel()) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    val status by model.app.status.collectAsState()
    val phone by model.app.adb.state.collectAsState()
    val busy by model.app.adb.busy.collectAsState()
    val paired by model.app.adb.paired.collectAsState()
    val connected by model.app.phone.connected.collectAsState()
    val allowMainRemote by model.app.phone.allowMainRemote.collectAsState()
    val devices by model.app.repository.devices.collectAsState()
    val vpnActive by model.app.vpn.vpnActive.collectAsState()
    val pendingApk by model.app.updater.pending.collectAsState()
    val vpnAdvisory = remember(vpnActive, devices) { assessVpnDetour(vpnActive, devices) }
    val paused by model.paused.collectAsState()
    val compatibility = remember { AndroidCompatibility.current() }
    val lifecycleOwner = LocalLifecycleOwner.current
    fun checkBatteryExempt(): Boolean = runCatching {
        context.getSystemService(PowerManager::class.java)?.isIgnoringBatteryOptimizations(context.packageName) == true
    }.getOrDefault(false)
    var batteryExempt by remember { mutableStateOf(checkBatteryExempt()) }
    DisposableEffect(lifecycleOwner) {
        val obs = LifecycleEventObserver { _, event ->
            if (event == Lifecycle.Event.ON_RESUME) {
                batteryExempt = checkBatteryExempt()
                model.app.vpn.refresh()
            }
        }
        lifecycleOwner.lifecycle.addObserver(obs)
        onDispose { lifecycleOwner.lifecycle.removeObserver(obs) }
    }
    var code by remember { mutableStateOf("") }
    var pairPort by remember { mutableStateOf("") }
    var connectPort by remember { mutableStateOf("") }
    var managePairing by remember(paired) { mutableStateOf(false) }
    val nodeOn = status == "节点运行中" || status.endsWith("…")
    fun service(action: String? = null, pairCode: String? = null, port: Int? = null) {
        context.startForegroundService(Intent(context, NodeService::class.java).apply {
            this.action = action
            pairCode?.let { putExtra(NodeService.CODE, it) }
            port?.let { putExtra(NodeService.PORT, it) }
        })
    }
    fun parsePort(raw: String): Int? {
        val value = raw.trim()
        if (value.isEmpty()) return null
        val port = value.toIntOrNull()
        return port?.takeIf { it in 1..65535 }
    }
    // Retry once when the owner visits this tab. Losing the connection or forgetting
    // a pairing should never create a background retry loop.
    LaunchedEffect(nodeOn, paused) {
        if (nodeOn && paired && !connected && !paused && !busy) service(NodeService.CONNECT)
    }
    Column(Modifier.fillMaxSize()) {
        TopAppBar(title = { Text(stringResource(R.string.tab_phone)) })
        Column(Modifier.fillMaxSize().verticalScroll(rememberScrollState()).padding(16.dp), verticalArrangement = Arrangement.spacedBy(16.dp)) {
            Card(colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.primaryContainer)) {
                Row(Modifier.fillMaxWidth().padding(16.dp), verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.SpaceBetween) {
                    Column(Modifier.weight(1f)) {
                        Text("节点 · v${BuildConfig.VERSION_NAME}", style = MaterialTheme.typography.titleMedium, color = MaterialTheme.colorScheme.onPrimaryContainer)
                        Text(status, color = MaterialTheme.colorScheme.onPrimaryContainer)
                    }
                    Switch(
                        checked = nodeOn && StatusTone.node(status) != Tone.OFF,
                        onCheckedChange = { on ->
                            if (on) service()
                            else AlertDialog.Builder(context)
                                .setTitle(context.getString(R.string.stop_node))
                                .setMessage(context.getString(R.string.stop_node_confirm))
                                .setPositiveButton(context.getString(R.string.stop_node)) { _, _ -> service(NodeService.STOP) }
                                .setNegativeButton(context.getString(R.string.cancel), null)
                                .show()
                        },
                    )
                }
            }
            if (pendingApk != null) {
                val updateItem = pendingApk!!
                Card(colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.tertiaryContainer)) {
                    Column(Modifier.fillMaxWidth().padding(16.dp), verticalArrangement = Arrangement.spacedBy(8.dp)) {
                        Text(
                            stringResource(R.string.apk_update_ready_title, updateItem.version),
                            style = MaterialTheme.typography.titleMedium,
                            color = MaterialTheme.colorScheme.onTertiaryContainer,
                        )
                        Text(
                            stringResource(
                                if (updateItem.needsPermission) R.string.apk_update_ready_perm
                                else R.string.apk_update_ready_body,
                            ),
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onTertiaryContainer,
                        )
                        Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                            Button(onClick = { model.app.updater.launchInteractiveInstall(context) }) {
                                Text(stringResource(R.string.apk_update_install_now))
                            }
                            TextButton(onClick = { model.app.updater.clearPending() }) {
                                Text(stringResource(R.string.dismiss))
                            }
                        }
                    }
                }
            }
            if (!batteryExempt || compatibility.family.needsVendorBackgroundSteps) {
                Card(colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.secondaryContainer)) {
                    Column(Modifier.fillMaxWidth().padding(16.dp), verticalArrangement = Arrangement.spacedBy(8.dp)) {
                        Text(
                            stringResource(R.string.battery_keepalive_title, stringResource(compatibility.family.labelRes)),
                            style = MaterialTheme.typography.titleMedium,
                            color = MaterialTheme.colorScheme.onSecondaryContainer,
                        )
                        Text(
                            stringResource(
                                if (batteryExempt) compatibility.family.guidanceRes else R.string.battery_keepalive_body,
                            ),
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSecondaryContainer,
                        )
                        Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                            if (!batteryExempt) Button(onClick = {
                                runCatching {
                                    @Suppress("BatteryLife")
                                    val intent = Intent(
                                        Settings.ACTION_REQUEST_IGNORE_BATTERY_OPTIMIZATIONS,
                                        Uri.parse("package:${context.packageName}"),
                                    )
                                    context.startActivity(intent)
                                }.onFailure {
                                    runCatching { context.startActivity(Intent(Settings.ACTION_IGNORE_BATTERY_OPTIMIZATION_SETTINGS)) }
                                }
                            }) { Text(stringResource(R.string.battery_ignore_btn)) }
                            OutlinedButton(onClick = {
                                runCatching {
                                    context.startActivity(
                                        Intent(
                                            Settings.ACTION_APPLICATION_DETAILS_SETTINGS,
                                            Uri.parse("package:${context.packageName}"),
                                        ),
                                    )
                                }
                            }) { Text(stringResource(R.string.battery_app_settings_btn)) }
                        }
                    }
                }
            }
            if (vpnAdvisory.level != VpnWarningLevel.NONE) {
                val isDetour = vpnAdvisory.level == VpnWarningLevel.DETOUR
                val container = if (isDetour) MaterialTheme.colorScheme.errorContainer else MaterialTheme.colorScheme.secondaryContainer
                val content = if (isDetour) MaterialTheme.colorScheme.onErrorContainer else MaterialTheme.colorScheme.onSecondaryContainer
                val title = when {
                    isDetour && vpnAdvisory.worstRttMs != null && vpnAdvisory.affectedPeerName != null ->
                        stringResource(R.string.vpn_banner_title_detour, vpnAdvisory.affectedPeerName, vpnAdvisory.worstRttMs)
                    isDetour && vpnAdvisory.affectedPeerName != null ->
                        stringResource(R.string.vpn_banner_title_detour_relay, vpnAdvisory.affectedPeerName)
                    else -> stringResource(R.string.vpn_banner_title_active)
                }
                Card(colors = CardDefaults.cardColors(containerColor = container)) {
                    Column(Modifier.fillMaxWidth().padding(16.dp), verticalArrangement = Arrangement.spacedBy(8.dp)) {
                        Text(title, style = MaterialTheme.typography.titleMedium, color = content)
                        Text(stringResource(R.string.vpn_banner_body), style = MaterialTheme.typography.bodySmall, color = content)
                        OutlinedButton(onClick = {
                            runCatching { context.startActivity(Intent(Settings.ACTION_VPN_SETTINGS)) }
                                .onFailure { runCatching { context.startActivity(Intent(Settings.ACTION_WIRELESS_SETTINGS)) } }
                        }) { Text(stringResource(R.string.vpn_open_settings)) }
                    }
                }
            }
            Card(colors = CardDefaults.cardColors(containerColor = if (paused) MaterialTheme.colorScheme.errorContainer else MaterialTheme.colorScheme.surfaceContainer)) {
                Column(Modifier.fillMaxWidth().padding(16.dp), verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    Text(if (paused) "Agent 已暂停" else if (connected) "Agent 控制已就绪" else "Agent 控制尚未就绪", style = MaterialTheme.typography.titleMedium)
                    Text(
                        if (paused) "远端 Agent 无法操作这台手机，需在本机恢复。"
                        else if (!nodeOn) "先启动节点，再连接手机控制。"
                        else if (!connected && paired) "已配对，请保持系统无线调试开启。"
                        else if (!connected) "请在下方完成无线调试配对。"
                        else "通知栏也可随时停止。",
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    Button(onClick = { service(if (paused) NodeService.RESUME else NodeService.EMERGENCY) }) {
                        Text(if (paused) stringResource(R.string.emergency_resume) else stringResource(R.string.emergency_stop))
                    }
                }
            }
            Card(colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainer)) {
                Row(
                    Modifier.fillMaxWidth().padding(16.dp),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.SpaceBetween,
                ) {
                    Column(Modifier.weight(1f).padding(end = 12.dp), verticalArrangement = Arrangement.spacedBy(4.dp)) {
                        Text(stringResource(R.string.phone_main_remote_title), style = MaterialTheme.typography.titleMedium)
                        Text(
                            stringResource(if (allowMainRemote) R.string.phone_main_remote_on else R.string.phone_main_remote_off),
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                    Switch(
                        checked = allowMainRemote,
                        onCheckedChange = { model.app.phone.setAllowMainRemote(it) },
                    )
                }
            }
            Card(colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainer)) {
                Column(Modifier.fillMaxWidth().padding(16.dp), verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    Text(stringResource(R.string.preview_title), style = MaterialTheme.typography.titleMedium)
                    if (connected) {
                        val hasFrame by model.app.phone.hasFrame.collectAsState()
                        if (!hasFrame) {
                            Text(stringResource(R.string.preview_waiting))
                        } else {
                            Text(stringResource(R.string.preview_readonly), style = MaterialTheme.typography.bodySmall)
                            AndroidView(factory = { AgentScreenView(it) }, modifier = Modifier.fillMaxWidth().height(220.dp))
                        }
                        FilledTonalButton(onClick = onPreview, modifier = Modifier.fillMaxWidth()) {
                            Text(stringResource(if (!hasFrame && !paused) R.string.preview_launch else R.string.preview_full))
                        }
                    } else {
                        Text(phone, color = MaterialTheme.colorScheme.onSurfaceVariant)
                        if (busy) LinearProgressIndicator(Modifier.fillMaxWidth())
                        if (paired && nodeOn) {
                            FilledTonalButton(onClick = { service(NodeService.CONNECT) }, enabled = !busy && !paused) {
                                Text(stringResource(R.string.preview_reconnect))
                            }
                        }
                    }
                }
            }
            Card(colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainer)) {
                Column(Modifier.fillMaxWidth().padding(16.dp), verticalArrangement = Arrangement.spacedBy(10.dp)) pairing@{
                    Text(stringResource(R.string.wireless_pair), style = MaterialTheme.typography.titleMedium)
                    if (paired) {
                        Text(stringResource(if (connected) R.string.wireless_connected else R.string.wireless_paired))
                        TextButton(onClick = { managePairing = !managePairing }) {
                            Text(stringResource(if (managePairing) R.string.wireless_collapse else R.string.wireless_manage))
                        }
                        if (!managePairing) return@pairing
                    }
                    Text(stringResource(R.string.wireless_step1), style = MaterialTheme.typography.titleSmall)
                    Text(stringResource(R.string.wireless_step1_hint), color = MaterialTheme.colorScheme.onSurfaceVariant)
                    FilledTonalButton(onClick = {
                        service(NodeService.SHOW_PAIR)
                        runCatching { context.startActivity(Intent("android.settings.WIRELESS_DEBUGGING_SETTINGS")) }
                            .onFailure { context.startActivity(Intent(Settings.ACTION_APPLICATION_DEVELOPMENT_SETTINGS)) }
                    }, modifier = Modifier.fillMaxWidth()) { Text("打开无线调试") }
                    Text(stringResource(R.string.wireless_step2), style = MaterialTheme.typography.titleSmall)
                    OutlinedTextField(value = code, onValueChange = { if (it.length <= 6) code = it.filter(Char::isDigit) }, label = { Text("六位配对码") }, keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number), singleLine = true, modifier = Modifier.fillMaxWidth(), enabled = !busy)
                    OutlinedTextField(value = pairPort, onValueChange = { pairPort = it.filter(Char::isDigit).take(5) }, label = { Text("配对端口 · 选填，自动发现时可留空") }, keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number), singleLine = true, modifier = Modifier.fillMaxWidth(), enabled = !busy)
                    Button(onClick = {
                        if (code.length != 6) scope.launch { snackbar.showSnackbar("请输入六位配对码") }
                        else {
                            val port = parsePort(pairPort)
                            if (pairPort.isNotBlank() && port == null) scope.launch { snackbar.showSnackbar("端口需在 1–65535 之间") }
                            else { service(NodeService.PAIR, code, port); code = "" }
                        }
                    }, modifier = Modifier.fillMaxWidth(), enabled = !busy) { Text("配对并启动") }
                    Text(stringResource(R.string.wireless_step3), style = MaterialTheme.typography.titleSmall)
                    OutlinedTextField(value = connectPort, onValueChange = { connectPort = it.filter(Char::isDigit).take(5) }, label = { Text("连接端口 · 选填，自动发现时可留空") }, keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number), singleLine = true, modifier = Modifier.fillMaxWidth(), enabled = !busy)
                    OutlinedButton(onClick = {
                        val port = parsePort(connectPort)
                        if (connectPort.isNotBlank() && port == null) scope.launch { snackbar.showSnackbar("端口需在 1–65535 之间") }
                        else service(NodeService.CONNECT, port = port)
                    }, modifier = Modifier.fillMaxWidth(), enabled = !busy) { Text("重新连接") }
                    TextButton(onClick = {
                        AlertDialog.Builder(context)
                            .setTitle("清除无线调试配对？")
                            .setMessage("清除 Cranibox 的调试钥匙并停止手机控制，之后需要重新配对。")
                            .setPositiveButton("清除") { _, _ -> service(NodeService.FORGET) }
                            .setNegativeButton(context.getString(R.string.cancel), null)
                            .show()
                    }) { Text("清除配对") }
                }
            }
        }
    }
}
