package com.cranibox.android.ui.phone

import android.annotation.SuppressLint
import android.app.AlertDialog
import android.content.ComponentName
import android.content.Intent
import android.net.Uri
import android.os.Bundle
import android.provider.Settings
import android.view.KeyEvent
import android.view.MotionEvent
import androidx.activity.compose.BackHandler
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ColumnScope
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import com.cranibox.android.ui.AppIcons
import androidx.compose.material3.Button
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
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
import androidx.compose.runtime.produceState
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.unit.dp
import androidx.compose.ui.viewinterop.AndroidView
import com.cranibox.android.AgentOverlayService
import com.cranibox.android.AgentScreenView
import com.cranibox.android.AndroidPhone
import com.cranibox.android.NodeService
import com.cranibox.android.R
import com.cranibox.android.node
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch

internal object VirtualScreenGeometry {
    data class Point(val x: Int, val y: Int, val inside: Boolean)

    fun map(
        viewWidth: Int,
        viewHeight: Int,
        displayWidth: Int,
        displayHeight: Int,
        x: Float,
        y: Float,
    ): Point? {
        if (viewWidth <= 0 || viewHeight <= 0 || displayWidth <= 0 || displayHeight <= 0) return null
        val scale = minOf(viewWidth.toFloat() / displayWidth, viewHeight.toFloat() / displayHeight)
        if (scale <= 0f || !scale.isFinite()) return null
        val shownW = displayWidth * scale
        val shownH = displayHeight * scale
        val left = (viewWidth - shownW) / 2f
        val top = (viewHeight - shownH) / 2f
        val rawX = ((x - left) / scale).toInt()
        val rawY = ((y - top) / scale).toInt()
        val inside = rawX in 0 until displayWidth && rawY in 0 until displayHeight
        return Point(
            x = rawX.coerceIn(0, displayWidth - 1),
            y = rawY.coerceIn(0, displayHeight - 1),
            inside = inside,
        )
    }
}

private data class TouchCommand(val action: Int, val x: Int, val y: Int)

@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun PreviewScreen(onBack: () -> Unit) {
    val context = LocalContext.current
    val app = context.node
    val connected by app.phone.connected.collectAsState()
    val hasFrame by app.phone.hasFrame.collectAsState(app.phone.frames.value != null)
    val inputIssue by app.phone.inputIssue.collectAsState()
    var chooseApp by remember(connected) { mutableStateOf(false) }
    val available by AgentOverlayService.available.collectAsState()
    val requested by AgentOverlayService.requested.collectAsState()
    val paused by produceState(initialValue = app.bridge.paused, key1 = app) { while (true) { value = app.bridge.paused; delay(500) } }
    var takeover by remember { mutableStateOf(false) }
    LaunchedEffect(connected, paused) {
        if (!connected || paused) {
            takeover = false
            chooseApp = false
        }
    }
    DisposableEffect(Unit) {
        app.agentScreenVisible.value = true
        onDispose { app.agentScreenVisible.value = false }
    }
    BackHandler(onBack = onBack)
    Column(Modifier.fillMaxSize()) {
        TopAppBar(
            title = { Text(stringResource(R.string.preview_title)) },
            navigationIcon = {
                IconButton(onClick = onBack) { Icon(AppIcons.ArrowBack, contentDescription = "返回") }
            },
            actions = {
                if (connected && hasFrame && !paused) {
                    TextButton(onClick = { chooseApp = !chooseApp }) {
                        Text(stringResource(if (chooseApp) R.string.preview_full else R.string.preview_open))
                    }
                }
            },
        )
        Text(
            when {
                !connected -> "手机控制未连接"
                paused -> "Agent 已暂停 · 画面仍可查看"
                !hasFrame || chooseApp -> stringResource(R.string.preview_launch)
                else -> "手机控制已连接 · 实时画面"
            },
            modifier = Modifier.padding(horizontal = 16.dp),
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
        if (connected && !paused && (!hasFrame || chooseApp)) {
            DisplayApps(Modifier.weight(1f), onStarted = { chooseApp = false })
        } else {
            DisplayPreview(
                connected = connected,
                paused = paused,
                takeover = takeover,
                inputIssue = inputIssue,
                onDismissIssue = { app.phone.clearInputIssue() },
                onTakeover = {
                    if (it) app.phone.clearInputIssue()
                    takeover = it
                },
            )
        }
        Row(Modifier.fillMaxWidth().padding(16.dp), horizontalArrangement = Arrangement.spacedBy(8.dp)) {
            OutlinedButton(onClick = {
                if (available) {
                    AgentOverlayService.setRequested(context, !requested)
                } else {
                    AlertDialog.Builder(context).setTitle(context.getString(R.string.overlay_dialog_title))
                        .setMessage(context.getString(R.string.overlay_dialog_message))
                        .setPositiveButton(context.getString(R.string.overlay_open_accessibility)) { _, _ ->
                            AgentOverlayService.setRequested(context, true)
                            val component = ComponentName(context, AgentOverlayService::class.java).flattenToString()
                            val bundle = Bundle().apply { putString(":settings:fragment_args_key", component) }
                            val intent = Intent(Settings.ACTION_ACCESSIBILITY_SETTINGS)
                                .putExtra(":settings:fragment_args_key", component)
                                .putExtra(":settings:show_fragment_args", bundle)
                            runCatching { context.startActivity(intent) }
                                .onFailure { runCatching { context.startActivity(Intent(Settings.ACTION_SETTINGS)) } }
                        }
                        .setNeutralButton(context.getString(R.string.overlay_open_app_info)) { _, _ ->
                            val appInfo = Intent(
                                Settings.ACTION_APPLICATION_DETAILS_SETTINGS,
                                Uri.fromParts("package", context.packageName, null),
                            )
                            runCatching { context.startActivity(appInfo) }
                        }
                        .setNegativeButton(context.getString(R.string.cancel), null)
                        .show()
                }
            }, modifier = Modifier.weight(1f)) {
                Text(
                    when {
                        !available -> "开启跨应用悬浮窗"
                        !requested -> "显示悬浮窗"
                        else -> "关闭悬浮窗"
                    },
                )
            }
            Button(onClick = {
                context.startForegroundService(
                    Intent(context, NodeService::class.java).setAction(if (paused) NodeService.RESUME else NodeService.EMERGENCY),
                )
            }, modifier = Modifier.weight(1f)) {
                Text(if (paused) stringResource(R.string.emergency_resume) else stringResource(R.string.emergency_stop))
            }
        }
    }
}

@Composable
private fun ColumnScope.DisplayPreview(
    connected: Boolean,
    paused: Boolean,
    takeover: Boolean,
    inputIssue: AndroidPhone.InputIssue?,
    onDismissIssue: () -> Unit,
    onTakeover: (Boolean) -> Unit,
) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    val touchChannel = remember { Channel<TouchCommand>(Channel.UNLIMITED) }

    // All shell helper Binder IPC runs off the main thread so taps/drags never block or crash the UI.
    LaunchedEffect(Unit) {
        launch(Dispatchers.IO) {
            var next: TouchCommand? = null
            while (true) {
                var cmd = next ?: touchChannel.receiveCatching().getOrNull() ?: break
                next = null
                // Coalesce queued MOVE events so fast drags stay responsive without lagging behind.
                if (cmd.action == MotionEvent.ACTION_MOVE) {
                    while (true) {
                        val peeked = touchChannel.tryReceive().getOrNull() ?: break
                        if (peeked.action == MotionEvent.ACTION_MOVE) {
                            cmd = peeked
                        } else {
                            next = peeked
                            break
                        }
                    }
                }
                context.node.phone.touch(cmd.action, cmd.x, cmd.y)
            }
        }
    }

    LaunchedEffect(takeover, connected, paused) {
        if (!takeover || !connected || paused) {
            touchChannel.trySend(TouchCommand(MotionEvent.ACTION_CANCEL, 0, 0))
        }
    }

    DisposableEffect(Unit) {
        onDispose {
            touchChannel.trySend(TouchCommand(MotionEvent.ACTION_CANCEL, 0, 0))
            touchChannel.close()
        }
    }

    Row(
        Modifier.fillMaxWidth().padding(horizontal = 16.dp, vertical = 4.dp),
        horizontalArrangement = Arrangement.SpaceBetween,
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Text(
            stringResource(if (takeover) R.string.preview_takeover_on else R.string.preview_takeover_off),
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            modifier = Modifier.weight(1f).padding(end = 12.dp),
        )
        Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
            if (takeover && connected && !paused) {
                FilledTonalButton(onClick = {
                    scope.launch(Dispatchers.IO) {
                        context.node.phone.key(KeyEvent.KEYCODE_BACK, 0)
                    }
                }) {
                    Text(stringResource(R.string.preview_virtual_back))
                }
            }
            Text(stringResource(R.string.preview_takeover), style = MaterialTheme.typography.labelLarge)
            Switch(checked = takeover, onCheckedChange = onTakeover, enabled = connected && !paused)
        }
    }
    if (inputIssue != null) {
        Card(
            colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.errorContainer),
            modifier = Modifier.fillMaxWidth().padding(horizontal = 16.dp, vertical = 4.dp),
        ) {
            Column(Modifier.fillMaxWidth().padding(12.dp), verticalArrangement = Arrangement.spacedBy(6.dp)) {
                Text(
                    if (inputIssue.permissionDenied) stringResource(R.string.preview_input_permission_hint)
                    else stringResource(R.string.preview_input_failed, inputIssue.message),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onErrorContainer,
                )
                Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    if (inputIssue.permissionDenied) {
                        TextButton(onClick = {
                            runCatching { context.startActivity(Intent(Settings.ACTION_APPLICATION_DEVELOPMENT_SETTINGS)) }
                                .onFailure { runCatching { context.startActivity(Intent(Settings.ACTION_SETTINGS)) } }
                        }) {
                            Text(stringResource(R.string.preview_open_dev_options))
                        }
                    }
                    TextButton(onClick = onDismissIssue) {
                        Text(stringResource(R.string.dismiss))
                    }
                }
            }
        }
    }
    AndroidView(
        factory = { ctx ->
            AgentScreenView(ctx).apply {
                contentDescription = "Agent 虚拟屏"
                var activePointerId = MotionEvent.INVALID_POINTER_ID
                @SuppressLint("ClickableViewAccessibility")
                setOnTouchListener { view, event ->
                    val enabled = view.getTag(R.id.preview_takeover_tag) as? Boolean ?: false
                    if (!enabled) {
                        if (activePointerId != MotionEvent.INVALID_POINTER_ID) {
                            activePointerId = MotionEvent.INVALID_POINTER_ID
                            view.parent?.requestDisallowInterceptTouchEvent(false)
                            touchChannel.trySend(TouchCommand(MotionEvent.ACTION_CANCEL, 0, 0))
                        }
                        return@setOnTouchListener false
                    }
                    val dw = ctx.node.phone.displayWidth
                    val dh = ctx.node.phone.displayHeight
                    if (dw <= 0 || dh <= 0 || view.width <= 0 || view.height <= 0) return@setOnTouchListener true
                    when (event.actionMasked) {
                        MotionEvent.ACTION_DOWN -> {
                            val pt = VirtualScreenGeometry.map(view.width, view.height, dw, dh, event.x, event.y)
                            if (pt != null && pt.inside) {
                                activePointerId = event.getPointerId(0)
                                view.parent?.requestDisallowInterceptTouchEvent(true)
                                touchChannel.trySend(TouchCommand(MotionEvent.ACTION_DOWN, pt.x, pt.y))
                            }
                        }
                        MotionEvent.ACTION_MOVE -> {
                            val idx = event.findPointerIndex(activePointerId)
                            if (idx >= 0) {
                                val pt = VirtualScreenGeometry.map(view.width, view.height, dw, dh, event.getX(idx), event.getY(idx))
                                if (pt != null) touchChannel.trySend(TouchCommand(MotionEvent.ACTION_MOVE, pt.x, pt.y))
                            }
                        }
                        MotionEvent.ACTION_POINTER_UP -> {
                            val liftedId = event.getPointerId(event.actionIndex)
                            if (liftedId == activePointerId) {
                                val idx = event.actionIndex
                                val pt = VirtualScreenGeometry.map(view.width, view.height, dw, dh, event.getX(idx), event.getY(idx))
                                activePointerId = MotionEvent.INVALID_POINTER_ID
                                view.parent?.requestDisallowInterceptTouchEvent(false)
                                if (pt != null) touchChannel.trySend(TouchCommand(MotionEvent.ACTION_UP, pt.x, pt.y))
                                else touchChannel.trySend(TouchCommand(MotionEvent.ACTION_CANCEL, 0, 0))
                            }
                        }
                        MotionEvent.ACTION_UP -> {
                            val idx = event.findPointerIndex(activePointerId)
                            if (idx >= 0) {
                                val pt = VirtualScreenGeometry.map(view.width, view.height, dw, dh, event.getX(idx), event.getY(idx))
                                activePointerId = MotionEvent.INVALID_POINTER_ID
                                view.parent?.requestDisallowInterceptTouchEvent(false)
                                if (pt != null) touchChannel.trySend(TouchCommand(MotionEvent.ACTION_UP, pt.x, pt.y))
                                else touchChannel.trySend(TouchCommand(MotionEvent.ACTION_CANCEL, 0, 0))
                            }
                        }
                        MotionEvent.ACTION_CANCEL -> {
                            if (activePointerId != MotionEvent.INVALID_POINTER_ID) {
                                activePointerId = MotionEvent.INVALID_POINTER_ID
                                view.parent?.requestDisallowInterceptTouchEvent(false)
                                touchChannel.trySend(TouchCommand(MotionEvent.ACTION_CANCEL, 0, 0))
                            }
                        }
                    }
                    true
                }
            }
        },
        update = { it.setTag(R.id.preview_takeover_tag, takeover && connected && !paused) },
        modifier = Modifier.fillMaxWidth().weight(1f).padding(16.dp),
    )
}
