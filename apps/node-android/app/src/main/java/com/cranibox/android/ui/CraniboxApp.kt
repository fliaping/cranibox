package com.cranibox.android.ui

import android.content.Intent
import android.net.Uri
import android.provider.Settings
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.RowScope
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.material3.Badge
import androidx.compose.material3.BadgedBox
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.NavigationBar
import androidx.compose.material3.NavigationBarItem
import androidx.compose.material3.Scaffold
import androidx.compose.material3.ScaffoldDefaults
import androidx.compose.material3.SnackbarHost
import androidx.compose.material3.SnackbarHostState
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.unit.dp
import androidx.navigation.NavGraph.Companion.findStartDestination
import androidx.navigation.NavType
import androidx.navigation.compose.NavHost
import androidx.navigation.compose.composable
import androidx.navigation.compose.currentBackStackEntryAsState
import androidx.navigation.compose.rememberNavController
import androidx.navigation.navArgument
import com.cranibox.android.R
import com.cranibox.android.VpnAdvisory
import com.cranibox.android.VpnWarningLevel
import com.cranibox.android.assessVpnDetour
import com.cranibox.android.node
import com.cranibox.android.ui.chat.ChatScreen
import com.cranibox.android.ui.devices.QrScanScreen
import com.cranibox.android.ui.devices.RemoteDesktopScreen
import com.cranibox.android.ui.devices.SessionScreen
import com.cranibox.android.ui.home.HomeScreen
import com.cranibox.android.ui.phone.PhoneScreen
import com.cranibox.android.ui.phone.PreviewScreen

@Composable
fun CraniboxApp(
    pendingLink: String?,
    onPendingLinkConsumed: () -> Unit,
    openApprovals: Boolean,
    onApprovalsOpened: () -> Unit,
) {
    val nav = rememberNavController()
    val snackbar = remember { SnackbarHostState() }
    val entry by nav.currentBackStackEntryAsState()
    val route = entry?.destination?.route.orEmpty()
    val showBar = route in setOf("studio", "chat", "home", "devices", "phone")
    val context = LocalContext.current
    val app = context.node
    val approvals by app.repository.approvals.collectAsState()
    val access by app.repository.access.collectAsState()
    val remote by app.repository.remote.collectAsState()
    val devices by app.repository.devices.collectAsState()
    val vpnActive by app.vpn.vpnActive.collectAsState()
    val vpnDismissed by app.vpn.dismissed.collectAsState()
    val pendingApk by app.updater.pending.collectAsState()
    val vpnAdvisory = remember(vpnActive, devices) { assessVpnDetour(vpnActive, devices) }
    val showVpnBanner = route in setOf("studio", "devices") &&
        vpnAdvisory.level != VpnWarningLevel.NONE &&
        !vpnDismissed
    val now = System.currentTimeMillis() / 1000
    val pending = approvals.count { it.expiresAt == null || it.expiresAt > now } +
        access?.pending.orEmpty().count { it.expiresAt > now } +
        remote?.devices.orEmpty().sumOf { device -> device.requests.count { it.request.expiresAt > now } }

    LaunchedEffect(openApprovals) {
        if (openApprovals) {
            nav.navigate("home") { launchSingleTop = true }
            onApprovalsOpened()
        }
    }
    LaunchedEffect(pendingLink) {
        val link = pendingLink ?: return@LaunchedEffect
        nav.navigate("scan?link=" + Uri.encode(link)) {
            launchSingleTop = true
        }
        onPendingLinkConsumed()
    }

    val isImmersiveDesktop = route.startsWith("desktop")
    fun openDesktop(nodeId: String, deviceName: String) {
        val target = "desktop?node=${Uri.encode(nodeId)}&name=${Uri.encode(deviceName)}"
        nav.navigate(target) { launchSingleTop = true }
    }

    Scaffold(
        snackbarHost = { SnackbarHost(snackbar) },
        contentWindowInsets = if (isImmersiveDesktop) WindowInsets(0, 0, 0, 0) else ScaffoldDefaults.contentWindowInsets,
        bottomBar = {
            if (showBar) {
                NavigationBar {
                    NavItem("studio", stringResource(R.string.tab_studio), AppIcons.Dashboard, route, nav)
                    NavItem("devices", stringResource(R.string.tab_devices), AppIcons.Devices, route, nav)
                    NavItem("chat", stringResource(R.string.tab_chat), AppIcons.ChatBubble, route, nav)
                    NavItem("home", stringResource(R.string.tab_home), AppIcons.Inbox, route, nav, badge = pending)
                    NavItem("phone", stringResource(R.string.tab_phone), AppIcons.PhoneAndroid, route, nav)
                }
            }
        },
    ) { inner ->
        val hostModifier = if (isImmersiveDesktop) Modifier else Modifier.padding(inner)
        Column(modifier = hostModifier.fillMaxSize()) {
            if (!isImmersiveDesktop && pendingApk != null) {
                val updateItem = pendingApk!!
                Card(
                    modifier = Modifier.fillMaxWidth().padding(horizontal = 12.dp, vertical = 6.dp),
                    colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.primaryContainer),
                ) {
                    Row(
                        Modifier.fillMaxWidth().padding(horizontal = 12.dp, vertical = 10.dp),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.SpaceBetween,
                    ) {
                        Column(Modifier.weight(1f).padding(end = 8.dp), verticalArrangement = Arrangement.spacedBy(2.dp)) {
                            Text(
                                stringResource(R.string.apk_update_ready_title, updateItem.version),
                                style = MaterialTheme.typography.titleSmall,
                                color = MaterialTheme.colorScheme.onPrimaryContainer,
                            )
                            Text(
                                stringResource(
                                    if (updateItem.needsPermission) R.string.apk_update_ready_perm
                                    else R.string.apk_update_ready_body,
                                ),
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.onPrimaryContainer,
                            )
                        }
                        TextButton(onClick = { app.updater.launchInteractiveInstall(context) }) {
                            Text(stringResource(R.string.apk_update_install_now))
                        }
                    }
                }
            }
            if (showVpnBanner) {
                VpnDetourBanner(
                    advisory = vpnAdvisory,
                    onOpenVpnSettings = {
                        runCatching { context.startActivity(Intent(Settings.ACTION_VPN_SETTINGS)) }
                            .onFailure { runCatching { context.startActivity(Intent(Settings.ACTION_WIRELESS_SETTINGS)) } }
                    },
                    onDismiss = { app.vpn.dismissBanner() },
                )
            }
            NavHost(navController = nav, startDestination = "studio", modifier = Modifier.weight(1f).fillMaxWidth()) {
                composable("studio") { SessionScreen("/app/home", onScan = { nav.navigate("scan") }, onOpenDesktop = ::openDesktop) }
                composable("chat") { ChatScreen(snackbar = snackbar, onApprovals = { nav.navigate("home") { launchSingleTop = true } }) }
                composable("home") { HomeScreen(snackbar) }
                composable("devices") { SessionScreen("/app/devices", onScan = { nav.navigate("scan") }, onOpenDesktop = ::openDesktop) }
                composable(
                    "desktop?node={node}&name={name}",
                    arguments = listOf(
                        navArgument("node") { type = NavType.StringType; defaultValue = "" },
                        navArgument("name") { type = NavType.StringType; defaultValue = "" },
                    ),
                ) { back ->
                    RemoteDesktopScreen(
                        nodeId = back.arguments?.getString("node").orEmpty(),
                        deviceName = back.arguments?.getString("name").orEmpty(),
                        onBack = { nav.popBackStack() },
                    )
                }
                composable(
                    "scan?link={link}",
                    arguments = listOf(navArgument("link") { type = NavType.StringType; defaultValue = "" }),
                ) { back ->
                    QrScanScreen(
                        initialLink = back.arguments?.getString("link").orEmpty(),
                        onBack = { nav.popBackStack() },
                        snackbar = snackbar,
                    )
                }
                composable("scan") {
                    QrScanScreen(initialLink = "", onBack = { nav.popBackStack() }, snackbar = snackbar)
                }
                composable("phone") { PhoneScreen(onPreview = { nav.navigate("preview") }, snackbar = snackbar) }
                composable("preview") { PreviewScreen(onBack = { nav.popBackStack() }) }
            }
        }
    }
}

@Composable
private fun VpnDetourBanner(
    advisory: VpnAdvisory,
    onOpenVpnSettings: () -> Unit,
    onDismiss: () -> Unit,
) {
    val isDetour = advisory.level == VpnWarningLevel.DETOUR
    val container = if (isDetour) MaterialTheme.colorScheme.errorContainer else MaterialTheme.colorScheme.secondaryContainer
    val content = if (isDetour) MaterialTheme.colorScheme.onErrorContainer else MaterialTheme.colorScheme.onSecondaryContainer
    val title = when {
        isDetour && advisory.worstRttMs != null && advisory.affectedPeerName != null ->
            stringResource(R.string.vpn_banner_title_detour, advisory.affectedPeerName, advisory.worstRttMs)
        isDetour && advisory.affectedPeerName != null ->
            stringResource(R.string.vpn_banner_title_detour_relay, advisory.affectedPeerName)
        else -> stringResource(R.string.vpn_banner_title_active)
    }
    Card(
        modifier = Modifier.fillMaxWidth().padding(horizontal = 12.dp, vertical = 6.dp),
        colors = CardDefaults.cardColors(containerColor = container),
    ) {
        Column(Modifier.padding(horizontal = 12.dp, vertical = 10.dp), verticalArrangement = Arrangement.spacedBy(4.dp)) {
            Text(title, style = MaterialTheme.typography.titleSmall, color = content)
            Text(stringResource(R.string.vpn_banner_body), style = MaterialTheme.typography.bodySmall, color = content)
            Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.End, verticalAlignment = Alignment.CenterVertically) {
                TextButton(onClick = onOpenVpnSettings) { Text(stringResource(R.string.vpn_open_settings), color = content) }
                TextButton(onClick = onDismiss) { Text(stringResource(R.string.dismiss), color = content) }
            }
        }
    }
}

@Composable
private fun RowScope.NavItem(
    route: String,
    label: String,
    icon: androidx.compose.ui.graphics.vector.ImageVector,
    current: String,
    nav: androidx.navigation.NavHostController,
    badge: Int = 0,
) {
    NavigationBarItem(
        selected = current == route,
        onClick = {
            nav.navigate(route) {
                popUpTo(nav.graph.findStartDestination().id) { saveState = true }
                launchSingleTop = true
                restoreState = true
            }
        },
        icon = {
            if (badge > 0) {
                BadgedBox(badge = { Badge { Text(if (badge > 99) "99+" else badge.toString()) } }) {
                    Icon(icon, contentDescription = label)
                }
            } else Icon(icon, contentDescription = label)
        },
        label = { Text(label) },
    )
}
