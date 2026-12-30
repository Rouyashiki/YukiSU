package org.rouyashiki.yukisu.ui.component

import android.app.Application
import androidx.compose.foundation.ScrollState
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.material3.MaterialTheme
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.mutableStateOf
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.test.junit4.v2.createComposeRule
import androidx.compose.ui.test.onNodeWithTag
import androidx.compose.ui.test.performTouchInput
import androidx.compose.ui.unit.dp
import org.junit.Rule
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config
import org.robolectric.annotation.GraphicsMode
import org.rouyashiki.yukisu.ui.motion.LocalYukiMotion
import org.rouyashiki.yukisu.ui.motion.MotionPreset
import org.rouyashiki.yukisu.ui.motion.YukiMotion
import kotlin.math.roundToInt
import kotlin.test.assertEquals
import kotlin.test.assertTrue

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [34], application = Application::class)
@GraphicsMode(GraphicsMode.Mode.NATIVE)
class BoundedAutoScrollTextTest {
    @get:Rule
    val compose = createComposeRule()

    private val longKernelRelease =
        "6.12.69-android16-6-g43b5ab7e247d-abogki5583438-dirty-extra-long-build"

    @Test
    fun overflowingTextScrollsStartToEndPausesThenRestartsFromStart() {
        var scrollState: ScrollState? = null
        var velocityPxPerSec = 0f
        val startDelay = 1_500L
        val endDelay = 1_800L
        val fadeOut = 150
        val fadeIn = 200
        val velocity = 40.dp

        compose.mainClock.autoAdvance = false
        compose.setContent {
            val state = rememberScrollState()
            scrollState = state
            velocityPxPerSec = with(LocalDensity.current) { velocity.toPx() }
            TestHost(MotionPreset.QBouncy) {
                Box(modifier = Modifier.width(120.dp)) {
                    BoundedAutoScrollText(
                        text = longKernelRelease,
                        modifier = Modifier.testTag("kernel"),
                        scrollState = state,
                        velocity = velocity,
                        startDelayMillis = startDelay,
                        endDelayMillis = endDelay,
                        fadeOutMillis = fadeOut,
                        fadeInMillis = fadeIn,
                    )
                }
            }
        }
        advance(32L)

        val state = checkNotNull(scrollState)
        val maxScroll = state.maxValue
        assertTrue(maxScroll in 1 until Int.MAX_VALUE, "Expected overflowing text, maxValue=$maxScroll")
        assertEquals(0, state.value)

        // Remains left-aligned throughout the initial dwell.
        advance(1_000L)
        assertEquals(0, state.value)

        val expectedScrollDuration = ((maxScroll / velocityPxPerSec) * 1_000f).roundToInt().toLong()
        assertTrue(expectedScrollDuration > 400L, "Expected measurable scroll duration: $expectedScrollDuration")

        // Moves smoothly through intermediate offsets after startDelay.
        advance(500L + expectedScrollDuration / 2)
        assertTrue(
            state.value in 1 until maxScroll,
            "Expected intermediate scroll offset, got ${state.value} / $maxScroll",
        )

        // Reaches right-aligned end and stops there.
        advance(expectedScrollDuration / 2 + 120L)
        assertEquals(maxScroll, state.value)

        // Holds right-aligned during endDelay without LED wrap-around.
        advance(1_000L)
        assertEquals(maxScroll, state.value)

        // After endDelay and reset transition, returns cleanly to left-aligned.
        advance(800L + fadeOut + fadeIn + 120L)
        assertEquals(0, state.value)

        // Holds left-aligned for startDelay, then starts the second cycle without double-waiting.
        advance(900L)
        assertEquals(0, state.value)

        advance(600L + expectedScrollDuration / 3)
        assertTrue(
            state.value in 1..maxScroll,
            "Expected second cycle to start scrolling after single startDelay, got ${state.value}",
        )
    }

    @Test
    fun shortTextStaysStaticAtStart() {
        var scrollState: ScrollState? = null
        compose.mainClock.autoAdvance = false
        compose.setContent {
            val state = rememberScrollState()
            scrollState = state
            TestHost(MotionPreset.QBouncy) {
                Box(modifier = Modifier.width(300.dp)) {
                    BoundedAutoScrollText(
                        text = "6.12.69",
                        scrollState = state,
                    )
                }
            }
        }
        advance(32L)

        val state = checkNotNull(scrollState)
        assertEquals(0, state.maxValue)
        advance(10_000L)
        assertEquals(0, state.value)
    }

    @Test
    fun manualDragPausesAutoScrollAndResumesAfterCooldown() {
        var scrollState: ScrollState? = null
        var velocityPxPerSec = 0f
        val startDelay = 1_000L
        val userResumeDelay = 2_500L
        val velocity = 40.dp

        compose.mainClock.autoAdvance = false
        compose.setContent {
            val state = rememberScrollState()
            scrollState = state
            velocityPxPerSec = with(LocalDensity.current) { velocity.toPx() }
            TestHost(MotionPreset.QBouncy) {
                Box(modifier = Modifier.width(120.dp)) {
                    BoundedAutoScrollText(
                        text = longKernelRelease,
                        modifier = Modifier.testTag("kernel"),
                        scrollState = state,
                        velocity = velocity,
                        startDelayMillis = startDelay,
                        endDelayMillis = 1_200L,
                        userResumeDelayMillis = userResumeDelay,
                    )
                }
            }
        }
        advance(32L)

        val state = checkNotNull(scrollState)
        val maxScroll = state.maxValue
        assertTrue(maxScroll in 1 until Int.MAX_VALUE)

        // Start dragging leftward while holding the pointer down.
        compose.onNodeWithTag("kernel").performTouchInput {
            down(center)
            moveBy(Offset(-60f, 0f), delayMillis = 100L)
        }
        advance(100L)
        val draggedOffset = state.value
        assertTrue(draggedOffset > 0, "Expected manual drag to move scroll offset, got $draggedOffset")

        // Auto-scroll must not fight the held pointer even past startDelay.
        advance(1_500L)
        assertEquals(draggedOffset, state.value)

        // Release the pointer, allow any post-drag fling to settle, then verify cooldown holds.
        compose.onNodeWithTag("kernel").performTouchInput {
            up()
        }
        advance(600L)
        assertTrue(!state.isScrollInProgress, "Expected post-drag fling to settle")
        val settledOffset = state.value
        assertTrue(settledOffset in draggedOffset until maxScroll, "Expected mid-scroll offset: $settledOffset / $maxScroll")

        advance(1_500L)
        assertEquals(settledOffset, state.value)

        // After userResumeDelay elapses from settle, auto-scroll resumes smoothly toward the right edge.
        val remainingDuration = (((maxScroll - settledOffset) / velocityPxPerSec) * 1_000f)
            .roundToInt()
            .toLong()
        advance(1_200L + remainingDuration + 200L)
        assertEquals(maxScroll, state.value)
    }

    @Test
    fun changingTextResetsScrollPositionToStart() {
        val textState = mutableStateOf(longKernelRelease)
        var scrollState: ScrollState? = null
        var velocityPxPerSec = 0f
        val velocity = 50.dp

        compose.mainClock.autoAdvance = false
        compose.setContent {
            val state = rememberScrollState()
            scrollState = state
            velocityPxPerSec = with(LocalDensity.current) { velocity.toPx() }
            TestHost(MotionPreset.QBouncy) {
                Box(modifier = Modifier.width(120.dp)) {
                    BoundedAutoScrollText(
                        text = textState.value,
                        scrollState = state,
                        velocity = velocity,
                        startDelayMillis = 500L,
                    )
                }
            }
        }
        advance(32L)

        val state = checkNotNull(scrollState)
        val maxScroll = state.maxValue
        val halfScroll = ((maxScroll / velocityPxPerSec) * 500f).roundToInt().toLong()
        advance(500L + halfScroll)
        assertTrue(state.value > 0, "Expected scrolled position before text change")

        compose.runOnIdle {
            textState.value = "6.12.69-original-kernel-release-string-for-verification-1234567890"
        }
        advance(32L)
        assertEquals(0, state.value)
    }

    @Test
    fun disabledMotionStopsAutoScrollWhileKeepingManualDrag() {
        var scrollState: ScrollState? = null
        compose.mainClock.autoAdvance = false
        compose.setContent {
            val state = rememberScrollState()
            scrollState = state
            TestHost(MotionPreset.Off) {
                Box(modifier = Modifier.width(120.dp)) {
                    BoundedAutoScrollText(
                        text = longKernelRelease,
                        modifier = Modifier.testTag("kernel"),
                        scrollState = state,
                    )
                }
            }
        }
        advance(32L)

        val state = checkNotNull(scrollState)
        assertTrue(state.maxValue in 1 until Int.MAX_VALUE)

        advance(5_000L)
        assertEquals(0, state.value)

        compose.onNodeWithTag("kernel").performTouchInput {
            down(center)
            moveBy(Offset(-60f, 0f), delayMillis = 100L)
            up()
        }
        advance(100L)
        assertTrue(state.value > 0, "Expected manual drag to remain active when motion is Off")
    }

    private fun advance(millis: Long) {
        compose.mainClock.advanceTimeBy(millis)
        compose.runOnIdle {}
    }

    @androidx.compose.runtime.Composable
    private fun TestHost(
        preset: MotionPreset,
        content: @androidx.compose.runtime.Composable () -> Unit,
    ) {
        val motion = YukiMotion(preset)
        CompositionLocalProvider(LocalYukiMotion provides motion) {
            MaterialTheme(motionScheme = motion) {
                content()
            }
        }
    }
}
