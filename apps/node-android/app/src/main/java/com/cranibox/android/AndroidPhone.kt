package com.cranibox.android

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.graphics.Bitmap
import android.graphics.PixelFormat
import android.hardware.display.DisplayManager
import android.media.ImageReader
import android.os.Bundle
import android.os.Handler
import android.os.HandlerThread
import android.os.IBinder
import android.os.ParcelFileDescriptor
import android.os.SystemClock
import android.util.DisplayMetrics
import android.view.Display
import android.view.MotionEvent
import com.cranibox.android.core.bridge.*
import com.cranibox.android.shell.ShellClient
import com.cranibox.android.shell.ShellProtocol
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.asStateFlow
import java.io.ByteArrayOutputStream
import java.io.Closeable
import java.util.concurrent.CopyOnWriteArraySet
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger
import kotlin.math.roundToInt

class AndroidPhone(private val app: NodeApp) : PhoneControl, PhoneRemoteBackend {
    private val lock = Any()
    private val frameLock = Any()
    private val pauseLock = Any()
    private val prefs by lazy { app.getSharedPreferences("phone-remote-desktop", Context.MODE_PRIVATE) }
    @Volatile private var client: ShellClient? = null
    @Volatile private var inputPaused = false
    private var death: IBinder.DeathRecipient? = null
    @Volatile private var reader: ImageReader? = null
    private var frame: Bitmap? = null
    private var worker: HandlerThread? = null
    private val virtualStreamListeners = CopyOnWriteArraySet<(VideoPacket) -> Unit>()
    private val metaListeners = CopyOnWriteArraySet<() -> Unit>()
    @Volatile private var virtualJpegBytes: ByteArray? = null
    @Volatile private var virtualJpegEncodedSeq: Long = -1L
    private val previewConsumers = AtomicInteger(0)
    @Volatile private var mainRealWidth: Int = 0
    @Volatile private var mainRealHeight: Int = 0
    @Volatile private var virtualJpegSeq: Long = 0L
    private val mainStream by lazy {
        MainScreenStream(
            displayManager = app.getSystemService(DisplayManager::class.java),
            startMirror = { w, h, density, srcW, srcH, surface ->
                val helper = client ?: return@MainScreenStream false
                runCatching {
                    helper.call(ShellProtocol.MAIN_MIRROR_START, Bundle().apply {
                        putInt("width", w)
                        putInt("height", h)
                        putInt("density", density)
                        putInt("src_width", srcW)
                        putInt("src_height", srcH)
                    }, surface).getBoolean(ShellProtocol.KEY_OK)
                }.getOrDefault(false)
            },
            stopMirror = {
                runCatching { client?.call(ShellProtocol.MAIN_MIRROR_STOP) }
            },
            onMetaChanged = { realW, realH, _, _, _ ->
                mainRealWidth = realW
                mainRealHeight = realH
                metaListeners.forEach { runCatching { it() } }
            },
        )
    }
    private var info = PhoneStatus(false, null, 0, 0, false)
    val connected = MutableStateFlow(false)
    private val mutableAllowMainRemote = MutableStateFlow(true)
    val allowMainRemote = mutableAllowMainRemote.asStateFlow()
    private val previewFrames = MutableStateFlow<Bitmap?>(null)
    private val rawFrameAvailable = MutableStateFlow(false)
    // Published bitmaps are immutable snapshots. Never recycle them while a View may draw them.
    val frames = previewFrames.asStateFlow()
    val hasFrame = rawFrameAvailable.asStateFlow()
    data class InputIssue(val permissionDenied: Boolean, val message: String)
    private val mutableInputIssue = MutableStateFlow<InputIssue?>(null)
    val inputIssue = mutableInputIssue.asStateFlow()
    @Volatile var displayWidth: Int = 0
        private set
    @Volatile var displayHeight: Int = 0
        private set

    init {
        mutableAllowMainRemote.value = prefs.getBoolean(PREF_ALLOW_MAIN_REMOTE, true)
    }

    fun setAllowMainRemote(allow: Boolean) {
        mutableAllowMainRemote.value = allow
        prefs.edit().putBoolean(PREF_ALLOW_MAIN_REMOTE, allow).apply()
        runCatching { client?.call(ShellProtocol.MAIN_POLICY, Bundle().apply { putBoolean("allow", allow) }) }
        if (!allow) stopMainMirror()
    }

    fun clearInputIssue() {
        mutableInputIssue.value = null
    }

    fun setPreviewVisible(visible: Boolean) {
        val count = if (visible) previewConsumers.incrementAndGet()
        else previewConsumers.updateAndGet { (it - 1).coerceAtLeast(0) }
        if (count == 0) {
            previewFrames.value = null
            return
        }
        synchronized(frameLock) {
            frame?.let { previewFrames.value = previewBitmap(it) }
        }
    }

    private fun previewBitmap(source: Bitmap): Bitmap {
        val previewScale = minOf(1f, 540f / minOf(source.width, source.height))
        val scaled = Bitmap.createScaledBitmap(
            source,
            (source.width * previewScale).toInt().coerceAtLeast(1),
            (source.height * previewScale).toInt().coerceAtLeast(1),
            true,
        )
        return if (scaled === source) source.copy(Bitmap.Config.ARGB_8888, false) else scaled
    }

    fun attach(helper: ShellClient) = synchronized(lock) {
        if (client?.binder == helper.binder && connected.value) return@synchronized
        disconnect()
        val metrics = DisplayMetrics()
        @Suppress("DEPRECATION")
        app.getSystemService(DisplayManager::class.java).getDisplay(Display.DEFAULT_DISPLAY).getRealMetrics(metrics)
        mainRealWidth = maxOf(1, metrics.widthPixels)
        mainRealHeight = maxOf(1, metrics.heightPixels)
        // Keep frames and Binder transfers bounded on high-resolution phones.
        val scale = minOf(1.0, 1920.0 / maxOf(metrics.widthPixels, metrics.heightPixels))
        val width = maxOf(1, (metrics.widthPixels * scale).toInt())
        val height = maxOf(1, (metrics.heightPixels * scale).toInt())
        val density = (metrics.densityDpi * scale).toInt().coerceIn(72, 1000)
        val thread = HandlerThread("cranibox-frames").apply { start() }
        worker = thread
        displayWidth = width
        displayHeight = height
        val images = ImageReader.newInstance(width, height, PixelFormat.RGBA_8888, 3)
        reader = images
        val handler = Handler(thread.looper)
        var lastFrameAt = 0L
        var pending = false
        val process = Runnable {
            pending = false
            if (reader !== images) return@Runnable
            lastFrameAt = SystemClock.uptimeMillis()
            val image = runCatching { images.acquireLatestImage() }.getOrNull() ?: return@Runnable
            image.use {
                val plane = it.planes[0]
                val paddedWidth = plane.rowStride / plane.pixelStride
                val padded = Bitmap.createBitmap(paddedWidth, height, Bitmap.Config.ARGB_8888)
                padded.copyPixelsFromBuffer(plane.buffer)
                val crop = Bitmap.createBitmap(padded, 0, 0, width, height)
                if (crop !== padded) padded.recycle()
                synchronized(frameLock) {
                    if (reader === images) {
                        frame?.recycle(); frame = crop
                        virtualJpegSeq++
                        rawFrameAvailable.value = true
                        if (previewConsumers.get() > 0) {
                            previewFrames.value = previewBitmap(crop)
                        }
                        if (virtualStreamListeners.isNotEmpty()) {
                            val jpegOut = ByteArrayOutputStream(64 * 1024)
                            if (crop.compress(Bitmap.CompressFormat.JPEG, 76, jpegOut)) {
                                val jpegBytes = jpegOut.toByteArray()
                                virtualJpegBytes = jpegBytes
                                virtualJpegEncodedSeq = virtualJpegSeq
                                val packet = VideoPacket(
                                    codec = "jpeg",
                                    flags = 0,
                                    ptsUs = SystemClock.elapsedRealtimeNanos() / 1000L,
                                    data = jpegBytes,
                                    width = width,
                                    height = height,
                                )
                                virtualStreamListeners.forEach { listener -> runCatching { listener(packet) } }
                            }
                        }
                    } else crop.recycle()
                }
            }
        }
        images.setOnImageAvailableListener({
            if (!pending && reader === images) {
                pending = true
                // Keep idle phones cheap while preserving a responsive preview and stream.
                val intervalMs = when {
                    virtualStreamListeners.isNotEmpty() -> 33L
                    previewConsumers.get() > 0 -> 100L
                    else -> 500L
                }
                // Delay rather than drop the last frame of a short update (e.g. typed text).
                handler.postDelayed(process, (lastFrameAt + intervalMs - SystemClock.uptimeMillis()).coerceAtLeast(0))
            }
        }, handler)
        val recipient = IBinder.DeathRecipient { synchronized(lock) { if (client?.binder == helper.binder) disconnect() } }
        try {
            helper.binder.linkToDeath(recipient, 0)
            val result = helper.call(ShellProtocol.DISPLAY, Bundle().apply {
                putInt("width", width); putInt("height", height); putInt("density", density); putBoolean("paused", inputPaused)
            }, images.surface)
            val displayId = result.getInt("display_id", -1)
            check(displayId > Display.DEFAULT_DISPLAY) { "helper did not create an isolated display" }
            synchronized(pauseLock) {
                client = helper
                helper.call(ShellProtocol.PAUSE, Bundle().apply { putBoolean("paused", inputPaused) })
                helper.call(ShellProtocol.MAIN_POLICY, Bundle().apply { putBoolean("allow", mutableAllowMainRemote.value) })
            }
            death = recipient
            info = PhoneStatus(true, displayId, width, height, result.getBoolean("trusted"))
            connected.value = true
        } catch (e: Exception) {
            helper.binder.unlinkToDeath(recipient, 0)
            disconnect()
            throw e
        }
    }

    fun disconnect(stopHelper: Boolean = false) = synchronized(lock) {
        stopMainMirrorLocked()
        val old = client
        death?.let { runCatching { old?.binder?.unlinkToDeath(it, 0) } }
        runCatching { old?.call(if (stopHelper) ShellProtocol.EXIT else ShellProtocol.RELEASE) }
        client = null
        death = null
        connected.value = false
        mutableInputIssue.value = null
        info = PhoneStatus(false, null, 0, 0, false)
        val oldReader = reader
        reader = null
        oldReader?.setOnImageAvailableListener(null, null)
        // Close on the frame thread, after callbacks holding an Image have completed.
        worker?.let { Handler(it.looper).post { oldReader?.close() } } ?: oldReader?.close()
        // Drain already-posted callbacks before recycling the final frame.
        worker?.quitSafely(); worker = null
        virtualStreamListeners.clear()
        metaListeners.clear()
        virtualJpegBytes = null
        virtualJpegEncodedSeq = -1L
        rawFrameAvailable.value = false
        synchronized(frameLock) { frame?.recycle(); frame = null; previewFrames.value = null }
    }

    override fun status(): PhoneStatus = synchronized(lock) { info }

    override fun setPaused(paused: Boolean) = synchronized(pauseLock) {
        inputPaused = paused
        // Independent of the input lock so an emergency stop interrupts long typing/gestures.
        runCatching { client?.call(ShellProtocol.PAUSE, Bundle().apply { putBoolean("paused", paused) }) }
        Unit
    }

    override fun screenshot(region: IntArray?): Png? = synchronized(frameLock) {
        val latest = frame ?: return@synchronized null
        val crop = if (region == null) latest else Bitmap.createBitmap(latest, region[0], region[1], region[2] - region[0], region[3] - region[1])
        try {
            val out = ByteArrayOutputStream()
            check(crop.compress(Bitmap.CompressFormat.PNG, 100, out))
            Png(out.toByteArray(), crop.width, crop.height)
        } finally { if (crop !== latest) crop.recycle() }
    }

    private fun call(action: String, args: Bundle = Bundle()): Bundle = synchronized(lock) {
        check(connected.value) { "helper disconnected" }
        requireNotNull(client).call(action, args)
    }

    private fun handleInputResultDetailed(result: Bundle): RemoteActionResult {
        val ok = result.getBoolean(ShellProtocol.KEY_OK)
        if (ok) {
            if (mutableInputIssue.value != null) mutableInputIssue.value = null
            return RemoteActionResult(ok = true)
        }
        val code = result.getString(ShellProtocol.KEY_ERROR_CODE) ?: ShellProtocol.ERR_FAILED
        val message = result.getString(ShellProtocol.KEY_ERROR).orEmpty()
        if (code != ShellProtocol.ERR_PAUSED) {
            val permissionDenied = code == ShellProtocol.ERR_PERMISSION ||
                message.contains("INJECT_EVENTS", ignoreCase = true) ||
                message.contains("permission", ignoreCase = true)
            mutableInputIssue.value = InputIssue(
                permissionDenied = permissionDenied,
                message = message.ifBlank { "Input injection failed" },
            )
            return RemoteActionResult(
                ok = false,
                errorCode = if (permissionDenied) ShellProtocol.ERR_PERMISSION else code,
                error = message.ifBlank { "Input injection failed" },
            )
        }
        return RemoteActionResult(ok = false, errorCode = code, error = message.ifBlank { "phone control paused" })
    }

    private fun callInputDetailed(action: String, args: Bundle): RemoteActionResult = try {
        handleInputResultDetailed(call(action, args))
    } catch (t: Throwable) {
        val message = t.message ?: t.javaClass.simpleName
        val permissionDenied = t is SecurityException ||
            message.contains("INJECT_EVENTS", ignoreCase = true)
        mutableInputIssue.value = InputIssue(permissionDenied = permissionDenied, message = message)
        RemoteActionResult(
            ok = false,
            errorCode = if (permissionDenied) ShellProtocol.ERR_PERMISSION else ShellProtocol.ERR_FAILED,
            error = message,
        )
    }

    private fun callInput(action: String, args: Bundle): Boolean = callInputDetailed(action, args).ok

    fun touch(action: Int, x: Int, y: Int): Boolean = callInput(ShellProtocol.TOUCH, Bundle().apply {
        putInt("action", action)
        putInt("x", x)
        putInt("y", y)
    })

    override fun tap(x: Int, y: Int) = stroke(listOf(StrokePoint(x, y, 0), StrokePoint(x, y, 40)))
    override fun stroke(points: List<StrokePoint>) = callInput(ShellProtocol.STROKE, Bundle().apply {
        putIntArray("x", points.map { it.x }.toIntArray()); putIntArray("y", points.map { it.y }.toIntArray())
        putLongArray("t", points.map { it.tMs }.toLongArray())
    })

    override fun key(keyCode: Int, metaState: Int): Boolean {
        // Send the parsed name too, so the privileged side independently enforces the whitelist.
        val name = KEY_NAMES.firstOrNull { Keys.parse(it) == KeyChord(keyCode, metaState) } ?: return false
        return callInput(ShellProtocol.KEY, Bundle().apply { putInt("code", keyCode); putInt("meta", metaState); putString("name", name) })
    }

    override fun typeAscii(text: String) = callInput(ShellProtocol.TYPE, Bundle().apply { putString("text", text) })

    override fun paste(text: String): Boolean {
        // Android restricts clipboard access to a focused app. Fail visibly if the OS refuses it.
        val done = CountDownLatch(1)
        var copied = false
        Handler(app.mainLooper).post {
            try {
                copied = runCatching {
                app.getSystemService(ClipboardManager::class.java).setPrimaryClip(ClipData.newPlainText("Cranibox Agent", text))
                }.isSuccess
            } finally { done.countDown() }
        }
        if (!done.await(2, TimeUnit.SECONDS) || !copied) return false
        val chord = requireNotNull(Keys.parse("ctrl+v"))
        return key(chord.keyCode, chord.metaState)
    }

    override fun tasks(): List<PhoneTask> = call(ShellProtocol.TASKS).let { result ->
        val ids = result.getIntArray("ids") ?: return emptyList()
        val packages = result.getStringArray("packages") ?: return emptyList()
        ids.zip(packages).map { (id, pkg) -> PhoneTask(id, pkg) }
    }

    override fun focusTask(id: Int) = call(ShellProtocol.FOCUS, Bundle().apply { putInt("id", id) }).getBoolean("ok")

    @Suppress("DEPRECATION")
    override fun apps(): List<PhoneApp> = app.packageManager.queryIntentActivities(
        Intent(Intent.ACTION_MAIN).addCategory(Intent.CATEGORY_LAUNCHER), 0,
    ).map { PhoneApp(it.activityInfo.packageName, it.loadLabel(app.packageManager).toString()) }.distinctBy { it.packageName }

    override fun openApp(packageName: String): OpenAppResult {
        val result = call(ShellProtocol.OPEN, Bundle().apply { putString("package", packageName) }).getString("result")
        return OpenAppResult.entries.firstOrNull { it.wire == result } ?: OpenAppResult.ERROR
    }

    // --- PhoneRemoteBackend (remote desktop server for other paired devices) ---

    override fun remoteStatus(): RemotePhoneStatus = synchronized(lock) {
        refreshRealMainMetrics()
        RemotePhoneStatus(
            connected = connected.value,
            paused = inputPaused,
            mainAllowed = mutableAllowMainRemote.value,
            mainWidth = mainRealWidth,
            mainHeight = mainRealHeight,
            virtualWidth = displayWidth,
            virtualHeight = displayHeight,
            apps = if (connected.value) runCatching { apps() }.getOrDefault(emptyList()) else emptyList(),
        )
    }

    private fun refreshRealMainMetrics() {
        runCatching {
            val metrics = DisplayMetrics()
            @Suppress("DEPRECATION")
            app.getSystemService(DisplayManager::class.java).getDisplay(Display.DEFAULT_DISPLAY).getRealMetrics(metrics)
            if (metrics.widthPixels > 0 && metrics.heightPixels > 0) {
                mainRealWidth = metrics.widthPixels
                mainRealHeight = metrics.heightPixels
            }
        }
    }

    override fun ensureMainMirror(): Boolean = synchronized(lock) {
        if (!connected.value || !mutableAllowMainRemote.value) return@synchronized false
        refreshRealMainMetrics()
        mainStream.ensureStarted(wantH264 = false)
    }

    override fun openMainJpegSnapshot(): Closeable? {
        if (!connected.value || !mutableAllowMainRemote.value) return null
        refreshRealMainMetrics()
        return mainStream.openJpegSnapshot()
    }

    override fun stopMainMirror() = synchronized(lock) {
        stopMainMirrorLocked()
    }

    private fun stopMainMirrorLocked() {
        mainStream.stop()
    }

    override fun subscribeStream(
        mode: String,
        preferH264: Boolean,
        onPacket: (VideoPacket) -> Unit,
        onMetaChanged: () -> Unit,
    ): StreamSubscription? {
        if (!connected.value) return null
        if (mode == "main") {
            if (!mutableAllowMainRemote.value) return null
            refreshRealMainMetrics()
            metaListeners.add(onMetaChanged)
            val ok = mainStream.addListener(onPacket, wantH264 = preferH264)
            if (!ok) {
                metaListeners.remove(onMetaChanged)
                return null
            }
            return object : StreamSubscription {
                override val codec: String get() = mainStream.activeCodec
                override val videoWidth: Int get() = mainStream.videoWidth
                override val videoHeight: Int get() = mainStream.videoHeight
                override fun requestKeyframe() = mainStream.requestSyncFrame()
                override fun close() {
                    metaListeners.remove(onMetaChanged)
                    mainStream.removeListener(onPacket)
                }
            }
        }
        virtualStreamListeners.add(onPacket)
        latestJpeg("virtual")?.let { (_, bytes) ->
            runCatching {
                onPacket(VideoPacket("jpeg", 0, SystemClock.elapsedRealtimeNanos() / 1000L, bytes, displayWidth, displayHeight))
            }
        }
        return object : StreamSubscription {
            override val codec: String get() = "jpeg"
            override val videoWidth: Int get() = displayWidth
            override val videoHeight: Int get() = displayHeight
            override fun requestKeyframe() {
                latestJpeg("virtual")?.let { (_, bytes) ->
                    runCatching {
                        onPacket(VideoPacket("jpeg", 0, SystemClock.elapsedRealtimeNanos() / 1000L, bytes, displayWidth, displayHeight))
                    }
                }
            }
            override fun close() {
                virtualStreamListeners.remove(onPacket)
            }
        }
    }

    override fun latestJpeg(mode: String): Pair<Long, ByteArray>? {
        if (mode == "main") {
            return mainStream.latestJpeg()
        }
        return synchronized(frameLock) {
            val latest = frame ?: return@synchronized null
            if (virtualJpegEncodedSeq == virtualJpegSeq && virtualJpegBytes != null) {
                return@synchronized virtualJpegSeq to requireNotNull(virtualJpegBytes)
            }
            val out = ByteArrayOutputStream(64 * 1024)
            if (!latest.compress(Bitmap.CompressFormat.JPEG, 76, out)) return@synchronized null
            val bytes = out.toByteArray()
            virtualJpegBytes = bytes
            virtualJpegEncodedSeq = virtualJpegSeq
            virtualJpegSeq to bytes
        }
    }

    override fun remoteTouch(mode: String, action: String, xNorm: Double, yNorm: Double): RemoteActionResult {
        val code = when (action) {
            "down" -> MotionEvent.ACTION_DOWN
            "move" -> MotionEvent.ACTION_MOVE
            "up" -> MotionEvent.ACTION_UP
            "cancel" -> MotionEvent.ACTION_CANCEL
            else -> return RemoteActionResult(false, ShellProtocol.ERR_FAILED, "invalid action")
        }
        val nx = xNorm.coerceIn(0.0, 1.0)
        val ny = yNorm.coerceIn(0.0, 1.0)
        if (mode == "main") {
            if (!mutableAllowMainRemote.value) {
                return RemoteActionResult(false, ShellProtocol.ERR_PERMISSION, "main screen control is disabled on the phone")
            }
            refreshRealMainMetrics()
            if (mainRealWidth <= 0 || mainRealHeight <= 0) {
                return RemoteActionResult(false, ShellProtocol.ERR_FAILED, "main display size unknown")
            }
            val px = (nx * (mainRealWidth - 1)).roundToInt()
            val py = (ny * (mainRealHeight - 1)).roundToInt()
            return callInputDetailed(ShellProtocol.MAIN_TOUCH, Bundle().apply {
                putInt("action", code)
                putInt("x", px)
                putInt("y", py)
                putInt("max_w", mainRealWidth)
                putInt("max_h", mainRealHeight)
            })
        }
        if (displayWidth <= 0 || displayHeight <= 0) {
            return RemoteActionResult(false, ShellProtocol.ERR_FAILED, "virtual display size unknown")
        }
        val px = (nx * (displayWidth - 1)).roundToInt()
        val py = (ny * (displayHeight - 1)).roundToInt()
        return callInputDetailed(ShellProtocol.TOUCH, Bundle().apply {
            putInt("action", code)
            putInt("x", px)
            putInt("y", py)
        })
    }

    override fun remoteScroll(mode: String, xNorm: Double, yNorm: Double, dx: Double, dy: Double): RemoteActionResult {
        if (dx == 0.0 && dy == 0.0) return RemoteActionResult(true)
        val nx = xNorm.coerceIn(0.0, 1.0)
        val ny = yNorm.coerceIn(0.0, 1.0)
        // Web wheel deltaY > 0 means scroll down, which maps to negative Android AXIS_VSCROLL.
        val vScroll = (-dy / 40.0).toFloat().coerceIn(-8f, 8f)
        val hScroll = (-dx / 40.0).toFloat().coerceIn(-8f, 8f)
        if (mode == "main") {
            if (!mutableAllowMainRemote.value) {
                return RemoteActionResult(false, ShellProtocol.ERR_PERMISSION, "main screen control is disabled on the phone")
            }
            refreshRealMainMetrics()
            if (mainRealWidth <= 0 || mainRealHeight <= 0) {
                return RemoteActionResult(false, ShellProtocol.ERR_FAILED, "main display size unknown")
            }
            val px = (nx * (mainRealWidth - 1)).roundToInt()
            val py = (ny * (mainRealHeight - 1)).roundToInt()
            return callInputDetailed(ShellProtocol.MAIN_SCROLL, Bundle().apply {
                putInt("x", px)
                putInt("y", py)
                putFloat("hscroll", hScroll)
                putFloat("vscroll", vScroll)
                putInt("max_w", mainRealWidth)
                putInt("max_h", mainRealHeight)
            })
        }
        if (displayWidth <= 0 || displayHeight <= 0) {
            return RemoteActionResult(false, ShellProtocol.ERR_FAILED, "virtual display size unknown")
        }
        val px = (nx * (displayWidth - 1)).roundToInt()
        val py = (ny * (displayHeight - 1)).roundToInt()
        return callInputDetailed(ShellProtocol.SCROLL, Bundle().apply {
            putInt("x", px)
            putInt("y", py)
            putFloat("hscroll", hScroll)
            putFloat("vscroll", vScroll)
        })
    }

    override fun remoteKey(mode: String, keyName: String): RemoteActionResult {
        val clean = keyName.trim().lowercase()
        if (clean.isEmpty()) return RemoteActionResult(false, ShellProtocol.ERR_FAILED, "empty key")
        if (mode == "main") {
            if (!mutableAllowMainRemote.value) {
                return RemoteActionResult(false, ShellProtocol.ERR_PERMISSION, "main screen control is disabled on the phone")
            }
            return callInputDetailed(ShellProtocol.MAIN_KEY, Bundle().apply { putString("name", clean) })
        }
        val chord = Keys.parse(clean) ?: return RemoteActionResult(false, ShellProtocol.ERR_FAILED, "unsupported key")
        val name = KEY_NAMES.firstOrNull { Keys.parse(it) == chord }
            ?: return RemoteActionResult(false, ShellProtocol.ERR_FAILED, "key not allowed")
        return callInputDetailed(ShellProtocol.KEY, Bundle().apply {
            putInt("code", chord.keyCode)
            putInt("meta", chord.metaState)
            putString("name", name)
        })
    }

    override fun remoteText(mode: String, text: String): RemoteActionResult {
        if (text.isEmpty() || text.length > 4096) {
            return RemoteActionResult(false, ShellProtocol.ERR_FAILED, "invalid text length")
        }
        val isAscii = text.all { it == '\n' || it == '\t' || it in ' '..'~' }
        if (mode == "main") {
            if (!mutableAllowMainRemote.value) {
                return RemoteActionResult(false, ShellProtocol.ERR_PERMISSION, "main screen control is disabled on the phone")
            }
            if (isAscii) {
                return callInputDetailed(ShellProtocol.MAIN_TYPE, Bundle().apply { putString("text", text) })
            }
            val done = CountDownLatch(1)
            var copied = false
            Handler(app.mainLooper).post {
                try {
                    copied = runCatching {
                        app.getSystemService(ClipboardManager::class.java)
                            .setPrimaryClip(ClipData.newPlainText("Cranibox Remote", text))
                    }.isSuccess
                } finally { done.countDown() }
            }
            if (!done.await(2, TimeUnit.SECONDS) || !copied) {
                return RemoteActionResult(false, ShellProtocol.ERR_FAILED, "clipboard unavailable")
            }
            return remoteKey("main", "ctrl+v")
        }
        return if (isAscii) {
            callInputDetailed(ShellProtocol.TYPE, Bundle().apply { putString("text", text) })
        } else {
            val ok = paste(text)
            if (ok) RemoteActionResult(true) else RemoteActionResult(false, ShellProtocol.ERR_FAILED, "paste failed")
        }
    }

    override fun remoteOpenApp(packageName: String): String =
        runCatching { openApp(packageName).wire }.getOrDefault(OpenAppResult.ERROR.wire)

    fun installApkSilent(apkFile: java.io.File): RemoteActionResult {
        if (!connected.value) {
            return RemoteActionResult(false, ShellProtocol.ERR_FAILED, "wireless helper disconnected")
        }
        val pfd = try {
            ParcelFileDescriptor.open(apkFile, ParcelFileDescriptor.MODE_READ_ONLY)
        } catch (t: Throwable) {
            return RemoteActionResult(false, ShellProtocol.ERR_FAILED, t.message ?: "cannot open apk")
        }
        return try {
            val result = call(ShellProtocol.INSTALL_APK, Bundle().apply {
                putParcelable("apk_fd", pfd)
                putLong("size", apkFile.length())
            })
            val ok = result.getBoolean(ShellProtocol.KEY_OK)
            RemoteActionResult(
                ok = ok,
                errorCode = if (ok) null else result.getString(ShellProtocol.KEY_ERROR_CODE) ?: ShellProtocol.ERR_FAILED,
                error = if (ok) null else result.getString(ShellProtocol.KEY_ERROR) ?: "silent install failed",
            )
        } catch (t: Throwable) {
            RemoteActionResult(false, ShellProtocol.ERR_FAILED, t.message ?: t.javaClass.simpleName)
        } finally {
            runCatching { pfd.close() }
        }
    }

    companion object {
        private const val PREF_ALLOW_MAIN_REMOTE = "allow_main_remote_control"
        private val KEY_NAMES = listOf("back", "escape", "enter", "tab", "backspace", "delete", "up", "down", "left", "right",
            "pageup", "pagedown", "home", "end", "space", "ctrl+a", "ctrl+c", "ctrl+v", "ctrl+x", "ctrl+z")
    }
}
