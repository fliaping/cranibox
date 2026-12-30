package com.cranibox.android

import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.put
import java.io.BufferedInputStream
import java.io.ByteArrayOutputStream
import java.io.Closeable
import java.io.IOException
import java.io.InputStream
import java.io.OutputStream
import java.net.InetAddress
import java.net.ServerSocket
import java.net.Socket
import java.security.MessageDigest
import kotlin.concurrent.thread

/**
 * Authenticated loopback HTTP/1.1 shell bridge for `libcranibox.so`'s `HttpShell` client
 * (`CRANIBOX_SHELL_URL` / `CRANIBOX_SHELL_TOKEN`). Handles `POST /shell` with `install_app`.
 */
class AndroidShellServer(
    private val token: String,
    private val onInstallApp: (version: String, path: String) -> ApkInstallOutcome,
) : Closeable {
    private var server: ServerSocket? = null
    val port: Int get() = server?.localPort ?: error("shell server not started")

    @Synchronized
    fun start() {
        check(server == null) { "shell server already started" }
        val sock = ServerSocket(0, 8, InetAddress.getByName("127.0.0.1"))
        server = sock
        thread(name = "cranibox-android-shell-accept", isDaemon = true) {
            while (!sock.isClosed) {
                val client = try {
                    sock.accept()
                } catch (_: IOException) {
                    break
                }
                thread(name = "cranibox-android-shell-req", isDaemon = true) {
                    client.use(::serve)
                }
            }
        }
    }

    @Synchronized
    override fun close() {
        runCatching { server?.close() }
        server = null
    }

    private fun serve(client: Socket) {
        client.soTimeout = 15_000
        val input = BufferedInputStream(client.getInputStream())
        val out = client.getOutputStream()
        try {
            val head = readHead(input) ?: return
            val lines = head.split("\r\n")
            val parts = lines.first().split(' ')
            if (parts.size != 3) return writeJson(out, 400, err("malformed request"))
            val method = parts[0]
            val path = parts[1].substringBefore('?')
            val headers = mutableMapOf<String, String>()
            lines.drop(1).filter(String::isNotEmpty).forEach { line ->
                val i = line.indexOf(':')
                if (i > 0) headers[line.substring(0, i).trim().lowercase()] = line.substring(i + 1).trim()
            }
            val auth = headers["authorization"].orEmpty()
            val expected = "Bearer $token"
            if (!MessageDigest.isEqual(auth.toByteArray(Charsets.UTF_8), expected.toByteArray(Charsets.UTF_8))) {
                return writeJson(out, 401, err("unauthorized"))
            }
            if (method != "POST" || path != "/shell") {
                return writeJson(out, 404, err("not found"))
            }
            val len = headers["content-length"]?.toIntOrNull() ?: 0
            if (len <= 0 || len > 64 * 1024) return writeJson(out, 400, err("invalid body"))
            val buf = ByteArray(len)
            var off = 0
            while (off < len) {
                val n = input.read(buf, off, len - off)
                if (n < 0) return writeJson(out, 400, err("incomplete body"))
                off += n
            }
            val root = runCatching { Json.parseToJsonElement(buf.toString(Charsets.UTF_8)).jsonObject }.getOrNull()
                ?: return writeJson(out, 400, err("JSON required"))
            val operation = root["operation"]?.jsonPrimitive?.contentOrNull.orEmpty()
            val body = root["body"] as? JsonObject ?: JsonObject(emptyMap())
            if (operation != "install_app") {
                return writeJson(out, 400, err("unsupported shell operation: $operation"))
            }
            val version = body["version"]?.jsonPrimitive?.contentOrNull.orEmpty()
            val apkPath = body["path"]?.jsonPrimitive?.contentOrNull.orEmpty()
            if (version.isBlank() || apkPath.isBlank()) {
                return writeJson(out, 400, err("version and path required"))
            }
            val outcome = try {
                onInstallApp(version, apkPath)
            } catch (t: Throwable) {
                return writeJson(out, 409, err(t.message ?: t.javaClass.simpleName))
            }
            val status = if (outcome.ok) 200 else 500
            writeJson(
                out,
                status,
                buildJsonObject {
                    put("ok", outcome.ok)
                    put("mode", outcome.mode)
                    put("message", outcome.message)
                },
            )
        } catch (_: Throwable) {
            // Connection closed or timed out.
        }
    }

    private fun readHead(input: InputStream): String? {
        val buf = ByteArrayOutputStream()
        var last4 = 0
        while (buf.size() <= 16 * 1024) {
            val b = input.read()
            if (b < 0) return null
            buf.write(b)
            last4 = (last4 shl 8) or b
            if (last4 == 0x0d0a0d0a) {
                val raw = buf.toByteArray()
                return String(raw, 0, raw.size - 4, Charsets.ISO_8859_1)
            }
        }
        return null
    }

    private fun err(msg: String) = buildJsonObject { put("error", msg) }

    private fun writeJson(out: OutputStream, status: Int, body: JsonObject) {
        val bytes = body.toString().toByteArray(Charsets.UTF_8)
        val reason = when (status) {
            200 -> "OK"; 400 -> "Bad Request"; 401 -> "Unauthorized"; 404 -> "Not Found"; 409 -> "Conflict"; else -> "Error"
        }
        val head = "HTTP/1.1 $status $reason\r\n" +
            "Content-Type: application/json; charset=utf-8\r\n" +
            "Content-Length: ${bytes.size}\r\n" +
            "Connection: close\r\n\r\n"
        runCatching {
            out.write(head.toByteArray(Charsets.US_ASCII))
            out.write(bytes)
            out.flush()
        }
    }
}
