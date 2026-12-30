package org.rouyashiki.yukisu.ui.component

import androidx.compose.foundation.ScrollState
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ColumnScope
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Check
import androidx.compose.material3.DropdownMenuGroup
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.DropdownMenuPopup
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.ExposedDropdownMenu
import androidx.compose.material3.ExposedDropdownMenuBoxScope
import androidx.compose.material3.ExposedDropdownMenuDefaults
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.MenuAnchorPosition
import androidx.compose.material3.MenuDefaults
import androidx.compose.material3.MenuGroupShapes
import androidx.compose.material3.MenuItemColors
import androidx.compose.material3.MenuItemShapes
import androidx.compose.material3.SelectableDropdownMenuItem
import androidx.compose.material3.SelectableMenuItemColors
import androidx.compose.runtime.Composable
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.Shape
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.unit.DpOffset
import androidx.compose.ui.unit.dp
import androidx.compose.ui.window.PopupProperties

object YukiMenuDefaults {
    val OuterCornerRadius = 20.dp
    val InnerCornerRadius = 8.dp
    val ItemOuterCornerRadius = 16.dp
    val ItemGroupInnerCornerRadius = 6.dp
    val ItemInnerCornerRadius = 4.dp
    val ItemSelectedCornerRadius = 12.dp
    val GroupSpacing = MenuDefaults.GroupSpacing
    val PopupVerticalShadowPadding = 4.dp

    val standaloneGroupShape: Shape = RoundedCornerShape(OuterCornerRadius)

    val containerColor: Color
        @Composable get() = MenuDefaults.groupStandardContainerColor

    /**
     * Builds symmetric Material 3 Expressive shapes for segmented menu groups.
     *
     * Stock MenuDefaults mixes fixed ShapeTokens corners on leading/trailing groups with
     * theme-overridden ShapeKeyTokens on standalone/middle groups, which breaks inner-corner
     * symmetry under YukiSU's larger ExpressiveShapes scale.
     */
    @Composable
    fun groupShapes(index: Int, count: Int): MenuGroupShapes {
        val activeShape = when {
            count <= 1 -> standaloneGroupShape
            index == 0 -> RoundedCornerShape(
                topStart = OuterCornerRadius,
                topEnd = OuterCornerRadius,
                bottomStart = InnerCornerRadius,
                bottomEnd = InnerCornerRadius,
            )
            index == count - 1 -> RoundedCornerShape(
                topStart = InnerCornerRadius,
                topEnd = InnerCornerRadius,
                bottomStart = OuterCornerRadius,
                bottomEnd = OuterCornerRadius,
            )
            else -> RoundedCornerShape(InnerCornerRadius)
        }
        // Keep the group's rounded outer corners stable even after pointer hover exits.
        return MenuDefaults.groupShapes(
            shape = activeShape,
            inactiveShape = activeShape,
        )
    }

    /** Concentric item shapes aligned with the enclosing segmented menu group corners. */
    @Composable
    fun itemShapes(
        index: Int,
        count: Int,
        groupIndex: Int = 0,
        groupCount: Int = 1,
    ): MenuItemShapes {
        val topRadius = if (index == 0) {
            if (groupIndex == 0) ItemOuterCornerRadius else ItemGroupInnerCornerRadius
        } else {
            ItemInnerCornerRadius
        }
        val bottomRadius = if (index == count - 1) {
            if (groupIndex == groupCount - 1) ItemOuterCornerRadius else ItemGroupInnerCornerRadius
        } else {
            ItemInnerCornerRadius
        }
        return MenuDefaults.itemShapes(
            shape = RoundedCornerShape(
                topStart = topRadius,
                topEnd = topRadius,
                bottomStart = bottomRadius,
                bottomEnd = bottomRadius,
            ),
            selectedShape = RoundedCornerShape(ItemSelectedCornerRadius),
        )
    }

    @Composable
    fun destructiveItemColors(): MenuItemColors = MenuDefaults.itemColors(
        textColor = MaterialTheme.colorScheme.error,
        leadingIconColor = MaterialTheme.colorScheme.error,
        trailingIconColor = MaterialTheme.colorScheme.error,
    )
}

@Composable
fun YukiMenuIcon(
    imageVector: ImageVector,
    modifier: Modifier = Modifier,
    contentDescription: String? = null,
) {
    YukiIcon(
        imageVector = imageVector,
        contentDescription = contentDescription,
        modifier = modifier.size(MenuDefaults.LeadingIconSize),
    )
}

@DslMarker
annotation class YukiMenuDsl

@YukiMenuDsl
class YukiMenuScope internal constructor() {
    internal val groups = mutableListOf<YukiMenuGroupEntry>()

    fun group(
        modifier: Modifier = Modifier,
        content: YukiMenuGroupScope.() -> Unit,
    ) {
        val scope = YukiMenuGroupScope().apply(content)
        if (scope.items.isNotEmpty()) {
            groups += YukiMenuGroupEntry.Items(modifier = modifier, items = scope.items.toList())
        }
    }

    fun customGroup(
        modifier: Modifier = Modifier,
        content: @Composable ColumnScope.() -> Unit,
    ) {
        groups += YukiMenuGroupEntry.Custom(modifier = modifier, content = content)
    }
}

@YukiMenuDsl
class YukiMenuGroupScope internal constructor() {
    internal val items = mutableListOf<YukiMenuItemEntry>()

    fun item(
        text: @Composable () -> Unit,
        onClick: () -> Unit,
        modifier: Modifier = Modifier,
        leadingIcon: (@Composable () -> Unit)? = null,
        trailingContent: (@Composable () -> Unit)? = null,
        supportingText: (@Composable () -> Unit)? = null,
        enabled: Boolean = true,
        destructive: Boolean = false,
        colors: (@Composable () -> MenuItemColors)? = null,
    ) {
        items += YukiMenuItemEntry.Action(
            text = text,
            onClick = onClick,
            modifier = modifier,
            leadingIcon = leadingIcon,
            trailingContent = trailingContent,
            supportingText = supportingText,
            enabled = enabled,
            destructive = destructive,
            colors = colors,
        )
    }

    fun selectableItem(
        selected: Boolean,
        text: @Composable () -> Unit,
        onClick: () -> Unit,
        modifier: Modifier = Modifier,
        leadingIcon: (@Composable () -> Unit)? = null,
        selectedLeadingIcon: (@Composable () -> Unit)? = {
            YukiMenuIcon(Icons.Filled.Check)
        },
        trailingContent: (@Composable () -> Unit)? = null,
        supportingText: (@Composable () -> Unit)? = null,
        enabled: Boolean = true,
        colors: (@Composable () -> SelectableMenuItemColors)? = null,
    ) {
        items += YukiMenuItemEntry.Selectable(
            selected = selected,
            text = text,
            onClick = onClick,
            modifier = modifier,
            leadingIcon = leadingIcon,
            selectedLeadingIcon = selectedLeadingIcon,
            trailingContent = trailingContent,
            supportingText = supportingText,
            enabled = enabled,
            colors = colors,
        )
    }
}

internal sealed interface YukiMenuGroupEntry {
    val modifier: Modifier

    data class Items(
        override val modifier: Modifier,
        val items: List<YukiMenuItemEntry>,
    ) : YukiMenuGroupEntry

    data class Custom(
        override val modifier: Modifier,
        val content: @Composable ColumnScope.() -> Unit,
    ) : YukiMenuGroupEntry
}

internal sealed interface YukiMenuItemEntry {
    data class Action(
        val text: @Composable () -> Unit,
        val onClick: () -> Unit,
        val modifier: Modifier,
        val leadingIcon: (@Composable () -> Unit)?,
        val trailingContent: (@Composable () -> Unit)?,
        val supportingText: (@Composable () -> Unit)?,
        val enabled: Boolean,
        val destructive: Boolean,
        val colors: (@Composable () -> MenuItemColors)?,
    ) : YukiMenuItemEntry

    data class Selectable(
        val selected: Boolean,
        val text: @Composable () -> Unit,
        val onClick: () -> Unit,
        val modifier: Modifier,
        val leadingIcon: (@Composable () -> Unit)?,
        val selectedLeadingIcon: (@Composable () -> Unit)?,
        val trailingContent: (@Composable () -> Unit)?,
        val supportingText: (@Composable () -> Unit)?,
        val enabled: Boolean,
        val colors: (@Composable () -> SelectableMenuItemColors)?,
    ) : YukiMenuItemEntry
}

@Composable
fun YukiDropdownMenu(
    expanded: Boolean,
    onDismissRequest: () -> Unit,
    modifier: Modifier = Modifier,
    anchorPosition: MenuAnchorPosition = MenuAnchorPosition.Below,
    offset: DpOffset = DpOffset.Zero,
    scrollState: ScrollState = rememberScrollState(),
    properties: PopupProperties = MenuDefaults.DefaultMenuProperties,
    content: YukiMenuScope.() -> Unit,
) {
    DropdownMenuPopup(
        expanded = expanded,
        onDismissRequest = onDismissRequest,
        modifier = modifier.clickHapticFeedback(),
        popupPositionProvider = MenuDefaults.rememberDropdownMenuPopupPositionProvider(
            dropdownMenuAnchorPosition = anchorPosition,
            offset = offset,
        ),
        properties = properties,
    ) {
        val groups = YukiMenuScope().apply(content).groups
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .verticalScroll(scrollState)
                .padding(vertical = YukiMenuDefaults.PopupVerticalShadowPadding),
        ) {
            val groupCount = groups.size
            groups.forEachIndexed { groupIndex, group ->
                DropdownMenuGroup(
                    shapes = YukiMenuDefaults.groupShapes(groupIndex, groupCount),
                    modifier = group.modifier.fillMaxWidth(),
                    containerColor = YukiMenuDefaults.containerColor,
                ) {
                    when (group) {
                        is YukiMenuGroupEntry.Items -> {
                            val itemCount = group.items.size
                            group.items.forEachIndexed { itemIndex, entry ->
                                val itemShapes = YukiMenuDefaults.itemShapes(
                                    index = itemIndex,
                                    count = itemCount,
                                    groupIndex = groupIndex,
                                    groupCount = groupCount,
                                )
                                when (entry) {
                                    is YukiMenuItemEntry.Action -> {
                                        DropdownMenuItem(
                                            onClick = entry.onClick,
                                            text = entry.text,
                                            shape = itemShapes.shape,
                                            modifier = entry.modifier,
                                            leadingIcon = entry.leadingIcon,
                                            trailingContent = entry.trailingContent,
                                            supportingText = entry.supportingText,
                                            enabled = entry.enabled,
                                            colors = entry.colors?.invoke() ?: if (entry.destructive) {
                                                YukiMenuDefaults.destructiveItemColors()
                                            } else {
                                                MenuDefaults.itemColors()
                                            },
                                        )
                                    }

                                    is YukiMenuItemEntry.Selectable -> {
                                        SelectableDropdownMenuItem(
                                            selected = entry.selected,
                                            onClick = entry.onClick,
                                            text = entry.text,
                                            shapes = itemShapes,
                                            modifier = entry.modifier,
                                            leadingIcon = entry.leadingIcon,
                                            selectedLeadingIcon = entry.selectedLeadingIcon,
                                            trailingContent = entry.trailingContent,
                                            supportingText = entry.supportingText,
                                            enabled = entry.enabled,
                                            colors = entry.colors?.invoke() ?: MenuDefaults.selectableItemColors(),
                                        )
                                    }
                                }
                            }
                        }

                        is YukiMenuGroupEntry.Custom -> group.content(this)
                    }
                }
                if (groupIndex != groupCount - 1) {
                    Spacer(Modifier.height(YukiMenuDefaults.GroupSpacing))
                }
            }
        }
    }
}

@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun ExposedDropdownMenuBoxScope.YukiExposedDropdownMenu(
    expanded: Boolean,
    onDismissRequest: () -> Unit,
    modifier: Modifier = Modifier,
    scrollState: ScrollState = rememberScrollState(),
    matchAnchorWidth: Boolean = true,
    content: @Composable ColumnScope.() -> Unit,
) {
    ExposedDropdownMenu(
        expanded = expanded,
        onDismissRequest = onDismissRequest,
        modifier = modifier.clickHapticFeedback(),
        scrollState = scrollState,
        matchAnchorWidth = matchAnchorWidth,
        shape = YukiMenuDefaults.standaloneGroupShape,
        containerColor = YukiMenuDefaults.containerColor,
        content = content,
    )
}

@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun YukiExposedSelectableMenuItem(
    selected: Boolean,
    index: Int,
    count: Int,
    text: @Composable () -> Unit,
    onClick: () -> Unit,
    modifier: Modifier = Modifier,
    leadingIcon: (@Composable () -> Unit)? = null,
    selectedLeadingIcon: (@Composable () -> Unit)? = {
        YukiMenuIcon(Icons.Filled.Check)
    },
    trailingContent: (@Composable () -> Unit)? = null,
    supportingText: (@Composable () -> Unit)? = null,
    enabled: Boolean = true,
    contentPadding: PaddingValues = ExposedDropdownMenuDefaults.ItemContentPadding,
) {
    SelectableDropdownMenuItem(
        selected = selected,
        onClick = onClick,
        text = text,
        shapes = YukiMenuDefaults.itemShapes(index = index, count = count),
        modifier = modifier,
        leadingIcon = leadingIcon,
        selectedLeadingIcon = selectedLeadingIcon,
        trailingContent = trailingContent,
        supportingText = supportingText,
        enabled = enabled,
        contentPadding = contentPadding,
    )
}
