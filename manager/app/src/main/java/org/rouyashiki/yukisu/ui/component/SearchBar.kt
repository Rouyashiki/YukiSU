package org.rouyashiki.yukisu.ui.component

import androidx.activity.compose.BackHandler
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.core.FiniteAnimationSpec
import androidx.compose.animation.core.VisibilityThreshold
import androidx.compose.animation.core.snap
import androidx.compose.animation.core.spring
import androidx.compose.animation.expandVertically
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.shrinkVertically
import androidx.compose.foundation.background
import androidx.compose.foundation.focusGroup
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.WindowInsetsSides
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.only
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.safeDrawing
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.windowInsetsPadding
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.text.BasicTextField
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.text.input.TextFieldLineLimits
import androidx.compose.foundation.text.input.rememberTextFieldState
import androidx.compose.foundation.text.input.setTextAndPlaceCursorAtEnd
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.outlined.ArrowBack
import androidx.compose.material.icons.filled.Close
import androidx.compose.material.icons.filled.Search
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.FilledTonalIconToggleButton
import androidx.compose.material3.IconButton
import androidx.compose.material3.IconButtonDefaults
import androidx.compose.material3.LocalContentColor
import androidx.compose.material3.LocalTextStyle
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.SearchBarDefaults
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TopAppBarScrollBehavior
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.runtime.snapshotFlow
import androidx.compose.runtime.withFrameNanos
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.focus.FocusRequester
import androidx.compose.ui.focus.focusProperties
import androidx.compose.ui.focus.focusRequester
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.SolidColor
import androidx.compose.ui.input.key.onPreviewKeyEvent
import androidx.compose.ui.platform.LocalFocusManager
import androidx.compose.ui.platform.LocalSoftwareKeyboardController
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.clearAndSetSemantics
import androidx.compose.ui.text.input.ImeAction
import androidx.compose.ui.tooling.preview.Preview
import androidx.compose.ui.unit.IntSize
import androidx.compose.ui.unit.dp
import org.rouyashiki.yukisu.R
import org.rouyashiki.yukisu.ui.motion.LocalYukiMotion
import org.rouyashiki.yukisu.ui.motion.MotionPreset
import org.rouyashiki.yukisu.ui.motion.YukiMotion
import org.rouyashiki.yukisu.ui.theme.CardConfig
import org.rouyashiki.yukisu.ui.theme.CardStyleProvider
import org.rouyashiki.yukisu.ui.theme.CardStyleProvider.getTopAppBarColors

private val SearchPillMinHeight = 52.dp

private fun searchExpandSpec(motion: YukiMotion): FiniteAnimationSpec<IntSize> = when (motion.preset) {
    MotionPreset.Off -> snap()
    MotionPreset.Soft -> spring(
        dampingRatio = 0.94f,
        stiffness = 650f,
        visibilityThreshold = IntSize.VisibilityThreshold,
    )
    MotionPreset.QBouncy -> spring(
        dampingRatio = 0.84f,
        stiffness = 680f,
        visibilityThreshold = IntSize.VisibilityThreshold,
    )
}

private fun searchCollapseSpec(motion: YukiMotion): FiniteAnimationSpec<IntSize> = when (motion.preset) {
    MotionPreset.Off -> snap()
    MotionPreset.Soft -> spring(
        dampingRatio = 1f,
        stiffness = 1_000f,
        visibilityThreshold = IntSize.VisibilityThreshold,
    )
    MotionPreset.QBouncy -> spring(
        dampingRatio = 1f,
        stiffness = 1_050f,
        visibilityThreshold = IntSize.VisibilityThreshold,
    )
}

private fun searchFadeInSpec(motion: YukiMotion): FiniteAnimationSpec<Float> =
    if (motion.enabled) spring(dampingRatio = 1f, stiffness = 1_600f) else snap()

private fun searchFadeOutSpec(motion: YukiMotion): FiniteAnimationSpec<Float> =
    if (motion.enabled) spring(dampingRatio = 1f, stiffness = 3_800f) else snap()

@Composable
fun YukiSearchToggleButton(
    checked: Boolean,
    onCheckedChange: (Boolean) -> Unit,
    modifier: Modifier = Modifier,
    enabled: Boolean = true,
    searchContentDescription: String = stringResource(R.string.ui_search),
    closeContentDescription: String = stringResource(R.string.ui_close_search),
) {
    FilledTonalIconToggleButton(
        checked = checked,
        onCheckedChange = onCheckedChange,
        modifier = modifier,
        enabled = enabled,
        shape = CircleShape,
        colors = IconButtonDefaults.filledTonalIconToggleButtonColors(
            containerColor = Color.Transparent,
            contentColor = LocalContentColor.current,
            checkedContainerColor = MaterialTheme.colorScheme.secondaryContainer,
            checkedContentColor = MaterialTheme.colorScheme.onSecondaryContainer,
        ),
    ) {
        YukiIcon(
            imageVector = Icons.Filled.Search,
            contentDescription = if (checked) closeContentDescription else searchContentDescription,
        )
    }
}

@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun YukiExpandableSearchBar(
    visible: Boolean,
    value: String,
    onValueChange: (String) -> Unit,
    onClearClick: () -> Unit,
    modifier: Modifier = Modifier,
    placeholder: @Composable (() -> Unit)? = null,
    onConfirm: (() -> Unit)? = null,
    containerColor: Color = Color.Unspecified,
    clearContentDescription: String = stringResource(R.string.log_viewer_clear_search),
    requestFocusOnExpand: Boolean = true,
    fieldModifier: Modifier = Modifier,
) {
    val motion = LocalYukiMotion.current
    val keyboardController = LocalSoftwareKeyboardController.current
    val focusManager = LocalFocusManager.current
    val focusRequester = remember { FocusRequester() }
    val visibilityHistory = remember { booleanArrayOf(visible) }
    val focusGeneration = remember { intArrayOf(0) }
    val currentFocusGeneration = remember(visible, requestFocusOnExpand) {
        val wasVisible = visibilityHistory[0]
        visibilityHistory[0] = visible
        if (visible && !wasVisible && requestFocusOnExpand) {
            focusGeneration[0] += 1
        }
        focusGeneration[0]
    }

    LaunchedEffect(visible) {
        if (!visible) {
            focusManager.clearFocus()
            keyboardController?.hide()
        }
    }

    val colorScheme = MaterialTheme.colorScheme
    val barBackdropColor = if (containerColor != Color.Unspecified) {
        containerColor
    } else {
        CardStyleProvider.getBarColor(
            if (CardConfig.isCustomBackgroundEnabled) {
                colorScheme.surfaceContainerLow
            } else {
                colorScheme.background
            }
        )
    }
    val pillColor = if (CardConfig.isCustomBackgroundEnabled) {
        colorScheme.surfaceContainerHigh.copy(alpha = CardConfig.cardAlpha)
    } else {
        colorScheme.surfaceContainerHigh
    }

    AnimatedVisibility(
        visible = visible,
        modifier = modifier.fillMaxWidth(),
        enter = expandVertically(
            animationSpec = searchExpandSpec(motion),
            expandFrom = Alignment.Bottom,
            clip = true,
        ) + fadeIn(animationSpec = searchFadeInSpec(motion)),
        exit = shrinkVertically(
            animationSpec = searchCollapseSpec(motion),
            shrinkTowards = Alignment.Bottom,
            clip = true,
        ) + fadeOut(animationSpec = searchFadeOutSpec(motion)),
    ) {
        LaunchedEffect(visible, currentFocusGeneration) {
            if (visible && currentFocusGeneration > 0) {
                withFrameNanos { }
                focusRequester.requestFocus()
                keyboardController?.show()
            }
        }

        Box(
            modifier = Modifier
                .fillMaxWidth()
                .background(barBackdropColor)
                .windowInsetsPadding(WindowInsets.safeDrawing.only(WindowInsetsSides.Horizontal))
                .padding(horizontal = 16.dp)
                .padding(top = 2.dp, bottom = 8.dp),
        ) {
            YukiSearchPillField(
                value = value,
                onValueChange = onValueChange,
                onClearClick = onClearClick,
                enabled = visible,
                pillColor = pillColor,
                focusRequester = focusRequester,
                placeholder = placeholder,
                onConfirm = onConfirm,
                clearContentDescription = clearContentDescription,
                fadeInSpec = searchFadeInSpec(motion),
                fadeOutSpec = searchFadeOutSpec(motion),
                modifier = fieldModifier,
            )
        }
    }
}

@OptIn(ExperimentalMaterial3Api::class)
@Composable
private fun YukiSearchPillField(
    value: String,
    onValueChange: (String) -> Unit,
    onClearClick: () -> Unit,
    enabled: Boolean,
    pillColor: Color,
    focusRequester: FocusRequester,
    placeholder: @Composable (() -> Unit)?,
    onConfirm: (() -> Unit)?,
    clearContentDescription: String,
    fadeInSpec: FiniteAnimationSpec<Float>,
    fadeOutSpec: FiniteAnimationSpec<Float>,
    modifier: Modifier = Modifier,
) {
    val keyboardController = LocalSoftwareKeyboardController.current
    val textFieldState = rememberTextFieldState(value)
    val currentOnValueChange by rememberUpdatedState(onValueChange)
    val currentEnabled by rememberUpdatedState(enabled)
    var lastDispatchedValue by remember { mutableStateOf(value) }
    var lastExternalValue by remember { mutableStateOf(value) }

    LaunchedEffect(textFieldState) {
        snapshotFlow { textFieldState.text.toString() }.collect { text ->
            if (currentEnabled && text != lastDispatchedValue) {
                lastDispatchedValue = text
                currentOnValueChange(text)
            }
        }
    }

    LaunchedEffect(value, lastDispatchedValue) {
        val externalChanged = value != lastExternalValue
        lastExternalValue = value
        val currentText = textFieldState.text.toString()
        if (externalChanged && value != lastDispatchedValue && currentText != value) {
            lastDispatchedValue = value
            textFieldState.setTextAndPlaceCursorAtEnd(value)
        } else if (currentText == lastDispatchedValue && currentText != value) {
            lastDispatchedValue = value
            textFieldState.setTextAndPlaceCursorAtEnd(value)
        }
    }

    val colorScheme = MaterialTheme.colorScheme
    val inputTextStyle = MaterialTheme.typography.bodyLarge.copy(color = colorScheme.onSurface)

    Surface(
        shape = SearchBarDefaults.inputFieldShape,
        color = pillColor,
        modifier = Modifier.fillMaxWidth(),
    ) {
        BasicTextField(
            state = textFieldState,
            modifier = modifier
                .fillMaxWidth()
                .heightIn(min = SearchPillMinHeight)
                .focusProperties {
                    onEnter = { if (!enabled) cancelFocusChange() }
                }
                .focusGroup()
                .onPreviewKeyEvent { !enabled }
                .then(if (enabled) Modifier else Modifier.clearAndSetSemantics {})
                .focusRequester(focusRequester),
            enabled = enabled,
            textStyle = inputTextStyle,
            cursorBrush = SolidColor(colorScheme.primary),
            lineLimits = TextFieldLineLimits.SingleLine,
            keyboardOptions = KeyboardOptions.Default.copy(
                imeAction = ImeAction.Search,
            ),
            onKeyboardAction = {
                keyboardController?.hide()
                if (enabled) onConfirm?.invoke()
            },
            decorator = { innerTextField ->
                val hasText = textFieldState.text.isNotEmpty()
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .heightIn(min = SearchPillMinHeight)
                        .padding(start = 16.dp, end = if (hasText) 4.dp else 16.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    YukiIcon(
                        imageVector = Icons.Filled.Search,
                        contentDescription = null,
                        tint = colorScheme.onSurfaceVariant,
                        modifier = Modifier.size(22.dp),
                    )
                    Spacer(modifier = Modifier.width(12.dp))
                    Box(
                        modifier = Modifier
                            .weight(1f)
                            .padding(vertical = 12.dp),
                        contentAlignment = Alignment.CenterStart,
                    ) {
                        if (!hasText) {
                            CompositionLocalProvider(
                                LocalContentColor provides colorScheme.onSurfaceVariant,
                                LocalTextStyle provides MaterialTheme.typography.bodyLarge,
                            ) {
                                if (placeholder != null) {
                                    placeholder()
                                } else {
                                    Text(stringResource(R.string.ui_search))
                                }
                            }
                        }
                        innerTextField()
                    }
                    AnimatedVisibility(
                        visible = hasText,
                        enter = fadeIn(animationSpec = fadeInSpec),
                        exit = fadeOut(animationSpec = fadeOutSpec),
                    ) {
                        IconButton(
                            enabled = enabled,
                            onClick = onClearClick,
                        ) {
                            YukiIcon(
                                imageVector = Icons.Filled.Close,
                                contentDescription = clearContentDescription,
                                tint = colorScheme.onSurfaceVariant,
                            )
                        }
                    }
                }
            },
        )
    }
}

@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun SearchAppBar(
    title: @Composable () -> Unit,
    searchText: String,
    onSearchTextChange: (String) -> Unit,
    onClearClick: () -> Unit,
    placeholder: @Composable (() -> Unit)? = null,
    onBackClick: (() -> Unit)? = null,
    onConfirm: (() -> Unit)? = null,
    dropdownContent: @Composable (() -> Unit)? = null,
    scrollBehavior: TopAppBarScrollBehavior? = null,
) {
    val keyboardController = LocalSoftwareKeyboardController.current
    val focusManager = LocalFocusManager.current
    var searchActive by rememberSaveable { mutableStateOf(searchText.isNotEmpty()) }

    val closeSearch = {
        focusManager.clearFocus()
        keyboardController?.hide()
        searchActive = false
        onClearClick()
    }

    BackHandler(enabled = searchActive) {
        closeSearch()
    }

    DisposableEffect(Unit) {
        onDispose {
            keyboardController?.hide()
        }
    }

    val colorScheme = MaterialTheme.colorScheme
    val cardColor = if (CardConfig.isCustomBackgroundEnabled) {
        colorScheme.surfaceContainerLow
    } else {
        colorScheme.background
    }

    Column(modifier = Modifier.fillMaxWidth()) {
        YukiLargeTopAppBar(
            title = title,
            navigationIcon = {
                if (onBackClick != null) {
                    IconButton(
                        onClick = onBackClick,
                        content = {
                            YukiIcon(
                                Icons.AutoMirrored.Outlined.ArrowBack,
                                stringResource(R.string.ui_back),
                            )
                        },
                    )
                }
            },
            actions = {
                YukiSearchToggleButton(
                    checked = searchActive,
                    onCheckedChange = { active ->
                        if (active) {
                            searchActive = true
                        } else {
                            closeSearch()
                        }
                    },
                )
                dropdownContent?.invoke()
            },
            windowInsets = WindowInsets.safeDrawing.only(
                WindowInsetsSides.Top + WindowInsetsSides.Horizontal
            ),
            scrollBehavior = scrollBehavior,
            colors = getTopAppBarColors(
                containerColor = cardColor,
                scrolledContainerColor = cardColor,
            ),
        )

        YukiExpandableSearchBar(
            visible = searchActive,
            value = searchText,
            onValueChange = onSearchTextChange,
            onClearClick = onClearClick,
            placeholder = placeholder,
            onConfirm = onConfirm,
            containerColor = CardStyleProvider.getBarColor(cardColor),
        )
    }
}

@OptIn(ExperimentalMaterial3Api::class)
@Preview
@Composable
private fun SearchAppBarPreview() {
    var searchText by remember { mutableStateOf("") }
    SearchAppBar(
        title = { Text("Search text") },
        searchText = searchText,
        onSearchTextChange = { searchText = it },
        onClearClick = { searchText = "" },
    )
}
