#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace zygiskd {

/* One-byte request protocol. */
enum class Request : uint8_t {
  GetProcessFlags = 1,
  GetModuleCount = 2,
  GetModuleFd = 3,
  ConnectCompanion = 4,
  GetModuleDir = 5,
  GetConfig = 6, // -> struct yz_config (runtime config from yzconfig.json)
  // 8-9 reserved
  Log = 10,
  PatchText = 11,
  PatchTextV2 = 29,
  ReportZygote = 12,
  GetNativeModuleCount = 13,
  GetNativeModuleInfo = 14,
  GetNativeModuleFd = 15,
  ConnectNativeCompanion = 16,
  RestoreLoadPolicy = 17,
  ReportNativeInjection = 18,
  GetRuntimeGeneration = 21,
  WriteLog = 22,
  OpenHyosControlSession = 23,
  ReportHyosCallback = 24,
  GetModuleInfo = 25,
  ReportZygoteModule = 26,
  GetModuleLoadState = 27, // -> uint8_t: 0 available, 1 suspended, 2 invalid.
  GetHealth = 28,
  InstallCleanMountNs = 37,
  AcquireModuleBatch = 38,
  FinishModuleBatch = 39,
  QueryChildDecision = 40,
  QuiescePeers = 41,
};

inline constexpr uint32_t kQuiescePeersMax = 256;
inline constexpr uint32_t kQuiescedPeerFlagExited = 1u << 0;
inline constexpr size_t kQuiesceWorkersMax = 16;

class QuiesceWorkerGate;

class QuiesceWorkerLease {
public:
  constexpr QuiesceWorkerLease() noexcept = default;
  QuiesceWorkerLease(const QuiesceWorkerLease &) = delete;
  QuiesceWorkerLease &operator=(const QuiesceWorkerLease &) = delete;
  QuiesceWorkerLease(QuiesceWorkerLease &&other) noexcept
      : gate_(other.gate_), peer_pid_(other.peer_pid_) {
    other.gate_ = nullptr;
    other.peer_pid_ = 0;
  }
  QuiesceWorkerLease &operator=(QuiesceWorkerLease &&other) noexcept {
    if (this != &other) {
      reset();
      gate_ = other.gate_;
      peer_pid_ = other.peer_pid_;
      other.gate_ = nullptr;
      other.peer_pid_ = 0;
    }
    return *this;
  }
  ~QuiesceWorkerLease() noexcept { reset(); }

  explicit operator bool() const noexcept {
    return gate_ != nullptr && peer_pid_ > 0;
  }
  void reset() noexcept;

private:
  friend class QuiesceWorkerGate;
  QuiesceWorkerLease(QuiesceWorkerGate *gate, int32_t peer_pid) noexcept
      : gate_(gate), peer_pid_(peer_pid) {}

  QuiesceWorkerGate *gate_ = nullptr;
  int32_t peer_pid_ = 0;
};

class QuiesceWorkerGate {
public:
  constexpr QuiesceWorkerGate() noexcept = default;
  QuiesceWorkerGate(const QuiesceWorkerGate &) = delete;
  QuiesceWorkerGate &operator=(const QuiesceWorkerGate &) = delete;

  QuiesceWorkerLease try_acquire(int32_t peer_pid) noexcept {
    if (peer_pid <= 0)
      return {};
    lock();
    size_t free_slot = kQuiesceWorkersMax;
    for (size_t i = 0; i < kQuiesceWorkersMax; ++i) {
      if (active_pids_[i] == peer_pid) {
        unlock();
        return {};
      }
      if (active_pids_[i] == 0 && free_slot == kQuiesceWorkersMax)
        free_slot = i;
    }
    if (free_slot == kQuiesceWorkersMax) {
      unlock();
      return {};
    }
    active_pids_[free_slot] = peer_pid;
    unlock();
    return QuiesceWorkerLease(this, peer_pid);
  }

private:
  friend class QuiesceWorkerLease;

  void release(int32_t peer_pid) noexcept {
    if (peer_pid <= 0)
      return;
    lock();
    for (size_t i = 0; i < kQuiesceWorkersMax; ++i) {
      if (active_pids_[i] == peer_pid) {
        active_pids_[i] = 0;
        break;
      }
    }
    unlock();
  }

  void lock() noexcept {
    while (lock_.test_and_set(std::memory_order_acquire)) {
    }
  }
  void unlock() noexcept { lock_.clear(std::memory_order_release); }

  std::atomic_flag lock_ = ATOMIC_FLAG_INIT;
  int32_t active_pids_[kQuiesceWorkersMax]{};
};

inline void QuiesceWorkerLease::reset() noexcept {
  if (gate_ != nullptr && peer_pid_ > 0)
    gate_->release(peer_pid_);
  gate_ = nullptr;
  peer_pid_ = 0;
}

struct QuiescedPeerFrame {
  int32_t tid;
  uint32_t flags;
  uint64_t pc;
  uint64_t sp;
  uint64_t lr;
  uint64_t arch_flags;
};
static_assert(sizeof(QuiescedPeerFrame) == 40);

struct InstallCleanMountNsRequest {
  uint32_t generation;
  uint32_t reserved;
  uint64_t user_status_ptr;
};
static_assert(sizeof(InstallCleanMountNsRequest) == 16);

inline constexpr uint8_t kCleanMountNsAckFailed = 0;
inline constexpr uint8_t kCleanMountNsAckScheduled = 1;
inline constexpr uint8_t kCleanMountNsAckDisabled = 2;

enum class LogLevel : uint8_t {
  Debug = 0,
  Info = 1,
  Warning = 2,
  Error = 3,
};

enum class LogSource : uint8_t {
  Daemon = 0,
  Zygisk = 1,
  Native = 2,
  Linker = 3,
};

inline constexpr uint16_t kLogMessageMax = 1024;

struct LogHeader {
  LogLevel level;
  LogSource source;
  uint16_t length;
};

static_assert(sizeof(LogHeader) == 4);

inline constexpr uint32_t kNativeModuleNameMax = 64;
inline constexpr uint32_t kNativeModuleTargetMax = 256;
inline constexpr uint32_t kNativeModulePathMax = 512;

struct NativeModuleInfo {
  uint8_t target_type;
  uint8_t has_companion;
  uint16_t reserved;
  char module_id[kNativeModuleNameMax];
  char target[kNativeModuleTargetMax];
  char lib_path[kNativeModulePathMax];
};

struct ModuleInfo {
  char module_id[kNativeModuleNameMax];
};

struct ZygoteModuleReport {
  uint32_t zygote_pid;
  uint32_t generation;
  uint8_t state;
  uint8_t reserved[3];
  char module_id[kNativeModuleNameMax];
};

static_assert(sizeof(ModuleInfo) == 64);
static_assert(sizeof(ZygoteModuleReport) == 76);

inline constexpr uint32_t kBatchChunkMaxFds = 16;

enum ModuleBatchEntryFlags : uint8_t {
  kModuleBatchSuspended = 1u << 0,
  kModuleBatchHasImageFd = 1u << 1,
  kModuleBatchHasDepDirFd = 1u << 2,
  kModuleBatchFixedLabel = 1u << 3,
  kModuleBatchDeferred = 1u << 4,
  kModuleBatchLoadFailed = 1u << 5,
};

struct AcquireModuleBatchRequest {
  uint64_t requested_mask;
  uint8_t premap_only;
  uint8_t include_mask_only;
  uint16_t reserved;
  uint32_t reserved2;
};

struct ModuleBatchHeader {
  uint64_t catalog_cookie;
  uint8_t config_bytes[4];
  uint32_t total_modules;
  uint8_t fixed_policy_active;
  uint8_t policy_armed;
  uint16_t reserved;
  uint32_t reserved2;
};

struct ModuleBatchEntry {
  uint32_t id;
  uint8_t flags;
  uint8_t reserved[3];
  char module_id[kNativeModuleNameMax];
};

struct ZygoteModuleOutcome {
  uint32_t id;
  uint8_t state;
  uint8_t reserved[3];
  char module_id[kNativeModuleNameMax];
};

struct FinishModuleBatchRequest {
  uint32_t zygote_pid;
  uint32_t generation;
  uint32_t report_count;
  uint8_t restore_policy;
  uint8_t reserved[3];
};

inline constexpr uint8_t kFinishBatchAckHandled = 1u << 0;
inline constexpr uint8_t kFinishBatchAckPolicyRestored = 1u << 1;
inline constexpr uint8_t kFinishBatchAckReportsAccepted = 1u << 2;

struct QueryChildDecisionRequest {
  uint32_t uid;
};

struct QueryChildDecisionResponse {
  uint64_t catalog_cookie;
  uint64_t suspended_mask_low64;
  uint32_t process_flags;
  uint8_t config_bytes[4];
  uint32_t total_modules;
  uint32_t reserved;
};

static_assert(sizeof(AcquireModuleBatchRequest) == 16);
static_assert(sizeof(ModuleBatchHeader) == 24);
static_assert(sizeof(ModuleBatchEntry) == 72);
static_assert(sizeof(ZygoteModuleOutcome) == 72);
static_assert(sizeof(FinishModuleBatchRequest) == 16);
static_assert(sizeof(QueryChildDecisionRequest) == 4);
static_assert(sizeof(QueryChildDecisionResponse) == 32);

#if defined(__LP64__)
inline constexpr char kDaemonLabel[] = "zygiskd64";
#else
inline constexpr char kDaemonLabel[] = "zygiskd32";
#endif // #if defined(__LP64__)

} // namespace zygiskd

extern "C" int zygiskd_main();
