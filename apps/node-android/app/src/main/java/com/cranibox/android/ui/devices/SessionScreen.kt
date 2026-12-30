package com.cranibox.android.ui.devices

import android.annotation.SuppressLint
import android.net.Uri
import android.util.Base64
import android.view.View
import android.view.ViewGroup.LayoutParams
import android.webkit.WebMessage
import android.webkit.WebMessagePort
import android.webkit.ValueCallback
import android.webkit.WebChromeClient
import android.webkit.WebResourceRequest
import android.webkit.WebSettings
import android.webkit.WebView
import android.webkit.WebViewClient
import androidx.activity.compose.BackHandler
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.padding
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.key
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.unit.dp
import androidx.compose.ui.viewinterop.AndroidView
import com.cranibox.android.BuildConfig
import com.cranibox.android.R
import com.cranibox.android.api.NodeUrl
import com.cranibox.android.node
import java.io.OutputStream
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

@Composable
fun SessionScreen(
    route: String,
    onScan: () -> Unit,
    onOpenDesktop: (nodeId: String, deviceName: String) -> Unit,
) {
    val app = LocalContext.current.node
    val loginUrl by app.loginUrl.collectAsState()
    val url = loginUrl?.takeIf(NodeUrl::isLocal)
    if (url == null) {
        Text(stringResource(R.string.node_not_ready), modifier = Modifier.padding(20.dp))
    } else {
        key(url, route) { Console(url, route, onScan, onOpenDesktop) }
    }
}

@SuppressLint("SetJavaScriptEnabled")
@Composable
private fun Console(
    loginUrl: String,
    route: String,
    onScan: () -> Unit,
    onOpenDesktop: (nodeId: String, deviceName: String) -> Unit,
) {
    val context = LocalContext.current
    val endpoint = Uri.parse(loginUrl)
    var canGoBack by remember { mutableStateOf(false) }
    var loading by remember { mutableStateOf(true) }
    var chooser by remember { mutableStateOf<ValueCallback<Array<Uri>>?>(null) }
    val picker = rememberLauncherForActivityResult(ActivityResultContracts.OpenMultipleDocuments()) { files ->
        chooser?.onReceiveValue(files.takeIf { it.isNotEmpty() }?.toTypedArray())
        chooser = null
    }
    val scope = rememberCoroutineScope()
    val documents = remember { DocumentWriter() }
    val destination = rememberLauncherForActivityResult(ActivityResultContracts.CreateDocument("application/octet-stream")) { uri ->
        scope.launch {
            documents.write {
                requireNotNull(uri) { "Save cancelled" }
                documents.open(checkNotNull(context.contentResolver.openOutputStream(uri, "wt")))
            }
        }
    }
    var fullscreen by remember { mutableStateOf<View?>(null) }
    var exitFullscreen by remember { mutableStateOf<WebChromeClient.CustomViewCallback?>(null) }
    val web = remember {
        WebView(context).apply {
            // A wrap-content WebView can resolve even 100dvh to zero inside AndroidView.
            layoutParams = LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.MATCH_PARENT)
            settings.javaScriptEnabled = true
            settings.domStorageEnabled = true
            settings.allowFileAccess = false
            settings.allowContentAccess = false
            settings.mixedContentMode = WebSettings.MIXED_CONTENT_NEVER_ALLOW
            settings.userAgentString += " CraniBoxAndroid/${BuildConfig.VERSION_NAME}"
            fun isConsole(uri: Uri) = NodeUrl.isLocal(uri.toString()) && uri.authority == endpoint.authority
            webViewClient = object : WebViewClient() {
                override fun shouldOverrideUrlLoading(view: WebView, request: WebResourceRequest): Boolean {
                    if (!request.isForMainFrame) return false
                    if (!isConsole(request.url)) return true
                    val desktop = DesktopRouteParser.fromDeepLink(
                        request.url.path,
                        request.url.getQueryParameter("node"),
                        request.url.getQueryParameter("name"),
                    )
                    if (desktop != null) {
                        if (request.hasGesture() && isConsole(Uri.parse(view.url.orEmpty()))) {
                            onOpenDesktop(desktop.nodeId, desktop.deviceName)
                        }
                        return true
                    }
                    if (request.url.path != "/__cranibox/android/scan") return false
                    if (request.hasGesture() && isConsole(Uri.parse(view.url.orEmpty()))) onScan()
                    return true
                }

                override fun doUpdateVisitedHistory(view: WebView, url: String, isReload: Boolean) {
                    canGoBack = view.canGoBack()
                    val parsed = Uri.parse(url)
                    if (isConsole(parsed)) {
                        val legacyNode = DesktopRouteParser.fromHashFragment(parsed.fragment)
                        if (legacyNode != null) {
                            if (view.canGoBack()) view.goBack()
                            onOpenDesktop(legacyNode, "")
                        }
                    }
                }

                override fun onPageFinished(view: WebView, url: String) {
                    if (loading && isConsole(Uri.parse(url))) {
                        view.clearHistory()
                        canGoBack = false
                        loading = false
                    }
                    if (!isConsole(Uri.parse(url)) || !isConsole(Uri.parse(view.url.orEmpty()))) return
                    // Only the top-level local console receives a document port. The remote
                    // desktop frame has a different origin and cannot invoke native methods.
                    val ports = view.createWebMessageChannel()
                    documents.close()
                    documents.port = ports[0]
                    ports[0].setWebMessageCallback(object : WebMessagePort.WebMessageCallback() {
                        override fun onMessage(port: WebMessagePort, message: WebMessage) {
                            val command = message.data ?: return
                            if (port !== documents.port) return
                            if (command.startsWith("save:")) {
                                destination.launch(command.drop(5).substringAfterLast('/').substringAfterLast('\\'))
                            } else {
                                scope.launch { documents.write { documents.receive(command) } }
                            }
                        }
                    })
                    view.postWebMessage(WebMessage("cranibox.documents", arrayOf(ports[1])), Uri.parse("http://" + endpoint.authority))
                }
            }
            webChromeClient = object : WebChromeClient() {
                override fun onShowCustomView(view: View, callback: CustomViewCallback) {
                    fullscreen = view
                    exitFullscreen = callback
                }

                override fun onHideCustomView() {
                    fullscreen = null
                    exitFullscreen = null
                }

                override fun onShowFileChooser(view: WebView, callback: ValueCallback<Array<Uri>>, params: FileChooserParams): Boolean {
                    if (chooser != null || !isConsole(Uri.parse(view.url ?: return false))) return false
                    chooser = callback
                    picker.launch(arrayOf("*/*"))
                    return true
                }
            }
            // WebView and the native HTTP client have separate cookie stores.
            // Authenticate once on creation. Recomposition must not reload a live terminal.
            loadUrl(endpoint.buildUpon().encodedFragment(route).build().toString())
        }
    }
    DisposableEffect(web) {
        onDispose {
            chooser?.onReceiveValue(null)
            chooser = null
            documents.close()
            exitFullscreen?.onCustomViewHidden()
            web.stopLoading()
            web.destroy()
        }
    }
    BackHandler(enabled = canGoBack) { web.goBack() }
    BackHandler(enabled = fullscreen != null) { exitFullscreen?.onCustomViewHidden() }
    Box(Modifier.fillMaxSize()) {
        AndroidView(factory = { web }, modifier = Modifier.fillMaxSize())
        if (loading) CircularProgressIndicator(Modifier.align(Alignment.Center))
        fullscreen?.let { customView -> AndroidView(factory = { customView }, modifier = Modifier.fillMaxSize()) }
    }
}

/** One user-selected destination at a time. The page waits for each chunk's acknowledgement. */
private class DocumentWriter {
    @Volatile var port: WebMessagePort? = null
    private var output: OutputStream? = null

    fun open(stream: OutputStream) {
        output?.close()
        output = stream
    }

    fun receive(command: String) {
        val stream = checkNotNull(output)
        if (command == "end") {
            stream.close()
            output = null
        } else {
            require(command.startsWith("data:") && command.length <= 700000)
            stream.write(Base64.decode(command.drop(5), Base64.NO_WRAP))
        }
    }

    suspend fun write(action: () -> Unit) {
        val channel = port ?: return
        val response = withContext(Dispatchers.IO) {
            synchronized(this@DocumentWriter) {
                if (channel !== port) return@withContext "Document closed"
                runCatching { action() }.fold({ "ok" }, {
                    runCatching { output?.close() }
                    output = null
                    "Could not save document"
                })
            }
        }
        if (channel == port) channel.postMessage(WebMessage(response))
    }

    @Synchronized
    fun close() {
        port?.close()
        port = null
        runCatching { output?.close() }
        output = null
    }
}
