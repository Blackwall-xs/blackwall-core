// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// F77: the unified XMem buddy arena. A 64 KiB/4 KiB buddy allocator over one
// address range, with commit on hand-out, decommit on release and the
// late-read guards a decommitted page and a lease generation give. No host API
// behind any of it: the host the tests bind is a byte array the commit and
// decommit calls poison and count, so the same code runs wherever the library
// builds.
#include "blackwall/kernel/xmem_mapping.h"
#include "sx_check.h"

#include <cstdint>
#include <cstring>
#include <set>
#include <vector>

namespace {

using blackwall::XMemArenaHost;
using blackwall::XMemArenaLease;
using blackwall::XMemBuddyArena;
using blackwall::XMemBuddyArenaSwitchIsOn;

// A host over one byte array: commit makes a page's bytes readable, decommit
// fills them with poison and takes them away. The calls are counted, which is
// what the "fewer syscalls under churn" claim is measured with.
class FakeHost {
public:
    explicit FakeHost(uint64_t bytes) : bytes_(bytes), memory_(bytes, 0xEE) {}

    XMemArenaHost Bind() {
        XMemArenaHost host;
        host.commit = [this](uint64_t offset, uint64_t size) {
            SX_REQUIRE(offset + size <= bytes_);
            SX_REQUIRE(committed_.insert(offset).second);  // not already committed
            commits_ += 1;
            commit_bytes_ += size;
            // A fresh page starts poisoned, so a read before the first write
            // is visible rather than silent.
            std::memset(memory_.data() + offset, 0xCD, size);
            return true;
        };
        host.decommit = [this](uint64_t offset, uint64_t size) {
            SX_REQUIRE(offset + size <= bytes_);
            SX_REQUIRE(committed_.erase(offset) == 1);  // was committed
            decommits_ += 1;
            decommit_bytes_ += size;
            std::memset(memory_.data() + offset, 0xDD, size);
        };
        return host;
    }

    uint8_t* At(uint64_t offset) { return memory_.data() + offset; }
    bool IsCommitted(uint64_t offset) const { return committed_.count(offset) != 0; }
    uint64_t Commits() const { return commits_; }
    uint64_t Decommits() const { return decommits_; }
    uint64_t CommitBytes() const { return commit_bytes_; }
    uint64_t DecommitBytes() const { return decommit_bytes_; }

private:
    uint64_t bytes_;
    std::vector<uint8_t> memory_;
    std::set<uint64_t> committed_;
    uint64_t commits_ = 0;
    uint64_t decommits_ = 0;
    uint64_t commit_bytes_ = 0;
    uint64_t decommit_bytes_ = 0;
};

void Touch(const XMemArenaLease& lease, FakeHost& host, uint8_t value) {
    std::memset(host.At(lease.offset), value, lease.bytes);
}

}  // namespace

int main() {
    // Refusals at Initialize: zero, not page-multiple.
    {
        XMemBuddyArena arena;
        XMemBuddyArena::Options options;
        options.capacity_bytes = 0;
        SX_REQUIRE(!arena.Initialize(options, XMemArenaHost{}));
        options.capacity_bytes = XMemBuddyArena::kMaxBlockBytes + 4 * 1024;
        SX_REQUIRE(!arena.Initialize(options, XMemArenaHost{}));
    }

    // The whole path: one page, sixteen 4 KiB hand-outs, one commit; releases,
    // one decommit. Coalescing rebuilt the whole page.
    {
        constexpr uint64_t kPages = 1;
        FakeHost host(kPages * XMemBuddyArena::kMaxBlockBytes);
        XMemBuddyArena arena;
        XMemBuddyArena::Options options;
        options.capacity_bytes = kPages * XMemBuddyArena::kMaxBlockBytes;
        SX_REQUIRE(arena.Initialize(options, host.Bind()));
        SX_REQUIRE(arena.CommittedBytes() == 0);

        std::vector<XMemArenaLease> leases;
        for (int i = 0; i < 16; ++i) {
            XMemArenaLease lease;
            SX_REQUIRE(arena.Allocate(4 * 1024, &lease));
            SX_REQUIRE(lease.bytes == 4 * 1024);
            leases.push_back(lease);
            Touch(lease, host, static_cast<uint8_t>(0x40 + i));
        }
        // One commit served every hand-out in the page.
        SX_REQUIRE(host.Commits() == 1);
        SX_REQUIRE(arena.CommittedBytes() == XMemBuddyArena::kMaxBlockBytes);
        SX_REQUIRE(arena.LiveBytes() == 16 * 4 * 1024ull);
        SX_REQUIRE(arena.LiveCount() == 16);
        SX_REQUIRE(arena.Stats().commit_calls == 1);
        SX_REQUIRE(arena.Stats().handouts == 16);
        SX_REQUIRE(arena.Stats().splits > 0);
        // Sixteen separate blocks: the offsets are all distinct.
        std::set<uint64_t> offsets;
        for (const XMemArenaLease& lease : leases) {
            SX_REQUIRE(offsets.insert(lease.offset).second);
        }
        SX_REQUIRE(offsets.size() == 16);

        for (const XMemArenaLease& lease : leases) {
            SX_REQUIRE(arena.Release(lease));
        }
        // One decommit took the page back, and the buddy tree coalesced the
        // sixteen leaves into the whole page again: the next page-size
        // hand-out succeeds.
        SX_REQUIRE(host.Decommits() == 1);
        SX_REQUIRE(arena.CommittedBytes() == 0);
        SX_REQUIRE(arena.LiveBytes() == 0);
        SX_REQUIRE(arena.Stats().coalesced > 0);
        XMemArenaLease whole;
        SX_REQUIRE(arena.Allocate(XMemBuddyArena::kMaxBlockBytes, &whole));
        SX_REQUIRE(whole.bytes == XMemBuddyArena::kMaxBlockBytes);
        SX_REQUIRE(whole.offset == 0);
        SX_REQUIRE(host.Commits() == 2);  // the second epoch's own commit
        SX_REQUIRE(arena.Release(whole));
        SX_REQUIRE(host.Decommits() == 2);
        arena.Shutdown();
        // Shutdown decommitted nothing new: the page was already back.
        SX_REQUIRE(host.Decommits() == 2);
    }

    // The poison guard: after a release that emptied the page, the host has
    // the bytes poisoned, so a late read answers the poison, not stale data.
    {
        FakeHost host(XMemBuddyArena::kMaxBlockBytes);
        XMemBuddyArena arena;
        XMemBuddyArena::Options options;
        options.capacity_bytes = XMemBuddyArena::kMaxBlockBytes;
        SX_REQUIRE(arena.Initialize(options, host.Bind()));
        XMemArenaLease lease;
        SX_REQUIRE(arena.Allocate(4 * 1024, &lease));
        Touch(lease, host, 0x5A);
        SX_REQUIRE(host.At(lease.offset)[0] == 0x5A);
        SX_REQUIRE(arena.Release(lease));
        SX_REQUIRE(!host.IsCommitted(lease.offset));
        SX_REQUIRE(host.At(lease.offset)[0] == 0xDD);
    }

    // Late-read guards: a released lease fails validation, and a lease a later
    // hand-out replaced fails validation even at the same offset and size.
    {
        FakeHost host(2 * XMemBuddyArena::kMaxBlockBytes);
        XMemBuddyArena arena;
        XMemBuddyArena::Options options;
        options.capacity_bytes = 2 * XMemBuddyArena::kMaxBlockBytes;
        SX_REQUIRE(arena.Initialize(options, host.Bind()));
        XMemArenaLease first;
        SX_REQUIRE(arena.Allocate(4 * 1024, &first));
        SX_REQUIRE(arena.ValidateLease(first));
        SX_REQUIRE(arena.Release(first));
        SX_REQUIRE(!arena.ValidateLease(first));
        SX_REQUIRE(arena.Stats().stale_leases >= 1);

        XMemArenaLease second;
        SX_REQUIRE(arena.Allocate(4 * 1024, &second));
        SX_REQUIRE(second.offset == first.offset);  // the same block, reused
        SX_REQUIRE(second.generation != first.generation);
        // The old lease names the same bytes with a stale generation.
        SX_REQUIRE(!arena.ValidateLease(first));
        SX_REQUIRE(arena.ValidateLease(second));
        // A wrong size is stale too.
        XMemArenaLease wrong = second;
        wrong.bytes = 8 * 1024;
        SX_REQUIRE(!arena.ValidateLease(wrong));
        // Releasing through a stale lease changes nothing.
        SX_REQUIRE(!arena.Release(first));
        SX_REQUIRE(arena.LiveCount() == 1);
        SX_REQUIRE(arena.Release(second));
    }

    // Sizes: rounding to 4 KiB, the 64 KiB ceiling, and refusals.
    {
        FakeHost host(XMemBuddyArena::kMaxBlockBytes);
        XMemBuddyArena arena;
        XMemBuddyArena::Options options;
        options.capacity_bytes = XMemBuddyArena::kMaxBlockBytes;
        SX_REQUIRE(arena.Initialize(options, host.Bind()));
        XMemArenaLease lease;
        SX_REQUIRE(!arena.Allocate(0, &lease));
        SX_REQUIRE(!arena.Allocate(XMemBuddyArena::kMaxBlockBytes + 1, &lease));
        SX_REQUIRE(!arena.Allocate(4 * 1024, nullptr));
        SX_REQUIRE(arena.Stats().refused == 3);
        SX_REQUIRE(arena.Allocate(1, &lease));
        SX_REQUIRE(lease.bytes == 4 * 1024);  // rounded up
        SX_REQUIRE(arena.Release(lease));
        SX_REQUIRE(arena.Allocate(XMemBuddyArena::kMaxBlockBytes, &lease));
        SX_REQUIRE(lease.bytes == XMemBuddyArena::kMaxBlockBytes);
        // A full page leaves nothing for the next 4 KiB request.
        XMemArenaLease none;
        SX_REQUIRE(!arena.Allocate(4 * 1024, &none));
        SX_REQUIRE(arena.Stats().refused == 4);
        SX_REQUIRE(arena.Release(lease));
    }

    // Churn: with one anchor block per page held live, a stream of small
    // hand-outs and releases in the other leaves costs the two commits of the
    // first round and no decommit at all, which is the syscall saving the
    // arena exists for: the per-page state never changes under the churn.
    {
        constexpr uint64_t kPages = 2;
        FakeHost host(kPages * XMemBuddyArena::kMaxBlockBytes);
        XMemBuddyArena arena;
        XMemBuddyArena::Options options;
        options.capacity_bytes = kPages * XMemBuddyArena::kMaxBlockBytes;
        SX_REQUIRE(arena.Initialize(options, host.Bind()));
        std::vector<XMemArenaLease> anchors;
        // A whole page as the first anchor, so the second anchor lands in the
        // next page and the churn runs in the leaves that remain.
        XMemArenaLease page_anchor;
        SX_REQUIRE(arena.Allocate(XMemBuddyArena::kMaxBlockBytes, &page_anchor));
        anchors.push_back(page_anchor);
        XMemArenaLease leaf_anchor;
        SX_REQUIRE(arena.Allocate(4 * 1024, &leaf_anchor));
        SX_REQUIRE(leaf_anchor.offset >= XMemBuddyArena::kMaxBlockBytes);
        anchors.push_back(leaf_anchor);
        SX_REQUIRE(host.Commits() == kPages);
        for (int round = 0; round < 8; ++round) {
            std::vector<XMemArenaLease> leases;
            for (int i = 0; i < 15; ++i) {
                XMemArenaLease lease;
                SX_REQUIRE(arena.Allocate(4 * 1024, &lease));
                leases.push_back(lease);
            }
            for (const XMemArenaLease& lease : leases) {
                SX_REQUIRE(arena.Release(lease));
            }
        }
        SX_REQUIRE(host.Commits() == kPages);
        SX_REQUIRE(host.Decommits() == 0);
        SX_REQUIRE(arena.CommittedBytes() == kPages * XMemBuddyArena::kMaxBlockBytes);
        SX_REQUIRE(arena.LiveCount() == kPages);
        SX_REQUIRE(arena.Stats().handouts == kPages + 8 * 15);
        SX_REQUIRE(arena.Stats().releases == 8 * 15);
        for (const XMemArenaLease& anchor : anchors) {
            SX_REQUIRE(arena.Release(anchor));
        }
        SX_REQUIRE(host.Decommits() == kPages);
        SX_REQUIRE(arena.CommittedBytes() == 0);
    }

    // Churn that empties pages pays one commit and one decommit per page
    // epoch, not one syscall pair per hand-out: eight rounds over two full
    // pages cost sixteen commit calls and sixteen decommit calls together,
    // while 256 hand-outs and 256 releases went through the tree alone.
    {
        constexpr uint64_t kPages = 2;
        FakeHost host(kPages * XMemBuddyArena::kMaxBlockBytes);
        XMemBuddyArena arena;
        XMemBuddyArena::Options options;
        options.capacity_bytes = kPages * XMemBuddyArena::kMaxBlockBytes;
        SX_REQUIRE(arena.Initialize(options, host.Bind()));
        for (int round = 0; round < 8; ++round) {
            std::vector<XMemArenaLease> leases;
            for (int i = 0; i < 32; ++i) {
                XMemArenaLease lease;
                SX_REQUIRE(arena.Allocate(4 * 1024, &lease));
                leases.push_back(lease);
            }
            for (const XMemArenaLease& lease : leases) {
                SX_REQUIRE(arena.Release(lease));
            }
        }
        SX_REQUIRE(host.Commits() == 8 * kPages);
        SX_REQUIRE(host.Decommits() == 8 * kPages);
        SX_REQUIRE(arena.CommittedBytes() == 0);
        SX_REQUIRE(arena.LiveCount() == 0);
        SX_REQUIRE(arena.Stats().handouts == 8 * 32);
        SX_REQUIRE(arena.Stats().releases == 8 * 32);
    }

    // Mixed sizes in one page: a 64 KiB, a 32 KiB, two 8 KiB and a 4 KiB all
    // fit one page together; freeing in a shuffled order still ends with the
    // page whole and decommitted once.
    {
        FakeHost host(XMemBuddyArena::kMaxBlockBytes);
        XMemBuddyArena arena;
        XMemBuddyArena::Options options;
        options.capacity_bytes = XMemBuddyArena::kMaxBlockBytes;
        SX_REQUIRE(arena.Initialize(options, host.Bind()));
        XMemArenaLease whole, half, a, b, small;
        SX_REQUIRE(arena.Allocate(64 * 1024, &whole));
        SX_REQUIRE(arena.Release(whole));
        SX_REQUIRE(arena.Allocate(32 * 1024, &half));
        SX_REQUIRE(arena.Allocate(8 * 1024, &a));
        SX_REQUIRE(arena.Allocate(8 * 1024, &b));
        SX_REQUIRE(arena.Allocate(4 * 1024, &small));
        SX_REQUIRE(arena.LiveBytes() == 32 * 1024ull + 2 * 8 * 1024ull + 4 * 1024ull);
        // Two commits so far: the whole-page epoch above paid one, and the
        // mixed allocations re-committed the page after that decommit.
        SX_REQUIRE(host.Commits() == 2);
        SX_REQUIRE(arena.Release(half));
        SX_REQUIRE(arena.Release(small));
        SX_REQUIRE(arena.Release(b));
        // The page still holds `a`, so it stays committed.
        SX_REQUIRE(arena.CommittedBytes() == XMemBuddyArena::kMaxBlockBytes);
        SX_REQUIRE(arena.Release(a));
        SX_REQUIRE(host.Decommits() == 2);
        SX_REQUIRE(arena.CommittedBytes() == 0);
        // And the tree is whole again: one full-page hand-out.
        XMemArenaLease again;
        SX_REQUIRE(arena.Allocate(64 * 1024, &again));
        SX_REQUIRE(again.offset == 0);
    }

    // A commit the host refuses refuses the hand-out and leaves the tree and
    // the commit count as they were.
    {
        FakeHost host(XMemBuddyArena::kMaxBlockBytes);
        XMemBuddyArena arena;
        XMemBuddyArena::Options options;
        options.capacity_bytes = XMemBuddyArena::kMaxBlockBytes;
        XMemArenaHost refusing;
        refusing.commit = [](uint64_t, uint64_t) { return false; };
        SX_REQUIRE(arena.Initialize(options, refusing));
        XMemArenaLease lease;
        SX_REQUIRE(!arena.Allocate(4 * 1024, &lease));
        SX_REQUIRE(arena.Stats().refused == 1);
        SX_REQUIRE(arena.LiveCount() == 0);
        SX_REQUIRE(arena.CommittedBytes() == 0);
        // And a second refusal costs nothing further.
        SX_REQUIRE(!arena.Allocate(4 * 1024, &lease));
        SX_REQUIRE(arena.Stats().refused == 2);
    }

    // Shutdown with live leases decommits what is committed and leaves every
    // lease stale.
    {
        FakeHost host(2 * XMemBuddyArena::kMaxBlockBytes);
        XMemBuddyArena arena;
        XMemBuddyArena::Options options;
        options.capacity_bytes = 2 * XMemBuddyArena::kMaxBlockBytes;
        SX_REQUIRE(arena.Initialize(options, host.Bind()));
        XMemArenaLease lease;
        SX_REQUIRE(arena.Allocate(4 * 1024, &lease));
        SX_REQUIRE(arena.CommittedBytes() == XMemBuddyArena::kMaxBlockBytes);
        arena.Shutdown();
        SX_REQUIRE(arena.CommittedBytes() == 0);
        SX_REQUIRE(arena.LiveCount() == 0);
        SX_REQUIRE(!arena.ValidateLease(lease));
        SX_REQUIRE(!arena.Release(lease));
    }

    // The switch, in the shim's style: only a leading '1' turns it on.
    SX_REQUIRE(XMemBuddyArenaSwitchIsOn("1"));
    SX_REQUIRE(!XMemBuddyArenaSwitchIsOn("0"));
    SX_REQUIRE(!XMemBuddyArenaSwitchIsOn(""));
    SX_REQUIRE(!XMemBuddyArenaSwitchIsOn(nullptr));
    SX_REQUIRE(!XMemBuddyArenaSwitchIsOn("on"));

    std::printf("test_xmem_buddy_arena: all checks passed\n");
    return 0;
}
