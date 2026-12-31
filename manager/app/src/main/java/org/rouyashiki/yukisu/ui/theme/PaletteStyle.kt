package org.rouyashiki.yukisu.ui.theme

import android.app.UiModeManager
import android.content.Context
import android.os.Build
import androidx.compose.material3.ColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.produceState
import androidx.compose.runtime.remember
import androidx.compose.ui.graphics.Color
import com.materialkolor.dynamiccolor.ColorSpec
import com.materialkolor.dynamiccolor.DynamicScheme
import com.materialkolor.hct.Hct
import com.materialkolor.scheme.SchemeCmf
import com.materialkolor.scheme.SchemeContent
import com.materialkolor.scheme.SchemeExpressive
import com.materialkolor.scheme.SchemeFidelity
import com.materialkolor.scheme.SchemeFruitSalad
import com.materialkolor.scheme.SchemeMonochrome
import com.materialkolor.scheme.SchemeNeutral
import com.materialkolor.scheme.SchemeRainbow
import com.materialkolor.scheme.SchemeTonalSpot
import com.materialkolor.scheme.SchemeVibrant

enum class PaletteStyle {
    TonalSpot,
    Neutral,
    Vibrant,
    Expressive,
    Rainbow,
    FruitSalad,
    Monochrome,
    Fidelity,
    Content,
    Cmf;

    companion object {
        fun fromName(name: String?): PaletteStyle =
            entries.firstOrNull { it.name == name } ?: TonalSpot
    }
}

val PaletteStyle.supportsSpec2025: Boolean
    get() = this == PaletteStyle.TonalSpot ||
        this == PaletteStyle.Neutral ||
        this == PaletteStyle.Vibrant ||
        this == PaletteStyle.Expressive

fun ColorSpec.SpecVersion.effectiveFor(style: PaletteStyle): ColorSpec.SpecVersion =
    when {
        style == PaletteStyle.Cmf -> ColorSpec.SpecVersion.SPEC_2026
        this == ColorSpec.SpecVersion.SPEC_2026 -> ColorSpec.SpecVersion.SPEC_2021
        this == ColorSpec.SpecVersion.SPEC_2025 && !style.supportsSpec2025 -> ColorSpec.SpecVersion.SPEC_2021
        else -> this
    }

fun availableColorSpecsFor(style: PaletteStyle): List<ColorSpec.SpecVersion> = when {
    style == PaletteStyle.Cmf -> listOf(ColorSpec.SpecVersion.SPEC_2026)
    style.supportsSpec2025 -> listOf(ColorSpec.SpecVersion.SPEC_2021, ColorSpec.SpecVersion.SPEC_2025)
    else -> listOf(ColorSpec.SpecVersion.SPEC_2021)
}

fun parseColorSpec(name: String?): ColorSpec.SpecVersion =
    ColorSpec.SpecVersion.entries.firstOrNull { it.name == name } ?: ColorSpec.SpecVersion.SPEC_2025

internal fun resolveSystemDynamicSeed(context: Context): Int =
    context.getColor(android.R.color.system_accent1_500)

internal fun createDynamicScheme(
    seed: Int,
    dark: Boolean,
    contrast: Double = 0.0,
    style: PaletteStyle = PaletteStyle.TonalSpot,
    spec: ColorSpec.SpecVersion = ColorSpec.SpecVersion.SPEC_2025,
): DynamicScheme {
    val source = listOf(Hct.fromInt(seed))
    val effectiveSpec = spec.effectiveFor(style)
    return when (style) {
        PaletteStyle.Neutral -> SchemeNeutral(source, dark, contrast, effectiveSpec)
        PaletteStyle.TonalSpot -> SchemeTonalSpot(source, dark, contrast, effectiveSpec)
        PaletteStyle.Vibrant -> SchemeVibrant(source, dark, contrast, effectiveSpec)
        PaletteStyle.Expressive -> SchemeExpressive(source, dark, contrast, effectiveSpec)
        PaletteStyle.Rainbow -> SchemeRainbow(source, dark, contrast, effectiveSpec)
        PaletteStyle.FruitSalad -> SchemeFruitSalad(source, dark, contrast, effectiveSpec)
        PaletteStyle.Monochrome -> SchemeMonochrome(source, dark, contrast, effectiveSpec)
        PaletteStyle.Fidelity -> SchemeFidelity(source, dark, contrast, effectiveSpec)
        PaletteStyle.Content -> SchemeContent(source, dark, contrast, effectiveSpec)
        PaletteStyle.Cmf -> SchemeCmf(source, dark, contrast, effectiveSpec)
    }
}

internal fun dynamicPaletteColorScheme(
    seed: Int,
    dark: Boolean,
    contrast: Double = 0.0,
    style: PaletteStyle = PaletteStyle.TonalSpot,
    spec: ColorSpec.SpecVersion = ColorSpec.SpecVersion.SPEC_2025,
): ColorScheme {
    val scheme = createDynamicScheme(seed, dark, contrast, style, spec)
    return ColorScheme(
        primary = Color(scheme.primary),
        onPrimary = Color(scheme.onPrimary),
        primaryContainer = Color(scheme.primaryContainer),
        onPrimaryContainer = Color(scheme.onPrimaryContainer),
        inversePrimary = Color(scheme.inversePrimary),
        secondary = Color(scheme.secondary),
        onSecondary = Color(scheme.onSecondary),
        secondaryContainer = Color(scheme.secondaryContainer),
        onSecondaryContainer = Color(scheme.onSecondaryContainer),
        tertiary = Color(scheme.tertiary),
        onTertiary = Color(scheme.onTertiary),
        tertiaryContainer = Color(scheme.tertiaryContainer),
        onTertiaryContainer = Color(scheme.onTertiaryContainer),
        background = Color(scheme.background),
        onBackground = Color(scheme.onBackground),
        surface = Color(scheme.surface),
        onSurface = Color(scheme.onSurface),
        surfaceVariant = Color(scheme.surfaceVariant),
        onSurfaceVariant = Color(scheme.onSurfaceVariant),
        surfaceTint = Color(scheme.surfaceTint),
        inverseSurface = Color(scheme.inverseSurface),
        inverseOnSurface = Color(scheme.inverseOnSurface),
        error = Color(scheme.error),
        onError = Color(scheme.onError),
        errorContainer = Color(scheme.errorContainer),
        onErrorContainer = Color(scheme.onErrorContainer),
        outline = Color(scheme.outline),
        outlineVariant = Color(scheme.outlineVariant),
        scrim = Color(scheme.scrim),
        surfaceBright = Color(scheme.surfaceBright),
        surfaceDim = Color(scheme.surfaceDim),
        surfaceContainer = Color(scheme.surfaceContainer),
        surfaceContainerHigh = Color(scheme.surfaceContainerHigh),
        surfaceContainerHighest = Color(scheme.surfaceContainerHighest),
        surfaceContainerLow = Color(scheme.surfaceContainerLow),
        surfaceContainerLowest = Color(scheme.surfaceContainerLowest),
        primaryFixed = Color(scheme.primaryFixed),
        primaryFixedDim = Color(scheme.primaryFixedDim),
        onPrimaryFixed = Color(scheme.onPrimaryFixed),
        onPrimaryFixedVariant = Color(scheme.onPrimaryFixedVariant),
        secondaryFixed = Color(scheme.secondaryFixed),
        secondaryFixedDim = Color(scheme.secondaryFixedDim),
        onSecondaryFixed = Color(scheme.onSecondaryFixed),
        onSecondaryFixedVariant = Color(scheme.onSecondaryFixedVariant),
        tertiaryFixed = Color(scheme.tertiaryFixed),
        tertiaryFixedDim = Color(scheme.tertiaryFixedDim),
        onTertiaryFixed = Color(scheme.onTertiaryFixed),
        onTertiaryFixedVariant = Color(scheme.onTertiaryFixedVariant),
    )
}

@Composable
internal fun rememberSystemContrast(context: Context): Double {
    if (Build.VERSION.SDK_INT < 34) return 0.0
    val manager = remember(context) { context.getSystemService(UiModeManager::class.java) } ?: return 0.0
    val level by produceState(manager.contrast, manager) {
        val listener = UiModeManager.ContrastChangeListener { value = it }
        manager.addContrastChangeListener(context.mainExecutor, listener)
        value = manager.contrast
        awaitDispose { manager.removeContrastChangeListener(listener) }
    }
    return level.toDouble()
}

@Composable
internal fun rememberDynamicPaletteColorScheme(
    context: Context,
    seed: Int,
    dark: Boolean,
    style: PaletteStyle,
    spec: ColorSpec.SpecVersion,
): ColorScheme {
    val contrast = rememberSystemContrast(context)
    return remember(seed, dark, contrast, style, spec) {
        dynamicPaletteColorScheme(seed, dark, contrast, style, spec)
    }
}
