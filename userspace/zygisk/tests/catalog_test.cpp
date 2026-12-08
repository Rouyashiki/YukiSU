#include "userspace/zygisk/daemon/catalog.hpp"
#include "userspace/zygisk/daemon/crash_monitor.hpp"

#include <cassert>
#include <cerrno>
#include <ctime>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;
using yukizygisk::catalog::Catalog;
using yukizygisk::catalog::Entry;

namespace {

constexpr char kBootId[] = "11111111-2222-4333-8444-555555555555";

void write_bytes(const fs::path &path, const std::string &contents,
                 mode_t mode = 0644, uid_t uid = 0) {
  fs::create_directories(path.parent_path());
  const int fd =
      open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
  assert(fd >= 0);
  if (!contents.empty()) {
    assert(write(fd, contents.data(), contents.size()) ==
           static_cast<ssize_t>(contents.size()));
  }
  assert(fchmod(fd, mode) == 0);
  assert(fchown(fd, uid, 0) == 0);
  assert(close(fd) == 0);
}

void atomic_swap_module_dir(const fs::path &staged, const fs::path &live,
                            const fs::path &trash_slot) {
  fs::create_directories(trash_slot.parent_path());
  if (fs::exists(live))
    fs::rename(live, trash_slot);
  fs::rename(staged, live);
}

int open_lock_file(const fs::path &path) {
  const int fd =
      open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  assert(fd >= 0);
  return fd;
}

Entry make_zygisk_entry(const std::string &id, const fs::path &modules_dir) {
  Entry entry;
  entry.kind = 1;
  entry.id = id;
  entry.library = (modules_dir / id / "zygisk/arm64-v8a.so").string();
  return entry;
}

Entry make_native_entry(const std::string &id, uint32_t target_type,
                        const std::string &target, bool companion,
                        const fs::path &modules_dir) {
  Entry entry;
  entry.kind = 2;
  entry.id = id;
  entry.target_type = target_type;
  entry.target = target;
  entry.has_companion = companion;
  entry.library = (modules_dir / id / "zygisk/arm64-v8a.so").string();
  entry.manifest = (modules_dir / id / "zn_modules.txt").string();
  return entry;
}

void assert_slot_sequence(const std::vector<Entry> &entries,
                          const std::vector<std::string> &expected_ids,
                          const std::vector<uint32_t> &expected_kinds) {
  assert(entries.size() == expected_ids.size());
  assert(entries.size() == expected_kinds.size());
  for (size_t i = 0; i < entries.size(); ++i) {
    assert(entries[i].id == expected_ids[i]);
    assert(entries[i].kind == expected_kinds[i]);
  }
}

void test_hot_install_and_isolation(const fs::path &base) {
  const fs::path state_dir = base / "state";
  const fs::path modules_dir = base / "modules";
  const fs::path staging_dir = base / "modules_update";
  const fs::path trash_dir = base / "trash";
  fs::create_directories(state_dir);
  assert(chmod(state_dir.c_str(), 0700) == 0);

  const std::string fusehide_bytes_v237 = "ELF-fusehide-identical-payload-v237";
  const std::string lsposed_bytes_v1 = "ELF-lsposed-payload-v1";
  const std::string lsposed_manifest_v1 =
      "path=/system_ext/bin/hyos_spawner zygisk/arm64-v8a.so companion\n"
      "name=dex2oat64 zygisk/arm64-v8a.so\n";
  const std::string hosts_bytes_v1 = "ELF-hostsredirect-v1";
  const std::string hosts_manifest_v1 =
      "path=/system/bin/netd zygisk/arm64-v8a.so companion\n";

  write_bytes(modules_dir / "zygisk_fusehide/zygisk/arm64-v8a.so",
              fusehide_bytes_v237);
  write_bytes(modules_dir / "zygisk_lsposed/zygisk/arm64-v8a.so",
              lsposed_bytes_v1);
  write_bytes(modules_dir / "zygisk_lsposed/zn_modules.txt",
              lsposed_manifest_v1);
  write_bytes(modules_dir / "hostsredirect/zygisk/arm64-v8a.so",
              hosts_bytes_v1);
  write_bytes(modules_dir / "hostsredirect/zn_modules.txt", hosts_manifest_v1);

  std::vector<Entry> initial{
      make_zygisk_entry("zygisk_fusehide", modules_dir),
      make_zygisk_entry("zygisk_lsposed", modules_dir),
      make_native_entry("zygisk_lsposed", 1, "/system_ext/bin/hyos_spawner",
                        true, modules_dir),
      make_native_entry("zygisk_lsposed", 2, "dex2oat64", false, modules_dir),
      make_native_entry("hostsredirect", 1, "/system/bin/netd", true,
                        modules_dir),
  };

  const int lock_fd = open_lock_file(base / "daemon64.lock");
  Catalog catalog;
  assert(catalog.initialize(state_dir.string(), 2, kBootId, lock_fd, false,
                            &initial));
  assert(!catalog.frozen() && !catalog.reboot_required());
  assert(catalog.publish());
  assert(catalog.frozen() && !catalog.reboot_required());

  const std::string fusehide_lib =
      (modules_dir / "zygisk_fusehide/zygisk/arm64-v8a.so").string();
  const std::string lsposed_lib =
      (modules_dir / "zygisk_lsposed/zygisk/arm64-v8a.so").string();
  const std::string hosts_lib =
      (modules_dir / "hostsredirect/zygisk/arm64-v8a.so").string();

  struct stat old_fusehide_st{};
  assert(stat(fusehide_lib.c_str(), &old_fusehide_st) == 0);

  // 1. Hot-install v237 -> v239: identical SHA-256 bytes, brand-new inode.
  write_bytes(staging_dir / "zygisk_fusehide_v239/zygisk/arm64-v8a.so",
              fusehide_bytes_v237);
  atomic_swap_module_dir(staging_dir / "zygisk_fusehide_v239",
                         modules_dir / "zygisk_fusehide",
                         trash_dir / "fusehide.1");

  struct stat new_fusehide_st{};
  assert(stat(fusehide_lib.c_str(), &new_fusehide_st) == 0);
  assert(new_fusehide_st.st_ino != old_fusehide_st.st_ino);

  bool id_changed = false;
  bool content_changed = false;
  const std::string fusehide_sha_v237 =
      yukizygisk::catalog::sha256(fusehide_bytes_v237);
  assert(catalog.observe_library_image(fusehide_lib, new_fusehide_st,
                                       fusehide_sha_v237, true, &id_changed,
                                       &content_changed));
  assert(id_changed && !content_changed);
  assert(!catalog.reboot_required() && catalog.publish());

  // Fast-path repeat observation on the refreshed inode reports no change.
  assert(catalog.observe_library_image(fusehide_lib, new_fusehide_st,
                                       fusehide_sha_v237, true, &id_changed,
                                       &content_changed));
  assert(!id_changed && !content_changed);

  // Sibling modules remain completely healthy.
  struct stat lsposed_st{};
  assert(stat(lsposed_lib.c_str(), &lsposed_st) == 0);
  assert(catalog.observe_library_image(
      lsposed_lib, lsposed_st, yukizygisk::catalog::sha256(lsposed_bytes_v1),
      true, &id_changed, &content_changed));
  assert(!id_changed && !content_changed);

  // 2. Single-module fault isolation: corrupt/non-root/missing module never
  // poisons global reboot_required_.
  write_bytes(staging_dir / "zygisk_fusehide_bad_uid/zygisk/arm64-v8a.so",
              fusehide_bytes_v237, 0644, 10000);
  atomic_swap_module_dir(staging_dir / "zygisk_fusehide_bad_uid",
                         modules_dir / "zygisk_fusehide",
                         trash_dir / "fusehide.2");
  struct stat bad_uid_st{};
  assert(stat(fusehide_lib.c_str(), &bad_uid_st) == 0);
  assert(!catalog.observe_library_image(fusehide_lib, bad_uid_st,
                                        fusehide_sha_v237, true, &id_changed,
                                        &content_changed));
  assert(errno == EACCES);
  assert(catalog.error() == 0);
  assert(!catalog.reboot_required() && catalog.publish());

  assert(unlink(fusehide_lib.c_str()) == 0);
  const int missing_fd = open(fusehide_lib.c_str(), O_RDONLY | O_CLOEXEC);
  assert(missing_fd < 0);
  assert(!catalog.validate_library_fd(fusehide_lib, missing_fd));
  assert(catalog.error() == 0);
  assert(!catalog.reboot_required() && catalog.publish());

  // Other modules still load and publish normally while fusehide is broken.
  struct stat hosts_st{};
  assert(stat(hosts_lib.c_str(), &hosts_st) == 0);
  assert(catalog.observe_library_image(
      hosts_lib, hosts_st, yukizygisk::catalog::sha256(hosts_bytes_v1), true,
      &id_changed, &content_changed));
  assert(catalog.error() == 0);
  assert(!catalog.reboot_required() && catalog.publish());

  // 3. Hot-update with new bytes + hot-install brand-new kind==1 module via
  // Catalog::replace(), preserving slots 0..4 and appending slot 5.
  const std::string fusehide_bytes_v240 =
      "ELF-fusehide-updated-payload-v240-new-code";
  const std::string lsposed_bytes_v2 = "ELF-lsposed-payload-v2-updated";
  const std::string new_mod_bytes = "ELF-brand-new-hot-installed-zygisk-module";

  write_bytes(staging_dir / "zygisk_fusehide_v240/zygisk/arm64-v8a.so",
              fusehide_bytes_v240);
  atomic_swap_module_dir(staging_dir / "zygisk_fusehide_v240",
                         modules_dir / "zygisk_fusehide",
                         trash_dir / "fusehide.3");

  write_bytes(staging_dir / "zygisk_lsposed_v2/zygisk/arm64-v8a.so",
              lsposed_bytes_v2);
  write_bytes(staging_dir / "zygisk_lsposed_v2/zn_modules.txt",
              lsposed_manifest_v1);
  atomic_swap_module_dir(staging_dir / "zygisk_lsposed_v2",
                         modules_dir / "zygisk_lsposed",
                         trash_dir / "lsposed.1");

  write_bytes(modules_dir / "new_hot_zygisk/zygisk/arm64-v8a.so",
              new_mod_bytes);
  write_bytes(modules_dir / "new_hot_native/zygisk/arm64-v8a.so",
              "ELF-new-native-deferred-until-reboot");
  write_bytes(modules_dir / "new_hot_native/zn_modules.txt",
              "name=surfaceflinger zygisk/arm64-v8a.so\n");
  write_bytes(modules_dir / "broken_unowned/zygisk/arm64-v8a.so",
              "ELF-untrusted-owner", 0644, 10000);

  // Feed entries in reversed/shuffled scan order to verify slot immutability.
  const std::vector<Entry> scan_template{
      make_native_entry("new_hot_native", 2, "surfaceflinger", false,
                        modules_dir),
      make_zygisk_entry("broken_unowned", modules_dir),
      make_zygisk_entry("new_hot_zygisk", modules_dir),
      make_native_entry("hostsredirect", 1, "/system/bin/netd", true,
                        modules_dir),
      make_native_entry("zygisk_lsposed", 2, "dex2oat64", false, modules_dir),
      make_native_entry("zygisk_lsposed", 1, "/system_ext/bin/hyos_spawner",
                        true, modules_dir),
      make_zygisk_entry("zygisk_lsposed", modules_dir),
      make_zygisk_entry("zygisk_fusehide", modules_dir),
  };

  // If persisting a newly appended slot fails, replace() must not expose the
  // unpersisted slot and must keep catalog.error() == 0 for existing slots.
  assert(chmod(state_dir.c_str(), 0755) == 0);
  std::vector<Entry> failed_append = scan_template;
  std::vector<std::string> changed_libs;
  assert(!catalog.replace(&failed_append, &changed_libs));
  assert(errno == EACCES);
  assert(catalog.error() == 0 && !catalog.reboot_required() &&
         catalog.publish());
  assert_slot_sequence(failed_append,
                       {"zygisk_fusehide", "zygisk_lsposed", "zygisk_lsposed",
                        "zygisk_lsposed", "hostsredirect"},
                       {1, 1, 2, 2, 2});
  assert(chmod(state_dir.c_str(), 0700) == 0);

  std::vector<Entry> rescanned = scan_template;
  assert(catalog.replace(&rescanned, &changed_libs));
  assert(catalog.error() == 0 && !catalog.reboot_required() &&
         catalog.publish());
  assert_slot_sequence(rescanned,
                       {"zygisk_fusehide", "zygisk_lsposed", "zygisk_lsposed",
                        "zygisk_lsposed", "hostsredirect", "new_hot_zygisk"},
                       {1, 1, 2, 2, 2, 1});
  assert(changed_libs.size() == 2);

  // 4. Daemon restart recovery (including when one module was toggled disabled
  // in Manager mid-boot so scan_modules omitted it, while its files remain).
  std::vector<Entry> restart_scan{
      make_zygisk_entry("new_hot_zygisk", modules_dir),
      make_native_entry("hostsredirect", 1, "/system/bin/netd", true,
                        modules_dir),
      make_native_entry("zygisk_lsposed", 2, "dex2oat64", false, modules_dir),
      make_native_entry("zygisk_lsposed", 1, "/system_ext/bin/hyos_spawner",
                        true, modules_dir),
      make_zygisk_entry("zygisk_lsposed", modules_dir),
  };
  Catalog recovered;
  assert(recovered.initialize(state_dir.string(), 2, kBootId, lock_fd, true,
                              &restart_scan));
  assert(recovered.frozen() && !recovered.reboot_required());
  assert(recovered.publish());
  assert_slot_sequence(restart_scan,
                       {"zygisk_fusehide", "zygisk_lsposed", "zygisk_lsposed",
                        "zygisk_lsposed", "hostsredirect", "new_hot_zygisk"},
                       {1, 1, 2, 2, 2, 1});

  // 5. Recovery tamper protection: permanently deleting a published slot on
  // disk when live consumers exist must still fail closed with ESTALE.
  assert(unlink(fusehide_lib.c_str()) == 0);
  std::vector<Entry> missing_slot_scan = restart_scan;
  missing_slot_scan.erase(missing_slot_scan.begin());
  Catalog tampered;
  assert(!tampered.initialize(state_dir.string(), 2, kBootId, lock_fd, true,
                              &missing_slot_scan));
  assert(errno == ESTALE && tampered.reboot_required());
  assert(!tampered.publish() && tampered.reboot_required());

  close(lock_fd);
}

void test_crash_monitor_refresh_identity(const fs::path &base) {
  const fs::path state_dir = base / "crash_state";
  const fs::path dumps_dir = base / "dumps";
  const fs::path staging_dir = base / "crash_staging";
  const fs::path trash_dir = base / "crash_trash";
  fs::create_directories(state_dir);
  fs::create_directories(dumps_dir);
  assert(chmod(state_dir.c_str(), 0700) == 0);
  write_bytes(state_dir / "boot_id",
              std::string(yukizygisk::crash::boot_id()) + "\n", 0600);

  // parse_tombstone attributes frames rooted under /data/adb/modules/<id>/...
  const fs::path mod_root = fs::path("/data/adb/modules") /
                            ("yz_catalog_test_" + std::to_string(getpid()));
  fs::remove_all(mod_root);
  const fs::path lib_path = mod_root / "zygisk/arm64-v8a.so";
  write_bytes(lib_path, "ELF-v1-before-hot-install");

  yukizygisk::crash::Monitor monitor(dumps_dir.string());
  monitor.set_modules(
      {{mod_root.filename().string(), lib_path.string(), {}, true}});
  monitor.start(state_dir.string(), 2);
  monitor.set_protection_enabled(true);

  // Swap module directory to change the .so inode, then refresh identity.
  write_bytes(staging_dir / "next/zygisk/arm64-v8a.so",
              "ELF-v2-after-hot-install");
  atomic_swap_module_dir(staging_dir / "next", mod_root, trash_dir / "old");
  monitor.refresh_module_identity(lib_path.string());

  const std::string tombstone = "ABI: 'arm64'\n"
                                "Timestamp: 2026-12-08 16:00:00+0800\n"
                                "Cmdline: system_server\n"
                                "pid: 5100, tid: 5100, ppid: 2200, name: "
                                "system_server  >>> system_server <<<\n"
                                "uid: 1000\n"
                                "signal 11 (SIGSEGV), code 1 (SEGV_MAPERR)\n"
                                "backtrace:\n"
                                "    #00 pc 0000000000001234 " +
                                lib_path.string() + "\n\n";
  write_bytes(dumps_dir / "tombstone_01", tombstone, 0640, 1058);

  timespec now{};
  assert(clock_gettime(CLOCK_BOOTTIME, &now) == 0);
  yz_zygote_exit_event exit_ev{};
  exit_ev.event.type = YZ_EV_ZYGOTE_EXIT;
  exit_ev.event.pid = 2200;
  exit_ev.event.appid = 9;
  exit_ev.generation = 3;
  exit_ev.abi = 2;
  exit_ev.start_boottime = 1;
  exit_ev.observed_boottime =
      static_cast<uint64_t>(now.tv_sec) * 1000000000ULL +
      static_cast<uint64_t>(now.tv_nsec);

  monitor.drain();
  monitor.on_exit(exit_ev);
  assert(monitor.suspended(mod_root.filename().string()));

  fs::remove_all(mod_root);
}

} // namespace

int main() {
  assert(geteuid() == 0);
  char temp_template[] = "/tmp/yz-catalog-test-XXXXXX";
  const char *created = mkdtemp(temp_template);
  assert(created != nullptr);
  const fs::path base(created);

  test_hot_install_and_isolation(base);
  test_crash_monitor_refresh_identity(base);

  fs::remove_all(base);
  std::cout << "PASS: catalog hot-install inode/content refresh, tail append, "
               "single-module fault isolation, restart recovery and crash "
               "identity refresh\n";
  return 0;
}
