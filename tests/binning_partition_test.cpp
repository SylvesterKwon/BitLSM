#include <gtest/gtest.h>
#include <rocksdb/db.h>
#include <rocksdb/user_defined_index.h>

#include <cstring>
#include <set>
#include <string>
#include <vector>

#include "bit_lsm_encoding.h"
#include "bit_lsm_utils.h"
#include "sabi.h"
#include "test_util/bitlsm_test_base.h"
#include "test_util/status_matchers.h"

using namespace bit_lsm;
using UDIB = rocksdb::UserDefinedIndexBuilder;

namespace {

// Single kRange double attr whose values are a handful of integers.
BitLSMOptions F64Options() {
  BitLSMOptions o;
  o.attr_num = 1;
  o.attr_specs = {AttrSpec(IndexType::kRange, PhysicalType::kFloat, 8)};
  o.read_seqno = 0;
  o.rho = 0.02;  // bin budget 50, well past the value count
  return o;
}

// Builder plus the reader over its blob; the builder owns the bytes.
struct BuiltIndex {
  std::unique_ptr<SABIBuilder> builder;
  rocksdb::Slice blob;
  std::unique_ptr<SABIReader> reader;
};

BuiltIndex BuildF64Index(const std::vector<double>& values) {
  BitLSMOptions options = F64Options();
  const ValueLayout layout(options);
  BuiltIndex built;
  built.builder = std::make_unique<SABIBuilder>(
      SABISchema::FromOptions(options),
      std::make_unique<ValueLayoutExtractor>(options));

  std::vector<std::string> keys, encoded;
  keys.reserve(values.size());
  encoded.reserve(values.size());
  for (size_t i = 0; i < values.size(); ++i) {
    keys.push_back("k" + std::to_string(i));
    std::string out;
    EncodeValue(layout, {values[i]}, "p", out);
    encoded.push_back(std::move(out));
    built.builder->OnKeyAdded(rocksdb::Slice(keys[i]), UDIB::ValueType::kValue,
                              rocksdb::Slice(encoded[i]));
  }
  std::string scratch;
  UDIB::BlockHandle block_handle{/*offset=*/100, /*size=*/4096};
  built.builder->AddIndexEntry(rocksdb::Slice(keys.back()), nullptr,
                               block_handle, &scratch);
  EXPECT_TRUE(built.builder->Finish(&built.blob).ok());
  built.reader = std::make_unique<SABIReader>(built.blob);
  return built;
}

// Candidates, not verified rows: this is a precision test, and Verified mode
// would filter the false positives away before they could be counted.
size_t CountCandidates(BitLSM& db, const BitLSMQuery& query) {
  const rocksdb::Snapshot* snap = db.GetInternalDB()->GetSnapshot();
  size_t n = 0;
  {
    BitLSMQuery q = query;
    auto it = db.NewIterator(q, ResultMode::Candidate, snap);
    EXPECT_NE(it, nullptr);
    if (it != nullptr)
      for (it->SeekToFirst(); it->Valid(); it->Next()) ++n;
  }
  db.GetInternalDB()->ReleaseSnapshot(snap);
  return n;
}

}  // namespace

// Three quarters of the rows sit on 1.0. A bin whose lower threshold is
// the comparand cannot satisfy a strict less-than, so reading it costs
// every one of those rows. Results are correct either way; only the
// candidate count shows it.
TEST_F(BitLSMTestBase, StrictLessThanExcludesTheBinItsBoundStartsAt) {
  BitLSMOptions options = DefaultOptions();
  options.rho = 0.1;  // ample bin budget; the attribute's 2 values cap it at 2
  auto& db = OpenDB(options);

  constexpr int kLow = 50;    // attr0 == 0.0
  constexpr int kHigh = 150;  // attr0 == 1.0, the point mass
  for (int i = 0; i < kLow; ++i)
    BITLSM_ASSERT_OK(
        db.Put("lo" + std::to_string(i), {0.0, std::string("x")}, "p"));
  for (int i = 0; i < kHigh; ++i)
    BITLSM_ASSERT_OK(
        db.Put("hi" + std::to_string(i), {1.0, std::string("x")}, "p"));
  BITLSM_ASSERT_OK(db.GetInternalDB()->Flush(rocksdb::FlushOptions()));

  const BitLSMQuery less(
      std::vector<QueryCondition>{{0, CompareOp::LESS, 1.0}});
  const BitLSMQuery less_equal(
      std::vector<QueryCondition>{{0, CompareOp::LESS_EQUAL, 1.0}});

  // `< 1.0` matches only the 0.0 rows, and no bin below the 1.0 threshold can
  // hold anything else, so the candidate set is exactly those rows.
  EXPECT_EQ(CountCandidates(db, less), static_cast<size_t>(kLow));
  // `<= 1.0` must still take the whole table; the two operators are no longer
  // handled by the same branch, so this is the guard on the other side.
  EXPECT_EQ(CountCandidates(db, less_equal), static_cast<size_t>(kLow + kHigh));

  // Each of the two values has its own bin, so the lower bound is as sharp as
  // the upper one: `> 0.0` drops the 0.0 bin.
  const BitLSMQuery greater_equal(
      std::vector<QueryCondition>{{0, CompareOp::GREATER_EQUAL, 1.0}});
  const BitLSMQuery greater(
      std::vector<QueryCondition>{{0, CompareOp::GREATER, 0.0}});
  EXPECT_EQ(CountCandidates(db, greater_equal), static_cast<size_t>(kHigh));
  EXPECT_EQ(CountCandidates(db, greater), static_cast<size_t>(kHigh));
}

// The range logic assumes every threshold is a stored value; that is what
// lets a strict `<` drop the bin its comparand starts.
TEST(BinningBoundarySnap, ThresholdsLandOnValuesThatOccur) {
  std::vector<double> values;
  const int mix[] = {6, 70, 12, 5, 3, 2, 2};  // percent per value
  for (int v = 0; v < 7; ++v)
    for (int n = 0; n < mix[v] * 60; ++n)
      values.push_back(static_cast<double>(v));
  BuiltIndex built = BuildF64Index(values);

  std::set<uint64_t> okeys;
  for (double v : values) okeys.insert(F64ToOkey(v));

  const auto& boundaries =
      std::get<BytesList>(built.reader->bitmap_index.binning_policy[0]);
  ASSERT_FALSE(boundaries.empty());
  for (size_t j = 0; j < boundaries.size(); ++j) {
    const uint64_t okey = OkeyFromBytes(boundaries[j]);
    EXPECT_TRUE(okeys.count(okey) > 0)
        << "threshold " << j << " = " << OkeyToF64(okey)
        << " is not a value any row holds";
  }
}

// Equal row mass alone would merge the light values and leave bins empty.
TEST(BinningBudget, EveryValueGetsItsOwnBinWhenTheBudgetCoversThem) {
  const std::vector<int> counts = {1, 1, 400, 2, 1, 1, 900, 1, 1, 1};
  std::vector<double> values;
  for (size_t v = 0; v < counts.size(); ++v)
    values.insert(values.end(), counts[v], static_cast<double>(v));
  BuiltIndex built = BuildF64Index(values);

  const auto& bm = built.reader->bitmap_index;
  ASSERT_EQ(bm.bitmap_nums[0], counts.size());
  const auto& boundaries = std::get<BytesList>(bm.binning_policy[0]);
  ASSERT_EQ(boundaries.size(), counts.size() + 1);
  for (size_t b = 0; b < counts.size(); ++b) {
    EXPECT_EQ(OkeyToF64(OkeyFromBytes(boundaries[b])), static_cast<double>(b));
    EXPECT_EQ(built.reader->BinCardinality(b), counts[b]) << "bin " << b;
  }
}

// More values than bins: light values must share, but no bin may go unused.
TEST(BinningBudget, NoBinIsLeftEmpty) {
  for (int distinct : {50, 51, 60, 99, 400}) {
    for (int heavy : {0, distinct / 2, distinct - 1}) {
      std::vector<double> values;
      for (int v = 0; v < distinct; ++v)
        values.insert(values.end(), v == heavy ? 5000 : 1,
                      static_cast<double>(v));
      BuiltIndex built = BuildF64Index(values);
      ASSERT_EQ(built.reader->bitmap_index.bitmap_nums[0], 50u);
      for (uint32_t b = 0; b < 50; ++b)
        EXPECT_GT(built.reader->BinCardinality(b), 0u)
            << "bin " << b << ", distinct " << distinct << ", heavy " << heavy;
    }
  }
}

// With one value per bin a range reads exactly the matching rows, wherever
// its bounds fall.
TEST_F(BitLSMTestBase, OneValueBinsGiveExactRangeCandidates) {
  BitLSMOptions options = F64Options();
  auto& db = OpenDB(options);
  const std::vector<int> counts = {3, 40, 1, 1, 25, 2};  // values 0, 10, ...
  int key = 0;
  for (size_t v = 0; v < counts.size(); ++v)
    for (int n = 0; n < counts[v]; ++n)
      BITLSM_ASSERT_OK(db.Put("k" + std::to_string(key++), {10.0 * v}, "p"));
  BITLSM_ASSERT_OK(db.GetInternalDB()->Flush(rocksdb::FlushOptions()));

  for (double lo = -5; lo <= 55; lo += 5) {
    for (double hi = lo; hi <= 60; hi += 5) {
      for (CompareOp lo_op : {CompareOp::GREATER, CompareOp::GREATER_EQUAL}) {
        for (CompareOp hi_op : {CompareOp::LESS, CompareOp::LESS_EQUAL}) {
          size_t expected = 0;
          for (size_t v = 0; v < counts.size(); ++v) {
            const double x = 10.0 * v;
            if ((lo_op == CompareOp::GREATER ? x > lo : x >= lo) &&
                (hi_op == CompareOp::LESS ? x < hi : x <= hi))
              expected += counts[v];
          }
          const BitLSMQuery q(
              std::vector<OrClause>{{{0, lo_op, lo}}, {{0, hi_op, hi}}});
          EXPECT_EQ(CountCandidates(db, q), expected)
              << "lo " << lo << " hi " << hi << " strict_lo "
              << (lo_op == CompareOp::GREATER) << " strict_hi "
              << (hi_op == CompareOp::LESS);
        }
      }
    }
  }
}

// Older blobs can have as many bins as distinct values and still pack several
// values into one bin, with another bin empty. The bin lo falls in must be
// read there: it can hold values above lo.
TEST(BinningBudget, AnEmptyBinKeepsTheBinTheLowerBoundFallsIn) {
  BuiltIndex built = BuildF64Index({0.0, 10.0, 20.0});
  SABICondition cond;
  cond.attr_idx = 0;
  cond.win =
      ByteInterval::FromOp(CompareOp::GREATER, OkeyToBytes(F64ToOkey(5.0)));
  BinSelection sel;
  ASSERT_TRUE(built.reader->SelectBins(cond, &sel));
  EXPECT_EQ(sel.first, 1u);
  EXPECT_EQ(sel.last, 2u);

  // Zero the last bin's cardinality in the directory (layout in sabi.h).
  std::string blob = built.blob.ToString();
  uint32_t dir = 0;
  memcpy(&dir, blob.data() + blob.size() - 12, sizeof(dir));
  const size_t cards = dir + 4 + 1 + 4 + 4 + 8;  // one attr
  uint32_t card = 0;
  memcpy(&card, blob.data() + cards + 2 * 4, sizeof(card));
  ASSERT_EQ(card, 1u);
  memset(blob.data() + cards + 2 * 4, 0, sizeof(card));
  rocksdb::Slice patched(blob);
  SABIReader reader(patched);
  ASSERT_TRUE(reader.SelectBins(cond, &sel));
  EXPECT_EQ(sel.first, 0u);
}
