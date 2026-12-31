package com.cranibox.android.api

import com.cranibox.android.NodeApp
import com.cranibox.android.notify.ApprovalNotifier
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.async
import kotlinx.coroutines.coroutineScope
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.collectLatest
import kotlinx.coroutines.flow.combine
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock

class NodeRepository(private val app: NodeApp) {
    val client = NodeClient()
    val devices = MutableStateFlow<List<Device>>(emptyList())
    val approvals = MutableStateFlow<List<ApprovalCard>>(emptyList())
    val tasks = MutableStateFlow<List<TaskSummary>>(emptyList())
    val access = MutableStateFlow<AccessView?>(null)
    val remote = MutableStateFlow<RemoteView?>(null)
    val error = MutableStateFlow<String?>(null)
    val signedIn get() = client.ready
    private val refreshLock = Mutex()

    private fun refreshIntervalMs(): Long = if (app.mainActivityVisible.value) 4_000L else 12_000L

    fun start(scope: CoroutineScope, notifier: ApprovalNotifier) {
        scope.launch {
            app.loginUrl.collectLatest { url ->
                if (url.isNullOrBlank()) {
                    client.disconnect()
                    devices.value = emptyList()
                    approvals.value = emptyList()
                    tasks.value = emptyList()
                    access.value = null
                    remote.value = null
                    notifier.reset()
                    return@collectLatest
                }
                client.disconnect()
                while (true) {
                    try {
                        if (!signedIn.value) client.signIn(url)
                        refresh()
                    } catch (cancelled: CancellationException) {
                        throw cancelled
                    } catch (failure: Exception) {
                        error.value = failure.message
                    }
                    delay(refreshIntervalMs())
                }
            }
        }
        scope.launch {
            combine(approvals, access, remote) { cards, accessView, remoteView ->
                Triple(cards, accessView, remoteView)
            }.collectLatest { (cards, accessView, remoteView) ->
                // Time and notification permission can change without a new API snapshot.
                while (true) {
                    notifier.publish(cards, accessView?.pending.orEmpty(), remoteView?.devices.orEmpty())
                    delay(refreshIntervalMs())
                }
            }
        }
    }

    suspend fun refresh() = refreshLock.withLock {
        if (!client.ready.value) return@withLock
        coroutineScope {
            // An unreachable peer should not delay notifications for this phone.
            val local = async { runCatching { approvals.value = client.approvals() } }
            val requests = async { runCatching { access.value = client.access() } }
            val peers = async { runCatching { devices.value = client.devices() } }
            launch { runCatching { remote.value = client.remote() } }
            launch { runCatching { tasks.value = client.tasks() } }
            val failure = listOf(local.await(), requests.await(), peers.await()).firstNotNullOfOrNull { it.exceptionOrNull() }
            error.value = failure?.message
            if (failure != null) throw failure
        }
    }
}
