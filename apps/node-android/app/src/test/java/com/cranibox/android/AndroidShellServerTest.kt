package com.cranibox.android

import java.net.HttpURLConnection
import java.net.URL
import kotlin.test.Test
import kotlin.test.assertEquals
import kotlin.test.assertTrue

class AndroidShellServerTest {
    @Test
    fun enforcesBearerTokenAndDispatchesInstallApp() {
        var received: Pair<String, String>? = null
        AndroidShellServer("secret-shell-token") { version, path ->
            received = version to path
            ApkInstallOutcome(ok = true, mode = "silent", message = "staged")
        }.use { server ->
            server.start()
            val url = "http://127.0.0.1:${server.port}/shell"

            val unauth = post(url, null, """{"operation":"install_app","body":{"version":"1.3.2","path":"/tmp/a.apk"}}""")
            assertEquals(401, unauth.first)

            val badOp = post(url, "Bearer secret-shell-token", """{"operation":"other","body":{}}""")
            assertEquals(400, badOp.first)

            val ok = post(
                url,
                "Bearer secret-shell-token",
                """{"operation":"install_app","body":{"version":"1.3.2-dev.405","path":"/data/app-staging/1.3.2-dev.405/app/cranibox-android.apk"}}""",
            )
            assertEquals(200, ok.first)
            assertTrue(ok.second.contains("\"mode\":\"silent\""))
            assertEquals("1.3.2-dev.405" to "/data/app-staging/1.3.2-dev.405/app/cranibox-android.apk", received)
        }
    }

    private fun post(url: String, auth: String?, body: String): Pair<Int, String> {
        val conn = (URL(url).openConnection() as HttpURLConnection).apply {
            requestMethod = "POST"
            doOutput = true
            connectTimeout = 3000
            readTimeout = 3000
            setRequestProperty("Content-Type", "application/json")
            if (auth != null) setRequestProperty("Authorization", auth)
        }
        conn.outputStream.use { it.write(body.toByteArray(Charsets.UTF_8)) }
        val code = conn.responseCode
        val stream = if (code in 200..299) conn.inputStream else conn.errorStream
        val text = stream?.bufferedReader()?.readText().orEmpty()
        conn.disconnect()
        return code to text
    }
}
