package org.rouyashiki.yukisu.ui.theme

import android.app.Application
import android.content.Context
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.ColorScheme
import androidx.compose.material3.MaterialTheme
import androidx.compose.runtime.SideEffect
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.toArgb
import androidx.compose.ui.test.assertIsDisplayed
import androidx.compose.ui.test.assertIsEnabled
import androidx.compose.ui.test.assertIsNotEnabled
import androidx.compose.ui.test.junit4.v2.createComposeRule
import androidx.compose.ui.test.onNodeWithText
import androidx.compose.ui.test.performClick
import androidx.compose.ui.test.performScrollTo
import androidx.core.content.edit
import com.materialkolor.dynamiccolor.ColorSpec
import org.junit.After
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config
import org.robolectric.annotation.GraphicsMode
import org.rouyashiki.yukisu.R
import org.rouyashiki.yukisu.ui.screen.moreSettings.AppearanceSettings
import org.rouyashiki.yukisu.ui.screen.moreSettings.MoreSettingsHandlers
import org.rouyashiki.yukisu.ui.screen.moreSettings.component.MoreSettingsDialogs
import org.rouyashiki.yukisu.ui.screen.moreSettings.state.MoreSettingsState
import kotlin.test.assertEquals
import kotlin.test.assertNotEquals

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [31, 36], application = Application::class)
@GraphicsMode(GraphicsMode.Mode.LEGACY)
class PaletteStyleColorSpecTest {
    @get:Rule
    val compose = createComposeRule()

    private val context: Context get() = RuntimeEnvironment.getApplication()
    private val themePrefs get() = context.getSharedPreferences("theme_prefs", Context.MODE_PRIVATE)

    @Before
    fun prepare() {
        ThemeConfig.reset()
        CardConfig.reset()
        themePrefs.edit { clear() }
    }

    @After
    fun cleanup() {
        ThemeConfig.reset()
        CardConfig.reset()
    }

    @Test
    fun effectiveColorSpecAndAvailableSpecsMatchStyleCapabilities() {
        val spec2025Styles = setOf(
            PaletteStyle.TonalSpot,
            PaletteStyle.Neutral,
            PaletteStyle.Vibrant,
            PaletteStyle.Expressive,
        )
        PaletteStyle.entries.forEach { style ->
            when (style) {
                PaletteStyle.Cmf -> {
                    assertEquals(listOf(ColorSpec.SpecVersion.SPEC_2026), availableColorSpecsFor(style))
                    assertEquals(
                        ColorSpec.SpecVersion.SPEC_2026,
                        ColorSpec.SpecVersion.SPEC_2021.effectiveFor(style),
                    )
                    assertEquals(
                        ColorSpec.SpecVersion.SPEC_2026,
                        ColorSpec.SpecVersion.SPEC_2025.effectiveFor(style),
                    )
                }
                in spec2025Styles -> {
                    assertEquals(
                        listOf(ColorSpec.SpecVersion.SPEC_2021, ColorSpec.SpecVersion.SPEC_2025),
                        availableColorSpecsFor(style),
                    )
                    assertEquals(
                        ColorSpec.SpecVersion.SPEC_2021,
                        ColorSpec.SpecVersion.SPEC_2021.effectiveFor(style),
                    )
                    assertEquals(
                        ColorSpec.SpecVersion.SPEC_2025,
                        ColorSpec.SpecVersion.SPEC_2025.effectiveFor(style),
                    )
                    assertEquals(
                        ColorSpec.SpecVersion.SPEC_2021,
                        ColorSpec.SpecVersion.SPEC_2026.effectiveFor(style),
                    )
                }
                else -> {
                    assertEquals(listOf(ColorSpec.SpecVersion.SPEC_2021), availableColorSpecsFor(style))
                    assertEquals(
                        ColorSpec.SpecVersion.SPEC_2021,
                        ColorSpec.SpecVersion.SPEC_2025.effectiveFor(style),
                    )
                }
            }
        }
    }

    @Test
    fun dynamicPaletteGenerationDistinguishesStylesAndSpecs() {
        val seed = Color(0xFF415F91).toArgb()
        val tonal2021 = dynamicPaletteColorScheme(seed, dark = false, style = PaletteStyle.TonalSpot, spec = ColorSpec.SpecVersion.SPEC_2021)
        val tonal2025 = dynamicPaletteColorScheme(seed, dark = false, style = PaletteStyle.TonalSpot, spec = ColorSpec.SpecVersion.SPEC_2025)
        val expressive2025 = dynamicPaletteColorScheme(seed, dark = false, style = PaletteStyle.Expressive, spec = ColorSpec.SpecVersion.SPEC_2025)
        val monochrome = dynamicPaletteColorScheme(seed, dark = false, style = PaletteStyle.Monochrome, spec = ColorSpec.SpecVersion.SPEC_2021)
        val cmf = dynamicPaletteColorScheme(seed, dark = false, style = PaletteStyle.Cmf, spec = ColorSpec.SpecVersion.SPEC_2025)

        assertNotEquals(schemeSignature(tonal2021), schemeSignature(tonal2025))
        assertNotEquals(schemeSignature(tonal2025), schemeSignature(expressive2025))
        assertNotEquals(tonal2025.primary, monochrome.primary)
        assertNotEquals(schemeSignature(tonal2025), schemeSignature(cmf))
    }

    @Test
    fun themeManagerPersistsAndRestoresColorStyleAndSpec() {
        ThemeManager.saveColorStyle(context, PaletteStyle.Expressive)
        ThemeManager.saveColorSpec(context, ColorSpec.SpecVersion.SPEC_2021)

        ThemeConfig.reset()
        ThemeManager.loadColorSettings(context)
        assertEquals(PaletteStyle.Expressive, ThemeConfig.paletteStyle)
        assertEquals(ColorSpec.SpecVersion.SPEC_2021, ThemeConfig.colorSpec)

        themePrefs.edit {
            putString("color_style", "UnknownStyle")
            putString("color_spec", "UnknownSpec")
        }
        ThemeManager.loadColorSettings(context)
        assertEquals(PaletteStyle.TonalSpot, ThemeConfig.paletteStyle)
        assertEquals(ColorSpec.SpecVersion.SPEC_2025, ThemeConfig.colorSpec)
    }

    @Test
    fun kernelSuThemeAppliesSelectedStyleAndSpecAndPreservesTransPride() {
        ThemeManager.saveDynamicColorState(context, false)
        ThemeManager.saveThemeColors(context, "green")
        ThemeManager.saveColorStyle(context, PaletteStyle.Vibrant)
        ThemeManager.saveColorSpec(context, ColorSpec.SpecVersion.SPEC_2025)

        val observed = mutableListOf<ColorScheme>()
        compose.setContent {
            KernelSUTheme(darkTheme = false, showBackground = false) {
                val scheme = MaterialTheme.colorScheme
                SideEffect { observed += scheme }
            }
        }
        val greenSeed = ThemeColors.Green.seedColor!!.toArgb()
        compose.runOnIdle {
            assertEquals(
                dynamicPaletteColorScheme(greenSeed, dark = false, style = PaletteStyle.Vibrant, spec = ColorSpec.SpecVersion.SPEC_2025).primary,
                observed.last().primary,
            )
            ThemeManager.saveColorSpec(context, ColorSpec.SpecVersion.SPEC_2021)
        }
        compose.runOnIdle {
            assertEquals(
                schemeSignature(
                    dynamicPaletteColorScheme(greenSeed, dark = false, style = PaletteStyle.Vibrant, spec = ColorSpec.SpecVersion.SPEC_2021)
                ),
                schemeSignature(observed.last()),
            )
            ThemeManager.saveThemeColors(context, "trans")
        }
        compose.runOnIdle {
            assertEquals(ThemeColors.TransPride.primaryLight, observed.last().primary)
            assertEquals(ThemeColors.TransPride.secondaryLight, observed.last().secondary)
        }
    }

    @Test
    fun appearanceSettingsAllowsPickingStyleAndSpecWithCapabilityGating() {
        ThemeManager.saveDynamicColorState(context, true)
        ThemeManager.saveColorStyle(context, PaletteStyle.TonalSpot)
        ThemeManager.saveColorSpec(context, ColorSpec.SpecVersion.SPEC_2025)

        val settings = context.getSharedPreferences("settings", Context.MODE_PRIVATE)
        val state = MoreSettingsState(context, settings, systemIsDark = false)

        compose.setContent {
            val scope = rememberCoroutineScope()
            val handlers = remember { MoreSettingsHandlers(context, settings, state, scope) }
            val picker = rememberLauncherForActivityResult(ActivityResultContracts.GetContent()) {}
            KernelSUTheme(darkTheme = false, showBackground = false) {
                Column(Modifier.verticalScroll(rememberScrollState())) {
                    AppearanceSettings(state, handlers, picker, scope)
                }
                MoreSettingsDialogs(state, handlers)
            }
        }

        val styleItem = compose.onNodeWithText(context.getString(R.string.settings_color_style))
        val specItem = compose.onNodeWithText(context.getString(R.string.settings_color_spec))

        styleItem.performScrollTo().assertIsDisplayed().assertIsEnabled()
        specItem.performScrollTo().assertIsDisplayed().assertIsEnabled()

        // Switch style to Expressive, then switch spec to SPEC_2021.
        styleItem.performScrollTo().performClick()
        compose.onNodeWithText(PaletteStyle.Expressive.name).performScrollTo().performClick()
        compose.waitForIdle()
        assertEquals(PaletteStyle.Expressive, ThemeConfig.paletteStyle)
        specItem.performScrollTo().assertIsEnabled().performClick()
        compose.onNodeWithText(ColorSpec.SpecVersion.SPEC_2021.name).performClick()
        compose.waitForIdle()
        assertEquals(ColorSpec.SpecVersion.SPEC_2021, ThemeConfig.colorSpec)

        // Switching to Cmf locks spec to SPEC_2026 without overwriting saved SPEC_2021.
        styleItem.performScrollTo().performClick()
        compose.onNodeWithText(PaletteStyle.Cmf.name).performScrollTo().performClick()
        compose.waitForIdle()
        assertEquals(PaletteStyle.Cmf, ThemeConfig.paletteStyle)
        assertEquals(ColorSpec.SpecVersion.SPEC_2021, ThemeConfig.colorSpec)
        compose.onNodeWithText(ColorSpec.SpecVersion.SPEC_2026.name).performScrollTo().assertIsDisplayed()
        specItem.performScrollTo().assertIsNotEnabled()

        // Switching to Rainbow locks spec to SPEC_2021, even if saved preference was SPEC_2025.
        ThemeManager.saveColorSpec(context, ColorSpec.SpecVersion.SPEC_2025)
        styleItem.performScrollTo().performClick()
        compose.onNodeWithText(PaletteStyle.Rainbow.name).performScrollTo().performClick()
        compose.waitForIdle()
        assertEquals(PaletteStyle.Rainbow, ThemeConfig.paletteStyle)
        assertEquals(ColorSpec.SpecVersion.SPEC_2025, ThemeConfig.colorSpec)
        compose.onNodeWithText(ColorSpec.SpecVersion.SPEC_2021.name).performScrollTo().assertIsDisplayed()
        specItem.performScrollTo().assertIsNotEnabled()

        // Returning to Vibrant re-enables spec selection and restores SPEC_2025.
        styleItem.performScrollTo().performClick()
        compose.onNodeWithText(PaletteStyle.Vibrant.name).performScrollTo().performClick()
        compose.waitForIdle()
        assertEquals(PaletteStyle.Vibrant, ThemeConfig.paletteStyle)
        compose.onNodeWithText(ColorSpec.SpecVersion.SPEC_2025.name).performScrollTo().assertIsDisplayed()
        specItem.performScrollTo().assertIsEnabled()
    }

    private fun schemeSignature(scheme: ColorScheme): List<Color> = listOf(
        scheme.primary,
        scheme.secondary,
        scheme.tertiary,
        scheme.primaryContainer,
        scheme.secondaryContainer,
        scheme.tertiaryContainer,
        scheme.surface,
        scheme.surfaceContainer,
    )
}
