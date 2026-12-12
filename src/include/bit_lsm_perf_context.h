#pragma once

#include <cstdint>
#include <ctime>

namespace bit_lsm {

// Read-path phases. A thread is in exactly one phase at a time, so the
// per-phase CPU times of a measured span sum to the thread's CPU time over
// that span.
enum PerfPhase : uint8_t {
  // Everything no scope claims: iterator setup, query compilation, result
  // consumption.
  kPerfOther = 0,
  // Per-SST candidate identification: bin loads, OR within a predicate, AND
  // across predicates, the candidate block list, and the release of those
  // bitmaps.
  kPerfIndexEval,
  // Data block reads, decode and per-row verification, including the merge
  // of the per-level streams that pulls them.
  kPerfFetchValidate,
  // Shadow check of the verified candidates and the MultiGet re-fetch of
  // the ones it cannot clear.
  kPerfFreshness,
  kPerfMemtableScan,
  // Slots from here on are for embedders that mark their own read paths.
  kPerfFirstUserPhase = 8,
  kPerfMaxPhases = 16,
};

// CPU time consumed by the calling thread, in nanoseconds.
inline uint64_t ThreadCpuNanos() {
  timespec ts;
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull +
         static_cast<uint64_t>(ts.tv_nsec);
}

// Per-thread read-path accounting, off by default. Between Start() and
// Stop() the thread's CPU time accumulates into cpu_ns[] by phase and the
// counters below fill in. While disabled, a PerfPhaseScope costs one branch
// and the counters stay untouched.
struct PerfContext {
  bool enabled = false;
  uint8_t phase = kPerfOther;
  uint64_t phase_start_ns = 0;
  uint64_t cpu_ns[kPerfMaxPhases] = {};

  // Bins read to build query bitmaps, summed over SSTs.
  uint64_t index_units = 0;
  // Set bits of the query bitmaps, summed over SSTs: rows handed to
  // fetch and verification.
  uint64_t candidates = 0;
  // Verified candidates served from the scan row without a re-fetch.
  uint64_t freshness_skipped = 0;
  // Verified candidates re-fetched through MultiGet.
  uint64_t freshness_multiget = 0;
  // Memtable entries visited.
  uint64_t memtable_entries = 0;

  // Zeroes the accounting and begins a span in kPerfOther.
  void Start() {
    *this = PerfContext();
    enabled = true;
    phase_start_ns = ThreadCpuNanos();
  }

  // Ends the span: charges the tail to the current phase and disables.
  void Stop() {
    if (!enabled) return;
    cpu_ns[phase] += ThreadCpuNanos() - phase_start_ns;
    phase = kPerfOther;
    enabled = false;
  }

  // Charges the time since the last switch to the current phase and enters
  // `next`. Returns the phase left. Re-entering the current phase reads no
  // clock.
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

// The calling thread's context.
inline PerfContext* GetPerfContext() { return &tls_perf_context; }

// Enters `phase` for the enclosing scope and restores the previous phase on
// exit. Scopes nest: an inner scope's time is excluded from the outer phase.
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
