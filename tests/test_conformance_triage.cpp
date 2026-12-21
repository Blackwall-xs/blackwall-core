// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #857: device-free unit test for the conformance findings baseline and
// triage (include/blackwall/gpu/conformance_findings.h). It reads the recorded
// finding fixtures under tests/fixtures/conformance/, needs no adapter, no
// WARP and no dxil.dll, and proves:
//
//   * a known finding is suppressed (zero new findings, triage passes);
//   * a new finding is reported and fails triage unless it is allowed;
//   * a fixed finding is reported fixed, and another outcome change is
//     reported changed;
//   * a baseline recorded for another adapter class does not match, so its
//     finding is new rather than known;
//   * the adapter class fields and the JSON document round trip as declared.

#include "sx_check.h"

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

#include "blackwall/gpu/conformance_findings.h"

namespace {

using blackwall::gpu::conformance::AdapterRecord;
using blackwall::gpu::conformance::CaseOutcome;
using blackwall::gpu::conformance::CaseRecord;
using blackwall::gpu::conformance::DriverVersionClass;
using blackwall::gpu::conformance::FindingsSummary;
using blackwall::gpu::conformance::FindingsSummaryJson;
using blackwall::gpu::conformance::ParseFindingsSummary;
using blackwall::gpu::conformance::Triage;
using blackwall::gpu::conformance::TriageEntry;
using blackwall::gpu::conformance::TriageFails;
using blackwall::gpu::conformance::TriageKind;
using blackwall::gpu::conformance::TriageKindName;
using blackwall::gpu::conformance::TriageLine;
using blackwall::gpu::conformance::TriageReport;
using blackwall::gpu::conformance::TriageSummaryLine;
using blackwall::gpu::conformance::VendorIdText;

std::string ReadFixture(const char* name) {
    const std::string path =
        std::string(BLACKWALL_SOURCE_DIR) + "/tests/fixtures/conformance/" + name;
    std::ifstream file(path, std::ios::binary);
    if (!file.good()) {
        std::cerr << "[test_conformance_triage] cannot open " << name << "\n";
        std::exit(1);
    }
    std::ostringstream text;
    text << file.rdbuf();
    return text.str();
}

FindingsSummary LoadFixture(const char* name) {
    FindingsSummary summary;
    std::string error;
    if (!ParseFindingsSummary(ReadFixture(name), &summary, &error)) {
        std::cerr << "[test_conformance_triage] " << name << ": " << error << "\n";
        std::exit(1);
    }
    return summary;
}

const TriageEntry* FindEntry(const TriageReport& report, const char* case_name,
                             TriageKind kind) {
    for (const TriageEntry& entry : report.entries) {
        if (entry.case_name == case_name && entry.kind == kind) return &entry;
    }
    return nullptr;
}

void CheckClassFields() {
    SX_REQUIRE(VendorIdText(0x1002) == "0x1002");
    // The DXGI UMD version 32.0.31013.0 packs major and minor in the two top
    // 16-bit fields; the class is the branch "32.0".
    const uint64_t packed = (uint64_t{32} << 48) | (uint64_t{0} << 32) |
                            (uint64_t{31013} << 16) | uint64_t{0};
    SX_REQUIRE(DriverVersionClass(packed) == "32.0");
    SX_REQUIRE(DriverVersionClass(0) == "n/a");
    SX_REQUIRE(blackwall::gpu::conformance::DeviceFamilyClass(true, 0x1414, 0) == "warp");
    SX_REQUIRE(blackwall::gpu::conformance::DeviceFamilyClass(false, 0x1002, 0x73DF) ==
               "RDNA 2");
    SX_REQUIRE(blackwall::gpu::conformance::DeviceFamilyClass(false, 0x10DE, 0) == "nvidia");
}

void CheckKnownFindingSuppressed(const FindingsSummary& baseline) {
    const FindingsSummary recorded = LoadFixture("run-known.json");
    const TriageReport report = Triage(baseline, recorded);
    // run-known.json carries the eleven lifted cases; wave_reduce_u32 and
    // cfg_divergence pass since issue #573, so trig_preop_f64 is the one known
    // finding the merged 17-case baseline still records.
    SX_REQUIRE(report.known == 1u);
    SX_REQUIRE(report.new_findings == 0u);
    SX_REQUIRE(report.fixed == 0u);
    SX_REQUIRE(report.changed == 0u);
    SX_REQUIRE(report.entries.size() == 1u);
    const TriageEntry* known = FindEntry(report, "trig_preop_f64", TriageKind::kKnown);
    SX_REQUIRE(known != nullptr);
    SX_REQUIRE(known->recorded == CaseOutcome::kFinding);
    SX_REQUIRE(known->baseline == CaseOutcome::kFinding);
    SX_REQUIRE(std::string(TriageKindName(known->kind)) == "known");
    SX_REQUIRE(TriageLine(*known).find("kind=known") != std::string::npos);
    SX_REQUIRE(TriageSummaryLine(report) ==
               "[blackwall-conformance-triage-summary] known=1 new=0 fixed=0 changed=0");
    SX_REQUIRE(!TriageFails(report, false));
}

void CheckNewFindingFails(const FindingsSummary& baseline) {
    const FindingsSummary recorded = LoadFixture("run-new-finding.json");
    const TriageReport report = Triage(baseline, recorded);
    SX_REQUIRE(report.new_findings == 1u);
    SX_REQUIRE(report.known == 1u);
    SX_REQUIRE(report.fixed == 0u);
    const TriageEntry* fresh = FindEntry(report, "alu_i32", TriageKind::kNew);
    SX_REQUIRE(fresh != nullptr);
    SX_REQUIRE(fresh->recorded == CaseOutcome::kFinding);
    SX_REQUIRE(fresh->baseline == CaseOutcome::kPass);
    SX_REQUIRE(std::string(TriageKindName(fresh->kind)) == "new");
    SX_REQUIRE(TriageLine(*fresh).find("kind=new") != std::string::npos);
    SX_REQUIRE(TriageFails(report, false));
    SX_REQUIRE(!TriageFails(report, true));
}

void CheckFixedAndChangedReported(const FindingsSummary& baseline) {
    const FindingsSummary recorded = LoadFixture("run-fixed.json");
    const TriageReport report = Triage(baseline, recorded);
    SX_REQUIRE(report.known == 0u);
    SX_REQUIRE(report.new_findings == 0u);
    SX_REQUIRE(report.fixed == 1u);
    SX_REQUIRE(report.changed == 1u);
    const TriageEntry* fixed = FindEntry(report, "trig_preop_f64", TriageKind::kFixed);
    SX_REQUIRE(fixed != nullptr);
    SX_REQUIRE(fixed->recorded == CaseOutcome::kPass);
    SX_REQUIRE(fixed->baseline == CaseOutcome::kFinding);
    SX_REQUIRE(TriageLine(*fixed).find("kind=fixed") != std::string::npos);
    const TriageEntry* changed = FindEntry(report, "descriptor_table", TriageKind::kChanged);
    SX_REQUIRE(changed != nullptr);
    SX_REQUIRE(changed->recorded == CaseOutcome::kPass);
    SX_REQUIRE(changed->baseline == CaseOutcome::kSkip);
    SX_REQUIRE(TriageLine(*changed).find("kind=changed") != std::string::npos);
    SX_REQUIRE(!TriageFails(report, false));
}

void CheckOtherAdapterClassDoesNotMatch(const FindingsSummary& baseline) {
    const FindingsSummary recorded = LoadFixture("run-other-adapter.json");
    SX_REQUIRE(recorded.adapters.size() == 1u);
    SX_REQUIRE(recorded.adapters[0].device_family_class == "RDNA 3");
    const TriageReport report = Triage(baseline, recorded);
    // No class key matches the checked-in RDNA 2 baseline, so the finding on
    // alu_i32 is new and nothing is known or fixed.
    SX_REQUIRE(report.known == 0u);
    SX_REQUIRE(report.fixed == 0u);
    SX_REQUIRE(report.changed == 0u);
    SX_REQUIRE(report.new_findings == 1u);
    SX_REQUIRE(report.entries.size() == 1u);
    const TriageEntry* fresh = FindEntry(report, "alu_i32", TriageKind::kNew);
    SX_REQUIRE(fresh != nullptr);
    SX_REQUIRE(fresh->device_family_class == "RDNA 3");
    SX_REQUIRE(TriageFails(report, false));
}

void CheckDocumentRoundTrip(const FindingsSummary& baseline) {
    const std::string text = FindingsSummaryJson(baseline);
    SX_REQUIRE(text.rfind("{\"schema\":\"blackwall.conformance-findings/1\",\"adapters\":", 0) ==
               0);
    FindingsSummary reparsed;
    std::string error;
    SX_REQUIRE(ParseFindingsSummary(text, &reparsed, &error));
    SX_REQUIRE(reparsed.adapters.size() == baseline.adapters.size());
    for (size_t index = 0; index < baseline.adapters.size(); ++index) {
        const AdapterRecord& a = baseline.adapters[index];
        const AdapterRecord& b = reparsed.adapters[index];
        SX_REQUIRE(b.vendor == a.vendor);
        SX_REQUIRE(b.device_family_class == a.device_family_class);
        SX_REQUIRE(b.driver_version_class == a.driver_version_class);
        SX_REQUIRE(b.cases.size() == a.cases.size());
        for (size_t i = 0; i < a.cases.size(); ++i) {
            SX_REQUIRE(b.cases[i].case_name == a.cases[i].case_name);
            SX_REQUIRE(b.cases[i].outcome == a.cases[i].outcome);
        }
    }
    // The baseline compared with itself is all known and never fails: the three
    // findings left on the discrete class are trig_preop_f64,
    // driver_signed_zero and driver_nan_compare, plus the WARP class's own
    // trig_preop_f64 finding (issue #565) and the other-class Microsoft Basic
    // Render Driver's trig_preop_f64 finding, so the baseline carries five
    // known findings total (issue #950).
    const TriageReport self = Triage(baseline, baseline);
    SX_REQUIRE(self.known == 5u);
    SX_REQUIRE(self.new_findings == 0u);
    SX_REQUIRE(self.fixed == 0u);
    SX_REQUIRE(self.changed == 0u);
    SX_REQUIRE(!TriageFails(self, false));
    // A wrong schema tag and an unknown outcome are refused.
    FindingsSummary ignored;
    SX_REQUIRE(!ParseFindingsSummary(
        "{\"schema\":\"blackwall.conformance-findings/2\",\"adapters\":[]}", &ignored, &error));
    SX_REQUIRE(!ParseFindingsSummary(
        "{\"schema\":\"blackwall.conformance-findings/1\",\"adapters\":[{\"vendor\":\"0x1002\","
        "\"device_family_class\":\"RDNA 2\",\"driver_version_class\":\"32.0\","
        "\"cases\":[{\"case\":\"alu_i32\",\"outcome\":\"melted\"}]}]}",
        &ignored, &error));
}

}  // namespace

int main() {
    const FindingsSummary baseline = LoadFixture("baseline.json");
    SX_REQUIRE(baseline.adapters.size() == 3u);
    SX_REQUIRE(baseline.adapters[0].vendor == "0x1002");
    SX_REQUIRE(baseline.adapters[0].device_family_class == "RDNA 2");
    SX_REQUIRE(baseline.adapters[0].driver_version_class == "32.0");
    SX_REQUIRE(baseline.adapters[0].cases.size() == 17u);
    SX_REQUIRE(baseline.adapters[1].vendor == "0x1414");
    SX_REQUIRE(baseline.adapters[1].device_family_class == "warp");
    SX_REQUIRE(baseline.adapters[1].driver_version_class == "10.0");
    SX_REQUIRE(baseline.adapters[1].cases.size() == 17u);
    // Issue #565: the wave-free lifted compute modules compile and pass on
    // WARP now; the wave-using cases and the six driver-miscompile shapes
    // from #592 keep the host's wave-range limit as a skip, and the f64 case
    // reports the same finding the discrete adapter does.
    const CaseOutcome warp_outcomes[17] = {
        CaseOutcome::kPass,  CaseOutcome::kPass,  CaseOutcome::kPass,
        CaseOutcome::kFinding, CaseOutcome::kSkip, CaseOutcome::kSkip,
        CaseOutcome::kSkip,  CaseOutcome::kSkip,  CaseOutcome::kSkip,
        CaseOutcome::kSkip,  CaseOutcome::kSkip,  CaseOutcome::kSkip,
        CaseOutcome::kSkip,  CaseOutcome::kSkip,  CaseOutcome::kSkip,
        CaseOutcome::kSkip,  CaseOutcome::kSkip,
    };
    for (size_t i = 0; i < baseline.adapters[1].cases.size(); ++i) {
        SX_REQUIRE(baseline.adapters[1].cases[i].outcome == warp_outcomes[i]);
    }
    // Issue #592: the six driver-miscompile shapes are recorded beside the
    // lifted cases; two of them are known findings on the RDNA 2 class.
    const char* shape_names[6] = {
        "driver_fma_contraction", "driver_signed_zero", "driver_nan_compare",
        "driver_i32_signed_div", "driver_i64_unsigned_div", "driver_i64_loop_carry",
    };
    for (const char* name : shape_names) {
        bool found = false;
        for (const CaseRecord& record : baseline.adapters[0].cases) {
            if (record.case_name == name) found = true;
        }
        SX_REQUIRE(found);
    }
    CheckClassFields();
    CheckKnownFindingSuppressed(baseline);
    CheckNewFindingFails(baseline);
    CheckFixedAndChangedReported(baseline);
    CheckOtherAdapterClassDoesNotMatch(baseline);
    CheckDocumentRoundTrip(baseline);
    std::cout << "[test_conformance_triage] baseline, triage known/new/fixed/changed and "
                 "adapter class matching: 6 checks passed\n";
    return 0;
}
