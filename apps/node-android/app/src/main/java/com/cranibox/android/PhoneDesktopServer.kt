package com.cranibox.android

import com.cranibox.android.core.bridge.PhoneApp
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.doubleOrNull
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.put
import kotlinx.serialization.json.putJsonArray
import java.io.BufferedInputStream
import java.io.ByteArrayOutputStream
import java.io.Closeable
import java.io.EOFException
import java.io.IOException
import java.io.InputStream
import java.io.OutputStream
import java.net.InetAddress
import java.net.ServerSocket
import java.net.Socket
import java.net.SocketException
import java.security.MessageDigest
import java.util.Base64
import java.util.concurrent.ArrayBlockingQueue
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.ExecutorService
import java.util.concurrent.LinkedBlockingQueue
import java.util.concurrent.ThreadPoolExecutor
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicReference
import kotlin.concurrent.thread

data class RemotePhoneStatus(
    val connected: Boolean,
    val paused: Boolean,
    val mainAllowed: Boolean,
    val mainWidth: Int,
    val mainHeight: Int,
    val virtualWidth: Int,
    val virtualHeight: Int,
    val apps: List<PhoneApp>,
)

data class RemoteActionResult(
    val ok: Boolean,
    val errorCode: String? = null,
    val error: String? = null,
)

interface StreamSubscription : Closeable {
    val codec: String
    val videoWidth: Int
    val videoHeight: Int
    fun requestKeyframe()
}

interface PhoneRemoteBackend {
    fun remoteStatus(): RemotePhoneStatus
    fun ensureMainMirror(): Boolean
    fun openMainJpegSnapshot(): Closeable?
    fun stopMainMirror()
    fun subscribeStream(
        mode: String,
        preferH264: Boolean,
        onPacket: (VideoPacket) -> Unit,
        onMetaChanged: () -> Unit,
    ): StreamSubscription?
    fun latestJpeg(mode: String): Pair<Long, ByteArray>?
    fun remoteTouch(mode: String, action: String, xNorm: Double, yNorm: Double): RemoteActionResult
    fun remoteScroll(mode: String, xNorm: Double, yNorm: Double, dx: Double, dy: Double): RemoteActionResult
    fun remoteKey(mode: String, keyName: String): RemoteActionResult
    fun remoteText(mode: String, text: String): RemoteActionResult
    fun remoteOpenApp(packageName: String): String
}

/**
 * Local loopback HTTP/1.1 + WebSocket (RFC 6455) remote-desktop server for the Android phone node,
 * exposed to authorized peer devices through Cranibox's encrypted `desktop_page` tunnel.
 *
 * Uses a scrcpy-inspired architecture:
 * - Single WebSocket (`/api/ws`) carrying binary hardware H.264 Annex-B (or JPEG fallback) video
 *   frames and strictly ordered FIFO touch/scroll/key/text control messages.
 * - Aspect-ratio-locked `<canvas>` viewer with WebCodecs `VideoDecoder` + JPEG fallback.
 * - Supports dual mode (`main` primary phone screen & `virtual` isolated Agent display).
 */
class PhoneDesktopServer(
    private val requestedPort: Int,
    private val backend: PhoneRemoteBackend,
) : Closeable {
    private var socket: ServerSocket? = null
    private var pool: ExecutorService? = null
    private val clients = ConcurrentHashMap.newKeySet<Socket>()

    val port: Int get() = socket?.localPort ?: error("desktop server not started")

    @Synchronized
    fun start() {
        check(socket == null) { "desktop server already started" }
        val server = ServerSocket(requestedPort, 16, InetAddress.getByName("127.0.0.1"))
        val workers = ThreadPoolExecutor(
            4,
            16,
            30,
            TimeUnit.SECONDS,
            ArrayBlockingQueue(32),
            { r -> Thread(r, "cranibox-phone-desktop").apply { isDaemon = true } },
            ThreadPoolExecutor.AbortPolicy(),
        )
        socket = server
        pool = workers
        thread(name = "cranibox-phone-desktop-accept", isDaemon = true) {
            while (!server.isClosed) {
                val client = try {
                    server.accept()
                } catch (_: IOException) {
                    break
                }
                runCatching { client.tcpNoDelay = true }
                clients.add(client)
                try {
                    workers.execute {
                        try {
                            client.use(::serveConnection)
                        } finally {
                            clients.remove(client)
                        }
                    }
                } catch (_: Exception) {
                    clients.remove(client)
                    runCatching { client.close() }
                }
            }
        }
    }

    @Synchronized
    override fun close() {
        runCatching { socket?.close() }
        clients.forEach { runCatching { it.close() } }
        clients.clear()
        pool?.shutdownNow()
        pool?.awaitTermination(2, TimeUnit.SECONDS)
        socket = null
        pool = null
        runCatching { backend.stopMainMirror() }
    }

    private fun serveConnection(client: Socket) {
        client.soTimeout = READ_TIMEOUT_MS
        val input = BufferedInputStream(client.getInputStream())
        val out = client.getOutputStream()
        while (!client.isClosed) {
            val req = try {
                readRequest(input) ?: return
            } catch (_: SocketException) {
                return
            } catch (e: HttpError) {
                writeJson(out, e.status, buildJsonObject { put("error", e.message) }, close = true)
                return
            } catch (_: IOException) {
                return
            }
            if (req.method == "GET" && req.path == "/api/ws") {
                handleWebSocket(client, input, out, req)
                return
            }
            val keepAlive = req.headers["connection"]?.lowercase() != "close"
            if (req.method == "GET" && req.path == "/api/stream") {
                val mode = if (req.query["mode"] == "virtual") "virtual" else "main"
                streamMjpeg(client, out, mode)
                return
            }
            val closeAfter = !keepAlive
            handleRequest(req, out, closeAfter)
            if (closeAfter) return
        }
    }

    private fun handleWebSocket(client: Socket, input: BufferedInputStream, out: OutputStream, req: HttpRequest) {
        val upgrade = req.headers["upgrade"]?.lowercase()
        val wsKey = req.headers["sec-websocket-key"]
        if (upgrade != "websocket" || wsKey.isNullOrBlank()) {
            writeJson(out, 400, err("WebSocket upgrade required"), close = true)
            return
        }
        val accept = computeWebSocketAccept(wsKey.trim())
        val handshake = "HTTP/1.1 101 Switching Protocols\r\n" +
            "Upgrade: websocket\r\n" +
            "Connection: Upgrade\r\n" +
            "Sec-WebSocket-Accept: $accept\r\n\r\n"
        out.write(handshake.toByteArray(Charsets.US_ASCII))
        out.flush()
        client.soTimeout = 0

        val mode = if (req.query["mode"] == "virtual") "virtual" else "main"
        val preferH264 = mode == "main" && req.query["codec"] != "jpeg"
        val open = AtomicBoolean(true)
        val writeLock = Any()
        val controlQueue = LinkedBlockingQueue<String>(64)
        val h264Queue = ArrayBlockingQueue<VideoPacket>(24)
        val latestJpeg = AtomicReference<VideoPacket?>(null)
        val signal = Object()
        val needKeyframe = AtomicBoolean(false)

        fun sendTextRaw(text: String) {
            synchronized(writeLock) {
                writeWsFrame(out, WS_OP_TEXT, text.toByteArray(Charsets.UTF_8))
            }
        }

        fun sendBinaryRaw(payload: ByteArray) {
            synchronized(writeLock) {
                writeWsFrame(out, WS_OP_BINARY, payload)
            }
        }

        fun enqueueControl(json: String) {
            if (!open.get()) return
            if (!controlQueue.offer(json)) {
                controlQueue.poll()
                controlQueue.offer(json)
            }
            synchronized(signal) { signal.notifyAll() }
        }

        val subRef = AtomicReference<StreamSubscription?>(null)

        fun buildStatusMessage(sub: StreamSubscription?): String {
            val s = backend.remoteStatus()
            val (w, h) = if (mode == "main") s.mainWidth to s.mainHeight else s.virtualWidth to s.virtualHeight
            val vw = sub?.videoWidth?.takeIf { it > 0 } ?: w
            val vh = sub?.videoHeight?.takeIf { it > 0 } ?: h
            return buildJsonObject {
                put("type", "status")
                put("mode", mode)
                put("codec", sub?.codec ?: if (preferH264) "h264" else "jpeg")
                put("connected", s.connected)
                put("paused", s.paused)
                put("mainAllowed", s.mainAllowed)
                put("width", w)
                put("height", h)
                put("videoWidth", vw)
                put("videoHeight", vh)
                put("mainWidth", s.mainWidth)
                put("mainHeight", s.mainHeight)
                put("virtualWidth", s.virtualWidth)
                put("virtualHeight", s.virtualHeight)
                putJsonArray("apps") {
                    s.apps.sortedBy { it.label.lowercase() }.forEach { app ->
                        add(buildJsonObject {
                            put("package", app.packageName)
                            put("label", app.label)
                        })
                    }
                }
            }.toString()
        }

        val onPacket: (VideoPacket) -> Unit = { pkt ->
            if (open.get()) {
                if (pkt.codec == "jpeg") {
                    latestJpeg.set(pkt)
                } else {
                    val isImportant = (pkt.flags and (VideoPacket.FLAG_CONFIG or VideoPacket.FLAG_KEYFRAME)) != 0
                    if (isImportant) {
                        if (h264Queue.remainingCapacity() == 0) {
                            h264Queue.clear()
                        }
                        h264Queue.offer(pkt)
                        if ((pkt.flags and VideoPacket.FLAG_KEYFRAME) != 0) {
                            needKeyframe.set(false)
                        }
                    } else if (!needKeyframe.get()) {
                        if (!h264Queue.offer(pkt)) {
                            // Congestion: drop stale delta frames and request a fresh IDR keyframe.
                            h264Queue.clear()
                            needKeyframe.set(true)
                            runCatching { subRef.get()?.requestKeyframe() }
                        }
                    }
                }
                synchronized(signal) { signal.notifyAll() }
            }
        }

        val subscription = backend.subscribeStream(
            mode = mode,
            preferH264 = preferH264,
            onPacket = onPacket,
            onMetaChanged = {
                subRef.get()?.let { enqueueControl(buildStatusMessage(it)) }
            },
        )
        subRef.set(subscription)
        enqueueControl(buildStatusMessage(subscription))
        if (subscription == null) {
            val s = backend.remoteStatus()
            val msg = when {
                !s.connected -> "手机控制助手未连接，请在手机「本机」页连接无线调试。"
                mode == "main" && !s.mainAllowed -> "手机端已关闭「允许远程操控手机主屏」。"
                else -> "无法启动手机画面采集，请确认无线调试助手正常运行。"
            }
            enqueueControl(buildJsonObject {
                put("type", "error")
                put("code", "stream_unavailable")
                put("message", msg)
            }.toString())
        }

        val writer = Thread({
            try {
                while (open.get() && !client.isClosed) {
                    var worked = false
                    while (true) {
                        val ctrl = controlQueue.poll() ?: break
                        worked = true
                        sendTextRaw(ctrl)
                    }
                    val h264 = h264Queue.poll()
                    if (h264 != null) {
                        worked = true
                        sendBinaryRaw(encodeH264Packet(h264))
                    } else {
                        val jpeg = latestJpeg.getAndSet(null)
                        if (jpeg != null) {
                            worked = true
                            sendBinaryRaw(encodeJpegPacket(jpeg))
                        }
                    }
                    if (!worked) {
                        synchronized(signal) {
                            if (open.get() && controlQueue.isEmpty() && h264Queue.isEmpty() && latestJpeg.get() == null) {
                                signal.wait(300)
                            }
                        }
                    }
                }
            } catch (_: Throwable) {
                open.set(false)
            }
        }, "cranibox-ws-writer").apply {
            isDaemon = true
            start()
        }

        try {
            while (open.get() && !client.isClosed) {
                val frame = readWsFrame(input) ?: break
                when (frame.opcode) {
                    WS_OP_TEXT -> {
                        val text = frame.payload.toString(Charsets.UTF_8)
                        val obj = runCatching { Json.parseToJsonElement(text) as? JsonObject }.getOrNull()
                        if (obj != null) {
                            handleWsControl(mode, obj, subscription, ::enqueueControl)
                        }
                    }
                    WS_OP_PING -> {
                        synchronized(writeLock) { writeWsFrame(out, WS_OP_PONG, frame.payload) }
                    }
                    WS_OP_CLOSE -> {
                        runCatching { synchronized(writeLock) { writeWsFrame(out, WS_OP_CLOSE, ByteArray(0)) } }
                        break
                    }
                }
            }
        } catch (_: Throwable) {
            // Viewer disconnected.
        } finally {
            open.set(false)
            synchronized(signal) { signal.notifyAll() }
            runCatching { subscription?.close() }
            runCatching { writer.join(500) }
        }
    }

    private fun handleWsControl(
        mode: String,
        obj: JsonObject,
        sub: StreamSubscription?,
        enqueueControl: (String) -> Unit,
    ) {
        val type = obj.str("type") ?: return
        val result: RemoteActionResult? = when (type) {
            "touch" -> {
                val action = obj.str("action") ?: return
                val x = obj.dbl("x") ?: return
                val y = obj.dbl("y") ?: return
                backend.remoteTouch(mode, action, x, y)
            }
            "scroll" -> {
                val x = obj.dbl("x") ?: 0.5
                val y = obj.dbl("y") ?: 0.5
                val dx = obj.dbl("dx") ?: 0.0
                val dy = obj.dbl("dy") ?: 0.0
                backend.remoteScroll(mode, x, y, dx, dy)
            }
            "key" -> {
                val key = obj.str("key") ?: return
                backend.remoteKey(mode, key)
            }
            "text" -> {
                val text = obj.str("text") ?: return
                backend.remoteText(mode, text)
            }
            "open_app" -> {
                val pkg = obj.str("package") ?: return
                val openResult = backend.remoteOpenApp(pkg)
                enqueueControl(buildJsonObject {
                    put("type", "open_app_result")
                    put("package", pkg)
                    put("result", openResult)
                }.toString())
                null
            }
            "request_keyframe" -> {
                runCatching { sub?.requestKeyframe() }
                null
            }
            else -> null
        }
        if (result != null && !result.ok) {
            enqueueControl(buildJsonObject {
                put("type", "error")
                put("code", result.errorCode ?: "failed")
                put("message", result.error ?: "操作失败")
            }.toString())
        }
    }

    private fun handleRequest(req: HttpRequest, out: OutputStream, close: Boolean) {
        when {
            req.method == "GET" && (req.path == "/" || req.path == "/index.html") -> {
                writeBytes(out, 200, "text/html; charset=utf-8", VIEWER_HTML.toByteArray(Charsets.UTF_8), close)
            }
            req.method == "GET" && req.path == "/api/status" -> {
                val s = backend.remoteStatus()
                val json = buildJsonObject {
                    put("connected", s.connected)
                    put("paused", s.paused)
                    put("mainAllowed", s.mainAllowed)
                    put("mainWidth", s.mainWidth)
                    put("mainHeight", s.mainHeight)
                    put("virtualWidth", s.virtualWidth)
                    put("virtualHeight", s.virtualHeight)
                    putJsonArray("apps") {
                        s.apps.sortedBy { it.label.lowercase() }.forEach { app ->
                            add(buildJsonObject {
                                put("package", app.packageName)
                                put("label", app.label)
                            })
                        }
                    }
                }
                writeJson(out, 200, json, close)
            }
            req.method == "GET" && req.path == "/api/frame" -> {
                val mode = if (req.query["mode"] == "virtual") "virtual" else "main"
                val snapshot = if (mode == "main") backend.openMainJpegSnapshot() else null
                try {
                    if (mode == "main" && snapshot == null) {
                        writeJson(out, 503, buildJsonObject { put("error", "main screen mirror unavailable") }, close)
                        return
                    }
                    var frame: ByteArray? = null
                    for (attempt in 0 until if (mode == "main") 20 else 1) {
                        frame = backend.latestJpeg(mode)?.second
                        if (frame != null) break
                        if (mode == "main") Thread.sleep(50)
                    }
                    if (frame == null) {
                        writeJson(out, 503, buildJsonObject { put("error", "no frame available yet") }, close)
                    } else {
                        writeBytes(out, 200, "image/jpeg", frame!!, close)
                    }
                } finally {
                    snapshot?.close()
                }
            }
            req.method == "POST" && req.path == "/api/touch" -> {
                val obj = parseJson(req.body) ?: return writeJson(out, 400, err("JSON required"), close)
                val mode = if (obj.str("mode") == "virtual") "virtual" else "main"
                val action = obj.str("action") ?: return writeJson(out, 400, err("action required"), close)
                val x = obj.dbl("x") ?: return writeJson(out, 400, err("x required"), close)
                val y = obj.dbl("y") ?: return writeJson(out, 400, err("y required"), close)
                val res = backend.remoteTouch(mode, action, x, y)
                writeActionResult(out, res, close)
            }
            req.method == "POST" && req.path == "/api/scroll" -> {
                val obj = parseJson(req.body) ?: return writeJson(out, 400, err("JSON required"), close)
                val mode = if (obj.str("mode") == "virtual") "virtual" else "main"
                val x = obj.dbl("x") ?: 0.5
                val y = obj.dbl("y") ?: 0.5
                val dx = obj.dbl("dx") ?: 0.0
                val dy = obj.dbl("dy") ?: 0.0
                val res = backend.remoteScroll(mode, x, y, dx, dy)
                writeActionResult(out, res, close)
            }
            req.method == "POST" && req.path == "/api/key" -> {
                val obj = parseJson(req.body) ?: return writeJson(out, 400, err("JSON required"), close)
                val mode = if (obj.str("mode") == "virtual") "virtual" else "main"
                val key = obj.str("key") ?: return writeJson(out, 400, err("key required"), close)
                val res = backend.remoteKey(mode, key)
                writeActionResult(out, res, close)
            }
            req.method == "POST" && req.path == "/api/text" -> {
                val obj = parseJson(req.body) ?: return writeJson(out, 400, err("JSON required"), close)
                val mode = if (obj.str("mode") == "virtual") "virtual" else "main"
                val text = obj.str("text") ?: return writeJson(out, 400, err("text required"), close)
                val res = backend.remoteText(mode, text)
                writeActionResult(out, res, close)
            }
            req.method == "POST" && req.path == "/api/open-app" -> {
                val obj = parseJson(req.body) ?: return writeJson(out, 400, err("JSON required"), close)
                val pkg = obj.str("package") ?: return writeJson(out, 400, err("package required"), close)
                val result = backend.remoteOpenApp(pkg)
                writeJson(out, 200, buildJsonObject { put("result", result) }, close)
            }
            else -> writeJson(out, 404, err("not found"), close)
        }
    }

    private fun writeActionResult(out: OutputStream, res: RemoteActionResult, close: Boolean) {
        val status = when {
            res.ok -> 200
            res.errorCode == "permission_denied" -> 403
            else -> 503
        }
        val json = buildJsonObject {
            put("ok", res.ok)
            if (res.errorCode != null) put("errorCode", res.errorCode)
            if (res.error != null) put("error", res.error)
        }
        writeJson(out, status, json, close)
    }

    private fun streamMjpeg(client: Socket, out: OutputStream, mode: String) {
        val usingMain = mode == "main"
        val mainLease = if (usingMain) backend.openMainJpegSnapshot() else null
        if (usingMain && mainLease == null) {
            writeJson(out, 503, err("main screen mirror unavailable"), close = true)
            return
        }
        try {
            client.soTimeout = 0
            val head = "HTTP/1.1 200 OK\r\n" +
                "Content-Type: multipart/x-mixed-replace; boundary=$BOUNDARY\r\n" +
                "Cache-Control: no-store, no-cache, must-revalidate\r\n" +
                "Connection: close\r\n\r\n"
            out.write(head.toByteArray(Charsets.US_ASCII))
            out.flush()
            var lastSeq = -1L
            var lastSentAt = 0L
            while (!client.isClosed && !Thread.currentThread().isInterrupted) {
                if (usingMain && !backend.remoteStatus().mainAllowed) break
                val frame = backend.latestJpeg(mode)
                val now = System.currentTimeMillis()
                if (frame != null && (frame.first != lastSeq || now - lastSentAt >= 1200L)) {
                    val bytes = frame.second
                    val part = "--$BOUNDARY\r\n" +
                        "Content-Type: image/jpeg\r\n" +
                        "Content-Length: ${bytes.size}\r\n\r\n"
                    out.write(part.toByteArray(Charsets.US_ASCII))
                    out.write(bytes)
                    out.write("\r\n".toByteArray(Charsets.US_ASCII))
                    out.flush()
                    lastSeq = frame.first
                    lastSentAt = now
                }
                Thread.sleep(33)
            }
        } catch (_: Exception) {
            // Viewer disconnected.
        } finally {
            runCatching { mainLease?.close() }
        }
    }

    private data class WsFrame(val opcode: Int, val payload: ByteArray)

    private fun readWsFrame(input: InputStream): WsFrame? {
        val message = ByteArrayOutputStream()
        var firstOpcode = -1
        while (true) {
            val b0 = input.read()
            if (b0 < 0) return null
            val b1 = input.read()
            if (b1 < 0) return null
            val fin = (b0 and 0x80) != 0
            val opcode = b0 and 0x0F
            val masked = (b1 and 0x80) != 0
            var length = (b1 and 0x7F).toLong()
            if (length == 126L) {
                val hi = input.read(); val lo = input.read()
                if (hi < 0 || lo < 0) return null
                length = ((hi shl 8) or lo).toLong()
            } else if (length == 127L) {
                length = 0L
                for (i in 0 until 8) {
                    val b = input.read()
                    if (b < 0) return null
                    length = (length shl 8) or b.toLong()
                }
            }
            if (length < 0 || length > MAX_WS_INCOMING) throw IOException("WebSocket frame too large")
            val mask = if (masked) ByteArray(4).also { readExact(input, it) } else null
            val chunk = ByteArray(length.toInt()).also { readExact(input, it) }
            if (mask != null) {
                for (i in chunk.indices) {
                    chunk[i] = (chunk[i].toInt() xor mask[i and 3].toInt()).toByte()
                }
            }
            if (opcode >= 0x08) {
                // Control frames (ping/pong/close) are never fragmented.
                return WsFrame(opcode, chunk)
            }
            if (firstOpcode < 0) firstOpcode = opcode
            message.write(chunk)
            if (message.size() > MAX_WS_INCOMING) throw IOException("WebSocket message too large")
            if (fin) return WsFrame(firstOpcode, message.toByteArray())
        }
    }

    private fun readExact(input: InputStream, dest: ByteArray) {
        var off = 0
        while (off < dest.size) {
            val n = input.read(dest, off, dest.size - off)
            if (n < 0) throw EOFException("unexpected EOF")
            off += n
        }
    }

    private fun writeWsFrame(out: OutputStream, opcode: Int, payload: ByteArray) {
        val len = payload.size
        val header = ByteArrayOutputStream(10)
        header.write(0x80 or (opcode and 0x0F))
        when {
            len <= 125 -> header.write(len)
            len <= 65535 -> {
                header.write(126)
                header.write((len ushr 8) and 0xFF)
                header.write(len and 0xFF)
            }
            else -> {
                header.write(127)
                val l = len.toLong()
                for (shift in 56 downTo 0 step 8) {
                    header.write(((l ushr shift) and 0xFF).toInt())
                }
            }
        }
        out.write(header.toByteArray())
        if (len > 0) out.write(payload)
        out.flush()
    }

    private fun encodeH264Packet(pkt: VideoPacket): ByteArray {
        val out = ByteArray(10 + pkt.data.size)
        out[0] = BIN_TYPE_H264
        out[1] = pkt.flags.toByte()
        var pts = pkt.ptsUs
        for (i in 9 downTo 2) {
            out[i] = (pts and 0xFF).toByte()
            pts = pts ushr 8
        }
        System.arraycopy(pkt.data, 0, out, 10, pkt.data.size)
        return out
    }

    private fun encodeJpegPacket(pkt: VideoPacket): ByteArray {
        val out = ByteArray(1 + pkt.data.size)
        out[0] = BIN_TYPE_JPEG
        System.arraycopy(pkt.data, 0, out, 1, pkt.data.size)
        return out
    }

    private data class HttpRequest(
        val method: String,
        val path: String,
        val query: Map<String, String>,
        val headers: Map<String, String>,
        val body: ByteArray,
    )

    private fun readRequest(input: InputStream): HttpRequest? {
        val head = readHead(input) ?: return null
        val lines = head.split("\r\n")
        val parts = lines.first().split(' ')
        if (parts.size != 3 || !parts[2].startsWith("HTTP/1.")) throw HttpError(400, "malformed request")
        val method = parts[0]
        val rawTarget = parts[1]
        val qIdx = rawTarget.indexOf('?')
        val path = if (qIdx >= 0) rawTarget.substring(0, qIdx) else rawTarget
        val query = if (qIdx >= 0) parseQuery(rawTarget.substring(qIdx + 1)) else emptyMap()
        val headers = mutableMapOf<String, String>()
        lines.drop(1).filter(String::isNotEmpty).forEach { line ->
            val i = line.indexOf(':')
            if (i > 0) headers[line.substring(0, i).trim().lowercase()] = line.substring(i + 1).trim()
        }
        val length = headers["content-length"]?.toIntOrNull() ?: 0
        if (length < 0 || length > MAX_BODY) throw HttpError(400, "invalid Content-Length")
        val body = if (length > 0) {
            ByteArray(length).also { buf ->
                var off = 0
                while (off < length) {
                    val n = input.read(buf, off, length - off)
                    if (n < 0) throw HttpError(400, "incomplete body")
                    off += n
                }
            }
        } else ByteArray(0)
        return HttpRequest(method, path, query, headers, body)
    }

    private fun readHead(input: InputStream): String? {
        val buffer = ByteArrayOutputStream()
        var last4 = 0
        while (buffer.size() <= MAX_HEAD) {
            val b = input.read()
            if (b < 0) return if (buffer.size() == 0) null else throw HttpError(400, "malformed request")
            buffer.write(b)
            last4 = (last4 shl 8) or b
            if (last4 == CRLFCRLF) {
                val raw = buffer.toByteArray()
                return String(raw, 0, raw.size - 4, Charsets.ISO_8859_1)
            }
        }
        throw HttpError(400, "headers too large")
    }

    private fun parseQuery(raw: String): Map<String, String> =
        raw.split('&').mapNotNull { pair ->
            if (pair.isEmpty()) null
            else {
                val eq = pair.indexOf('=')
                if (eq < 0) pair to "" else pair.substring(0, eq) to pair.substring(eq + 1)
            }
        }.toMap()

    private fun parseJson(bytes: ByteArray): JsonObject? = runCatching {
        Json.parseToJsonElement(bytes.toString(Charsets.UTF_8)) as? JsonObject
    }.getOrNull()

    private fun JsonObject.str(key: String): String? = this[key]?.jsonPrimitive?.contentOrNull
    private fun JsonObject.dbl(key: String): Double? = this[key]?.jsonPrimitive?.doubleOrNull
    private fun err(message: String) = buildJsonObject { put("error", message) }

    private fun writeJson(out: OutputStream, status: Int, body: JsonObject, close: Boolean) {
        writeBytes(out, status, "application/json; charset=utf-8", body.toString().toByteArray(Charsets.UTF_8), close)
    }

    private fun writeBytes(out: OutputStream, status: Int, contentType: String, bytes: ByteArray, close: Boolean) {
        val reason = when (status) {
            200 -> "OK"; 400 -> "Bad Request"; 403 -> "Forbidden"; 404 -> "Not Found"; 503 -> "Service Unavailable"; else -> "Error"
        }
        val head = "HTTP/1.1 $status $reason\r\n" +
            "Content-Type: $contentType\r\n" +
            "Content-Length: ${bytes.size}\r\n" +
            "Cache-Control: no-store\r\n" +
            "Connection: ${if (close) "close" else "keep-alive"}\r\n\r\n"
        runCatching {
            out.write(head.toByteArray(Charsets.US_ASCII))
            out.write(bytes)
            out.flush()
        }
    }

    private class HttpError(val status: Int, override val message: String) : IOException(message)

    companion object {
        private const val BOUNDARY = "craniboxframe"
        private const val MAX_HEAD = 16 * 1024
        private const val MAX_BODY = 256 * 1024
        private const val MAX_WS_INCOMING = 256 * 1024
        private const val READ_TIMEOUT_MS = 15_000
        private const val CRLFCRLF = 0x0d0a0d0a
        private const val WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
        private const val WS_OP_TEXT = 0x01
        private const val WS_OP_BINARY = 0x02
        private const val WS_OP_CLOSE = 0x08
        private const val WS_OP_PING = 0x09
        private const val WS_OP_PONG = 0x0A
        private const val BIN_TYPE_H264: Byte = 0x01
        private const val BIN_TYPE_JPEG: Byte = 0x02

        internal fun computeWebSocketAccept(key: String): String {
            val digest = MessageDigest.getInstance("SHA-1")
                .digest((key + WS_GUID).toByteArray(Charsets.US_ASCII))
            return Base64.getEncoder().encodeToString(digest)
        }

        private const val VIEWER_HTML = """<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,maximum-scale=1,user-scalable=no">
<link rel="icon" href="data:,">
<title>Cranibox 手机远程桌面</title>
<style>
  *{box-sizing:border-box}
  html,body{margin:0;width:100%;height:100%;background:#09090b;color:#f4f4f5;font:13px/1.4 -apple-system,BlinkMacSystemFont,"Segoe UI",Roboto,sans-serif;overflow:hidden}
  .app{display:flex;flex-direction:column;width:100%;height:100%;overflow:hidden}
  .bar{flex:0 0 auto;display:flex;flex-wrap:wrap;gap:8px;align-items:center;justify-content:space-between;padding:6px 12px;background:#141418;border-bottom:1px solid #27272a}
  .group{display:flex;align-items:center;gap:6px;flex-wrap:wrap}
  .seg{display:inline-flex;background:#27272a;border-radius:8px;padding:2px}
  .seg button{border:0;background:transparent;color:#a1a1aa;padding:4px 10px;border-radius:6px;cursor:pointer;font-size:12px;font-weight:500}
  .seg button.active{background:#2563eb;color:#fff}
  .seg button:disabled{opacity:.4;cursor:not-allowed}
  button.btn,select,input{background:#27272a;color:#f4f4f5;border:1px solid #3f3f46;border-radius:7px;padding:4px 9px;font-size:12px}
  button.btn{cursor:pointer;white-space:nowrap}
  button.btn:hover{background:#3f3f46}
  button.btn:active{background:#52525b}
  .body{flex:1 1 auto;min-height:0;min-width:0;display:flex;flex-direction:row;overflow:hidden}
  .stage{flex:1 1 auto;min-height:0;min-width:0;display:flex;align-items:center;justify-content:center;position:relative;padding:10px;overflow:hidden;touch-action:none;user-select:none;outline:none}
  #screen{display:block;border-radius:14px;box-shadow:0 16px 48px rgba(0,0,0,.72),0 0 0 1px rgba(255,255,255,.08);background:#18181b;cursor:pointer;touch-action:none}
  .rail{flex:0 0 auto;display:flex;flex-direction:column;gap:8px;padding:10px 8px;background:#141418;border-left:1px solid #27272a;align-items:stretch;justify-content:center;min-width:86px}
  .rail .btn{padding:8px 8px;text-align:center}
  .overlay{position:absolute;inset:0;display:flex;align-items:center;justify-content:center;text-align:center;padding:24px;color:#d4d4d8;background:rgba(9,9,11,.82);pointer-events:none}
  .overlay[hidden]{display:none}
  .toast{position:absolute;left:50%;bottom:14px;transform:translateX(-50%);max-width:min(92%,560px);background:#7f1d1d;color:#fecaca;border:1px solid #ef4444;border-radius:10px;padding:9px 14px;font-size:12px;line-height:1.5;box-shadow:0 10px 30px rgba(0,0,0,.6);z-index:20}
  .toast[hidden]{display:none}
  .status{font-size:12px;color:#a1a1aa;display:inline-flex;align-items:center;gap:6px}
  .dot{display:inline-block;width:8px;height:8px;border-radius:50%;background:#71717a}
  .dot.ok{background:#4ade80}
  .dot.warn{background:#facc15}
  .dot.err{background:#f87171}
  @media (max-width: 720px){
    .body{flex-direction:column}
    .rail{flex-direction:row;flex-wrap:wrap;border-left:0;border-top:1px solid #27272a;min-width:0;padding:6px 8px}
    .rail .btn{padding:6px 10px}
  }
</style>
</head>
<body>
<div class="app">
  <div class="bar">
    <div class="group">
      <div class="seg" role="tablist">
        <button id="modeMain" class="active" type="button">手机主屏</button>
        <button id="modeVirtual" type="button">后台虚拟屏</button>
      </div>
      <span class="status"><span id="dot" class="dot"></span><span id="statusText">连接中…</span></span>
    </div>
    <div class="group">
      <select id="appSelect" hidden><option value="">在虚拟屏打开应用…</option></select>
      <form id="textForm" class="group">
        <input id="textInput" type="text" placeholder="输入文字发送到手机…" style="width:168px">
        <button class="btn" type="submit">发送</button>
      </form>
      <button id="reloadBtn" class="btn" type="button">重连</button>
    </div>
  </div>
  <div class="body">
    <div class="stage" id="stage" tabindex="0">
      <canvas id="screen" width="540" height="960"></canvas>
      <div id="overlay" class="overlay"><div id="overlayText">正在连接手机画面…</div></div>
      <div id="toast" class="toast" hidden></div>
    </div>
    <div class="rail">
      <button class="btn" data-key="back" type="button" title="返回 (Esc)">◀ 返回</button>
      <button class="btn main-only" data-key="system_home" type="button" title="回到桌面">● 主页</button>
      <button class="btn main-only" data-key="recents" type="button" title="最近任务">■ 任务</button>
      <button class="btn main-only" data-key="volume_up" type="button">🔊 音量+</button>
      <button class="btn main-only" data-key="volume_down" type="button">🔉 音量-</button>
      <button class="btn main-only" data-key="wakeup" type="button">☀ 亮屏</button>
      <button class="btn main-only" data-key="power" type="button">⏻ 电源</button>
    </div>
  </div>
</div>
<script>
(function(){
  const stage = document.getElementById('stage');
  const canvas = document.getElementById('screen');
  const ctx = canvas.getContext('2d', { alpha: false });
  const overlay = document.getElementById('overlay');
  const overlayText = document.getElementById('overlayText');
  const toast = document.getElementById('toast');
  const dot = document.getElementById('dot');
  const statusText = document.getElementById('statusText');
  const modeMain = document.getElementById('modeMain');
  const modeVirtual = document.getElementById('modeVirtual');
  const appSelect = document.getElementById('appSelect');
  const textForm = document.getElementById('textForm');
  const textInput = document.getElementById('textInput');
  const mainOnly = Array.from(document.querySelectorAll('.main-only'));

  let mode = 'main';
  let preferCodec = (typeof window.VideoDecoder === 'function' && typeof window.EncodedVideoChunk === 'function') ? 'h264' : 'jpeg';
  let activeCodec = preferCodec;
  let ws = null;
  let reconnectTimer = null;
  let toastTimer = null;
  let status = null;
  let videoW = 540;
  let videoH = 960;
  let deviceW = 0;
  let deviceH = 0;
  let framesInWindow = 0;
  let fps = 0;
  let decoder = null;
  let decoderConfigured = false;
  let jpegBusy = false;
  let pendingJpeg = null;

  let dragging = false;
  let activePointerId = null;
  let moveQueued = null;
  let moveRaf = 0;

  function showToast(msg, ms) {
    toast.textContent = msg;
    toast.hidden = false;
    if (toastTimer) clearTimeout(toastTimer);
    toastTimer = setTimeout(() => { toast.hidden = true; }, ms || 6000);
  }

  function fitCanvas() {
    if (videoW <= 0 || videoH <= 0) return;
    const rect = stage.getBoundingClientRect();
    const pad = 20;
    const availW = Math.max(48, rect.width - pad);
    const availH = Math.max(48, rect.height - pad);
    const scale = Math.min(availW / videoW, availH / videoH);
    const cssW = Math.max(1, Math.floor(videoW * scale));
    const cssH = Math.max(1, Math.floor(videoH * scale));
    canvas.style.width = cssW + 'px';
    canvas.style.height = cssH + 'px';
  }

  function setCanvasSize(w, h) {
    if (!w || !h) return;
    if (videoW !== w || videoH !== h) {
      videoW = w;
      videoH = h;
      canvas.width = w;
      canvas.height = h;
    }
    fitCanvas();
  }

  new ResizeObserver(fitCanvas).observe(stage);
  window.addEventListener('resize', fitCanvas);

  function updateStatusLabel() {
    if (!status) return;
    if (!status.connected) {
      dot.className = 'dot warn';
      statusText.textContent = '手机控制助手未连接（请在手机「本机」页连接无线调试）';
      return;
    }
    if (status.paused) {
      dot.className = 'dot warn';
      statusText.textContent = '手机已紧急暂停';
      return;
    }
    dot.className = 'dot ok';
    const label = mode === 'main' ? '主屏' : '虚拟屏';
    const res = (deviceW && deviceH) ? (deviceW + '×' + deviceH) : (videoW + '×' + videoH);
    const codecTag = activeCodec === 'h264' ? 'H.264' : 'JPEG';
    statusText.textContent = label + ' ' + res + ' · ' + codecTag + (fps > 0 ? (' · ' + fps + ' fps') : '');
  }

  setInterval(() => {
    fps = framesInWindow;
    framesInWindow = 0;
    updateStatusLabel();
  }, 1000);

  function resetDecoder() {
    if (decoder) {
      try { decoder.close(); } catch {}
      decoder = null;
    }
    decoderConfigured = false;
  }

  function extractAvcCodec(bytes) {
    for (let i = 0; i < Math.min(bytes.length, 128) - 4; i++) {
      if (bytes[i] === 0 && bytes[i + 1] === 0) {
        let len = 0;
        if (bytes[i + 2] === 1) len = 3;
        else if (bytes[i + 2] === 0 && bytes[i + 3] === 1) len = 4;
        if (len > 0 && i + len + 3 < bytes.length) {
          const nal = bytes[i + len] & 0x1f;
          if (nal === 7) {
            const hex = (v) => v.toString(16).padStart(2, '0');
            return 'avc1.' + hex(bytes[i + len + 1]) + hex(bytes[i + len + 2]) + hex(bytes[i + len + 3]);
          }
          i += len - 1;
        }
      }
    }
    return 'avc1.42E01F';
  }

  function fallbackToJpeg(reason) {
    console.warn('H.264 WebCodecs fallback to JPEG:', reason);
    resetDecoder();
    preferCodec = 'jpeg';
    connectWs();
  }

  function ensureH264Decoder(spsBytes) {
    if (decoder && decoderConfigured) return true;
    resetDecoder();
    const codecStr = extractAvcCodec(spsBytes);
    try {
      decoder = new VideoDecoder({
        output: (frame) => {
          const w = frame.displayWidth || frame.codedWidth;
          const h = frame.displayHeight || frame.codedHeight;
          setCanvasSize(w, h);
          ctx.drawImage(frame, 0, 0, canvas.width, canvas.height);
          frame.close();
          overlay.hidden = true;
          framesInWindow++;
        },
        error: (err) => fallbackToJpeg(err && err.message || 'decode error'),
      });
      decoder.configure({ codec: codecStr, optimizeForLatency: true });
      decoderConfigured = true;
      return true;
    } catch (e) {
      fallbackToJpeg(e && e.message || 'configure failed');
      return false;
    }
  }

  function handleH264Binary(view) {
    if (view.byteLength <= 10) return;
    const flags = view[1];
    const isConfig = (flags & 1) !== 0;
    const isKey = (flags & 2) !== 0;
    const dv = new DataView(view.buffer, view.byteOffset, view.byteLength);
    const ptsUs = Number(dv.getBigInt64(2, false));
    const nal = view.subarray(10);
    if (isConfig) return; // SPS+PPS are prepended to IDR keyframes for Annex-B WebCodecs.
    if (!decoderConfigured) {
      if (!isKey) return;
      if (!ensureH264Decoder(nal)) return;
    }
    if (decoder.decodeQueueSize > 4 && !isKey) return;
    try {
      decoder.decode(new EncodedVideoChunk({
        type: isKey ? 'key' : 'delta',
        timestamp: ptsUs,
        data: nal,
      }));
    } catch (e) {
      fallbackToJpeg(e && e.message || 'chunk decode failed');
    }
  }

  function drawJpegBytes(bytes) {
    if (jpegBusy) {
      pendingJpeg = bytes;
      return;
    }
    jpegBusy = true;
    const blob = new Blob([bytes], { type: 'image/jpeg' });
    createImageBitmap(blob).then((bmp) => {
      setCanvasSize(bmp.width, bmp.height);
      ctx.drawImage(bmp, 0, 0, canvas.width, canvas.height);
      bmp.close();
      overlay.hidden = true;
      framesInWindow++;
    }).catch(() => {}).finally(() => {
      jpegBusy = false;
      if (pendingJpeg) {
        const next = pendingJpeg;
        pendingJpeg = null;
        drawJpegBytes(next);
      }
    });
  }

  function wsSend(obj) {
    if (ws && ws.readyState === WebSocket.OPEN) {
      ws.send(JSON.stringify(obj));
      return true;
    }
    return false;
  }

  function applyStatus(s) {
    status = s;
    if (s.codec) activeCodec = s.codec;
    modeMain.disabled = !s.mainAllowed;
    deviceW = s.width || (mode === 'main' ? s.mainWidth : s.virtualWidth) || 0;
    deviceH = s.height || (mode === 'main' ? s.mainHeight : s.virtualHeight) || 0;
    const vw = s.videoWidth || deviceW;
    const vh = s.videoHeight || deviceH;
    if (vw > 0 && vh > 0) setCanvasSize(vw, vh);
    if (!s.connected) {
      overlay.hidden = false;
      overlayText.textContent = '手机端尚未连接控制助手。请在手机 Cranibox 的「本机」页完成无线调试连接。';
    } else if (!s.mainAllowed && mode === 'main') {
      setMode('virtual');
      return;
    }
    if (Array.isArray(s.apps) && appSelect.options.length <= 1) {
      for (const a of s.apps) {
        const opt = document.createElement('option');
        opt.value = a.package;
        opt.textContent = a.label;
        appSelect.appendChild(opt);
      }
    }
    updateStatusLabel();
  }

  function connectWs() {
    if (reconnectTimer) { clearTimeout(reconnectTimer); reconnectTimer = null; }
    if (ws) {
      try { ws.onclose = null; ws.onerror = null; ws.onmessage = null; ws.close(); } catch {}
      ws = null;
    }
    resetDecoder();
    pendingJpeg = null;
    overlay.hidden = false;
    overlayText.textContent = mode === 'main' ? '正在连接手机主屏…' : '正在连接后台虚拟屏…';
    const codecParam = mode === 'main' ? preferCodec : 'jpeg';
    const url = new URL('api/ws?mode=' + encodeURIComponent(mode) + '&codec=' + encodeURIComponent(codecParam), window.location.href);
    url.protocol = url.protocol === 'https:' ? 'wss:' : 'ws:';
    const sock = new WebSocket(url.toString());
    sock.binaryType = 'arraybuffer';
    ws = sock;

    sock.onopen = () => {
      dot.className = 'dot ok';
      updateStatusLabel();
    };
    sock.onmessage = (ev) => {
      if (sock !== ws) return;
      if (typeof ev.data === 'string') {
        let msg;
        try { msg = JSON.parse(ev.data); } catch { return; }
        if (msg.type === 'status') {
          applyStatus(msg);
        } else if (msg.type === 'error') {
          if (msg.code === 'permission_denied') {
            showToast('手机系统拦截了远程触控（INJECT_EVENTS）：请在 OPPO/一加「开发者选项」开启「禁止权限监控」，或小米开启「USB调试(安全设置)」。', 10000);
          } else if (msg.code === 'paused') {
            showToast('手机已暂停远程控制，请在手机端恢复。', 5000);
          } else {
            showToast(msg.message || '操作失败', 6000);
          }
          if (msg.code === 'stream_unavailable') {
            overlay.hidden = false;
            overlayText.textContent = msg.message || '手机画面流不可用';
          }
        } else if (msg.type === 'open_app_result' && msg.result && msg.result !== 'started') {
          showToast('启动应用返回：' + msg.result, 5000);
        }
        return;
      }
      const view = new Uint8Array(ev.data);
      if (view.byteLength < 2) return;
      if (view[0] === 1) {
        activeCodec = 'h264';
        handleH264Binary(view);
      } else if (view[0] === 2) {
        activeCodec = 'jpeg';
        drawJpegBytes(view.subarray(1));
      }
    };
    sock.onerror = () => {
      dot.className = 'dot err';
    };
    sock.onclose = () => {
      if (sock !== ws) return;
      dot.className = 'dot warn';
      statusText.textContent = '连接断开，正在重连…';
      reconnectTimer = setTimeout(connectWs, 1500);
    };
  }

  function setMode(next) {
    mode = next;
    modeMain.classList.toggle('active', mode === 'main');
    modeVirtual.classList.toggle('active', mode === 'virtual');
    appSelect.hidden = mode !== 'virtual';
    mainOnly.forEach(el => { el.hidden = mode !== 'main'; });
    connectWs();
  }

  function normPos(e) {
    const r = canvas.getBoundingClientRect();
    if (r.width <= 0 || r.height <= 0) return null;
    const x = (e.clientX - r.left) / r.width;
    const y = (e.clientY - r.top) / r.height;
    return { x: Math.max(0, Math.min(1, x)), y: Math.max(0, Math.min(1, y)) };
  }

  function flushMove() {
    moveRaf = 0;
    if (!dragging || !moveQueued) return;
    const p = moveQueued;
    moveQueued = null;
    wsSend({ type: 'touch', action: 'move', x: p.x, y: p.y });
  }

  canvas.addEventListener('pointerdown', (e) => {
    if (e.button !== 0 && e.pointerType === 'mouse') return;
    const p = normPos(e);
    if (!p) return;
    e.preventDefault();
    dragging = true;
    activePointerId = e.pointerId;
    try { canvas.setPointerCapture(e.pointerId); } catch {}
    stage.focus();
    wsSend({ type: 'touch', action: 'down', x: p.x, y: p.y });
  });

  canvas.addEventListener('pointermove', (e) => {
    if (!dragging || e.pointerId !== activePointerId) return;
    const p = normPos(e);
    if (!p) return;
    moveQueued = p;
    if (!moveRaf) moveRaf = requestAnimationFrame(flushMove);
  });

  function finishTouch(e, action) {
    if (!dragging || (activePointerId !== null && e.pointerId !== activePointerId)) return;
    dragging = false;
    activePointerId = null;
    if (moveRaf) { cancelAnimationFrame(moveRaf); moveRaf = 0; }
    moveQueued = null;
    const p = normPos(e) || { x: 0.5, y: 0.5 };
    wsSend({ type: 'touch', action, x: p.x, y: p.y });
  }
  canvas.addEventListener('pointerup', (e) => finishTouch(e, 'up'));
  canvas.addEventListener('pointercancel', (e) => finishTouch(e, 'cancel'));

  canvas.addEventListener('wheel', (e) => {
    e.preventDefault();
    const p = normPos(e) || { x: 0.5, y: 0.5 };
    wsSend({ type: 'scroll', x: p.x, y: p.y, dx: e.deltaX, dy: e.deltaY });
  }, { passive: false });

  document.querySelectorAll('[data-key]').forEach(btn => {
    btn.onclick = () => wsSend({ type: 'key', key: btn.dataset.key });
  });

  textForm.onsubmit = (e) => {
    e.preventDefault();
    const text = textInput.value;
    if (!text) return;
    textInput.value = '';
    wsSend({ type: 'text', text });
  };

  appSelect.onchange = () => {
    const pkg = appSelect.value;
    if (!pkg) return;
    wsSend({ type: 'open_app', package: pkg });
    appSelect.value = '';
  };

  stage.addEventListener('keydown', (e) => {
    if (document.activeElement === textInput) return;
    if ((e.ctrlKey || e.metaKey) && !e.altKey) {
      const k = e.key.toLowerCase();
      if (['a', 'c', 'v', 'x', 'z'].includes(k)) {
        e.preventDefault();
        wsSend({ type: 'key', key: 'ctrl+' + k });
        return;
      }
    }
    const map = {
      Enter: 'enter', Backspace: 'backspace', Escape: 'back', Tab: 'tab',
      ArrowUp: 'up', ArrowDown: 'down', ArrowLeft: 'left', ArrowRight: 'right',
      Delete: 'delete', Home: 'home', End: 'end', PageUp: 'pageup', PageDown: 'pagedown',
    };
    if (map[e.key]) {
      e.preventDefault();
      wsSend({ type: 'key', key: map[e.key] });
    } else if (e.key.length === 1 && !e.ctrlKey && !e.metaKey && !e.altKey) {
      e.preventDefault();
      wsSend({ type: 'text', text: e.key });
    }
  });

  modeMain.onclick = () => setMode('main');
  modeVirtual.onclick = () => setMode('virtual');
  document.getElementById('reloadBtn').onclick = () => connectWs();

  fetch('api/status', { cache: 'no-store' })
    .then(r => r.json())
    .then(s => {
      applyStatus(s);
      setMode(s && s.mainAllowed === false ? 'virtual' : 'main');
    })
    .catch(() => setMode('main'));
})();
</script>
</body>
</html>"""
    }
}
