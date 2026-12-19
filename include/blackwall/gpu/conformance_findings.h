// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #857: the checked-in conformance findings baseline and triage for the
// RDNA2 GPU conformance runner (tests/test_rdna2_gpu_conformance.cpp).
//
// The runner records one outcome per (adapter class, case) and emits the
// record as one machine-readable `blackwall.conformance-findings/1` line
// beside its human log. A checked-in baseline is the same document shape
// recorded from a known adapter class, so one reader parses both and triage
// compares them. An adapter class is the triple (vendor, device family class,
// driver version class), and nothing title-specific lives in the document.
//
//   known   - recorded finding the baseline already records as a finding;
//   new     - recorded finding the baseline does not record for this class;
//   fixed   - baseline finding the run now records as a pass;
//   changed - any other outcome difference (pass/skip, finding/skip/fail).
//
// A recorded finding on an adapter class the baseline does not carry is new:
// another adapter class never matches. Triage fails on a new finding unless
// the caller allows it.

#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include "blackwall/gpu/adapter_vendor.h"
#include "blackwall/gpu/amd_gpu_classifier.h"
#include "blackwall/runtime/diag_mcp.h"

namespace blackwall::gpu::conformance {

inline constexpr char kFindingsSchema[] = "blackwall.conformance-findings/1";

enum class CaseOutcome : uint8_t { kPass, kSkip, kFinding, kFail };

inline const char* OutcomeName(CaseOutcome outcome) noexcept {
    switch (outcome) {
        case CaseOutcome::kPass: return "pass";
        case CaseOutcome::kSkip: return "skip";
        case CaseOutcome::kFinding: return "finding";
        case CaseOutcome::kFail: return "fail";
    }
    return "fail";
}

inline bool ParseOutcome(const std::string& text, CaseOutcome* out) {
    if (text == "pass") {
        *out = CaseOutcome::kPass;
    } else if (text == "skip") {
        *out = CaseOutcome::kSkip;
    } else if (text == "finding") {
        *out = CaseOutcome::kFinding;
    } else if (text == "fail") {
        *out = CaseOutcome::kFail;
    } else {
        return false;
    }
    return true;
}

// The PCI vendor ID as lowercase `0x%04x`, so a class key reads the same on
// every host.
inline std::string VendorIdText(uint32_t vendor_id) {
    char buffer[16] = {};
    std::snprintf(buffer, sizeof(buffer), "0x%04x",
                  static_cast<unsigned>(vendor_id & 0xFFFFu));
    return std::string(buffer);
}

// The driver version class is the two most significant 16-bit fields of the
// DXGI UMD version, the vendor's driver branch (`major.minor`, e.g. `32.0`),
// so hotfix builds in one branch share a class. An adapter that answered no
// version is `n/a`.
inline std::string DriverVersionClass(uint64_t driver_version) {
    if (driver_version == 0u) return "n/a";
    const uint32_t major = static_cast<uint32_t>((driver_version >> 48) & 0xFFFFu);
    const uint32_t minor = static_cast<uint32_t>((driver_version >> 32) & 0xFFFFu);
    return std::to_string(major) + "." + std::to_string(minor);
}

// The device family class: WARP is `warp`, an AMD or Intel board takes the
// generation name its PCI windows classify as, and every other vendor keeps
// its vendor class name.
inline std::string DeviceFamilyClass(bool warp, uint32_t vendor_id, uint32_t device_id) {
    if (warp) return "warp";
    const AmdAdapterIdentity amd = ClassifyAmdAdapter(vendor_id, device_id);
    if (amd.generation != AmdGpuGeneration::kNotAmd) return AmdGpuGenerationName(amd.generation);
    const IntelAdapterIdentity intel = ClassifyIntelAdapter(vendor_id, device_id);
    if (intel.generation != IntelGpuGeneration::kNotIntel) {
        return IntelGpuGenerationName(intel.generation);
    }
    return AdapterVendorClassName(VendorClassFromId(vendor_id));
}

struct CaseRecord {
    std::string case_name;
    CaseOutcome outcome = CaseOutcome::kFail;
};

struct AdapterRecord {
    std::string vendor;
    std::string device_family_class;
    std::string driver_version_class;
    std::vector<CaseRecord> cases;
};

struct FindingsSummary {
    std::vector<AdapterRecord> adapters;
};

// One compact JSON line, members in declared order: `schema` first, then
// `adapters`, each adapter `vendor`, `device_family_class`,
// `driver_version_class`, `cases`, and each case `case`, `outcome`.
inline std::string FindingsSummaryJson(const FindingsSummary& summary) {
    using blackwall::diag::Json;
    Json root = Json::MakeObject();
    root.Set("schema", Json::MakeString(kFindingsSchema));
    Json adapters = Json::MakeArray();
    for (const AdapterRecord& adapter : summary.adapters) {
        Json entry = Json::MakeObject();
        entry.Set("vendor", Json::MakeString(adapter.vendor));
        entry.Set("device_family_class", Json::MakeString(adapter.device_family_class));
        entry.Set("driver_version_class", Json::MakeString(adapter.driver_version_class));
        Json cases = Json::MakeArray();
        for (const CaseRecord& record : adapter.cases) {
            Json item = Json::MakeObject();
            item.Set("case", Json::MakeString(record.case_name));
            item.Set("outcome", Json::MakeString(OutcomeName(record.outcome)));
            cases.Push(std::move(item));
        }
        entry.Set("cases", std::move(cases));
        adapters.Push(std::move(entry));
    }
    root.Set("adapters", std::move(adapters));
    return root.Dump();
}

namespace detail {

inline bool RequireMemberString(const blackwall::diag::Json& object, const char* key,
                                std::string* out, std::string* error) {
    const blackwall::diag::Json* member = object.Find(key);
    if (member == nullptr || member->type != blackwall::diag::Json::Type::kString) {
        *error = std::string("member '") + key + "' must be a string";
        return false;
    }
    *out = member->text;
    return true;
}

}  // namespace detail

// Parses one `blackwall.conformance-findings/1` document. Refuses a missing or
// unknown schema tag, a wrong member type and an unknown outcome; answers the
// reason in `error` if one is passed.
inline bool ParseFindingsSummary(const std::string& text, FindingsSummary* out,
                                 std::string* error) {
    using blackwall::diag::Json;
    std::string reason;
    Json root;
    if (!Json::Parse(text, &root, &reason)) {
        if (error != nullptr) *error = reason;
        return false;
    }
    if (root.type != Json::Type::kObject) {
        if (error != nullptr) *error = "document is not an object";
        return false;
    }
    std::string schema;
    if (!detail::RequireMemberString(root, "schema", &schema, &reason)) {
        if (error != nullptr) *error = reason;
        return false;
    }
    if (schema != kFindingsSchema) {
        if (error != nullptr) {
            *error = "schema tag '" + schema + "' is not '" + kFindingsSchema + "'";
        }
        return false;
    }
    const Json* adapters = root.Find("adapters");
    if (adapters == nullptr || adapters->type != Json::Type::kArray) {
        if (error != nullptr) *error = "member 'adapters' must be an array";
        return false;
    }
    FindingsSummary parsed;
    for (const Json& entry : adapters->array) {
        if (entry.type != Json::Type::kObject) {
            if (error != nullptr) *error = "adapter entry is not an object";
            return false;
        }
        AdapterRecord adapter;
        if (!detail::RequireMemberString(entry, "vendor", &adapter.vendor, &reason) ||
            !detail::RequireMemberString(entry, "device_family_class",
                                         &adapter.device_family_class, &reason) ||
            !detail::RequireMemberString(entry, "driver_version_class",
                                         &adapter.driver_version_class, &reason)) {
            if (error != nullptr) *error = reason;
            return false;
        }
        const Json* cases = entry.Find("cases");
        if (cases == nullptr || cases->type != Json::Type::kArray) {
            if (error != nullptr) *error = "member 'cases' must be an array";
            return false;
        }
        for (const Json& item : cases->array) {
            if (item.type != Json::Type::kObject) {
                if (error != nullptr) *error = "case entry is not an object";
                return false;
            }
            CaseRecord record;
            std::string outcome_text;
            if (!detail::RequireMemberString(item, "case", &record.case_name, &reason) ||
                !detail::RequireMemberString(item, "outcome", &outcome_text, &reason)) {
                if (error != nullptr) *error = reason;
                return false;
            }
            if (!ParseOutcome(outcome_text, &record.outcome)) {
                if (error != nullptr) *error = "unknown outcome '" + outcome_text + "'";
                return false;
            }
            adapter.cases.push_back(std::move(record));
        }
        parsed.adapters.push_back(std::move(adapter));
    }
    if (out != nullptr) *out = std::move(parsed);
    return true;
}

enum class TriageKind : uint8_t { kKnown, kNew, kFixed, kChanged };

inline const char* TriageKindName(TriageKind kind) noexcept {
    switch (kind) {
        case TriageKind::kKnown: return "known";
        case TriageKind::kNew: return "new";
        case TriageKind::kFixed: return "fixed";
        case TriageKind::kChanged: return "changed";
    }
    return "changed";
}

struct TriageEntry {
    std::string vendor;
    std::string device_family_class;
    std::string driver_version_class;
    std::string case_name;
    CaseOutcome recorded = CaseOutcome::kFail;
    CaseOutcome baseline = CaseOutcome::kFail;
    TriageKind kind = TriageKind::kNew;
};

struct TriageReport {
    std::vector<TriageEntry> entries;
    uint32_t known = 0;
    uint32_t new_findings = 0;
    uint32_t fixed = 0;
    uint32_t changed = 0;
};

namespace detail {

inline const AdapterRecord* FindAdapter(const FindingsSummary& summary,
                                        const AdapterRecord& key) {
    for (const AdapterRecord& adapter : summary.adapters) {
        if (adapter.vendor == key.vendor &&
            adapter.device_family_class == key.device_family_class &&
            adapter.driver_version_class == key.driver_version_class) {
            return &adapter;
        }
    }
    return nullptr;
}

inline const CaseRecord* FindCase(const AdapterRecord& adapter, const std::string& name) {
    for (const CaseRecord& record : adapter.cases) {
        if (record.case_name == name) return &record;
    }
    return nullptr;
}

}  // namespace detail

// Compares a recorded run against the checked-in baseline. Only an adapter
// class present in both documents yields known, fixed and changed entries; a
// finding on any other class is new.
inline TriageReport Triage(const FindingsSummary& baseline, const FindingsSummary& recorded) {
    TriageReport report;
    for (const AdapterRecord& adapter : recorded.adapters) {
        const AdapterRecord* base_adapter = detail::FindAdapter(baseline, adapter);
        for (const CaseRecord& record : adapter.cases) {
            const CaseRecord* base_case =
                base_adapter == nullptr ? nullptr
                                        : detail::FindCase(*base_adapter, record.case_name);
            const bool base_finding =
                base_case != nullptr && base_case->outcome == CaseOutcome::kFinding;
            const bool recorded_finding = record.outcome == CaseOutcome::kFinding;
            TriageKind kind = TriageKind::kChanged;
            if (recorded_finding && base_finding) {
                kind = TriageKind::kKnown;
            } else if (recorded_finding) {
                kind = TriageKind::kNew;
            } else if (base_finding && record.outcome == CaseOutcome::kPass) {
                kind = TriageKind::kFixed;
            } else if (base_case != nullptr && base_case->outcome != record.outcome) {
                kind = TriageKind::kChanged;
            } else {
                continue;
            }
            TriageEntry entry;
            entry.vendor = adapter.vendor;
            entry.device_family_class = adapter.device_family_class;
            entry.driver_version_class = adapter.driver_version_class;
            entry.case_name = record.case_name;
            entry.recorded = record.outcome;
            entry.baseline = base_case != nullptr ? base_case->outcome : CaseOutcome::kFail;
            entry.kind = kind;
            switch (kind) {
                case TriageKind::kKnown: ++report.known; break;
                case TriageKind::kNew: ++report.new_findings; break;
                case TriageKind::kFixed: ++report.fixed; break;
                case TriageKind::kChanged: ++report.changed; break;
            }
            report.entries.push_back(std::move(entry));
        }
    }
    return report;
}

// Triage fails the run on a new finding unless the caller allows new findings.
inline bool TriageFails(const TriageReport& report, bool allow_new) noexcept {
    return report.new_findings != 0u && !allow_new;
}

inline std::string TriageLine(const TriageEntry& entry) {
    std::string line = "[blackwall-conformance-triage] kind=";
    line += TriageKindName(entry.kind);
    line += " vendor=" + entry.vendor;
    line += " device_family_class=\"" + entry.device_family_class + "\"";
    line += " driver_version_class=" + entry.driver_version_class;
    line += " case=" + entry.case_name;
    line += " outcome=" + std::string(OutcomeName(entry.recorded));
    line += " baseline=" + std::string(OutcomeName(entry.baseline));
    return line;
}

inline std::string TriageSummaryLine(const TriageReport& report) {
    return "[blackwall-conformance-triage-summary] known=" + std::to_string(report.known) +
           " new=" + std::to_string(report.new_findings) +
           " fixed=" + std::to_string(report.fixed) +
           " changed=" + std::to_string(report.changed);
}

}  // namespace blackwall::gpu::conformance
