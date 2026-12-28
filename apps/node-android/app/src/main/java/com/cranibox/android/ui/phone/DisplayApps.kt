package com.cranibox.android.ui.phone

import android.graphics.drawable.Drawable
import android.widget.ImageView
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.grid.GridCells
import androidx.compose.foundation.lazy.grid.LazyVerticalGrid
import androidx.compose.foundation.lazy.grid.items
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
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
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.viewinterop.AndroidView
import com.cranibox.android.R
import com.cranibox.android.core.bridge.OpenAppResult
import com.cranibox.android.core.bridge.PhoneApp
import com.cranibox.android.node
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

/** An own-content-only display has no launcher and may not emit a frame until an app starts. */
@Composable
fun DisplayApps(modifier: Modifier, onStarted: () -> Unit) {
    val app = LocalContext.current.node
    val scope = rememberCoroutineScope()
    val apps by produceState<List<PhoneApp>?>(null, app) {
        value = withContext(Dispatchers.IO) {
            runCatching { app.phone.apps() }.getOrDefault(emptyList())
                .filterNot { it.packageName == app.packageName }
                .sortedBy { it.label.lowercase() }
        }
    }
    var opening by remember { mutableStateOf(false) }
    var error by remember { mutableStateOf<Int?>(null) }
    fun launch(pkg: String) {
        if (opening) return
        opening = true
        error = null
        scope.launch {
            val result = withContext(Dispatchers.IO) {
                runCatching { app.phone.openApp(pkg) }.getOrDefault(OpenAppResult.ERROR)
            }
            opening = false
            when (result) {
                OpenAppResult.STARTED -> onStarted()
                OpenAppResult.IN_USE_ON_MAIN_SCREEN -> error = R.string.preview_in_use
                else -> error = R.string.preview_launch_failed
            }
        }
    }
    Column(modifier.fillMaxWidth().padding(12.dp)) {
        if (apps == null || opening) LinearProgressIndicator(Modifier.fillMaxWidth())
        if (apps?.isEmpty() == true) Text(stringResource(R.string.preview_no_apps))
        error?.let { Text(stringResource(it), color = MaterialTheme.colorScheme.error) }
        LazyVerticalGrid(columns = GridCells.Adaptive(88.dp), modifier = Modifier.fillMaxSize()) {
            items(apps.orEmpty(), key = { it.packageName }) { item ->
                val icon by produceState<Drawable?>(null, item.packageName) {
                    value = withContext(Dispatchers.IO) {
                        runCatching { app.packageManager.getApplicationIcon(item.packageName) }.getOrNull()
                    }
                }
                Column(
                    modifier = Modifier.clickable(enabled = !opening) { launch(item.packageName) }.padding(8.dp),
                    horizontalAlignment = Alignment.CenterHorizontally,
                ) {
                    AndroidView(factory = { ImageView(it) }, modifier = Modifier.size(48.dp), update = { it.setImageDrawable(icon) })
                    Text(item.label, style = MaterialTheme.typography.labelMedium, maxLines = 1, overflow = TextOverflow.Ellipsis)
                }
            }
        }
    }
}
