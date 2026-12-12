# Soft reboot

Choose **Soft restart** in the Manager's reboot menu or run `ksud soft-reboot` as root.
This restarts Android userspace and applies pending changes to the modules you
installed, updated, removed, enabled or disabled. The kernel keeps running and
YukiSU stays loaded even in late-load mode.

The command returns once `ksud` accepts the request. Use `ksud soft-reboot-status --json`
to check availability, the reason a request is blocked, or the last result.

## Boot stages

1. `ksud` resets the boot state and runs the `emulated-soft-reboot` cleanup scripts.
2. It stops Android services, waits for them to exit and cleans up module mounts.
3. It reruns `post-fs-data` to apply module changes, load `sepolicy.rule`, run
   `post-fs-data.sh` and load `system.prop`. Built-in Kagami or an external
   metamodule's `metamount.sh` mounts the modules before `post-mount.sh` runs.
4. It starts Android services and launches `service.sh`. Once `sys.boot_completed`
   returns to `1`, it launches `boot-completed.sh`. Both scripts run asynchronously.

Android `init` keeps running. Changes to [module preinit](module-preinit.md) and
`init.rc` injection require a full reboot. Previously loaded SELinux rules remain
in effect even if the module that supplied them is removed.

## emulated-soft-reboot.sh

Place `emulated-soft-reboot.sh` in the module root to stop a daemon or release
resources before Android services stop. The scripts run in the global mount
namespace with the usual module environment and BusyBox `ash` standalone mode.

### Script order

1. Executable scripts in `/data/adb/emulated-soft-reboot.d/`
2. The enabled metamodule's `emulated-soft-reboot.sh`
3. `emulated-soft-reboot.sh` in each enabled regular module that is not marked for removal

All three groups share **5 seconds** of waiting time. Once the deadline passes,
`ksud` leaves running scripts alone and starts the remaining scripts without
waiting for them to finish. It then invokes the Lua plugin callback
`emulated_soft_reboot` with a separate timeout.
