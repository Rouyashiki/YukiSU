package org.rouyashiki.yukisu.ui.component.profile

import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.text.input.TextFieldLineLimits
import androidx.compose.foundation.text.input.rememberTextFieldState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalSoftwareKeyboardController
import androidx.compose.ui.platform.LocalView
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.input.ImeAction
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.tooling.preview.Preview
import androidx.compose.ui.unit.dp
import com.maxkeppeker.sheets.core.models.base.Header
import com.maxkeppeker.sheets.core.models.base.rememberUseCaseState
import com.maxkeppeler.sheets.list.ListDialog
import com.maxkeppeler.sheets.list.models.ListOption
import com.maxkeppeler.sheets.list.models.ListSelection
import kotlinx.coroutines.delay
import org.rouyashiki.yukisu.Natives
import org.rouyashiki.yukisu.R
import org.rouyashiki.yukisu.profile.Capabilities
import org.rouyashiki.yukisu.profile.Groups
import org.rouyashiki.yukisu.ui.component.SuperDropdown
import org.rouyashiki.yukisu.ui.component.rememberCustomDialog
import org.rouyashiki.yukisu.ui.component.YukiAlertDialog
import org.rouyashiki.yukisu.ui.component.YukiDialogTheme
import org.rouyashiki.yukisu.ui.component.YukiOutlinedTextField
import org.rouyashiki.yukisu.ui.component.YukiSwitch
import org.rouyashiki.yukisu.ui.component.performClickHapticFeedback
import org.rouyashiki.yukisu.ui.util.isSepolicyValid

@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun RootProfileConfig(
    modifier: Modifier = Modifier,
    fixedName: Boolean,
    profile: Natives.Profile,
    onProfileChange: (Natives.Profile) -> Unit,
) {
    Column(modifier = modifier) {
        if (!fixedName) {
            YukiOutlinedTextField(
                label = { Text(stringResource(R.string.profile_name)) },
                value = profile.name,
                onValueChange = { onProfileChange(profile.copy(name = it)) }
            )
        }

        UidPanel(uid = profile.uid, label = "uid", onUidChange = {
            onProfileChange(
                profile.copy(
                    uid = it,
                    rootUseDefault = false
                )
            )
        })

        UidPanel(uid = profile.gid, label = "gid", onUidChange = {
            onProfileChange(
                profile.copy(
                    gid = it,
                    rootUseDefault = false
                )
            )
        })

        val selectedGroups = profile.groups.ifEmpty { listOf(0) }.let { e ->
            e.mapNotNull { g ->
                Groups.entries.find { it.gid == g }
            }
        }
        GroupsPanel(selectedGroups) {
            onProfileChange(
                profile.copy(
                    groups = it.map { group -> group.gid }.ifEmpty { listOf(0) },
                    rootUseDefault = false
                )
            )
        }

        val selectedCaps = profile.capabilities.mapNotNull { e ->
            Capabilities.entries.find { it.cap == e }
        }

        CapsPanel(selectedCaps) {
            onProfileChange(
                profile.copy(
                    capabilities = it.map { cap -> cap.cap },
                    rootUseDefault = false
                )
            )
        }

        SuperDropdown(
            title = stringResource(R.string.profile_namespace),
            items = listOf(
                stringResource(R.string.profile_namespace_inherited),
                stringResource(R.string.profile_namespace_global),
                stringResource(R.string.profile_namespace_individual),
            ),
            selectedIndex = profile.namespace,
            onSelectedIndexChange = {
                onProfileChange(profile.copy(namespace = it, rootUseDefault = false))
            },
        )

        SELinuxPanel(profile = profile, onSELinuxChange = { domain, rules ->
            onProfileChange(
                profile.copy(
                    context = domain,
                    rules = rules,
                    rootUseDefault = false
                )
            )
        })

        // Seed uncustomized profiles from the global no-new-privileges default.
        val noNewPrivs = if (profile.rootUseDefault) {
            Natives.isDefaultNoNewPrivsEnabled()
        } else {
            profile.flags and Natives.FLAG_KSU_NO_NEW_PRIVS != 0L
        }
        ListItem(
            content = { Text(stringResource(R.string.profile_no_new_privs)) },
            supportingContent = {
                Text(stringResource(R.string.profile_no_new_privs_summary))
            },
            trailingContent = {
                YukiSwitch(
                    checked = noNewPrivs,
                    onCheckedChange = { checked ->
                        val newFlags = if (checked) {
                            profile.flags or Natives.FLAG_KSU_NO_NEW_PRIVS
                        } else {
                            profile.flags and Natives.FLAG_KSU_NO_NEW_PRIVS.inv()
                        }
                        onProfileChange(
                            profile.copy(flags = newFlags, rootUseDefault = false)
                        )
                    }
                )
            }
        )

    }
}

@OptIn(ExperimentalLayoutApi::class, ExperimentalMaterial3Api::class)
@Composable
fun GroupsPanel(selected: List<Groups>, closeSelection: (selection: Set<Groups>) -> Unit) {
    val selectGroupsDialog = rememberCustomDialog { dismiss: () -> Unit ->
        val feedbackView = LocalView.current
        val groups = Groups.entries.toTypedArray().sortedWith(
            compareBy<Groups> { if (selected.contains(it)) 0 else 1 }
                .then(compareBy {
                    when (it) {
                        Groups.ROOT -> 0
                        Groups.SYSTEM -> 1
                        Groups.SHELL -> 2
                        else -> Int.MAX_VALUE
                    }
                })
                .then(compareBy { it.name })

        )
        val options = groups.map { value ->
            ListOption(
                titleText = value.display,
                subtitleText = value.desc,
                selected = selected.contains(value),
            )
        }

        val selection = HashSet(selected)

        MaterialTheme(
            colorScheme = MaterialTheme.colorScheme.copy(
                surface = MaterialTheme.colorScheme.surfaceContainerHigh
            )
        ) {
            YukiDialogTheme {
                ListDialog(
                    state = rememberUseCaseState(visible = true, onFinishedRequest = {
                        feedbackView.performClickHapticFeedback()
                        closeSelection(selection)
                    }, onCloseRequest = {
                        dismiss()
                    }),
                    header = Header.Default(
                        title = stringResource(R.string.profile_groups),
                    ),
                    selection = ListSelection.Multiple(
                        showCheckBoxes = true,
                        options = options,
                        maxChoices = 32, // Kernel only supports 32 groups at most
                    ) { indecies, _ ->
                        feedbackView.performClickHapticFeedback()
                        // Handle selection
                        selection.clear()
                        indecies.forEach { index ->
                            val group = groups[index]
                            selection.add(group)
                        }
                    }
                )
            }
        }
    }

    OutlinedCard(
        modifier = Modifier
            .fillMaxWidth()
            .padding(16.dp)
    ) {

        Column(
            modifier = Modifier
                .fillMaxSize()
                .clickable {
                    selectGroupsDialog.show()
                }
                .padding(16.dp)
        ) {
            Text(stringResource(R.string.profile_groups))
            FlowRow {
                selected.forEach { group ->
                    AssistChip(
                        modifier = Modifier.padding(3.dp),
                        onClick = {},
                        label = { Text(group.display) })
                }
            }
        }

    }
}

@OptIn(ExperimentalLayoutApi::class, ExperimentalMaterial3Api::class)
@Composable
fun CapsPanel(
    selected: Collection<Capabilities>,
    closeSelection: (selection: Set<Capabilities>) -> Unit
) {
    val selectCapabilitiesDialog = rememberCustomDialog { dismiss ->
        val feedbackView = LocalView.current
        val caps = Capabilities.entries.toTypedArray().sortedWith(
            compareBy<Capabilities> { if (selected.contains(it)) 0 else 1 }
                .then(compareBy { it.name })
        )
        val options = caps.map { value ->
            ListOption(
                titleText = value.display,
                subtitleText = value.desc,
                selected = selected.contains(value),
            )
        }

        val selection = HashSet(selected)

        MaterialTheme(
            colorScheme = MaterialTheme.colorScheme.copy(
                surface = MaterialTheme.colorScheme.surfaceContainerHigh
            )
        ) {
            YukiDialogTheme {
                ListDialog(
                    state = rememberUseCaseState(visible = true, onFinishedRequest = {
                        feedbackView.performClickHapticFeedback()
                        closeSelection(selection)
                    }, onCloseRequest = {
                        dismiss()
                    }),
                    header = Header.Default(
                        title = stringResource(R.string.profile_capabilities),
                    ),
                    selection = ListSelection.Multiple(
                        showCheckBoxes = true,
                        options = options
                    ) { indecies, _ ->
                        feedbackView.performClickHapticFeedback()
                        // Handle selection
                        selection.clear()
                        indecies.forEach { index ->
                            val group = caps[index]
                            selection.add(group)
                        }
                    }
                )
            }
        }
    }

    OutlinedCard(
        modifier = Modifier
            .fillMaxWidth()
            .padding(16.dp)
    ) {

        Column(
            modifier = Modifier
                .fillMaxSize()
                .clickable {
                    selectCapabilitiesDialog.show()
                }
                .padding(16.dp)
        ) {
            Text(stringResource(R.string.profile_capabilities))
            FlowRow {
                selected.forEach { group ->
                    AssistChip(
                        modifier = Modifier.padding(3.dp),
                        onClick = {},
                        label = { Text(group.display) })
                }
            }
        }

    }
}

@Composable
private fun UidPanel(uid: Int, label: String, onUidChange: (Int) -> Unit) {

    ListItem(content = {
        var isError by remember {
            mutableStateOf(false)
        }
        var lastValidUid by remember {
            mutableIntStateOf(uid)
        }
        val keyboardController = LocalSoftwareKeyboardController.current

        YukiOutlinedTextField(
            modifier = Modifier.fillMaxWidth(),
            label = { Text(label) },
            value = uid.toString(),
            isError = isError,
            keyboardOptions = KeyboardOptions(
                keyboardType = KeyboardType.Number,
                imeAction = ImeAction.Done
            ),
            onKeyboardAction = {
                keyboardController?.hide()
            },
            onValueChange = {
                if (it.isEmpty()) {
                    onUidChange(0)
                    return@YukiOutlinedTextField
                }
                val valid = isTextValidUid(it)

                val targetUid = if (valid) it.toInt() else lastValidUid
                if (valid) {
                    lastValidUid = it.toInt()
                }

                onUidChange(targetUid)

                isError = !valid
            }
        )
    })
}

private val selinuxDomainPattern = Regex("^[a-z_]+:[a-z0-9_]+:[a-z0-9_]+(:[a-z0-9_]+)?$")

@Composable
internal fun ProfileSelinuxDialog(
    initialDomain: String,
    initialRules: String,
    onDismiss: () -> Unit,
    onConfirm: (String, String) -> Unit,
    validateRules: suspend (String) -> Boolean = ::isSepolicyValid,
) {
    val domain = rememberTextFieldState(initialDomain)
    val rules = rememberTextFieldState(initialRules)
    val draftDomain = domain.text.toString()
    val draftRules = rules.text.toString()
    val domainValid = selinuxDomainPattern.matches(draftDomain)
    var rulesValid by remember(draftRules) { mutableStateOf<Boolean?>(if (draftRules.isBlank()) true else null) }
    LaunchedEffect(draftRules) {
        if (draftRules.isNotBlank()) {
            delay(250)
            rulesValid = validateRules(draftRules)
        }
    }

    YukiAlertDialog(
        onDismissRequest = onDismiss,
        title = { Text(stringResource(R.string.profile_selinux_context)) },
        text = {
            Column(
                modifier = Modifier.verticalScroll(rememberScrollState()),
                verticalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                OutlinedTextField(
                    state = domain,
                    modifier = Modifier.fillMaxWidth(),
                    label = { Text(stringResource(R.string.profile_selinux_domain)) },
                    keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Ascii, imeAction = ImeAction.Next),
                    lineLimits = TextFieldLineLimits.SingleLine,
                    isError = !domainValid,
                    supportingText = if (domainValid) null else {
                        { Text(stringResource(R.string.profile_selinux_domain_format)) }
                    },
                )
                OutlinedTextField(
                    state = rules,
                    modifier = Modifier.fillMaxWidth(),
                    label = { Text(stringResource(R.string.profile_selinux_rules)) },
                    keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Ascii),
                    lineLimits = TextFieldLineLimits.MultiLine(minHeightInLines = 3, maxHeightInLines = 10),
                    isError = rulesValid == false,
                    supportingText = if (rulesValid == false) {
                        { Text(stringResource(R.string.profile_selinux_rules_invalid)) }
                    } else null,
                )
            }
        },
        confirmButton = {
            TextButton(
                enabled = domainValid && rulesValid == true,
                onClick = {
                    if (domain.text.toString() == draftDomain && rules.text.toString() == draftRules &&
                        domainValid && rulesValid == true
                    ) {
                        onConfirm(draftDomain, draftRules)
                    }
                },
            ) { Text(stringResource(R.string.confirm)) }
        },
        dismissButton = {
            TextButton(onClick = onDismiss) { Text(stringResource(R.string.cancel)) }
        },
    )
}

@OptIn(ExperimentalMaterial3Api::class)
@Composable
private fun SELinuxPanel(
    profile: Natives.Profile,
    onSELinuxChange: (domain: String, rules: String) -> Unit
) {
    val editSELinuxDialog = rememberCustomDialog { dismiss ->
        val feedbackView = LocalView.current
        ProfileSelinuxDialog(
            initialDomain = profile.context,
            initialRules = profile.rules,
            onDismiss = dismiss,
            onConfirm = { domain, rules ->
                feedbackView.performClickHapticFeedback()
                onSELinuxChange(domain, rules)
                dismiss()
            },
        )
    }

    ListItem(content = {
        YukiOutlinedTextField(
            modifier = Modifier
                .fillMaxWidth()
                .clickable {
                    editSELinuxDialog.show()
                },
            enabled = false,
            colors = OutlinedTextFieldDefaults.colors(
                disabledTextColor = MaterialTheme.colorScheme.onSurface,
                disabledBorderColor = MaterialTheme.colorScheme.outline,
                disabledPlaceholderColor = MaterialTheme.colorScheme.onSurfaceVariant,
                disabledLabelColor = MaterialTheme.colorScheme.onSurfaceVariant
            ),
            label = { Text(text = stringResource(R.string.profile_selinux_context)) },
            value = profile.context,
            onValueChange = { }
        )
    })
}

@Preview
@Composable
private fun RootProfileConfigPreview() {
    var profile by remember { mutableStateOf(Natives.Profile("")) }
    RootProfileConfig(fixedName = true, profile = profile) {
        profile = it
    }
}

internal fun isTextValidUid(text: String): Boolean {
    return text.all(Char::isDigit) && text.toIntOrNull() != null
}
