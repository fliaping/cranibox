package com.cranibox.android

import android.graphics.Bitmap
import android.graphics.PixelFormat
import android.hardware.display.DisplayManager
import android.media.ImageReader
import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaFormat
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.HandlerThread
import android.os.SystemClock
import android.util.DisplayMetrics
import android.util.Log
import android.view.Display
import android.view.Surface
import java.io.ByteArrayOutputStream
import java.io.Closeable
import java.util.concurrent.CopyOnWriteArraySet
import java.util.concurrent.atomic.AtomicBoolean

data class VideoPacket(
    val codec: String, // "h264" or "jpeg"
    val flags: Int,    // for h264: FLAG_CONFIG / FLAG_KEYFRAME
    val ptsUs: Long,
    val data: ByteArray,
    val width: Int,
    val height: Int,
) {
    companion object {
        const val FLAG_CONFIG = 1
        const val FLAG_KEYFRAME = 2
    }
}

/**
 * scrcpy-inspired main-screen capture pipeline:
 * - Primary path: zero-copy VirtualDisplay -> MediaCodec Surface (hardware H.264 Annex-B, up to 60 fps)
 * - Automatic fallback: VirtualDisplay -> ImageReader -> JPEG (when client lacks WebCodecs or encoder fails)
 * - Watches Display.DEFAULT_DISPLAY rotation/resize and reconfigures the encoder seamlessly.
 */
class MainScreenStream(
    private val displayManager: DisplayManager,
    private val startMirror: (width: Int, height: Int, density: Int, srcWidth: Int, srcHeight: Int, surface: Surface) -> Boolean,
    private val stopMirror: () -> Unit,
    private val onMetaChanged: (realWidth: Int, realHeight: Int, videoWidth: Int, videoHeight: Int, codec: String) -> Unit,
) {
    private val lock = Any()
    private val listeners = CopyOnWriteArraySet<(VideoPacket) -> Unit>()
    private val running = AtomicBoolean(false)

    @Volatile var activeCodec: String = "jpeg"
        private set
    @Volatile var videoWidth: Int = 0
        private set
    @Volatile var videoHeight: Int = 0
        private set
    @Volatile var realWidth: Int = 0
        private set
    @Volatile var realHeight: Int = 0
        private set

    private var preferH264: Boolean = true
    private var codec: MediaCodec? = null
    private var inputSurface: Surface? = null
    private var drainThread: Thread? = null
    private var imageReader: ImageReader? = null
    private var imageWorker: HandlerThread? = null
    private var displayListener: DisplayManager.DisplayListener? = null
    private var displayHandlerThread: HandlerThread? = null
    private var snapshotConsumers = 0
    private var snapshotGeneration = 0L

    @Volatile private var lastConfig: ByteArray? = null
    @Volatile private var lastKeyframe: VideoPacket? = null
    @Volatile private var lastJpeg: Pair<Long, ByteArray>? = null
    private var jpegSeq: Long = 0L

    fun addListener(listener: (VideoPacket) -> Unit, wantH264: Boolean): Boolean = synchronized(lock) {
        listeners.add(listener)
        if (!running.get() || (wantH264 && activeCodec != "h264" && !preferH264)) {
            if (!startLocked(wantH264)) {
                listeners.remove(listener)
                return@synchronized false
            }
        } else if (!wantH264 && activeCodec == "h264") {
            // If a viewer specifically cannot decode H.264, switch pipeline to JPEG so all viewers decode cleanly.
            if (!startLocked(false)) {
                listeners.remove(listener)
                return@synchronized false
            }
        }
        // Immediately seed the newly joined viewer with the latest keyframe or JPEG.
        if (activeCodec == "h264") {
            lastKeyframe?.let { runCatching { listener(it) } }
            requestSyncFrameLocked()
        } else {
            lastJpeg?.let { (_, bytes) ->
                runCatching {
                    listener(VideoPacket("jpeg", 0, SystemClock.elapsedRealtimeNanos() / 1000L, bytes, videoWidth, videoHeight))
                }
            }
        }
        true
    }

    fun removeListener(listener: (VideoPacket) -> Unit) = synchronized(lock) {
        listeners.remove(listener)
        if (listeners.isEmpty() && snapshotConsumers == 0) {
            stopLocked()
        }
    }

    /** Keeps a JPEG mirror alive only for the lifetime of a single snapshot request. */
    fun openJpegSnapshot(): Closeable? = synchronized(lock) {
        if (running.get() && activeCodec == "h264" && listeners.isNotEmpty()) return@synchronized null
        if (!running.get() && !startLocked(false)) return@synchronized null
        if (activeCodec != "jpeg") return@synchronized null
        snapshotConsumers++
        val generation = snapshotGeneration
        var closed = false
        object : Closeable {
            override fun close() {
                synchronized(lock) {
                    if (closed || generation != snapshotGeneration) return
                    closed = true
                    snapshotConsumers = (snapshotConsumers - 1).coerceAtLeast(0)
                    if (listeners.isEmpty() && snapshotConsumers == 0) stopLocked()
                }
            }
        }
    }

    fun ensureStarted(wantH264: Boolean = false): Boolean = synchronized(lock) {
        if (running.get() && (wantH264 == (activeCodec == "h264") || !wantH264)) return@synchronized true
        startLocked(wantH264)
    }

    fun latestJpeg(): Pair<Long, ByteArray>? = lastJpeg

    fun requestSyncFrame() = synchronized(lock) {
        requestSyncFrameLocked()
    }

    fun stop() = synchronized(lock) {
        listeners.clear()
        snapshotConsumers = 0
        stopLocked()
    }

    private fun requestSyncFrameLocked() {
        val c = codec ?: return
        runCatching {
            c.setParameters(Bundle().apply { putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0) })
        }
    }

    private fun readRealDisplay(): Triple<Int, Int, Int> {
        val metrics = DisplayMetrics()
        @Suppress("DEPRECATION")
        displayManager.getDisplay(Display.DEFAULT_DISPLAY)?.getRealMetrics(metrics)
        val w = maxOf(1, metrics.widthPixels)
        val h = maxOf(1, metrics.heightPixels)
        val dpi = metrics.densityDpi.coerceIn(72, 1000)
        return Triple(w, h, dpi)
    }

    private fun startLocked(wantH264: Boolean): Boolean {
        stopLocked()
        preferH264 = wantH264
        val (srcW, srcH, srcDpi) = readRealDisplay()
        realWidth = srcW
        realHeight = srcH
        val maxEdge = 1080.0
        val scale = minOf(1.0, maxEdge / maxOf(srcW, srcH))
        // Hardware H.264 encoders require 16-pixel alignment across Qualcomm/MediaTek/Goldfish.
        val align = if (wantH264) 16 else 2
        val targetW = maxOf(align, ((srcW * scale).toInt() / align) * align)
        val targetH = maxOf(align, ((srcH * scale).toInt() / align) * align)
        val density = (srcDpi * scale).toInt().coerceIn(72, 1000)

        val started = if (wantH264) {
            startH264Locked(targetW, targetH, density, srcW, srcH) ||
                startJpegLocked(
                    maxOf(2, ((srcW * scale).toInt() / 2) * 2),
                    maxOf(2, ((srcH * scale).toInt() / 2) * 2),
                    density,
                    srcW,
                    srcH,
                )
        } else {
            startJpegLocked(targetW, targetH, density, srcW, srcH)
        }
        if (started) {
            registerDisplayWatcherLocked()
            notifyMetaChangedAsync()
        }
        return started
    }

    private fun notifyMetaChangedAsync() {
        val realW = realWidth
        val realH = realHeight
        val videoW = videoWidth
        val videoH = videoHeight
        val codecName = activeCodec
        Thread({ runCatching { onMetaChanged(realW, realH, videoW, videoH, codecName) } }, "cranibox-main-meta")
            .apply { isDaemon = true }
            .start()
    }

    private fun startH264Locked(targetW: Int, targetH: Int, density: Int, srcW: Int, srcH: Int): Boolean {
        var enc: MediaCodec? = null
        var surf: Surface? = null
        try {
            enc = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_VIDEO_AVC)
            configureAvcEncoder(enc, targetW, targetH)
            surf = enc.createInputSurface()
            if (!startMirror(targetW, targetH, density, srcW, srcH, surf)) {
                runCatching { surf.release() }
                runCatching { enc.release() }
                return false
            }
            enc.start()
            codec = enc
            inputSurface = surf
            videoWidth = targetW
            videoHeight = targetH
            activeCodec = "h264"
            lastConfig = null
            lastKeyframe = null
            running.set(true)
            val encoderRef = enc
            drainThread = Thread({
                drainH264Loop(encoderRef, targetW, targetH)
            }, "cranibox-h264-drain").apply {
                isDaemon = true
                start()
            }
            Log.i(TAG, "Started H.264 main screen stream ${targetW}x${targetH} (real ${srcW}x${srcH})")
            return true
        } catch (t: Throwable) {
            Log.w(TAG, "H.264 main screen stream failed, will fall back to JPEG: ${t.message}", t)
            runCatching { stopMirror() }
            runCatching { surf?.release() }
            runCatching { enc?.stop() }
            runCatching { enc?.release() }
            return false
        }
    }

    private fun configureAvcEncoder(enc: MediaCodec, width: Int, height: Int) {
        val full = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, width, height).apply {
            setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface)
            setInteger(MediaFormat.KEY_BIT_RATE, BITRATE_BPS)
            setInteger(MediaFormat.KEY_FRAME_RATE, 60)
            setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 2)
            setLong(MediaFormat.KEY_REPEAT_PREVIOUS_FRAME_AFTER, 100_000L)
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                setInteger(MediaFormat.KEY_LATENCY, 1)
            }
            setInteger(MediaFormat.KEY_MAX_B_FRAMES, 0)
        }
        try {
            enc.configure(full, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
        } catch (_: Throwable) {
            val minimal = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, width, height).apply {
                setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface)
                setInteger(MediaFormat.KEY_BIT_RATE, BITRATE_BPS)
                setInteger(MediaFormat.KEY_FRAME_RATE, 30)
                setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 2)
            }
            enc.configure(minimal, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
        }
    }

    private fun drainH264Loop(enc: MediaCodec, w: Int, h: Int) {
        val info = MediaCodec.BufferInfo()
        while (running.get() && codec === enc) {
            val index = try {
                enc.dequeueOutputBuffer(info, 25_000L)
            } catch (_: Throwable) {
                break
            }
            if (index >= 0) {
                try {
                    if (info.size > 0) {
                        val buf = enc.getOutputBuffer(index)
                        if (buf != null) {
                            buf.position(info.offset)
                            buf.limit(info.offset + info.size)
                            val raw = ByteArray(info.size)
                            buf.get(raw)
                            val isConfig = (info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0
                            val isKey = (info.flags and MediaCodec.BUFFER_FLAG_KEY_FRAME) != 0
                            if (isConfig) {
                                lastConfig = raw
                                broadcast(VideoPacket("h264", VideoPacket.FLAG_CONFIG, info.presentationTimeUs, raw, w, h))
                            } else {
                                val payload = if (isKey) prependConfigIfNeeded(raw) else raw
                                val pkt = VideoPacket(
                                    codec = "h264",
                                    flags = if (isKey) VideoPacket.FLAG_KEYFRAME else 0,
                                    ptsUs = info.presentationTimeUs,
                                    data = payload,
                                    width = w,
                                    height = h,
                                )
                                if (isKey) lastKeyframe = pkt
                                broadcast(pkt)
                            }
                        }
                    }
                } finally {
                    runCatching { enc.releaseOutputBuffer(index, false) }
                }
            } else if (index == MediaCodec.INFO_TRY_AGAIN_LATER) {
                continue
            }
        }
    }

    private fun prependConfigIfNeeded(idr: ByteArray): ByteArray {
        val cfg = lastConfig ?: return idr
        if (containsSps(idr)) return idr
        return ByteArray(cfg.size + idr.size).also { out ->
            System.arraycopy(cfg, 0, out, 0, cfg.size)
            System.arraycopy(idr, 0, out, cfg.size, idr.size)
        }
    }

    private fun containsSps(bytes: ByteArray): Boolean {
        var i = 0
        val limit = minOf(bytes.size, 64) - 4
        while (i <= limit) {
            if (bytes[i] == 0.toByte() && bytes[i + 1] == 0.toByte()) {
                val startLen = when {
                    bytes[i + 2] == 1.toByte() -> 3
                    bytes[i + 2] == 0.toByte() && bytes[i + 3] == 1.toByte() -> 4
                    else -> 0
                }
                if (startLen > 0 && i + startLen < bytes.size) {
                    val nalType = bytes[i + startLen].toInt() and 0x1F
                    if (nalType == 7) return true
                    i += startLen
                    continue
                }
            }
            i++
        }
        return false
    }

    private fun startJpegLocked(targetW: Int, targetH: Int, density: Int, srcW: Int, srcH: Int): Boolean {
        val thread = HandlerThread("cranibox-main-jpeg").apply { start() }
        val images = ImageReader.newInstance(targetW, targetH, PixelFormat.RGBA_8888, 3)
        val handler = Handler(thread.looper)
        var lastAt = 0L
        var pending = false
        val process = Runnable {
            pending = false
            if (imageReader !== images) return@Runnable
            lastAt = SystemClock.uptimeMillis()
            val image = runCatching { images.acquireLatestImage() }.getOrNull() ?: return@Runnable
            image.use {
                val plane = it.planes[0]
                val paddedW = plane.rowStride / plane.pixelStride
                val padded = Bitmap.createBitmap(paddedW, targetH, Bitmap.Config.ARGB_8888)
                padded.copyPixelsFromBuffer(plane.buffer)
                val crop = Bitmap.createBitmap(padded, 0, 0, targetW, targetH)
                if (crop !== padded) padded.recycle()
                try {
                    val out = ByteArrayOutputStream(64 * 1024)
                    if (crop.compress(Bitmap.CompressFormat.JPEG, 76, out)) {
                        val bytes = out.toByteArray()
                        jpegSeq++
                        lastJpeg = jpegSeq to bytes
                        broadcast(
                            VideoPacket(
                                codec = "jpeg",
                                flags = 0,
                                ptsUs = SystemClock.elapsedRealtimeNanos() / 1000L,
                                data = bytes,
                                width = targetW,
                                height = targetH,
                            ),
                        )
                    }
                } finally {
                    crop.recycle()
                }
            }
        }
        images.setOnImageAvailableListener({
            if (!pending && imageReader === images) {
                pending = true
                handler.postDelayed(process, (lastAt + 33L - SystemClock.uptimeMillis()).coerceAtLeast(0))
            }
        }, handler)

        if (!startMirror(targetW, targetH, density, srcW, srcH, images.surface)) {
            images.setOnImageAvailableListener(null, null)
            images.close()
            thread.quitSafely()
            return false
        }
        imageReader = images
        imageWorker = thread
        videoWidth = targetW
        videoHeight = targetH
        activeCodec = "jpeg"
        running.set(true)
        Log.i(TAG, "Started JPEG main screen stream ${targetW}x${targetH} (real ${srcW}x${srcH})")
        return true
    }

    private fun registerDisplayWatcherLocked() {
        if (displayListener != null) return
        val thread = HandlerThread("cranibox-display-watch").apply { start() }
        val handler = Handler(thread.looper)
        val listener = object : DisplayManager.DisplayListener {
            override fun onDisplayAdded(displayId: Int) = Unit
            override fun onDisplayRemoved(displayId: Int) = Unit
            override fun onDisplayChanged(displayId: Int) {
                if (displayId != Display.DEFAULT_DISPLAY) return
                val (w, h, _) = readRealDisplay()
                if (w != realWidth || h != realHeight) {
                    synchronized(lock) {
                        if (running.get() && listeners.isNotEmpty() && (w != realWidth || h != realHeight)) {
                            Log.i(TAG, "Display geometry changed ${realWidth}x${realHeight} -> ${w}x${h}, restarting stream")
                            startLocked(preferH264)
                        }
                    }
                }
            }
        }
        displayManager.registerDisplayListener(listener, handler)
        displayHandlerThread = thread
        displayListener = listener
    }

    private fun broadcast(packet: VideoPacket) {
        for (listener in listeners) {
            runCatching { listener(packet) }
        }
    }

    private fun stopLocked() {
        running.set(false)
        snapshotGeneration++
        displayListener?.let { runCatching { displayManager.unregisterDisplayListener(it) } }
        displayListener = null
        displayHandlerThread?.quitSafely()
        displayHandlerThread = null

        runCatching { stopMirror() }

        val oldCodec = codec
        codec = null
        val oldThread = drainThread
        drainThread = null
        runCatching { oldCodec?.signalEndOfInputStream() }
        runCatching { oldThread?.interrupt() }
        runCatching { oldThread?.join(500) }
        runCatching { oldCodec?.stop() }
        runCatching { oldCodec?.release() }
        runCatching { inputSurface?.release() }
        inputSurface = null

        val oldReader = imageReader
        imageReader = null
        oldReader?.setOnImageAvailableListener(null, null)
        imageWorker?.let { Handler(it.looper).post { runCatching { oldReader?.close() } } } ?: runCatching { oldReader?.close() }
        imageWorker?.quitSafely()
        imageWorker = null

        lastConfig = null
        lastKeyframe = null
        lastJpeg = null
        snapshotConsumers = 0
        videoWidth = 0
        videoHeight = 0
    }

    companion object {
        private const val TAG = "CraniboxMainStream"
        private const val BITRATE_BPS = 4_000_000
    }
}
