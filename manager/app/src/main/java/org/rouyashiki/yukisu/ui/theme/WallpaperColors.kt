package org.rouyashiki.yukisu.ui.theme

import android.app.WallpaperColors
import android.content.Context
import android.graphics.BitmapFactory
import android.net.Uri
import android.util.Log
import androidx.compose.material3.ColorScheme
import com.materialkolor.dynamiccolor.ColorSpec

private const val MAX_SAMPLE_EDGE = 128

internal fun extractWallpaperSeed(context: Context, uri: Uri): Int? {
    val options = BitmapFactory.Options().apply { inJustDecodeBounds = true }
    fun decode() = context.contentResolver.openInputStream(uri)?.use {
        BitmapFactory.decodeStream(it, null, options)
    }

    return try {
        decode()
        if (options.outWidth <= 0 || options.outHeight <= 0) return null
        val longestEdge = maxOf(options.outWidth, options.outHeight)
        options.inJustDecodeBounds = false
        options.inSampleSize = 1
        while (longestEdge > MAX_SAMPLE_EDGE.toLong() * options.inSampleSize) {
            options.inSampleSize *= 2
        }
        val bitmap = decode() ?: return null
        try {
            WallpaperColors.fromBitmap(bitmap).primaryColor.toArgb()
        } finally {
            bitmap.recycle()
        }
    } catch (e: Exception) {
        Log.w("WallpaperColors", "Could not extract a seed from the custom background", e)
        null
    }
}

internal fun wallpaperColorScheme(
    seed: Int,
    dark: Boolean,
    contrast: Double,
    style: PaletteStyle = ThemeConfig.paletteStyle,
    spec: ColorSpec.SpecVersion = ThemeConfig.colorSpec,
): ColorScheme = dynamicPaletteColorScheme(seed, dark, contrast, style, spec)
