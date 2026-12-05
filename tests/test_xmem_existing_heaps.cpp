// N4 - D3D12 existing-heap probe test. Synthetic memory only; no game data.
#include "sx_check.h"

#include <iostream>
#include <string>

#include "blackwall/gpu/d3d12_backend.h"
#include "blackwall/kernel/xmem_existing_heaps.h"

using namespace blackwall;

namespace {

const XMemExistingHeapProbeRow* FindRow(const XMemExistingHeapProbeReport& report,
                                        const std::string& test) {
    for (const auto& row : report.rows) {
        if (row.test == test) {
            return &row;
        }
    }
    return nullptr;
}

}  // namespace

int main() {
    D3D12Backend backend;
    auto st = backend.Initialize(true, false);
    SX_REQUIRE(st.ok());

    XMemExistingHeapProbeReport report;
    st = RunXMemExistingHeapProbe(backend.NativeDevice(), false, report);
    SX_REQUIRE(st.ok());
    SX_REQUIRE(report.has_device);
    SX_REQUIRE(!report.rows.empty());

    for (const auto& row : report.rows) {
        SX_REQUIRE(!row.test.empty());
        SX_REQUIRE(!row.note.empty());
        std::cout << "[test_xmem_existing_heaps] " << row.test << " "
                  << XMemProbeOutcomeName(row.outcome) << " " << row.note << "\n";
    }

    SX_REQUIRE(FindRow(report, "feature-existing-heaps") != nullptr);
    SX_REQUIRE(FindRow(report, "open-address-64mib") != nullptr);
    SX_REQUIRE(FindRow(report, "protect-while-open") != nullptr);
    SX_REQUIRE(FindRow(report, "protect-after-release") != nullptr);
    SX_REQUIRE(FindRow(report, "section-sec-reserve") != nullptr);

    if (!report.feature_supported) {
        // The adapter does not offer the mechanism: every device row must say
        // so instead of pretending it ran.
        SX_REQUIRE(FindRow(report, "open-address-64mib")->outcome == XMemProbeOutcome::Skipped);
        std::cout << "[test_xmem_existing_heaps] existing heaps unsupported here; rows skipped\n";
        return 0;
    }

    const auto* open = FindRow(report, "open-address-64mib");
    SX_REQUIRE(open->outcome == XMemProbeOutcome::Ok);
    SX_REQUIRE(!open->note.empty());

    // The invariant N4 depends on: while a heap stands, the OS refuses to
    // change protection on those pages; after the release it accepts again.
    const auto* protect = FindRow(report, "protect-while-open");
    SX_REQUIRE(protect->outcome == XMemProbeOutcome::Refused);
    SX_REQUIRE(protect->from_win32_error);
    SX_REQUIRE(protect->error == 87);

    const auto* after = FindRow(report, "protect-after-release");
    SX_REQUIRE(after->outcome == XMemProbeOutcome::Ok);

    const auto* reserve = FindRow(report, "section-sec-reserve");
    SX_REQUIRE(reserve->outcome == XMemProbeOutcome::Refused);
    SX_REQUIRE(!reserve->from_win32_error);
    SX_REQUIRE(reserve->error == static_cast<long>(0x80070057L));  // E_INVALIDARG

    std::cout << "[test_xmem_existing_heaps] ok rows=" << report.rows.size()
              << " ok=" << report.Count(XMemProbeOutcome::Ok)
              << " refused=" << report.Count(XMemProbeOutcome::Refused)
              << " skipped=" << report.Count(XMemProbeOutcome::Skipped) << "\n";
    return 0;
}
