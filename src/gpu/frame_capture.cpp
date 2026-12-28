// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/frame_capture.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>

namespace blackwall::gpu::capture {
namespace {

// --- The names the capture file spells ---------------------------------------

struct CallKindNameEntry {
    CallKind kind;
    const char* name;
};

constexpr CallKindNameEntry kCallKindNames[] = {
    {CallKind::kSetPipelineState, "SetPipelineState"},
    {CallKind::kSetGraphicsRootDescriptorTable, "SetGraphicsRootDescriptorTable"},
    {CallKind::kSetGraphicsRoot32BitConstants, "SetGraphicsRoot32BitConstants"},
    {CallKind::kResourceBarrier, "ResourceBarrier"},
    {CallKind::kDrawIndexedInstanced, "DrawIndexedInstanced"},
    {CallKind::kDispatch, "Dispatch"},
    {CallKind::kExecuteIndirect, "ExecuteIndirect"},
    {CallKind::kDispatchMesh, "DispatchMesh"},
    {CallKind::kCopyBufferRegion, "CopyBufferRegion"},
    {CallKind::kSetMarker, "SetMarker"},
};

struct ResourceKindNameEntry {
    ResourceKind kind;
    const char* name;
};

constexpr ResourceKindNameEntry kResourceKindNames[] = {
    {ResourceKind::kBuffer, "Buffer"},
    {ResourceKind::kVertexBuffer, "VertexBuffer"},
    {ResourceKind::kIndexBuffer, "IndexBuffer"},
    {ResourceKind::kIndirectArgument, "IndirectArgument"},
    {ResourceKind::kStorageBuffer, "StorageBuffer"},
};

struct IndirectKindNameEntry {
    IndirectKind kind;
    const char* name;
};

constexpr IndirectKindNameEntry kIndirectKindNames[] = {
    {IndirectKind::kDrawIndexed, "DrawIndexed"},
    {IndirectKind::kDispatch, "Dispatch"},
    {IndirectKind::kDraw, "Draw"},
    {IndirectKind::kDispatchMesh, "DispatchMesh"},
};

struct DescriptorKindNameEntry {
    DescriptorKind kind;
    const char* name;
};

constexpr DescriptorKindNameEntry kDescriptorKindNames[] = {
    {DescriptorKind::kNone, "None"},
    {DescriptorKind::kConstantBuffer, "ConstantBuffer"},
    {DescriptorKind::kConstantBufferView, "ConstantBufferView"},
    {DescriptorKind::kShaderResource, "ShaderResource"},
    {DescriptorKind::kUnorderedAccessView, "UnorderedAccessView"},
    {DescriptorKind::kSampler, "Sampler"},
    {DescriptorKind::kInputAttachment, "InputAttachment"},
};

struct StateNameEntry {
    ResourceState state;
    const char* name;
};

constexpr StateNameEntry kStateNames[] = {
    {ResourceState::kCommon, "Common"},
    {ResourceState::kVertexAndIndexBuffer, "VertexAndIndexBuffer"},
    {ResourceState::kUnorderedAccess, "UnorderedAccess"},
    {ResourceState::kDepthWrite, "DepthWrite"},
    {ResourceState::kDepthRead, "DepthRead"},
    {ResourceState::kNonPixelShaderResource, "NonPixelShaderResource"},
    {ResourceState::kPixelShaderResource, "PixelShaderResource"},
    {ResourceState::kStreamOut, "StreamOut"},
    {ResourceState::kIndirectArgument, "IndirectArgument"},
    {ResourceState::kCopyDest, "CopyDest"},
    {ResourceState::kCopySource, "CopySource"},
    {ResourceState::kResolveDest, "ResolveDest"},
    {ResourceState::kResolveSource, "ResolveSource"},
    {ResourceState::kPresent, "Present"},
    {ResourceState::kGenericRead, "GenericRead"},
};

struct SyncNameEntry {
    BarrierSync sync;
    const char* name;
};

constexpr SyncNameEntry kSyncNames[] = {
    {BarrierSync::kNone, "None"},
    {BarrierSync::kAll, "All"},
    {BarrierSync::kDraw, "Draw"},
    {BarrierSync::kCompute, "Compute"},
    {BarrierSync::kCopy, "Copy"},
    {BarrierSync::kVertexShading, "VertexShading"},
    {BarrierSync::kPixelShading, "PixelShading"},
    {BarrierSync::kRenderTarget, "RenderTarget"},
    {BarrierSync::kIndirectArgument, "IndirectArgument"},
    {BarrierSync::kMeshShading, "MeshShading"},
};

struct AccessNameEntry {
    BarrierAccess access;
    const char* name;
};

constexpr AccessNameEntry kAccessNames[] = {
    {BarrierAccess::kNone, "None"},
    {BarrierAccess::kAll, "All"},
    {BarrierAccess::kVertexBuffer, "VertexBuffer"},
    {BarrierAccess::kIndexBuffer, "IndexBuffer"},
    {BarrierAccess::kConstantBuffer, "ConstantBuffer"},
    {BarrierAccess::kShaderResource, "ShaderResource"},
    {BarrierAccess::kUnorderedAccess, "UnorderedAccess"},
    {BarrierAccess::kRenderTarget, "RenderTarget"},
    {BarrierAccess::kDepthStencil, "DepthStencil"},
    {BarrierAccess::kIndirectArgument, "IndirectArgument"},
    {BarrierAccess::kCopySource, "CopySource"},
    {BarrierAccess::kCopyDest, "CopyDest"},
};

template <typename Entry, typename Enum, std::size_t Count>
const char* NameOf(const Entry (&table)[Count], Enum value) {
    for (const Entry& entry : table) {
        if (entry.kind == value) return entry.name;
    }
    return "Unknown";
}

// The descriptor kind entry has a `kind` member like the others.
template <typename Entry, typename Enum, std::size_t Count>
bool ParseName(const Entry (&table)[Count], std::string_view text, Enum* out) {
    for (const Entry& entry : table) {
        if (text == entry.name) {
            *out = entry.kind;
            return true;
        }
    }
    return false;
}

// `NameOf` above reads `entry.kind`; the sync and access tables name that
// member differently, so they get their own readers instead of a template
// trick that would make the tables harder to read.
const char* SyncName(BarrierSync value) {
    for (const SyncNameEntry& entry : kSyncNames) {
        if (entry.sync == value) return entry.name;
    }
    return "Unknown";
}

bool ParseSync(std::string_view text, BarrierSync* out) {
    for (const SyncNameEntry& entry : kSyncNames) {
        if (text == entry.name) {
            *out = entry.sync;
            return true;
        }
    }
    return false;
}

const char* AccessName(BarrierAccess value) {
    for (const AccessNameEntry& entry : kAccessNames) {
        if (entry.access == value) return entry.name;
    }
    return "Unknown";
}

bool ParseAccess(std::string_view text, BarrierAccess* out) {
    for (const AccessNameEntry& entry : kAccessNames) {
        if (text == entry.name) {
            *out = entry.access;
            return true;
        }
    }
    return false;
}

const char* StateName(ResourceState value) {
    for (const StateNameEntry& entry : kStateNames) {
        if (entry.state == value) return entry.name;
    }
    return "Unknown";
}

bool ParseState(std::string_view text, ResourceState* out) {
    for (const StateNameEntry& entry : kStateNames) {
        if (text == entry.name) {
            *out = entry.state;
            return true;
        }
    }
    return false;
}

const char* DescriptorKindName(DescriptorKind value) {
    for (const DescriptorKindNameEntry& entry : kDescriptorKindNames) {
        if (entry.kind == value) return entry.name;
    }
    return "Unknown";
}

bool ParseDescriptorKind(std::string_view text, DescriptorKind* out) {
    for (const DescriptorKindNameEntry& entry : kDescriptorKindNames) {
        if (text == entry.name) {
            *out = entry.kind;
            return true;
        }
    }
    return false;
}

const char* IndirectKindName(IndirectKind value) {
    for (const IndirectKindNameEntry& entry : kIndirectKindNames) {
        if (entry.kind == value) return entry.name;
    }
    return "Unknown";
}

bool ParseIndirectKind(std::string_view text, IndirectKind* out) {
    for (const IndirectKindNameEntry& entry : kIndirectKindNames) {
        if (text == entry.name) {
            *out = entry.kind;
            return true;
        }
    }
    return false;
}

// --- The text encoding -------------------------------------------------------

constexpr const char kCaptureMagic[] = "blackwall-capture";
constexpr unsigned kCaptureVersion = 1;

char HexDigit(unsigned value) {
    return static_cast<char>(value < 10 ? '0' + value : 'a' + (value - 10));
}

int HexValue(char digit) {
    if (digit >= '0' && digit <= '9') return digit - '0';
    if (digit >= 'a' && digit <= 'f') return digit - 'a' + 10;
    if (digit >= 'A' && digit <= 'F') return digit - 'A' + 10;
    return -1;
}

std::string HexEncode(const std::uint8_t* data, std::size_t size) {
    std::string out;
    out.reserve(size * 2);
    for (std::size_t index = 0; index < size; ++index) {
        out.push_back(HexDigit(data[index] >> 4));
        out.push_back(HexDigit(data[index] & 0x0Fu));
    }
    return out;
}

bool HexDecode(std::string_view text, std::vector<std::uint8_t>* out) {
    if (text.size() % 2 != 0) return false;
    out->reserve(out->size() + text.size() / 2);
    for (std::size_t index = 0; index < text.size(); index += 2) {
        const int high = HexValue(text[index]);
        const int low = HexValue(text[index + 1]);
        if (high < 0 || low < 0) return false;
        out->push_back(static_cast<std::uint8_t>((high << 4) | low));
    }
    return true;
}

// A name is a token: everything outside the set below is percent-encoded, so a
// marker with spaces or a quote still writes one line and reads back exactly.
bool IsTokenChar(char character) {
    const bool alnum = (character >= 'a' && character <= 'z') ||
                       (character >= 'A' && character <= 'Z') ||
                       (character >= '0' && character <= '9');
    return alnum || character == '.' || character == '_' || character == '-' ||
           character == ':' || character == '/';
}

std::string Escape(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char character : text) {
        if (IsTokenChar(character)) {
            out.push_back(character);
        } else {
            const auto byte = static_cast<unsigned char>(character);
            out.push_back('%');
            out.push_back(HexDigit(byte >> 4));
            out.push_back(HexDigit(byte & 0x0Fu));
        }
    }
    return out;
}

bool Unescape(std::string_view text, std::string* out) {
    out->clear();
    out->reserve(text.size());
    for (std::size_t index = 0; index < text.size(); ++index) {
        if (text[index] != '%') {
            out->push_back(text[index]);
            continue;
        }
        if (index + 2 >= text.size()) return false;
        const int high = HexValue(text[index + 1]);
        const int low = HexValue(text[index + 2]);
        if (high < 0 || low < 0) return false;
        out->push_back(static_cast<char>((high << 4) | low));
        index += 2;
    }
    return true;
}

std::vector<std::string_view> SplitSpaces(std::string_view line) {
    std::vector<std::string_view> tokens;
    std::size_t index = 0;
    while (index < line.size()) {
        while (index < line.size() && (line[index] == ' ' || line[index] == '\t')) ++index;
        const std::size_t start = index;
        while (index < line.size() && line[index] != ' ' && line[index] != '\t') ++index;
        if (index > start) tokens.push_back(line.substr(start, index - start));
    }
    return tokens;
}

using Fields = std::map<std::string, std::string>;

Fields ParseFields(const std::vector<std::string_view>& tokens, std::size_t first) {
    Fields fields;
    for (std::size_t index = first; index < tokens.size(); ++index) {
        const std::string_view token = tokens[index];
        const std::size_t equals = token.find('=');
        if (equals == std::string_view::npos) continue;
        fields.emplace(std::string(token.substr(0, equals)),
                       std::string(token.substr(equals + 1)));
    }
    return fields;
}

bool ParseU64(const std::string& text, std::uint64_t* out) {
    if (text.empty()) return false;
    char* end = nullptr;
    const unsigned long long value = std::strtoull(text.c_str(), &end, 0);
    if (end == text.c_str() || *end != '\0') return false;
    *out = static_cast<std::uint64_t>(value);
    return true;
}

bool FieldU64(const Fields& fields, const char* key, std::uint64_t* out) {
    const auto found = fields.find(key);
    if (found == fields.end()) return false;
    return ParseU64(found->second, out);
}

bool FieldU32(const Fields& fields, const char* key, std::uint32_t* out) {
    std::uint64_t value = 0;
    if (!FieldU64(fields, key, &value)) return false;
    *out = static_cast<std::uint32_t>(value);
    return true;
}

bool FieldI32(const Fields& fields, const char* key, std::int32_t* out) {
    const auto found = fields.find(key);
    if (found == fields.end() || found->second.empty()) return false;
    char* end = nullptr;
    const long value = std::strtol(found->second.c_str(), &end, 0);
    if (end == found->second.c_str() || *end != '\0') return false;
    *out = static_cast<std::int32_t>(value);
    return true;
}

bool FieldFloat(const Fields& fields, const char* key, float* out) {
    const auto found = fields.find(key);
    if (found == fields.end() || found->second.empty()) return false;
    char* end = nullptr;
    const double value = std::strtod(found->second.c_str(), &end);
    if (end == found->second.c_str() || *end != '\0') return false;
    *out = static_cast<float>(value);
    return true;
}

bool FieldString(const Fields& fields, const char* key, std::string* out) {
    const auto found = fields.find(key);
    if (found == fields.end()) return false;
    return Unescape(found->second, out);
}

bool FieldBool(const Fields& fields, const char* key, bool* out) {
    std::uint32_t value = 0;
    if (!FieldU32(fields, key, &value)) return false;
    *out = value != 0;
    return true;
}

// Appends one `resource-data` line per at most 64 bytes of `bytes`.
void AppendDataLines(std::string* out, std::uint32_t id, const std::vector<std::uint8_t>& bytes) {
    constexpr std::size_t kChunk = 64;
    for (std::size_t offset = 0; offset < bytes.size(); offset += kChunk) {
        const std::size_t count = bytes.size() - offset < kChunk ? bytes.size() - offset : kChunk;
        char header[64];
        std::snprintf(header, sizeof(header), "resource-data id=%u hex=", id);
        out->append(header);
        out->append(HexEncode(bytes.data() + offset, count));
        out->push_back('\n');
    }
}

}  // namespace

// --- Names -------------------------------------------------------------------

std::string_view CallKindName(CallKind kind) { return NameOf(kCallKindNames, kind); }

bool ParseCallKind(std::string_view name, CallKind* out) { return ParseName(kCallKindNames, name, out); }

std::string_view ResourceKindName(ResourceKind kind) { return NameOf(kResourceKindNames, kind); }

bool ParseResourceKind(std::string_view name, ResourceKind* out) {
    return ParseName(kResourceKindNames, name, out);
}

// --- The frame ---------------------------------------------------------------

const ResourceSnapshot* Frame::FindResource(std::uint32_t id) const {
    for (const ResourceSnapshot& resource : resources) {
        if (resource.id == id) return &resource;
    }
    return nullptr;
}

const PipelineSnapshot* Frame::FindPipeline(std::uint32_t id) const {
    for (const PipelineSnapshot& pipeline : pipelines) {
        if (pipeline.id == id) return &pipeline;
    }
    return nullptr;
}

// --- The recorder ------------------------------------------------------------

void Recorder::BeginFrame(std::string_view name, std::uint32_t width, std::uint32_t height) {
    frame_ = Frame{};
    frame_.name = std::string(name);
    frame_.width = width;
    frame_.height = height;
}

void Recorder::SetClearColor(float red, float green, float blue, float alpha) {
    frame_.clear_color[0] = red;
    frame_.clear_color[1] = green;
    frame_.clear_color[2] = blue;
    frame_.clear_color[3] = alpha;
}

std::uint32_t Recorder::AddResource(ResourceKind kind, std::string_view name, const void* data,
                                    std::size_t size) {
    ResourceSnapshot snapshot;
    snapshot.id = static_cast<std::uint32_t>(frame_.resources.size() + 1);
    snapshot.kind = kind;
    snapshot.name = std::string(name);
    snapshot.bytes.resize(size);
    if (data != nullptr && size > 0) {
        std::memcpy(snapshot.bytes.data(), data, size);
    }
    frame_.resources.push_back(std::move(snapshot));
    return frame_.resources.back().id;
}

std::uint32_t Recorder::AddPipeline(const PipelineSnapshot& pipeline) {
    PipelineSnapshot stored = pipeline;
    stored.id = static_cast<std::uint32_t>(frame_.pipelines.size() + 1);
    frame_.pipelines.push_back(stored);
    return frame_.pipelines.back().id;
}

FrameCall& Recorder::Append(CallKind kind) {
    FrameCall call;
    call.kind = kind;
    call.sequence = static_cast<std::uint32_t>(frame_.calls.size());
    frame_.calls.push_back(call);
    return frame_.calls.back();
}

void Recorder::SetPipelineState(std::uint32_t pipeline) {
    Append(CallKind::kSetPipelineState).pipeline = pipeline;
}

void Recorder::SetGraphicsRootDescriptorTable(std::uint32_t root_parameter,
                                              std::uint32_t descriptor_base,
                                              std::uint32_t descriptor_count,
                                              DescriptorKind kind) {
    FrameCall& call = Append(CallKind::kSetGraphicsRootDescriptorTable);
    call.root_parameter = root_parameter;
    call.descriptor_base = descriptor_base;
    call.descriptor_count = descriptor_count;
    call.descriptor_kind = kind;
}

void Recorder::SetGraphicsRoot32BitConstants(std::uint32_t root_parameter,
                                             std::uint32_t constant_offset,
                                             const std::uint32_t* values,
                                             std::uint32_t value_count) {
    FrameCall& call = Append(CallKind::kSetGraphicsRoot32BitConstants);
    call.root_parameter = root_parameter;
    call.constant_offset = constant_offset;
    call.constants.assign(values, values + value_count);
}

void Recorder::ResourceBarrier(const Barrier& barrier) {
    Append(CallKind::kResourceBarrier).barrier = barrier;
}

void Recorder::DrawIndexedInstanced(std::uint32_t index_count, std::uint32_t instance_count,
                                    std::uint32_t first_index, std::int32_t base_vertex,
                                    std::uint32_t first_instance) {
    FrameCall& call = Append(CallKind::kDrawIndexedInstanced);
    call.index_count = index_count;
    call.instance_count = instance_count;
    call.first_index = first_index;
    call.base_vertex = base_vertex;
    call.first_instance = first_instance;
}

void Recorder::Dispatch(std::uint32_t groups_x, std::uint32_t groups_y, std::uint32_t groups_z) {
    FrameCall& call = Append(CallKind::kDispatch);
    call.groups[0] = groups_x;
    call.groups[1] = groups_y;
    call.groups[2] = groups_z;
}

void Recorder::ExecuteIndirect(IndirectKind kind, std::uint32_t argument_buffer, std::uint64_t offset,
                               std::uint32_t max_command_count, std::uint32_t argument_stride) {
    FrameCall& call = Append(CallKind::kExecuteIndirect);
    call.indirect_kind = kind;
    call.resource = argument_buffer;
    call.offset = offset;
    call.max_command_count = max_command_count;
    call.argument_stride = argument_stride;
}

void Recorder::DispatchMesh(std::uint32_t groups_x, std::uint32_t groups_y, std::uint32_t groups_z) {
    FrameCall& call = Append(CallKind::kDispatchMesh);
    call.groups[0] = groups_x;
    call.groups[1] = groups_y;
    call.groups[2] = groups_z;
}

void Recorder::CopyBufferRegion(std::uint32_t source, std::uint64_t source_offset,
                                std::uint32_t destination, std::uint64_t destination_offset,
                                std::uint64_t size) {
    FrameCall& call = Append(CallKind::kCopyBufferRegion);
    call.resource = source;
    call.offset = source_offset;
    call.resource_destination = destination;
    call.destination_offset = destination_offset;
    call.size = size;
}

void Recorder::SetMarker(std::string_view marker) {
    Append(CallKind::kSetMarker).marker = std::string(marker);
}

const Frame& Recorder::Finish() {
    for (std::size_t index = 0; index < frame_.calls.size(); ++index) {
        frame_.calls[index].sequence = static_cast<std::uint32_t>(index);
    }
    return frame_;
}

// --- Writing a capture -------------------------------------------------------

std::string WriteCapture(const Frame& frame) {
    std::string out;
    char line[512];
    std::snprintf(line, sizeof(line), "%s %u\n", kCaptureMagic, kCaptureVersion);
    out.append(line);
    std::snprintf(line, sizeof(line), "frame name=%s width=%u height=%u clear=%.9g,%.9g,%.9g,%.9g\n",
                  Escape(frame.name).c_str(), frame.width, frame.height,
                  static_cast<double>(frame.clear_color[0]),
                  static_cast<double>(frame.clear_color[1]),
                  static_cast<double>(frame.clear_color[2]),
                  static_cast<double>(frame.clear_color[3]));
    out.append(line);

    for (const PipelineSnapshot& pipeline : frame.pipelines) {
        // The digests are printed with their `0x` prefix: sixteen hex digits
        // that begin with a zero would otherwise read back as an octal number.
        std::snprintf(line, sizeof(line),
                      "pipeline id=%u vs=0x%016llx ps=0x%016llx cs=0x%016llx mesh=%u topo=%u "
                      "blend=%u stride=%u pc=%u\n",
                      pipeline.id,
                      static_cast<unsigned long long>(pipeline.shaders.vertex_digest),
                      static_cast<unsigned long long>(pipeline.shaders.pixel_digest),
                      static_cast<unsigned long long>(pipeline.shaders.compute_digest),
                      pipeline.shaders.mesh ? 1u : 0u, pipeline.topology,
                      pipeline.blend_enable ? 1u : 0u, pipeline.vertex_stride,
                      pipeline.push_constant_bytes);
        out.append(line);
    }

    for (const ResourceSnapshot& resource : frame.resources) {
        std::snprintf(line, sizeof(line), "resource id=%u kind=%s size=%zu name=%s\n", resource.id,
                      std::string(ResourceKindName(resource.kind)).c_str(), resource.bytes.size(),
                      Escape(resource.name).c_str());
        out.append(line);
        AppendDataLines(&out, resource.id, resource.bytes);
    }

    for (const FrameCall& call : frame.calls) {
        std::snprintf(line, sizeof(line), "call seq=%u kind=%s", call.sequence,
                      std::string(CallKindName(call.kind)).c_str());
        out.append(line);
        switch (call.kind) {
            case CallKind::kSetPipelineState:
                std::snprintf(line, sizeof(line), " pipeline=%u", call.pipeline);
                out.append(line);
                break;
            case CallKind::kSetGraphicsRootDescriptorTable:
                std::snprintf(line, sizeof(line), " root=%u base=%u count=%u desc=%s",
                              call.root_parameter, call.descriptor_base, call.descriptor_count,
                              DescriptorKindName(call.descriptor_kind));
                out.append(line);
                break;
            case CallKind::kSetGraphicsRoot32BitConstants:
                std::snprintf(line, sizeof(line), " root=%u offset=%u data=", call.root_parameter,
                              call.constant_offset);
                out.append(line);
                for (const std::uint32_t value : call.constants) {
                    std::snprintf(line, sizeof(line), "%08x", value);
                    out.append(line);
                }
                break;
            case CallKind::kResourceBarrier: {
                const Barrier& barrier = call.barrier;
                std::snprintf(line, sizeof(line),
                              " res=%u sb=%s sa=%s ab=%s aa=%s before=%s after=%s image=%u",
                              barrier.resource, SyncName(barrier.sync_before),
                              SyncName(barrier.sync_after), AccessName(barrier.access_before),
                              AccessName(barrier.access_after), StateName(barrier.state_before),
                              StateName(barrier.state_after), barrier.image ? 1u : 0u);
                out.append(line);
                break;
            }
            case CallKind::kDrawIndexedInstanced:
                std::snprintf(line, sizeof(line),
                              " index_count=%u instance_count=%u first_index=%u base_vertex=%d "
                              "first_instance=%u",
                              call.index_count, call.instance_count, call.first_index,
                              call.base_vertex, call.first_instance);
                out.append(line);
                break;
            case CallKind::kDispatch:
            case CallKind::kDispatchMesh:
                std::snprintf(line, sizeof(line), " gx=%u gy=%u gz=%u", call.groups[0],
                              call.groups[1], call.groups[2]);
                out.append(line);
                break;
            case CallKind::kExecuteIndirect:
                std::snprintf(line, sizeof(line), " indirect=%s arg=%u offset=%llu max=%u stride=%u",
                              IndirectKindName(call.indirect_kind), call.resource,
                              static_cast<unsigned long long>(call.offset),
                              call.max_command_count, call.argument_stride);
                out.append(line);
                break;
            case CallKind::kCopyBufferRegion:
                std::snprintf(line, sizeof(line),
                              " src=%u soffset=%llu dst=%u doffset=%llu size=%llu", call.resource,
                              static_cast<unsigned long long>(call.offset),
                              call.resource_destination,
                              static_cast<unsigned long long>(call.destination_offset),
                              static_cast<unsigned long long>(call.size));
                out.append(line);
                break;
            case CallKind::kSetMarker:
                std::snprintf(line, sizeof(line), " marker=%s", Escape(call.marker).c_str());
                out.append(line);
                break;
        }
        out.push_back('\n');
    }
    return out;
}

// --- Reading a capture -------------------------------------------------------

namespace {

// One pending `resource-data` line's bytes, keyed by resource id, so the
// resources can be written before their data without a second format.
struct ReaderState {
    Frame frame;
    std::map<std::uint32_t, std::vector<std::uint8_t>> data;
    bool saw_frame = false;
};

bool ReadCall(const Fields& fields, const std::string& kind_text, ReaderState* state,
              std::string* error) {
    CallKind kind = CallKind::kSetMarker;
    if (!ParseCallKind(kind_text, &kind)) {
        *error = "unknown call kind '" + kind_text + "'";
        return false;
    }
    std::uint32_t sequence = 0;
    if (!FieldU32(fields, "seq", &sequence)) {
        *error = "a call has no sequence number";
        return false;
    }
    if (sequence != state->frame.calls.size()) {
        *error = "call sequence " + std::to_string(sequence) + " is out of order";
        return false;
    }
    FrameCall call;
    call.kind = kind;
    call.sequence = sequence;
    switch (kind) {
        case CallKind::kSetPipelineState:
            if (!FieldU32(fields, "pipeline", &call.pipeline)) {
                *error = "SetPipelineState without a pipeline";
                return false;
            }
            break;
        case CallKind::kSetGraphicsRootDescriptorTable: {
            std::string descriptor_kind;
            if (!FieldU32(fields, "root", &call.root_parameter) ||
                !FieldU32(fields, "base", &call.descriptor_base) ||
                !FieldU32(fields, "count", &call.descriptor_count) ||
                !FieldString(fields, "desc", &descriptor_kind) ||
                !ParseDescriptorKind(descriptor_kind, &call.descriptor_kind)) {
                *error = "SetGraphicsRootDescriptorTable is incomplete";
                return false;
            }
            break;
        }
        case CallKind::kSetGraphicsRoot32BitConstants: {
            std::string data;
            if (!FieldU32(fields, "root", &call.root_parameter) ||
                !FieldU32(fields, "offset", &call.constant_offset) ||
                !FieldString(fields, "data", &data)) {
                *error = "SetGraphicsRoot32BitConstants is incomplete";
                return false;
            }
            if (data.size() % 8 != 0) {
                *error = "SetGraphicsRoot32BitConstants data is not a whole number of words";
                return false;
            }
            for (std::size_t index = 0; index < data.size(); index += 8) {
                std::uint64_t word = 0;
                if (!ParseU64("0x" + data.substr(index, 8), &word)) {
                    *error = "SetGraphicsRoot32BitConstants data is not hex";
                    return false;
                }
                call.constants.push_back(static_cast<std::uint32_t>(word));
            }
            break;
        }
        case CallKind::kResourceBarrier: {
            std::string sync_before;
            std::string sync_after;
            std::string access_before;
            std::string access_after;
            std::string state_before;
            std::string state_after;
            if (!FieldU32(fields, "res", &call.barrier.resource) ||
                !FieldString(fields, "sb", &sync_before) ||
                !FieldString(fields, "sa", &sync_after) ||
                !FieldString(fields, "ab", &access_before) ||
                !FieldString(fields, "aa", &access_after) ||
                !FieldString(fields, "before", &state_before) ||
                !FieldString(fields, "after", &state_after) ||
                !FieldBool(fields, "image", &call.barrier.image)) {
                *error = "ResourceBarrier is incomplete";
                return false;
            }
            if (!ParseSync(sync_before, &call.barrier.sync_before) ||
                !ParseSync(sync_after, &call.barrier.sync_after) ||
                !ParseAccess(access_before, &call.barrier.access_before) ||
                !ParseAccess(access_after, &call.barrier.access_after) ||
                !ParseState(state_before, &call.barrier.state_before) ||
                !ParseState(state_after, &call.barrier.state_after)) {
                *error = "ResourceBarrier names a scope the capture format does not know";
                return false;
            }
            break;
        }
        case CallKind::kDrawIndexedInstanced:
            if (!FieldU32(fields, "index_count", &call.index_count) ||
                !FieldU32(fields, "instance_count", &call.instance_count) ||
                !FieldU32(fields, "first_index", &call.first_index) ||
                !FieldI32(fields, "base_vertex", &call.base_vertex) ||
                !FieldU32(fields, "first_instance", &call.first_instance)) {
                *error = "DrawIndexedInstanced is incomplete";
                return false;
            }
            break;
        case CallKind::kDispatch:
        case CallKind::kDispatchMesh:
            if (!FieldU32(fields, "gx", &call.groups[0]) || !FieldU32(fields, "gy", &call.groups[1]) ||
                !FieldU32(fields, "gz", &call.groups[2])) {
                *error = "a dispatch is missing its group counts";
                return false;
            }
            break;
        case CallKind::kExecuteIndirect: {
            std::string indirect;
            if (!FieldString(fields, "indirect", &indirect) ||
                !ParseIndirectKind(indirect, &call.indirect_kind) ||
                !FieldU32(fields, "arg", &call.resource) || !FieldU64(fields, "offset", &call.offset) ||
                !FieldU32(fields, "max", &call.max_command_count) ||
                !FieldU32(fields, "stride", &call.argument_stride)) {
                *error = "ExecuteIndirect is incomplete";
                return false;
            }
            break;
        }
        case CallKind::kCopyBufferRegion:
            if (!FieldU32(fields, "src", &call.resource) || !FieldU64(fields, "soffset", &call.offset) ||
                !FieldU32(fields, "dst", &call.resource_destination) ||
                !FieldU64(fields, "doffset", &call.destination_offset) ||
                !FieldU64(fields, "size", &call.size)) {
                *error = "CopyBufferRegion is incomplete";
                return false;
            }
            break;
        case CallKind::kSetMarker:
            if (!FieldString(fields, "marker", &call.marker)) {
                *error = "SetMarker has no marker";
                return false;
            }
            break;
    }
    state->frame.calls.push_back(std::move(call));
    return true;
}

}  // namespace

bool ReadCapture(std::string_view text, Frame* out, std::string* error) {
    ReaderState state;
    unsigned line_number = 0;
    for (std::size_t offset = 0; offset < text.size();) {
        const std::size_t newline = text.find('\n', offset);
        const std::size_t end = newline == std::string_view::npos ? text.size() : newline;
        std::string_view line = text.substr(offset, end - offset);
        offset = newline == std::string_view::npos ? text.size() : newline + 1;
        ++line_number;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty() || line[0] == '#') {
            continue;
        }
        const std::string where = "line " + std::to_string(line_number) + ": ";
        const std::vector<std::string_view> tokens = SplitSpaces(line);
        if (tokens.empty()) {
            continue;
        }
        if (tokens[0] == kCaptureMagic) {
            std::uint64_t version = 0;
            if (tokens.size() != 2 || !ParseU64(std::string(tokens[1]), &version) ||
                version != kCaptureVersion) {
                *error = where + "the capture version is not " + std::to_string(kCaptureVersion);
                return false;
            }
            continue;
        }
        if (state.frame.width == 0 && tokens[0] != "frame") {
            *error = where + "the capture does not start with its frame line";
            return false;
        }
        const Fields fields = ParseFields(tokens, 1);
        if (tokens[0] == "frame") {
            if (state.saw_frame) {
                *error = where + "a second frame line";
                return false;
            }
            std::string clear;
            if (!FieldString(fields, "name", &state.frame.name) ||
                !FieldU32(fields, "width", &state.frame.width) ||
                !FieldU32(fields, "height", &state.frame.height) ||
                !FieldString(fields, "clear", &clear)) {
                *error = where + "the frame line is incomplete";
                return false;
            }
            float values[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            std::size_t start = 0;
            for (unsigned index = 0; index < 4; ++index) {
                const std::size_t comma = clear.find(',', start);
                const std::size_t stop = comma == std::string::npos ? clear.size() : comma;
                if (stop == start) {
                    *error = where + "the clear colour is not four components";
                    return false;
                }
                Fields one;
                one.emplace("v", clear.substr(start, stop - start));
                if (!FieldFloat(one, "v", &values[index])) {
                    *error = where + "the clear colour is not a number";
                    return false;
                }
                start = stop + 1;
            }
            for (unsigned index = 0; index < 4; ++index) state.frame.clear_color[index] = values[index];
            state.saw_frame = true;
        } else if (tokens[0] == "pipeline") {
            PipelineSnapshot pipeline;
            std::uint64_t vertex_digest = 0;
            std::uint64_t pixel_digest = 0;
            std::uint64_t compute_digest = 0;
            if (!FieldU32(fields, "id", &pipeline.id) || !FieldU64(fields, "vs", &vertex_digest) ||
                !FieldU64(fields, "ps", &pixel_digest) || !FieldU64(fields, "cs", &compute_digest) ||
                !FieldBool(fields, "mesh", &pipeline.shaders.mesh) ||
                !FieldU32(fields, "topo", &pipeline.topology) ||
                !FieldBool(fields, "blend", &pipeline.blend_enable) ||
                !FieldU32(fields, "stride", &pipeline.vertex_stride) ||
                !FieldU32(fields, "pc", &pipeline.push_constant_bytes)) {
                *error = where + "the pipeline line is incomplete";
                return false;
            }
            pipeline.shaders.vertex_digest = vertex_digest;
            pipeline.shaders.pixel_digest = pixel_digest;
            pipeline.shaders.compute_digest = compute_digest;
            if (pipeline.id == 0 || pipeline.id != state.frame.pipelines.size() + 1) {
                *error = where + "the pipelines are not numbered from one, in order";
                return false;
            }
            state.frame.pipelines.push_back(pipeline);
        } else if (tokens[0] == "resource") {
            ResourceSnapshot resource;
            std::string kind_text;
            std::uint64_t size = 0;
            if (!FieldU32(fields, "id", &resource.id) || !FieldString(fields, "kind", &kind_text) ||
                !ParseResourceKind(kind_text, &resource.kind) || !FieldU64(fields, "size", &size) ||
                !FieldString(fields, "name", &resource.name)) {
                *error = where + "the resource line is incomplete";
                return false;
            }
            if (resource.id == 0 || resource.id != state.frame.resources.size() + 1) {
                *error = where + "the resources are not numbered from one, in order";
                return false;
            }
            resource.bytes.resize(static_cast<std::size_t>(size));
            state.data.emplace(resource.id, std::vector<std::uint8_t>());
            state.frame.resources.push_back(std::move(resource));
        } else if (tokens[0] == "resource-data") {
            std::uint32_t id = 0;
            std::string hex;
            if (!FieldU32(fields, "id", &id) || !FieldString(fields, "hex", &hex)) {
                *error = where + "the resource data line is incomplete";
                return false;
            }
            const auto found = state.data.find(id);
            if (found == state.data.end()) {
                *error = where + "resource data for a resource that was not declared";
                return false;
            }
            if (!HexDecode(hex, &found->second)) {
                *error = where + "the resource data is not hex";
                return false;
            }
            if (found->second.size() > state.frame.FindResource(id)->bytes.size()) {
                *error = where + "more resource data than the resource declares";
                return false;
            }
        } else if (tokens[0] == "call") {
            std::string kind_text;
            if (!FieldString(fields, "kind", &kind_text)) {
                *error = where + "a call has no kind";
                return false;
            }
            if (!ReadCall(fields, kind_text, &state, error)) {
                *error = where + *error;
                return false;
            }
        } else {
            *error = where + "unknown line '" + std::string(tokens[0]) + "'";
            return false;
        }
    }

    if (!state.saw_frame) {
        *error = "the capture has no frame line";
        return false;
    }
    // A resource's bytes are the data lines that followed it; a short file is a
    // file that was cut off, and it is refused rather than replayed as if the
    // missing half were zero.
    for (ResourceSnapshot& resource : state.frame.resources) {
        const auto& bytes = state.data[resource.id];
        if (bytes.size() != resource.bytes.size()) {
            *error = "resource " + std::to_string(resource.id) + " carries " +
                     std::to_string(bytes.size()) + " of its " +
                     std::to_string(resource.bytes.size()) + " bytes";
            return false;
        }
        resource.bytes = bytes;
    }
    for (const FrameCall& call : state.frame.calls) {
        if (call.kind == CallKind::kResourceBarrier &&
            state.frame.FindResource(call.barrier.resource) == nullptr) {
            *error = "a barrier names resource " + std::to_string(call.barrier.resource) +
                     ", which the capture does not carry";
            return false;
        }
    }
    *out = std::move(state.frame);
    return true;
}

// --- The synthetic frame -----------------------------------------------------

namespace {

// The digests are the FNV-1a of a short, fixed string, so the synthetic frame's
// variant selection is a property of this file and not of any shader the
// project ships. `DigestOf("bw-synthetic-vs")` and its neighbours.
constexpr std::uint64_t kVertexDigest = 0x9f2b0d1a4d6b7c12ull;
constexpr std::uint64_t kPixelDigest = 0x2c4e6a8b0d1f3e55ull;
constexpr std::uint64_t kComputeDigest = 0x61a3c5e7092b4d8full;
constexpr std::uint64_t kMeshPixelDigest = 0xd8f0a2c4e6081b3ull;

// The reference vertex: clip space x, y, z, w, then the colour the fragment
// stage starts from. Seven floats, which is also the pipeline's vertex stride.
struct ReferenceVertex {
    float clip[4];
    float color[3];
};

}  // namespace

Frame SyntheticTitleFrame() {
    Recorder recorder;
    recorder.BeginFrame("synthetic-title-frame", 16, 16);
    recorder.SetClearColor(0.05f, 0.10f, 0.20f, 1.0f);

    // A triangle over the left half of the target, wound so the rasteriser sees
    // a front face; the colours are the three primaries so a partial coverage
    // is visible in the readback.
    const ReferenceVertex vertices[3] = {
        {{-1.0f, -1.0f, 0.25f, 1.0f}, {1.0f, 0.0f, 0.0f}},
        {{0.0f, -1.0f, 0.25f, 1.0f}, {0.0f, 1.0f, 0.0f}},
        {{-1.0f, 1.0f, 0.25f, 1.0f}, {0.0f, 0.0f, 1.0f}},
    };
    const std::uint32_t indices[3] = {0, 1, 2};
    // `ExecuteIndirect` dispatch arguments: three group counts, the layout the
    // console's dispatch signature uses.
    const std::uint32_t dispatch_args[3] = {2, 1, 1};
    // `ExecuteIndirect` indexed draw arguments: index count per instance,
    // instance count, first index, base vertex, first instance.
    const std::uint32_t draw_args[5] = {3, 1, 0, 0, 0};
    std::uint32_t storage_in[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    std::uint32_t storage_out[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    std::uint32_t readback[8] = {0, 0, 0, 0, 0, 0, 0, 0};

    const std::uint32_t vertex_buffer = recorder.AddResource(
        ResourceKind::kVertexBuffer, "vs-triangle", vertices, sizeof(vertices));
    const std::uint32_t index_buffer =
        recorder.AddResource(ResourceKind::kIndexBuffer, "ib-triangle", indices, sizeof(indices));
    const std::uint32_t dispatch_arguments = recorder.AddResource(
        ResourceKind::kIndirectArgument, "ia-dispatch", dispatch_args, sizeof(dispatch_args));
    const std::uint32_t draw_arguments =
        recorder.AddResource(ResourceKind::kIndirectArgument, "ia-draw", draw_args, sizeof(draw_args));
    const std::uint32_t storage_buffer = recorder.AddResource(
        ResourceKind::kStorageBuffer, "sb-input", storage_in, sizeof(storage_in));
    const std::uint32_t storage_result = recorder.AddResource(
        ResourceKind::kStorageBuffer, "sb-result", storage_out, sizeof(storage_out));
    // The readback is a plain buffer, not a storage one: the copy is the only
    // thing that writes it, so a replay that drops the copy shows it.
    const std::uint32_t storage_readback = recorder.AddResource(
        ResourceKind::kBuffer, "sb-readback", readback, sizeof(readback));

    PipelineSnapshot compute;
    compute.shaders.compute_digest = kComputeDigest;
    compute.topology = 0;
    compute.push_constant_bytes = 4;
    const std::uint32_t compute_pipeline = recorder.AddPipeline(compute);

    PipelineSnapshot graphics;
    graphics.shaders.vertex_digest = kVertexDigest;
    graphics.shaders.pixel_digest = kPixelDigest;
    graphics.topology = 4;
    graphics.vertex_stride = 28;
    graphics.push_constant_bytes = 8;
    const std::uint32_t graphics_pipeline = recorder.AddPipeline(graphics);

    PipelineSnapshot mesh;
    mesh.shaders.pixel_digest = kMeshPixelDigest;
    mesh.shaders.mesh = true;
    mesh.topology = 4;
    mesh.push_constant_bytes = 8;
    const std::uint32_t mesh_pipeline = recorder.AddPipeline(mesh);

    // The stream, in the order a title records it. The first three records sit
    // between two markers: that is the window a bundle's calls are flattened
    // into, because Vulkan has no bundle and the capture records the calls the
    // bundle made rather than the bundle.
    recorder.SetMarker("frame-start");
    recorder.SetPipelineState(compute_pipeline);
    recorder.SetGraphicsRootDescriptorTable(0, 0, 2, DescriptorKind::kUnorderedAccessView);
    const std::uint32_t element_count[1] = {8};
    recorder.SetGraphicsRoot32BitConstants(1, 0, element_count, 1);

    Barrier to_compute;
    to_compute.resource = storage_buffer;
    to_compute.sync_before = BarrierSync::kCopy;
    to_compute.sync_after = BarrierSync::kCompute;
    to_compute.access_before = BarrierAccess::kCopyDest;
    to_compute.access_after = BarrierAccess::kUnorderedAccess;
    to_compute.state_before = ResourceState::kCopyDest;
    to_compute.state_after = ResourceState::kUnorderedAccess;
    recorder.ResourceBarrier(to_compute);

    recorder.ExecuteIndirect(IndirectKind::kDispatch, dispatch_arguments, 0, 1, 12);
    recorder.SetMarker("compute-done");

    Barrier to_copy;
    to_copy.resource = storage_result;
    to_copy.sync_before = BarrierSync::kCompute;
    to_copy.sync_after = BarrierSync::kCopy;
    to_copy.access_before = BarrierAccess::kUnorderedAccess;
    to_copy.access_after = BarrierAccess::kCopySource;
    to_copy.state_before = ResourceState::kUnorderedAccess;
    to_copy.state_after = ResourceState::kCopySource;
    recorder.ResourceBarrier(to_copy);

    recorder.CopyBufferRegion(storage_result, 0, storage_readback, 0, sizeof(storage_out));

    recorder.SetMarker("graphics-begin");
    recorder.SetPipelineState(graphics_pipeline);
    recorder.SetGraphicsRootDescriptorTable(0, 2, 1, DescriptorKind::kShaderResource);
    const std::uint32_t tint[2] = {0x3f800000u, 0x3f000000u};
    recorder.SetGraphicsRoot32BitConstants(0, 0, tint, 2);

    Barrier to_vertex;
    to_vertex.resource = vertex_buffer;
    to_vertex.sync_before = BarrierSync::kCopy;
    to_vertex.sync_after = BarrierSync::kVertexShading;
    to_vertex.access_before = BarrierAccess::kCopyDest;
    to_vertex.access_after = BarrierAccess::kVertexBuffer;
    to_vertex.state_before = ResourceState::kCommon;
    to_vertex.state_after = ResourceState::kVertexAndIndexBuffer;
    recorder.ResourceBarrier(to_vertex);

    Barrier index_ready;
    index_ready.resource = index_buffer;
    index_ready.sync_before = BarrierSync::kCopy;
    index_ready.sync_after = BarrierSync::kVertexShading;
    index_ready.access_before = BarrierAccess::kCopyDest;
    index_ready.access_after = BarrierAccess::kIndexBuffer;
    index_ready.state_before = ResourceState::kCommon;
    index_ready.state_after = ResourceState::kVertexAndIndexBuffer;
    recorder.ResourceBarrier(index_ready);

    recorder.ExecuteIndirect(IndirectKind::kDrawIndexed, draw_arguments, 0, 1, 20);
    recorder.SetMarker("graphics-done");

    recorder.SetPipelineState(mesh_pipeline);
    recorder.DispatchMesh(1, 1, 1);
    recorder.SetMarker("frame-end");

    recorder.Finish();
    return recorder.frame();
}

// --- XDisplay screenshot formatter (issue #1227) -----------------------------

const char* ScreenshotStatusName(ScreenshotStatus status) noexcept {
    switch (status) {
        case ScreenshotStatus::kOk: return "ok";
        case ScreenshotStatus::kNoSwapchain: return "no-swapchain-yet";
        case ScreenshotStatus::kUnsupportedFormat: return "unsupported-format";
        case ScreenshotStatus::kOversize: return "oversize";
        case ScreenshotStatus::kInvalidReadback: return "invalid-readback";
        case ScreenshotStatus::kNoRunDirectory: return "no-run-directory";
        case ScreenshotStatus::kReadbackFailed: return "readback-failed";
        case ScreenshotStatus::kWriteFailed: return "write-failed";
        case ScreenshotStatus::kBridgeUnavailable: return "capture-bridge-unavailable";
    }
    return "unsupported-format";
}

std::string_view ScreenshotPixelFormatName(ScreenshotPixelFormat format) noexcept {
    switch (format) {
        case ScreenshotPixelFormat::kRgba8: return "R8G8B8A8_UNORM";
        case ScreenshotPixelFormat::kBgra8: return "B8G8R8A8_UNORM";
        case ScreenshotPixelFormat::kUnsupported: return "unsupported";
    }
    return "unsupported";
}

namespace {

void StoreLe16(std::uint8_t* out, std::uint16_t value) {
    out[0] = static_cast<std::uint8_t>(value & 0xFFu);
    out[1] = static_cast<std::uint8_t>((value >> 8) & 0xFFu);
}

void StoreLe32(std::uint8_t* out, std::uint32_t value) {
    out[0] = static_cast<std::uint8_t>(value & 0xFFu);
    out[1] = static_cast<std::uint8_t>((value >> 8) & 0xFFu);
    out[2] = static_cast<std::uint8_t>((value >> 16) & 0xFFu);
    out[3] = static_cast<std::uint8_t>((value >> 24) & 0xFFu);
}

}  // namespace

ScreenshotStatus FormatScreenshotBmp(const std::uint8_t* readback, std::size_t readback_bytes,
                                     const ScreenshotFormatRequest& request,
                                     std::vector<std::uint8_t>* out_image) {
    if (out_image != nullptr) out_image->clear();
    if (request.format == ScreenshotPixelFormat::kUnsupported) {
        return ScreenshotStatus::kUnsupportedFormat;
    }
    if (request.width == 0 || request.height == 0 || readback == nullptr || out_image == nullptr) {
        return ScreenshotStatus::kInvalidReadback;
    }
    const std::uint64_t min_pitch = static_cast<std::uint64_t>(request.width) * 4ull;
    // The BMP row stride is 4-byte aligned and the image cap covers the whole
    // file, so an oversize request is refused before any pixels are copied.
    const std::uint64_t bmp_stride = (min_pitch * 3u / 4u + 3u) & ~3ull;
    const std::uint64_t pixel_bytes = bmp_stride * static_cast<std::uint64_t>(request.height);
    const std::uint64_t image_bytes = kScreenshotBmpHeaderBytes + pixel_bytes;
    if (pixel_bytes > 0xFFFFFFFFull || image_bytes > 0xFFFFFFFFull) {
        return ScreenshotStatus::kOversize;
    }
    if (image_bytes > request.max_image_bytes) return ScreenshotStatus::kOversize;

    if (request.row_pitch < min_pitch) return ScreenshotStatus::kInvalidReadback;
    const std::uint64_t needed = static_cast<std::uint64_t>(request.row_pitch) *
                                     static_cast<std::uint64_t>(request.height - 1u) +
                                 min_pitch;
    if (needed > readback_bytes) return ScreenshotStatus::kInvalidReadback;

    std::vector<std::uint8_t> image(static_cast<std::size_t>(image_bytes), 0u);
    std::uint8_t* hdr = image.data();
    hdr[0] = 'B';
    hdr[1] = 'M';
    StoreLe32(hdr + 2, static_cast<std::uint32_t>(image_bytes));
    StoreLe32(hdr + 10, static_cast<std::uint32_t>(kScreenshotBmpHeaderBytes));
    StoreLe32(hdr + 14, 40u);  // BITMAPINFOHEADER
    StoreLe32(hdr + 18, request.width);
    StoreLe32(hdr + 22, request.height);
    StoreLe16(hdr + 26, 1u);
    StoreLe16(hdr + 28, 24u);
    StoreLe32(hdr + 34, static_cast<std::uint32_t>(pixel_bytes));

    const bool bgra = request.format == ScreenshotPixelFormat::kBgra8;
    for (std::uint32_t y = 0; y < request.height; ++y) {
        const std::uint32_t src_y = request.height - 1u - y;
        const std::uint8_t* src = readback + static_cast<std::size_t>(src_y) * request.row_pitch;
        std::uint8_t* dst = image.data() + kScreenshotBmpHeaderBytes +
                            static_cast<std::size_t>(y) * static_cast<std::size_t>(bmp_stride);
        for (std::uint32_t x = 0; x < request.width; ++x) {
            const std::uint8_t c0 = src[x * 4u + 0u];
            const std::uint8_t c1 = src[x * 4u + 1u];
            const std::uint8_t c2 = src[x * 4u + 2u];
            dst[x * 3u + 0u] = bgra ? c0 : c2;
            dst[x * 3u + 1u] = c1;
            dst[x * 3u + 2u] = bgra ? c2 : c0;
        }
    }
    *out_image = std::move(image);
    return ScreenshotStatus::kOk;
}

std::string FormatScreenshotRecord(const ScreenshotRecord& record) {
    char line[256];
    std::string out;
    out.append("blackwall-xdisplay-capture v1\n");
    std::snprintf(line, sizeof(line), "image=%s\n", record.image_name.c_str());
    out.append(line);
    std::snprintf(line, sizeof(line), "width=%u\nheight=%u\n", record.width, record.height);
    out.append(line);
    std::snprintf(line, sizeof(line), "format=%s\n", record.pixel_format.c_str());
    out.append(line);
    std::snprintf(line, sizeof(line), "image_bytes=%zu\nframe=%llu\n", record.image_bytes,
                  static_cast<unsigned long long>(record.frame));
    out.append(line);
    if (out.size() > kScreenshotRecordMaxBytes) out.resize(kScreenshotRecordMaxBytes);
    return out;
}

}  // namespace blackwall::gpu::capture
