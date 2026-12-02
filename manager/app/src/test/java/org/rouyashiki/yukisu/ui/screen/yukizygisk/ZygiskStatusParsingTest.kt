package org.rouyashiki.yukisu.ui.screen.yukizygisk

import android.app.Application
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config
import org.rouyashiki.yukisu.R
import kotlin.test.assertEquals
import kotlin.test.assertFalse
import kotlin.test.assertNull
import kotlin.test.assertTrue

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [36], application = Application::class)
class ZygiskStatusParsingTest {
    private fun field(value: Any, name: String): Any? =
        value.javaClass.getDeclaredField(name).apply { isAccessible = true }.get(value)

    private fun modules(capability: Boolean, records: String): List<*> {
        val parse = Class.forName("org.rouyashiki.yukisu.ui.screen.yukizygisk.YukiZygiskScreenKt")
            .getDeclaredMethod("parseYzStatus", String::class.java).apply { isAccessible = true }
        val status = requireNotNull(parse.invoke(null, """
            {"zygisk_module_monitor":true,"zygisk_module_outcomes":$capability,
             "modules":["zygisk_vector"],
             "zygote_monitor":[{"pid":17,"generation":3,"abi":"arm64-v8a","state":"injected"}],
             "runtime":[$records]}
        """.trimIndent()))
        val zygote = (field(status, "zygotes") as List<*>).single()!!
        return field(zygote, "modules") as List<*>
    }

    private fun record(generation: Int = 3, abi: String = "arm64-v8a", process: String = "running") = """
        {"pid":17,"generation":$generation,"abi":"$abi","kind":"zygote",
         "module":"zygisk_vector","state":"failed","process_state":"$process",
         "load_success_seen":true,"load_failure_seen":true}
    """.trimIndent()

    @Test
    fun mixedOutcomeRemainsVisibleInTheCurrentZygote() {
        val rows = modules(true, listOf(record(), record(2), record(abi = "armeabi-v7a"),
            record(process = "exited")).joinToString(","))
        val row = rows.single()!!
        assertEquals("zygisk_vector", field(row, "name"))
        assertTrue((field(row, "outcome") as ZygiskLoadOutcome).partial)
    }

    @Test
    fun oldGenerationOtherAbiAndExitedReportsAreNotCurrent() {
        assertTrue(modules(true, listOf(record(2), record(abi = "armeabi-v7a"),
            record(process = "exited")).joinToString(",")).isEmpty())
    }

    @Test
    fun legacyFailureRemainsVisibleWithoutInventingSuccess() {
        val row = modules(false, record()).single()!!
        val outcome = field(row, "outcome") as ZygiskLoadOutcome
        assertTrue(outcome.failure)
        assertFalse(outcome.success)
        assertFalse(outcome.complete)
    }

    @Test
    fun nativeModulesDisabledFlagParsesAndDefaultsToFalse() {
        val parse = Class.forName("org.rouyashiki.yukisu.ui.screen.yukizygisk.YukiZygiskScreenKt")
            .getDeclaredMethod("parseYzStatus", String::class.java).apply { isAccessible = true }
        val disabled = requireNotNull(parse.invoke(null, """{"native_modules_disabled":true}"""))
        assertTrue(field(disabled, "nativeModulesDisabled") as Boolean)
        val enabled = requireNotNull(parse.invoke(null, """{"native_modules_disabled":false}"""))
        assertFalse(field(enabled, "nativeModulesDisabled") as Boolean)
        val omitted = requireNotNull(parse.invoke(null, """{}"""))
        assertFalse(field(omitted, "nativeModulesDisabled") as Boolean)
    }

    @Test
    fun safeModeFlagParsesAndDefaultsToFalse() {
        val parse = Class.forName("org.rouyashiki.yukisu.ui.screen.yukizygisk.YukiZygiskScreenKt")
            .getDeclaredMethod("parseYzStatus", String::class.java).apply { isAccessible = true }
        val active = requireNotNull(parse.invoke(null, """{"safe_mode":true}"""))
        assertTrue(field(active, "safeMode") as Boolean)
        val inactive = requireNotNull(parse.invoke(null, """{"safe_mode":false}"""))
        assertFalse(field(inactive, "safeMode") as Boolean)
        val omitted = requireNotNull(parse.invoke(null, """{}"""))
        assertFalse(field(omitted, "safeMode") as Boolean)
    }

    @Test
    fun zygoteFailedMessageOnlyReportsSafeModeWhenSafeModeIsActive() {
        val screenClass = Class.forName("org.rouyashiki.yukisu.ui.screen.yukizygisk.YukiZygiskScreenKt")
        val monitorStateClass = Class.forName("org.rouyashiki.yukisu.ui.screen.yukizygisk.MonitorState")
        val stateByName = monitorStateClass.enumConstants!!.associateBy { (it as Enum<*>).name }
        val messageRes = screenClass.getDeclaredMethod(
            "zygoteStateMessageRes",
            monitorStateClass,
            Boolean::class.javaPrimitiveType,
        ).apply { isAccessible = true }

        assertNull(messageRes.invoke(null, stateByName["Injected"], false))
        assertEquals(
            R.string.yukizygisk_zygote_injection_failed_message,
            messageRes.invoke(null, stateByName["Failed"], false),
        )
        assertEquals(
            R.string.yukizygisk_zygote_failed_message,
            messageRes.invoke(null, stateByName["Failed"], true),
        )
        assertEquals(
            R.string.yukizygisk_zygote_crashed_message,
            messageRes.invoke(null, stateByName["Crashed"], false),
        )
    }
}
