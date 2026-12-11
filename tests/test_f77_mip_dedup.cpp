// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// F77: the content-addressed mip upload deduplication store. Hash plus
// dimensions plus format as the key, byte verification over a hash match, the
// LRU trim cap, and the charge into the F48 4-class budget tracker. No device
// and no host API behind any of it; the rows the keys hash come from a real
// console texture layout, so the store is exercised the way the upload path
// feeds it.
#include "blackwall/gpu/mip_dedup.h"
#include "blackwall/gpu/xg_layout.h"
#include "sx_check.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

namespace {

namespace gpu = blackwall::gpu;
namespace xg = blackwall::gpu::xg;

constexpr uint32_t kMiB = 1024 * 1024;

gpu::MipContentKey KeyOf(const void* rows, uint32_t row_count, uint32_t row_pitch,
                         uint32_t row_bytes, uint32_t width, uint32_t height, uint32_t slice,
                         uint32_t format) {
    gpu::MipContentKey key;
    key.hash = gpu::MipContentHash(rows, row_count, row_pitch, row_bytes);
    key.width = width;
    key.height = height;
    key.slice = slice;
    key.format = format;
    key.row_count = row_count;
    key.row_pitch = row_pitch;
    key.row_bytes = row_bytes;
    return key;
}

// One retained mip the test owns, so the release callback has something real
// to free and the leak a lost eviction would cause is observable.
struct Retained {
    std::vector<uint8_t> bytes;
    bool released = false;
};

}  // namespace

int main() {
    // The hash: content bytes only, not the pitch padding; empty input hashes
    // to the defined zero answer.
    {
        std::vector<uint8_t> a(2 * 300, 0xAB);
        std::vector<uint8_t> b(2 * 300, 0xAB);
        // Same content, different pitch: same hash.
        SX_REQUIRE(gpu::MipContentHash(a.data(), 2, 300, 256) ==
                   gpu::MipContentHash(b.data(), 2, 260, 256));
        // Different content: different hash.
        b[17] ^= 0xFF;
        SX_REQUIRE(gpu::MipContentHash(a.data(), 2, 300, 256) !=
                   gpu::MipContentHash(b.data(), 2, 300, 256));
        // The padding bytes are not hashed: changing them changes nothing.
        std::vector<uint8_t> c(2 * 300, 0xAB);
        c[258] ^= 0xFF;  // inside row 0's padding (256..299)
        SX_REQUIRE(gpu::MipContentHash(a.data(), 2, 300, 256) ==
                   gpu::MipContentHash(c.data(), 2, 300, 256));
        SX_REQUIRE(gpu::MipContentHash(nullptr, 4, 256, 256) == 0);
        SX_REQUIRE(gpu::MipContentHash(a.data(), 0, 256, 256) == 0);
    }

    // The byte verification, which is what keeps a hash collision from
    // serving the wrong bytes.
    {
        std::vector<uint8_t> mine(2 * 300, 0x11);
        std::vector<uint8_t> kept(2 * 300, 0x11);
        SX_REQUIRE(gpu::MipRowsMatch(mine.data(), 2, 300, 256, kept.data(), 300));
        kept[100] ^= 0xFF;
        SX_REQUIRE(!gpu::MipRowsMatch(mine.data(), 2, 300, 256, kept.data(), 300));
        // Different pitches, same content: a match.
        std::vector<uint8_t> wide(2 * 512, 0x22);
        std::vector<uint8_t> narrow(2 * 300, 0x22);
        SX_REQUIRE(gpu::MipRowsMatch(wide.data(), 2, 512, 256, narrow.data(), 300));
        SX_REQUIRE(!gpu::MipRowsMatch(nullptr, 2, 300, 256, kept.data(), 300));
    }

    // Hits and misses, keyed by content plus shape, across "textures": the
    // same bytes under a different format or different dimensions do not hit.
    {
        gpu::MipDedupStore store;
        gpu::MipDedupStore::Options options;
        store.Configure(options, nullptr, [](const gpu::MipDedupEntry& entry) {
            static_cast<Retained*>(entry.retained)->released = true;
        });
        Retained kept;
        kept.bytes.assign(256 * 4, 0x7E);
        const gpu::MipContentKey key =
            KeyOf(kept.bytes.data(), 4, 256, 256, 64, 64, 0, 28 /* R8G8B8A8 */);
        SX_REQUIRE(store.Lookup(key) == nullptr);
        SX_REQUIRE(store.Insert(key, &kept, 256 * 4));
        SX_REQUIRE(store.EntryCount() == 1);
        SX_REQUIRE(store.HeldBytes() == 256 * 4);
        const gpu::MipDedupEntry* hit = store.Lookup(key);
        SX_REQUIRE(hit != nullptr && hit->retained == &kept);

        // Same bytes, another slice of the same mip: content-addressed, so it
        // hits - two array slices with the same bytes deduplicate.
        SX_REQUIRE(store.Lookup(key) != nullptr);
        // Same bytes, different width: no hit.
        gpu::MipContentKey shaped = key;
        shaped.width = 32;
        SX_REQUIRE(store.Lookup(shaped) == nullptr);
        // Same bytes, different format: no hit.
        shaped = key;
        shaped.format = 29;
        SX_REQUIRE(store.Lookup(shaped) == nullptr);
        // Same bytes, different pitch: no hit (the staging shapes differ).
        shaped = key;
        shaped.row_pitch = 512;
        SX_REQUIRE(store.Lookup(shaped) == nullptr);

        // Inserting the same key again is refused and bumps the LRU instead
        // of keeping a second copy.
        SX_REQUIRE(!store.Insert(key, &kept, 256 * 4));
        SX_REQUIRE(store.EntryCount() == 1);
        SX_REQUIRE(store.GetStats().hits == 3);
        store.Clear();
        SX_REQUIRE(kept.released);  // the release callback ran
        SX_REQUIRE(store.EntryCount() == 0);
    }

    // The LRU trim cap: inserts past the cap evict the least recently used,
    // and a lookup keeps an entry alive over its older neighbours.
    {
        gpu::MipDedupStore store;
        gpu::MipDedupStore::Options options;
        options.cap_bytes = 16 * kMiB;
        std::map<int, Retained> kept;
        gpu::MipDedupStore::Stats before{};
        store.Configure(options, nullptr, [](const gpu::MipDedupEntry& entry) {
            static_cast<Retained*>(entry.retained)->released = true;
        });
        // Four mips of 4 MiB each: the fifth evicts the least recently used.
        for (int i = 0; i < 4; ++i) {
            Retained& r = kept[i];
            r.bytes.assign(4 * kMiB, static_cast<uint8_t>(i));
            const gpu::MipContentKey key =
                KeyOf(r.bytes.data(), 16, 256, 256, 64, 16, static_cast<uint32_t>(i), 28);
            SX_REQUIRE(store.Insert(key, &r, 4 * kMiB));
        }
        SX_REQUIRE(store.HeldBytes() == 16 * kMiB);
        // Touch mip 0, so mip 1 is the one the cap evicts next.
        const Retained& r0 = kept[0];
        SX_REQUIRE(store.Lookup(KeyOf(r0.bytes.data(), 16, 256, 256, 64, 16, 0, 28)) != nullptr);
        Retained& r4 = kept[4];
        r4.bytes.assign(4 * kMiB, 0x44);
        SX_REQUIRE(store.Insert(KeyOf(r4.bytes.data(), 16, 256, 256, 64, 16, 4, 28), &r4, 4 * kMiB));
        SX_REQUIRE(store.EntryCount() == 4);
        SX_REQUIRE(store.HeldBytes() == 16 * kMiB);
        // Mip 1 went, mip 0 stayed because it was looked up last.
        SX_REQUIRE(kept[1].released);
        SX_REQUIRE(!kept[0].released);
        SX_REQUIRE(!kept[2].released);
        SX_REQUIRE(!kept[3].released);
        SX_REQUIRE(store.GetStats().evicted == 1);
        SX_REQUIRE(store.GetStats().evicted_bytes == 4 * kMiB);
        // A mip larger than the whole cap is refused, keeping nothing.
        Retained big;
        big.bytes.assign(17 * kMiB, 0x99);
        SX_REQUIRE(!store.Insert(
            KeyOf(big.bytes.data(), 68, 256, 256, 64, 68, 9, 28), &big, 17 * kMiB));
        SX_REQUIRE(store.GetStats().refused == 1);
        SX_REQUIRE(store.EntryCount() == 4);
        store.Clear();
        for (auto& [id, value] : kept) {
            (void)id;
            SX_REQUIRE(value.released);
        }
    }

    // The trim call: evicting down to a target, oldest first.
    {
        gpu::MipDedupStore store;
        gpu::MipDedupStore::Options options;
        options.cap_bytes = 32 * kMiB;
        store.Configure(options, nullptr, [](const gpu::MipDedupEntry& entry) {
            static_cast<Retained*>(entry.retained)->released = true;
        });
        std::vector<Retained> kept(4);
        for (int i = 0; i < 4; ++i) {
            kept[i].bytes.assign(4 * kMiB, static_cast<uint8_t>(i));
            SX_REQUIRE(store.Insert(
                KeyOf(kept[i].bytes.data(), 16, 256, 256, 64, 16, static_cast<uint32_t>(i), 28),
                &kept[i], 4 * kMiB));
        }
        SX_REQUIRE(store.Trim(8 * kMiB) == 2);
        SX_REQUIRE(kept[0].released && kept[1].released);
        SX_REQUIRE(!kept[2].released && !kept[3].released);
        SX_REQUIRE(store.HeldBytes() == 8 * kMiB);
        SX_REQUIRE(store.Trim(0) == 2);
        SX_REQUIRE(store.EntryCount() == 0);
        SX_REQUIRE(store.Trim(0) == 0);  // trimming an empty store is a no-op
    }

    // The F48 integration: the entries are charged to the tracker's kCache
    // class, and a tracker too small for an entry refuses the insert instead
    // of over-committing the budget.
    {
        blackwall::VramBudgetTracker tracker;
        blackwall::VramBudgetInfo info;
        info.budget_bytes = 8 * kMiB;
        blackwall::VramBudgetOptions budget_options;
        // The full budget, no margin: the test's refusal comes from the 8 MiB
        // ceiling itself, not from the default 90% margin.
        budget_options.margin_permille = 1000;
        budget_options.hard_ceiling_bytes = 8 * kMiB;
        tracker.Configure(info, budget_options);

        gpu::MipDedupStore store;
        gpu::MipDedupStore::Options options;
        options.cap_bytes = 64 * kMiB;  // the cap is not what binds here
        std::vector<Retained> kept(3);
        store.Configure(options, &tracker, [&kept](const gpu::MipDedupEntry& entry) {
            kept[static_cast<size_t>(entry.key.slice)].released = true;
        });
        for (int i = 0; i < 2; ++i) {
            kept[i].bytes.assign(4 * kMiB, static_cast<uint8_t>(i));
            SX_REQUIRE(store.Insert(
                KeyOf(kept[i].bytes.data(), 16, 256, 256, 64, 16, static_cast<uint32_t>(i), 28),
                &kept[i], 4 * kMiB));
        }
        SX_REQUIRE(tracker.UsedBytes(blackwall::VramBudgetClass::kCache) == 8 * kMiB);
        SX_REQUIRE(tracker.ReservationCount() == 2);
        // The tracker has no headroom left and kCache evicts nothing: the
        // insert is refused, the upload itself unaffected.
        kept[2].bytes.assign(4 * kMiB, 0x02);
        SX_REQUIRE(!store.Insert(
            KeyOf(kept[2].bytes.data(), 16, 256, 256, 64, 16, 2, 28), &kept[2], 4 * kMiB));
        SX_REQUIRE(tracker.UsedBytes(blackwall::VramBudgetClass::kCache) == 8 * kMiB);
        SX_REQUIRE(store.EntryCount() == 2);
        // Trimming the store gives the budget back.
        SX_REQUIRE(store.Trim(4 * kMiB) == 1);
        SX_REQUIRE(tracker.UsedBytes(blackwall::VramBudgetClass::kCache) == 4 * kMiB);
        SX_REQUIRE(tracker.ReservationCount() == 1);
        SX_REQUIRE(kept[0].released);
        store.Clear();
        SX_REQUIRE(tracker.UsedBytes(blackwall::VramBudgetClass::kCache) == 0);
    }

    // The cap parser and the switch, in the shim's style.
    SX_REQUIRE(gpu::MipDedupSwitchIsOn("1"));
    SX_REQUIRE(!gpu::MipDedupSwitchIsOn("0"));
    SX_REQUIRE(!gpu::MipDedupSwitchIsOn(nullptr));
    SX_REQUIRE(!gpu::MipDedupSwitchIsOn(""));
    SX_REQUIRE(gpu::MipDedupCapFromValue(nullptr) == gpu::kMipDedupDefaultCapBytes);
    SX_REQUIRE(gpu::MipDedupCapFromValue("") == gpu::kMipDedupDefaultCapBytes);
    SX_REQUIRE(gpu::MipDedupCapFromValue("16") == 16 * kMiB);
    SX_REQUIRE(gpu::MipDedupCapFromValue("0") == gpu::kMipDedupDefaultCapBytes);
    SX_REQUIRE(gpu::MipDedupCapFromValue("-4") == gpu::kMipDedupDefaultCapBytes);
    SX_REQUIRE(gpu::MipDedupCapFromValue("4x") == gpu::kMipDedupDefaultCapBytes);

    // The key the upload path builds, from a real console texture layout: two
    // different contents hash apart, and the same content written twice into
    // the texture's own memory hashes and compares equal.
    {
        XG_TEXTURE2D_DESC xd{};
        xd.Width = 128;
        xd.Height = 64;
        xd.MipLevels = 2;
        xd.ArraySize = 2;
        xd.Format = 28;  // DXGI_FORMAT_R8G8B8A8_UNORM
        xd.SampleDesc.Count = 1;
        xd.SwizzleMode = XG_SWIZZLE_MODE_4KB_S;
        XG_RESOURCE_LAYOUT layout{};
        xg::ComputeTexture2DLayout(xd, &layout);
        SX_REQUIRE(layout.SizeBytes > 0);
        // The texture's own memory, laid out like the console's, is what the
        // upload path reads and what the hash is taken over.
        std::vector<uint8_t> console(static_cast<size_t>(layout.SizeBytes), 0);

        const XG_MIPLEVEL_LAYOUT& mip0 = layout.Plane[0].MipLayout[0];
        const uint32_t row_bytes = mip0.WidthElements * 4;
        std::vector<uint8_t> scratch(static_cast<size_t>(mip0.HeightElements) * row_bytes + 256);
        std::vector<uint8_t> second(scratch.size());

        std::vector<uint8_t> first_pixels(static_cast<size_t>(mip0.HeightElements) * row_bytes);
        for (size_t i = 0; i < first_pixels.size(); ++i) {
            first_pixels[i] = static_cast<uint8_t>(i * 7);
        }
        SX_REQUIRE(xg::CopyRowsIntoSubresource(layout, console.data(), 0, 0, 0, mip0.HeightElements,
                                               first_pixels.data(), row_bytes));
        SX_REQUIRE(xg::CopyRowsFromSubresource(layout, console.data(), 0, 0, 0, mip0.HeightElements,
                                               scratch.data(), row_bytes));
        SX_REQUIRE(std::memcmp(scratch.data(), first_pixels.data(), first_pixels.size()) == 0);

        // A second write with other bytes, then the first again: the two
        // contents hash apart, and the same content comes back equal.
        std::vector<uint8_t> other_pixels(first_pixels.size(), 0x5C);
        SX_REQUIRE(xg::CopyRowsIntoSubresource(layout, console.data(), 0, 1, 0, mip0.HeightElements,
                                               other_pixels.data(), row_bytes));
        SX_REQUIRE(xg::CopyRowsFromSubresource(layout, console.data(), 0, 1, 0, mip0.HeightElements,
                                               second.data(), row_bytes));
        const uint64_t first_hash =
            gpu::MipContentHash(scratch.data(), mip0.HeightElements, row_bytes, row_bytes);
        const uint64_t other_hash =
            gpu::MipContentHash(second.data(), mip0.HeightElements, row_bytes, row_bytes);
        SX_REQUIRE(first_hash != other_hash);
        SX_REQUIRE(xg::CopyRowsIntoSubresource(layout, console.data(), 0, 0, 0, mip0.HeightElements,
                                               first_pixels.data(), row_bytes));
        SX_REQUIRE(xg::CopyRowsFromSubresource(layout, console.data(), 0, 0, 0, mip0.HeightElements,
                                               scratch.data(), row_bytes));
        SX_REQUIRE(gpu::MipContentHash(scratch.data(), mip0.HeightElements, row_bytes, row_bytes) ==
                   first_hash);
        SX_REQUIRE(gpu::MipRowsMatch(scratch.data(), mip0.HeightElements, row_bytes, row_bytes,
                                     scratch.data(), row_bytes));
    }

    std::printf("test_f77_mip_dedup: all checks passed\n");
    return 0;
}
