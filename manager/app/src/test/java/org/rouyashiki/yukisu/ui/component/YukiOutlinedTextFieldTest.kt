package org.rouyashiki.yukisu.ui.component

import android.app.Application
import androidx.compose.material3.MaterialTheme
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalAccessibilityManager
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.test.assertTextEquals
import androidx.compose.ui.test.junit4.v2.createComposeRule
import androidx.compose.ui.test.onNodeWithTag
import androidx.compose.ui.test.performTextInput
import org.junit.Rule
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config
import org.robolectric.annotation.GraphicsMode
import org.rouyashiki.yukisu.ui.motion.LocalYukiMotion
import org.rouyashiki.yukisu.ui.motion.MotionPreset
import org.rouyashiki.yukisu.ui.motion.YukiMotion
import kotlin.test.assertEquals

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [36], application = Application::class)
@GraphicsMode(GraphicsMode.Mode.LEGACY)
class YukiOutlinedTextFieldTest {
    @get:Rule
    val compose = createComposeRule()

    @Test
    fun syncsUserTypingAndExternalReset() {
        var value by mutableStateOf("initial")
        setField(valueProvider = { value }, onValueChange = { value = it })

        compose.onNodeWithTag("field").assertTextEquals("initial")
        compose.onNodeWithTag("field").performTextInput("2")
        compose.waitForIdle()
        assertEquals("initial2", value)
        compose.onNodeWithTag("field").assertTextEquals("initial2")

        compose.runOnIdle { value = "" }
        compose.waitForIdle()
        compose.onNodeWithTag("field").assertTextEquals("")
    }

    @Test
    fun revertsRejectedInputAndAppliesTransformedInput() {
        var digits by mutableStateOf("0")
        setField(
            valueProvider = { digits },
            onValueChange = { next ->
                if (next.all(Char::isDigit)) {
                    digits = next
                }
            },
        )

        compose.onNodeWithTag("field").performTextInput("a")
        compose.waitForIdle()
        assertEquals("0", digits)
        compose.onNodeWithTag("field").assertTextEquals("0")

        compose.onNodeWithTag("field").performTextInput("7")
        compose.waitForIdle()
        assertEquals("07", digits)
        compose.onNodeWithTag("field").assertTextEquals("07")
    }

    @Test
    fun dropsPlaceholderWhenParentClearsOnFirstEdit() {
        var usingPlaceholder by mutableStateOf(true)
        var secret by mutableStateOf("")
        setField(
            valueProvider = { if (usingPlaceholder) "********" else secret },
            onValueChange = { next ->
                if (usingPlaceholder) {
                    usingPlaceholder = false
                    secret = ""
                } else {
                    secret = next
                }
            },
        )

        compose.onNodeWithTag("field").assertTextEquals("********")
        compose.onNodeWithTag("field").performTextInput("x")
        compose.waitForIdle()
        assertEquals("", secret)
        compose.onNodeWithTag("field").assertTextEquals("")

        compose.onNodeWithTag("field").performTextInput("abc")
        compose.waitForIdle()
        assertEquals("abc", secret)
        compose.onNodeWithTag("field").assertTextEquals("abc")
    }

    private fun setField(
        valueProvider: () -> String,
        onValueChange: (String) -> Unit,
    ) {
        compose.setContent {
            val motion = YukiMotion(MotionPreset.Off)
            CompositionLocalProvider(
                LocalYukiMotion provides motion,
                LocalAccessibilityManager provides null,
            ) {
                MaterialTheme(motionScheme = motion) {
                    YukiOutlinedTextField(
                        value = valueProvider(),
                        onValueChange = onValueChange,
                        modifier = Modifier.testTag("field"),
                        singleLine = true,
                    )
                }
            }
        }
        compose.waitForIdle()
    }
}
