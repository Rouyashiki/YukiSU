package org.rouyashiki.yukisu.ui.component.profile

import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.NavigateNext
import androidx.compose.material.icons.filled.Add
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.ui.Modifier
import androidx.compose.ui.res.stringResource
import org.rouyashiki.yukisu.Natives
import org.rouyashiki.yukisu.R
import org.rouyashiki.yukisu.ui.component.YukiExposedDropdownMenu
import org.rouyashiki.yukisu.ui.component.YukiExposedSelectableMenuItem
import org.rouyashiki.yukisu.ui.component.YukiIcon
import org.rouyashiki.yukisu.ui.component.YukiOutlinedTextField
import org.rouyashiki.yukisu.ui.motion.YukiExpandArrow
import org.rouyashiki.yukisu.ui.util.listAppProfileTemplates
import org.rouyashiki.yukisu.ui.util.setSepolicy
import org.rouyashiki.yukisu.ui.viewmodel.getTemplateInfoById

/**
 * @author weishu
 * @date 2023/10/21.
 */
@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun TemplateConfig(
    profile: Natives.Profile,
    onViewTemplate: (id: String) -> Unit = {},
    onManageTemplate: () -> Unit = {},
    onProfileChange: (Natives.Profile) -> Unit
) {
    var expanded by remember { mutableStateOf(false) }
    var template by rememberSaveable {
        mutableStateOf(profile.rootTemplate ?: "")
    }
    val profileTemplates = listAppProfileTemplates()
    val noTemplates = profileTemplates.isEmpty()

    ListItem(content = {
        ExposedDropdownMenuBox(
            expanded = expanded,
            onExpandedChange = { expanded = it },
        ) {
            YukiOutlinedTextField(
                modifier = Modifier
                    .menuAnchor(ExposedDropdownMenuAnchorType.PrimaryNotEditable)
                    .fillMaxWidth(),
                readOnly = true,
                label = { Text(stringResource(R.string.profile_template)) },
                value = template.ifEmpty { "None" },
                onValueChange = {},
                trailingIcon = {
                    if (noTemplates) {
                        IconButton(
                            onClick = onManageTemplate
                        ) {
                            YukiIcon(Icons.Filled.Add, null)
                        }
                    } else {
                        YukiExpandArrow(expanded)
                    }
                },
            )
            val resolvedTemplates = profileTemplates.mapNotNull { tid ->
                getTemplateInfoById(tid)?.let { tid to it }
            }
            if (resolvedTemplates.isEmpty()) {
                return@ExposedDropdownMenuBox
            }
            YukiExposedDropdownMenu(
                expanded = expanded,
                onDismissRequest = { expanded = false },
            ) {
                resolvedTemplates.forEachIndexed { index, (tid, templateInfo) ->
                    YukiExposedSelectableMenuItem(
                        selected = tid == template,
                        index = index,
                        count = resolvedTemplates.size,
                        text = { Text(tid) },
                        onClick = {
                            template = tid
                            if (setSepolicy(tid, templateInfo.rules.joinToString("\n"))) {
                                onProfileChange(
                                    profile.copy(
                                        rootTemplate = tid,
                                        rootUseDefault = false,
                                        uid = templateInfo.uid,
                                        gid = templateInfo.gid,
                                        groups = templateInfo.groups,
                                        capabilities = templateInfo.capabilities,
                                        context = templateInfo.context,
                                        namespace = templateInfo.namespace,
                                        flags = templateInfo.flags,
                                    )
                                )
                            }
                            expanded = false
                        },
                        trailingContent = {
                            IconButton(onClick = {
                                onViewTemplate(tid)
                            }) {
                                YukiIcon(Icons.AutoMirrored.Filled.NavigateNext, null)
                            }
                        },
                    )
                }
            }
        }
    })
}
