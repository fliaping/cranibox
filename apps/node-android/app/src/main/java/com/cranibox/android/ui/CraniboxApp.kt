package com.cranibox.android.ui

import androidx.compose.foundation.layout.RowScope
import androidx.compose.foundation.layout.Box
import androidx.compose.material.icons.outlined.ChatBubbleOutline
import androidx.compose.material3.Badge
import androidx.compose.material3.BadgedBox
import androidx.compose.runtime.collectAsState
import androidx.compose.ui.platform.LocalContext
import com.cranibox.android.node
import com.cranibox.android.ui.chat.ChatScreen
import androidx.compose.foundation.layout.padding
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Devices
import androidx.compose.material.icons.outlined.PhoneAndroid
import androidx.compose.material.icons.outlined.Dashboard
import androidx.compose.material.icons.outlined.Inbox
import androidx.compose.material3.Icon
import androidx.compose.material3.NavigationBar
import androidx.compose.material3.NavigationBarItem
import androidx.compose.material3.Scaffold
import androidx.compose.material3.SnackbarHost
import androidx.compose.material3.SnackbarHostState
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.remember
import androidx.compose.ui.Modifier
import androidx.compose.ui.res.stringResource
import androidx.navigation.NavGraph.Companion.findStartDestination
import androidx.navigation.NavType
import androidx.navigation.compose.NavHost
import androidx.navigation.compose.composable
import androidx.navigation.compose.currentBackStackEntryAsState
import androidx.navigation.compose.rememberNavController
import androidx.navigation.navArgument
import com.cranibox.android.R
import com.cranibox.android.ui.devices.QrScanScreen
import com.cranibox.android.ui.devices.SessionScreen
import com.cranibox.android.ui.home.HomeScreen
import com.cranibox.android.ui.phone.PhoneScreen
import com.cranibox.android.ui.phone.PreviewScreen
import android.net.Uri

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
    val app = LocalContext.current.node
    val approvals by app.repository.approvals.collectAsState()
    val access by app.repository.access.collectAsState()
    val remote by app.repository.remote.collectAsState()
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

    Scaffold(
        snackbarHost = { SnackbarHost(snackbar) },
        bottomBar = {
            if (showBar) {
                NavigationBar {
                    NavItem("studio", stringResource(R.string.tab_studio), Icons.Outlined.Dashboard, route, nav)
                    NavItem("devices", stringResource(R.string.tab_devices), Icons.Outlined.Devices, route, nav)
                    NavItem("chat", stringResource(R.string.tab_chat), Icons.Outlined.ChatBubbleOutline, route, nav)
                    NavItem("home", stringResource(R.string.tab_home), Icons.Outlined.Inbox, route, nav, badge = pending)
                    NavItem("phone", stringResource(R.string.tab_phone), Icons.Outlined.PhoneAndroid, route, nav)
                }
            }
        },
    ) { inner ->
        NavHost(navController = nav, startDestination = "studio", modifier = Modifier.padding(inner)) {
            composable("studio") { SessionScreen("/app/home", onScan = { nav.navigate("scan") }) }
            composable("chat") { ChatScreen(snackbar = snackbar, onApprovals = { nav.navigate("home") { launchSingleTop = true } }) }
            composable("home") { HomeScreen(snackbar) }
            composable("devices") { SessionScreen("/app/devices", onScan = { nav.navigate("scan") }) }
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
