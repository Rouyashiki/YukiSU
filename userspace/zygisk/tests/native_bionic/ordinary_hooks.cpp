// Drive the production JNI wrappers without ART or a running root daemon.
#define zygisk_load_modules fd_test_load_modules
#define zygisk_run_app_pre fd_test_run_app_pre
#define zygisk_run_app_post fd_test_run_app_post
#define zygisk_inject_decision fd_test_inject_decision
#define zygisk_self_destruct fd_test_self_destruct
// NOLINTNEXTLINE(bugprone-suspicious-include)
#include "hook.cpp"
#undef zygisk_load_modules
#undef zygisk_run_app_pre
#undef zygisk_run_app_post
#undef zygisk_inject_decision
#undef zygisk_self_destruct
#include <cassert>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <vector>

namespace {
ZygiskContext fd_context;
}

void fixture_snapshot_fds() {
  assert(fd_context.allowed_fds.try_reset(fd_table_size()));
  DIR *directory = opendir("/proc/self/fd");
  assert(directory);
  while (const dirent *entry = readdir(directory)) {
    const int fd = atoi(entry->d_name);
    if (fd != dirfd(directory))
      mark_allowed(&fd_context, fd);
  }
  closedir(directory);
}

int fixture_dependency_directory(const char *path) {
  struct stat expected{};
  assert(stat(path, &expected) == 0);
  DIR *directory = opendir("/proc/self/fd");
  assert(directory);
  int found = -1;
  while (const dirent *entry = readdir(directory)) {
    const int fd = atoi(entry->d_name);
    assert(fd >= 0 && static_cast<size_t>(fd) < fd_context.allowed_fds.size());
    if (fd == dirfd(directory) || fd_context.allowed_fds[fd])
      continue;
    struct stat actual{};
    if (fstat(fd, &actual) == 0 && actual.st_dev == expected.st_dev &&
        actual.st_ino == expected.st_ino) {
      assert(found == -1);
      found = fd;
    }
  }
  closedir(directory);
  assert(found >= 0);
  return found;
}

void fixture_sanitize_fds(bool app) {
  JNINativeInterface jni{};
  jni.ExceptionCheck = [](JNIEnv *) -> jboolean { return JNI_FALSE; };
  JNIEnv env{&jni};
  jintArray ignored = nullptr;
  fd_context.env = &env;
  fd_context.pid = 0;
  fd_context.fds_to_ignore = app ? &ignored : nullptr;
  assert(ctx_sanitize_fds(&fd_context));
  fd_context.env = nullptr;
  fd_context.fds_to_ignore = nullptr;
}

void fixture_quiesce_unused_hooks() {
  // This driver has no ART runtime. Establish the same quiescent state that
  // the device reaches after retiring its child hooks, before testing Core TSD.
  assert(!g_runtime_ready && !g_jni_hooked && g_jni_hooks.empty());
  assert(!g_fork_inline_hook && !g_strdup_handle.valid() && !g_art_inline_hook);
  assert(!g_fork_target_fn && !g_fork_trampoline_fn && !g_strdup.load() &&
         !g_art_target_fn && !g_art_trampoline_fn);
  assert(g_fork_callbacks.load(std::memory_order_acquire) == 0);
  assert(g_strdup_callbacks.load(std::memory_order_acquire) == 0);
  assert(g_art_callbacks.load(std::memory_order_acquire) == 0);
  g_fork_quiet = g_strdup_quiet = g_art_quiet = true;
}

namespace {
int payload_fd = -1;
unsigned callback_stage;
unsigned module_forks;

void check_preserved_fd(unsigned stage) {
  assert(callback_stage == stage);
  ++callback_stage;
  assert(zygisk_exempt_fd(payload_fd));
  assert(!zygisk_exempt_fd(-1));
  assert(g_ctx && g_ctx->exempted_fds.size() == 1 &&
         g_ctx->exempted_fds[0] == payload_fd);
  char byte = 1;
  assert(read(payload_fd, &byte, 1) == 1 && byte == 0);
}

int module_fork_probe() {
  ++module_forks;
  return 12345;
}

template <typename... Args> void original_specialize(Args...) {
  check_preserved_fd(2);
  assert(new_fork() == 12345 && module_forks == 1);
}

template <typename... Args>
void exercise_specialize(ZygoteMethodIndex index, Args... args) {
  assert(g_ctx == nullptr && !g_fork_inline_hook && !g_fork_target_fn);
  payload_fd = open("/dev/zero", O_RDONLY | O_CLOEXEC);
  assert(payload_fd >= 0 && !zygisk_exempt_fd(payload_fd));
  callback_stage = module_forks = 0;
  auto &method = g_zygote_methods[index];
  auto *wrapper = method.fnPtr;
  method.fnPtr = reinterpret_cast<void *>(original_specialize<Args...>);
  g_fork_target_fn = module_fork_probe;
  reinterpret_cast<void (*)(Args...)>(wrapper)(args...);
  method.fnPtr = wrapper;
  g_fork_target_fn = nullptr;
  assert(callback_stage == 5 && g_ctx == nullptr);
  assert(!zygisk_exempt_fd(payload_fd));
  assert(close(payload_fd) == 0);
  payload_fd = -1;
}

struct TestIntArray {
  _jintArray handle;
  std::vector<jint> values;
};
TestIntArray initial_fds, merged_fds, delta_fds;

std::vector<jint> &array_values(jarray array) {
  if (array == &merged_fds.handle)
    return merged_fds.values;
  if (array == &delta_fds.handle)
    return delta_fds.values;
  assert(array == &initial_fds.handle);
  return initial_fds.values;
}

enum class ArrayFault {
  None,
  Pending,
  Length,
  Overflow,
  Allocate,
  ReadFirst,
  ReadLater,
  WriteFirst,
  WriteLater,
  Append,
};
ArrayFault array_fault;
bool array_exception;
unsigned array_reads, array_writes, array_allocations, array_deletions;

void reset_array_fault(ArrayFault fault) {
  array_fault = fault;
  array_exception = fault == ArrayFault::Pending;
  array_reads = array_writes = array_allocations = array_deletions = 0;
}

JNINativeInterface fd_jni() {
  JNINativeInterface jni{};
  jni.ExceptionCheck = [](JNIEnv *) -> jboolean {
    return array_exception ? JNI_TRUE : JNI_FALSE;
  };
  jni.GetArrayLength = [](JNIEnv *, jarray array) -> jsize {
    assert(!array_exception);
    if (array_fault == ArrayFault::Length) {
      array_exception = true;
      return 0;
    }
    if (array_fault == ArrayFault::Overflow)
      return INT_MAX;
    return static_cast<jsize>(array_values(array).size());
  };
  jni.GetIntArrayElements = [](JNIEnv *, jintArray, jboolean *) -> jint * {
    assert(false && "fd cleanup must not pin or allocate an array copy");
    return nullptr;
  };
  jni.GetIntArrayRegion = [](JNIEnv *, jintArray array, jsize start,
                             jsize count, jint *values) {
    assert(!array_exception);
    ++array_reads;
    if ((array_fault == ArrayFault::ReadFirst && array_reads == 1) ||
        (array_fault == ArrayFault::ReadLater && array_reads == 2)) {
      array_exception = true;
      return;
    }
    auto &source = array_values(array);
    assert(start >= 0 && count > 0 && count <= 64 &&
           static_cast<size_t>(start + count) <= source.size());
    std::copy_n(source.begin() + start, count, values);
  };
  jni.NewIntArray = [](JNIEnv *, jsize size) -> jintArray {
    assert(!array_exception);
    ++array_allocations;
    if (array_fault == ArrayFault::Allocate) {
      array_exception = true;
      return nullptr;
    }
    if (array_allocations == 1) {
      merged_fds.values.assign(static_cast<size_t>(size), -1);
      return &merged_fds.handle;
    }
    assert(array_allocations == 2);
    delta_fds.values.assign(static_cast<size_t>(size), -1);
    return &delta_fds.handle;
  };
  jni.SetIntArrayRegion = [](JNIEnv *, jintArray array, jsize start,
                             jsize count, const jint *values) {
    assert(!array_exception);
    ++array_writes;
    if ((array_fault == ArrayFault::WriteFirst && array_writes == 1) ||
        (array_fault == ArrayFault::WriteLater && array_writes == 2) ||
        (array_fault == ArrayFault::Append && array_writes == 4)) {
      array_exception = true;
      return;
    }
    auto &dest = array_values(array);
    assert(start >= 0 && count >= 0 &&
           static_cast<size_t>(start + count) <= dest.size());
    std::copy(values, values + count, dest.begin() + start);
  };
  jni.DeleteLocalRef = [](JNIEnv *, jobject array) {
    assert(array == &merged_fds.handle || array == &delta_fds.handle);
    ++array_deletions;
  };
  return jni;
}

void exercise_fork_fd_sweep() {
  // Preserve the driver's real descriptors; only fds opened below are new.
  fixture_snapshot_fds();
  const int ignored_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
  const int exempted_fd = open("/dev/zero", O_RDONLY | O_CLOEXEC);
  const int dropped_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
  assert(ignored_fd >= 0 && exempted_fd >= 0 && dropped_fd >= 0);
  JNINativeInterface jni = fd_jni();
  JNIEnv env{&jni};
  initial_fds.values.assign(130, -1);
  initial_fds.values[64] = ignored_fd;
  jintArray ignored = &initial_fds.handle;
  ZygiskContext ctx;
  ctx.env = &env;
  ctx.pid = 0;
  assert(ctx.allowed_fds.try_copy(fd_context.allowed_fds));
  g_ctx = &ctx;
  // The server path has no exemption channel and must still reject requests.
  assert(!zygisk_exempt_fd(exempted_fd));
  ctx.fds_to_ignore = &ignored;
  assert(!zygisk_exempt_fd(-1));
  assert(zygisk_exempt_fd(exempted_fd));
  for (const auto fault :
       {ArrayFault::Pending, ArrayFault::Length, ArrayFault::Overflow,
        ArrayFault::Allocate, ArrayFault::ReadFirst, ArrayFault::ReadLater,
        ArrayFault::WriteFirst, ArrayFault::WriteLater, ArrayFault::Append}) {
    reset_array_fault(fault);
    assert(ctx.allowed_fds.try_copy(fd_context.allowed_fds));
    assert(!ctx_sanitize_fds(&ctx));
    assert(ignored == &initial_fds.handle);
    assert(initial_fds.values.size() == 130 &&
           initial_fds.values[64] == ignored_fd);
    assert(array_exception == (fault != ArrayFault::Overflow));
    const bool allocated =
        fault == ArrayFault::ReadFirst || fault == ArrayFault::ReadLater ||
        fault == ArrayFault::WriteFirst || fault == ArrayFault::WriteLater ||
        fault == ArrayFault::Append;
    assert(array_deletions == (allocated ? 1U : 0U));
    assert(fcntl(ignored_fd, F_GETFD) >= 0 &&
           fcntl(exempted_fd, F_GETFD) >= 0 && fcntl(dropped_fd, F_GETFD) >= 0);
    // A failure occurs after the real fork. The guard must never return to
    // the native specialization caller, and the parent must remain usable.
    const pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
      reset_array_fault(fault);
      ctx_sanitize_fds_or_exit(&ctx);
      _exit(99);
    }
    int status = 0;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
           WEXITSTATUS(status) == 127);
  }
  reset_array_fault(ArrayFault::Pending);
  ctx.pid = 123;
  ctx_sanitize_fds_or_exit(&ctx);
  assert(array_allocations == 0 && array_reads == 0 && array_writes == 0);
  ctx.pid = 0;
  reset_array_fault(ArrayFault::None);
  ctx_sanitize_fds_or_exit(&ctx);
  g_ctx = nullptr;
  assert(ignored == &merged_fds.handle);
  assert(merged_fds.values.size() == 131 &&
         std::equal(initial_fds.values.begin(), initial_fds.values.end(),
                    merged_fds.values.begin()) &&
         merged_fds.values.back() == exempted_fd);
  assert(array_reads == 3 && array_writes == 4 && array_allocations == 1 &&
         array_deletions == 0);
  assert(fcntl(ignored_fd, F_GETFD) >= 0);
  char byte = 1;
  assert(read(exempted_fd, &byte, 1) == 1 && byte == 0);
  assert(fcntl(dropped_fd, F_GETFD) == -1 && errno == EBADF);
  assert(close(ignored_fd) == 0 && close(exempted_fd) == 0);
  std::vector<jint>().swap(initial_fds.values);
  std::vector<jint>().swap(merged_fds.values);
  std::vector<jint>().swap(delta_fds.values);
}

void exercise_high_fd_and_fdsan_sweep() {
  fixture_snapshot_fds();
  const int seed_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
  assert(seed_fd >= 0);
  const int high_fd1 = fcntl(seed_fd, F_DUPFD_CLOEXEC, 32);
  const int high_fd2 = fcntl(seed_fd, F_DUPFD_CLOEXEC, 48);
  assert(close(seed_fd) == 0 && high_fd1 >= 32 && high_fd2 >= 48);

  JNINativeInterface jni = fd_jni();
  JNIEnv env{&jni};
  ZygiskContext ctx;
  ctx.env = &env;
  ctx.pid = 0;
  assert(ctx.allowed_fds.try_reset(8));
  assert(mark_allowed(&ctx, high_fd1) &&
         static_cast<size_t>(high_fd1) < ctx.allowed_fds.size() &&
         ctx.allowed_fds[high_fd1]);

  // Verify ingest_fds_to_ignore grows allowed_fds and refreshes ignored_fds
  // when a module replaces *args.fds_to_ignore during preAppSpecialize.
  assert(ctx.allowed_fds.try_reset(8));
  initial_fds.values = {high_fd1};
  jintArray ignored = &initial_fds.handle;
  ctx.fds_to_ignore = &ignored;
  reset_array_fault(ArrayFault::None);
  assert(ingest_fds_to_ignore(&ctx));
  assert(static_cast<size_t>(high_fd1) < ctx.allowed_fds.size() &&
         ctx.allowed_fds[high_fd1] && ctx.ignored_fds.size() == 1 &&
         ctx.ignored_fds[0] == high_fd1);

  assert(ctx.allowed_fds.try_copy(fd_context.allowed_fds));
  delta_fds.values = {high_fd2};
  ignored = &delta_fds.handle;
  assert(ingest_fds_to_ignore(&ctx));
  assert(ctx.ignored_fds.size() == 1 && ctx.ignored_fds[0] == high_fd2 &&
         ctx.allowed_fds[high_fd2]);
  reset_array_fault(ArrayFault::None);
  ctx_sanitize_fds_or_exit(&ctx);
  assert(array_allocations == 0);
  assert(fcntl(high_fd2, F_GETFD) >= 0);
  assert(fcntl(high_fd1, F_GETFD) == -1 && errno == EBADF);
  assert(close(high_fd2) == 0);
  std::vector<jint>().swap(initial_fds.values);
  std::vector<jint>().swap(delta_fds.values);

#if defined(__ANDROID__)
  fixture_snapshot_fds();
  const int ignored_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
  const int exempted_fd = open("/dev/zero", O_RDONLY | O_CLOEXEC);
  const int tagged_fd = open("/dev/zero", O_RDONLY | O_CLOEXEC);
  assert(ignored_fd >= 0 && exempted_fd >= 0 && tagged_fd >= 0);
  const uint64_t tag =
      android_fdsan_create_owner_tag(ANDROID_FDSAN_OWNER_TYPE_GENERIC_00,
                                     0x595aULL);
  android_fdsan_exchange_owner_tag(tagged_fd, 0, tag);

  ZygiskContext fdsan_ctx;
  fdsan_ctx.env = &env;
  fdsan_ctx.pid = 0;
  assert(fdsan_ctx.allowed_fds.try_copy(fd_context.allowed_fds));
  initial_fds.values = {ignored_fd};
  jintArray fdsan_ignored = &initial_fds.handle;
  fdsan_ctx.fds_to_ignore = &fdsan_ignored;
  g_ctx = &fdsan_ctx;
  assert(zygisk_exempt_fd(exempted_fd));
  reset_array_fault(ArrayFault::None);
  ctx_sanitize_fds_or_exit(&fdsan_ctx);
  g_ctx = nullptr;
  assert(array_allocations == 2 && fdsan_ignored == &delta_fds.handle);
  assert((delta_fds.values ==
          std::vector<jint>{ignored_fd, exempted_fd, tagged_fd}));
  assert(android_fdsan_get_owner_tag(tagged_fd) == tag);
  char byte = 1;
  assert(read(tagged_fd, &byte, 1) == 0);
  assert(read(exempted_fd, &byte, 1) == 1 && byte == 0);
  assert(android_fdsan_close_with_tag(tagged_fd, tag) == 0);
  assert(close(ignored_fd) == 0 && close(exempted_fd) == 0);
  std::vector<jint>().swap(initial_fds.values);
  std::vector<jint>().swap(merged_fds.values);
  std::vector<jint>().swap(delta_fds.values);
#endif
}

template <typename... Args> void unexpected_specialize(Args...) { _exit(99); }

template <typename... Args>
void invoke_usap_wrapper(ZygoteMethodIndex idx, Args... args) {
  auto *wrapper = g_zygote_methods[idx].fnPtr;
  g_zygote_methods[idx].fnPtr =
      reinterpret_cast<void *>(unexpected_specialize<Args...>);
  reinterpret_cast<void (*)(Args...)>(wrapper)(args...);
}

void exercise_usap_and_jni_exception_guards() {
  for (ZygoteMethodIndex idx :
       {kSpecializeLegacy, kSpecializeSysprop, kSpecializeGrapheneSysprop,
        kSpecializeCgroup, kSpecializeGrapheneCgroup}) {
    for (bool null_env : {true, false}) {
      const pid_t child = fork();
      assert(child >= 0);
      if (child == 0) {
        JNINativeInterface jni{};
        jni.ExceptionCheck = [](JNIEnv *) -> jboolean { return JNI_TRUE; };
        JNIEnv env_obj{&jni};
        JNIEnv *env = null_env ? nullptr : &env_obj;
        jint uid = 10000, gid = uid, flags = 0, mount = 0;
        jintArray gids = nullptr;
        jlongArray extra = nullptr;
        jobjectArray limits = nullptr, data = nullptr;
        jstring text = nullptr;
        jboolean no = JNI_FALSE;
        callback_stage = 0;
        payload_fd = open("/dev/zero", O_RDONLY | O_CLOEXEC);
        assert(payload_fd >= 0);
        if (idx == kSpecializeLegacy) {
          invoke_usap_wrapper(idx, env, static_cast<jclass>(nullptr), uid, gid,
                              gids, flags, limits, mount, text, text, no, text,
                              text, no, data, data, no, no);
        } else if (idx == kSpecializeSysprop) {
          invoke_usap_wrapper(idx, env, static_cast<jclass>(nullptr), uid, gid,
                              gids, flags, limits, mount, text, text, no, text,
                              text, no, data, data, no, no, no);
        } else if (idx == kSpecializeGrapheneSysprop) {
          invoke_usap_wrapper(idx, env, static_cast<jclass>(nullptr), extra,
                              uid, gid, gids, flags, limits, mount, text, text,
                              no, text, text, no, data, data, no, no, no);
        } else if (idx == kSpecializeCgroup) {
          invoke_usap_wrapper(idx, env, static_cast<jclass>(nullptr), uid, uid,
                              gid, gids, flags, limits, mount, text, text, no,
                              text, text, no, data, data, no, no, no);
        } else {
          invoke_usap_wrapper(idx, env, static_cast<jclass>(nullptr), extra,
                              uid, uid, gid, gids, flags, limits, mount, text,
                              text, no, text, text, no, data, data, no, no, no);
        }
        _exit(98);
      }
      int status = 0;
      assert(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
             WEXITSTATUS(status) == 127);
    }
  }

  static bool pending = true;
  static bool thrown = false;
  static bool cleared = false;
  static bool find_called = false;
  static unsigned local_deleted = 0;
  static unsigned global_deleted = 0;
  static _jthrowable fake_exc_obj{};
  static _jclass fake_cls_obj{};
  static void *fake_art_entry = nullptr;
  static void *const orig_entry = reinterpret_cast<void *>(0x1111);
  static void *const repl_entry = reinterpret_cast<void *>(0x2222);

  JNINativeInterface jni{};
  jni.ExceptionCheck = [](JNIEnv *) -> jboolean {
    return pending ? JNI_TRUE : JNI_FALSE;
  };
  jni.ExceptionOccurred = [](JNIEnv *) -> jthrowable {
    return pending ? &fake_exc_obj : nullptr;
  };
  jni.ExceptionClear = [](JNIEnv *) {
    pending = false;
    cleared = true;
  };
  jni.Throw = [](JNIEnv *, jthrowable t) -> jint {
    assert(t == &fake_exc_obj);
    pending = true;
    thrown = true;
    return 0;
  };
  jni.DeleteLocalRef = [](JNIEnv *, jobject obj) {
    assert(obj == &fake_exc_obj || obj == &fake_cls_obj);
    ++local_deleted;
  };
  jni.DeleteGlobalRef = [](JNIEnv *, jobject obj) {
    assert(obj == &fake_cls_obj);
    ++global_deleted;
  };
  jni.FindClass = [](JNIEnv *, const char *) -> jclass {
    find_called = true;
    return &fake_cls_obj;
  };
  jni.RegisterNatives = [](JNIEnv *, jclass cls, const JNINativeMethod *m,
                           jint n) -> jint {
    assert(!pending && cls == &fake_cls_obj && n == 1);
    fake_art_entry = m[0].fnPtr;
    return JNI_OK;
  };
  JNIEnv env{&jni};

  JNINativeMethod method{const_cast<char *>("m"), const_cast<char *>("()V"),
                         reinterpret_cast<void *>(0x3333)};
  hook_jni_methods(&env, "cls", &method, 0, YUKIIHOOK_C_UNHOOK_RESTORE_BYTES,
                   1);
  assert(method.fnPtr != nullptr && !find_called && !cleared);
  hook_jni_methods(&env, "cls", &method, 1, YUKIIHOOK_C_UNHOOK_RESTORE_BYTES,
                   1);
  assert(method.fnPtr == nullptr && !find_called && !cleared);
  method.fnPtr = reinterpret_cast<void *>(0x3333);
  hook_jni_methods(nullptr, "cls", &method, 1, YUKIIHOOK_C_UNHOOK_RESTORE_BYTES,
                   1);
  assert(method.fnPtr == nullptr);
  method.fnPtr = reinterpret_cast<void *>(0x3333);
  hook_jni_methods(&env, nullptr, &method, 1, YUKIIHOOK_C_UNHOOK_RESTORE_BYTES,
                   1);
  assert(method.fnPtr == nullptr);
  pending = false;
  find_called = false;
  JNINativeInterface fail_jni = jni;
  fail_jni.FindClass = [](JNIEnv *, const char *) -> jclass {
    find_called = true;
    return nullptr;
  };
  JNIEnv fail_env{&fail_jni};
  method.fnPtr = reinterpret_cast<void *>(0x3333);
  hook_jni_methods(&fail_env, "cls", &method, 1,
                   YUKIIHOOK_C_UNHOOK_RESTORE_BYTES, 1);
  assert(find_called && method.fnPtr == nullptr);

  static bool lookup_called = false;
  JNINativeInterface null_field_jni = jni;
  null_field_jni.GetStaticMethodID = [](JNIEnv *, jclass, const char *,
                                        const char *) -> jmethodID {
    lookup_called = true;
    return nullptr;
  };
  null_field_jni.GetMethodID = [](JNIEnv *, jclass, const char *,
                                  const char *) -> jmethodID {
    lookup_called = true;
    return nullptr;
  };
  JNIEnv null_field_env{&null_field_jni};
  JNINativeMethod null_name_method{nullptr, const_cast<char *>("()V"),
                                   reinterpret_cast<void *>(0x3333)};
  JNINativeMethod null_sig_method{const_cast<char *>("m"), nullptr,
                                  reinterpret_cast<void *>(0x3333)};
  hook_jni_methods(&null_field_env, "cls", &null_name_method, 1,
                   YUKIIHOOK_C_UNHOOK_RESTORE_BYTES, 1);
  hook_jni_methods(&null_field_env, "cls", &null_sig_method, 1,
                   YUKIIHOOK_C_UNHOOK_RESTORE_BYTES, 1);
  assert(!lookup_called && null_name_method.fnPtr == nullptr &&
         null_sig_method.fnPtr == nullptr);

  const size_t saved_data_off = yuki::art::g_data_off;
  yuki::art::g_data_off = 0;
  fake_art_entry = repl_entry;
  assert(g_jni_hooks.try_reserve_extra(1));
  JniHookRecord rec{};
  rec.owner = 9;
  rec.method = &fake_art_entry;
  rec.clazz = &fake_cls_obj;
  rec.original = orig_entry;
  rec.replacement = repl_entry;
  assert(rec.name.try_assign("m") && rec.signature.try_assign("()V"));
  g_jni_hooks.emplace_reserved(std::move(rec));
  pending = true;
  thrown = false;
  cleared = false;
  local_deleted = 0;
  global_deleted = 0;
  assert(restore_jni_hooks(&env, 9));
  assert(cleared && thrown && pending && local_deleted == 1 &&
         global_deleted == 1 && fake_art_entry == orig_entry &&
         g_jni_hooks.empty());

  static bool register_called = false;
  JNINativeInterface unrec_jni = jni;
  unrec_jni.ExceptionOccurred = [](JNIEnv *) -> jthrowable { return nullptr; };
  unrec_jni.RegisterNatives = [](JNIEnv *, jclass, const JNINativeMethod *,
                                 jint) -> jint {
    register_called = true;
    return JNI_OK;
  };
  JNIEnv unrec_env{&unrec_jni};
  fake_art_entry = repl_entry;
  assert(g_jni_hooks.try_reserve_extra(1));
  JniHookRecord rec2{};
  rec2.owner = 9;
  rec2.method = &fake_art_entry;
  rec2.clazz = &fake_cls_obj;
  rec2.original = orig_entry;
  rec2.replacement = repl_entry;
  assert(rec2.name.try_assign("m") && rec2.signature.try_assign("()V"));
  g_jni_hooks.emplace_reserved(std::move(rec2));
  pending = true;
  cleared = false;
  register_called = false;
  local_deleted = 0;
  global_deleted = 0;
  assert(!restore_jni_hooks(&unrec_env, 9));
  assert(!cleared && !register_called && pending && local_deleted == 0 &&
         global_deleted == 0 && fake_art_entry == repl_entry &&
         g_jni_hooks.size() == 1);
  yuki::art::g_data_off = saved_data_off;
  g_jni_hooks.clear();
}
} // namespace

int fd_test_inject_decision(int uid) {
  assert(uid == 10000);
  return 0;
}
void fd_test_load_modules(JNIEnv *) { check_preserved_fd(0); }
void fd_test_run_app_pre(zygisk::AppSpecializeArgs *) { check_preserved_fd(1); }
void fd_test_run_app_post(JNIEnv *, const zygisk::AppSpecializeArgs *) {
  check_preserved_fd(3);
}
void fd_test_self_destruct(JNIEnv *, bool isolated) {
  assert(!isolated && callback_stage == 4);
  ++callback_stage;
  // Retirement may never return to the wrapper. Its context must be gone.
  assert(g_ctx == nullptr && !zygisk_exempt_fd(payload_fd));
  assert(fcntl(payload_fd, F_GETFD) >= 0);
}

void fixture_exempt_fds() {
  JNINativeInterface ok_jni{};
  ok_jni.ExceptionCheck = [](JNIEnv *) -> jboolean { return JNI_FALSE; };
  JNIEnv env_obj{&ok_jni};
  JNIEnv *env = &env_obj;
  jclass clazz = nullptr;
  jint uid = 10000, gid = uid, flags = 0, mount = 0;
  jintArray gids = nullptr;
  jlongArray extra = nullptr;
  jobjectArray limits = nullptr, data = nullptr;
  jstring text = nullptr;
  jboolean no = JNI_FALSE;
  exercise_specialize(kSpecializeLegacy, env, clazz, uid, gid, gids, flags,
                      limits, mount, text, text, no, text, text, no, data, data,
                      no, no);
  exercise_specialize(kSpecializeSysprop, env, clazz, uid, gid, gids, flags,
                      limits, mount, text, text, no, text, text, no, data, data,
                      no, no, no);
  exercise_specialize(kSpecializeGrapheneSysprop, env, clazz, extra, uid, gid,
                      gids, flags, limits, mount, text, text, no, text, text,
                      no, data, data, no, no, no);
  exercise_specialize(kSpecializeCgroup, env, clazz, uid, uid, gid, gids, flags,
                      limits, mount, text, text, no, text, text, no, data, data,
                      no, no, no);
  exercise_specialize(kSpecializeGrapheneCgroup, env, clazz, extra, uid, uid,
                      gid, gids, flags, limits, mount, text, text, no, text,
                      text, no, data, data, no, no, no);
  exercise_fork_fd_sweep();
  exercise_high_fd_and_fdsan_sweep();
  exercise_usap_and_jni_exception_guards();
  puts("PASS exemptFd: five specialize signatures, callback lifetime, module "
       "fork dispatch, high-fd/fdsan, JNI failures, child isolation and fd "
       "preservation/cleanup");
}
