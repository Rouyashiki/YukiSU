# 软重启

在管理器的重启菜单中选择**软重启**，或以 root 身份运行 `ksud soft-reboot`。
Android 用户空间重启后，模块的安装、更新、卸载和启停变更会生效。
内核会继续运行，即使在 late-load 模式下，YukiSU 也会保持加载。

`ksud` 接受请求后，命令就会返回。运行 `ksud soft-reboot-status --json`
可以查看软重启是否可用、不可用的原因以及上次执行结果。

## 启动流程

1. `ksud` 重置启动状态，执行 `emulated-soft-reboot` 阶段的清理脚本。
2. 停止 Android 服务，等待服务退出，再清理模块挂载。
3. 重新执行 `post-fs-data`，应用模块变更、加载 `sepolicy.rule`、执行
   `post-fs-data.sh` 并加载 `system.prop`。内置 Kagami 或外部元模块的
   `metamount.sh` 完成挂载后，再执行 `post-mount.sh`。
4. 启动 Android 服务并异步执行 `service.sh`。等到 `sys.boot_completed`
   恢复为 `1`，再异步执行 `boot-completed.sh`。

Android 的 `init` 会继续运行，[模块 preinit](module-preinit.md) 和 `init.rc`
注入的改动需要完整重启才能生效。即使卸载模块，此前加载的 SELinux 规则也会保留。

## emulated-soft-reboot.sh

在模块根目录放置 `emulated-soft-reboot.sh`，可以在 Android 服务停止前关闭守护进程或释放资源。
这些脚本在全局挂载命名空间中运行，使用常规的模块脚本环境变量和 BusyBox `ash` 独立模式。

### 脚本启动顺序

1. `/data/adb/emulated-soft-reboot.d/` 目录中的可执行脚本
2. 已启用元模块的 `emulated-soft-reboot.sh`
3. 普通模块的 `emulated-soft-reboot.sh`，跳过已停用或标记为移除的模块

三组脚本共用 **5 秒** 的等待时间。超时后，已启动的脚本可以继续运行，
`ksud` 仍会启动剩余脚本，但不再等待它们结束。随后执行的 Lua 插件回调
`emulated_soft_reboot` 单独计时。
