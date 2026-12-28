// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Descriptor coverage of the root signature a pipeline-cache record's state is
// built under (issue #342): whether the signature binds what the record's
// lifted modules declare, and the coverage signature that repairs it when it
// does not.  See the .cpp for the shape and the trade-off the repair carries.
#ifndef BLACKWALL_GPU_PSO_SIGNATURE_COVERAGE_H_
#define BLACKWALL_GPU_PSO_SIGNATURE_COVERAGE_H_

#include <cstddef>
#include <cstdint>
#include <vector>

#include "blackwall/gpu/rdna2_native.h"

namespace blackwall {
namespace gpu {

// The descriptor class a declared span or a signature bind names, in the D3D12
// range-type order the check and the repair both speak.
enum class DescriptorClass : uint32_t {
    kSrv = 0,
    kUav = 1,
    kCbv = 2,
    kSampler = 3,
};

// One descriptor span a lifted module declares: the D3D12 range type, the
// register space, the first register, how many descriptors the span covers,
// and the D3D12 shader visibility the declaring stage names.
struct DeclaredDescriptorSpan {
    uint32_t range_type = 0;
    uint32_t space = 0;
    uint32_t base = 0;
    uint32_t count = 1;
    uint32_t stage_visibility = 0;  // a D3D12_SHADER_VISIBILITY
};

// The declared spans a stage's used-resource rows resolve to, grouped the way
// the lift groups them (`CollectBindings`): one span per (root slot, class),
// covering the registers the rows span, in the first row's space, visible to
// `stage_visibility` (a D3D12_SHADER_VISIBILITY).
void DeclaredSpansFromUsedRows(const rdna2::UsedResourceEntry* rows, size_t count,
                               uint32_t stage_visibility,
                               std::vector<DeclaredDescriptorSpan>& out);

// True when `blob`'s own binds answer every span: each span fully covered by
// one range of its class and space that is visible to the declaring stage, or
// - for a one-register sampler span - by a static sampler at the register.
// False when the blob does not deserialize or any span is left out.
bool RootSignatureCoversSpans(const uint8_t* blob, size_t bytes,
                              const DeclaredDescriptorSpan* spans, size_t span_count);

// The coverage signature of `blob`: the blob's own parameters and static
// samplers, with every descriptor table's ranges replaced by one range per
// (class, space) the blob names there - each covering the whole register span
// the console's bindless model resolves, keeping clear of the registers root
// constants and root descriptors occupy - plus the space-0 register classes
// the console model implies beside the blob's own spaces, and stand-in static
// samplers for the sampler registers the blob's own do not occupy, within the
// host's cap.  False when the blob does not deserialize or the rebuild does
// not serialize; `out_blob` is only filled on success.
bool BuildRootSignatureCoverage(const uint8_t* blob, size_t bytes,
                                std::vector<uint8_t>& out_blob);

// Issue #1199 test harness probe (NOT retail ABI): when armed, the next guarded
// coverage serializer body raises the access-violation class the PSO SEH guard
// contains instead of calling the host serializer. One-shot, and a normal run
// never arms it.
void BwPsoSignatureCoverageArmSerializeFault(int32_t armed);

}  // namespace gpu
}  // namespace blackwall

#endif  // BLACKWALL_GPU_PSO_SIGNATURE_COVERAGE_H_
