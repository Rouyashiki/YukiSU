#include "userspace/zygisk/core/src/module_exceptions.hpp"

#include <atomic>
#include <cassert>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <pthread.h>
#include <signal.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace boundary = yukizygisk::module_exceptions;

namespace {

pid_t host_tid() noexcept { return static_cast<pid_t>(syscall(SYS_gettid)); }

bool g_keep_going = false;
int g_outer_calls = 0;
int g_inner_calls = 0;
int g_fork_phase_seen = 0;

bool throwing_visitor(const char *, void *, size_t, void *) { throw 42; }

bool nested_visitor(const char *, void *, size_t, void *opaque) {
  auto *expect_active = static_cast<bool *>(opaque);
  assert(boundary::boundary_active_on_current_thread());
  *expect_active = boundary::boundary_active_on_current_thread();
  ++g_inner_calls;
  return true;
}

void nested_entry(zygisk::internal::api_table *, _JNIEnv *) {
  assert(boundary::boundary_active_on_current_thread());
  ++g_outer_calls;
  bool inner_seen = false;
  assert(boundary::visit_symbol(nested_visitor, "sym", nullptr, 0, &inner_seen,
                                &g_keep_going));
  assert(inner_seen && g_keep_going);
  assert(boundary::boundary_active_on_current_thread());
}

void throwing_entry(zygisk::internal::api_table *, _JNIEnv *) {
  assert(boundary::boundary_active_on_current_thread());
  throw 7;
}

struct Barrier {
  std::atomic<int> arrived{0};
  std::atomic<bool> release{false};
};

void *overflow_worker(void *opaque) {
  auto *b = static_cast<Barrier *>(opaque);
  struct State {
    Barrier *barrier;
    bool active_inside = false;
  } state{b};
  auto fn = +[](zygisk::internal::api_table *, _JNIEnv *env) {
    auto *s = reinterpret_cast<State *>(env);
    s->active_inside = boundary::boundary_active_on_current_thread();
    s->barrier->arrived.fetch_add(1, std::memory_order_release);
    while (!s->barrier->release.load(std::memory_order_acquire))
      usleep(100);
    assert(boundary::boundary_active_on_current_thread());
  };
  assert(boundary::entry(fn, nullptr, reinterpret_cast<_JNIEnv *>(&state)));
  assert(state.active_inside);
  return nullptr;
}

struct SleepSync {
  int ready_pipe[2]{-1, -1};
  int release_pipe[2]{-1, -1};
};

void *sleeping_boundary_worker(void *opaque) {
  auto *sync = static_cast<SleepSync *>(opaque);
  auto fn = +[](zygisk::internal::api_table *, _JNIEnv *env) {
    auto *s = reinterpret_cast<SleepSync *>(env);
    assert(boundary::boundary_active_on_current_thread());
    const char ch = 'r';
    assert(write(s->ready_pipe[1], &ch, 1) == 1);
    char wait_ch = 0;
    assert(read(s->release_pipe[0], &wait_ch, 1) == 1);
  };
  assert(boundary::entry(fn, nullptr, reinterpret_cast<_JNIEnv *>(sync)));
  return nullptr;
}

void fork_inside_entry(zygisk::internal::api_table *, _JNIEnv *) {
  assert(boundary::boundary_active_on_current_thread());
  const pid_t parent_tid = host_tid();
  const pid_t pid = fork();
  assert(pid >= 0);
  if (pid == 0) {
    boundary::after_fork_child(parent_tid);
    assert(boundary::boundary_active_on_current_thread());
    g_fork_phase_seen = 1;
    return;
  }
  int status = 0;
  assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
         WEXITSTATUS(status) == 0);
}

void fork_parent_clean_exit(zygisk::internal::api_table *, _JNIEnv *) {
  fork_inside_entry(nullptr, nullptr);
  if (g_fork_phase_seen == 1) {
    assert(boundary::boundary_active_on_current_thread());
    return;
  }
}

struct OverflowCaseState {
  std::atomic<int> holders_arrived{0};
  std::atomic<bool> release{false};
};

volatile sig_atomic_t g_overflow_sig_seen = 0;

bool sig_visit_cb(const char *, void *, size_t, void *) { return true; }

void overflow_sigusr1_handler(int) {
  bool keep = false;
  assert(
      boundary::visit_symbol(sig_visit_cb, "sig", nullptr, 0, nullptr, &keep));
  assert(keep);
  g_overflow_sig_seen = 1;
}

void *overflow_holder_worker(void *opaque) {
  auto *st = static_cast<OverflowCaseState *>(opaque);
  auto fn = +[](zygisk::internal::api_table *, _JNIEnv *env) {
    auto *s = reinterpret_cast<OverflowCaseState *>(env);
    s->holders_arrived.fetch_add(1, std::memory_order_acq_rel);
    while (!s->release.load(std::memory_order_acquire))
      usleep(100);
  };
  assert(boundary::entry(fn, nullptr, reinterpret_cast<_JNIEnv *>(st)));
  return nullptr;
}

void *overflow_leader_worker(void *opaque) {
  auto *st = static_cast<OverflowCaseState *>(opaque);
  auto fn = +[](zygisk::internal::api_table *, _JNIEnv *) {
    assert(boundary::boundary_active_on_current_thread());
    assert(raise(SIGUSR1) == 0);
    assert(g_overflow_sig_seen == 1);
    const pid_t parent_tid = host_tid();
    sigset_t before_mask{};
    assert(pthread_sigmask(SIG_SETMASK, nullptr, &before_mask) == 0);
    assert(!sigismember(&before_mask, SIGSEGV) &&
           !sigismember(&before_mask, SIGUSR1));
    yukilinker_c_exception_prepare_fork();
    bool reenter_keep = false;
    assert(boundary::visit_symbol(sig_visit_cb, "fork_reenter", nullptr, 0,
                                  nullptr, &reenter_keep) &&
           reenter_keep);
    const pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
      boundary::after_fork_child(parent_tid);
      boundary::after_fork_child(0);
      sigset_t child_mask{};
      assert(pthread_sigmask(SIG_SETMASK, nullptr, &child_mask) == 0);
      assert(!sigismember(&child_mask, SIGSEGV) &&
             !sigismember(&child_mask, SIGUSR1));
      assert(boundary::boundary_active_on_current_thread());
      g_fork_phase_seen = 2;
      return;
    }
    yukilinker_c_exception_after_fork_parent();
    sigset_t parent_mask{};
    assert(pthread_sigmask(SIG_SETMASK, nullptr, &parent_mask) == 0);
    assert(!sigismember(&parent_mask, SIGSEGV) &&
           !sigismember(&parent_mask, SIGUSR1));
    int status = 0;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
           WEXITSTATUS(status) == 0);
  };
  assert(boundary::entry(fn, nullptr, reinterpret_cast<_JNIEnv *>(st)));
  if (g_fork_phase_seen == 2) {
    assert(!boundary::boundary_active_on_current_thread());
    _exit(0);
  }
  return nullptr;
}

} // namespace

int main() {
  // 1. Single-thread enter/exit and nested reentrancy.
  assert(!boundary::boundary_active_on_current_thread());
  assert(!boundary::local_exception_caught());
  assert(!boundary::any_exception_caught());
  assert(boundary::entry(nested_entry, nullptr, nullptr));
  assert(g_outer_calls == 1 && g_inner_calls == 1);
  assert(!boundary::boundary_active_on_current_thread());
  assert(!boundary::local_exception_caught());

  // 2. Concurrent overflow (>64 threads) + cross-thread isolation + cleanup.
  {
    SleepSync sync{};
    assert(pipe(sync.ready_pipe) == 0 && pipe(sync.release_pipe) == 0);
    pthread_t worker{};
    assert(pthread_create(&worker, nullptr, sleeping_boundary_worker, &sync) ==
           0);
    char ready = 0;
    assert(read(sync.ready_pipe[0], &ready, 1) == 1);
    assert(!boundary::boundary_active_on_current_thread());

    // Fork while foreign worker holds an active slot; child clears it.
    const pid_t caller_tid = host_tid();
    const pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
      boundary::after_fork_child(caller_tid);
      assert(!boundary::boundary_active_on_current_thread());
      _exit(0);
    }
    int status = 0;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
           WEXITSTATUS(status) == 0);

    const char go = 'g';
    assert(write(sync.release_pipe[1], &go, 1) == 1);
    assert(pthread_join(worker, nullptr) == 0);
    close(sync.ready_pipe[0]);
    close(sync.ready_pipe[1]);
    close(sync.release_pipe[0]);
    close(sync.release_pipe[1]);
  }

  {
    constexpr int kWorkers = 72;
    Barrier barrier{};
    std::vector<pthread_t> threads(kWorkers);
    for (int i = 0; i < kWorkers; ++i)
      assert(pthread_create(&threads[i], nullptr, overflow_worker, &barrier) ==
             0);
    while (barrier.arrived.load(std::memory_order_acquire) < kWorkers)
      usleep(100);
    assert(boundary::boundary_active_on_current_thread());
    barrier.release.store(true, std::memory_order_release);
    for (pthread_t t : threads)
      assert(pthread_join(t, nullptr) == 0);
    assert(!boundary::boundary_active_on_current_thread());
  }

  // 3. Fork inside active boundary preserves slot across after_fork_child and
  // cleans up cleanly when returning from the frame in the child.
  {
    const pid_t probe = fork();
    assert(probe >= 0);
    if (probe == 0) {
      assert(boundary::entry(fork_parent_clean_exit, nullptr, nullptr));
      assert(!boundary::boundary_active_on_current_thread());
      _exit(0);
    }
    int status = 0;
    assert(waitpid(probe, &status, 0) == probe && WIFEXITED(status) &&
           WEXITSTATUS(status) == 0);
  }

  // 4. Caught exception resets active scope and sets local/any caught flags.
  assert(!boundary::entry(throwing_entry, nullptr, nullptr));
  assert(!boundary::boundary_active_on_current_thread());
  assert(boundary::local_exception_caught());
  assert(boundary::any_exception_caught());
  assert(!boundary::visit_symbol(throwing_visitor, "bad", nullptr, 0, nullptr,
                                 &g_keep_going));
  assert(!g_keep_going);
  assert(!boundary::boundary_active_on_current_thread());

  assert(!boundary::boundary_active_on_current_thread());

  // 5. Overflow table (>64 threads): SIGUSR1 reentrancy + coordinated fork.
  {
    OverflowCaseState st{};
    g_overflow_sig_seen = 0;
    struct sigaction sa{}, old_sa{};
    sa.sa_handler = overflow_sigusr1_handler;
    sigemptyset(&sa.sa_mask);
    assert(sigaction(SIGUSR1, &sa, &old_sa) == 0);
    constexpr int kHolders = 71;
    std::vector<pthread_t> holders(kHolders);
    for (int i = 0; i < kHolders; ++i)
      assert(pthread_create(&holders[i], nullptr, overflow_holder_worker,
                            &st) == 0);
    while (st.holders_arrived.load(std::memory_order_acquire) < kHolders)
      usleep(100);
    // All 64 lock-free slots are occupied; leader is guaranteed in overflow.
    pthread_t leader{};
    assert(pthread_create(&leader, nullptr, overflow_leader_worker, &st) == 0);
    assert(pthread_join(leader, nullptr) == 0);
    st.release.store(true, std::memory_order_release);
    for (pthread_t t : holders)
      assert(pthread_join(t, nullptr) == 0);
    assert(sigaction(SIGUSR1, &old_sa, nullptr) == 0);
    assert(!boundary::boundary_active_on_current_thread());
  }

  // 6. Catching a module exception during outer unwinding preserves outer
  // std::uncaught_exceptions().
  {
    struct OuterUnwindProbe {
      ~OuterUnwindProbe() {
        assert(std::uncaught_exceptions() == 1);
        assert(!boundary::entry(throwing_entry, nullptr, nullptr));
        assert(std::uncaught_exceptions() == 1);
      }
    };
    try {
      OuterUnwindProbe probe;
      throw 1;
    } catch (int) {
    }
    assert(std::uncaught_exceptions() == 0);
    assert(!boundary::boundary_active_on_current_thread());
  }

  puts("PASS: module_exception_scope_test");
  return 0;
}
