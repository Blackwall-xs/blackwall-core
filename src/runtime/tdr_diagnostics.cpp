// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/tdr_diagnostics.h"

#include <cstdio>
#include <sstream>

namespace blackwall::runtime {

namespace {

// The four removal reasons the host reports, and the healthy case. A reason that
// is none of them is still printed as its raw value, so nothing is mistaken for a
// known one.
struct RemovalReasonName {
    int32_t hresult;
    const char* name;
};

constexpr int32_t kHResultOk = 0;
constexpr int32_t kDxgiDeviceRemoved = static_cast<int32_t>(0x887A0005u);
constexpr int32_t kDxgiDeviceHung = static_cast<int32_t>(0x887A0006u);
constexpr int32_t kDxgiDeviceReset = static_cast<int32_t>(0x887A0007u);
constexpr int32_t kDxgiDriverInternalError = static_cast<int32_t>(0x887A0020u);

constexpr RemovalReasonName kRemovalReasons[] = {
    {kHResultOk, "not removed (S_OK)"},
    {kDxgiDeviceRemoved, "DXGI_ERROR_DEVICE_REMOVED"},
    {kDxgiDeviceHung, "DXGI_ERROR_DEVICE_HUNG"},
    {kDxgiDeviceReset, "DXGI_ERROR_DEVICE_RESET"},
    {kDxgiDriverInternalError, "DXGI_ERROR_DRIVER_INTERNAL_ERROR"},
};

const char* const kCommandKindNames[] = {
    "set-pipeline-state", "set-graphics-root-signature", "set-compute-root-signature",
    "draw-instanced",     "draw-indexed-instanced",       "dispatch",
    "execute-indirect",   "submit",                       "create-command-allocator-refused",
};

std::string Hex32(uint32_t value) {
    char text[16] = {};
    std::snprintf(text, sizeof(text), "0x%08X", value);
    return text;
}

std::string Hex64(uint64_t value) {
    char text[32] = {};
    std::snprintf(text, sizeof(text), "0x%016llX", static_cast<unsigned long long>(value));
    return text;
}

}  // namespace

const char* CommandKindName(uint32_t kind) {
    if (kind < sizeof(kCommandKindNames) / sizeof(kCommandKindNames[0])) {
        return kCommandKindNames[kind];
    }
    return "unknown";
}

const char* DeviceRemovalReasonName(int32_t hresult) {
    for (const RemovalReasonName& entry : kRemovalReasons) {
        if (entry.hresult == hresult) return entry.name;
    }
    return "unrecognised removal reason";
}

std::string FormatTdrSnapshot(const D3D12XBOX_TDR_DIAGNOSTICS& diagnostics,
                              const D3D12XBOX_COMMAND_BREADCRUMB* breadcrumbs,
                              uint32_t breadcrumb_count, const gpu::DredForensics* forensics) {
    std::ostringstream out;
    out << "Blackwall TDR diagnostics\n";
    out << "  device removed: " << (diagnostics.DeviceRemoved ? "yes" : "no") << "\n";
    out << "  DRED supported: " << (diagnostics.DredSupported ? "yes" : "no");
    if (diagnostics.DredSupported) {
        out << " (auto-breadcrumbs "
            << (diagnostics.DredAutoBreadcrumbsEnabled ? "on" : "off") << ", page-fault reporting "
            << (diagnostics.DredPageFaultReportingEnabled ? "on" : "off") << ")";
    }
    out << "\n";
    if (diagnostics.DredSupported) {
        out << "  DRED auto-breadcrumb nodes: " << diagnostics.DredAutoBreadcrumbNodes << "\n";
        if (diagnostics.DredGpuCompletedCommands >= 0) {
            out << "  DRED last completed command: " << diagnostics.DredGpuCompletedCommands << "\n";
        } else {
            out << "  DRED last completed command: not reported\n";
        }
        if (diagnostics.DredPageFaultAddress != 0) {
            out << "  DRED page fault address: " << Hex64(diagnostics.DredPageFaultAddress) << "\n";
        }
    }
    out << "  submissions: " << diagnostics.Submissions
        << " (last at sequence " << diagnostics.LastSubmitSequence << ")\n";
    out << "  breadcrumbs recorded: " << diagnostics.BreadcrumbsRecorded << ", held in the ring: "
        << diagnostics.BreadcrumbRingCount << "\n";
    if (diagnostics.LastCommandKind == D3D12XBOX_COMMAND_KIND_CREATE_COMMAND_ALLOCATOR_REFUSED) {
        // Issue #846: a refused allocator creation recorded in the ring carries
        // the host failure code in its reserved word.
        out << "  last command: " << CommandKindName(diagnostics.LastCommandKind)
            << " at sequence " << diagnostics.LastCommandSequence << ", code "
            << Hex32(diagnostics.LastCommandReserved) << "\n";
    } else {
        out << "  last command: " << CommandKindName(diagnostics.LastCommandKind) << " at sequence "
            << diagnostics.LastCommandSequence << ", list " << diagnostics.LastCommandListId
            << ", pso " << Hex64(diagnostics.LastPipelineStateHandle) << ", root signature "
            << Hex64(diagnostics.LastRootSignatureHandle) << "\n";
    }
    const uint32_t count =
        breadcrumbs == nullptr
            ? 0u
            : (breadcrumb_count < diagnostics.BreadcrumbRingCount
                   ? breadcrumb_count
                   : static_cast<uint32_t>(diagnostics.BreadcrumbRingCount));
    out << "  ring (" << count << " of " << diagnostics.BreadcrumbRingCount << ", oldest first):\n";
    for (uint32_t i = 0; i < count; ++i) {
        const D3D12XBOX_COMMAND_BREADCRUMB& crumb = breadcrumbs[i];
        if (crumb.Kind == D3D12XBOX_COMMAND_KIND_CREATE_COMMAND_ALLOCATOR_REFUSED) {
            // Issue #846: the command-allocator refusal's list type is the
            // argument word and the host failure code is the reserved word.
            out << "    [" << i << "] sequence " << crumb.Sequence << " "
                << CommandKindName(crumb.Kind) << " list type " << crumb.ArgumentCount
                << " code " << Hex32(crumb.Reserved) << "\n";
            continue;
        }
        out << "    [" << i << "] sequence " << crumb.Sequence << " "
            << CommandKindName(crumb.Kind) << " list " << crumb.CommandListId << " pso "
            << Hex64(crumb.PipelineStateHandle) << " rootsig "
            << Hex64(crumb.RootSignatureHandle) << " count " << crumb.ArgumentCount << "\n";
    }
    if (count == 0) out << "    (empty)\n";
    // Stage F49: the deep capture, when there is one, is the evidence the software
    // ring cannot carry - the runtime's own view of which command the GPU stopped
    // on and which allocations were live at the fault.
    if (forensics != nullptr && !forensics->Empty()) {
        out << "\n" << gpu::FormatDredForensics(*forensics) << "\n";
    }
    // Issue #837: the removal reason is the block's last line, so a reader that
    // keeps the tail of the formatted snapshot keeps the reason with it.
    out << "  removal reason: " << DeviceRemovalReasonName(diagnostics.DeviceRemovedReason)
        << " (" << Hex32(static_cast<uint32_t>(diagnostics.DeviceRemovedReason)) << ")\n";
    std::string text = out.str();
    // One trailing newline is stripped so the caller decides where the block ends.
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
    return text;
}

}  // namespace blackwall::runtime
