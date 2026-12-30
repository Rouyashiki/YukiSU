package org.rouyashiki.yukisu.ui.component

import android.app.Application
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.ExposedDropdownMenuAnchorType
import androidx.compose.material3.ExposedDropdownMenuBox
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.MenuGroupShapes
import androidx.compose.material3.Text
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.platform.LocalAccessibilityManager
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.test.assertIsNotSelected
import androidx.compose.ui.test.assertIsSelected
import androidx.compose.ui.test.getUnclippedBoundsInRoot
import androidx.compose.ui.test.hasText
import androidx.compose.ui.test.isSelectable
import androidx.compose.ui.test.junit4.v2.createComposeRule
import androidx.compose.ui.test.onNodeWithTag
import androidx.compose.ui.test.onNodeWithText
import androidx.compose.ui.test.performClick
import androidx.compose.ui.unit.Density
import androidx.compose.ui.unit.dp
import org.junit.Assert.assertEquals
import org.junit.Rule
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config
import org.robolectric.annotation.GraphicsMode
import org.rouyashiki.yukisu.ui.motion.LocalYukiMotion
import org.rouyashiki.yukisu.ui.motion.MotionPreset
import org.rouyashiki.yukisu.ui.motion.YukiMotion
import org.rouyashiki.yukisu.ui.theme.ExpressiveShapes
import org.rouyashiki.yukisu.ui.theme.ExpressiveTypography
import kotlin.math.abs
import kotlin.test.assertTrue

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [34], application = Application::class)
@GraphicsMode(GraphicsMode.Mode.LEGACY)
class YukiDropdownMenuTest {
    @get:Rule
    val compose = createComposeRule()

    private val density = Density(density = 1f)
    private val sampleSize = Size(width = 200f, height = 56f)

    @Test
    fun groupShapesKeepSymmetricInnerCornersUnderExpressiveShapes() {
        var standalone: MenuGroupShapes? = null
        var leading: MenuGroupShapes? = null
        var middle: MenuGroupShapes? = null
        var trailing: MenuGroupShapes? = null

        compose.setContent {
            val motion = YukiMotion(MotionPreset.Off)
            CompositionLocalProvider(
                LocalYukiMotion provides motion,
                LocalAccessibilityManager provides null,
            ) {
                MaterialTheme(
                    typography = ExpressiveTypography,
                    shapes = ExpressiveShapes,
                    motionScheme = motion,
                ) {
                    standalone = YukiMenuDefaults.groupShapes(0, 1)
                    leading = YukiMenuDefaults.groupShapes(0, 3)
                    middle = YukiMenuDefaults.groupShapes(1, 3)
                    trailing = YukiMenuDefaults.groupShapes(2, 3)
                }
            }
        }
        compose.waitForIdle()

        val standaloneShapes = checkNotNull(standalone)
        val leadingShapes = checkNotNull(leading)
        val middleShapes = checkNotNull(middle)
        val trailingShapes = checkNotNull(trailing)

        assertCorners(standaloneShapes.shape as RoundedCornerShape, 20f, 20f, 20f, 20f)
        assertCorners(leadingShapes.shape as RoundedCornerShape, 20f, 20f, 8f, 8f)
        assertCorners(middleShapes.shape as RoundedCornerShape, 8f, 8f, 8f, 8f)
        assertCorners(trailingShapes.shape as RoundedCornerShape, 8f, 8f, 20f, 20f)

        assertEquals(standaloneShapes.shape, standaloneShapes.inactiveShape)
        assertEquals(leadingShapes.shape, leadingShapes.inactiveShape)
        assertEquals(middleShapes.shape, middleShapes.inactiveShape)
        assertEquals(trailingShapes.shape, trailingShapes.inactiveShape)
    }

    @Test
    fun itemShapesAreConcentricWithEnclosingGroups() {
        var singleItemInTopGroup: RoundedCornerShape? = null
        var firstInMiddleGroup: RoundedCornerShape? = null
        var lastInBottomGroup: RoundedCornerShape? = null
        var selectedShape: RoundedCornerShape? = null

        compose.setContent {
            val motion = YukiMotion(MotionPreset.Off)
            CompositionLocalProvider(
                LocalYukiMotion provides motion,
                LocalAccessibilityManager provides null,
            ) {
                MaterialTheme(
                    typography = ExpressiveTypography,
                    shapes = ExpressiveShapes,
                    motionScheme = motion,
                ) {
                    val top = YukiMenuDefaults.itemShapes(index = 0, count = 1, groupIndex = 0, groupCount = 3)
                    singleItemInTopGroup = top.shape as RoundedCornerShape
                    selectedShape = top.selectedShape as RoundedCornerShape
                    firstInMiddleGroup = YukiMenuDefaults.itemShapes(
                        index = 0,
                        count = 2,
                        groupIndex = 1,
                        groupCount = 3,
                    ).shape as RoundedCornerShape
                    lastInBottomGroup = YukiMenuDefaults.itemShapes(
                        index = 1,
                        count = 2,
                        groupIndex = 2,
                        groupCount = 3,
                    ).shape as RoundedCornerShape
                }
            }
        }
        compose.waitForIdle()

        assertCorners(singleItemInTopGroup!!, 16f, 16f, 6f, 6f)
        assertCorners(firstInMiddleGroup!!, 6f, 6f, 4f, 4f)
        assertCorners(lastInBottomGroup!!, 4f, 4f, 16f, 16f)
        assertCorners(selectedShape!!, 12f, 12f, 12f, 12f)
    }

    @Test
    fun segmentedGroupsShareUniformWidthAndGroupSpacing() {
        var clicked = ""

        compose.setContent {
            val motion = YukiMotion(MotionPreset.Off)
            CompositionLocalProvider(
                LocalYukiMotion provides motion,
                LocalAccessibilityManager provides null,
            ) {
                MaterialTheme(
                    typography = ExpressiveTypography,
                    shapes = ExpressiveShapes,
                    motionScheme = motion,
                ) {
                    Box {
                        YukiDropdownMenu(
                            expanded = true,
                            onDismissRequest = {},
                        ) {
                            group(modifier = Modifier.testTag("group_0")) {
                                item(text = { Text("Reboot") }, onClick = { clicked = "reboot" })
                            }
                            // Empty conditional group must be omitted without leaving an extra gap.
                            group(modifier = Modifier.testTag("group_empty")) {}
                            group(modifier = Modifier.testTag("group_1")) {
                                item(
                                    text = { Text("Reboot to Bootloader") },
                                    onClick = { clicked = "bootloader" },
                                )
                            }
                            group(modifier = Modifier.testTag("group_2")) {
                                item(
                                    text = { Text("Reboot to EDL") },
                                    onClick = { clicked = "edl" },
                                )
                            }
                        }
                    }
                }
            }
        }
        compose.waitForIdle()

        compose.onNodeWithTag("group_empty").assertDoesNotExist()
        val g0 = compose.onNodeWithTag("group_0").getUnclippedBoundsInRoot()
        val g1 = compose.onNodeWithTag("group_1").getUnclippedBoundsInRoot()
        val g2 = compose.onNodeWithTag("group_2").getUnclippedBoundsInRoot()

        val width0 = g0.right - g0.left
        val width1 = g1.right - g1.left
        val width2 = g2.right - g2.left
        assertTrue(abs((width0 - width1).value) <= 1f, "Expected uniform width: $width0 vs $width1")
        assertTrue(abs((width1 - width2).value) <= 1f, "Expected uniform width: $width1 vs $width2")

        val gap01 = g1.top - g0.bottom
        val gap12 = g2.top - g1.bottom
        assertTrue(gap01 >= YukiMenuDefaults.GroupSpacing - 0.5.dp, "Expected gap between groups 0 and 1, got $gap01")
        assertTrue(gap12 >= YukiMenuDefaults.GroupSpacing - 0.5.dp, "Expected gap between groups 1 and 2, got $gap12")

        compose.onNodeWithText("Reboot to Bootloader").performClick()
        assertEquals("bootloader", clicked)
    }

    @OptIn(ExperimentalMaterial3Api::class)
    @Test
    fun exposedDropdownMenuMarksSelectedOptionAndUpdatesSelection() {
        var selected by mutableStateOf("auto")
        var expanded by mutableStateOf(true)
        val options = listOf("auto", "kasumi", "overlay")

        compose.setContent {
            val motion = YukiMotion(MotionPreset.Off)
            CompositionLocalProvider(
                LocalYukiMotion provides motion,
                LocalAccessibilityManager provides null,
            ) {
                MaterialTheme(
                    typography = ExpressiveTypography,
                    shapes = ExpressiveShapes,
                    motionScheme = motion,
                ) {
                    ExposedDropdownMenuBox(
                        expanded = expanded,
                        onExpandedChange = { expanded = it },
                    ) {
                        YukiOutlinedTextField(
                            value = selected,
                            onValueChange = {},
                            readOnly = true,
                            modifier = Modifier
                                .fillMaxWidth()
                                .menuAnchor(ExposedDropdownMenuAnchorType.PrimaryNotEditable),
                        )
                        YukiExposedDropdownMenu(
                            expanded = expanded,
                            onDismissRequest = { expanded = false },
                        ) {
                            options.forEachIndexed { index, option ->
                                YukiExposedSelectableMenuItem(
                                    selected = option == selected,
                                    index = index,
                                    count = options.size,
                                    text = { Text(option) },
                                    onClick = {
                                        selected = option
                                        expanded = false
                                    },
                                )
                            }
                        }
                    }
                }
            }
        }
        compose.waitForIdle()

        compose.onNode(isSelectable() and hasText("kasumi")).assertIsNotSelected().performClick()
        compose.waitForIdle()
        assertEquals("kasumi", selected)

        expanded = true
        compose.waitForIdle()
        compose.onNode(isSelectable() and hasText("kasumi")).assertIsSelected()
    }

    private fun assertCorners(
        shape: RoundedCornerShape,
        topStart: Float,
        topEnd: Float,
        bottomEnd: Float,
        bottomStart: Float,
    ) {
        assertEquals(topStart, shape.topStart.toPx(sampleSize, density), 0.01f)
        assertEquals(topEnd, shape.topEnd.toPx(sampleSize, density), 0.01f)
        assertEquals(bottomEnd, shape.bottomEnd.toPx(sampleSize, density), 0.01f)
        assertEquals(bottomStart, shape.bottomStart.toPx(sampleSize, density), 0.01f)
    }
}
