package org.rouyashiki.yukisu.ui.viewmodel

import android.app.Application
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.resetMain
import kotlinx.coroutines.test.runCurrent
import kotlinx.coroutines.test.runTest
import kotlinx.coroutines.test.setMain
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config
import kotlin.test.assertEquals

@OptIn(ExperimentalCoroutinesApi::class)
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [36], application = Application::class)
class ModuleInventoryRefreshTest {
    @Test
    fun staleReadAndFailedRetryLeaveARefreshPending() = runTest {
        val dispatcher = StandardTestDispatcher(testScheduler)
        Dispatchers.setMain(dispatcher)
        try {
            val requests = mutableListOf<CompletableDeferred<String>>()
            val model = ModuleViewModel(
                readInventory = { CompletableDeferred<String>().also(requests::add).await() },
                inventoryDispatcher = dispatcher,
            )
            model.ensureModuleListLoaded()
            runCurrent()
            model.markNeedRefresh()
            requests.single().complete("""[{"id":"installed"}]""")
            runCurrent()

            model.ensureModuleListLoaded()
            runCurrent()
            assertEquals(2, requests.size)
            requests.last().complete("")
            runCurrent()
            assertEquals(listOf("installed"), model.moduleList.map { it.dirId })

            model.ensureModuleListLoaded()
            runCurrent()
            assertEquals(3, requests.size)
            requests.last().complete("[]")
            runCurrent()
            model.ensureModuleListLoaded()
            runCurrent()
            assertEquals(3, requests.size)
            assertEquals(emptyList(), model.moduleList)
        } finally {
            Dispatchers.resetMain()
        }
    }
}
