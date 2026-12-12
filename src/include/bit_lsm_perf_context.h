#pragma once

#include <cstdint>
#include <ctime>

namespace bit_lsm {

// Read-path phases. A thread is in exactly one at a time.
enum PerfPhase : uint8_t {
  kPerfOther = 0,
  kPerfIndexEval,      // per-SST bitmap evaluation
  kPerfFetchValidate,  // data block reads and per-row verification
  kPerfFreshness,      // shadow check and MultiGet re-fetch
  kPerfMemtableScan,
  kPerfFirstUserPhase = 8,  // slots from here are for embedders
  kPerfMaxPhases = 16,
};

inline uint64_t ThreadCpuNanos() {
  timespec ts;
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull +
         static_cast<uint64_t>(ts.tv_nsec);
}

// Per-thread CPU accounting of a scan, off by default.
struct PerfContext {
  bool enabled = false;
  uint8_t phase = kPerfOther;
  uint64_t phase_start_ns = 0;
  uint64_t cpu_ns[kPerfMaxPhases] = {};

  uint64_t index_units = 0;  // bins read
  uint64_t candidates = 0;   // query bitmap set bits
  uint64_t freshness_skipped = 0;
  uint64_t freshness_multiget = 0;
  uint64_t memtable_entries = 0;

  void Start() {
    *this = PerfContext();
    enabled = true;
    phase_start_ns = ThreadCpuNanos();
  }

  void Stop() {
    if (!enabled) return;
    cpu_ns[phase] += ThreadCpuNanos() - phase_start_ns;
    phase = kPerfOther;
    enabled = false;
  }

  // Returns the phase left.
  uint8_t SwitchPhase(uint8_t next) {
    const uint8_t prev = phase;
    if (next == prev) return prev;
    const uint64_t now = ThreadCpuNanos();
    cpu_ns[prev] += now - phase_start_ns;
    phase_start_ns = now;
    phase = next;
    return prev;
  }

  uint64_t TotalCpuNanos() const {
    uint64_t total = 0;
    for (uint64_t ns : cpu_ns) total += ns;
    return total;
  }
};

inline constinit thread_local PerfContext tls_perf_context;

inline PerfContext* GetPerfContext() { return &tls_perf_context; }

// Enters `phase` for the enclosing scope. Scopes nest.
class PerfPhaseScope {
 public:
  explicit PerfPhaseScope(uint8_t phase) {
    PerfContext* ctx = GetPerfContext();
    if (!ctx->enabled) return;
    active_ = true;
    prev_ = ctx->SwitchPhase(phase);
  }
  ~PerfPhaseScope() {
    if (!active_) return;
    PerfContext* ctx = GetPerfContext();
    if (ctx->enabled) ctx->SwitchPhase(prev_);
  }
  PerfPhaseScope(const PerfPhaseScope&) = delete;
  PerfPhaseScope& operator=(const PerfPhaseScope&) = delete;

 private:
  bool active_ = false;
  uint8_t prev_ = kPerfOther;
};

}  // namespace bit_lsm
