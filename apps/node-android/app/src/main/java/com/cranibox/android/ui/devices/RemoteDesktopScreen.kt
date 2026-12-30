package com.cranibox.android.ui.devices

import android.annotation.SuppressLint
import android.app.Activity
import android.content.Context
import android.content.ContextWrapper
import android.content.pm.ActivityInfo
import android.net.Uri
import android.view.View
import android.view.ViewGroup.LayoutParams
import android.view.WindowManager
import android.webkit.PermissionRequest
import android.webkit.WebChromeClient
import android.webkit.WebResourceRequest
import android.webkit.WebSettings
import android.webkit.WebView
import android.webkit.WebViewClient
import androidx.activity.compose.BackHandler
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.interaction.MutableInteractionSource
import androidx.compose.foundation.interaction.PressInteraction
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.ime
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.statusBars
import androidx.compose.foundation.layout.windowInsetsPadding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import com.cranibox.android.ui.AppIcons
import androidx.compose.material3.Button
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableLongStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.input.pointer.positionChanged
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.compose.ui.viewinterop.AndroidView
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import androidx.window.layout.FoldingFeature
import androidx.window.layout.WindowInfoTracker
import com.cranibox.android.BuildConfig
import com.cranibox.android.R
import com.cranibox.android.api.DesktopPage
import com.cranibox.android.api.NodeUrl
import com.cranibox.android.node
import kotlin.math.abs
import kotlin.math.hypot
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.collectLatest
import org.json.JSONObject

internal object DesktopRouteParser {
    data class Target(val nodeId: String, val deviceName: String)

    /** Parses `/__cranibox/android/desktop?node=...&name=...` deep-link paths. */
    fun fromDeepLink(path: String?, nodeParam: String?, nameParam: String?): Target? {
        if (path != "/__cranibox/android/desktop") return null
        val node = nodeParam?.trim().orEmpty()
        if (node.isEmpty()) return null
        return Target(node, nameParam?.trim().orEmpty())
    }

    /** Parses legacy `#/app/device/<node>/desktop` hash routes for backward compatibility. */
    fun fromHashFragment(fragment: String?): String? {
        val clean = fragment?.trim()?.removePrefix("#")?.trimEnd('/') ?: return null
        val prefix = "/app/device/"
        val suffix = "/desktop"
        if (!clean.startsWith(prefix) || !clean.endsWith(suffix)) return null
        val encoded = clean.removePrefix(prefix).removeSuffix(suffix)
        if (encoded.isEmpty() || '/' in encoded) return null
        return runCatching { Uri.decode(encoded) }.getOrDefault(encoded).takeIf { it.isNotBlank() }
    }
}

private enum class OrientationMode { AUTO, LANDSCAPE, PORTRAIT }

private sealed interface FoldPosture {
    data object Normal : FoldPosture
    data class Tabletop(val hingeTopPx: Int, val hingeBottomPx: Int) : FoldPosture
}

private tailrec fun Context.findActivity(): Activity? = when (this) {
    is Activity -> this
    is ContextWrapper -> baseContext.findActivity()
    else -> null
}

private data class QuickKeySpec(
    val label: String,
    val code: String,
    val key: String,
    val modifier: Boolean = false,
)

private val QUICK_KEYS = listOf(
    QuickKeySpec("Esc", "Escape", "Escape"),
    QuickKeySpec("Tab", "Tab", "Tab"),
    QuickKeySpec("Ctrl", "ControlLeft", "Control", modifier = true),
    QuickKeySpec("Alt", "AltLeft", "Alt", modifier = true),
    QuickKeySpec("⌘/Win", "MetaLeft", "Meta", modifier = true),
    QuickKeySpec("Shift", "ShiftLeft", "Shift", modifier = true),
    QuickKeySpec("←", "ArrowLeft", "ArrowLeft"),
    QuickKeySpec("↓", "ArrowDown", "ArrowDown"),
    QuickKeySpec("↑", "ArrowUp", "ArrowUp"),
    QuickKeySpec("→", "ArrowRight", "ArrowRight"),
    QuickKeySpec("Del", "Delete", "Delete"),
    QuickKeySpec("Home", "Home", "Home"),
    QuickKeySpec("End", "End", "End"),
    QuickKeySpec("PgUp", "PageUp", "PageUp"),
    QuickKeySpec("PgDn", "PageDown", "PageDown"),
)

@Composable
fun RemoteDesktopScreen(
    nodeId: String,
    deviceName: String,
    onBack: () -> Unit,
) {
    val context = LocalContext.current
    val activity = remember(context) { context.findActivity() }
    val app = context.node
    val density = LocalDensity.current

    var attempt by remember { mutableIntStateOf(0) }
    var page by remember { mutableStateOf<DesktopPage?>(null) }
    var error by remember { mutableStateOf<String?>(null) }
    var loading by remember { mutableStateOf(true) }
    var pageReady by remember { mutableStateOf(false) }

    var pillExpanded by remember { mutableStateOf(true) }
    var showQuickKeys by remember { mutableStateOf(false) }
    var manualTrackpad by remember { mutableStateOf(false) }
    var orientation by remember { mutableStateOf(OrientationMode.AUTO) }
    var posture by remember { mutableStateOf<FoldPosture>(FoldPosture.Normal) }
    var backHintUntil by remember { mutableLongStateOf(0L) }
    var activeModifiers by remember { mutableStateOf(setOf<String>()) }
    var webViewRef by remember { mutableStateOf<WebView?>(null) }

    val resolvedTitle = remember(nodeId, deviceName) {
        deviceName.ifBlank {
            app.repository.devices.value.firstOrNull { it.nodeId == nodeId }?.name
                ?.takeIf { it.isNotBlank() }
                ?: nodeId.take(12)
        }
    }

    // Observe foldable hinge posture via Jetpack WindowManager.
    LaunchedEffect(activity) {
        if (activity == null) return@LaunchedEffect
        WindowInfoTracker.getOrCreate(activity)
            .windowLayoutInfo(activity)
            .collectLatest { layout ->
                val feature = layout.displayFeatures
                    .filterIsInstance<FoldingFeature>()
                    .firstOrNull()
                posture = if (feature != null &&
                    feature.state == FoldingFeature.State.HALF_OPENED &&
                    feature.orientation == FoldingFeature.Orientation.HORIZONTAL
                ) {
                    FoldPosture.Tabletop(feature.bounds.top, feature.bounds.bottom)
                } else {
                    FoldPosture.Normal
                }
            }
    }

    // Immersive full-screen + keep screen awake while viewing the remote desktop.
    DisposableEffect(activity) {
        val window = activity?.window
        val controller = window?.let { WindowCompat.getInsetsController(it, it.decorView) }
        window?.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        controller?.systemBarsBehavior = WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
        controller?.hide(WindowInsetsCompat.Type.systemBars())
        onDispose {
            controller?.show(WindowInsetsCompat.Type.systemBars())
            window?.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
            activity?.requestedOrientation = ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED
        }
    }

    // Apply requested orientation cleanly without recreating Activity (configChanges is declared).
    LaunchedEffect(activity, orientation) {
        activity?.requestedOrientation = when (orientation) {
            OrientationMode.AUTO -> ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED
            OrientationMode.LANDSCAPE -> ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE
            OrientationMode.PORTRAIT -> ActivityInfo.SCREEN_ORIENTATION_SENSOR_PORTRAIT
        }
    }

    // Notify TailRemote whenever fold posture, split panel, or quick-key bar changes viewport size.
    LaunchedEffect(posture, manualTrackpad, showQuickKeys, orientation, pageReady) {
        if (pageReady) {
            delay(120)
            webViewRef?.evaluateJavascript("window.__cbTrackpad && window.__cbTrackpad.notifyResize();", null)
        }
    }

    // Clear "press back again" hint after 2 seconds.
    LaunchedEffect(backHintUntil) {
        if (backHintUntil > 0L) {
            delay(2100)
            backHintUntil = 0L
        }
    }

    // Open one-time desktop gateway URL through the local node API.
    LaunchedEffect(nodeId, attempt) {
        loading = true
        pageReady = false
        error = null
        page = null
        if (nodeId.isBlank()) {
            error = context.getString(R.string.desktop_missing_node)
            loading = false
            return@LaunchedEffect
        }
        if (!app.repository.signedIn.value) {
            val login = app.loginUrl.value
            if (!login.isNullOrBlank()) {
                runCatching { app.repository.client.signIn(login) }
            }
        }
        runCatching { app.repository.client.openDesktopPage(nodeId, local = false) }
            .onSuccess { opened ->
                if (!NodeUrl.isLocal(opened.url)) {
                    error = context.getString(R.string.desktop_invalid_url)
                } else {
                    page = opened
                }
            }
            .onFailure { failure ->
                error = failure.message ?: context.getString(R.string.desktop_connect_failed)
            }
        loading = false
    }

    fun sendQuickKey(spec: QuickKeySpec) {
        val wv = webViewRef ?: return
        if (spec.modifier) {
            activeModifiers = if (spec.code in activeModifiers) activeModifiers - spec.code else activeModifiers + spec.code
            return
        }
        val ctrl = "ControlLeft" in activeModifiers
        val alt = "AltLeft" in activeModifiers
        val meta = "MetaLeft" in activeModifiers
        val shift = "ShiftLeft" in activeModifiers
        val payload = JSONObject().apply {
            put("code", spec.code)
            put("key", spec.key)
            put("ctrl", ctrl)
            put("alt", alt)
            put("meta", meta)
            put("shift", shift)
        }.toString()
        wv.evaluateJavascript("window.__cbTrackpad && window.__cbTrackpad.keyTap($payload);", null)
        if (activeModifiers.isNotEmpty()) activeModifiers = emptySet()
    }

    fun sendShortcut(code: String, key: String, ctrl: Boolean = false, meta: Boolean = false) {
        val wv = webViewRef ?: return
        val payload = JSONObject().apply {
            put("code", code)
            put("key", key)
            put("ctrl", ctrl)
            put("alt", false)
            put("meta", meta)
            put("shift", false)
        }.toString()
        wv.evaluateJavascript("window.__cbTrackpad && window.__cbTrackpad.keyTap($payload);", null)
    }

    BackHandler {
        when {
            showQuickKeys -> showQuickKeys = false
            manualTrackpad -> manualTrackpad = false
            else -> {
                val now = System.currentTimeMillis()
                if (now < backHintUntil) {
                    onBack()
                } else {
                    backHintUntil = now + 2000L
                }
            }
        }
    }

    val isTabletop = posture is FoldPosture.Tabletop
    val showTrackpadPane = isTabletop || manualTrackpad

    Surface(
        modifier = Modifier
            .fillMaxSize()
            .windowInsetsPadding(WindowInsets.ime),
        color = Color(0xFF09090B),
        contentColor = Color.White,
    ) {
        BoxWithConstraints(Modifier.fillMaxSize()) {
            val totalHeightPx = with(density) { maxHeight.toPx() }
            val topPaneHeightDp = when (val p = posture) {
                is FoldPosture.Tabletop -> {
                    val clampedTop = p.hingeTopPx.coerceIn((totalHeightPx * 0.3f).toInt(), (totalHeightPx * 0.7f).toInt())
                    with(density) { clampedTop.toDp() }
                }
                FoldPosture.Normal -> null
            }
            val hingeGapDp = when (val p = posture) {
                is FoldPosture.Tabletop -> with(density) { (p.hingeBottomPx - p.hingeTopPx).coerceAtLeast(0).toDp() }
                FoldPosture.Normal -> 0.dp
            }

            Column(Modifier.fillMaxSize()) {
                val desktopModifier = when {
                    topPaneHeightDp != null -> Modifier.fillMaxWidth().height(topPaneHeightDp)
                    showTrackpadPane -> Modifier.fillMaxWidth().weight(0.56f)
                    else -> Modifier.fillMaxWidth().weight(1f)
                }
                Box(desktopModifier.background(Color(0xFF09090B))) {
                    val currentPage = page
                    if (currentPage != null) {
                        DesktopWebView(
                            url = currentPage.url,
                            onWebViewReady = { webViewRef = it },
                            onPageLoaded = { pageReady = true },
                        )
                    }
                    if (loading || (currentPage != null && !pageReady)) {
                        Column(
                            modifier = Modifier.align(Alignment.Center),
                            horizontalAlignment = Alignment.CenterHorizontally,
                            verticalArrangement = Arrangement.spacedBy(12.dp),
                        ) {
                            CircularProgressIndicator(color = Color.White)
                            Text(
                                stringResource(R.string.desktop_connecting, resolvedTitle),
                                color = Color(0xFFD4D4D8),
                                style = MaterialTheme.typography.bodyMedium,
                            )
                        }
                    }
                    if (error != null && currentPage == null) {
                        Column(
                            modifier = Modifier
                                .align(Alignment.Center)
                                .padding(24.dp),
                            horizontalAlignment = Alignment.CenterHorizontally,
                            verticalArrangement = Arrangement.spacedBy(12.dp),
                        ) {
                            Text(
                                error.orEmpty(),
                                color = Color(0xFFFCA5A5),
                                style = MaterialTheme.typography.bodyMedium,
                            )
                            Row(horizontalArrangement = Arrangement.spacedBy(12.dp)) {
                                Button(onClick = { attempt++ }) {
                                    Text(stringResource(R.string.desktop_reconnect))
                                }
                                TextButton(onClick = onBack) {
                                    Text(stringResource(R.string.desktop_exit), color = Color.White)
                                }
                            }
                        }
                    }

                    // Collapsible floating control capsule at top-center.
                    FloatingControlPill(
                        title = resolvedTitle,
                        protocol = currentPage?.protocol.orEmpty(),
                        connected = currentPage != null && pageReady,
                        expanded = pillExpanded,
                        showQuickKeys = showQuickKeys,
                        showTrackpad = showTrackpadPane,
                        isTabletop = isTabletop,
                        orientation = orientation,
                        onToggleExpand = { pillExpanded = !pillExpanded },
                        onToggleQuickKeys = { showQuickKeys = !showQuickKeys },
                        onToggleTrackpad = { manualTrackpad = !manualTrackpad },
                        onCycleOrientation = {
                            orientation = when (orientation) {
                                OrientationMode.AUTO -> OrientationMode.LANDSCAPE
                                OrientationMode.LANDSCAPE -> OrientationMode.PORTRAIT
                                OrientationMode.PORTRAIT -> OrientationMode.AUTO
                            }
                        },
                        onReconnect = { attempt++ },
                        onExit = onBack,
                        modifier = Modifier
                            .align(Alignment.TopCenter)
                            .windowInsetsPadding(WindowInsets.statusBars)
                            .padding(top = 6.dp, start = 12.dp, end = 12.dp),
                    )

                    if (backHintUntil > 0L) {
                        Surface(
                            color = Color(0xCC18181B),
                            shape = RoundedCornerShape(999.dp),
                            modifier = Modifier
                                .align(Alignment.BottomCenter)
                                .padding(bottom = 20.dp),
                        ) {
                            Text(
                                stringResource(R.string.desktop_back_again_hint),
                                color = Color.White,
                                style = MaterialTheme.typography.bodySmall,
                                modifier = Modifier.padding(horizontal = 16.dp, vertical = 8.dp),
                            )
                        }
                    }
                }

                if (hingeGapDp > 0.dp) {
                    Spacer(
                        Modifier
                            .fillMaxWidth()
                            .height(hingeGapDp)
                            .background(Color.Black),
                    )
                }

                AnimatedVisibility(visible = showQuickKeys) {
                    QuickKeysBar(
                        activeModifiers = activeModifiers,
                        onKey = ::sendQuickKey,
                        onCopy = { sendShortcut("KeyC", "c", ctrl = true) },
                        onPaste = { sendShortcut("KeyV", "v", ctrl = true) },
                    )
                }

                if (showTrackpadPane) {
                    NativeTrackpadPane(
                        isTabletop = isTabletop,
                        onMove = { dx, dy, buttons ->
                            webViewRef?.evaluateJavascript(
                                "window.__cbTrackpad && window.__cbTrackpad.move($dx,$dy,$buttons);",
                                null,
                            )
                        },
                        onDown = { button, buttons ->
                            webViewRef?.evaluateJavascript(
                                "window.__cbTrackpad && window.__cbTrackpad.down($button,$buttons);",
                                null,
                            )
                        },
                        onUp = { button, buttons ->
                            webViewRef?.evaluateJavascript(
                                "window.__cbTrackpad && window.__cbTrackpad.up($button,$buttons);",
                                null,
                            )
                        },
                        onClick = { button ->
                            webViewRef?.evaluateJavascript(
                                "window.__cbTrackpad && window.__cbTrackpad.click($button);",
                                null,
                            )
                        },
                        onScroll = { dx, dy ->
                            webViewRef?.evaluateJavascript(
                                "window.__cbTrackpad && window.__cbTrackpad.wheel($dx,$dy);",
                                null,
                            )
                        },
                        modifier = Modifier
                            .fillMaxWidth()
                            .weight(if (topPaneHeightDp != null) 1f else 0.44f),
                    )
                }
            }
        }
    }
}

@SuppressLint("SetJavaScriptEnabled")
@Composable
private fun DesktopWebView(
    url: String,
    onWebViewReady: (WebView) -> Unit,
    onPageLoaded: () -> Unit,
) {
    val context = LocalContext.current
    val targetOrigin = remember(url) { Uri.parse(url) }
    val web = remember(url) {
        WebView(context).apply {
            layoutParams = LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.MATCH_PARENT)
            setBackgroundColor(android.graphics.Color.rgb(9, 9, 11))
            settings.javaScriptEnabled = true
            settings.domStorageEnabled = true
            settings.mediaPlaybackRequiresUserGesture = false
            settings.useWideViewPort = true
            settings.loadWithOverviewMode = true
            settings.setSupportZoom(false)
            settings.builtInZoomControls = false
            settings.displayZoomControls = false
            settings.allowFileAccess = false
            settings.allowContentAccess = false
            settings.mixedContentMode = WebSettings.MIXED_CONTENT_NEVER_ALLOW
            settings.userAgentString += " CraniBoxAndroid/${BuildConfig.VERSION_NAME} CraniBoxDesktopPage"
            fun isDesktopOrigin(uri: Uri) =
                NodeUrl.isLocal(uri.toString()) && uri.authority == targetOrigin.authority
            webViewClient = object : WebViewClient() {
                override fun shouldOverrideUrlLoading(view: WebView, request: WebResourceRequest): Boolean {
                    if (!request.isForMainFrame) return false
                    return !isDesktopOrigin(request.url)
                }

                override fun onPageFinished(view: WebView, loadedUrl: String) {
                    view.evaluateJavascript(TRACKPAD_BRIDGE_JS, null)
                    onPageLoaded()
                }
            }
            webChromeClient = object : WebChromeClient() {
                override fun onPermissionRequest(request: PermissionRequest) {
                    val origin = request.origin
                    if (origin != null && isDesktopOrigin(origin)) {
                        request.grant(request.resources)
                    } else {
                        request.deny()
                    }
                }
            }
            loadUrl(url)
        }
    }
    DisposableEffect(web) {
        onWebViewReady(web)
        onDispose {
            web.stopLoading()
            web.destroy()
        }
    }
    AndroidView(factory = { web }, modifier = Modifier.fillMaxSize())
}

@Composable
private fun FloatingControlPill(
    title: String,
    protocol: String,
    connected: Boolean,
    expanded: Boolean,
    showQuickKeys: Boolean,
    showTrackpad: Boolean,
    isTabletop: Boolean,
    orientation: OrientationMode,
    onToggleExpand: () -> Unit,
    onToggleQuickKeys: () -> Unit,
    onToggleTrackpad: () -> Unit,
    onCycleOrientation: () -> Unit,
    onReconnect: () -> Unit,
    onExit: () -> Unit,
    modifier: Modifier = Modifier,
) {
    Surface(
        modifier = modifier,
        color = Color(0xCC18181B),
        shape = RoundedCornerShape(999.dp),
        tonalElevation = 4.dp,
    ) {
        if (!expanded) {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(6.dp),
                modifier = Modifier
                    .border(1.dp, Color(0x33FFFFFF), RoundedCornerShape(999.dp))
                    .padding(horizontal = 10.dp, vertical = 4.dp),
            ) {
                Box(
                    Modifier
                        .size(7.dp)
                        .clip(CircleShape)
                        .background(if (connected) Color(0xFF4ADE80) else Color(0xFFFACC15)),
                )
                Text(
                    title,
                    color = Color.White,
                    fontSize = 12.sp,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                IconButton(onClick = onToggleExpand, modifier = Modifier.size(26.dp)) {
                    Icon(AppIcons.ExpandMore, contentDescription = stringResource(R.string.desktop_expand_bar), tint = Color.White, modifier = Modifier.size(18.dp))
                }
            }
        } else {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(2.dp),
                modifier = Modifier
                    .border(1.dp, Color(0x33FFFFFF), RoundedCornerShape(999.dp))
                    .padding(horizontal = 6.dp, vertical = 2.dp),
            ) {
                IconButton(onClick = onExit, modifier = Modifier.size(34.dp)) {
                    Icon(AppIcons.ArrowBack, contentDescription = stringResource(R.string.desktop_exit), tint = Color.White, modifier = Modifier.size(18.dp))
                }
                Box(
                    Modifier
                        .size(7.dp)
                        .clip(CircleShape)
                        .background(if (connected) Color(0xFF4ADE80) else Color(0xFFFACC15)),
                )
                Column(Modifier.padding(horizontal = 6.dp)) {
                    Text(
                        title,
                        color = Color.White,
                        fontSize = 12.sp,
                        fontWeight = FontWeight.Medium,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    if (protocol.isNotBlank() || isTabletop) {
                        Text(
                            buildString {
                                if (protocol.isNotBlank()) append(protocol)
                                if (isTabletop) {
                                    if (isNotEmpty()) append(" · ")
                                    append(stringResource(R.string.desktop_tabletop_badge))
                                }
                            },
                            color = Color(0xFFA1A1AA),
                            fontSize = 10.sp,
                            maxLines = 1,
                        )
                    }
                }
                IconButton(onClick = onToggleTrackpad, modifier = Modifier.size(34.dp)) {
                    Icon(
                        AppIcons.Mouse,
                        contentDescription = stringResource(R.string.desktop_trackpad),
                        tint = if (showTrackpad) Color(0xFF60A5FA) else Color.White,
                        modifier = Modifier.size(18.dp),
                    )
                }
                IconButton(onClick = onToggleQuickKeys, modifier = Modifier.size(34.dp)) {
                    Icon(
                        AppIcons.Keyboard,
                        contentDescription = stringResource(R.string.desktop_quick_keys),
                        tint = if (showQuickKeys) Color(0xFF60A5FA) else Color.White,
                        modifier = Modifier.size(18.dp),
                    )
                }
                IconButton(onClick = onCycleOrientation, modifier = Modifier.size(34.dp)) {
                    Icon(
                        AppIcons.ScreenRotation,
                        contentDescription = stringResource(R.string.desktop_rotate),
                        tint = if (orientation == OrientationMode.AUTO) Color.White else Color(0xFF60A5FA),
                        modifier = Modifier.size(18.dp),
                    )
                }
                IconButton(onClick = onReconnect, modifier = Modifier.size(34.dp)) {
                    Icon(AppIcons.Refresh, contentDescription = stringResource(R.string.desktop_reconnect), tint = Color.White, modifier = Modifier.size(18.dp))
                }
                IconButton(onClick = onToggleExpand, modifier = Modifier.size(34.dp)) {
                    Icon(AppIcons.ExpandLess, contentDescription = stringResource(R.string.desktop_collapse_bar), tint = Color(0xFFA1A1AA), modifier = Modifier.size(18.dp))
                }
            }
        }
    }
}

@Composable
private fun QuickKeysBar(
    activeModifiers: Set<String>,
    onKey: (QuickKeySpec) -> Unit,
    onCopy: () -> Unit,
    onPaste: () -> Unit,
) {
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .background(Color(0xFF141418))
            .horizontalScroll(rememberScrollState())
            .padding(horizontal = 8.dp, vertical = 6.dp),
        horizontalArrangement = Arrangement.spacedBy(6.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        QUICK_KEYS.forEach { spec ->
            val latched = spec.modifier && spec.code in activeModifiers
            Surface(
                onClick = { onKey(spec) },
                color = if (latched) Color(0xFF2563EB) else Color(0xFF27272A),
                shape = RoundedCornerShape(8.dp),
            ) {
                Text(
                    spec.label,
                    color = Color.White,
                    fontSize = 12.sp,
                    fontWeight = if (latched) FontWeight.SemiBold else FontWeight.Normal,
                    modifier = Modifier.padding(horizontal = 10.dp, vertical = 7.dp),
                )
            }
        }
        Surface(
            onClick = onCopy,
            color = Color(0xFF27272A),
            shape = RoundedCornerShape(8.dp),
        ) {
            Text(
                stringResource(R.string.desktop_key_copy),
                color = Color.White,
                fontSize = 12.sp,
                modifier = Modifier.padding(horizontal = 10.dp, vertical = 7.dp),
            )
        }
        Surface(
            onClick = onPaste,
            color = Color(0xFF27272A),
            shape = RoundedCornerShape(8.dp),
        ) {
            Text(
                stringResource(R.string.desktop_key_paste),
                color = Color.White,
                fontSize = 12.sp,
                modifier = Modifier.padding(horizontal = 10.dp, vertical = 7.dp),
            )
        }
    }
}

@Composable
private fun NativeTrackpadPane(
    isTabletop: Boolean,
    onMove: (Float, Float, Int) -> Unit,
    onDown: (Int, Int) -> Unit,
    onUp: (Int, Int) -> Unit,
    onClick: (Int) -> Unit,
    onScroll: (Float, Float) -> Unit,
    modifier: Modifier = Modifier,
) {
    var leftHeld by remember { mutableStateOf(false) }

    Column(
        modifier = modifier
            .background(Color(0xFF111115))
            .padding(10.dp),
        verticalArrangement = Arrangement.spacedBy(8.dp),
    ) {
        Box(
            modifier = Modifier
                .fillMaxWidth()
                .weight(1f)
                .clip(RoundedCornerShape(16.dp))
                .background(Color(0xFF1C1C22))
                .border(1.dp, Color(0x26FFFFFF), RoundedCornerShape(16.dp))
                .pointerInput(Unit) {
                    awaitEachGesture {
                        val first = awaitFirstDown(requireUnconsumed = false)
                        val startTime = System.currentTimeMillis()
                        var maxPointers = 1
                        var movedDistance = 0f
                        var lastSingle = first.position
                        var lastMid: Pair<Float, Float>? = null

                        while (true) {
                            val event = awaitPointerEvent()
                            val active = event.changes.filter { it.pressed }
                            if (active.size > maxPointers) maxPointers = active.size
                            if (active.isEmpty()) break

                            if (active.size >= 2) {
                                val mx = (active[0].position.x + active[1].position.x) / 2f
                                val my = (active[0].position.y + active[1].position.y) / 2f
                                val prev = lastMid
                                if (prev != null) {
                                    val dx = mx - prev.first
                                    val dy = my - prev.second
                                    movedDistance += hypot(dx, dy)
                                    if (abs(dx) > 0.5f || abs(dy) > 0.5f) {
                                        onScroll(-dx * 1.4f, -dy * 1.4f)
                                    }
                                }
                                lastMid = mx to my
                                active.forEach { if (it.positionChanged()) it.consume() }
                            } else {
                                lastMid = null
                                val p = active[0]
                                val dx = p.position.x - lastSingle.x
                                val dy = p.position.y - lastSingle.y
                                lastSingle = p.position
                                movedDistance += hypot(dx, dy)
                                if (abs(dx) > 0.4f || abs(dy) > 0.4f) {
                                    val w = size.width.coerceAtLeast(1).toFloat()
                                    val h = size.height.coerceAtLeast(1).toFloat()
                                    val speed = hypot(dx, dy)
                                    val gain = (1.15f + (speed / 28f).coerceAtMost(1.35f))
                                    val buttons = if (leftHeld) 1 else 0
                                    onMove((dx / w) * gain, (dy / h) * gain, buttons)
                                }
                                if (p.positionChanged()) p.consume()
                            }
                        }

                        val elapsed = System.currentTimeMillis() - startTime
                        if (movedDistance < 18f && elapsed < 320L) {
                            if (maxPointers >= 2) onClick(2) else onClick(0)
                        }
                    }
                },
            contentAlignment = Alignment.Center,
        ) {
            Text(
                stringResource(if (isTabletop) R.string.desktop_tabletop_hint else R.string.desktop_trackpad_hint),
                color = Color(0xFF71717A),
                style = MaterialTheme.typography.bodySmall,
            )
        }

        Row(
            modifier = Modifier.fillMaxWidth().height(44.dp),
            horizontalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            TrackpadMouseButton(
                label = stringResource(R.string.desktop_mouse_left),
                modifier = Modifier.weight(1f),
                onPress = {
                    leftHeld = true
                    onDown(0, 1)
                },
                onRelease = {
                    leftHeld = false
                    onUp(0, 0)
                },
            )
            TrackpadMouseButton(
                label = stringResource(R.string.desktop_mouse_right),
                modifier = Modifier.weight(1f),
                onPress = { onDown(2, 2) },
                onRelease = { onUp(2, 0) },
            )
        }
    }
}

@Composable
private fun TrackpadMouseButton(
    label: String,
    modifier: Modifier = Modifier,
    onPress: () -> Unit,
    onRelease: () -> Unit,
) {
    val interaction = remember { MutableInteractionSource() }
    var pressed by remember { mutableStateOf(false) }
    LaunchedEffect(interaction) {
        interaction.interactions.collect { event ->
            when (event) {
                is PressInteraction.Press -> {
                    pressed = true
                    onPress()
                }
                is PressInteraction.Release, is PressInteraction.Cancel -> {
                    if (pressed) {
                        pressed = false
                        onRelease()
                    }
                }
            }
        }
    }
    Surface(
        onClick = {},
        interactionSource = interaction,
        color = if (pressed) Color(0xFF3F3F46) else Color(0xFF27272A),
        shape = RoundedCornerShape(12.dp),
        modifier = modifier.fillMaxSize(),
    ) {
        Box(contentAlignment = Alignment.Center) {
            Text(label, color = Color.White, fontSize = 13.sp, fontWeight = FontWeight.Medium)
        }
    }
}

private const val TRACKPAD_BRIDGE_JS = """
(function() {
  if (window.__cbTrackpad) return;
  var cx = 0.5, cy = 0.5;
  function clamp(v) { return Math.max(0, Math.min(1, v)); }
  function stage() { return document.getElementById('stage') || document.querySelector('canvas') || document.body; }
  function frameRect() {
    var v = document.getElementById('screen') || document.querySelector('video, canvas');
    if (!v) return { left: 0, top: 0, width: window.innerWidth || 1, height: window.innerHeight || 1 };
    var r = v.getBoundingClientRect();
    if (v.videoWidth && v.videoHeight && r.width > 0 && r.height > 0) {
      var scale = Math.min(r.width / v.videoWidth, r.height / v.videoHeight);
      var w = v.videoWidth * scale, h = v.videoHeight * scale;
      return { left: r.left + (r.width - w) / 2, top: r.top + (r.height - h) / 2, width: w, height: h };
    }
    return r;
  }
  function coords() {
    var r = frameRect();
    return { x: r.left + cx * r.width, y: r.top + cy * r.height };
  }
  window.__cbTrackpad = {
    move: function(dx, dy, buttons) {
      cx = clamp(cx + dx);
      cy = clamp(cy + dy);
      var p = coords(), s = stage();
      if (!s) return;
      s.dispatchEvent(new MouseEvent('mousemove', { clientX: p.x, clientY: p.y, buttons: buttons || 0, bubbles: true, cancelable: true }));
    },
    down: function(button, buttons) {
      var p = coords(), s = stage();
      if (!s) return;
      s.dispatchEvent(new MouseEvent('mousedown', { clientX: p.x, clientY: p.y, button: button, buttons: buttons || 1, detail: 1, bubbles: true, cancelable: true }));
    },
    up: function(button, buttons) {
      var p = coords();
      window.dispatchEvent(new MouseEvent('mouseup', { clientX: p.x, clientY: p.y, button: button, buttons: buttons || 0, detail: 1, bubbles: true, cancelable: true }));
    },
    click: function(button) {
      var bit = button === 2 ? 2 : (button === 1 ? 4 : 1);
      this.down(button, bit);
      this.up(button, 0);
    },
    wheel: function(dx, dy) {
      var p = coords(), s = stage();
      if (!s) return;
      s.dispatchEvent(new WheelEvent('wheel', { clientX: p.x, clientY: p.y, deltaX: dx, deltaY: dy, deltaMode: 0, bubbles: true, cancelable: true }));
    },
    keyTap: function(spec) {
      var s = stage();
      if (!s) return;
      if (s.focus) s.focus({ preventScroll: true });
      var init = {
        code: spec.code,
        key: spec.key,
        ctrlKey: !!spec.ctrl,
        altKey: !!spec.alt,
        metaKey: !!spec.meta,
        shiftKey: !!spec.shift,
        bubbles: true,
        cancelable: true
      };
      s.dispatchEvent(new KeyboardEvent('keydown', init));
      s.dispatchEvent(new KeyboardEvent('keyup', init));
    },
    notifyResize: function() {
      window.dispatchEvent(new Event('resize'));
    }
  };
})();
"""
