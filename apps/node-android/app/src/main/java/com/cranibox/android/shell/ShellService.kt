package com.cranibox.android.shell

import android.annotation.SuppressLint
import android.app.ActivityManager
import android.app.ActivityOptions
import android.content.Context
import android.content.Intent
import android.graphics.Rect
import android.hardware.display.DisplayManager
import android.hardware.display.VirtualDisplay
import android.os.Build
import android.os.Bundle
import android.os.IBinder
import android.os.ParcelFileDescriptor
import android.os.Process
import android.os.SystemClock
import android.view.Display
import android.view.InputDevice
import android.view.InputEvent
import android.view.KeyCharacterMap
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.Surface
import com.cranibox.android.core.bridge.Bridge
import com.cranibox.android.core.bridge.Keys

/** The shell helper controls exactly one display. Every input path checks its identity. */
// Loaded only by shell app_process, which is exempt from application hidden-API restrictions.
@SuppressLint("PrivateApi", "DiscouragedPrivateApi", "BlockedPrivateApi")
class ShellService(private val context: Context, appUid: Int, private val apk: String) : ShellBinder(appUid) {
    private val userId = appUid / 100000
    private var display: VirtualDisplay? = null
    private var width = 0
    private var height = 0
    private var trusted = false
    private var mainMirror: VirtualDisplay? = null
    private var mainSurfaceControlDisplay: IBinder? = null
    private var mainWidth = 0
    private var mainHeight = 0
    @Volatile private var paused = true
    @Volatile private var mainControlEnabled = false
    private val activityTasks by lazy {
        Class.forName("android.app.ActivityTaskManager").getMethod("getService").invoke(null)
    }
    private val inputBridge by lazy { resolveInputBridge() }
    private val setDisplay by lazy {
        runCatching { InputEvent::class.java.getMethod("setDisplayId", Int::class.javaPrimitiveType) }
            .recoverCatching {
                InputEvent::class.java.getDeclaredMethod("setDisplayId", Int::class.javaPrimitiveType)
                    .apply { isAccessible = true }
            }.getOrThrow()
    }
    private val touchLock = Any()
    private var activeTouchDownAt: Long = -1L
    private var activeTouchX: Int = 0
    private var activeTouchY: Int = 0
    private var activeMainTouchDownAt: Long = -1L
    private var activeMainTouchX: Int = 0
    private var activeMainTouchY: Int = 0

    override fun execute(action: String, args: Bundle, surface: Surface?): Bundle {
        if (action == ShellProtocol.PAUSE) {
            val nowPaused = args.getBoolean("paused", true)
            paused = nowPaused
            if (nowPaused) {
                cancelActiveTouch()
                cancelActiveMainTouch()
            }
            return success(true)
        }
        if (action == ShellProtocol.MAIN_POLICY) {
            val allow = args.getBoolean("allow", false)
            mainControlEnabled = allow
            if (!allow) cancelActiveMainTouch()
            return success(true)
        }
        return synchronized(this) { executeLocked(action, args, surface) }
    }

    private fun executeLocked(action: String, args: Bundle, surface: Surface?): Bundle = when (action) {
        ShellProtocol.IDENTITY -> Bundle().apply { putInt("pid", Process.myPid()); putInt("uid", Process.myUid()); putString("apk", apk) }
        ShellProtocol.DISPLAY -> createDisplay(args, requireNotNull(surface))
        ShellProtocol.MAIN_MIRROR_START -> startMainMirror(args, requireNotNull(surface))
        ShellProtocol.MAIN_MIRROR_STOP -> { releaseMainMirror(); success(true) }
        ShellProtocol.STROKE -> stroke(args)
        ShellProtocol.TOUCH -> touch(args)
        ShellProtocol.SCROLL -> scroll(args, targetDisplayId = null, maxW = width, maxH = height)
        ShellProtocol.MAIN_TOUCH -> mainTouch(args)
        ShellProtocol.MAIN_SCROLL -> mainScroll(args)
        ShellProtocol.MAIN_KEY -> mainKey(args)
        ShellProtocol.MAIN_TYPE -> mainTypeAscii(args)
        ShellProtocol.INSTALL_APK -> installApk(args)
        ShellProtocol.KEY -> {
            val code = args.getInt("code", -1)
            val meta = args.getInt("meta")
            val name = args.getString("name") ?: ""
            val allowed = Keys.parse(name)
            require(allowed != null && allowed.keyCode == code && allowed.metaState == meta) { "key not allowed" }
            key(code, meta)
        }
        ShellProtocol.TYPE -> {
            val text = args.getString("text") ?: ""
            require(text.isNotEmpty() && text.length <= 16384 && text.all { it == '\n' || it == '\t' || it in ' '..'~' })
            typeAscii(text)
        }
        ShellProtocol.TASKS -> Bundle().apply {
            val tasks = tasks().filter { taskDisplay(it) == displayId() }
            putIntArray("ids", tasks.map { it.taskId }.toIntArray())
            putStringArray("packages", tasks.map { it.topActivity?.packageName ?: "" }.toTypedArray())
        }
        ShellProtocol.FOCUS -> {
            check(!paused) { "phone control paused" }
            val id = args.getInt("id", -1)
            require(tasks().any { it.taskId == id && taskDisplay(it) == displayId() })
            // The Recents launch path moves Home forward on the default display.
            // Reorder this existing task without MOVE_TASK_WITH_HOME or a Recents launch.
            val options = ActivityOptions.makeBasic().apply { launchDisplayId = displayId() }
            Class.forName("android.app.IActivityTaskManager").getMethod(
                "moveTaskToFront", Class.forName("android.app.IApplicationThread"), String::class.java,
                Int::class.javaPrimitiveType, Int::class.javaPrimitiveType, Bundle::class.java,
            ).invoke(activityTasks, null, context.opPackageName, id, 0, options.toBundle())
            success(true)
        }
        ShellProtocol.OPEN -> openApp(args.getString("package") ?: "")
        ShellProtocol.RELEASE -> { releaseDisplay(); success(true) }
        ShellProtocol.EXIT -> {
            releaseDisplay()
            Thread { Thread.sleep(100); Process.killProcess(Process.myPid()) }.start()
            success(true)
        }
        else -> throw IllegalArgumentException("unsupported helper action")
    }

    @Synchronized
    fun releaseDisplay() {
        cancelActiveTouch()
        releaseMainMirror()
        display?.release()
        display = null
    }

    @Synchronized
    fun releaseMainMirror() {
        cancelActiveMainTouch()
        mainMirror?.release()
        mainMirror = null
        mainSurfaceControlDisplay?.let { token ->
            runCatching {
                val sc = Class.forName("android.view.SurfaceControl")
                sc.getMethod("destroyDisplay", IBinder::class.java).invoke(null, token)
            }
        }
        mainSurfaceControlDisplay = null
    }

    private fun startMainMirror(args: Bundle, surface: Surface): Bundle {
        releaseMainMirror()
        mainWidth = args.getInt("width")
        mainHeight = args.getInt("height")
        val density = args.getInt("density")
        val srcWidth = args.getInt("src_width", mainWidth).coerceAtLeast(1)
        val srcHeight = args.getInt("src_height", mainHeight).coerceAtLeast(1)
        require(mainWidth in 1..4096 && mainHeight in 1..4096 && density in 72..1000)
        val manager = context.getSystemService(DisplayManager::class.java)
        val autoMirror = DisplayManager.VIRTUAL_DISPLAY_FLAG_AUTO_MIRROR
        val mirrorFlags = DisplayManager.VIRTUAL_DISPLAY_FLAG_PUBLIC or autoMirror
        var started = false
        var lastError: Throwable? = null
        for (flags in listOf(mirrorFlags, autoMirror)) {
            val created = runCatching {
                manager.createVirtualDisplay("Cranibox Main Mirror", mainWidth, mainHeight, density, surface, flags)
            }.onFailure { lastError = it }.getOrNull()
            if (created != null) {
                mainMirror = created
                started = true
                break
            }
        }
        if (!started) {
            // scrcpy-style SurfaceControl fallback for OEMs restricting DisplayManager AUTO_MIRROR.
            val token = runCatching {
                createSurfaceControlMirror(surface, srcWidth, srcHeight, mainWidth, mainHeight)
            }.onFailure { lastError = it }.getOrNull()
            if (token != null) {
                mainSurfaceControlDisplay = token
                started = true
            }
        }
        if (!started) {
            val cause = lastError?.let(::unwrap)
            return InjectResult(
                ok = false,
                errorCode = ShellProtocol.ERR_FAILED,
                errorMessage = cause?.message ?: "failed to mirror main display",
            ).toBundle()
        }
        return Bundle().apply {
            putBoolean(ShellProtocol.KEY_OK, true)
            putInt("width", mainWidth)
            putInt("height", mainHeight)
        }
    }

    private fun createSurfaceControlMirror(
        surface: Surface,
        srcWidth: Int,
        srcHeight: Int,
        dstWidth: Int,
        dstHeight: Int,
    ): IBinder {
        val sc = Class.forName("android.view.SurfaceControl")
        val createDisplay = sc.getMethod("createDisplay", String::class.java, Boolean::class.javaPrimitiveType)
        val token = createDisplay.invoke(null, "Cranibox Main Mirror", false) as IBinder
        sc.getMethod("openTransaction").invoke(null)
        try {
            sc.getMethod("setDisplaySurface", IBinder::class.java, Surface::class.java).invoke(null, token, surface)
            sc.getMethod(
                "setDisplayProjection",
                IBinder::class.java,
                Int::class.javaPrimitiveType,
                Rect::class.java,
                Rect::class.java,
            ).invoke(null, token, 0, Rect(0, 0, srcWidth, srcHeight), Rect(0, 0, dstWidth, dstHeight))
            sc.getMethod("setDisplayLayerStack", IBinder::class.java, Int::class.javaPrimitiveType)
                .invoke(null, token, 0)
        } finally {
            sc.getMethod("closeTransaction").invoke(null)
        }
        return token
    }

    private fun flag(name: String, fallback: Int = 0) = runCatching { DisplayManager::class.java.getField(name).getInt(null) }.getOrDefault(fallback)

    private fun createDisplay(args: Bundle, surface: Surface): Bundle {
        releaseDisplay()
        width = args.getInt("width"); height = args.getInt("height")
        val density = args.getInt("density")
        paused = args.getBoolean("paused", true)
        require(width in 1..4096 && height in 1..4096 && density in 72..1000)
        val manager = context.getSystemService(DisplayManager::class.java)
        val basic = DisplayManager.VIRTUAL_DISPLAY_FLAG_PUBLIC or DisplayManager.VIRTUAL_DISPLAY_FLAG_OWN_CONTENT_ONLY or
            flag("VIRTUAL_DISPLAY_FLAG_SUPPORTS_TOUCH", 64) or flag("VIRTUAL_DISPLAY_FLAG_DESTROY_CONTENT_ON_REMOVAL", 256)
        val privileged = flag("VIRTUAL_DISPLAY_FLAG_TRUSTED", 1024) or
            if (Build.VERSION.SDK_INT >= 34) flag("VIRTUAL_DISPLAY_FLAG_OWN_FOCUS") or flag("VIRTUAL_DISPLAY_FLAG_STEAL_TOP_FOCUS_DISABLED") else 0
        try {
            display = manager.createVirtualDisplay("Cranibox Agent", width, height, density, surface, basic or privileged)
            trusted = true
        } catch (_: SecurityException) {
            display = manager.createVirtualDisplay("Cranibox Agent", width, height, density, surface, basic)
            trusted = false
        }
        check(display != null && displayId() != Display.DEFAULT_DISPLAY)
        return Bundle().apply { putInt("display_id", displayId()); putBoolean("trusted", trusted) }
    }

    private fun displayId(): Int = display?.display?.displayId?.takeIf { it > Display.DEFAULT_DISPLAY }
        ?: error("Agent display is not available")

    private data class InjectResult(val ok: Boolean, val errorCode: String? = null, val errorMessage: String? = null) {
        fun toBundle(): Bundle = Bundle().apply {
            putBoolean(ShellProtocol.KEY_OK, ok)
            if (errorCode != null) putString(ShellProtocol.KEY_ERROR_CODE, errorCode)
            if (errorMessage != null) putString(ShellProtocol.KEY_ERROR, errorMessage)
        }
    }

    private fun resolveInputBridge(): Pair<Any, java.lang.reflect.Method> {
        val candidates: List<() -> Any?> = listOf(
            { Class.forName("android.hardware.input.InputManagerGlobal").getMethod("getInstance").invoke(null) },
            { Class.forName("android.hardware.input.InputManager").getMethod("getInstance").invoke(null) },
            { Class.forName("android.hardware.input.InputManager").getDeclaredMethod("getInstance").apply { isAccessible = true }.invoke(null) },
            { context.getSystemService(Context.INPUT_SERVICE) },
        )
        var lastError: Throwable? = null
        for (candidate in candidates) {
            val instance = runCatching { candidate() }.onFailure { lastError = it }.getOrNull() ?: continue
            val method = runCatching {
                instance.javaClass.getMethod("injectInputEvent", InputEvent::class.java, Int::class.javaPrimitiveType)
            }.recoverCatching {
                instance.javaClass.getDeclaredMethod("injectInputEvent", InputEvent::class.java, Int::class.javaPrimitiveType)
                    .apply { isAccessible = true }
            }.onFailure { lastError = it }.getOrNull()
            if (method != null) return instance to method
        }
        throw IllegalStateException("InputManager.injectInputEvent unavailable", lastError)
    }

    private fun unwrap(error: Throwable): Throwable {
        var current: Throwable = error
        while (current is java.lang.reflect.InvocationTargetException && current.targetException != null) {
            current = current.targetException
        }
        return current
    }

    private fun injectDetailed(
        event: InputEvent,
        mode: Int = INJECT_WAIT_FOR_FINISH,
        targetDisplayId: Int? = null,
    ): InjectResult {
        val release = (event is KeyEvent && event.action == KeyEvent.ACTION_UP) ||
            (event is MotionEvent && event.action in listOf(MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL))
        if (paused && !release) return InjectResult(false, ShellProtocol.ERR_PAUSED, "phone control paused")
        return try {
            val resolvedDisplayId = targetDisplayId ?: displayId()
            setDisplay.invoke(event, resolvedDisplayId)
            val (mgr, method) = inputBridge
            val accepted = method.invoke(mgr, event, mode) as Boolean
            if (accepted) InjectResult(true) else InjectResult(false, ShellProtocol.ERR_FAILED, "input event rejected")
        } catch (t: Throwable) {
            val cause = unwrap(t)
            android.util.Log.w("CraniboxShell", "Input injection failed: ${cause.javaClass.simpleName}: ${cause.message}", cause)
            val denied = cause is SecurityException ||
                (cause.message?.contains("INJECT_EVENTS", ignoreCase = true) == true)
            InjectResult(
                ok = false,
                errorCode = if (denied) ShellProtocol.ERR_PERMISSION else ShellProtocol.ERR_FAILED,
                errorMessage = cause.message ?: cause.javaClass.simpleName,
            )
        }
    }

    private fun cancelActiveMainTouch() {
        val (downAt, x, y) = synchronized(touchLock) {
            if (activeMainTouchDownAt < 0L) return
            Triple(activeMainTouchDownAt, activeMainTouchX, activeMainTouchY).also { activeMainTouchDownAt = -1L }
        }
        val cancel = makeTouchEvent(downAt, SystemClock.uptimeMillis(), MotionEvent.ACTION_CANCEL, x, y)
        try {
            runCatching { injectDetailed(cancel, INJECT_ASYNC, targetDisplayId = Display.DEFAULT_DISPLAY) }
        } finally {
            cancel.recycle()
        }
    }

    private fun mainTouch(args: Bundle): Bundle {
        if (!mainControlEnabled) {
            return InjectResult(false, ShellProtocol.ERR_PERMISSION, "main screen control is disabled on the phone").toBundle()
        }
        val action = args.getInt("action", -1)
        require(action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_MOVE ||
            action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) { "invalid touch action" }
        val maxW = args.getInt("max_w", 0).takeIf { it > 0 } ?: mainWidth
        val maxH = args.getInt("max_h", 0).takeIf { it > 0 } ?: mainHeight
        if (maxW <= 0 || maxH <= 0) {
            return InjectResult(false, ShellProtocol.ERR_FAILED, "main display size unknown").toBundle()
        }
        val x = args.getInt("x", 0).coerceIn(0, maxW - 1)
        val y = args.getInt("y", 0).coerceIn(0, maxH - 1)
        val now = SystemClock.uptimeMillis()
        val downAt = synchronized(touchLock) {
            when (action) {
                MotionEvent.ACTION_DOWN -> {
                    activeMainTouchDownAt = now
                    activeMainTouchX = x
                    activeMainTouchY = y
                    now
                }
                MotionEvent.ACTION_MOVE -> {
                    if (activeMainTouchDownAt < 0L) return success(true)
                    activeMainTouchX = x
                    activeMainTouchY = y
                    activeMainTouchDownAt
                }
                else -> {
                    if (activeMainTouchDownAt < 0L) return success(true)
                    val started = activeMainTouchDownAt
                    activeMainTouchDownAt = -1L
                    started
                }
            }
        }
        val event = makeTouchEvent(downAt, now, action, x, y)
        val result = try {
            injectDetailed(event, INJECT_ASYNC, targetDisplayId = Display.DEFAULT_DISPLAY)
        } finally {
            event.recycle()
        }
        if (!result.ok && action == MotionEvent.ACTION_DOWN) {
            synchronized(touchLock) { if (activeMainTouchDownAt == downAt) activeMainTouchDownAt = -1L }
        }
        return result.toBundle()
    }

    private fun mainScroll(args: Bundle): Bundle {
        if (!mainControlEnabled) {
            return InjectResult(false, ShellProtocol.ERR_PERMISSION, "main screen control is disabled on the phone").toBundle()
        }
        val maxW = args.getInt("max_w", 0).takeIf { it > 0 } ?: mainWidth
        val maxH = args.getInt("max_h", 0).takeIf { it > 0 } ?: mainHeight
        return scroll(args, targetDisplayId = Display.DEFAULT_DISPLAY, maxW = maxW, maxH = maxH)
    }

    private fun scroll(args: Bundle, targetDisplayId: Int?, maxW: Int, maxH: Int): Bundle {
        if (maxW <= 0 || maxH <= 0) {
            return InjectResult(false, ShellProtocol.ERR_FAILED, "display size unknown").toBundle()
        }
        val x = args.getInt("x", maxW / 2).coerceIn(0, maxW - 1)
        val y = args.getInt("y", maxH / 2).coerceIn(0, maxH - 1)
        val hScroll = args.getFloat("hscroll", 0f).coerceIn(-16f, 16f)
        val vScroll = args.getFloat("vscroll", 0f).coerceIn(-16f, 16f)
        val now = SystemClock.uptimeMillis()
        val props = arrayOf(MotionEvent.PointerProperties().apply {
            id = 0
            toolType = MotionEvent.TOOL_TYPE_MOUSE
        })
        val coords = arrayOf(MotionEvent.PointerCoords().apply {
            this.x = x.toFloat()
            this.y = y.toFloat()
            setAxisValue(MotionEvent.AXIS_HSCROLL, hScroll)
            setAxisValue(MotionEvent.AXIS_VSCROLL, vScroll)
        })
        val event = MotionEvent.obtain(
            now, now, MotionEvent.ACTION_SCROLL,
            1, props, coords,
            0, 0, 1f, 1f, 0, 0,
            InputDevice.SOURCE_MOUSE, 0,
        )
        return try {
            injectDetailed(event, INJECT_ASYNC, targetDisplayId = targetDisplayId).toBundle()
        } finally {
            event.recycle()
        }
    }

    private fun installApk(args: Bundle): Bundle {
        @Suppress("DEPRECATION")
        val pfd = args.getParcelable<ParcelFileDescriptor>("apk_fd")
            ?: return InjectResult(false, ShellProtocol.ERR_FAILED, "missing apk file descriptor").toBundle()
        val size = args.getLong("size", -1L)
        if (size <= 0L || size > 512L * 1024L * 1024L) {
            runCatching { pfd.close() }
            return InjectResult(false, ShellProtocol.ERR_FAILED, "invalid apk size").toBundle()
        }
        var sessionId: Int? = null
        try {
            // Phase 1: synchronously stage the verified APK into PackageInstaller while the app is alive.
            val create = ProcessBuilder("/system/bin/cmd", "package", "install-create", "-r", "-S", size.toString())
                .redirectErrorStream(true)
                .start()
            val createOut = create.inputStream.bufferedReader().readText().trim()
            val createCode = create.waitFor()
            if (createCode != 0) {
                return InjectResult(false, ShellProtocol.ERR_FAILED, "install-create failed: $createOut").toBundle()
            }
            val match = Regex("""\[(\d+)]""").find(createOut)
                ?: return InjectResult(false, ShellProtocol.ERR_FAILED, "no install session id: $createOut").toBundle()
            sessionId = match.groupValues[1].toInt()

            val write = ProcessBuilder(
                "/system/bin/cmd", "package", "install-write", "-S", size.toString(),
                sessionId.toString(), "base.apk", "-",
            ).redirectErrorStream(true).start()
            var written = 0L
            ParcelFileDescriptor.AutoCloseInputStream(pfd).use { input ->
                write.outputStream.use { out ->
                    val buf = ByteArray(64 * 1024)
                    while (true) {
                        val n = input.read(buf)
                        if (n < 0) break
                        out.write(buf, 0, n)
                        written += n
                    }
                    out.flush()
                }
            }
            val writeOut = write.inputStream.bufferedReader().readText().trim()
            val writeCode = write.waitFor()
            if (writeCode != 0 || written != size) {
                abandonInstallSession(sessionId)
                return InjectResult(
                    false,
                    ShellProtocol.ERR_FAILED,
                    "install-write failed ($writeCode, $written/$size): $writeOut",
                ).toBundle()
            }

            // Phase 2: commit after a short flush window so the HTTP response reaches the remote peer
            // before Android stops the old app process to swap in the upgraded APK.
            val commitId = sessionId
            Thread({
                try {
                    Thread.sleep(1500L)
                    val commit = ProcessBuilder("/system/bin/cmd", "package", "install-commit", commitId.toString())
                        .redirectErrorStream(true)
                        .start()
                    val commitOut = commit.inputStream.bufferedReader().readText().trim()
                    val commitCode = commit.waitFor()
                    android.util.Log.i("CraniboxShell", "install-commit [$commitId] exit=$commitCode: $commitOut")
                    if (commitCode != 0) abandonInstallSession(commitId)
                } catch (t: Throwable) {
                    android.util.Log.e("CraniboxShell", "install-commit [$commitId] failed: ${t.message}", t)
                    abandonInstallSession(commitId)
                }
            }, "cranibox-apk-commit").apply {
                isDaemon = false
                start()
            }

            return Bundle().apply {
                putBoolean(ShellProtocol.KEY_OK, true)
                putInt("session_id", sessionId)
            }
        } catch (t: Throwable) {
            runCatching { pfd.close() }
            sessionId?.let(::abandonInstallSession)
            val cause = unwrap(t)
            return InjectResult(false, ShellProtocol.ERR_FAILED, cause.message ?: cause.javaClass.simpleName).toBundle()
        }
    }

    private fun abandonInstallSession(sessionId: Int) {
        runCatching {
            ProcessBuilder("/system/bin/cmd", "package", "install-abandon", sessionId.toString())
                .redirectErrorStream(true)
                .start()
                .waitFor()
        }
    }

    private fun mainKey(args: Bundle): Bundle {
        if (!mainControlEnabled) {
            return InjectResult(false, ShellProtocol.ERR_PERMISSION, "main screen control is disabled on the phone").toBundle()
        }
        val name = (args.getString("name") ?: "").trim().lowercase()
        val chord = Keys.parse(name) ?: MAIN_EXTRA_KEYS[name]?.let { com.cranibox.android.core.bridge.KeyChord(it, 0) }
            ?: return InjectResult(false, ShellProtocol.ERR_FAILED, "unsupported key: $name").toBundle()
        val now = SystemClock.uptimeMillis()
        val down = KeyEvent(now, now, KeyEvent.ACTION_DOWN, chord.keyCode, 0, chord.metaState, KeyCharacterMap.VIRTUAL_KEYBOARD, 0, 0, InputDevice.SOURCE_KEYBOARD)
        val downResult = injectDetailed(down, targetDisplayId = Display.DEFAULT_DISPLAY)
        val upResult = injectDetailed(KeyEvent.changeAction(down, KeyEvent.ACTION_UP), targetDisplayId = Display.DEFAULT_DISPLAY)
        return if (downResult.ok && upResult.ok) success(true) else (if (!downResult.ok) downResult else upResult).toBundle()
    }

    private fun mainTypeAscii(args: Bundle): Bundle {
        if (!mainControlEnabled) {
            return InjectResult(false, ShellProtocol.ERR_PERMISSION, "main screen control is disabled on the phone").toBundle()
        }
        val text = args.getString("text") ?: ""
        require(text.isNotEmpty() && text.length <= 16384 && text.all { it == '\n' || it == '\t' || it in ' '..'~' })
        val events = KeyCharacterMap.load(KeyCharacterMap.VIRTUAL_KEYBOARD).getEvents(text.toCharArray())
            ?: return InjectResult(false, ShellProtocol.ERR_FAILED, "cannot map text to key events").toBundle()
        val pressed = LinkedHashMap<Int, KeyEvent>()
        try {
            for (event in events) {
                if (paused) return InjectResult(false, ShellProtocol.ERR_PAUSED, "phone control paused").toBundle()
                val r = injectDetailed(event, targetDisplayId = Display.DEFAULT_DISPLAY)
                if (!r.ok) return r.toBundle()
                if (event.action == KeyEvent.ACTION_DOWN) pressed[event.keyCode] = event else pressed.remove(event.keyCode)
            }
            return success(true)
        } finally {
            pressed.values.toList().asReversed().forEach {
                runCatching { injectDetailed(KeyEvent.changeAction(it, KeyEvent.ACTION_UP), targetDisplayId = Display.DEFAULT_DISPLAY) }
            }
        }
    }

    private fun makeTouchEvent(downTime: Long, eventTime: Long, action: Int, x: Int, y: Int): MotionEvent {
        val props = arrayOf(MotionEvent.PointerProperties().apply {
            id = 0
            toolType = MotionEvent.TOOL_TYPE_FINGER
        })
        val coords = arrayOf(MotionEvent.PointerCoords().apply {
            this.x = x.toFloat()
            this.y = y.toFloat()
            pressure = if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) 0f else 1f
            size = 1f
        })
        return MotionEvent.obtain(
            downTime, eventTime, action,
            1, props, coords,
            0, 0, 1f, 1f, 0, 0,
            InputDevice.SOURCE_TOUCHSCREEN, 0,
        )
    }

    private fun cancelActiveTouch() {
        val (downAt, x, y) = synchronized(touchLock) {
            if (activeTouchDownAt < 0L) return
            Triple(activeTouchDownAt, activeTouchX, activeTouchY).also { activeTouchDownAt = -1L }
        }
        val cancel = makeTouchEvent(downAt, SystemClock.uptimeMillis(), MotionEvent.ACTION_CANCEL, x, y)
        try { runCatching { injectDetailed(cancel, INJECT_ASYNC) } } finally { cancel.recycle() }
    }

    private fun touch(args: Bundle): Bundle {
        val action = args.getInt("action", -1)
        require(action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_MOVE ||
            action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) { "invalid touch action" }
        if (width <= 0 || height <= 0) return InjectResult(false, ShellProtocol.ERR_FAILED, "display size unknown").toBundle()
        val x = args.getInt("x", 0).coerceIn(0, width - 1)
        val y = args.getInt("y", 0).coerceIn(0, height - 1)
        val now = SystemClock.uptimeMillis()
        val downAt = synchronized(touchLock) {
            when (action) {
                MotionEvent.ACTION_DOWN -> {
                    activeTouchDownAt = now
                    activeTouchX = x
                    activeTouchY = y
                    now
                }
                MotionEvent.ACTION_MOVE -> {
                    if (activeTouchDownAt < 0L) return success(true)
                    activeTouchX = x
                    activeTouchY = y
                    activeTouchDownAt
                }
                else -> {
                    if (activeTouchDownAt < 0L) return success(true)
                    val started = activeTouchDownAt
                    activeTouchDownAt = -1L
                    started
                }
            }
        }
        val event = makeTouchEvent(downAt, now, action, x, y)
        val result = try { injectDetailed(event, INJECT_ASYNC) } finally { event.recycle() }
        if (!result.ok && action == MotionEvent.ACTION_DOWN) {
            synchronized(touchLock) { if (activeTouchDownAt == downAt) activeTouchDownAt = -1L }
        }
        return result.toBundle()
    }

    private fun key(code: Int, meta: Int): Bundle {
        val now = SystemClock.uptimeMillis()
        val down = KeyEvent(now, now, KeyEvent.ACTION_DOWN, code, 0, meta, KeyCharacterMap.VIRTUAL_KEYBOARD, 0, 0, InputDevice.SOURCE_KEYBOARD)
        val downResult = injectDetailed(down)
        val upResult = injectDetailed(KeyEvent.changeAction(down, KeyEvent.ACTION_UP))
        return if (downResult.ok && upResult.ok) success(true) else (if (!downResult.ok) downResult else upResult).toBundle()
    }

    private fun typeAscii(text: String): Bundle {
        val events = KeyCharacterMap.load(KeyCharacterMap.VIRTUAL_KEYBOARD).getEvents(text.toCharArray())
            ?: return InjectResult(false, ShellProtocol.ERR_FAILED, "cannot map text to key events").toBundle()
        val pressed = LinkedHashMap<Int, KeyEvent>()
        try {
            for (event in events) {
                if (paused) return InjectResult(false, ShellProtocol.ERR_PAUSED, "phone control paused").toBundle()
                val r = injectDetailed(event)
                if (!r.ok) return r.toBundle()
                if (event.action == KeyEvent.ACTION_DOWN) pressed[event.keyCode] = event else pressed.remove(event.keyCode)
            }
            return success(true)
        } finally {
            pressed.values.toList().asReversed().forEach { runCatching { injectDetailed(KeyEvent.changeAction(it, KeyEvent.ACTION_UP)) } }
        }
    }

    private fun stroke(args: Bundle): Bundle {
        val xs = args.getIntArray("x") ?: return success(false)
        val ys = args.getIntArray("y") ?: return success(false)
        val ts = args.getLongArray("t") ?: return success(false)
        require(xs.size in 2..256 && ys.size == xs.size && ts.size == xs.size)
        require(xs.all { it in 0 until width } && ys.all { it in 0 until height })
        require(ts.first() == 0L && ts.last() in 1..5000 && (1 until ts.size).all { ts[it - 1] <= ts[it] })
        val start = SystemClock.uptimeMillis()
        var ended = false
        try {
            for (i in xs.indices) {
                val wait = start + ts[i] - SystemClock.uptimeMillis()
                if (wait > 0) SystemClock.sleep(wait)
                if (paused) return InjectResult(false, ShellProtocol.ERR_PAUSED, "phone control paused").toBundle()
                val action = when (i) { 0 -> MotionEvent.ACTION_DOWN; xs.lastIndex -> MotionEvent.ACTION_UP; else -> MotionEvent.ACTION_MOVE }
                val event = makeTouchEvent(start, SystemClock.uptimeMillis(), action, xs[i], ys[i])
                val r = try { injectDetailed(event) } finally { event.recycle() }
                if (!r.ok) return r.toBundle()
                ended = action == MotionEvent.ACTION_UP
            }
            return success(true)
        } finally {
            if (!ended) {
                val cancel = makeTouchEvent(start, SystemClock.uptimeMillis(), MotionEvent.ACTION_CANCEL, xs[0], ys[0])
                try { runCatching { injectDetailed(cancel, INJECT_ASYNC) } } finally { cancel.recycle() }
            }
        }
    }

    @Suppress("UNCHECKED_CAST")
    private fun tasks(): List<ActivityManager.RunningTaskInfo> {
        val method = activityTasks.javaClass.methods.filter { it.name == "getTasks" }
            .firstOrNull { it.parameterTypes.contentEquals(arrayOf(Int::class.javaPrimitiveType, Boolean::class.javaPrimitiveType, Boolean::class.javaPrimitiveType, Int::class.javaPrimitiveType)) }
            ?: activityTasks.javaClass.methods.first { it.name == "getTasks" && it.parameterCount == 3 }
        val args: Array<Any> = if (method.parameterCount == 4) arrayOf(100, false, false, Display.INVALID_DISPLAY) else arrayOf(100, false, false)
        return method.invoke(activityTasks, *args) as List<ActivityManager.RunningTaskInfo>
    }

    private fun openApp(pkg: String): Bundle {
        check(!paused) { "phone control paused" }
        require(Bridge.validPackage(pkg))
        val id = displayId()
        // Fail closed if task enumeration fails: never risk moving a user's foreground app.
        if (tasks().any { taskDisplay(it) == Display.DEFAULT_DISPLAY && taskVisible(it) &&
                (it.topActivity?.packageName == pkg || it.baseActivity?.packageName == pkg) }) {
            return Bundle().apply { putString("result", "in_use_on_main_screen") }
        }
        val intent = context.packageManager.getLaunchIntentForPackage(pkg)
            ?: return Bundle().apply { putString("result", "not_found") }
        intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_MULTIPLE_TASK)
        val options = ActivityOptions.makeBasic().apply { launchDisplayId = id }
        // An app_process helper is not an ActivityManager-registered application.
        // Like `am start`, supply no ApplicationThread and attribute the call to shell.
        val start = Class.forName("android.app.IActivityTaskManager").getMethod(
            "startActivityAsUser", Class.forName("android.app.IApplicationThread"),
            String::class.java, String::class.java, Intent::class.java, String::class.java,
            android.os.IBinder::class.java, String::class.java, Int::class.javaPrimitiveType,
            Int::class.javaPrimitiveType, Class.forName("android.app.ProfilerInfo"),
            Bundle::class.java, Int::class.javaPrimitiveType,
        )
        val result = start.invoke(activityTasks, null, context.opPackageName, null, intent, null,
            null, null, 0, 0, null, options.toBundle(), userId) as Int
        return Bundle().apply { putString("result", if (result in 0..3) "started" else "error") }
    }

    private fun success(ok: Boolean) = Bundle().apply { putBoolean("ok", ok) }

    private fun taskDisplay(task: ActivityManager.RunningTaskInfo): Int =
        Class.forName("android.app.TaskInfo").getField("displayId").getInt(task)

    private fun taskVisible(task: ActivityManager.RunningTaskInfo): Boolean =
        Class.forName("android.app.TaskInfo").getField("isVisible").getBoolean(task)

    companion object {
        private const val INJECT_ASYNC = 0
        private const val INJECT_WAIT_FOR_FINISH = 2
        private val MAIN_EXTRA_KEYS = mapOf(
            "system_home" to KeyEvent.KEYCODE_HOME,
            "recents" to KeyEvent.KEYCODE_APP_SWITCH,
            "app_switch" to KeyEvent.KEYCODE_APP_SWITCH,
            "volume_up" to KeyEvent.KEYCODE_VOLUME_UP,
            "volume_down" to KeyEvent.KEYCODE_VOLUME_DOWN,
            "power" to KeyEvent.KEYCODE_POWER,
            "wakeup" to KeyEvent.KEYCODE_WAKEUP,
        )
    }
}
