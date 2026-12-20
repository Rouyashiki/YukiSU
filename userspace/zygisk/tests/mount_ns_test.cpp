#include "userspace/zygisk/daemon/mount_ns.hpp"

#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#if defined(__linux__)
#include <csignal>
#include <fcntl.h>
#include <sched.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

using yukizygisk::mount_ns::collect_module_mount_targets;
using yukizygisk::mount_ns::parse_try_umount_list;

#if defined(__linux__)
namespace {

bool create_empty_file(const std::string &path) {
  const int fd = open(path.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0600);
  if (fd < 0)
    return false;
  close(fd);
  return true;
}

bool wait_child_ok(pid_t pid) {
  int status = 0;
  while (waitpid(pid, &status, 0) < 0) {
    if (errno != EINTR)
      return false;
  }
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

void run_linux_mount_propagation_tests() {
  if (geteuid() != 0) {
    std::puts("SKIP: live mount_ns propagation test requires root");
    return;
  }

  // Guard 1: PID 1's root mount namespace must be rejected with EAGAIN.
  errno = 0;
  const int init_fd = yukizygisk::mount_ns::build_clean_mount_ns_fd(1);
  assert(init_fd < 0 && errno == EAGAIN);

  char tmpl[] = "/tmp/yz-mnt-prop-XXXXXX";
  char *tmpdir_raw = mkdtemp(tmpl);
  assert(tmpdir_raw != nullptr);
  const std::string tmpdir(tmpdir_raw);

  // Isolate all test mounts inside a dedicated child mount namespace so the
  // host mount table is never modified.
  const pid_t runner = fork();
  assert(runner >= 0);
  if (runner == 0) {
    if (unshare(CLONE_NEWNS) != 0)
      _exit(10);
    if (mount(nullptr, "/", nullptr, MS_SLAVE | MS_REC, nullptr) != 0)
      _exit(11);

    // Simulate PID 1's MS_SHARED /data_mirror peer group.
    if (mount("tmpfs", tmpdir.c_str(), "tmpfs", 0, nullptr) != 0)
      _exit(12);
    if (mount(nullptr, tmpdir.c_str(), nullptr, MS_SHARED, nullptr) != 0)
      _exit(13);

    const std::string data_de = tmpdir + "/data_de";
    const std::string sentinel = data_de + "/sentinel";
    const std::string ksu_mod = tmpdir + "/ksu_mod";
    const std::string ksu_payload = ksu_mod + "/payload";
    const std::string late_fuse = tmpdir + "/late_fuse";
    const std::string late_ready = late_fuse + "/ready";

    if (mkdir(data_de.c_str(), 0755) != 0 ||
        mkdir(ksu_mod.c_str(), 0755) != 0 ||
        mkdir(late_fuse.c_str(), 0755) != 0 || !create_empty_file(sentinel))
      _exit(14);
    if (mount("KSU", ksu_mod.c_str(), "tmpfs", 0, nullptr) != 0 ||
        !create_empty_file(ksu_payload))
      _exit(15);

    int ready_pipe[2] = {-1, -1};
    if (pipe2(ready_pipe, O_CLOEXEC) != 0)
      _exit(16);

    // Simulate a Zygote process in its own mount namespace that still shares
    // a peer group on tmpdir (worst-case propagation hazard).
    const pid_t fake_zygote = fork();
    if (fake_zygote < 0)
      _exit(17);
    if (fake_zygote == 0) {
      close(ready_pipe[0]);
      if (unshare(CLONE_NEWNS) != 0)
        _exit(18);
      const uint8_t ok = 1;
      if (write(ready_pipe[1], &ok, 1) != 1)
        _exit(19);
      close(ready_pipe[1]);
      for (;;)
        pause();
    }
    close(ready_pipe[1]);
    uint8_t zready = 0;
    if (read(ready_pipe[0], &zready, 1) != 1 || zready != 1) {
      kill(fake_zygote, SIGKILL);
      (void)wait_child_ok(fake_zygote);
      _exit(20);
    }
    close(ready_pipe[0]);

    const int clean_fd =
        yukizygisk::mount_ns::build_clean_mount_ns_fd(fake_zygote);
    if (clean_fd < 0) {
      kill(fake_zygote, SIGKILL);
      (void)wait_child_ok(fake_zygote);
      _exit(21);
    }

    // App 1 enters clean_mnt_ns, verifies KSU mount is detached, then mimics
    // Android SpecializeCommon() -> isolateAppData() by unsharing and mounting
    // an empty tmpfs over data_de.
    const pid_t app1 = fork();
    if (app1 == 0) {
      if (setns(clean_fd, CLONE_NEWNS) != 0)
        _exit(30);
      if (access(ksu_payload.c_str(), F_OK) == 0 || errno != ENOENT)
        _exit(31);
      if (access(sentinel.c_str(), F_OK) != 0)
        _exit(32);
      if (unshare(CLONE_NEWNS) != 0)
        _exit(33);
      if (mount("tmpfs", data_de.c_str(), "tmpfs", 0, nullptr) != 0)
        _exit(34);
      if (access(sentinel.c_str(), F_OK) == 0)
        _exit(35);
      _exit(0);
    }
    if (!wait_child_ok(app1)) {
      close(clean_fd);
      kill(fake_zygote, SIGKILL);
      (void)wait_child_ok(fake_zygote);
      _exit(22);
    }

    // Outer MS_SHARED namespace must NOT have been overmounted by app1.
    if (access(sentinel.c_str(), F_OK) != 0) {
      close(clean_fd);
      kill(fake_zygote, SIGKILL);
      (void)wait_child_ok(fake_zygote);
      _exit(23);
    }

    // Downward slave propagation from host/vold into clean_mnt_ns must remain
    // functional, while clean_mnt_ns itself still sees data_de/sentinel.
    if (mount("tmpfs", late_fuse.c_str(), "tmpfs", 0, nullptr) != 0 ||
        !create_empty_file(late_ready)) {
      close(clean_fd);
      kill(fake_zygote, SIGKILL);
      (void)wait_child_ok(fake_zygote);
      _exit(24);
    }

    const pid_t app2 = fork();
    if (app2 == 0) {
      if (setns(clean_fd, CLONE_NEWNS) != 0)
        _exit(40);
      if (access(sentinel.c_str(), F_OK) != 0)
        _exit(41);
      if (access(late_ready.c_str(), F_OK) != 0)
        _exit(42);
      _exit(0);
    }
    const bool app2_ok = wait_child_ok(app2);
    close(clean_fd);
    kill(fake_zygote, SIGKILL);
    (void)wait_child_ok(fake_zygote);
    _exit(app2_ok ? 0 : 25);
  }

  const bool ok = wait_child_ok(runner);
  (void)rmdir(tmpdir.c_str());
  assert(ok);
  std::puts("PASS: clean mount_ns PID 1 guard and MS_SLAVE propagation");
}

} // namespace
#endif

int main() {
  // 1. Parse KSU_IOCTL_LIST_TRY_UMOUNT table text.
  const std::string umount_list = "Mount Point\tFlags\n"
                                  "----------\t-----\n"
                                  "/vendor/etc/custom.conf\t2\n"
                                  "/product/app/ExtraMod\t0\n"
                                  "ignored_relative_path\t2\n"
                                  "\n";
  const std::vector<std::string> extra = parse_try_umount_list(umount_list);
  const std::vector<std::string> expected_extra = {
      "/vendor/etc/custom.conf",
      "/product/app/ExtraMod",
  };
  assert(extra == expected_extra);

  // 2. Mixed system, KSU, Magisk, APatch, kpatch, loop, super-option,
  // escaped-path, and extra mount_list entries ordered by descending mnt_id.
  const std::string sample =
      "18 1 254:0 / / ro,relatime shared:1 - ext4 /dev/block/dm-0 ro,seclabel\n"
      "25 18 254:1 / /system ro,relatime shared:2 - ext4 /dev/block/dm-1 ro\n"
      "30 18 7:0 / /apex/com.android.art ro,nodev shared:3 - ext4 "
      "/dev/block/loop0 ro\n"
      "40 18 7:12 / /data/adb/modules rw,relatime shared:4 - ext4 "
      "/dev/block/loop12 rw\n"
      "45 25 0:50 / /system/bin/su ro,relatime shared:5 - tmpfs KSU rw\n"
      "50 25 254:3 /custom /vendor/etc/custom.conf ro,relatime shared:6 - "
      "erofs /dev/block/dm-3 ro\n"
      "52 25 0:52 / /vendor/bin/tool ro,relatime shared:7 - tmpfs kpatch ro\n"
      "55 25 0:53 / /product/etc/conf ro,relatime shared:8 - tmpfs APatch ro\n"
      "58 25 0:54 / /system_ext/bin/m ro,relatime shared:9 - tmpfs magisk ro\n"
      "64 25 7:12 /mod_a/file /system/etc/mod_a.conf ro,relatime shared:11 - "
      "ext4 /dev/block/loop12 ro\n"
      "70 25 254:2 /adb/modules/foo/bar /system/app/Foo\\040App ro,relatime "
      "shared:12 - f2fs /dev/block/dm-2 rw\n"
      "75 25 0:60 / /system/fonts ro,relatime shared:13 - overlay overlay "
      "ro,lowerdir=/data/adb/modules/font/system/fonts:/system/fonts\n"
      "80 18 254:2 /data/adb/ksu /data/adb/ksu rw,relatime shared:14 - f2fs "
      "/dev/block/dm-2 rw\n"
      "90 18 0:70 / /storage/emulated rw,nosuid,nodev master:15 - fuse "
      "/dev/fuse rw\n"
      "malformed line without separator\n"
      "badid 18 0:1 / /data/adb/bad ro - tmpfs KSU ro\n"
      "\n";

  const std::vector<std::string> targets =
      collect_module_mount_targets(sample, extra);
  const std::vector<std::string> expected = {
      "/data/adb/ksu",          // mnt_id 80
      "/system/fonts",          // mnt_id 75 (super_opts /data/adb/modules)
      "/system/app/Foo App",    // mnt_id 70 (root /adb/modules + \040 unescape)
      "/system/etc/mod_a.conf", // mnt_id 64 (KSU loop12 source)
      "/system_ext/bin/m",      // mnt_id 58 (magisk)
      "/product/etc/conf",      // mnt_id 55 (APatch)
      "/vendor/bin/tool",       // mnt_id 52 (kpatch)
      "/vendor/etc/custom.conf", // mnt_id 50 (extra mount_list entry)
      "/system/bin/su",          // mnt_id 45 (KSU)
      "/data/adb/modules",       // mnt_id 40 (/data/adb/ target)
  };
  assert(targets == expected);

  // 3. Clean system with only stock mounts yields an empty list.
  const std::string clean_only =
      "18 1 254:0 / / ro,relatime shared:1 - ext4 /dev/block/dm-0 ro\n"
      "30 18 7:0 / /apex/com.android.art ro,nodev shared:3 - ext4 "
      "/dev/block/loop0 ro\n"
      "90 18 0:70 / /storage/emulated rw,nosuid,nodev master:15 - fuse "
      "/dev/fuse rw\n";
  assert(collect_module_mount_targets(clean_only, extra).empty());

  // 4. Component boundaries for /adb, /data/adb, source, super_opts, and
  // octal escape validation (\040 valid, \000 and \400 left literal).
  const std::string boundaries =
      "110 18 254:1 /adb /mnt/exact_adb ro - ext4 /dev/block/dm-1 ro\n"
      "111 18 254:1 /data/adb /mnt/exact_data_adb ro - ext4 /dev/block/dm-1 "
      "ro\n"
      "112 18 254:1 /adb_other /mnt/keep_adb_other ro - ext4 /dev/block/dm-1 "
      "ro\n"
      "113 18 254:1 /data/adb2 /mnt/keep_data_adb2 ro - ext4 /dev/block/dm-1 "
      "ro\n"
      "114 18 254:1 / /mnt/src_adb ro - ext4 /data/adb/img rw\n"
      "115 18 254:1 / /mnt/keep_super ro - overlay overlay "
      "ro,lowerdir=/data/adb2/x:/adb_other/y,foo=/tmp/adb\n"
      "116 18 254:1 / /mnt/super_upper ro - overlay overlay "
      "ro,upperdir=/data/adb/x\n"
      "117 18 254:1 /adb/m /mnt/esc\\040a\\000b\\400c ro - ext4 "
      "/dev/block/dm-1 ro\n";
  const std::vector<std::string> boundaries_expected = {
      "/mnt/esc a\\000b\\400c", "/mnt/super_upper", "/mnt/src_adb",
      "/mnt/exact_data_adb",    "/mnt/exact_adb",
  };
  assert(collect_module_mount_targets(boundaries, {}) == boundaries_expected);

  std::puts("PASS: clean mount_ns mountinfo and mount_list target collection");
#if defined(__linux__)
  run_linux_mount_propagation_tests();
#endif
  return 0;
}
