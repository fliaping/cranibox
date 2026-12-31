package com.cranibox.android

import com.cranibox.android.core.bridge.PhoneApp
import java.io.BufferedInputStream
import java.io.OutputStream
import java.net.HttpURLConnection
import java.net.Socket
import java.net.URL
import java.util.Collections
import kotlin.test.Test
import kotlin.test.assertEquals
import kotlin.test.assertTrue

class PhoneDesktopServerTest {
    private class FakeBackend : PhoneRemoteBackend {
        val actions = Collections.synchronizedList(mutableListOf<String>())
        var mainAllowed = true
        var failPermission = false
        var keyframeRequested = 0

        override fun remoteStatus() = RemotePhoneStatus(
            connected = true,
            paused = false,
            mainAllowed = mainAllowed,
            mainWidth = 1080,
            mainHeight = 2400,
            virtualWidth = 900,
            virtualHeight = 1600,
            apps = listOf(PhoneApp("com.example.demo", "Demo")),
        )

        override fun ensureMainMirror() = mainAllowed
        override fun openMainJpegSnapshot(): java.io.Closeable? = if (mainAllowed) object : java.io.Closeable {
            override fun close() = Unit
        } else null
        override fun stopMainMirror() { actions.add("stopMainMirror") }

        override fun subscribeStream(
            mode: String,
            preferH264: Boolean,
            onPacket: (VideoPacket) -> Unit,
            onMetaChanged: () -> Unit,
        ): StreamSubscription {
            val useH264 = mode == "main" && preferH264
            if (useH264) {
                onPacket(
                    VideoPacket(
                        codec = "h264",
                        flags = VideoPacket.FLAG_KEYFRAME,
                        ptsUs = 123456L,
                        data = byteArrayOf(0, 0, 0, 1, 0x67, 0x42, 0xE0.toByte(), 0x1F),
                        width = 480,
                        height = 1072,
                    ),
                )
            } else {
                onPacket(
                    VideoPacket(
                        codec = "jpeg",
                        flags = 0,
                        ptsUs = 123456L,
                        data = byteArrayOf(0xFF.toByte(), 0xD8.toByte(), 0xFF.toByte(), 0xD9.toByte()),
                        width = 900,
                        height = 1600,
                    ),
                )
            }
            return object : StreamSubscription {
                override val codec = if (useH264) "h264" else "jpeg"
                override val videoWidth = if (useH264) 480 else 900
                override val videoHeight = if (useH264) 1072 else 1600
                override fun requestKeyframe() { keyframeRequested++ }
                override fun close() { actions.add("closeStream:$mode") }
            }
        }

        override fun latestJpeg(mode: String) = 1L to byteArrayOf(0xFF.toByte(), 0xD8.toByte(), 0xFF.toByte(), 0xD9.toByte())

        override fun remoteTouch(mode: String, action: String, xNorm: Double, yNorm: Double): RemoteActionResult {
            actions.add("touch:$mode:$action")
            return if (failPermission) {
                RemoteActionResult(false, "permission_denied", "INJECT_EVENTS denied")
            } else {
                RemoteActionResult(true)
            }
        }

        override fun remoteScroll(mode: String, xNorm: Double, yNorm: Double, dx: Double, dy: Double): RemoteActionResult {
            actions.add("scroll:$mode:${dy.toInt()}")
            return RemoteActionResult(true)
        }

        override fun remoteKey(mode: String, keyName: String): RemoteActionResult {
            actions.add("key:$mode:$keyName")
            return RemoteActionResult(true)
        }

        override fun remoteText(mode: String, text: String): RemoteActionResult {
            actions.add("text:$mode:$text")
            return RemoteActionResult(true)
        }

        override fun remoteOpenApp(packageName: String): String {
            actions.add("open:$packageName")
            return "started"
        }
    }

    @Test
    fun servesViewerStatusFrameAndInputRoutes() {
        val backend = FakeBackend()
        PhoneDesktopServer(0, backend).use { server ->
            server.start()
            val base = "http://127.0.0.1:${server.port}"

            val html = get("$base/")
            assertEquals(200, html.first)
            assertTrue(html.second.contains("手机主屏"))
            assertTrue(html.second.contains("后台虚拟屏"))
            assertTrue(html.second.contains("<canvas id=\"screen\""))
            assertTrue(html.second.contains("VideoDecoder"))
            assertTrue(html.second.contains("ResizeObserver"))

            val status = get("$base/api/status")
            assertEquals(200, status.first)
            assertTrue(status.second.contains("\"mainAllowed\":true"))
            assertTrue(status.second.contains("\"com.example.demo\""))

            val frame = get("$base/api/frame?mode=main")
            assertEquals(200, frame.first)

            val touch = post("$base/api/touch", """{"mode":"main","action":"down","x":0.5,"y":0.5}""")
            assertEquals(200, touch.first)
            val scroll = post("$base/api/scroll", """{"mode":"main","x":0.5,"y":0.5,"dy":120}""")
            assertEquals(200, scroll.first)
            val key = post("$base/api/key", """{"mode":"main","key":"system_home"}""")
            assertEquals(200, key.first)
            val text = post("$base/api/text", """{"mode":"virtual","text":"hello"}""")
            assertEquals(200, text.first)
            val open = post("$base/api/open-app", """{"package":"com.example.demo"}""")
            assertEquals(200, open.first)
            assertTrue(open.second.contains("\"started\""))

            backend.failPermission = true
            val denied = post("$base/api/touch", """{"mode":"main","action":"down","x":0.5,"y":0.5}""")
            assertEquals(403, denied.first)
            assertTrue(denied.second.contains("permission_denied"))

            assertTrue("touch:main:down" in backend.actions)
            assertTrue("scroll:main:120" in backend.actions)
            assertTrue("key:main:system_home" in backend.actions)
            assertTrue("text:virtual:hello" in backend.actions)
            assertTrue("open:com.example.demo" in backend.actions)
        }
    }

    @Test
    fun websocketStreamsH264AndDispatchesOrderedInputAndErrors() {
        val backend = FakeBackend()
        PhoneDesktopServer(0, backend).use { server ->
            server.start()
            Socket("127.0.0.1", server.port).use { sock ->
                sock.soTimeout = 4000
                val out = sock.getOutputStream()
                val input = BufferedInputStream(sock.getInputStream())
                val key = "dGhlIHNhbXBsZSBub25jZQ=="
                val req = "GET /api/ws?mode=main&codec=h264 HTTP/1.1\r\n" +
                    "Host: 127.0.0.1\r\n" +
                    "Upgrade: websocket\r\n" +
                    "Connection: Upgrade\r\n" +
                    "Sec-WebSocket-Key: $key\r\n" +
                    "Sec-WebSocket-Version: 13\r\n\r\n"
                out.write(req.toByteArray(Charsets.US_ASCII))
                out.flush()

                val headers = readHttpResponseHeaders(input)
                assertTrue(headers.startsWith("HTTP/1.1 101 Switching Protocols"))
                assertTrue(headers.contains("Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo="))

                // Expect initial status text frame and binary H.264 keyframe packet.
                val f1 = readServerWsFrame(input)
                val f2 = readServerWsFrame(input)
                val frames = listOf(f1, f2)
                val statusFrame = frames.first { it.first == 1 }.second.toString(Charsets.UTF_8)
                assertTrue(statusFrame.contains("\"type\":\"status\""))
                assertTrue(statusFrame.contains("\"codec\":\"h264\""))
                val videoFrame = frames.first { it.first == 2 }.second
                assertEquals(1.toByte(), videoFrame[0]) // H.264
                assertEquals(2.toByte(), videoFrame[1]) // FLAG_KEYFRAME

                // Send strictly ordered touch down -> move -> up + scroll + open_app sync barrier.
                writeMaskedClientText(out, """{"type":"touch","action":"down","x":0.2,"y":0.3}""")
                writeMaskedClientText(out, """{"type":"touch","action":"move","x":0.25,"y":0.35}""")
                writeMaskedClientText(out, """{"type":"touch","action":"up","x":0.3,"y":0.4}""")
                writeMaskedClientText(out, """{"type":"scroll","x":0.5,"y":0.5,"dy":-80}""")
                writeMaskedClientText(out, """{"type":"open_app","package":"com.example.demo"}""")
                val openFrame = readServerWsFrame(input)
                assertEquals(1, openFrame.first)
                assertTrue(openFrame.second.toString(Charsets.UTF_8).contains("\"type\":\"open_app_result\""))

                // Trigger permission error and verify server pushes an error JSON frame back.
                backend.failPermission = true
                writeMaskedClientText(out, """{"type":"touch","action":"down","x":0.5,"y":0.5}""")
                val errFrame = readServerWsFrame(input)
                assertEquals(1, errFrame.first)
                val errText = errFrame.second.toString(Charsets.UTF_8)
                assertTrue(errText.contains("\"type\":\"error\""))
                assertTrue(errText.contains("\"code\":\"permission_denied\""))

                val touchIdx = backend.actions.indexOf("touch:main:down")
                assertTrue(touchIdx >= 0)
                assertEquals("touch:main:move", backend.actions[touchIdx + 1])
                assertEquals("touch:main:up", backend.actions[touchIdx + 2])
                assertEquals("scroll:main:-80", backend.actions[touchIdx + 3])
                assertEquals("open:com.example.demo", backend.actions[touchIdx + 4])
            }
        }
    }

    private fun readHttpResponseHeaders(input: BufferedInputStream): String {
        val sb = StringBuilder()
        var last4 = 0
        while (true) {
            val b = input.read()
            check(b >= 0) { "EOF in HTTP response" }
            sb.append(b.toChar())
            last4 = (last4 shl 8) or b
            if (last4 == 0x0d0a0d0a) return sb.toString()
        }
    }

    private fun readServerWsFrame(input: BufferedInputStream): Pair<Int, ByteArray> {
        val b0 = input.read()
        val b1 = input.read()
        check(b0 >= 0 && b1 >= 0)
        val opcode = b0 and 0x0F
        var len = b1 and 0x7F
        if (len == 126) {
            len = (input.read() shl 8) or input.read()
        }
        val data = ByteArray(len)
        var off = 0
        while (off < len) {
            val n = input.read(data, off, len - off)
            check(n >= 0)
            off += n
        }
        return opcode to data
    }

    private fun writeMaskedClientText(out: OutputStream, text: String) {
        val payload = text.toByteArray(Charsets.UTF_8)
        val mask = byteArrayOf(0x12, 0x34, 0x56, 0x78)
        out.write(0x81)
        check(payload.size <= 125)
        out.write(0x80 or payload.size)
        out.write(mask)
        val masked = ByteArray(payload.size) { i -> (payload[i].toInt() xor mask[i and 3].toInt()).toByte() }
        out.write(masked)
        out.flush()
    }

    private fun get(url: String): Pair<Int, String> {
        val conn = (URL(url).openConnection() as HttpURLConnection).apply {
            requestMethod = "GET"
            connectTimeout = 3000
            readTimeout = 3000
        }
        val code = conn.responseCode
        val stream = if (code in 200..299) conn.inputStream else conn.errorStream
        val text = stream?.bufferedReader()?.readText().orEmpty()
        conn.disconnect()
        return code to text
    }

    private fun post(url: String, body: String): Pair<Int, String> {
        val conn = (URL(url).openConnection() as HttpURLConnection).apply {
            requestMethod = "POST"
            doOutput = true
            connectTimeout = 3000
            readTimeout = 3000
            setRequestProperty("Content-Type", "application/json")
        }
        conn.outputStream.use { it.write(body.toByteArray(Charsets.UTF_8)) }
        val code = conn.responseCode
        val stream = if (code in 200..299) conn.inputStream else conn.errorStream
        val text = stream?.bufferedReader()?.readText().orEmpty()
        conn.disconnect()
        return code to text
    }
}
