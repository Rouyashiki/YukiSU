package org.rouyashiki.yukisu.ui.kasumi

import android.app.Application
import androidx.compose.material3.MaterialTheme
import androidx.compose.ui.test.junit4.v2.createComposeRule
import androidx.compose.ui.test.onNodeWithText
import androidx.compose.ui.test.performClick
import org.json.JSONObject
import org.junit.Rule
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config
import org.robolectric.annotation.GraphicsMode
import org.rouyashiki.yukisu.R
import org.rouyashiki.yukisu.ui.kasumi.util.KasumiManager
import org.rouyashiki.yukisu.ui.kasumi.util.KasumiUiAdapter
import kotlin.test.assertEquals
import kotlin.test.assertFalse
import kotlin.test.assertTrue

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [34, 36], application = Application::class)
@GraphicsMode(GraphicsMode.Mode.LEGACY)
class KasumiRecoveryStatusTest {
    @get:Rule
    val compose = createComposeRule()

    private val context get() = RuntimeEnvironment.getApplication()

    @Test
    fun parseRecoveryStatusReadsFieldsAndDefaults() {
        val disabled = KasumiManager.parseRecoveryStatus(
            JSONObject("""{"boot_attempts":3,"max_attempts":5,"mounting_disabled":true}""")
        )
        assertEquals(3, disabled.bootAttempts)
        assertEquals(5, disabled.maxAttempts)
        assertTrue(disabled.mountingDisabled)

        val defaults = KasumiManager.parseRecoveryStatus(JSONObject("{}"))
        assertEquals(0, defaults.bootAttempts)
        assertEquals(3, defaults.maxAttempts)
        assertFalse(defaults.mountingDisabled)
    }

    @Test
    fun statusTabShowsRecoveryBannerAndInvokesResetOnlyWhenDisabled() {
        var resets = 0
        compose.setContent {
            MaterialTheme {
                StatusTab(
                    kasumiStatus = KasumiUiAdapter.KasumiStatus.AVAILABLE,
                    kasumiBuiltin = true,
                    version = "19",
                    systemInfo = KasumiUiAdapter.SystemInfo(
                        kernel = "6.12",
                        mountBase = "",
                        activeMounts = emptyList(),
                        kasumiModuleIds = emptyList(),
                        kasumiMismatch = false,
                        mismatchMessage = null,
                        viewsEnabled = false,
                    ),
                    storageInfo = KasumiUiAdapter.StorageInfo("-", "-", "-", "0%", "unknown"),
                    modules = emptyList(),
                    recovery = KasumiManager.RecoveryStatus(
                        bootAttempts = 0,
                        maxAttempts = 3,
                        mountingDisabled = true,
                    ),
                    recoveryResetting = false,
                    onResetRecovery = { resets++ },
                    onRefresh = {},
                )
            }
        }

        compose.onNodeWithText(context.getString(R.string.kasumi_recovery_title)).assertExists()
        compose.onNodeWithText(context.getString(R.string.kasumi_recovery_reset)).performClick()
        assertEquals(1, resets)
    }

    @Test
    fun statusTabHidesRecoveryBannerWhenMountingEnabled() {
        compose.setContent {
            MaterialTheme {
                StatusTab(
                    kasumiStatus = KasumiUiAdapter.KasumiStatus.AVAILABLE,
                    kasumiBuiltin = true,
                    version = "19",
                    systemInfo = KasumiUiAdapter.SystemInfo(
                        kernel = "6.12",
                        mountBase = "",
                        activeMounts = emptyList(),
                        kasumiModuleIds = emptyList(),
                        kasumiMismatch = false,
                        mismatchMessage = null,
                        viewsEnabled = true,
                    ),
                    storageInfo = KasumiUiAdapter.StorageInfo("-", "-", "-", "0%", "unknown"),
                    modules = emptyList(),
                    recovery = KasumiManager.RecoveryStatus(mountingDisabled = false),
                    onRefresh = {},
                )
            }
        }

        compose.onNodeWithText(context.getString(R.string.kasumi_recovery_title)).assertDoesNotExist()
    }
}
