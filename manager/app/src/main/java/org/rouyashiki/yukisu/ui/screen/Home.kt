package org.rouyashiki.yukisu.ui.screen

import android.Manifest
import android.annotation.SuppressLint
import android.content.Context
import android.content.pm.PackageManager
import android.os.Build
import android.os.PowerManager
import android.system.Os
import android.widget.Toast
import androidx.annotation.DrawableRes
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.compose.LocalActivity
import androidx.activity.result.contract.ActivityResultContracts
import androidx.annotation.StringRes
import androidx.compose.animation.core.Animatable
import androidx.compose.animation.core.FastOutSlowInEasing
import androidx.compose.animation.core.tween
import androidx.compose.foundation.ExperimentalFoundationApi
import androidx.compose.foundation.background
import androidx.compose.foundation.basicMarquee
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.CornerBasedShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Engineering
import androidx.compose.material.icons.filled.*
import androidx.compose.material.icons.outlined.AutoFixHigh
import androidx.compose.material.icons.outlined.Block
import androidx.compose.material.icons.outlined.TaskAlt
import androidx.compose.material.icons.outlined.Warning
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalAccessibilityManager
import androidx.compose.ui.platform.LocalResources
import androidx.compose.ui.platform.LocalUriHandler
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.tooling.preview.Preview
import androidx.compose.ui.unit.dp
import androidx.core.content.edit
import androidx.core.content.pm.PackageInfoCompat
import androidx.lifecycle.viewmodel.compose.viewModel
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.compose.LocalLifecycleOwner
import androidx.lifecycle.repeatOnLifecycle
import com.ramcosta.composedestinations.annotation.Destination
import com.ramcosta.composedestinations.annotation.RootGraph
import com.ramcosta.composedestinations.generated.destinations.InstallScreenDestination
import com.ramcosta.composedestinations.generated.destinations.YukiZygiskScreenDestination
import com.ramcosta.composedestinations.generated.destinations.KasumiConfigScreenDestination
import com.ramcosta.composedestinations.navigation.DestinationsNavigator
import org.rouyashiki.yukisu.KernelVersion
import org.rouyashiki.yukisu.Natives
import org.rouyashiki.yukisu.R
import org.rouyashiki.yukisu.ui.motion.YukiExpandableContent
import org.rouyashiki.yukisu.integrity.KsudIntegrity
import org.rouyashiki.yukisu.integrity.KsudIntegrityStatus
import org.rouyashiki.yukisu.magica.MagicaHelper
import org.rouyashiki.yukisu.superkey.SuperKeyHelper
import org.rouyashiki.yukisu.ui.MainActivity
import org.rouyashiki.yukisu.ui.component.BoundedAutoScrollText
import org.rouyashiki.yukisu.ui.component.KsuIsValid
import org.rouyashiki.yukisu.ui.component.rememberConfirmDialog
import org.rouyashiki.yukisu.ui.component.rememberLoadingDialog
import org.rouyashiki.yukisu.ui.component.YukiIcon
import org.rouyashiki.yukisu.ui.component.YukiPullToRefreshBox
import org.rouyashiki.yukisu.ui.component.YukiAlertDialog
import org.rouyashiki.yukisu.ui.component.YukiDropdownMenu
import org.rouyashiki.yukisu.ui.theme.CardStyleProvider.getTopAppBarColors
import org.rouyashiki.yukisu.ui.theme.CardConfig
import org.rouyashiki.yukisu.ui.theme.CardConfig.cardElevation
import org.rouyashiki.yukisu.ui.theme.getCardColors
import org.rouyashiki.yukisu.ui.theme.getCardElevation
import org.rouyashiki.yukisu.ui.util.LocalSnackbarHost
import org.rouyashiki.yukisu.ui.util.SoftRebootStatus
import androidx.lifecycle.compose.LifecycleResumeEffect
import org.rouyashiki.yukisu.ui.util.isSoftRebootBlockedByKasumi
import org.rouyashiki.yukisu.ui.util.refreshSoftRebootStatus
import org.rouyashiki.yukisu.ui.util.softRebootResultMessage
import org.rouyashiki.yukisu.ui.util.softRebootStatus
import org.rouyashiki.yukisu.ui.util.module.LatestVersionInfo
import org.rouyashiki.yukisu.ui.util.reboot
import org.rouyashiki.yukisu.ui.viewmodel.HomeViewModel
import org.rouyashiki.yukisu.ui.component.SuperKeyDialog
import org.rouyashiki.yukisu.ui.component.rememberSuperKeyDialog
import org.rouyashiki.yukisu.ui.component.SuperKeyAuthResult
import org.rouyashiki.yukisu.ui.util.KsuCli
import org.rouyashiki.yukisu.ui.util.ZYGISK_IMPLEMENT_BUILTIN
import org.rouyashiki.yukisu.ui.util.ZYGISK_IMPLEMENT_ENABLED
import org.rouyashiki.yukisu.ui.util.ZYGISK_IMPLEMENT_NONE
import org.rouyashiki.yukisu.ui.activity.util.AppData
import org.rouyashiki.yukisu.update.CiUpdateCard
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

private const val SOFT_REBOOT_COMPLETED_NOTICE = "soft_reboot_completed_notice"
private const val SOFT_REBOOT_FAILED_NOTICE = "soft_reboot_failed_notice"

/**
 * @author ShirkNeko
 * @date 2025/9/29.
 */
@OptIn(ExperimentalMaterial3Api::class)
@Destination<RootGraph>(start = true)
@Composable
fun HomeScreen(navigator: DestinationsNavigator) {
    val context = LocalContext.current
    val activity = LocalActivity.current as? MainActivity
    val viewModel = viewModel<HomeViewModel>()
    val coroutineScope = rememberCoroutineScope()
    val loadingDialog = rememberLoadingDialog()
    val ksudIntegrityStatus by KsudIntegrity.status.collectAsState()
    val notificationPermissionLauncher = rememberLauncherForActivityResult(
        ActivityResultContracts.RequestPermission(),
    ) { granted ->
        if (granted) {
            coroutineScope.launch {
                KsudIntegrity.refresh(context, notifyOnMismatch = false)
            }
        }
    }

    LaunchedEffect(key1 = navigator) {
        viewModel.loadUserSettings(context)
        coroutineScope.launch {
            viewModel.loadCoreData()
            delay(100)
            viewModel.loadExtendedData(context)
        }

        // 启动数据变化监听（降低频率减少卡顿）
        coroutineScope.launch {
            while (true) {
                delay(15000) // 每15秒检查一次
                viewModel.autoRefreshIfNeeded(context)
            }
        }
    }

    LaunchedEffect(viewModel.dataRefreshTrigger) {
        viewModel.dataRefreshTrigger.collect { _ ->
            // 数据刷新时的额外处理可以在这里添加
        }
    }

    val scrollBehavior = TopAppBarDefaults.pinnedScrollBehavior(rememberTopAppBarState())
    val scrollState = rememberScrollState()

    Scaffold(
        topBar = {
            TopBar(
                scrollBehavior = scrollBehavior,
                navigator = navigator,
                isDataLoaded = viewModel.isCoreDataLoaded
            )
        },
        contentWindowInsets = WindowInsets.safeDrawing.only(
            WindowInsetsSides.Top + WindowInsetsSides.Horizontal
        )
    ) { innerPadding ->
        YukiPullToRefreshBox(
            isRefreshing = viewModel.isRefreshing,
            onRefresh = { viewModel.onPullRefresh(context) },
            modifier = Modifier
                .padding(innerPadding)
                .fillMaxSize()
        ) {
            Column(
                modifier = Modifier
                    .fillMaxSize()
                    .verticalScroll(scrollState)
                    .padding(top = 12.dp, start = 16.dp, end = 16.dp),
                verticalArrangement = Arrangement.spacedBy(12.dp)
            ) {
                // SuperKey 对话框
                val superKeyDialog = rememberSuperKeyDialog()
                var superKeyAuthSuccess by remember { mutableStateOf(false) }
                val snackbarHostState = LocalSnackbarHost.current

                LaunchedEffect(viewModel.isCoreDataLoaded, superKeyAuthSuccess) {
                    if (viewModel.isCoreDataLoaded) {
                        KsudIntegrity.refresh(context, notifyOnMismatch = false)
                    }
                }

                LaunchedEffect(viewModel.isCoreDataLoaded, viewModel.systemStatus.ksuVersion) {
                    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU &&
                        viewModel.isCoreDataLoaded &&
                        viewModel.systemStatus.ksuVersion != null &&
                        context.checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) !=
                        PackageManager.PERMISSION_GRANTED
                    ) {
                        val preferences = context.getSharedPreferences("settings", Context.MODE_PRIVATE)
                        if (!preferences.getBoolean(
                                KsudIntegrity.NOTIFICATION_PERMISSION_REQUESTED,
                                false,
                            )
                        ) {
                            preferences.edit {
                                putBoolean(KsudIntegrity.NOTIFICATION_PERMISSION_REQUESTED, true)
                            }
                            notificationPermissionLauncher.launch(Manifest.permission.POST_NOTIFICATIONS)
                        }
                    }
                }

                // 检查内核是否配置了 SuperKey / 签名（异步，避免阻塞主线程）
                val isSuperKeyConfigured by produceState(initialValue = false) {
                    value = withContext(Dispatchers.IO) { Natives.isSuperKeyConfigured() }
                }
                val isSignatureOk by produceState(initialValue = false) {
                    value = withContext(Dispatchers.IO) { Natives.isSignatureOk() }
                }
                SuperKeyDialog(
                    state = superKeyDialog,
                    onAuthenticate = { superKey ->
                        // 在 IO 线程执行 Native 调用，避免阻塞主线程
                        try {
                            kotlinx.coroutines.withContext(kotlinx.coroutines.Dispatchers.IO) {
                                val success = Natives.authenticateSuperKey(superKey)
                                if (success) {
                                    SuperKeyHelper.saveSuperKey(context, superKey)
                                }
                                success
                            }
                        } catch (e: Exception) {
                            android.util.Log.e("SuperKey", "Authentication error", e)
                            false
                        }
                    },
                    onResult = { result ->
                        when (result) {
                            is SuperKeyAuthResult.Success -> {
                                superKeyAuthSuccess = true
                                // 强制刷新状态 - 认证成功后需要重新创建 Shell
                                coroutineScope.launch {
                                    // 等待内核状态更新
                                    delay(100)
                                    // 重新创建 Shell（之前的 Shell 没有 root 权限）
                                    withContext(Dispatchers.IO) {
                                        KsuCli.refreshShells()
                                    }
                                    activity?.onManagerAccessChanged()
                                    // 强制刷新数据
                                    viewModel.refreshData(context, forceRefresh = true)
                                    withContext(Dispatchers.IO) {
                                        AppData.DataRefreshManager.refreshData()
                                    }
                                }
                            }
                            is SuperKeyAuthResult.Error -> {
                                coroutineScope.launch {
                                    snackbarHostState.showSnackbar(result.message)
                                }
                            }
                            SuperKeyAuthResult.Canceled -> {}
                        }
                    }
                )

                // 自动尝试用保存的 SuperKey 认证
                LaunchedEffect(viewModel.isCoreDataLoaded) {
                    if (viewModel.isCoreDataLoaded && !viewModel.systemStatus.isManager) {
                        val savedKey = SuperKeyHelper.getSavedSuperKey(context)
                        if (!savedKey.isNullOrBlank()) {
                            try {
                                // 在 IO 线程执行 Native 调用和 Shell 刷新
                                val success = withContext(Dispatchers.IO) {
                                    val authSuccess = Natives.authenticateSuperKey(savedKey)
                                    if (authSuccess) {
                                        // 重新创建 Shell（之前的 Shell 没有 root 权限）
                                        KsuCli.refreshShells()
                                    }
                                    authSuccess
                                }
                                if (success) {
                                    superKeyAuthSuccess = true
                                    activity?.onManagerAccessChanged()
                                    // 强制刷新数据
                                    viewModel.refreshData(context, forceRefresh = true)
                                    withContext(Dispatchers.IO) {
                                        AppData.DataRefreshManager.refreshData()
                                    }
                                }
                            } catch (e: Exception) {
                                android.util.Log.e("SuperKey", "Auto-auth error", e)
                            }
                        }
                    }
                }

                // 状态卡片
                if (viewModel.isCoreDataLoaded) {
                    val isNotManager = !viewModel.systemStatus.isManager
                    val needsSuperKeyAuth = isNotManager && !superKeyAuthSuccess && viewModel.systemStatus.ksuVersion == null

                    StatusCard(
                        systemStatus = viewModel.systemStatus,
                        // SuperKey 模式用于表示「主要依赖 SuperKey」，
                        // 显示规则交给 StatusCard 内部根据 isSuperKeyMode + isSignatureOk 决定徽章组合。
                        isSuperKeyMode = isSuperKeyConfigured || superKeyAuthSuccess,
                        needsSuperKeyAuth = needsSuperKeyAuth,
                        onClickInstall = {
                            navigator.navigate(InstallScreenDestination())
                        },
                        onSuperKeyAuth = {
                            superKeyDialog.show()
                        },
                        isSignatureOk = isSignatureOk,
                        canJailbreak = viewModel.systemStatus.ksuVersion == null &&
                            viewModel.systemInfo.seLinuxStatus == stringResource(R.string.selinux_status_permissive),
                        onJailbreak = {
                            loadingDialog.show()
                            if (!MagicaHelper.launch(context)) {
                                loadingDialog.hide()
                                Toast.makeText(context, R.string.home_jailbreak_failed, Toast.LENGTH_LONG).show()
                            } else {
                                coroutineScope.launch {
                                    delay(30_000)
                                    loadingDialog.hide()
                                    Toast.makeText(context, R.string.jailbreak_timeout, Toast.LENGTH_LONG).show()
                                }
                            }
                        }
                    )

                    CiUpdateCard()
                    SoftRebootStatusCard()

                    if (ksudIntegrityStatus == KsudIntegrityStatus.MISMATCH) {
                        WarningCard(stringResource(R.string.ksud_integrity_warning))
                    }

                    if (viewModel.systemStatus.requireNewKernel) {
                        WarningCard(
                            message = stringResource(
                                if (viewModel.systemStatus.canInstallKernelUpdate) {
                                    R.string.require_kernel_version
                                } else {
                                    R.string.require_kernel_version_gki
                                }
                            ),
                            onClick = if (viewModel.systemStatus.canInstallKernelUpdate) {
                                { navigator.navigate(InstallScreenDestination()) }
                            } else null,
                        )
                    }
                    if (viewModel.systemStatus.requireNewManager) {
                        WarningCard(stringResource(R.string.require_manager_version))
                    }
                    if (viewModel.systemStatus.showLkmUpdate) {
                        WarningCard(
                            message = stringResource(R.string.home_lkm_update_available),
                            color = MaterialTheme.colorScheme.primary,
                            onClick = { navigator.navigate(InstallScreenDestination()) },
                        )
                    }

                    if (viewModel.systemStatus.ksuVersion != null && !viewModel.systemStatus.isRootAvailable) {
                        WarningCard(
                            stringResource(id = R.string.grant_root_failed)
                        )
                    }

                }

                if (viewModel.isExtendedDataLoaded) {
                    val checkUpdate = context.getSharedPreferences("settings", Context.MODE_PRIVATE)
                        .getBoolean("check_update", true)
                    if (checkUpdate) {
                        LifecycleResumeEffect(viewModel) {
                            viewModel.checkReleaseUpdate()
                            onPauseOrDispose {}
                        }
                        UpdateCard(viewModel.latestVersionInfo)
                    }

                    // 信息卡片
                    InfoCard(
                        systemInfo = viewModel.systemInfo,
                        isSimpleMode = viewModel.isSimpleMode,
                        canReadHookType = viewModel.systemStatus.isManager &&
                            viewModel.systemStatus.ksuVersion != null,
                        isHideZygiskImplement = viewModel.isHideZygiskImplement,
                        isHideMetaModuleImplement = viewModel.isHideMetaModuleImplement,
                        isHideSeccompStatus = viewModel.isHideSeccompStatus,
                        ksudIntegrityStatus = ksudIntegrityStatus,
                        onYukiZygiskClick = { navigator.navigate(YukiZygiskScreenDestination) },
                    )

                    // 链接卡片
                    if (!viewModel.isSimpleMode && !viewModel.isHideLinkCard) {
                        ContributionCard()
                        DonateCard()
                    }
                }

                if (!viewModel.isExtendedDataLoaded) {
                    Box(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(24.dp),
                        contentAlignment = Alignment.Center
                    ) {
                        CircularProgressIndicator()
                    }
                }

                Spacer(Modifier.height(16.dp))
            }
        }
    }
}

@Composable
private fun UpdateCard(newVersion: LatestVersionInfo) {
    val context = LocalContext.current

    val currentVersionCode = getManagerVersion(context).second
    val newVersionCode = newVersion.versionCode
    val newVersionUrl = newVersion.downloadUrl
    val changelog = newVersion.changelog

    val uriHandler = LocalUriHandler.current
    val title = stringResource(id = R.string.module_changelog)
    val updateText = stringResource(id = R.string.module_update)

    YukiExpandableContent(visible = newVersionCode > currentVersionCode) {
        val updateDialog = rememberConfirmDialog(onConfirm = { uriHandler.openUri(newVersionUrl) })
        WarningCard(
            message = stringResource(id = R.string.new_version_available).format(newVersionCode),
            color = MaterialTheme.colorScheme.outlineVariant,
            onClick = {
                if (changelog.isEmpty()) {
                    uriHandler.openUri(newVersionUrl)
                } else {
                    updateDialog.showConfirm(
                        title = title,
                        content = changelog,
                        markdown = true,
                        confirm = updateText
                    )
                }
            }
        )
    }
}

@OptIn(ExperimentalMaterial3Api::class)
@Composable
private fun TopBar(
    scrollBehavior: TopAppBarScrollBehavior? = null,
    navigator: DestinationsNavigator,
    isDataLoaded: Boolean = false
) {
    val context = LocalContext.current
    val rebootTitle = stringResource(R.string.reboot)
    val rebootWarning = stringResource(R.string.jailbreak_reboot_warning)
    val rebootDialog = rememberConfirmDialog(onConfirm = { reboot() })
    val onReboot: (String) -> Unit = { reason ->
        if (Natives.isLateLoadMode && reason.isEmpty()) {
            rebootDialog.showConfirm(title = rebootTitle, content = rebootWarning)
        } else {
            reboot(reason)
        }
    }
    val colorScheme = MaterialTheme.colorScheme
    val snowflakeRotation = remember { Animatable(0f) }
    val cardColor = if (CardConfig.isCustomBackgroundEnabled) {
        colorScheme.surfaceContainerLow
    } else {
        colorScheme.background
    }

    LaunchedEffect(Unit) {
        snowflakeRotation.animateTo(
            targetValue = 360f,
            animationSpec = tween(
                durationMillis = 1200,
                easing = FastOutSlowInEasing,
            ),
        )
    }

    TopAppBar(
        title = {
            Icon(
                painter = painterResource(R.drawable.ic_launcher_monochrome),
                contentDescription = stringResource(R.string.app_name),
                tint = MaterialTheme.colorScheme.onSurface,
                modifier = Modifier
                    .size(52.dp)
                    .graphicsLayer { rotationZ = snowflakeRotation.value },
            )
        },
        colors = getTopAppBarColors(
            containerColor = cardColor,
            scrolledContainerColor = cardColor
        ),
        actions = {
            if (isDataLoaded) {
                IconButton(onClick = { navigator.navigate(KasumiConfigScreenDestination) }) {
                    Icon(Icons.Filled.Tune, contentDescription = stringResource(R.string.kasumi_title))
                }
                var showDropdown by remember { mutableStateOf(false) }
                val softRebootBlocked = isSoftRebootBlockedByKasumi()
                KsuIsValid {
                    val pm = context.getSystemService(Context.POWER_SERVICE) as PowerManager?
                    @Suppress("DEPRECATION")
                    val userspaceRebootSupported = pm?.isRebootingUserspaceSupported == true
                    Box {
                        IconButton(onClick = {
                            refreshSoftRebootStatus()
                            showDropdown = true
                        }) {
                            YukiIcon(
                                imageVector = Icons.Filled.PowerSettingsNew,
                                contentDescription = stringResource(id = R.string.reboot)
                            )
                        }

                        YukiDropdownMenu(
                            expanded = showDropdown,
                            onDismissRequest = { showDropdown = false },
                        ) {
                            group {
                                item(
                                    text = { Text(stringResource(R.string.reboot)) },
                                    onClick = {
                                        showDropdown = false
                                        onReboot("")
                                    },
                                )
                                if (!softRebootBlocked) {
                                    item(
                                        text = { Text(stringResource(R.string.reboot_soft)) },
                                        onClick = {
                                            showDropdown = false
                                            onReboot("soft_reboot")
                                        },
                                    )
                                }
                                if (userspaceRebootSupported) {
                                    item(
                                        text = { Text(stringResource(R.string.reboot_userspace)) },
                                        onClick = {
                                            showDropdown = false
                                            onReboot("userspace")
                                        },
                                    )
                                }
                            }
                            group {
                                item(
                                    text = { Text(stringResource(R.string.reboot_recovery)) },
                                    onClick = {
                                        showDropdown = false
                                        onReboot("recovery")
                                    },
                                )
                                item(
                                    text = { Text(stringResource(R.string.reboot_bootloader)) },
                                    onClick = {
                                        showDropdown = false
                                        onReboot("bootloader")
                                    },
                                )
                                item(
                                    text = { Text(stringResource(R.string.reboot_fastbootd)) },
                                    onClick = {
                                        showDropdown = false
                                        onReboot("fastboot")
                                    },
                                )
                            }
                            group {
                                item(
                                    text = { Text(stringResource(R.string.reboot_download)) },
                                    onClick = {
                                        showDropdown = false
                                        onReboot("download")
                                    },
                                )
                                item(
                                    text = { Text(stringResource(R.string.reboot_edl)) },
                                    onClick = {
                                        showDropdown = false
                                        onReboot("edl")
                                    },
                                )
                            }
                        }
                    }
                }
            }
        },
        windowInsets = WindowInsets.safeDrawing.only(WindowInsetsSides.Top + WindowInsetsSides.Horizontal),
        scrollBehavior = scrollBehavior
    )
}

@Composable
private fun StatusCard(
    systemStatus: HomeViewModel.SystemStatus,
    isSuperKeyMode: Boolean = false,
    needsSuperKeyAuth: Boolean = false,
    isSignatureOk: Boolean = false,
    canJailbreak: Boolean = false,
    onClickInstall: () -> Unit = {},
    onSuperKeyAuth: () -> Unit = {},
    onJailbreak: () -> Unit = {}
) {
    ElevatedCard(
        colors = getCardColors(
            when {
                systemStatus.ksuVersion != null -> MaterialTheme.colorScheme.secondaryContainer
                needsSuperKeyAuth -> MaterialTheme.colorScheme.tertiaryContainer
                else -> MaterialTheme.colorScheme.errorContainer
            }
        ),
        elevation = getCardElevation(),
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .clickable(
                    enabled = systemStatus.ksuVersion == null || systemStatus.canInstallKernelUpdate,
                ) { onClickInstall() }
                .padding(24.dp),
            verticalAlignment = Alignment.CenterVertically
        ) {
            when {
                systemStatus.ksuVersion != null -> {

                    val workingModeText = when {
                        Natives.isSafeMode -> stringResource(id = R.string.safe_mode)
                        else -> stringResource(id = R.string.home_working)
                    }

                    YukiIcon(
                        Icons.Outlined.TaskAlt,
                        contentDescription = stringResource(R.string.home_working),
                        tint = MaterialTheme.colorScheme.primary,
                        modifier = Modifier
                            .size(28.dp)
                            .padding(
                                horizontal = 4.dp
                            ),
                    )

                    Column(Modifier.padding(start = 20.dp)) {
                        FlowRow(
                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                            verticalArrangement = Arrangement.spacedBy(4.dp),
                            itemVerticalAlignment = Alignment.CenterVertically,
                            modifier = Modifier.fillMaxWidth(),
                        ) {
                            Text(
                                text = workingModeText,
                                style = MaterialTheme.typography.titleMedium,
                                color = MaterialTheme.colorScheme.primary,
                            )

                            when {
                                isSignatureOk && isSuperKeyMode -> {
                                    Surface(
                                        shape = RoundedCornerShape(4.dp),
                                        color = MaterialTheme.colorScheme.secondary,
                                        modifier = Modifier
                                    ) {
                                        Text(
                                            text = stringResource(id = R.string.home_auth_signature_tag),
                                            style = MaterialTheme.typography.labelMedium,
                                            modifier = Modifier.padding(horizontal = 6.dp, vertical = 2.dp),
                                            color = MaterialTheme.colorScheme.onSecondary
                                        )
                                    }
                                    Surface(
                                        shape = RoundedCornerShape(4.dp),
                                        color = MaterialTheme.colorScheme.tertiary,
                                        modifier = Modifier
                                    ) {
                                        Text(
                                            text = stringResource(id = R.string.home_auth_superkey_tag),
                                            style = MaterialTheme.typography.labelMedium,
                                            modifier = Modifier.padding(horizontal = 6.dp, vertical = 2.dp),
                                            color = MaterialTheme.colorScheme.onTertiary
                                        )
                                    }
                                }
                                isSignatureOk && !isSuperKeyMode -> {
                                    Surface(
                                        shape = RoundedCornerShape(4.dp),
                                        color = MaterialTheme.colorScheme.secondary,
                                        modifier = Modifier
                                    ) {
                                        Text(
                                            text = stringResource(id = R.string.home_auth_signature_tag),
                                            style = MaterialTheme.typography.labelMedium,
                                            modifier = Modifier.padding(horizontal = 6.dp, vertical = 2.dp),
                                            color = MaterialTheme.colorScheme.onSecondary
                                        )
                                    }
                                }
                                !isSignatureOk && isSuperKeyMode -> {
                                    Surface(
                                        shape = RoundedCornerShape(4.dp),
                                        color = MaterialTheme.colorScheme.tertiary,
                                        modifier = Modifier
                                    ) {
                                        Text(
                                            text = stringResource(id = R.string.home_auth_superkey_tag),
                                            style = MaterialTheme.typography.labelMedium,
                                            modifier = Modifier.padding(horizontal = 6.dp, vertical = 2.dp),
                                            color = MaterialTheme.colorScheme.onTertiary
                                        )
                                    }
                                }
                            }

                            val machine = remember { Os.uname().machine }
                            if (machine != "aarch64") {
                                Surface(
                                    shape = RoundedCornerShape(4.dp),
                                    color = MaterialTheme.colorScheme.primary,
                                    modifier = Modifier
                                ) {
                                    Text(
                                        text = machine,
                                        style = MaterialTheme.typography.labelMedium,
                                        modifier = Modifier.padding(
                                            horizontal = 6.dp,
                                            vertical = 2.dp
                                        ),
                                        color = MaterialTheme.colorScheme.onPrimary
                                    )
                                }
                            }
                        }

                        val ctx = LocalContext.current
                        val isHideVersion by produceState(initialValue = false) {
                            value = withContext(Dispatchers.IO) {
                                ctx.getSharedPreferences("settings", Context.MODE_PRIVATE)
                                    .getBoolean("is_hide_version", false)
                            }
                        }

                        if (!isHideVersion) {
                            Spacer(Modifier.height(4.dp))
                            systemStatus.ksuFullVersion?.let {
                                val ksuver = systemStatus.ksuVersion
                                val versionText = when {
                                    systemStatus.kernelUapiVersion > 0 ->
                                        "$it ($ksuver/${systemStatus.kernelUapiVersion})"
                                    else -> "$it ($ksuver)"
                                }
                                FlowRow(
                                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                                    verticalArrangement = Arrangement.spacedBy(4.dp),
                                ) {
                                    Text(
                                        text = stringResource(R.string.home_working_version, versionText),
                                        style = MaterialTheme.typography.bodyMedium,
                                        color = MaterialTheme.colorScheme.secondary,
                                    )
                                    if (systemStatus.showCustomLkmBadge) {
                                        Surface(
                                            shape = RoundedCornerShape(4.dp),
                                            color = MaterialTheme.colorScheme.tertiaryContainer,
                                        ) {
                                            Text(
                                                text = stringResource(R.string.home_lkm_custom),
                                                style = MaterialTheme.typography.labelMedium,
                                                modifier = Modifier.padding(horizontal = 6.dp, vertical = 2.dp),
                                                color = MaterialTheme.colorScheme.onTertiaryContainer,
                                            )
                                        }
                                    }
                                }
                            }
                        }
                    }
                }

                // 需要 SuperKey 认证（未安装或未认证）
                needsSuperKeyAuth -> {
                    YukiIcon(
                        Icons.Outlined.Warning,
                        contentDescription = stringResource(R.string.home_not_installed),
                        tint = MaterialTheme.colorScheme.error,
                        modifier = Modifier
                            .size(28.dp)
                            .padding(horizontal = 4.dp),
                    )

                    Column(Modifier.padding(start = 20.dp).weight(1f)) {
                        Text(
                            text = stringResource(R.string.home_not_installed),
                            style = MaterialTheme.typography.titleMedium,
                            color = MaterialTheme.colorScheme.error
                        )

                        Spacer(Modifier.height(4.dp))
                        Text(
                            text = stringResource(R.string.home_click_to_install),
                            style = MaterialTheme.typography.bodyMedium,
                            color = MaterialTheme.colorScheme.onErrorContainer
                        )
                    }

                    // 超级密钥认证按钮
                    IconButton(
                        onClick = onSuperKeyAuth,
                        modifier = Modifier.size(40.dp)
                    ) {
                        YukiIcon(
                            imageVector = Icons.Default.Key,
                            contentDescription = stringResource(R.string.superkey_auth_title),
                            tint = MaterialTheme.colorScheme.tertiary
                        )
                    }
                }

                else -> {
                    YukiIcon(
                        Icons.Outlined.Warning,
                        contentDescription = stringResource(R.string.home_not_installed),
                        tint = MaterialTheme.colorScheme.error,
                        modifier = Modifier
                            .size(28.dp)
                            .padding(
                                horizontal = 4.dp
                            ),
                    )

                    Column(
                        Modifier
                            .padding(start = 20.dp)
                            .weight(1f)
                    ) {
                        Text(
                            text = stringResource(R.string.home_not_installed),
                            style = MaterialTheme.typography.titleMedium,
                            color = MaterialTheme.colorScheme.error
                        )

                        Spacer(Modifier.height(4.dp))
                        Text(
                            text = stringResource(R.string.home_click_to_install),
                            style = MaterialTheme.typography.bodyMedium,
                            color = MaterialTheme.colorScheme.onErrorContainer
                        )
                    }

                    if (canJailbreak) {
                        Button(
                            onClick = onJailbreak,
                            colors = ButtonDefaults.buttonColors(
                                containerColor = MaterialTheme.colorScheme.error,
                                contentColor = MaterialTheme.colorScheme.onError
                            )
                        ) {
                            Text(stringResource(R.string.home_jailbreak))
                        }
                    }
                }

            }
        }
    }
}

@Composable
internal fun SoftRebootStatusCard(status: SoftRebootStatus = softRebootStatus) {
    val context = LocalContext.current
    val lifecycleOwner = LocalLifecycleOwner.current
    val preferences = remember(context) {
        context.getSharedPreferences("settings", Context.MODE_PRIVATE)
    }
    val noticePreference = if (status.result == "failed") {
        SOFT_REBOOT_FAILED_NOTICE
    } else {
        SOFT_REBOOT_COMPLETED_NOTICE
    }
    var dismissedId by remember(preferences, noticePreference) {
        mutableStateOf(preferences.getString(noticePreference, null))
    }
    val message = softRebootResultMessage(context, status)
    val resultId = status.rebootId.takeIf {
        !status.running && (status.result == "completed" || status.result == "failed")
    }
    val visible = message != null && (resultId == null || resultId != dismissedId)
    val onDismiss = resultId?.let { id ->
        {
            preferences.edit { putString(noticePreference, id) }
            dismissedId = id
        }
    }
    val defaultTimeout = if (status.result == "failed") 10_000L else 5_000L
    val timeout = LocalAccessibilityManager.current?.calculateRecommendedTimeoutMillis(
        originalTimeoutMillis = defaultTimeout,
        containsText = true,
        containsControls = true,
    ) ?: defaultTimeout

    LaunchedEffect(resultId, noticePreference, visible, timeout, lifecycleOwner) {
        if (onDismiss != null && visible) {
            lifecycleOwner.lifecycle.repeatOnLifecycle(Lifecycle.State.RESUMED) {
                delay(timeout)
                onDismiss()
            }
        }
    }
    LaunchedEffect(status.running, status.result, lifecycleOwner) {
        if (status.running || status.result == "completed_pending") {
            lifecycleOwner.lifecycle.repeatOnLifecycle(Lifecycle.State.RESUMED) {
                while (isActive) {
                    delay(2_000L)
                    refreshSoftRebootStatus()
                }
            }
        }
    }

    YukiExpandableContent(visible = visible) {
        message?.let {
            WarningCard(
                message = it,
                color = MaterialTheme.colorScheme.secondaryContainer,
                onDismiss = onDismiss,
            )
        }
    }
}

@Composable
fun WarningCard(
    message: String,
    color: Color = MaterialTheme.colorScheme.error,
    onClick: (() -> Unit)? = null,
    onDismiss: (() -> Unit)? = null,
) {
    ElevatedCard(
        colors = getCardColors(color),
        elevation = getCardElevation(),
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .then(onClick?.let { Modifier.clickable { it() } } ?: Modifier)
                .padding(24.dp),
            verticalAlignment = Alignment.CenterVertically
        ) {
            Text(
                text = message,
                style = MaterialTheme.typography.bodyMedium,
                modifier = Modifier.weight(1f),
            )
            if (onDismiss != null) {
                IconButton(onClick = onDismiss) {
                    Icon(Icons.Filled.Close, contentDescription = stringResource(R.string.close))
                }
            }
        }
    }
}

@Composable
private fun ExpressiveHomeTextGroup(
    title: String,
    content: String,
    onClick: () -> Unit,
) {
    Column(modifier = Modifier.fillMaxWidth()) {
        Text(
            text = title,
            style = MaterialTheme.typography.labelLarge,
            fontWeight = FontWeight.Normal,
            color = MaterialTheme.colorScheme.primary,
            modifier = Modifier.padding(horizontal = 8.dp, vertical = 8.dp),
        )
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .defaultMinSize(minHeight = 56.dp)
                .clip(CardDefaults.elevatedShape)
                .background(
                    MaterialTheme.colorScheme.surfaceContainer.copy(
                        alpha = CardConfig.cardAlpha
                    )
                )
                .clickable(onClick = onClick)
                .padding(horizontal = 16.dp, vertical = 12.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Text(
                text = content,
                style = MaterialTheme.typography.bodyMedium,
            )
        }
    }
}

@Composable
fun ContributionCard() {
    val uriHandler = LocalUriHandler.current
    val link = "https://github.com/Rouyashiki/YukiSU"
    val title = stringResource(R.string.home_ContributionCard_kernelsu)
    val content = stringResource(R.string.home_click_to_ContributionCard_kernelsu)
    val onClick = { uriHandler.openUri(link) }

    ExpressiveHomeTextGroup(
        title = title,
        content = content,
        onClick = onClick,
    )
}

@Composable
fun DonateCard() {
    val uriHandler = LocalUriHandler.current
    val title = stringResource(R.string.home_support_title)
    val content = stringResource(R.string.home_support_content)
    val onClick = { uriHandler.openUri("https://patreon.com/weishu") }

    ExpressiveHomeTextGroup(
        title = title,
        content = content,
        onClick = onClick,
    )
}

@OptIn(ExperimentalFoundationApi::class)
@Composable
private fun HomeInfoItem(
    label: String,
    content: String,
    icon: ImageVector? = null,
    @DrawableRes iconRes: Int? = null,
    contentColor: Color = Color.Unspecified,
    trailing: @Composable (() -> Unit)? = null,
    contentScrollable: Boolean = false,
    index: Int = 0,
    count: Int = 1,
) {
    val cardShape = CardDefaults.elevatedShape
    val compactShape = ListItemDefaults.shapes().shape
    val marqueeModifier = Modifier.basicMarquee(
        iterations = Int.MAX_VALUE,
        repeatDelayMillis = 2_000,
        velocity = 18.dp,
    )
    val cardCorners = cardShape as? CornerBasedShape
    val compactCorners = compactShape as? CornerBasedShape
    val expressiveShape = when {
        count == 1 -> cardShape
        cardCorners == null || compactCorners == null -> compactShape
        index == 0 -> RoundedCornerShape(
            topStart = cardCorners.topStart,
            topEnd = cardCorners.topEnd,
            bottomEnd = compactCorners.bottomEnd,
            bottomStart = compactCorners.bottomStart,
        )
        index == count - 1 -> RoundedCornerShape(
            topStart = compactCorners.topStart,
            topEnd = compactCorners.topEnd,
            bottomEnd = cardCorners.bottomEnd,
            bottomStart = cardCorners.bottomStart,
        )
        else -> compactShape
    }
    Row(
        verticalAlignment = Alignment.CenterVertically,
        modifier = Modifier
            .fillMaxWidth()
            .then(
                Modifier
                    .padding(vertical = ListItemDefaults.SegmentedGap / 2)
                    .defaultMinSize(minHeight = 56.dp)
                    .clip(expressiveShape)
                    .background(
                        MaterialTheme.colorScheme.surfaceContainer.copy(
                            alpha = CardConfig.cardAlpha
                        )
                    )
            )
            .then(
                Modifier.padding(horizontal = 16.dp, vertical = 6.dp)
            )
    ) {
        if (icon != null || iconRes != null) {
            val iconModifier = Modifier
                .size(32.dp)
                .padding(4.dp)
            if (iconRes != null) {
                Icon(
                    painter = painterResource(iconRes),
                    contentDescription = label,
                    modifier = iconModifier,
                )
            } else {
                YukiIcon(
                    imageVector = icon!!,
                    contentDescription = label,
                    modifier = iconModifier,
                )
            }
        }
        Spacer(modifier = Modifier.width(12.dp))
        Column(modifier = Modifier.weight(1f)) {
            Text(
                text = label,
                modifier = marqueeModifier,
                style = MaterialTheme.typography.labelLarge,
                fontWeight = FontWeight.Normal,
                maxLines = 1,
                softWrap = false,
                overflow = TextOverflow.Clip,
            )
            val resolvedContentColor = if (contentColor == Color.Unspecified) {
                LocalContentColor.current
            } else {
                contentColor
            }
            if (contentScrollable) {
                BoundedAutoScrollText(
                    text = content,
                    style = MaterialTheme.typography.bodyMedium,
                    color = resolvedContentColor,
                )
            } else {
                Text(
                    text = content,
                    modifier = marqueeModifier,
                    style = MaterialTheme.typography.bodyMedium,
                    color = resolvedContentColor,
                    maxLines = 1,
                    softWrap = false,
                    overflow = TextOverflow.Clip,
                )
            }
        }
        trailing?.invoke()
    }
}

private data class HomeInfoEntry(
    val label: String,
    val content: String,
    val icon: ImageVector? = null,
    @DrawableRes val iconRes: Int? = null,
    val contentColor: Color = Color.Unspecified,
    val trailing: (@Composable () -> Unit)? = null,
    val contentScrollable: Boolean = false,
)

@Composable
private fun InfoCard(
    systemInfo: HomeViewModel.SystemInfo,
    isSimpleMode: Boolean,
    canReadHookType: Boolean,
    isHideZygiskImplement: Boolean,
    isHideMetaModuleImplement: Boolean,
    isHideSeccompStatus: Boolean = false,
    ksudIntegrityStatus: KsudIntegrityStatus = KsudIntegrityStatus.UNKNOWN,
    onYukiZygiskClick: () -> Unit = {},
) {
    var showKsudDialog by remember { mutableStateOf(false) }
    var ksudApkVersion by remember { mutableStateOf<String?>(null) }
    var ksudInstalledVersion by remember { mutableStateOf<String?>(null) }
    var showOriginalKernelRelease by remember(systemInfo.originalKernelRelease) {
        mutableStateOf(false)
    }

    LaunchedEffect(ksudIntegrityStatus) {
        val (apk, installed) = withContext(Dispatchers.IO) {
            KsuCli.getKsudVersionsForUi()
        }
        ksudApkVersion = apk
        ksudInstalledVersion = installed
    }

    val ksudUnknown = stringResource(id = R.string.home_ksud_daemon_unknown)
    val apkVer = ksudApkVersion
    val installedVer = ksudInstalledVersion
    val hasMismatch = ksudIntegrityStatus == KsudIntegrityStatus.MISMATCH ||
        (apkVer != null && installedVer != null && apkVer != installedVer)
    val ksudContent = when {
        apkVer == null && installedVer == null -> ksudUnknown
        installedVer == null -> apkVer ?: ksudUnknown
        apkVer == null -> installedVer
        apkVer == installedVer -> apkVer
        else -> "$installedVer / APK: $apkVer"
    }
    val seccompText = when (systemInfo.seccompStatus) {
        -1 -> stringResource(R.string.seccomp_status_not_supported)
        0 -> stringResource(R.string.seccomp_status_disabled)
        1 -> stringResource(R.string.seccomp_status_strict)
        2 -> stringResource(R.string.seccomp_status_filter)
        else -> stringResource(R.string.seccomp_status_unknown)
    }
    val hookType = remember(canReadHookType) {
        if (canReadHookType) {
            runCatching(Natives::getHookType).getOrNull()?.takeIf(String::isNotBlank)
        } else {
            null
        }
    }
    val patchType = remember(canReadHookType) {
        if (canReadHookType) {
            when (runCatching(Natives::getLoadMode).getOrDefault(Natives.LOAD_MODE_UNKNOWN)) {
                Natives.LOAD_MODE_RAMDISK -> "Ramdisk"
                Natives.LOAD_MODE_IMAGE_PATCH -> "ImgPatch"
                Natives.LOAD_MODE_LATE -> "Lateload"
                else -> null
            }
        } else {
            null
        }
    }
    val workingMode = hookType?.let { hook ->
        patchType?.let { patch -> "$hook | $patch" } ?: hook
    }
    val originalKernelRelease = systemInfo.originalKernelRelease
    val displayedKernelRelease = if (showOriginalKernelRelease && originalKernelRelease != null) {
        originalKernelRelease
    } else {
        systemInfo.kernelRelease
    }
    val entries = buildList {
        add(HomeInfoEntry(
            label = stringResource(R.string.home_kernel),
            content = displayedKernelRelease,
            icon = Icons.Default.Memory,
            contentScrollable = true,
            trailing = originalKernelRelease?.let {
                {
                    YukiIcon(
                        imageVector = if (showOriginalKernelRelease) {
                            Icons.Outlined.AutoFixHigh
                        } else {
                            Icons.Filled.AutoFixHigh
                        },
                        contentDescription = stringResource(
                            if (showOriginalKernelRelease) {
                                R.string.home_kernel_show_effective
                            } else {
                                R.string.home_kernel_show_original
                            }
                        ),
                        modifier = Modifier
                            .size(32.dp)
                            .clip(CircleShape)
                            .clickable {
                                showOriginalKernelRelease = !showOriginalKernelRelease
                            }
                            .padding(4.dp),
                    )
                }
            },
        ))
        if (!isSimpleMode) {
            add(HomeInfoEntry(
                label = stringResource(R.string.home_android_version),
                content = systemInfo.androidVersion,
                icon = Icons.Default.Android,
            ))
        }
        add(HomeInfoEntry(
            label = stringResource(R.string.home_device_model),
            content = systemInfo.deviceModel,
            icon = Icons.Default.PhoneAndroid,
        ))
        add(HomeInfoEntry(
            label = stringResource(R.string.home_manager_version),
            content = "${systemInfo.managerVersion.first} (${systemInfo.managerVersion.second.toInt()}/${Natives.getManagerUapiVersion()})",
            icon = Icons.Default.SettingsSuggest,
        ))
        add(HomeInfoEntry(
            label = stringResource(id = R.string.home_ksud_daemon_title),
            content = ksudContent,
            icon = Icons.Filled.Engineering,
            contentColor = if (hasMismatch) MaterialTheme.colorScheme.error else Color.Unspecified,
            trailing = {
                YukiIcon(
                    imageVector = Icons.Filled.Refresh,
                    contentDescription = stringResource(R.string.home_ksud_daemon_sync),
                    modifier = Modifier
                        .size(36.dp)
                        .clickable { showKsudDialog = true }
                        .padding(4.dp),
                )
            },
        ))
        if (!isSimpleMode && workingMode != null) {
            add(HomeInfoEntry(
                label = stringResource(R.string.home_working_mode),
                content = workingMode,
                icon = Icons.Default.Link,
            ))
        }
        add(HomeInfoEntry(
            label = stringResource(R.string.home_selinux_status),
            content = systemInfo.seLinuxStatus,
            icon = Icons.Default.Security,
        ))
        if (!isHideSeccompStatus) {
            add(HomeInfoEntry(
                label = stringResource(R.string.home_seccomp_status),
                content = seccompText,
                icon = Icons.Default.LocalPolice,
            ))
        }
        if (!isHideZygiskImplement && !isSimpleMode &&
            systemInfo.zygiskImplement.isNotEmpty() &&
            systemInfo.zygiskImplement != ZYGISK_IMPLEMENT_NONE
        ) {
            val isYukiZygisk = systemInfo.zygiskImplement == ZYGISK_IMPLEMENT_BUILTIN
            val zygiskContent = if (systemInfo.zygiskImplement == ZYGISK_IMPLEMENT_ENABLED) {
                stringResource(R.string.home_zygisk_implement_enabled)
            } else {
                systemInfo.zygiskImplement
            }
            add(HomeInfoEntry(
                label = stringResource(R.string.home_zygisk_implement),
                content = zygiskContent,
                iconRes = R.drawable.ms_syringe,
                trailing = if (isYukiZygisk) {
                    {
                        YukiIcon(
                            imageVector = Icons.Filled.Build,
                            contentDescription = stringResource(R.string.settings_yukizygisk),
                            modifier = Modifier
                                .size(36.dp)
                                .clickable(onClick = onYukiZygiskClick)
                                .padding(4.dp),
                        )
                    }
                } else null,
            ))
        }
        if (!isHideMetaModuleImplement && !isSimpleMode && systemInfo.metaModuleImplement != "None") {
            add(HomeInfoEntry(
                label = stringResource(R.string.home_meta_module_implement),
                content = systemInfo.metaModuleImplement,
                icon = Icons.Default.Extension,
            ))
        }
    }

    Column(modifier = Modifier.fillMaxWidth()) {
        entries.forEachIndexed { index, entry ->
            HomeInfoItem(
                label = entry.label,
                content = entry.content,
                icon = entry.icon,
                iconRes = entry.iconRes,
                contentColor = entry.contentColor,
                trailing = entry.trailing,
                contentScrollable = entry.contentScrollable,
                index = index,
                count = entries.size,
            )
        }
    }

    if (showKsudDialog) {
        KsudVersionDialog(
            onDismiss = { showKsudDialog = false },
            onVersionsUpdated = { apk, installed ->
                ksudApkVersion = apk
                ksudInstalledVersion = installed
            }
        )
    }
}

@Composable
private fun KsudVersionDialog(
    onDismiss: () -> Unit,
    onVersionsUpdated: (apk: String?, installed: String?) -> Unit = { _, _ -> }
) {
    val scope = rememberCoroutineScope()
    val context = LocalContext.current
    val resources = LocalResources.current

    var apkVersion by remember { mutableStateOf<String?>(null) }
    var installedVersion by remember { mutableStateOf<String?>(null) }
    var loading by remember { mutableStateOf(true) }
    var syncing by remember { mutableStateOf(false) }

    LaunchedEffect(Unit) {
        loading = true
        val (apk, installed) = KsuCli.getKsudVersionsForUi()
        apkVersion = apk
        installedVersion = installed
        loading = false
    }

    YukiAlertDialog(
        onDismissRequest = { if (!syncing) onDismiss() },
        title = { Text(stringResource(id = R.string.home_ksud_daemon_title)) },
        text = {
            if (loading) {
                Box(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(vertical = 16.dp),
                    contentAlignment = Alignment.Center
                ) {
                    CircularProgressIndicator()
                }
            } else {
                Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    Text(
                        text = stringResource(
                            id = R.string.home_ksud_daemon_apk_version,
                            apkVersion ?: resources.getString(R.string.home_ksud_daemon_unknown)
                        ),
                        style = MaterialTheme.typography.bodyMedium
                    )
                    Text(
                        text = stringResource(
                            id = R.string.home_ksud_daemon_installed_version,
                            installedVersion
                                ?: resources.getString(R.string.home_ksud_daemon_unknown)
                        ),
                        style = MaterialTheme.typography.bodyMedium
                    )
                }
            }
        },
        confirmButton = {
            TextButton(
                onClick = { if (!syncing) onDismiss() }
            ) {
                Text(stringResource(id = R.string.close))
            }
        },
        dismissButton = {
            TextButton(
                enabled = !loading && !syncing,
                onClick = {
                    if (loading || syncing) return@TextButton
                    syncing = true
                    scope.launch {
                        KsuCli.updateKsudDaemonForUi()
                        KsudIntegrity.refresh(context, notifyOnMismatch = false)
                        val (apk, installed) = KsuCli.getKsudVersionsForUi()
                        apkVersion = apk
                        installedVersion = installed
                        onVersionsUpdated(apk, installed)
                        syncing = false
                    }
                }
            ) {
                Text(
                    text = if (syncing)
                        stringResource(id = R.string.home_ksud_daemon_syncing)
                    else
                        stringResource(id = R.string.home_ksud_daemon_sync)
                )
            }
        }
    )
}

fun getManagerVersion(context: Context): Pair<String, Long> {
    val packageInfo = context.packageManager.getPackageInfo(context.packageName, 0)!!
    val versionCode = PackageInfoCompat.getLongVersionCode(packageInfo)
    return Pair(packageInfo.versionName!!, versionCode)
}

@Preview
@Composable
private fun StatusCardPreview() {
    Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
        StatusCard(
            HomeViewModel.SystemStatus(
                isManager = true,
                ksuVersion = 1,
                kernelVersion = KernelVersion(5, 10, 101),
                isRootAvailable = true
            )
        )

        StatusCard(
            HomeViewModel.SystemStatus(
                isManager = true,
                ksuVersion = 10000,
                kernelVersion = KernelVersion(5, 10, 101),
                isRootAvailable = true
            )
        )

        StatusCard(
            HomeViewModel.SystemStatus(
                isManager = false,
                ksuVersion = null,
                kernelVersion = KernelVersion(5, 10, 101),
                isRootAvailable = false
            )
        )

        StatusCard(
            HomeViewModel.SystemStatus(
                isManager = false,
                ksuVersion = null,
                kernelVersion = KernelVersion(4, 10, 101),
                isRootAvailable = false
            )
        )
    }
}

@Preview
@Composable
private fun WarningCardPreview() {
    Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
        WarningCard(message = "Warning message")
        WarningCard(
            message = "Warning message ",
            MaterialTheme.colorScheme.outlineVariant,
            onClick = {})
    }
}
