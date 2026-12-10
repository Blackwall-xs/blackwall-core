// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/dred_forensics.h"

#include <cstdio>
#include <cstdlib>
#include <sstream>

namespace blackwall::gpu {

namespace {

std::string Hex64(uint64_t value) {
    char text[32] = {};
    std::snprintf(text, sizeof(text), "0x%016llX", static_cast<unsigned long long>(value));
    return text;
}

// A value the table does not name is printed as its number, so an op a newer
// runtime adds is still visible instead of being folded into a known one.
std::string WithValue(const char* name, uint32_t value) {
    if (name != nullptr) return name;
    char text[32] = {};
    std::snprintf(text, sizeof(text), "unknown (%u)", value);
    return text;
}

}  // namespace

const char* DredBreadcrumbOpName(uint32_t op) {
    // The `D3D12_AUTO_BREADCRUMB_OP` values the Windows SDK declares, named the
    // way this project names a command elsewhere: lower case, words hyphenated.
    switch (op) {
        case 0: return "set-marker";
        case 1: return "begin-event";
        case 2: return "end-event";
        case 3: return "draw-instanced";
        case 4: return "draw-indexed-instanced";
        case 5: return "execute-indirect";
        case 6: return "dispatch";
        case 7: return "copy-buffer-region";
        case 8: return "copy-texture-region";
        case 9: return "copy-resource";
        case 10: return "copy-tiles";
        case 11: return "resolve-subresource";
        case 12: return "clear-render-target-view";
        case 13: return "clear-unordered-access-view";
        case 14: return "clear-depth-stencil-view";
        case 15: return "resource-barrier";
        case 16: return "execute-bundle";
        case 17: return "present";
        case 18: return "resolve-query-data";
        case 19: return "begin-submission";
        case 20: return "end-submission";
        case 21: return "decode-frame";
        case 22: return "process-frames";
        case 23: return "atomic-copy-buffer-uint";
        case 24: return "atomic-copy-buffer-uint64";
        case 25: return "resolve-subresource-region";
        case 26: return "write-buffer-immediate";
        case 27: return "decode-frame1";
        case 28: return "set-protected-resource-session";
        case 29: return "decode-frame2";
        case 30: return "process-frames1";
        case 31: return "build-raytracing-acceleration-structure";
        case 32: return "emit-raytracing-acceleration-structure-postbuild-info";
        case 33: return "copy-raytracing-acceleration-structure";
        case 34: return "dispatch-rays";
        case 35: return "initialize-metacommand";
        case 36: return "execute-metacommand";
        case 37: return "estimate-motion";
        case 38: return "resolve-motion-vector-heap";
        case 39: return "set-pipeline-state1";
        case 40: return "initialize-extension-command";
        case 41: return "execute-extension-command";
        case 42: return "dispatch-mesh";
        case 43: return "encode-frame";
        case 44: return "resolve-encoder-output-metadata";
        case 45: return "barrier";
        case 46: return "begin-command-list";
        case 47: return "dispatch-graph";
        case 48: return "set-program";
        case 52: return "process-frames2";
        default: return nullptr;
    }
}

const char* DredAllocationTypeName(uint32_t allocation_type) {
    // `D3D12_DRED_ALLOCATION_TYPE`. The gaps in the numbering are values the SDK
    // does not declare either, so they answer unknown rather than being filled.
    switch (allocation_type) {
        case 19: return "command-queue";
        case 20: return "command-allocator";
        case 21: return "pipeline-state";
        case 22: return "command-list";
        case 23: return "fence";
        case 24: return "descriptor-heap";
        case 25: return "heap";
        case 27: return "query-heap";
        case 28: return "command-signature";
        case 29: return "pipeline-library";
        case 30: return "video-decoder";
        case 32: return "video-processor";
        case 34: return "resource";
        case 35: return "pass";
        case 36: return "cryptosession";
        case 37: return "cryptosession-policy";
        case 38: return "protected-resource-session";
        case 39: return "video-decoder-heap";
        case 40: return "command-pool";
        case 41: return "command-recorder";
        case 42: return "state-object";
        case 43: return "metacommand";
        case 44: return "scheduling-group";
        case 45: return "video-motion-estimator";
        case 46: return "video-motion-vector-heap";
        case 47: return "video-extension-command";
        case 48: return "video-encoder";
        case 49: return "video-encoder-heap";
        default: return nullptr;
    }
}

const char* DredDeviceStateName(uint32_t device_state) {
    switch (device_state) {
        case 0: return "unknown";
        case 3: return "hung";
        case 6: return "fault";
        case 7: return "page-fault";
        default: return nullptr;
    }
}

bool DredEnabledFromEnvironment(const char* value) {
    return value != nullptr && value[0] == '1';
}

bool DredEnabled() {
    static const bool enabled = DredEnabledFromEnvironment(std::getenv("BLACKWALL_DRED"));
    return enabled;
}

bool DredForensics::Empty() const {
    return breadcrumbs.empty() && page_fault_va == 0 && device_state == 0 &&
           existing_allocations.empty() && recently_freed_allocations.empty();
}

int32_t DredForensics::LastCompletedCommand() const {
    int32_t last = -1;
    for (const DredBreadcrumbNode& node : breadcrumbs) {
        if (node.last_completed > last) last = node.last_completed;
    }
    return last;
}

const DredBreadcrumbNode* DredForensics::StalledNode() const {
    for (const DredBreadcrumbNode& node : breadcrumbs) {
        if (node.last_completed < 0) continue;
        if (static_cast<size_t>(node.last_completed) < node.command_history.size()) {
            return &node;
        }
    }
    return nullptr;
}

std::string FormatDredForensics(const DredForensics& forensics) {
    std::ostringstream out;
    out << "DRED forensics\n";
    out << "  settings object: " << (forensics.settings ? "present" : "not available");
    if (forensics.settings) {
        out << " (Settings1 " << (forensics.settings1 ? "present" : "absent") << ", breadcrumb "
            << "context " << (forensics.breadcrumb_context ? "on" : "off") << ")";
    } else {
        out << " (page-fault allocation lists "
            << (forensics.page_fault_allocations ? "on" : "off") << ")";
    }
    out << "\n";
    if (forensics.Empty()) {
        out << "  nothing was captured\n";
        std::string text = out.str();
        while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
        return text;
    }
    out << "  device state: " << WithValue(DredDeviceStateName(forensics.device_state),
                                           forensics.device_state)
        << "\n";
    const int32_t last_completed = forensics.LastCompletedCommand();
    if (last_completed >= 0) {
        out << "  last completed command: " << last_completed << "\n";
    } else {
        out << "  last completed command: not reported\n";
    }
    out << "  auto-breadcrumb nodes: " << forensics.breadcrumbs.size() << "\n";
    for (size_t n = 0; n < forensics.breadcrumbs.size(); ++n) {
        const DredBreadcrumbNode& node = forensics.breadcrumbs[n];
        out << "    node " << n << " list \"" << node.command_list_name << "\" queue \""
            << node.command_queue_name << "\": " << node.command_history.size()
            << " command(s), ";
        if (node.last_completed < 0) {
            out << "no completion reported\n";
        } else {
            out << "last completed " << node.last_completed << "\n";
        }
        for (size_t i = 0; i < node.command_history.size(); ++i) {
            const uint32_t op = node.command_history[i];
            out << "      [" << i << "] " << WithValue(DredBreadcrumbOpName(op), op);
            if (node.last_completed >= 0 && static_cast<int32_t>(i) == node.last_completed) {
                out << "  <- last completed";
            }
            if (i < node.contexts.size() && !node.contexts[i].empty()) {
                out << "  (" << node.contexts[i] << ")";
            }
            out << "\n";
        }
    }
    if (forensics.page_fault_va != 0) {
        out << "  page fault: virtual address " << Hex64(forensics.page_fault_va) << "\n";
    } else {
        out << "  page fault: none reported\n";
    }
    const auto print_allocations = [&out](const char* label,
                                          const std::vector<DredAllocation>& allocations) {
        out << "    " << label << " (" << allocations.size() << "):\n";
        for (const DredAllocation& allocation : allocations) {
            out << "      \"" << allocation.object_name << "\" "
                << WithValue(DredAllocationTypeName(allocation.allocation_type),
                             allocation.allocation_type)
                << "\n";
        }
    };
    if (forensics.page_fault_allocations) {
        print_allocations("live allocations", forensics.existing_allocations);
        print_allocations("recently freed allocations", forensics.recently_freed_allocations);
    } else {
        out << "  page-fault allocations: not reported\n";
    }
    std::string text = out.str();
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
    return text;
}

}  // namespace blackwall::gpu
