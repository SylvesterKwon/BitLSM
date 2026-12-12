#include <gtest/gtest.h>
#include <rocksdb/filter_policy.h>

#include <cstdio>
#include <string>
#include <vector>

#include "bit_lsm_perf_context.h"
#include "test_util/bitlsm_test_base.h"

using namespace bit_lsm;

namespace {

BitLSMOptions ContOpt() {
  BitLSMOptions o;
  o.attr_num = 1;
  o.attr_specs = {AttrSpec(IndexType::kRange, PhysicalType::kFloat, 8)};
  o.read_seqno = 0;
  o.rho = 0.5;
  return o;
}

BitLSMQuery FullRange() {
  return BitLSMQuery(
      std::vector<QueryCondition>{{0, CompareOp::GREATER_EQUAL, 0.0}});
}

void FillRows(BitLSM& db, int n, int start = 0) {
  const std::string payload(32, 'p');
  for (int i = start; i < start + n; ++i) {
    char key[16];
    std::snprintf(key, sizeof(key), "k%05d", i);
    ASSERT_TRUE(db.Put(key, {static_cast<double>(i)}, payload).ok());
  }
}

// Scan telemetry the iterator already keeps, for comparison.
struct ScanCounts {
  uint64_t rows = 0;
  uint64_t checked = 0;
  uint64_t skipped = 0;
};

ScanCounts Drain(BitLSM& db) {
  BitLSMQuery q = FullRange();
  auto it = db.NewIterator(q);
  ScanCounts c;
  for (it->SeekToFirst(); it->Valid(); it->Next()) ++c.rows;
  EXPECT_TRUE(it->status().ok());
  c.checked = it->TEST_CheckedKeys();
  c.skipped = it->TEST_SkippedKeys();
  return c;
}

uint64_t BurnCpuNanos() {
  const uint64_t start = ThreadCpuNanos();
  volatile uint64_t sink = 0;
  for (uint64_t i = 0; i < 2000000; ++i) sink = sink + i;
  return ThreadCpuNanos() - start;
}

}  // namespace

TEST(PerfContextTest, ScopeIsInertWhileDisabled) {
  PerfContext* perf = GetPerfContext();
  ASSERT_FALSE(perf->enabled);
  {
    PerfPhaseScope scope(kPerfIndexEval);
    BurnCpuNanos();
    EXPECT_EQ(perf->phase, kPerfOther);
  }
  EXPECT_EQ(perf->TotalCpuNanos(), 0u);
}

TEST(PerfContextTest, NestedScopesChargeExclusively) {
  PerfContext* perf = GetPerfContext();
  // Bracket the span from outside so it bounds what the context measured.
  const uint64_t span_start = ThreadCpuNanos();
  perf->Start();
  uint64_t outer = 0, inner = 0;
  {
    PerfPhaseScope fetch(kPerfFetchValidate);
    outer += BurnCpuNanos();
    {
      PerfPhaseScope index(kPerfIndexEval);
      EXPECT_EQ(perf->phase, kPerfIndexEval);
      inner += BurnCpuNanos();
    }
    EXPECT_EQ(perf->phase, kPerfFetchValidate);
    outer += BurnCpuNanos();
  }
  EXPECT_EQ(perf->phase, kPerfOther);
  perf->Stop();
  const uint64_t span = ThreadCpuNanos() - span_start;

  EXPECT_FALSE(perf->enabled);
  // Each phase holds at least the work done inside it and the phases
  // together hold no more than the span.
  EXPECT_GE(perf->cpu_ns[kPerfFetchValidate], outer);
  EXPECT_GE(perf->cpu_ns[kPerfIndexEval], inner);
  EXPECT_LE(perf->TotalCpuNanos(), span);
  EXPECT_LT(perf->cpu_ns[kPerfIndexEval], inner + outer);
}

TEST(PerfContextTest, StartZeroesThePreviousSpan) {
  PerfContext* perf = GetPerfContext();
  perf->Start();
  perf->candidates = 7;
  {
    PerfPhaseScope scope(kPerfFreshness);
    BurnCpuNanos();
  }
  perf->Stop();
  ASSERT_GT(perf->cpu_ns[kPerfFreshness], 0u);

  perf->Start();
  perf->Stop();
  EXPECT_EQ(perf->candidates, 0u);
  EXPECT_EQ(perf->cpu_ns[kPerfFreshness], 0u);
}

TEST_F(BitLSMTestBase, ScanLeavesDisabledContextUntouched) {
  BitLSM& db = OpenDB(ContOpt());
  FillRows(db, 1000);
  ASSERT_TRUE(db.Flush().ok());

  PerfContext* perf = GetPerfContext();
  *perf = PerfContext();
  EXPECT_EQ(Drain(db).rows, 1000u);
  EXPECT_EQ(perf->TotalCpuNanos(), 0u);
  EXPECT_EQ(perf->candidates, 0u);
  EXPECT_EQ(perf->index_units, 0u);
  EXPECT_EQ(perf->freshness_skipped + perf->freshness_multiget, 0u);
  EXPECT_EQ(perf->memtable_entries, 0u);
}

// Two bloom-filtered L0 files: no whole-scan authority, so every verified
// candidate goes through the per-key check.
TEST_F(BitLSMTestBase, SstScanFillsPhasesAndCounters) {
  table_options_.filter_policy.reset(rocksdb::NewBloomFilterPolicy(10));
  BitLSM& db = OpenDB(ContOpt());
  FillRows(db, 1000, 0);
  ASSERT_TRUE(db.Flush().ok());
  FillRows(db, 1000, 1000);
  ASSERT_TRUE(db.Flush().ok());

  PerfContext* perf = GetPerfContext();
  perf->Start();
  const ScanCounts c = Drain(db);
  perf->Stop();

  ASSERT_EQ(c.rows, 2000u);
  EXPECT_EQ(perf->candidates, 2000u);
  EXPECT_GT(perf->index_units, 0u);
  EXPECT_EQ(perf->freshness_skipped + perf->freshness_multiget, c.checked);
  EXPECT_EQ(perf->freshness_skipped, c.skipped);
  EXPECT_EQ(perf->memtable_entries, 0u);
  EXPECT_GT(perf->cpu_ns[kPerfIndexEval], 0u);
  EXPECT_GT(perf->cpu_ns[kPerfFetchValidate], 0u);
  EXPECT_GT(perf->cpu_ns[kPerfFreshness], 0u);
  EXPECT_EQ(perf->phase, kPerfOther);
}

TEST_F(BitLSMTestBase, MemtableScanCountsVisitedEntries) {
  BitLSM& db = OpenDB(ContOpt());
  FillRows(db, 500);

  PerfContext* perf = GetPerfContext();
  perf->Start();
  const ScanCounts c = Drain(db);
  perf->Stop();

  ASSERT_EQ(c.rows, 500u);
  EXPECT_EQ(perf->memtable_entries, 500u);
  EXPECT_GT(perf->cpu_ns[kPerfMemtableScan], 0u);
  EXPECT_EQ(perf->candidates, 0u);
}

// A settled single-level DB answers from the scan rows: every candidate
// counts as skipped and none is re-fetched.
TEST_F(BitLSMTestBase, AuthoritativeScanCountsSkippedCandidates) {
  BitLSM& db = OpenDB(ContOpt());
  FillRows(db, 1000);
  ASSERT_TRUE(db.Flush().ok());
  rocksdb::CompactRangeOptions cro;
  cro.bottommost_level_compaction = rocksdb::BottommostLevelCompaction::kForce;
  ASSERT_TRUE(db.GetInternalDB()->CompactRange(cro, nullptr, nullptr).ok());

  PerfContext* perf = GetPerfContext();
  perf->Start();
  const ScanCounts c = Drain(db);
  perf->Stop();

  ASSERT_EQ(c.rows, 1000u);
  EXPECT_EQ(perf->freshness_skipped, 1000u);
  EXPECT_EQ(perf->freshness_multiget, 0u);
  EXPECT_EQ(perf->cpu_ns[kPerfFreshness], 0u);
}
