#include <bit_lsm_iterator.h>
#include <bit_lsm_query.h>

#include <cstdint>
#include <iostream>

#include "bit_lsm_perf_context.h"
#include "db/version_set.h"
#include "rocksdb/options.h"
#include "sabi.h"

using namespace std;
using namespace rocksdb;
using namespace bit_lsm;
using namespace roaring;

void BitLSMMemTableIterator::FindNextValidEntry() {
  valid_ = false;
  Status s;
  uint64_t visited = 0;

  while (iter_->Valid()) {
    ++visited;
    ParsedInternalKey ikey;

    // 1. Skip corrupted key
    s = rocksdb::ParseInternalKey(iter_->key(), &ikey, false);
    if (!s.ok()) {
      iter_->Next();
      continue;
    }

    // 2. MVCC filtering
    if (ikey.sequence > options_.read_seqno) {
      iter_->Next();
      continue;
    }

    // 3. Filter tombstone
    if (ikey.type == rocksdb::kTypeDeletion ||
        ikey.type == rocksdb::kTypeSingleDeletion) {
      iter_->Next();
      continue;
    }

    // 4. Filter query condition (nullptr compiled = consumer re-verifies)
    if (!compiled_ || compiled_->Eval(iter_->value())) {
      valid_ = true;
      break;
    }

    iter_->Next();
  }
  if (PerfContext* perf = GetPerfContext(); perf->enabled)
    perf->memtable_entries += visited;
  if (valid_) return;

  // Exhausted: surface an error the underlying iterator stopped on, so the
  // merging iterator does not read it as end-of-data.
  if (!iter_->status().ok()) status_ = iter_->status();
}

BitLSMMemTableIterator::BitLSMMemTableIterator(rocksdb::MemTable* mem,
                                               const QueryContext& query_ctx)
    : options_(query_ctx.options),
      mem_(mem),
      compiled_(query_ctx.compiled),
      iter_(nullptr) {
  assert(mem_ != nullptr);
  ReadOptions ro;
  iter_ = mem_->NewIterator(ro, nullptr, &arena_, nullptr, false);
}

BitLSMMemTableIterator::~BitLSMMemTableIterator() {
  // Since iter_'s memory space is managed by arena, use destruct instead of
  // delete
  if (iter_ != nullptr) iter_->~InternalIterator();
}

void BitLSMMemTableIterator::SeekToFirst() {
  PerfPhaseScope perf_scope(kPerfMemtableScan);
  iter_->SeekToFirst();
  FindNextValidEntry();
}

void BitLSMMemTableIterator::Next() {
  assert(Valid());
  PerfPhaseScope perf_scope(kPerfMemtableScan);
  iter_->Next();
  FindNextValidEntry();
}

Slice BitLSMMemTableIterator::key() const {
  assert(Valid());
  return iter_->key();
}

Slice BitLSMMemTableIterator::value() const {
  assert(Valid());
  return iter_->value();
}
