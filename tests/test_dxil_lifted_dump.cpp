// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// #412: lifted module dump dedup by content hash plus first-hit bound
// accounting. Exercises DxilLiftedDumpSink directly: dedup of duplicate
// containers against the 4096-file bound, bound enforcement, and the first-hit
// truncation/refusal accounting. No device and no host API behind it; a fresh
// sink per scenario, pointed at a scratch dir via BLACKWALL_DXIL_DUMP_DIR.
#include "blackwall/gpu/dxil_lifted_dump.h"
#include "sx_check.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;
using blackwall::DxilLiftedDumpSink;
using blackwall::FormatLoopCapReportLine;
using blackwall::LoopCapReportSink;

constexpr char kDumpDir[] = "C:\\blackwall_dxil_dump_test";

// Creates N distinct containers and records how many files were actually
// written. Distinct content means distinct hashes; duplicate content dedups.
std::vector<uint8_t> ContainerOf(uint32_t seed) {
    std::vector<uint8_t> v(32);
    // Injective over [0, 4096): the low 16 bits of seed land in bytes 0-1,
    // so no two seeds in range collide.
    for (size_t i = 0; i < v.size(); ++i) {
        v[i] = static_cast<uint8_t>((seed >> (8 * (i % 4))) & 0xFFu);
    }
    return v;
}

void SetDumpDir(const char* dir) { _putenv_s("BLACKWALL_DXIL_DUMP_DIR", dir); }
void ClearDumpDir() { _putenv_s("BLACKWALL_DXIL_DUMP_DIR", ""); }

}  // namespace

int main() {
    // Setup a clean scratch directory.
    fs::remove_all(kDumpDir);
    fs::create_directories(kDumpDir);
    SetDumpDir(kDumpDir);

    // 1. Dedup: the same container written twice produces one file.
    {
        DxilLiftedDumpSink sink;
        const auto c = ContainerOf(1);
        SX_REQUIRE(sink.Write(0, 0, c.data(), c.size()));
        SX_REQUIRE(!sink.Write(0, 1, c.data(), c.size()));  // duplicate hash
        SX_REQUIRE(sink.written() == 1u);
        SX_REQUIRE(sink.duplicates() == 1u);
        SX_REQUIRE(sink.refused() == 0u);
        SX_REQUIRE(sink.dropped() == 1u);
        SX_REQUIRE(!sink.bound_hit());
    }

    // 2. Bound enforcement: writing kMaxFiles distinct containers fills the
    // bound; the next distinct container is refused without writing.
    {
        DxilLiftedDumpSink sink;
        for (uint32_t i = 0; i < DxilLiftedDumpSink::kMaxFiles; ++i) {
            const auto c = ContainerOf(i);
            SX_REQUIRE(sink.Write(0, i, c.data(), c.size()));
        }
        SX_REQUIRE(sink.written() == DxilLiftedDumpSink::kMaxFiles);
        // The first-hit log line was emitted on the 4096th distinct write
        // (bound reached when written_ >= kMaxFiles is checked before write;
        // here the 4096th write succeeds, the 4097th is refused). So the next
        // distinct one is refused and bound_hit is true.
        const auto extra = ContainerOf(9999);
        SX_REQUIRE(!sink.Write(0, 9999, extra.data(), extra.size()));
        SX_REQUIRE(sink.bound_hit());
        SX_REQUIRE(sink.refused() == 1u);
        SX_REQUIRE(sink.dropped() == 1u);
    }

    // 3. Refusal accounting under the bound: duplicates still do not count
    // against the bound even once near-full.
    {
        fs::remove_all(kDumpDir);
        fs::create_directories(kDumpDir);
        DxilLiftedDumpSink sink;
        for (uint32_t i = 0; i < DxilLiftedDumpSink::kMaxFiles - 2; ++i) {
            const auto c = ContainerOf(i);
            SX_REQUIRE(sink.Write(0, i, c.data(), c.size()));
        }
        SX_REQUIRE(sink.written() == DxilLiftedDumpSink::kMaxFiles - 2);
        // Two more distinct seeds outside the loop range fill the bound exactly.
        const uint32_t kLast = DxilLiftedDumpSink::kMaxFiles - 2;
        SX_REQUIRE(sink.Write(0, kLast, ContainerOf(kLast).data(), 32));
        SX_REQUIRE(sink.Write(0, kLast + 1, ContainerOf(kLast + 1).data(), 32));
        SX_REQUIRE(sink.written() == DxilLiftedDumpSink::kMaxFiles);
        SX_REQUIRE(!sink.bound_hit());
        // Duplicates still drop without consuming the bound.
        SX_REQUIRE(!sink.Write(0, kLast, ContainerOf(kLast).data(), 32));
        SX_REQUIRE(sink.duplicates() == 1u);
        SX_REQUIRE(!sink.bound_hit());
        // The next distinct is refused and the first-hit line fires.
        SX_REQUIRE(!sink.Write(0, DxilLiftedDumpSink::kMaxFiles + 1,
                             ContainerOf(DxilLiftedDumpSink::kMaxFiles + 1).data(), 32));
        SX_REQUIRE(sink.bound_hit());
        SX_REQUIRE(sink.refused() == 1u);
    }

    // 4. Disabled dump dir: nothing is written or counted.
    {
        ClearDumpDir();
        DxilLiftedDumpSink sink;
        SX_REQUIRE(!sink.Write(0, 0, ContainerOf(1).data(), 32));
        SX_REQUIRE(sink.written() == 0u);
        SX_REQUIRE(sink.duplicates() == 0u);
        SX_REQUIRE(sink.refused() == 0u);
        SX_REQUIRE(!sink.bound_hit());
    }

    // 5. Issue #527: the host loop-cap report records each program once and
    // names its sorted loop indices.
    {
        LoopCapReportSink report;
        SX_REQUIRE(report.Record(0x1122334455667788ull, {3u, 1u, 3u}));
        SX_REQUIRE(report.programs() == 1u);
        SX_REQUIRE(report.entries() == 2u);
        SX_REQUIRE(report.Reported(0x1122334455667788ull));
        const std::vector<uint32_t> loops = report.LoopsOf(0x1122334455667788ull);
        SX_REQUIRE(loops.size() == 2u && loops[0] == 1u && loops[1] == 3u);
        SX_REQUIRE(!report.Record(0x1122334455667788ull, {1u, 3u}));
        SX_REQUIRE(report.programs() == 1u);
        SX_REQUIRE(report.entries() == 2u);
        SX_REQUIRE(report.Record(0xAABBCCDDEEFF0011ull, {0u}));
        SX_REQUIRE(report.programs() == 2u);
        SX_REQUIRE(report.entries() == 3u);
        const std::string line =
            FormatLoopCapReportLine(0x1122334455667788ull, loops);
        SX_REQUIRE(line.find("1122334455667788") != std::string::npos);
        SX_REQUIRE(line.find("loops 1,3") != std::string::npos);

        // Issue #840: the report also carries the count of loops the
        // literal-counted exemption took off the cap.  A program with no
        // capped loop and one exempt loop still gets its line, naming the
        // zero capped loops and the exempt count.
        SX_REQUIRE(report.Record(0x0102030405060708ull, {}, 1u));
        SX_REQUIRE(report.programs() == 3u);
        SX_REQUIRE(report.entries() == 3u);
        SX_REQUIRE(report.exempt_entries() == 1u);
        SX_REQUIRE(report.ExemptOf(0x0102030405060708ull) == 1u);
        SX_REQUIRE(report.ExemptOf(0x1122334455667788ull) == 0u);
        const std::string exempt_line =
            FormatLoopCapReportLine(0x0102030405060708ull, {}, 1u);
        SX_REQUIRE(exempt_line.find("loops none") != std::string::npos);
        SX_REQUIRE(exempt_line.find("exempt 1") != std::string::npos);
        const std::string capped_line =
            FormatLoopCapReportLine(0x1122334455667788ull, loops, 2u);
        SX_REQUIRE(capped_line.find("loops 1,3") != std::string::npos);
        SX_REQUIRE(capped_line.find("exempt 2") != std::string::npos);
    }

    // 6. Issue #527 review note 8: a long report-on run cannot grow the sink
    // map without bound; distinct programs past the cap are refused and
    // counted instead of stored.
    {
        LoopCapReportSink report;
        for (uint32_t i = 0; i < LoopCapReportSink::kMaxPrograms; ++i) {
            SX_REQUIRE(report.Record(static_cast<uint64_t>(i) + 1u, {0u}));
        }
        SX_REQUIRE(report.programs() == LoopCapReportSink::kMaxPrograms);
        SX_REQUIRE(report.entries() == LoopCapReportSink::kMaxPrograms);
        SX_REQUIRE(report.refused() == 0u);
        SX_REQUIRE(!report.Record(0xFFFFFFFFFFFFFFFFull, {2u}));
        SX_REQUIRE(report.refused() == 1u);
        SX_REQUIRE(report.programs() == LoopCapReportSink::kMaxPrograms);
        SX_REQUIRE(report.entries() == LoopCapReportSink::kMaxPrograms);
        SX_REQUIRE(!report.Reported(0xFFFFFFFFFFFFFFFFull));
        // An already recorded program still answers false without being
        // counted as refused.
        SX_REQUIRE(!report.Record(1u, {0u}));
        SX_REQUIRE(report.refused() == 1u);
    }

    fs::remove_all(kDumpDir);
    SetDumpDir(kDumpDir);
    std::printf("test_dxil_lifted_dump: all checks passed\n");
    return 0;
}
