// F57 (issue #204) - the hot drawn-PSO record, the set it flushes into, and
// the release the set drives: hot-set persistence and reload, one-shot
// dropped_once protection, and the keys an OOM shed takes.
#include "sx_check.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "blackwall/gpu/drawn_pso_hotset.h"
#include "blackwall/gpu/pipeline_pool.h"

using namespace blackwall;
using blackwall::gpu::DrawnHotsetDirFromValue;
using blackwall::gpu::DrawnPsoHotset;
using blackwall::gpu::HotsetEntry;
using blackwall::gpu::HotsetLine;
using blackwall::gpu::HotsetLineFromText;
using blackwall::gpu::kDrawnPipelinesFileName;
using blackwall::gpu::PsoEvictionOutcome;
using blackwall::gpu::PsoKind;
using blackwall::gpu::PsoResidencyTracker;

namespace {

// A directory of the run's own, so the file test never reads one a title wrote.
std::string TemporaryDirectory() {
    std::filesystem::path dir =
        std::filesystem::temp_directory_path() / "blackwall-f57-hotset-test";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir.string();
}

}  // namespace

int main() {
    // The switch's value is the directory itself, not a flag.
    SX_REQUIRE(DrawnHotsetDirFromValue(nullptr).empty());
    SX_REQUIRE(DrawnHotsetDirFromValue("") .empty());
    SX_REQUIRE(DrawnHotsetDirFromValue("somewhere") == "somewhere");

    // The hot path: what is recorded is what is drained, duplicates collapsed,
    // and a zero is never a draw.
    {
        DrawnPsoHotset hotset;
        hotset.RecordDrawn(0);
        hotset.RecordDrawn(0x11);
        hotset.RecordDrawn(0x22);
        hotset.RecordDrawn(0x11);  // the same state, drawn twice in the window
        const std::vector<uint64_t> drained = hotset.DrainIntoHotset();
        SX_REQUIRE(drained.size() == 2);
        SX_REQUIRE(hotset.IsHot(0x11) && hotset.IsHot(0x22));
        SX_REQUIRE(hotset.hot_count() == 2);
        // The window closed with the drain: a second drain names nothing new.
        SX_REQUIRE(hotset.DrainIntoHotset().empty());
    }

    // The record is safe from several threads at once, and every hash any
    // thread recorded is in the set the flush reads.
    {
        DrawnPsoHotset hotset;
        constexpr int kThreads = 8;
        constexpr int kPerThread = 64;
        std::vector<std::thread> threads;
        for (int t = 0; t < kThreads; ++t) {
            threads.emplace_back([&hotset, t] {
                for (int i = 0; i < kPerThread; ++i) {
                    hotset.RecordDrawn(static_cast<uint64_t>(t * kPerThread + i + 1));
                }
            });
        }
        for (std::thread& thread : threads) thread.join();
        const std::vector<uint64_t> drained = hotset.DrainIntoHotset();
        std::set<uint64_t> seen(drained.begin(), drained.end());
        SX_REQUIRE(seen.size() == static_cast<size_t>(kThreads * kPerThread));
        for (int h = 1; h <= kThreads * kPerThread; ++h) {
            SX_REQUIRE(seen.count(static_cast<uint64_t>(h)) == 1);
        }
    }

    // A ring the flusher did not reach for a whole lap keeps its newest slots.
    {
        DrawnPsoHotset hotset(8);
        for (uint64_t hash = 1; hash <= 100; ++hash) hotset.RecordDrawn(hash);
        const std::vector<uint64_t> drained = hotset.DrainIntoHotset();
        SX_REQUIRE(drained.size() == 8);
        for (uint64_t hash = 93; hash <= 100; ++hash) {
            SX_REQUIRE(hotset.IsHot(hash));
        }
        SX_REQUIRE(!hotset.IsHot(1));
    }

    // The file: one hash per line, a `dropped` mark behind a released state,
    // comments and blank lines skipped, malformed lines counted and refused.
    {
        const std::string directory = TemporaryDirectory();
        const std::string path = (std::filesystem::path(directory) /
                                  std::string(kDrawnPipelinesFileName)).string();

        DrawnPsoHotset writer;
        writer.DrainIntoHotset();
        writer.RecordDrawn(0xAABBCCDD00000001ull);
        writer.RecordDrawn(0xAABBCCDD00000002ull);
        writer.DrainIntoHotset();
        writer.MarkDropped(0xAABBCCDD00000002ull);
        SX_REQUIRE(writer.Save(path));

        DrawnPsoHotset reader;
        SX_REQUIRE(reader.Load(path));
        SX_REQUIRE(reader.IsHot(0xAABBCCDD00000001ull));
        SX_REQUIRE(reader.IsHot(0xAABBCCDD00000002ull));
        SX_REQUIRE(!reader.WasDroppedOnce(0xAABBCCDD00000001ull));
        SX_REQUIRE(reader.WasDroppedOnce(0xAABBCCDD00000002ull));
        SX_REQUIRE(reader.unparsed_lines() == 0);

        // A file with lines that are not hashes: the hashes are kept, the rest
        // is counted, and nothing is believed that does not parse.
        std::filesystem::remove(path);
        {
            std::ofstream out(path, std::ios::binary);
            SX_REQUIRE(static_cast<bool>(out));
            out << "# a comment\n\n";
            out << HotsetLine(HotsetEntry{0x1234, false}) << "\n";
            out << "not-a-hash\n";
            out << "zzzzzzzzzzzzzzzz\n";
        }
        DrawnPsoHotset picky;
        SX_REQUIRE(picky.Load(path));
        SX_REQUIRE(picky.IsHot(0x1234));
        SX_REQUIRE(picky.unparsed_lines() == 2);

        // An absent file is not an error and leaves the set alone.
        DrawnPsoHotset untouched;
        SX_REQUIRE(!untouched.Load((std::filesystem::path(directory) / "absent.txt").string()));
        SX_REQUIRE(untouched.hot_count() == 0);
    }

    // The line format round-trips, and a line that is not a hash is refused.
    {
        HotsetEntry entry;
        SX_REQUIRE(HotsetLineFromText(HotsetLine(HotsetEntry{0xDEADBEEF, false}), entry));
        SX_REQUIRE(entry.hash == 0xDEADBEEF && !entry.dropped_once);
        SX_REQUIRE(entry.manifest_key == 0u);
        SX_REQUIRE(HotsetLineFromText(HotsetLine(HotsetEntry{0xDEADBEEF, true}), entry));
        SX_REQUIRE(entry.hash == 0xDEADBEEF && entry.dropped_once);
        SX_REQUIRE(!HotsetLineFromText("0", entry));
        SX_REQUIRE(!HotsetLineFromText(std::string(16, '0'), entry));  // zero is not a state
        SX_REQUIRE(!HotsetLineFromText("0123456789abcdeg", entry));    // not hex
        SX_REQUIRE(!HotsetLineFromText("0123456789abcdef extra", entry));
    }

    // Issue #852: the manifest pipeline key is an additive column behind the
    // hash; a single-hash line answers it as zero, the column round-trips with
    // and without the dropped mark, and a malformed column is refused.
    {
        SX_REQUIRE(HotsetLine(HotsetEntry{0xDEADBEEF, false, 0x1234567890ABCDEFull}) ==
                   "00000000deadbeef manifest 1234567890abcdef");
        SX_REQUIRE(HotsetLine(HotsetEntry{0xDEADBEEF, true, 0x1234567890ABCDEFull}) ==
                   "00000000deadbeef dropped manifest 1234567890abcdef");
        HotsetEntry entry;
        SX_REQUIRE(HotsetLineFromText(
            HotsetLine(HotsetEntry{0xDEADBEEF, true, 0x1234567890ABCDEFull}), entry));
        SX_REQUIRE(entry.hash == 0xDEADBEEF && entry.dropped_once);
        SX_REQUIRE(entry.manifest_key == 0x1234567890ABCDEFull);
        // Either order of the two optional fields parses.
        SX_REQUIRE(HotsetLineFromText(
            "00000000deadbeef manifest 0000000000009999 dropped", entry));
        SX_REQUIRE(entry.hash == 0xDEADBEEF && entry.dropped_once);
        SX_REQUIRE(entry.manifest_key == 0x9999ull);
        SX_REQUIRE(!HotsetLineFromText("00000000deadbeef manifest 0000000000000000", entry));
        SX_REQUIRE(!HotsetLineFromText("00000000deadbeef manifest", entry));
        SX_REQUIRE(!HotsetLineFromText("00000000deadbeef manifest 0000000000009999 manifest 1",
                                       entry));
        SX_REQUIRE(!HotsetLineFromText("00000000deadbeef dropped dropped", entry));
        SX_REQUIRE(!HotsetLineFromText("00000000deadbeef manifest 0000000000009999 extra",
                                       entry));

        const std::string directory = TemporaryDirectory();
        const std::string path = (std::filesystem::path(directory) /
                                  std::string(kDrawnPipelinesFileName)).string();
        DrawnPsoHotset writer;
        writer.RecordDrawn(0x1111ull, 0x9999ull);
        writer.RecordDrawn(0x2222ull);
        // A hash recorded first without a key and then with one keeps the key.
        writer.RecordDrawn(0x3333ull);
        writer.RecordDrawn(0x3333ull, 0x7777ull);
        SX_REQUIRE(writer.DrainIntoHotset().size() == 3);
        SX_REQUIRE(writer.ManifestKey(0x1111ull) == 0x9999ull);
        SX_REQUIRE(writer.ManifestKey(0x2222ull) == 0u);
        SX_REQUIRE(writer.ManifestKey(0x3333ull) == 0x7777ull);
        SX_REQUIRE(writer.Save(path));
        DrawnPsoHotset reader;
        SX_REQUIRE(reader.Load(path));
        SX_REQUIRE(reader.IsHot(0x1111ull) && reader.IsHot(0x2222ull) && reader.IsHot(0x3333ull));
        SX_REQUIRE(reader.ManifestKey(0x1111ull) == 0x9999ull);
        SX_REQUIRE(reader.ManifestKey(0x2222ull) == 0u);
        SX_REQUIRE(reader.ManifestKey(0x3333ull) == 0x7777ull);
        SX_REQUIRE(reader.unparsed_lines() == 0);
    }

    // The release the flush drives: a graphics state the window did not draw
    // with is named; a drawn one and a compute one are not. Each flush closes
    // its own window, so a state that drew in the first window and not in the
    // second is named by the second.
    {
        PsoResidencyTracker tracker;
        tracker.Track(0x100, PsoKind::kGraphics);
        tracker.Track(0x101, PsoKind::kGraphics);
        tracker.Track(0x102, PsoKind::kCompute);
        tracker.MarkDrawn(0x101);
        tracker.MarkDrawn(0x102);

        const std::vector<uint64_t> first = tracker.TakeUndrawnGraphics();
        SX_REQUIRE(first.size() == 1 && first[0] == 0x100);
        // The window closed with the take. The compute state is never named,
        // and every graphics state that drew with nothing in the new window is
        // named now: unused is unused, window by window.
        const std::vector<uint64_t> second = tracker.TakeUndrawnGraphics();
        SX_REQUIRE(second.size() == 2);
        SX_REQUIRE(second[0] == 0x100 && second[1] == 0x101);

        // The state that was released and made again is not named while it
        // carries its dropped-once mark: a one-shot draw that repeats is not
        // dropped again by the routine release.
        tracker.MarkEvicted(0x100);
        SX_REQUIRE(tracker.WasDroppedOnce(0x100));
        tracker.Track(0x100, PsoKind::kGraphics);
        const std::vector<uint64_t> third = tracker.TakeUndrawnGraphics();
        SX_REQUIRE(third.size() == 1 && third[0] == 0x101);

        // The OOM shed may still take the spared state, after the states that
        // never drew and before the drawn ones. A compute state is never
        // named, and the cap holds.
        tracker.Track(0x103, PsoKind::kGraphics);
        const std::vector<uint64_t> shed = tracker.GraphicsToShed(8);
        SX_REQUIRE(shed.size() == 3);
        SX_REQUIRE(shed[0] == 0x103);  // never drew: first
        SX_REQUIRE(shed[1] == 0x101);  // undrawn, never dropped: second
        SX_REQUIRE(shed[2] == 0x100);  // dropped once, spared by the release: third
        SX_REQUIRE(tracker.GraphicsToShed(1).size() == 1);
        SX_REQUIRE(tracker.GraphicsToShed(1)[0] == 0x103);
        SX_REQUIRE(tracker.GraphicsToShed(0).empty());
    }

    std::cout << "[test_f57_drawn_pso_hotset] all checks passed\n";
    return 0;
}
