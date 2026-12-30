package org.rouyashiki.yukisu.ui.component

import android.app.Application
import androidx.activity.compose.LocalOnBackPressedDispatcherOwner
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalAccessibilityManager
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.test.assertIsDisplayed
import androidx.compose.ui.test.assertIsOff
import androidx.compose.ui.test.assertIsOn
import androidx.compose.ui.test.getUnclippedBoundsInRoot
import androidx.compose.ui.test.hasSetTextAction
import androidx.compose.ui.test.junit4.v2.createComposeRule
import androidx.compose.ui.test.onNodeWithContentDescription
import androidx.compose.ui.test.onNodeWithTag
import androidx.compose.ui.test.onNodeWithText
import androidx.compose.ui.test.performClick
import androidx.compose.ui.test.performTextInput
import androidx.compose.ui.unit.height
import org.junit.Rule
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config
import org.robolectric.annotation.GraphicsMode
import org.rouyashiki.yukisu.R
import org.rouyashiki.yukisu.ui.motion.LocalYukiMotion
import org.rouyashiki.yukisu.ui.motion.MotionPreset
import org.rouyashiki.yukisu.ui.motion.YukiMotion
import org.rouyashiki.yukisu.ui.theme.ExpressiveShapes
import org.rouyashiki.yukisu.ui.theme.ExpressiveTypography
import org.rouyashiki.yukisu.ui.theme.LocalCompactWindow
import kotlin.test.assertEquals
import kotlin.test.assertTrue

@OptIn(ExperimentalMaterial3Api::class)
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [34], application = Application::class)
@GraphicsMode(GraphicsMode.Mode.LEGACY)
class SearchBarTest {
    @get:Rule
    val compose = createComposeRule()

    private val context get() = RuntimeEnvironment.getApplication()
    private val searchLabel get() = context.getString(R.string.ui_search)
    private val closeSearchLabel get() = context.getString(R.string.ui_close_search)
    private val clearSearchLabel get() = context.getString(R.string.log_viewer_clear_search)

    @Test
    fun expandingSearchKeepsHeaderTitleMountedAndShowsPillInput() {
        var query by mutableStateOf("")
        var clearCalls = 0

        compose.setContent {
            TestHost(MotionPreset.Off) {
                SearchAppBar(
                    title = { Text("SuperUser") },
                    searchText = query,
                    onSearchTextChange = { query = it },
                    onClearClick = {
                        clearCalls++
                        query = ""
                    },
                )
            }
        }
        compose.waitForIdle()

        compose.onNodeWithText("SuperUser").assertIsDisplayed()
        compose.onNodeWithContentDescription(searchLabel).assertIsOff().performClick()
        compose.waitForIdle()

        // Title stays mounted without swapping or hiding the header.
        compose.onNodeWithText("SuperUser").assertIsDisplayed()
        compose.onNodeWithContentDescription(closeSearchLabel).assertIsOn()
        compose.onNode(hasSetTextAction()).assertIsDisplayed()
        compose.onNodeWithText(searchLabel).assertIsDisplayed()
        compose.onNodeWithContentDescription(clearSearchLabel).assertDoesNotExist()

        compose.onNode(hasSetTextAction()).performTextInput("magisk")
        compose.waitForIdle()
        assertEquals("magisk", query)

        // Clear button clears the query while keeping the search bar open.
        compose.onNodeWithContentDescription(clearSearchLabel).assertIsDisplayed().performClick()
        compose.waitForIdle()
        assertEquals("", query)
        assertEquals(1, clearCalls)
        compose.onNode(hasSetTextAction()).assertIsDisplayed()

        // Toggling the header search button closes the search bar and invokes onClearClick.
        compose.onNodeWithContentDescription(closeSearchLabel).performClick()
        compose.waitForIdle()
        assertEquals(2, clearCalls)
        compose.onNode(hasSetTextAction()).assertDoesNotExist()
        compose.onNodeWithContentDescription(searchLabel).assertIsOff()
        compose.onNodeWithText("SuperUser").assertIsDisplayed()
    }

    @Test
    fun backPressClosesActiveSearchAndClearsQuery() {
        var query by mutableStateOf("kernel")
        var clearCalls = 0
        var triggerBack: (() -> Unit)? = null

        compose.setContent {
            val backDispatcher = LocalOnBackPressedDispatcherOwner.current?.onBackPressedDispatcher
            triggerBack = { backDispatcher?.onBackPressed() }
            TestHost(MotionPreset.Off) {
                SearchAppBar(
                    title = { Text("Modules") },
                    searchText = query,
                    onSearchTextChange = { query = it },
                    onClearClick = {
                        clearCalls++
                        query = ""
                    },
                )
            }
        }
        compose.waitForIdle()

        // Non-empty query keeps the search bar open upon entering the screen.
        compose.onNode(hasSetTextAction()).assertIsDisplayed()

        compose.runOnUiThread { checkNotNull(triggerBack).invoke() }
        compose.waitForIdle()

        assertEquals("", query)
        assertEquals(1, clearCalls)
        compose.onNode(hasSetTextAction()).assertDoesNotExist()
    }

    @Test
    fun expandAndCollapseAnimateSmoothlyInSinglePhaseWithoutHeavyBounce() {
        var visible by mutableStateOf(false)
        var query by mutableStateOf("")

        compose.mainClock.autoAdvance = false
        compose.setContent {
            TestHost(MotionPreset.QBouncy) {
                Box(modifier = Modifier.fillMaxWidth().testTag("search_slot")) {
                    YukiExpandableSearchBar(
                        visible = visible,
                        value = query,
                        onValueChange = { query = it },
                        onClearClick = { query = "" },
                        requestFocusOnExpand = false,
                    )
                }
            }
        }
        compose.mainClock.advanceTimeByFrame()
        compose.runOnIdle {}
        assertEquals(0f, slotHeightDp())

        compose.runOnIdle { visible = true }
        val openingHeights = mutableListOf<Float>()
        repeat(20) {
            compose.mainClock.advanceTimeBy(16L)
            compose.runOnIdle {}
            openingHeights += slotHeightDp()
        }
        compose.mainClock.advanceTimeBy(500L)
        compose.runOnIdle {}
        val settledHeight = slotHeightDp()

        assertTrue(settledHeight >= 56f, "Expected settled pill height >= 56dp, got $settledHeight")
        assertTrue(
            openingHeights.any { it in 1f..(settledHeight - 4f) },
            "Expected intermediate expanding frames: $openingHeights",
        )
        // Spring stays well-damped without bouncing far past its settled height.
        val peakHeight = openingHeights.maxOrNull() ?: 0f
        assertTrue(
            peakHeight <= settledHeight + 3f,
            "Expected restrained overshoot (peak=$peakHeight, settled=$settledHeight)",
        )

        compose.runOnIdle { visible = false }
        val closingHeights = mutableListOf<Float>()
        repeat(15) {
            compose.mainClock.advanceTimeBy(16L)
            compose.runOnIdle {}
            closingHeights += slotHeightDp()
        }
        compose.mainClock.advanceTimeBy(500L)
        compose.runOnIdle {}

        assertTrue(
            closingHeights.any { it in 1f..(settledHeight - 4f) },
            "Expected intermediate collapsing frames: $closingHeights",
        )
        assertEquals(0f, slotHeightDp())
    }

    private fun slotHeightDp(): Float =
        compose.onNodeWithTag("search_slot").getUnclippedBoundsInRoot().height.value

    @androidx.compose.runtime.Composable
    private fun TestHost(
        preset: MotionPreset,
        content: @androidx.compose.runtime.Composable () -> Unit,
    ) {
        val motion = YukiMotion(preset)
        CompositionLocalProvider(
            LocalYukiMotion provides motion,
            LocalCompactWindow provides false,
            LocalAccessibilityManager provides null,
        ) {
            MaterialTheme(
                typography = ExpressiveTypography,
                shapes = ExpressiveShapes,
                motionScheme = motion,
            ) {
                content()
            }
        }
    }
}
