// F71 - the retained pipeline descriptor store behind
// CreateDerivedGraphicsPipelineStateX. No device is created: retention,
// deduplication and the derived-state plan are decisions over bytes.
#include "blackwall/gpu/d3d12x_pso_store.h"
#include "sx_check.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

using namespace blackwall::gpu::d3d12x;

namespace {

struct Blob {
    std::vector<std::uint8_t> bytes;
};

Blob MakeBlob(std::uint8_t seed, size_t bytes) {
    Blob blob;
    blob.bytes.resize(bytes);
    for (size_t i = 0; i < bytes; ++i) {
        blob.bytes[i] = static_cast<std::uint8_t>(seed + i);
    }
    return blob;
}

// A 64-byte description whose bytes depend on `seed`, standing in for the
// description structure the shim clones.
std::vector<std::uint8_t> MakeDescriptor(std::uint8_t seed) {
    std::vector<std::uint8_t> desc(64);
    for (size_t i = 0; i < desc.size(); ++i) {
        desc[i] = static_cast<std::uint8_t>(seed + i * 3);
    }
    return desc;
}

void TestRetainAndDeduplicate() {
    GraphicsPsoStore store;
    const std::vector<std::uint8_t> desc = MakeDescriptor(1);
    const Blob vs = MakeBlob(0x10, 32);
    const Blob ps = MakeBlob(0x20, 24);

    std::uint32_t id = 0;
    SX_REQUIRE(store.Retain(desc.data(), desc.size(),
                            {{vs.bytes.data(), vs.bytes.size()},
                             {ps.bytes.data(), ps.bytes.size()}},
                            &id)
                   .ok());
    SX_REQUIRE(id != 0);
    SX_REQUIRE(store.DescriptorCount() == 1);
    SX_REQUIRE(store.ShaderBlobCount() == 2);
    SX_REQUIRE(store.ShaderBlobBytes() == vs.bytes.size() + ps.bytes.size());

    // The same description over the same blobs retains once and answers with
    // the same id: a title that rebuilds the same state does not grow the
    // store.
    std::uint32_t again = 0;
    SX_REQUIRE(store.Retain(desc.data(), desc.size(),
                            {{vs.bytes.data(), vs.bytes.size()},
                             {ps.bytes.data(), ps.bytes.size()}},
                            &again)
                   .ok());
    SX_REQUIRE(again == id);
    SX_REQUIRE(store.DescriptorCount() == 1);

    // The clone is found by id and the bytes are what went in.
    const RetainedGraphicsPso* kept = store.Find(id);
    SX_REQUIRE(kept != nullptr);
    SX_REQUIRE(kept->id == id);
    SX_REQUIRE(kept->descriptor.size() == desc.size());
    SX_REQUIRE(std::memcmp(kept->descriptor.data(), desc.data(), desc.size()) == 0);
    SX_REQUIRE(kept->shader_blob_ids[0] != 0);
    SX_REQUIRE(kept->shader_blob_ids[1] != 0);
    SX_REQUIRE(kept->shader_blob_ids[2] == 0);  // no geometry stage

    std::vector<std::uint8_t> blob;
    SX_REQUIRE(store.ShaderBlob(kept->shader_blob_ids[0], blob).ok());
    SX_REQUIRE(blob == vs.bytes);
    SX_REQUIRE(store.ShaderBlob(kept->shader_blob_ids[1], blob).ok());
    SX_REQUIRE(blob == ps.bytes);
    SX_REQUIRE(!store.ShaderBlob(0, blob).ok());
    SX_REQUIRE(!store.ShaderBlob(9999, blob).ok());
    SX_REQUIRE(store.Find(0) == nullptr);
    SX_REQUIRE(store.Find(9999) == nullptr);
}

void TestShaderBlobDeduplication() {
    GraphicsPsoStore store;
    const Blob shared = MakeBlob(0x40, 64);
    const Blob other = MakeBlob(0x50, 64);

    std::uint32_t first = 0;
    SX_REQUIRE(store
                   .Retain(MakeDescriptor(1).data(), 64,
                           {{shared.bytes.data(), shared.bytes.size()}}, &first)
                   .ok());
    std::uint32_t second = 0;
    SX_REQUIRE(store
                   .Retain(MakeDescriptor(2).data(), 64,
                           {{shared.bytes.data(), shared.bytes.size()}}, &second)
                   .ok());
    std::uint32_t third = 0;
    SX_REQUIRE(store
                   .Retain(MakeDescriptor(3).data(), 64,
                           {{other.bytes.data(), other.bytes.size()}}, &third)
                   .ok());
    // One hundred states over one vertex program store its bytes once.
    SX_REQUIRE(store.DescriptorCount() == 3);
    SX_REQUIRE(store.ShaderBlobCount() == 2);

    const RetainedGraphicsPso* a = store.Find(first);
    const RetainedGraphicsPso* b = store.Find(second);
    SX_REQUIRE(a != nullptr && b != nullptr);
    SX_REQUIRE(a->shader_blob_ids[0] == b->shader_blob_ids[0]);

    // Different bytes never share a blob id, whatever the hash does: the
    // deduplication compares the bytes before it shares.
    const RetainedGraphicsPso* c = store.Find(third);
    SX_REQUIRE(c != nullptr);
    SX_REQUIRE(c->shader_blob_ids[0] != a->shader_blob_ids[0]);
}

void TestRetentionRefusals() {
    GraphicsPsoStore store;
    std::uint32_t id = 7;
    SX_REQUIRE(!store.Retain(nullptr, 0, {}, &id).ok());
    SX_REQUIRE(id == 0);
    SX_REQUIRE(store.DescriptorCount() == 0);

    const std::vector<std::uint8_t> desc = MakeDescriptor(9);
    SX_REQUIRE(!store
                    .Retain(desc.data(), desc.size(),
                            {{desc.data(), desc.size()}, {desc.data(), desc.size()},
                             {desc.data(), desc.size()}, {desc.data(), desc.size()},
                             {desc.data(), desc.size()}, {desc.data(), desc.size()}},
                            &id)
                    .ok());
    SX_REQUIRE(store.DescriptorCount() == 0);
}

void TestDerivedPsoPlan() {
    // No base, no derived state.
    DerivedPsoRequest request;
    DerivedPsoPlan plan = PlanDerivedGraphicsPipelineStateX(request);
    SX_REQUIRE(plan.action == DerivedPsoAction::Refuse);
    SX_REQUIRE(!plan.diagnostic.empty());

    // Nothing but a hint the host has no field for: the base is handed back.
    request.has_base = true;
    request.base_retained_id = 4;
    plan = PlanDerivedGraphicsPipelineStateX(request);
    SX_REQUIRE(plan.action == DerivedPsoAction::ReuseBase);
    SX_REQUIRE(plan.depth_acceleration_ignored == false);

    request.requests_depth_acceleration = true;
    plan = PlanDerivedGraphicsPipelineStateX(request);
    SX_REQUIRE(plan.action == DerivedPsoAction::ReuseBase);
    SX_REQUIRE(plan.depth_acceleration_ignored);

    // Overrides with a retained base rebuild from the retained clone.
    request.overridden_states = 1;
    request.requests_depth_acceleration = false;
    plan = PlanDerivedGraphicsPipelineStateX(request);
    SX_REQUIRE(plan.action == DerivedPsoAction::RebuildFromBase);

    // Overrides without a retained base are refused: there is nothing to
    // rebuild from, and that is said rather than guessed at.
    request.base_retained_id = 0;
    plan = PlanDerivedGraphicsPipelineStateX(request);
    SX_REQUIRE(plan.action == DerivedPsoAction::Refuse);
    SX_REQUIRE(plan.diagnostic.find("retained") != std::string::npos);

    SX_REQUIRE(std::string(DerivedPsoActionName(DerivedPsoAction::ReuseBase)) == "ReuseBase");
    SX_REQUIRE(std::string(DerivedPsoActionName(DerivedPsoAction::RebuildFromBase)) ==
               "RebuildFromBase");
    SX_REQUIRE(std::string(DerivedPsoActionName(DerivedPsoAction::Refuse)) == "Refuse");
}

void TestClear() {
    GraphicsPsoStore store;
    std::uint32_t id = 0;
    SX_REQUIRE(store.Retain(MakeDescriptor(2).data(), 64, {}, &id).ok());
    SX_REQUIRE(store.DescriptorCount() == 1);
    store.Clear();
    SX_REQUIRE(store.DescriptorCount() == 0);
    SX_REQUIRE(store.ShaderBlobCount() == 0);
    SX_REQUIRE(store.Find(id) == nullptr);
}

}  // namespace

int main() {
    TestRetainAndDeduplicate();
    TestShaderBlobDeduplication();
    TestRetentionRefusals();
    TestDerivedPsoPlan();
    TestClear();
    std::printf("test_d3d12x_pso_store: all checks passed\n");
    return 0;
}
