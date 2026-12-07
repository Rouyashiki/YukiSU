package org.rouyashiki.yukisu.ui.viewmodel

import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Semaphore
import kotlinx.coroutines.sync.withPermit
import kotlinx.coroutines.withContext

internal class ModuleUpdateState(
    private val scope: CoroutineScope,
    private val dispatcher: CoroutineDispatcher = Dispatchers.IO,
    private val elapsedMillis: () -> Long = { System.nanoTime() / 1_000_000L },
    private val checkUpdate: suspend (ModuleViewModel.ModuleInfo) -> ModuleUpdateInfo,
) {
    private data class Signature(val id: String, val versionCode: Int, val updateJson: String)
    private class Check(val signature: Signature) {
        var job: Job? = null
        var nextCheckAt: Long? = Long.MIN_VALUE
    }

    private val checks = mutableMapOf<String, Check>()
    private val requestSlots = Semaphore(4)

    var updateInfo by mutableStateOf<Map<String, ModuleUpdateInfo>>(emptyMap())
        private set

    val availableCount: Int
        get() = updateInfo.count { it.value.zipUrl.isNotBlank() }

    fun refresh(modules: List<ModuleViewModel.ModuleInfo>, force: Boolean = false) {
        val candidates = modules.filter {
            it.enabled && !it.remove && !it.update && it.updateJson.isNotBlank()
        }
        val signatures = candidates.associate { module ->
            module.dirId to Signature(module.id, module.versionCode, module.updateJson)
        }
        checks.entries.removeAll { (id, check) ->
            val stale = signatures[id] != check.signature
            if (stale) check.job?.cancel()
            stale
        }
        updateInfo = updateInfo.filterKeys(checks::containsKey)

        for (module in candidates) {
            val id = module.dirId
            val check = checks.getOrPut(id) { Check(signatures.getValue(id)) }
            if (!force) {
                val nextCheckAt = check.nextCheckAt ?: continue
                if (check.job?.isActive == true || elapsedMillis() < nextCheckAt) continue
            }
            check.job?.cancel()
            check.job = scope.launch {
                val info = try {
                    requestSlots.withPermit { withContext(dispatcher) { checkUpdate(module) } }
                } catch (e: CancellationException) {
                    throw e
                } catch (_: Exception) {
                    ensureActive()
                    check.nextCheckAt = elapsedMillis() + 60_000L
                    return@launch
                }
                ensureActive()
                check.nextCheckAt = null
                updateInfo = updateInfo + (id to info)
            }
        }
    }
}
