package org.rouyashiki.yukisu.ui.component

import android.app.Application
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalAccessibilityManager
import androidx.compose.ui.test.getUnclippedBoundsInRoot
import androidx.compose.ui.test.isDialog
import androidx.compose.ui.test.junit4.v2.createComposeRule
import androidx.compose.ui.test.onNodeWithText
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
import kotlin.test.assertTrue

@OptIn(ExperimentalMaterial3Api::class)
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [36], application = Application::class)
@GraphicsMode(GraphicsMode.Mode.LEGACY)
class YukiModalBottomSheetTest {
    @get:Rule
    val compose = createComposeRule()

    @Test
    fun defaultSheetExpandsCompactContentFully() {
        compose.mainClock.autoAdvance = false
        compose.setContent {
            val motion = YukiMotion(MotionPreset.Off)
            CompositionLocalProvider(
                LocalYukiMotion provides motion,
                LocalAccessibilityManager provides null,
            ) {
                MaterialTheme(motionScheme = motion) {
                    YukiModalBottomSheet(onDismissRequest = {}) {
                        Spacer(modifier = Modifier.height(140.dp))
                        Box(modifier = Modifier.fillMaxWidth()) {
                            Text("Bottom Action")
                        }
                        Spacer(modifier = Modifier.height(24.dp))
                    }
                }
            }
        }
        compose.mainClock.advanceTimeBy(1_000L)
        compose.runOnIdle {}

        val dialogBounds = compose.onNode(isDialog()).getUnclippedBoundsInRoot()
        val actionBounds = compose.onNodeWithText("Bottom Action").getUnclippedBoundsInRoot()
        assertTrue(
            actionBounds.bottom <= dialogBounds.bottom,
            "Expected bottom action (${actionBounds.bottom}) to fit within dialog (${dialogBounds.bottom})",
        )
    }
}
