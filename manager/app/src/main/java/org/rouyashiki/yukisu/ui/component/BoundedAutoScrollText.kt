package org.rouyashiki.yukisu.ui.component

import androidx.compose.animation.core.FastOutLinearInEasing
import androidx.compose.animation.core.LinearEasing
import androidx.compose.animation.core.LinearOutSlowInEasing
import androidx.compose.animation.core.animate
import androidx.compose.animation.core.tween
import androidx.compose.foundation.ScrollState
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.interaction.collectIsDraggedAsState
import androidx.compose.foundation.rememberScrollState
import androidx.compose.material3.LocalTextStyle
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.runtime.snapshotFlow
import androidx.compose.ui.Modifier
import androidx.compose.ui.MotionDurationScale
import androidx.compose.ui.draw.drawWithContent
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.BlendMode
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.CompositingStrategy
import androidx.compose.ui.graphics.drawscope.ContentDrawScope
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.LayoutDirection
import androidx.compose.ui.unit.dp
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.compose.LocalLifecycleOwner
import androidx.lifecycle.repeatOnLifecycle
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.flow.collectLatest
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.isActive
import kotlinx.coroutines.withTimeoutOrNull
import org.rouyashiki.yukisu.ui.motion.LocalYukiMotion
import kotlin.math.min
import kotlin.math.roundToInt

private const val DefaultStartDelayMillis = 1_500L
private const val DefaultEndDelayMillis = 1_800L
private const val DefaultUserResumeDelayMillis = 2_500L
private const val DefaultFadeOutMillis = 150
private const val DefaultFadeInMillis = 200
private val DefaultAutoScrollVelocity = 24.dp
private val DefaultEdgeFadeWidth = 12.dp

/**
 * Single-line horizontally scrollable text that, when overflowing, scrolls smoothly from
 * start-aligned to end-aligned, pauses at the end, then resets cleanly back to the start.
 * Manual horizontal dragging remains available and pauses auto-scrolling until a cooldown elapses.
 */
@Composable
fun BoundedAutoScrollText(
    text: String,
    modifier: Modifier = Modifier,
    color: Color = Color.Unspecified,
    style: TextStyle = LocalTextStyle.current,
    scrollState: ScrollState = rememberScrollState(),
    velocity: Dp = DefaultAutoScrollVelocity,
    startDelayMillis: Long = DefaultStartDelayMillis,
    endDelayMillis: Long = DefaultEndDelayMillis,
    userResumeDelayMillis: Long = DefaultUserResumeDelayMillis,
    fadeOutMillis: Int = DefaultFadeOutMillis,
    fadeInMillis: Int = DefaultFadeInMillis,
    edgeFadeWidth: Dp = DefaultEdgeFadeWidth,
    autoScrollEnabled: Boolean = LocalYukiMotion.current.enabled,
) {
    val lifecycleOwner = LocalLifecycleOwner.current
    val velocityPxPerSec = with(LocalDensity.current) { velocity.toPx() }
    val isDraggedState = scrollState.interactionSource.collectIsDraggedAsState()
    var contentAlpha by remember { mutableFloatStateOf(1f) }

    LaunchedEffect(
        text,
        scrollState,
        isDraggedState,
        autoScrollEnabled,
        lifecycleOwner,
        velocityPxPerSec,
        startDelayMillis,
        endDelayMillis,
        userResumeDelayMillis,
        fadeOutMillis,
        fadeInMillis,
    ) {
        contentAlpha = 1f
        scrollState.scrollTo(0)
        if (!autoScrollEnabled || velocityPxPerSec <= 0f) return@LaunchedEffect
        if ((coroutineContext[MotionDurationScale]?.scaleFactor ?: 1f) <= 0f) return@LaunchedEffect

        lifecycleOwner.lifecycle.repeatOnLifecycle(Lifecycle.State.RESUMED) {
            var hasUserInteracted = false
            try {
                snapshotFlow { isDraggedState.value }.collectLatest { dragged ->
                    if (dragged) {
                        hasUserInteracted = true
                        contentAlpha = 1f
                        return@collectLatest
                    }

                    if (hasUserInteracted) {
                        waitForUserScrollCooldown(scrollState, userResumeDelayMillis)
                    }

                    var needsStartDelay = !hasUserInteracted
                    while (isActive) {
                        awaitOverflow(scrollState)

                        if (needsStartDelay && scrollState.value == 0) {
                            if (awaitDelayInterruptedByScroll(scrollState, startDelayMillis)) {
                                hasUserInteracted = true
                                waitForUserScrollCooldown(scrollState, userResumeDelayMillis)
                                needsStartDelay = false
                                continue
                            }
                        }
                        needsStartDelay = false

                        val targetMax = scrollState.maxValue
                        if (targetMax !in 1 until Int.MAX_VALUE) continue

                        val scrolledToEnd = scrollState.value < targetMax
                        if (scrolledToEnd) {
                            val distancePx = (targetMax - scrollState.value).toFloat()
                            val durationMillis = ((distancePx / velocityPxPerSec) * 1_000f)
                                .roundToInt()
                                .coerceAtLeast(1)
                            val interrupted = animateScrollInterruptible(
                                scrollState = scrollState,
                                target = targetMax,
                                durationMillis = durationMillis,
                            )
                            if (interrupted) {
                                hasUserInteracted = true
                                waitForUserScrollCooldown(scrollState, userResumeDelayMillis)
                                continue
                            }
                        }

                        if (scrollState.maxValue !in 1 until Int.MAX_VALUE) continue

                        if (scrolledToEnd) {
                            if (awaitDelayInterruptedByScroll(scrollState, endDelayMillis)) {
                                hasUserInteracted = true
                                waitForUserScrollCooldown(scrollState, userResumeDelayMillis)
                                continue
                            }
                        }

                        if (scrollState.maxValue !in 1 until Int.MAX_VALUE) continue

                        val resetInterrupted = try {
                            if (fadeOutMillis > 0) {
                                animate(
                                    initialValue = contentAlpha,
                                    targetValue = 0f,
                                    animationSpec = tween(
                                        durationMillis = fadeOutMillis,
                                        easing = FastOutLinearInEasing,
                                    ),
                                ) { value, _ ->
                                    contentAlpha = value
                                }
                            }
                            val scrollInterrupted = if (scrollState.isScrollInProgress) {
                                true
                            } else {
                                scrollToInterruptible(scrollState, 0)
                            }
                            if (!scrollInterrupted && fadeInMillis > 0) {
                                animate(
                                    initialValue = contentAlpha,
                                    targetValue = 1f,
                                    animationSpec = tween(
                                        durationMillis = fadeInMillis,
                                        easing = LinearOutSlowInEasing,
                                    ),
                                ) { value, _ ->
                                    contentAlpha = value
                                }
                            }
                            scrollInterrupted
                        } finally {
                            contentAlpha = 1f
                        }

                        if (resetInterrupted) {
                            hasUserInteracted = true
                            waitForUserScrollCooldown(scrollState, userResumeDelayMillis)
                            continue
                        }

                        hasUserInteracted = false
                        needsStartDelay = true
                    }
                }
            } finally {
                contentAlpha = 1f
            }
        }
    }

    Text(
        text = text,
        modifier = modifier
            .graphicsLayer {
                alpha = contentAlpha
                compositingStrategy = if (
                    edgeFadeWidth > 0.dp &&
                    scrollState.maxValue in 1 until Int.MAX_VALUE
                ) {
                    CompositingStrategy.Offscreen
                } else {
                    CompositingStrategy.Auto
                }
            }
            .drawWithContent {
                drawContent()
                drawHorizontalEdgeFades(
                    scrollState = scrollState,
                    edgeFadePx = edgeFadeWidth.toPx(),
                    layoutDirection = layoutDirection,
                )
            }
            .horizontalScroll(scrollState),
        color = color,
        style = style,
        maxLines = 1,
        softWrap = false,
        overflow = TextOverflow.Clip,
    )
}

private suspend fun awaitOverflow(scrollState: ScrollState): Int =
    snapshotFlow { scrollState.maxValue }.first { it in 1 until Int.MAX_VALUE }

private suspend fun awaitDelayInterruptedByScroll(
    scrollState: ScrollState,
    delayMillis: Long,
): Boolean {
    if (delayMillis <= 0L) return false
    val expectedScroll = scrollState.value
    return withTimeoutOrNull(delayMillis) {
        snapshotFlow {
            scrollState.isScrollInProgress || scrollState.value != expectedScroll
        }.first { it }
        true
    } == true
}

private suspend fun waitForUserScrollCooldown(
    scrollState: ScrollState,
    cooldownMillis: Long,
) {
    while (true) {
        snapshotFlow { scrollState.isScrollInProgress }.first { !it }
        if (!awaitDelayInterruptedByScroll(scrollState, cooldownMillis)) {
            return
        }
    }
}

private suspend fun animateScrollInterruptible(
    scrollState: ScrollState,
    target: Int,
    durationMillis: Int,
): Boolean = try {
    scrollState.animateScrollTo(
        value = target,
        animationSpec = tween(durationMillis = durationMillis, easing = LinearEasing),
    )
    false
} catch (_: CancellationException) {
    // User input cancels MutatorMutex without cancelling this coroutine; rethrow real cancellation.
    currentCoroutineContext().ensureActive()
    true
}

private suspend fun scrollToInterruptible(
    scrollState: ScrollState,
    target: Int,
): Boolean = try {
    scrollState.scrollTo(target)
    false
} catch (_: CancellationException) {
    currentCoroutineContext().ensureActive()
    true
}

private fun ContentDrawScope.drawHorizontalEdgeFades(
    scrollState: ScrollState,
    edgeFadePx: Float,
    layoutDirection: LayoutDirection,
) {
    val maxScroll = scrollState.maxValue
    if (edgeFadePx <= 0f || maxScroll !in 1 until Int.MAX_VALUE || size.width <= 0f) return

    val fadeWidth = min(edgeFadePx, size.width / 4f)
    if (fadeWidth <= 0f) return

    val isRtl = layoutDirection == LayoutDirection.Rtl
    val hasStartHidden = scrollState.value > 0
    val hasEndHidden = scrollState.value < maxScroll
    val fadeLeft = if (isRtl) hasEndHidden else hasStartHidden
    val fadeRight = if (isRtl) hasStartHidden else hasEndHidden

    if (fadeLeft) {
        drawRect(
            brush = Brush.horizontalGradient(
                colors = listOf(Color.Transparent, Color.Black),
                startX = 0f,
                endX = fadeWidth,
            ),
            topLeft = Offset.Zero,
            size = Size(fadeWidth, size.height),
            blendMode = BlendMode.DstIn,
        )
    }
    if (fadeRight) {
        val rightStart = size.width - fadeWidth
        drawRect(
            brush = Brush.horizontalGradient(
                colors = listOf(Color.Black, Color.Transparent),
                startX = rightStart,
                endX = size.width,
            ),
            topLeft = Offset(rightStart, 0f),
            size = Size(fadeWidth, size.height),
            blendMode = BlendMode.DstIn,
        )
    }
}
