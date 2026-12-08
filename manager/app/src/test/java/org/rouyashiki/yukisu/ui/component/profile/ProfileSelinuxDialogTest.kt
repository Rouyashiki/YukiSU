package org.rouyashiki.yukisu.ui.component.profile

import android.app.Application
import androidx.compose.material3.MaterialTheme
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.ui.platform.LocalAccessibilityManager
import androidx.compose.ui.semantics.SemanticsActions
import androidx.compose.ui.test.assertIsEnabled
import androidx.compose.ui.test.assertIsNotEnabled
import androidx.compose.ui.test.hasSetTextAction
import androidx.compose.ui.test.junit4.v2.createComposeRule
import androidx.compose.ui.test.onNodeWithText
import androidx.compose.ui.test.performClick
import androidx.compose.ui.test.performTextReplacement
import androidx.compose.ui.text.AnnotatedString
import androidx.test.core.app.ApplicationProvider
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.NonCancellable
import kotlinx.coroutines.withContext
import org.junit.Rule
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config
import org.robolectric.annotation.GraphicsMode
import org.rouyashiki.yukisu.R
import kotlin.test.assertEquals
import kotlin.test.assertTrue

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [36], application = Application::class)
@GraphicsMode(GraphicsMode.Mode.LEGACY)
class ProfileSelinuxDialogTest {
    @get:Rule
    val compose = createComposeRule()

    @Test
    fun confirmationRequiresTheCurrentDomainAndRules() {
        val oldResult = CompletableDeferred<Boolean>()
        val newResult = CompletableDeferred<Boolean>()
        val checked = mutableListOf<String>()
        val confirmed = mutableListOf<Pair<String, String>>()
        compose.setContent {
            CompositionLocalProvider(LocalAccessibilityManager provides null) {
                MaterialTheme {
                    ProfileSelinuxDialog(
                        initialDomain = "u:r:su:s0",
                        initialRules = "",
                        onDismiss = {},
                        onConfirm = { domain, rules -> confirmed += domain to rules },
                        validateRules = { rules ->
                            checked += rules
                            withContext(NonCancellable) {
                                when (rules) {
                                    "old" -> oldResult.await()
                                    "new" -> newResult.await()
                                    else -> false
                                }
                            }
                        },
                    )
                }
            }
        }
        val confirm = compose.onNodeWithText(ApplicationProvider.getApplicationContext<Application>().getString(R.string.confirm))
        val fields = compose.onAllNodes(hasSetTextAction())
        confirm.assertIsEnabled()
        val edit = checkNotNull(fields[1].fetchSemanticsNode().config[SemanticsActions.SetText].action)
        val click = checkNotNull(confirm.fetchSemanticsNode().config[SemanticsActions.OnClick].action)
        compose.runOnIdle {
            assertTrue(edit(AnnotatedString("old")))
            assertTrue(click())
            assertTrue(confirmed.isEmpty())
        }
        confirm.assertIsNotEnabled()
        compose.mainClock.advanceTimeBy(300)
        compose.runOnIdle { assertEquals(listOf("old"), checked) }

        fields[1].performTextReplacement("new")
        confirm.assertIsNotEnabled()
        compose.mainClock.advanceTimeBy(300)
        compose.runOnIdle {
            assertEquals(listOf("old", "new"), checked)
            oldResult.complete(true)
        }
        confirm.assertIsNotEnabled()
        compose.runOnIdle { newResult.complete(true) }
        confirm.assertIsEnabled()
        fields[0].performTextReplacement("invalid")
        confirm.assertIsNotEnabled()
        fields[0].performTextReplacement("u:r:test:s0")
        confirm.assertIsEnabled().performClick()
        compose.runOnIdle { assertEquals(listOf("u:r:test:s0" to "new"), confirmed) }
        fields[1].performTextReplacement("invalid")
        confirm.assertIsNotEnabled()
        compose.mainClock.advanceTimeBy(300)
        val invalidRules = ApplicationProvider.getApplicationContext<Application>().getString(R.string.profile_selinux_rules_invalid)
        compose.onNodeWithText(invalidRules).assertExists()
        confirm.assertIsNotEnabled()
    }
}
