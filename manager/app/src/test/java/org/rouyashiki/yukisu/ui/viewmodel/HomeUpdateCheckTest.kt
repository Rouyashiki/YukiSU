package org.rouyashiki.yukisu.ui.viewmodel

import android.app.Application
import android.system.Os
import android.system.StructUtsname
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
import org.robolectric.annotation.Implementation
import org.robolectric.annotation.Implements
import org.rouyashiki.yukisu.ui.util.module.LatestVersionInfo
import kotlin.test.assertEquals

@OptIn(ExperimentalCoroutinesApi::class)
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [36], application = Application::class, shadows = [HomeUpdateCheckTest.HostOs::class])
class HomeUpdateCheckTest {
    @Implements(Os::class)
    class HostOs {
        companion object {
            @JvmStatic
            @Implementation
            fun uname() = StructUtsname("Linux", "test", "6.6.0", "test", "aarch64")
        }
    }

    @Test
    fun sharesRequestsAndKeepsTheLastReleaseWhileWaitingToRetry() = runTest {
        Dispatchers.setMain(StandardTestDispatcher(testScheduler))
        try {
            var now = 0L
            val requests = mutableListOf<CompletableDeferred<LatestVersionInfo>>()
            val model = HomeViewModel(
                fetchRelease = { CompletableDeferred<LatestVersionInfo>().also(requests::add).await() },
                elapsedRealtime = { now },
            )
            model.checkReleaseUpdate()
            model.checkReleaseUpdate()
            runCurrent()
            requests.single().complete(LatestVersionInfo(versionCode = 42))
            runCurrent()
            model.checkReleaseUpdate()
            runCurrent()
            assertEquals(1, requests.size)
            model.checkReleaseUpdate(force = true)
            runCurrent()
            requests.last().complete(LatestVersionInfo())
            runCurrent()
            assertEquals(42, model.latestVersionInfo.versionCode)
            now = 299_999L
            model.checkReleaseUpdate()
            runCurrent()
            assertEquals(2, requests.size)
            now++
            model.checkReleaseUpdate()
            runCurrent()
            assertEquals(3, requests.size)
            requests.last().complete(LatestVersionInfo(versionCode = 43))
            runCurrent()
            assertEquals(43, model.latestVersionInfo.versionCode)
        } finally {
            Dispatchers.resetMain()
        }
    }
}
