// Copyright © Advanced Micro Devices, Inc. All rights reserved.
//
// MIT License
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.

// PageBackend integrity: a checksum taken at commit, verified before a resolve
// hands the bytes out.  Fault injection flips a bit in a committed object's
// page, the way bad memory or a stray write would, and checks that the copy is
// withdrawn -- a miss now and on every later read, a REMOVE for the master, a
// counted and logged mismatch -- while the rest of the batch is served, and
// that its pages wait for whoever still reads them.

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "umbp/common/checksum.h"
#include "umbp/common/config.h"
#include "umbp/distributed/config.h"
#include "umbp/distributed/peer/backend/page_backend.h"
#include "umbp/distributed/range_map.h"

namespace mori::umbp {
namespace {

constexpr uint64_t kPage = 4096;
// Two full pages and a partial third: the last page's tail is not the object's.
constexpr size_t kValueSize = 2 * kPage + 100;

std::unique_ptr<PageBackend> MakeHostBackend(
    bool verify_crc = true,
    std::chrono::milliseconds read_lease_ttl = std::chrono::milliseconds{500}) {
  PageBackend::OwnershipConfig cfg;
  cfg.buffer_sizes = {64 * kPage};
  cfg.verify_crc = verify_crc;
  auto backend = std::make_unique<PageBackend>(TierType::DRAM, kPage, cfg,
                                               /*pending_ttl=*/std::chrono::seconds(30),
                                               read_lease_ttl,
                                               /*reaper_interval=*/std::chrono::milliseconds(10));
  return backend->Init(nullptr) ? std::move(backend) : nullptr;
}

std::vector<uint8_t> Value(uint32_t seed) {
  std::mt19937 rng(seed);
  std::vector<uint8_t> v(kValueSize);
  for (auto& b : v) b = static_cast<uint8_t>(rng());
  return v;
}

uint8_t* PageBytes(PageBackend& backend, const PageLocation& page) {
  return static_cast<uint8_t*>(backend.BufferRef(page.buffer_index).host_ptr) +
         PageOffset(page, kPage);
}

// Allocate, write `value` the way a writer's RDMA would, commit.
void Put(PageBackend& backend, const std::string& key, const std::vector<uint8_t>& value,
         std::vector<PageLocation>* pages) {
  auto alloc = backend.BatchAllocate({AllocateRequest{key, value.size()}}).front();
  ASSERT_EQ(alloc.outcome, AllocateOutcome::kSuccessAllocated);
  for (size_t i = 0; i < alloc.pages.size(); ++i) {
    std::memcpy(PageBytes(backend, alloc.pages[i]), value.data() + i * kPage,
                LogicalPageBytes(i, alloc.pages.size(), kPage, value.size()));
  }
  ASSERT_TRUE(backend.BatchCommit({CommitRequest{alloc.slot_id, key}}).front().success);
  *pages = alloc.pages;
}

void FlipBit(PageBackend& backend, const std::vector<PageLocation>& pages, size_t bit) {
  PageBytes(backend, pages[(bit / 8) / kPage])[(bit / 8) % kPage] ^=
      static_cast<uint8_t>(1u << (bit % 8));
}

uint64_t Event(const PageBackend& backend, const std::string& name) {
  for (const auto& sample : backend.SampleMetrics()) {
    if (std::string(sample.name) != MORI_UMBP_METRIC_BACKEND_MEDIUM_EVENTS_TOTAL) continue;
    for (const auto& [label, value] : sample.labels) {
      if (label == "event" && value == name) return sample.value;
    }
  }
  return 0;
}

bool Found(const ResolvedEntry& entry) {
  return EffectiveResolveOutcome(entry) == ResolveOutcome::kFound;
}

size_t RemovesFor(PageBackend& backend, const std::string& key) {
  size_t n = 0;
  for (const auto& event : backend.DrainPendingEvents()) {
    if (event.kind == KvEvent::Kind::REMOVE && event.key == key) ++n;
  }
  return n;
}

uint64_t Available(const PageBackend& backend) { return backend.Capacity().available_bytes; }

// The reaper runs every 10 ms; give it far longer than that before failing.
bool WaitForAvailable(const PageBackend& backend, uint64_t bytes) {
  for (int i = 0; i < 500; ++i) {
    if (Available(backend) >= bytes) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

TEST(PageBackendIntegrity, IntactObjectsVerify) {
  auto backend = MakeHostBackend();
  ASSERT_NE(backend, nullptr);
  std::vector<PageLocation> pages;
  ASSERT_NO_FATAL_FAILURE(Put(*backend, "a", Value(1), &pages));
  EXPECT_EQ(Event(*backend, "checksum_put"), 1u);

  for (ResolveReader reader : {ResolveReader::kLocal, ResolveReader::kRemote}) {
    auto got = backend->BatchResolve({"a"}, false, false, reader);
    ASSERT_TRUE(Found(got[0]));
  }
  EXPECT_TRUE(Found(backend->Resolve("a")));
  EXPECT_EQ(Event(*backend, "checksum_get_ok"), 3u);
  EXPECT_EQ(Event(*backend, "checksum_get_mismatch"), 0u);
}

// The acceptance case: a flipped bit in one object of a batch.  That object
// misses, now and on the next read, the master is told, the mismatch is
// counted; its neighbours in the same batch are served.
TEST(PageBackendIntegrity, FlippedBitMissesAndStaysWithdrawn) {
  auto backend = MakeHostBackend();
  ASSERT_NE(backend, nullptr);
  std::vector<PageLocation> pa, pb, pc;
  ASSERT_NO_FATAL_FAILURE(Put(*backend, "a", Value(1), &pa));
  ASSERT_NO_FATAL_FAILURE(Put(*backend, "b", Value(2), &pb));
  ASSERT_NO_FATAL_FAILURE(Put(*backend, "c", Value(3), &pc));
  backend->DrainPendingEvents();
  const uint64_t before = Available(*backend);

  FlipBit(*backend, pb, 8 * kPage + 3);  // in the partial last page
  auto got = backend->BatchResolve({"a", "b", "c"}, false, false, ResolveReader::kLocal);
  EXPECT_TRUE(Found(got[0]));
  EXPECT_FALSE(Found(got[1]));
  EXPECT_TRUE(got[1].pages.empty());
  EXPECT_FALSE(got[1].hold);
  EXPECT_TRUE(Found(got[2]));

  EXPECT_EQ(Event(*backend, "checksum_get_mismatch"), 1u);
  EXPECT_FALSE(backend->Contains("b"));
  EXPECT_EQ(RemovesFor(*backend, "b"), 1u);
  // A local reader holds no lease, and this one let go: freed at once.
  EXPECT_EQ(Available(*backend), before + pb.size() * kPage);

  // Still gone on the next read; not counted twice.
  EXPECT_FALSE(Found(backend->BatchResolve({"b"}, false, false, ResolveReader::kLocal)[0]));
  EXPECT_FALSE(Found(backend->Resolve("b")));
  EXPECT_EQ(Event(*backend, "checksum_get_mismatch"), 1u);

  // The key can be written again, and the new copy verifies.
  std::vector<PageLocation> pb2;
  ASSERT_NO_FATAL_FAILURE(Put(*backend, "b", Value(4), &pb2));
  EXPECT_TRUE(Found(backend->BatchResolve({"b"}, false, false, ResolveReader::kLocal)[0]));
}

// Every bit position of the object is covered, the key bytes included by way
// of the checksum's definition.
TEST(PageBackendIntegrity, EveryPageIsCovered) {
  auto backend = MakeHostBackend();
  ASSERT_NE(backend, nullptr);
  const std::vector<size_t> bits = {0, 8 * kPage - 1, 8 * kPage, 16 * kPage + 7,
                                    8 * kValueSize - 1};
  for (size_t i = 0; i < bits.size(); ++i) {
    const std::string key = "k" + std::to_string(i);
    std::vector<PageLocation> pages;
    ASSERT_NO_FATAL_FAILURE(Put(*backend, key, Value(static_cast<uint32_t>(10 + i)), &pages));
    FlipBit(*backend, pages, bits[i]);
    EXPECT_FALSE(Found(backend->Resolve(key))) << "bit " << bits[i];
  }
  EXPECT_EQ(Event(*backend, "checksum_get_mismatch"), bits.size());
}

// A remote reader may still be reading the pages when another resolve finds
// them bad: the copy stops resolving at once, but its pages wait out the lease.
TEST(PageBackendIntegrity, RemoteLeaseKeepsWithdrawnPagesUntilItLapses) {
  const auto lease = std::chrono::milliseconds{300};
  auto backend = MakeHostBackend(true, lease);
  ASSERT_NE(backend, nullptr);
  std::vector<PageLocation> pages;
  ASSERT_NO_FATAL_FAILURE(Put(*backend, "a", Value(1), &pages));
  const uint64_t before = Available(*backend);

  FlipBit(*backend, pages, 5);
  EXPECT_FALSE(Found(backend->BatchResolve({"a"}, false, false, ResolveReader::kRemote)[0]));
  EXPECT_FALSE(backend->Contains("a"));
  EXPECT_EQ(Available(*backend), before);  // the resolve's own lease covers them
  EXPECT_TRUE(WaitForAvailable(*backend, before + pages.size() * kPage));
}

// A local reader that resolved the copy before it went bad still holds it.
TEST(PageBackendIntegrity, LocalHoldKeepsWithdrawnPagesUntilReleased) {
  auto backend = MakeHostBackend();
  ASSERT_NE(backend, nullptr);
  std::vector<PageLocation> pages;
  ASSERT_NO_FATAL_FAILURE(Put(*backend, "a", Value(1), &pages));
  const uint64_t before = Available(*backend);

  auto earlier = backend->BatchResolve({"a"}, false, false, ResolveReader::kLocal);
  ASSERT_TRUE(Found(earlier[0]));
  FlipBit(*backend, pages, 77);
  EXPECT_FALSE(Found(backend->BatchResolve({"a"}, false, false, ResolveReader::kLocal)[0]));
  EXPECT_EQ(Available(*backend), before);
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  EXPECT_EQ(Available(*backend), before);  // reaper ran; the hold still stands

  earlier.clear();
  EXPECT_TRUE(WaitForAvailable(*backend, before + pages.size() * kPage));
}

// Evict refuses a pinned key; a withdrawn copy must not free a migration's
// source pages from under it either.
TEST(PageBackendIntegrity, MigrationPinKeepsWithdrawnPagesUntilReleased) {
  auto backend = MakeHostBackend();
  ASSERT_NE(backend, nullptr);
  std::vector<PageLocation> pages;
  ASSERT_NO_FATAL_FAILURE(Put(*backend, "a", Value(1), &pages));
  const uint64_t before = Available(*backend);

  ResolvedEntry pinned;
  ASSERT_TRUE(backend->AcquireMigrationRead("a", &pinned, false));
  FlipBit(*backend, pages, 9);
  EXPECT_FALSE(Found(backend->BatchResolve({"a"}, false, false, ResolveReader::kLocal)[0]));
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  EXPECT_EQ(Available(*backend), before);

  backend->ReleaseMigrationRead("a");
  EXPECT_TRUE(WaitForAvailable(*backend, before + pages.size() * kPage));
}

// An owner-pull put publishes through FinishOwnerPull, not BatchCommit.
TEST(PageBackendIntegrity, OwnerPullCommitIsChecksummed) {
  auto backend = MakeHostBackend();
  ASSERT_NE(backend, nullptr);
  const auto value = Value(1);
  auto alloc = backend->BatchAllocate({AllocateRequest{"a", value.size()}}).front();
  ASSERT_EQ(alloc.outcome, AllocateOutcome::kSuccessAllocated);
  ASSERT_TRUE(backend->BeginOwnerPull(alloc.slot_id));
  for (size_t i = 0; i < alloc.pages.size(); ++i) {
    std::memcpy(PageBytes(*backend, alloc.pages[i]), value.data() + i * kPage,
                LogicalPageBytes(i, alloc.pages.size(), kPage, value.size()));
  }
  ASSERT_TRUE(backend->FinishOwnerPull(alloc.slot_id, "a", /*copied=*/true).success);
  EXPECT_EQ(Event(*backend, "checksum_put"), 1u);
  FlipBit(*backend, alloc.pages, 1);
  EXPECT_FALSE(Found(backend->Resolve("a")));
}

// A commit that names the checksum its bytes must have (a tier move's source
// checksum) publishes only if they do.
TEST(PageBackendIntegrity, CommitChecksTheExpectedChecksum) {
  auto backend = MakeHostBackend();
  ASSERT_NE(backend, nullptr);
  const uint64_t before = Available(*backend);
  for (bool match : {false, true}) {
    const auto value = Value(1);
    const uint32_t good = ObjectChecksum("a", value.data(), value.size());
    auto alloc = backend->BatchAllocate({AllocateRequest{"a", value.size()}}).front();
    ASSERT_EQ(alloc.outcome, AllocateOutcome::kSuccessAllocated);
    for (size_t i = 0; i < alloc.pages.size(); ++i) {
      std::memcpy(PageBytes(*backend, alloc.pages[i]), value.data() + i * kPage,
                  LogicalPageBytes(i, alloc.pages.size(), kPage, value.size()));
    }
    backend->DrainPendingEvents();
    const bool ok =
        backend->BatchCommit({CommitRequest{alloc.slot_id, "a", match ? good : good ^ 1u}})
            .front()
            .success;
    EXPECT_EQ(ok, match);
    EXPECT_EQ(backend->Contains("a"), match);
    if (!match) {
      EXPECT_EQ(Available(*backend), before);  // the slot's pages are back
      EXPECT_TRUE(backend->DrainPendingEvents().empty());
    }
  }
  EXPECT_EQ(Event(*backend, "checksum_commit_mismatch"), 1u);
}

// A medium whose bytes this host cannot read keeps the checksum a commit
// brought, so the object still has one to hand on.
TEST(PageBackendIntegrity, UnreadableTargetKeepsTheCarriedChecksum) {
  PageBackend::TierConfig cfg;
  cfg.buffer_sizes = {16 * kPage};
  cfg.buffer_descs = {{0xA0}};
  cfg.verify_crc = true;
  PageBackend backend(TierType::DRAM, kPage, cfg, std::chrono::seconds(30));
  auto alloc = backend.BatchAllocate({AllocateRequest{"a", kValueSize}}).front();
  ASSERT_EQ(alloc.outcome, AllocateOutcome::kSuccessAllocated);
  ASSERT_TRUE(backend.BatchCommit({CommitRequest{alloc.slot_id, "a", 0x1234u}}).front().success);
  ResolvedEntry moved;
  ASSERT_TRUE(backend.AcquireMigrationRead("a", &moved, false));
  EXPECT_EQ(moved.checksum, 0x1234u);
  backend.ReleaseMigrationRead("a");
}

// Off unless asked for: it puts every byte of every put and get through a CPU
// core on the request path.
TEST(PageBackendIntegrity, OffByDefault) {
  EXPECT_FALSE(UMBPDramConfig{}.verify_crc);
  EXPECT_FALSE(DramOwnershipConfig{}.verify_crc);
  EXPECT_FALSE(PageBackend::OwnershipConfig{}.verify_crc);
  EXPECT_FALSE(PageBackend::TierConfig{}.verify_crc);
}

// UMBP_DRAM_VERIFY_CRC=0: nothing is computed, so nothing is caught -- the
// baseline the overhead is measured against.
TEST(PageBackendIntegrity, VerificationOffServesAsBefore) {
  auto backend = MakeHostBackend(/*verify_crc=*/false);
  ASSERT_NE(backend, nullptr);
  std::vector<PageLocation> pages;
  ASSERT_NO_FATAL_FAILURE(Put(*backend, "a", Value(1), &pages));
  FlipBit(*backend, pages, 3);
  EXPECT_TRUE(Found(backend->BatchResolve({"a"}, false, false, ResolveReader::kLocal)[0]));
  EXPECT_TRUE(backend->SampleMetrics().empty());
}

// Buffers the host cannot read (no base pointer here, as for HBM) are served
// unverified and counted as such, never reported as corrupt.
TEST(PageBackendIntegrity, UnreadablePagesAreServedUnverified) {
  PageBackend::TierConfig cfg;
  cfg.buffer_sizes = {16 * kPage};
  cfg.buffer_descs = {{0xA0}};
  cfg.verify_crc = true;
  PageBackend backend(TierType::DRAM, kPage, cfg, std::chrono::seconds(30));
  auto alloc = backend.BatchAllocate({AllocateRequest{"a", kValueSize}}).front();
  ASSERT_EQ(alloc.outcome, AllocateOutcome::kSuccessAllocated);
  ASSERT_TRUE(backend.BatchCommit({CommitRequest{alloc.slot_id, "a"}}).front().success);
  EXPECT_TRUE(Found(backend.BatchResolve({"a"}, false, false, ResolveReader::kLocal)[0]));
  EXPECT_EQ(Event(backend, "checksum_put"), 0u);
  EXPECT_EQ(Event(backend, "checksum_get_unverified"), 1u);
  EXPECT_EQ(Event(backend, "checksum_get_mismatch"), 0u);
}

}  // namespace
}  // namespace mori::umbp
