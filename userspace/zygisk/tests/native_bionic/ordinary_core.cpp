// Include the complete production translation unit to drive its internal module
// ownership and ABI callbacks without an ART process or kernel daemon.
// NOLINTNEXTLINE(bugprone-suspicious-include)
#include "core.cpp"
#include "handoff_control.hpp"
#include <cassert>
#include <cstdarg>
#include <cstdlib>
#include <sched.h>
#include <sys/wait.h>
#include <vector>

namespace {
unsigned patch_number;
} // namespace

extern "C" uint8_t __wrap_yz_patch_text_checked(uintptr_t, const void *,
                                                const void *, unsigned) {
  ++patch_number;
  return 0;
}

extern "C" void yz_jni_entry_0();
extern "C" void *g_yz_jni_targets[];
extern "C" pid_t __real_fork();
void fixture_quiesce_unused_hooks();
void fixture_exempt_fds();
void fixture_snapshot_fds();
int fixture_dependency_directory(const char *path);
void fixture_sanitize_fds(bool app);
void exercise_exit_cleanup();

extern "C" void __wrap_yz_log(uint8_t, const char *format, ...) {
  va_list args;
  va_start(args, format);
  vfprintf(stderr, format, args);
  va_end(args);
  fputc('\n', stderr);
}

namespace {
IntegrationControl *control;
extern "C" int __cxa_atexit(void (*)(void *), void *, void *);

void foreign_exit_count(void *count) { ++*static_cast<unsigned *>(count); }
int exercise_exit_lifecycle(const char *directory) {
  using namespace yukizygisk;
  exercise_exit_cleanup();
  char path[4096];
  snprintf(path, sizeof(path), "%s/libintegration_missing.so", directory);
  const auto constructors = control->module_constructors;
  const auto finalizers = control->module_finalizers;
  const auto patches = patch_number;
  const auto *registration = reinterpret_cast<const void *>(
      reinterpret_cast<uintptr_t>(__cxa_atexit) & ~uintptr_t{1});
  const auto *finalization = reinterpret_cast<const void *>(
      reinterpret_cast<uintptr_t>(__cxa_finalize) & ~uintptr_t{1});
  uint8_t saved_register[16], saved_finalize[16];
  memcpy(saved_register, registration, sizeof(saved_register));
  memcpy(saved_finalize, finalization, sizeof(saved_finalize));
  const auto load = [&] {
    linker::Library library;
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    assert(fd >= 0 && library.open(fd, path, -1, true, false, false));
    close(fd);
    return library;
  };
  for (int repeat = 0; repeat != 3; ++repeat) {
    auto library = load();
    assert(library.close());
  }
  assert(control->module_constructors == constructors + 3 &&
         control->module_finalizers == finalizers + 3);
  assert(yukilinker::bionic::compact_exit_handlers().status ==
         YUKILINKER_C_BIONIC_EXIT_COMPLETE);

  auto library = load();
  unsigned foreign = 0;
  assert(__cxa_atexit(foreign_exit_count, &foreign, &foreign) == 0);
  int channels[2];
  assert(pipe(channels) == 0);
  pthread_t thread;
  assert(pthread_create(
             &thread, nullptr,
             [](void *opaque) -> void * {
               char byte;
               assert(read(*static_cast<int *>(opaque), &byte, 1) == 1);
               return nullptr;
             },
             &channels[0]) == 0);
  // Specialization can start a thread before post callbacks. Closing its last
  // image and compacting exit entries must remain safe with that thread alive.
  assert(library.retained());
  assert(library.close());
  assert(yukilinker::bionic::compact_exit_handlers().status ==
         YUKILINKER_C_BIONIC_EXIT_COMPLETE);
  assert(control->module_constructors == constructors + 4 &&
         control->module_finalizers == finalizers + 4);
  __cxa_finalize(&foreign);
  assert(foreign == 1 && patch_number == patches);
  assert(memcmp(saved_register, registration, sizeof(saved_register)) == 0 &&
         memcmp(saved_finalize, finalization, sizeof(saved_finalize)) == 0);
  assert(write(channels[1], "x", 1) == 1 && pthread_join(thread, nullptr) == 0);
  close(channels[0]);
  close(channels[1]);
  control->module_constructors = constructors;
  control->module_finalizers = finalizers;
  puts("PASS production exit lifecycle: foreign registration, live thread, "
       "finalizers and no libc entry patches");
  return 0;
}
yukiplt::OriginalSlot<int (*)()> original;
int replacement() { return original.load()() + 7; }
int fork_fixture() { return yukizygisk::connector::fork_process(__real_fork); }
int retire_fixture(void *) {
  // An unrelated live Core key must still defer retirement after SDK shutdown.
  pthread_key_t retained_key;
  assert(pthread_key_create(&retained_key, nullptr) == 0);
  zygisk_self_destruct(nullptr, false);
  assert(g_core_retiring && !yukilinker::core::runtime_closed() &&
         !yukizygisk::linker::ready());
  assert(pthread_key_delete(retained_key) == 0);
  zygisk_self_destruct(nullptr, false);
  return -1;
}
void reuse_fd(int fd, const char *path) {
  assert(fcntl(fd, F_GETFD) == -1 && errno == EBADF);
  const int replacement = open(path, O_RDONLY | O_CLOEXEC);
  assert(replacement >= 0);
  if (replacement != fd) {
    assert(dup2(replacement, fd) == fd);
    close(replacement);
  }
}
void run_pre(bool app) {
  jint uid = app ? 10000 : 1000, gid = uid, flags = 0, mount = 0;
  jintArray gids = nullptr;
  if (app) {
    jobjectArray limits = nullptr;
    jstring text = nullptr;
    zygisk::AppSpecializeArgs args{uid,   gid,  gids, flags, limits,
                                   mount, text, text, text,  text};
    zygisk_run_app_pre(&args);
  } else {
    jlong permitted = 0, effective = 0;
    zygisk::ServerSpecializeArgs args{uid,   gid,       gids,
                                      flags, permitted, effective};
    zygisk_run_server_pre(&args);
  }
}
int exercise_adapter(const char *directory) {
  using namespace yukizygisk;
  yukiconnector::stealth::ExternalScope external;
  assert(external);
  // The anonymous Core cannot see this registered host provider on its own.
  assert(dlsym(RTLD_DEFAULT, "integration_system_probe") == nullptr);
  dlerror();
  fixture_snapshot_fds();
  char path[4096];
  snprintf(path, sizeof(path), "%s/libintegration_private.so", directory);
  const int fd = open(path, O_RDONLY | O_CLOEXEC);
  assert(fd >= 0);
  const int dependencies = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  assert(dependencies >= 0);
  linker::Library library;
  assert(library.open(fd, path, dependencies, true, false, false));
  close(dependencies);
  close(fd);
  assert(library.is_private());
  const int retained_directory = fixture_dependency_directory(directory);
  run_pre(false);
  fixture_sanitize_fds(false);
  char alias_directory[4096];
  const int directory_length =
      snprintf(alias_directory, sizeof(alias_directory), "%s/fd-reuse-XXXXXX",
               directory);
  assert(directory_length > 0 &&
         static_cast<size_t>(directory_length) < sizeof(alias_directory));
  assert(mkdtemp(alias_directory));
  char alias[4096];
  const int alias_length = snprintf(
      alias, sizeof(alias), "%s/libintegration_fd_alias.so", alias_directory);
  assert(alias_length > 0 && static_cast<size_t>(alias_length) < sizeof(alias));
  assert(symlink(path, alias) == 0);
  reuse_fd(retained_directory, alias_directory);
  auto open_module =
      reinterpret_cast<int (*)(const char *)>(library.symbol("module_open"));
  assert(open_module);
  {
    linker::Execution execution(library);
    assert(execution && !open_module("libintegration_fd_alias.so"));
  }
  {
    const auto images = linker::private_images();
    assert(images && images.value().size() == 2);
  }
  auto probe = reinterpret_cast<int (*)()>(library.symbol("module_probe"));
  auto call = reinterpret_cast<int (*)()>(library.symbol("module_pid"));
  auto fork_module = reinterpret_cast<int (*)()>(library.symbol("module_fork"));
  auto thread =
      reinterpret_cast<void *(*)(void *)>(library.symbol("module_thread"));
  assert(probe && call && fork_module && thread);
  unsigned running = 1;
  pthread_t worker;
  {
    linker::Execution execution(library);
    assert(execution && probe() && call() == getpid());
    assert(fork_module() == 0);
    assert(pthread_create(&worker, nullptr, thread, &running) == 0);
    while (!__atomic_load_n(&control->worker_ready, __ATOMIC_ACQUIRE))
      sched_yield();
    {
      yukiconnector::stealth::Operation operation;
      assert(operation);
      auto result = linker::private_image(reinterpret_cast<void *>(probe));
      assert(result);
      auto pin = std::move(result.value());
      assert(pin && pin->named.image.instance_token);
      assert(yukiconnector::stealth::capture_maps().ok());
      const yukiplt::HookRequest request{"getpid",
                                         reinterpret_cast<void *>(replacement),
                                         original.output_address()};
      yukiplt::SlotReport slot;
      yukiplt::OperationDiagnostic diagnostic;
      auto hooked =
          linker::hook_batch(yukiconnector::stealth::maps_cache(), pin->named,
                             &request, 1, &slot, &diagnostic);
      assert(hooked.ok() && call() == getpid() + 7);
      assert(
          yukiconnector::stealth::unhook(hooked.handle, &slot, 1, &diagnostic)
              .ok());
      assert(call() == getpid());
      assert(!library.close() && library.retained());
      assert(probe());
    }
  }
  assert(!library.close() && control->module_finalizers == 0);
  __atomic_store_n(&running, 0U, __ATOMIC_RELEASE);
  assert(pthread_join(worker, nullptr) == 0);
  assert(control->thread_destructors == 1);
  assert(library.close() && library.close());
  assert(fcntl(retained_directory, F_GETFD) >= 0);
  close(retained_directory);
  assert(unlink(alias) == 0 && rmdir(alias_directory) == 0);
  assert(control->module_constructors == 1 && control->module_finalizers == 1);
  fixture_snapshot_fds();
  snprintf(path, sizeof(path), "%s/libintegration_emutls.so", directory);
  const int fallback_fd = open(path, O_RDONLY | O_CLOEXEC);
  assert(fallback_fd >= 0);
  const int fallback_directory =
      open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  assert(fallback_directory >= 0);
  linker::Library fallback;
  assert(
      fallback.open(fallback_fd, path, fallback_directory, true, false, true));
  close(fallback_directory);
  close(fallback_fd);
  const int fallback_retained = fixture_dependency_directory(directory);
  run_pre(true);
  fixture_sanitize_fds(true);
  reuse_fd(fallback_retained, "/dev/null");
  assert(!fallback.is_private() && fallback.symbol("module_pid"));
  assert(fallback.close());
  assert(fcntl(fallback_retained, F_GETFD) >= 0);
  close(fallback_retained);
  snprintf(path, sizeof(path), "%s/libintegration_missing.so", directory);
  const int missing_fd = open(path, O_RDONLY | O_CLOEXEC);
  linker::Library missing;
  assert(missing_fd >= 0 &&
         missing.open(missing_fd, path, -1, true, true, false));
  close(missing_fd);
  assert(!missing.symbol("zn_module") && missing.close());
  puts("PASS adapter PRIVATE TLS/PHDR/fork/hooks/close and SYSTEM fallback");
  puts(
      "PASS app/server pre-specialize revokes dependency access and ownership");
  return 0;
}
int make_sealed_ro_fixture(const char *path) {
  const int src = open(path, O_RDONLY | O_CLOEXEC);
  assert(src >= 0);
  struct stat st{};
  assert(fstat(src, &st) == 0 && st.st_size > 0);
  const int mfd = static_cast<int>(
      syscall(__NR_memfd_create, "yz-test", MFD_CLOEXEC | MFD_ALLOW_SEALING));
  assert(mfd >= 0 && ftruncate(mfd, st.st_size) == 0);
  std::vector<uint8_t> bytes(static_cast<size_t>(st.st_size));
  assert(read_all(src, bytes.data(), bytes.size()));
  close(src);
  assert(write(mfd, bytes.data(), bytes.size()) ==
         static_cast<ssize_t>(bytes.size()));
  assert(lseek(mfd, 0, SEEK_SET) == 0);
  constexpr int kSeals =
      F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_WRITE | F_SEAL_SEAL;
  assert(fcntl(mfd, F_ADD_SEALS, kSeals) == 0);
  char proc_path[64]{};
  snprintf(proc_path, sizeof(proc_path), "/proc/self/fd/%d", mfd);
  const int ro_fd = open(proc_path, O_RDONLY | O_CLOEXEC);
  assert(ro_fd >= 0);
  close(mfd);
  return ro_fd;
}

uint64_t mapped_inode_at(const void *address) {
  const uintptr_t target = reinterpret_cast<uintptr_t>(address) & ~uintptr_t{1};
  FILE *maps = fopen("/proc/self/maps", "re");
  assert(maps != nullptr);
  char line[4096];
  uint64_t found = 0;
  while (fgets(line, sizeof(line), maps)) {
    unsigned long long begin = 0, end = 0, inode = 0;
    if (sscanf(line, "%llx-%llx %*4s %*x %*x:%*x %llu", &begin, &end, &inode) ==
            3 &&
        target >= static_cast<uintptr_t>(begin) &&
        target < static_cast<uintptr_t>(end)) {
      found = static_cast<uint64_t>(inode);
      break;
    }
  }
  fclose(maps);
  return found;
}

bool send_mock_fds(int sock, const int *fds, size_t count) {
  size_t offset = 0;
  while (offset < count) {
    const size_t chunk =
        std::min<size_t>(count - offset, zygiskd::kBatchChunkMaxFds);
    msghdr msg{};
    char dummy = '!';
    iovec io{&dummy, 1};
    msg.msg_iov = &io;
    msg.msg_iovlen = 1;
    char cbuf[CMSG_SPACE(sizeof(int) * zygiskd::kBatchChunkMaxFds)]{};
    const size_t payload = sizeof(int) * chunk;
    msg.msg_control = cbuf;
    msg.msg_controllen = CMSG_SPACE(payload);
    cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(payload);
    memcpy(CMSG_DATA(cmsg), fds + offset, payload);
    ssize_t r;
    do {
      r = sendmsg(sock, &msg, MSG_NOSIGNAL);
    } while (r < 0 && errno == EINTR);
    if (r != 1)
      return false;
    offset += chunk;
  }
  return true;
}

int bind_mock_endpoint_listener() {
  const int listener = yukizygisk::endpoint::listen();
  assert(listener >= 0);
  yz_endpoint_state state{};
  state.version = YZ_ENDPOINT_VERSION;
  state.size = sizeof(state);
  state.abi = yukizygisk::endpoint::kAbi;
  state.available = 1;
  state.pid = static_cast<uint32_t>(getpid());
  state.generation = 1;
  state.start_boottime = 1;
  state.name_length = sizeof(state.name);
  sockaddr_un addr{};
  socklen_t addr_len = sizeof(addr);
  assert(getsockname(listener, reinterpret_cast<sockaddr *>(&addr),
                     &addr_len) == 0);
  memcpy(state.name, addr.sun_path + 1, sizeof(state.name));
  const size_t page = static_cast<size_t>(getpagesize());
  const int ep_rw =
      static_cast<int>(syscall(__NR_memfd_create, "ep", MFD_CLOEXEC));
  assert(ep_rw >= 0 && ftruncate(ep_rw, static_cast<off_t>(page)) == 0);
  assert(pwrite(ep_rw, &state, sizeof(state), 0) == sizeof(state));
  char proc_ep[64]{};
  snprintf(proc_ep, sizeof(proc_ep), "/proc/self/fd/%d", ep_rw);
  const int ep_ro = open(proc_ep, O_RDONLY | O_CLOEXEC);
  assert(ep_ro >= 0);
  close(ep_rw);

  const int pkt =
      static_cast<int>(syscall(__NR_memfd_create, "pkt", MFD_CLOEXEC));
  assert(pkt >= 0);
  yz_bootstrap_packet_header hdr{};
  hdr.magic = YZ_BOOTSTRAP_PACKET_MAGIC;
  hdr.version = YZ_BOOTSTRAP_PACKET_VERSION;
  hdr.header_size = sizeof(hdr);
  hdr.entry_size = sizeof(yz_early_native_packet_entry);
  hdr.endpoint_fd = ep_ro;
  assert(write(pkt, &hdr, sizeof(hdr)) == sizeof(hdr));
  assert(yukizygisk::endpoint::initialize(pkt, true));
  close(pkt);
  return listener;
}

void exercise_premap_and_batch(const char *directory) {
  char priv_path[4096]{};
  char ifunc_path[4096]{};
  snprintf(priv_path, sizeof(priv_path), "%s/libintegration_private.so",
           directory);
  snprintf(ifunc_path, sizeof(ifunc_path), "%s/libintegration_private_ifunc.so",
           directory);
  const int ro_priv = make_sealed_ro_fixture(priv_path);
  const int ro_ifunc = make_sealed_ro_fixture(ifunc_path);
  const int dep_dir = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  assert(ro_priv >= 0 && ro_ifunc >= 0 && dep_dir >= 0);

  const auto saved_ctors = control->module_constructors;
  const auto saved_dtors = control->module_finalizers;
  const auto saved_entries = control->ordinary_entries;
  const auto saved_ifunc = control->native_ifunc;
  const auto saved_s_pre = control->server_pre;
  const auto saved_s_post = control->server_post;
  control->reject_registration = 0;

  struct MockServerStats {
    unsigned acquire_calls = 0;
    uint64_t last_mask = 0;
    uint8_t last_include_mask = 0;
    unsigned decision_calls = 0;
    unsigned finish_reports = 0;
    uint8_t finish_restore_policy = 0;
  } stats{};

  const auto serve_one = [&](int listener) -> bool {
    const int client = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
    if (client < 0)
      return false;
    uint8_t op = 0;
    if (!read_all(client, &op, 1)) {
      close(client);
      return false;
    }
    if (op == static_cast<uint8_t>(ZdRequest::AcquireModuleBatch)) {
      zygiskd::AcquireModuleBatchRequest req{};
      assert(read_all(client, &req, sizeof(req)));
      ++stats.acquire_calls;
      stats.last_mask = req.requested_mask;
      stats.last_include_mask = req.include_mask_only;

      zygiskd::ModuleBatchHeader hdr{};
      const yz_config cfg = yukizygisk::config::defaults;
      memcpy(hdr.config_bytes, &cfg, sizeof(cfg));
      hdr.catalog_cookie = 0x13579bdf00000007ULL;
      hdr.total_modules = 2;
      hdr.policy_armed = 1;

      zygiskd::ModuleBatchEntry entries[2]{};
      entries[0].id = 0;
      snprintf(entries[0].module_id, sizeof(entries[0].module_id),
               "mod_premap");
      entries[1].id = 1;
      snprintf(entries[1].module_id, sizeof(entries[1].module_id), "mod_ifunc");

      std::vector<int> fds;
      for (uint32_t i = 0; i < 2; ++i) {
        if (req.include_mask_only != 0 &&
            ((req.requested_mask >> i) & 1ULL) == 0)
          continue;
        entries[i].flags =
            zygiskd::kModuleBatchHasImageFd | zygiskd::kModuleBatchHasDepDirFd;
        fds.push_back(i == 0 ? ro_priv : ro_ifunc);
        fds.push_back(dep_dir);
      }
      assert(write_all(client, &hdr, sizeof(hdr)));
      assert(write_all(client, entries, sizeof(entries)));
      if (!fds.empty())
        assert(send_mock_fds(client, fds.data(), fds.size()));
    } else if (op == static_cast<uint8_t>(ZdRequest::QueryChildDecision)) {
      zygiskd::QueryChildDecisionRequest req{};
      assert(read_all(client, &req, sizeof(req)));
      ++stats.decision_calls;
      zygiskd::QueryChildDecisionResponse resp{};
      const yz_config cfg = yukizygisk::config::defaults;
      memcpy(resp.config_bytes, &cfg, sizeof(cfg));
      resp.catalog_cookie = 0x13579bdf00000007ULL;
      resp.total_modules = 2;
      assert(write_all(client, &resp, sizeof(resp)));
    } else if (op == static_cast<uint8_t>(ZdRequest::FinishModuleBatch)) {
      zygiskd::FinishModuleBatchRequest req{};
      assert(read_all(client, &req, sizeof(req)));
      std::vector<zygiskd::ZygoteModuleOutcome> out(req.report_count);
      if (req.report_count > 0)
        assert(read_all(client, out.data(),
                        out.size() * sizeof(zygiskd::ZygoteModuleOutcome)));
      stats.finish_reports += req.report_count;
      stats.finish_restore_policy = req.restore_policy;
      const uint8_t ack = zygiskd::kFinishBatchAckHandled |
                          zygiskd::kFinishBatchAckPolicyRestored |
                          zygiskd::kFinishBatchAckReportsAccepted;
      assert(write_all(client, &ack, 1));
    }
    close(client);
    return true;
  };

  const int parent_listener = bind_mock_endpoint_listener();
  pthread_t parent_server;
  struct ServerArg {
    int listener;
    const decltype(serve_one) *fn;
    unsigned requests;
  } parent_arg{parent_listener, &serve_one, 1};
  assert(pthread_create(
             &parent_server, nullptr,
             [](void *opaque) -> void * {
               auto &arg = *static_cast<ServerArg *>(opaque);
               for (unsigned i = 0; i < arg.requests; ++i)
                 assert((*arg.fn)(arg.listener));
               return nullptr;
             },
             &parent_arg) == 0);

  g_yz_config = yukizygisk::config::defaults;
  g_monitor_zygote_pid = static_cast<uint32_t>(getpid());
  g_monitor_zygote_generation = 3;
  premap_zygote_modules();
  assert(pthread_join(parent_server, nullptr) == 0);
  close(parent_listener);
  yukizygisk::endpoint::release();

  assert(stats.acquire_calls == 1);
  assert(g_premap_initialized && g_premap_slots.size() == 2);
  assert(g_premap_slots[0].kind == PremapSlotKind::Premapped &&
         g_premap_slots[0].library.is_premapped());
  assert(g_premap_slots[1].kind == PremapSlotKind::DeferredToChild &&
         !g_premap_slots[1].library.retained());
  assert(control->module_constructors == saved_ctors &&
         control->module_finalizers == saved_dtors &&
         control->native_ifunc == saved_ifunc &&
         control->ordinary_entries == saved_entries);

  // Role B child: discard premapped modules with zero constructor/destructor
  // runs.
  const pid_t discard_child = fork_fixture();
  assert(discard_child >= 0);
  if (discard_child == 0) {
    zygisk_discard_preloaded_modules();
    const auto images = yukizygisk::linker::private_images();
    if (!g_premap_slots.empty() || g_premap_initialized || !images ||
        !images.value().empty() ||
        control->module_constructors != saved_ctors ||
        control->module_finalizers != saved_dtors)
      _exit(21);
    _exit(0);
  }
  int status = 0;
  assert(waitpid(discard_child, &status, 0) == discard_child &&
         WIFEXITED(status) && WEXITSTATUS(status) == 0);

  // Role A child: QueryChildDecision + in-place activate + incremental batch
  // for IFUNC.
  const pid_t activate_child = fork_fixture();
  assert(activate_child >= 0);
  if (activate_child == 0) {
    const int child_listener = bind_mock_endpoint_listener();
    pthread_t child_server;
    ServerArg child_arg{child_listener, &serve_one, 3};
    if (pthread_create(
            &child_server, nullptr,
            [](void *opaque) -> void * {
              auto &arg = *static_cast<ServerArg *>(opaque);
              for (unsigned i = 0; i < arg.requests; ++i)
                assert((*arg.fn)(arg.listener));
              return nullptr;
            },
            &child_arg) != 0)
      _exit(22);

    if (zygisk_inject_decision(10123) != 0)
      _exit(23);
    zygisk_load_modules(nullptr);
    run_pre(false);
    assert(pthread_join(child_server, nullptr) == 0);
    close(child_listener);
    yukizygisk::endpoint::release();

    if (g_modules.size() != 2 || stats.decision_calls != 1 ||
        stats.last_include_mask != 1 || stats.last_mask != 2ULL ||
        stats.finish_reports != 2 || stats.finish_restore_policy != 1 ||
        g_module_policy_armed)
      _exit(24);
    if (control->module_constructors != saved_ctors + 2 ||
        control->ordinary_entries != saved_entries + 2 ||
        control->native_ifunc != 1)
      _exit(25);
    jint uid = 1000, gid = 1000, flags = 0;
    jlong permitted = 0, effective = 0;
    jintArray gids = nullptr;
    zygisk::ServerSpecializeArgs srv{uid,   gid,       gids,
                                     flags, permitted, effective};
    zygisk_run_server_post(nullptr, &srv);
    if (!zygisk_app_core_unload_safe() ||
        control->module_finalizers != saved_dtors + 2)
      _exit(26);
    _exit(0);
  }
  assert(waitpid(activate_child, &status, 0) == activate_child &&
         WIFEXITED(status) && WEXITSTATUS(status) == 0);

  // Verify native ZN and fixed-context paths map the incoming fd directly
  // without memfd_create, while Zygote non-fixed file-backed/SYSTEM paths
  // materialize an isolated local memfd inode.
  const pid_t materialize_child = fork_fixture();
  assert(materialize_child >= 0);
  if (materialize_child == 0) {
    zygisk_discard_preloaded_modules();
    char emutls_path[4096];
    snprintf(emutls_path, sizeof(emutls_path), "%s/libintegration_emutls.so",
             directory);
    const int ro_emutls = make_sealed_ro_fixture(emutls_path);
    struct stat emutls_st{};
    struct stat priv_st{};
    if (fstat(ro_emutls, &emutls_st) != 0 || emutls_st.st_ino == 0 ||
        fstat(ro_priv, &priv_st) != 0 || priv_st.st_ino == 0)
      _exit(30);

    yukizygisk::linker::Library native_sys;
    if (!native_sys.open(ro_emutls, emutls_path, -1, false, true, false))
      _exit(31);
    void *sym1 = native_sys.symbol("module_pid");
    if (!sym1 || native_sys.is_private() ||
        mapped_inode_at(sym1) != static_cast<uint64_t>(emutls_st.st_ino) ||
        !native_sys.close())
      _exit(32);

    yukizygisk::linker::Library zygote_sys;
    if (!zygote_sys.open(ro_emutls, emutls_path, -1, true, false, true, true))
      _exit(33);
    void *sym2 = zygote_sys.symbol("module_pid");
    const uint64_t remat_sys_ino = sym2 ? mapped_inode_at(sym2) : 0;
    if (!sym2 || zygote_sys.is_private() || remat_sys_ino == 0 ||
        remat_sys_ino == static_cast<uint64_t>(emutls_st.st_ino) ||
        !zygote_sys.close())
      _exit(34);

    yukizygisk::linker::Library fixed_priv;
    if (!fixed_priv.open(ro_priv, priv_path, dep_dir, true, true, true, false))
      _exit(35);
    void *sym3 = fixed_priv.symbol("module_pid");
    if (!sym3 || !fixed_priv.is_private() ||
        mapped_inode_at(sym3) != static_cast<uint64_t>(priv_st.st_ino) ||
        !fixed_priv.close())
      _exit(36);

    yukizygisk::linker::Library zygote_priv;
    if (!zygote_priv.open(ro_priv, priv_path, dep_dir, true, true, true, true))
      _exit(37);
    void *sym4 = zygote_priv.symbol("module_pid");
    const uint64_t remat_priv_ino = sym4 ? mapped_inode_at(sym4) : 0;
    if (!sym4 || !zygote_priv.is_private() || remat_priv_ino == 0 ||
        remat_priv_ino == static_cast<uint64_t>(priv_st.st_ino) ||
        !zygote_priv.close())
      _exit(38);

    close(ro_emutls);
    _exit(0);
  }
  assert(waitpid(materialize_child, &status, 0) == materialize_child &&
         WIFEXITED(status) && WEXITSTATUS(status) == 0);

  zygisk_discard_preloaded_modules();
  assert(g_premap_slots.empty() && !g_premap_initialized);
  g_monitor_zygote_generation = 0;
  g_monitor_zygote_pid = 0;
  g_child_decision = {};
  control->module_constructors = saved_ctors;
  control->module_finalizers = saved_dtors;
  control->ordinary_entries = saved_entries;
  control->native_ifunc = saved_ifunc;
  control->server_pre = saved_s_pre;
  control->server_post = saved_s_post;
  close(dep_dir);
  close(ro_ifunc);
  close(ro_priv);
  puts("PASS zygote stage-1 pure premap, IFUNC deferral, incremental batch IPC "
       "and zero-destructor child discard");
}

void exercise_system_exceptions(const char *directory) {
  const auto has_loader_image = [] {
    int found = 0;
    yukilinker_c_core_system_iterate_phdr(
        [](dl_phdr_info *info, size_t, void *opaque) -> int {
          if (info && info->dlpi_name &&
              strstr(info->dlpi_name, "libyloader") != nullptr) {
            *static_cast<int *>(opaque) = 1;
            return 1;
          }
          return 0;
        },
        &found);
    return found != 0;
  };
  for (unsigned phase = 0; phase != 5; ++phase) {
    const pid_t child = fork_fixture();
    assert(child >= 0);
    if (child == 0) {
      assert(!has_loader_image());
      assert(!yukizygisk::module_exceptions::any_exception_caught());
      control->exception_phase = phase;
      assert(g_modules.empty() && g_modules.try_reserve_extra(2));
      char path[4096];
      snprintf(path, sizeof(path), "%s/libintegration_exception.so", directory);
      const auto load = [&](int id) {
        auto &module = g_modules.emplace_reserved();
        module.id = id;
        const int fd = open(path, O_RDONLY | O_CLOEXEC);
        assert(fd >= 0 &&
               module.library.open(fd, path, -1, false, true, false));
        close(fd);
        assert(!module.library.is_private());
        assert(register_loaded_module(module, id, "exception", nullptr));
      };
      const auto callbacks = [&] {
        jint uid = 10000, gid = uid, flags = 0, mount = 0;
        jintArray gids = nullptr;
        jobjectArray limits = nullptr;
        jstring text = nullptr;
        jlong permitted = 0, effective = 0;
        zygisk::AppSpecializeArgs app{uid,   gid,  gids, flags, limits,
                                      mount, text, text, text,  text};
        zygisk::ServerSpecializeArgs server{uid,   gid,       gids,
                                            flags, permitted, effective};
        zygisk_run_app_pre(&app);
        zygisk_run_app_post(nullptr, &app);
        zygisk_run_server_pre(&server);
        zygisk_run_server_post(nullptr, &server);
      };
      load(0);
      callbacks();
      assert(g_modules[0].callback_failed && g_modules[0].abi == nullptr &&
             g_modules[0].library.retained());
      assert(control->exception_cleanups == 1 &&
             control->exception_objects == 1);
      assert(!g_cur && !g_loading && g_plt_callback_tid.load() == 0 &&
             yukiconnector::stealth::dispatch_allowed());
      assert(!zygisk_app_core_unload_safe());
      const unsigned app_pre = control->app_pre, app_post = control->app_post;
      const unsigned server_pre = control->server_pre,
                     server_post = control->server_post;
      control->exception_phase = 99;
      load(1);
      callbacks();
      assert(control->app_pre == app_pre + 1 &&
             control->app_post == app_post + 1 &&
             control->server_pre == server_pre + 1 &&
             control->server_post == server_post + 1);
      assert(
          g_modules[0].library.retained() && control->module_finalizers == 0 &&
          control->exception_cleanups == 1 && control->exception_objects == 1);
      assert(yukizygisk::module_exceptions::local_exception_caught() &&
             yukizygisk::module_exceptions::any_exception_caught());
      _exit(0);
    }
    int status = 0;
    assert(waitpid(child, &status, 0) == child && status == 0);
  }
  {
    const pid_t child = fork_fixture();
    assert(child >= 0);
    if (child == 0) {
      assert(!yukiconnector::unwind_bridge::has_active_hooks());
      control->exception_phase = 99;
      assert(g_modules.empty() && g_modules.try_reserve_extra(1));
      char path[4096];
      snprintf(path, sizeof(path), "%s/libintegration_exception.so", directory);
      auto &module = g_modules.emplace_reserved();
      module.id = 0;
      const int fd = open(path, O_RDONLY | O_CLOEXEC);
      assert(fd >= 0 && module.library.open(fd, path, -1, false, true, false));
      close(fd);
      assert(!module.library.is_private());
      assert(register_loaded_module(module, 0, "exception", nullptr));
      assert(yukiconnector::unwind_bridge::has_active_hooks());
      module.option |= 1u << zygisk::DLCLOSE_MODULE_LIBRARY;
      jint uid = 10000, gid = uid, flags = 0, mount = 0;
      jintArray gids = nullptr;
      jobjectArray limits = nullptr;
      jstring text = nullptr;
      zygisk::AppSpecializeArgs app{uid,   gid,  gids, flags, limits,
                                    mount, text, text, text,  text};
      zygisk_run_app_pre(&app);
      zygisk_run_app_post(nullptr, &app);
      assert(!g_modules[0].library.retained());
      assert(!yukiconnector::unwind_bridge::has_active_hooks());
      assert(!yukizygisk::module_exceptions::any_exception_caught());
      yukizygisk::CheckedVector<Module>().swap(g_modules);
      assert(zygisk_app_core_unload_safe());
      _exit(0);
    }
    int status = 0;
    assert(waitpid(child, &status, 0) == child && status == 0);
  }
  puts("PASS anonymous ordinary Core SYSTEM entry and four callbacks: cleanup, "
       "quarantine, next module");
}

int exercise_ordinary(const char *directory) {
  exercise_premap_and_batch(directory);
  char path[4096];
  snprintf(path, sizeof(path), "%s/libintegration_private.so", directory);
  const int dependencies = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  assert(dependencies >= 0);
  fixture_snapshot_fds();
  assert(g_modules.try_reserve_extra(1));
  for (unsigned rejected : {1U, 0U}) {
    yukiconnector::stealth::ExternalScope external;
    assert(external);
    control->reject_registration = rejected;
    auto &module = g_modules.emplace_reserved();
    module.id = 0;
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    assert(fd >= 0 &&
           module.library.open(fd, path, dependencies, true, false, true));
    close(fd);
    assert(module.library.is_private());
    auto entry = reinterpret_cast<module_entry_fn>(
        module.library.symbol("zygisk_module_entry"));
    assert(entry);
    module.api.registerModule = RegisterModuleImpl;
    g_loading = &module;
    g_loading_id = 0;
    {
      ModuleCallbackScope callback(module);
      assert(callback);
      entry(reinterpret_cast<api_table *>(&module.api), nullptr);
    }
    g_loading = nullptr;
    if (rejected) {
      assert(module.version == 0 && module.library.close());
      g_modules.pop_back();
    } else {
      assert(module.version == ZYGISK_API_VERSION);
    }
  }
  jint uid = 10000, gid = 10000, flags = 0, mount = 0;
  jintArray gids = nullptr;
  jobjectArray limits = nullptr;
  jstring text = nullptr;
  zygisk::AppSpecializeArgs app{uid,   gid,  gids, flags, limits,
                                mount, text, text, text,  text};
  const int retained_directory = fixture_dependency_directory(directory);
  zygisk_run_app_pre(&app);
  // USAP enters specialize without the fork path's general fd sweep.
  reuse_fd(retained_directory, "/dev/null");
  assert(fcntl(dependencies, F_GETFD) >= 0);
  zygisk_run_app_post(nullptr, &app);
  assert(control->app_pre == 1 && control->app_post == 1);
  assert(!zygisk_app_core_unload_safe());
  jlong permitted = 0, effective = 0;
  zygisk::ServerSpecializeArgs server{uid,   gid,       gids,
                                      flags, permitted, effective};
  zygisk_run_server_pre(&server);
  zygisk_run_server_post(nullptr, &server);
  assert(control->server_pre == 1 && control->server_post == 1);
  assert(control->ordinary_entries == 2 && control->module_constructors == 2 &&
         control->module_finalizers == 2);
  assert(zygisk_app_core_unload_safe());
  assert(fcntl(retained_directory, F_GETFD) >= 0 &&
         fcntl(dependencies, F_GETFD) >= 0);
  close(retained_directory);
  close(dependencies);
  puts("PASS ordinary registration refusal, app/server callbacks, residency "
       "and explicit unload");
  puts("PASS USAP pre-specialize closes only Core dependency directories");
  return 0;
}
int exercise(const char *directory) {
  (void)yukilinker::bionic::prepare_linker();
  control->base = g_self_base;
  control->span = g_self_size;
  int result = 0;
  if (control->exception_only)
    exercise_system_exceptions(directory);
  else
    result = control->adapter_only ? exercise_adapter(directory)
                                   : exercise_ordinary(directory);
  fixture_exempt_fds();
  fixture_quiesce_unused_hooks();
  g_yz_jni_targets[0] = reinterpret_cast<void *>(retire_fixture);
  control->retire = reinterpret_cast<int (*)(void *)>(yz_jni_entry_0);
  return result;
}
__attribute__((constructor)) void initialize_fixture() {
  control = reinterpret_cast<IntegrationControl *>(
      strtoull(getenv("YUKISU_INTEGRATION_CONTROL"), nullptr, 16));
  control->exercise = exercise;
  control->exercise_exit_lifecycle = exercise_exit_lifecycle;
  control->fork_process = fork_fixture;
}
} // namespace
