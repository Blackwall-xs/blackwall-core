// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/frame_replay.h"

#include <chrono>
#include <cmath>
#include <cstring>

namespace blackwall::gpu::replay {
namespace {

// --- The reference model -----------------------------------------------------
//
// Everything below is the replay's own model and is deliberately small. It is
// not the console and it is not the host driver: it is a fixed answer to "what
// does this command stream do", so that two runs of one capture, or one capture
// and one capture with a shader swapped, are comparable on any host.
//
//  * A vertex is seven 32-bit floats: clip space x, y, z, w, then the colour
//    the fragment stage starts from. The pipeline's stride is used when the
//    capture carries one.
//  * An index is a 32-bit unsigned number.
//  * A triangle is rasterised with the top-left rule over the frame's target,
//    depth tested with less-or-equal against a depth buffer that starts at 1.0
//    and written to as it goes.
//  * The stages are selected by the shader digest the capture recorded, modulo
//    the number of variants the model has. That keeps a capture free of shader
//    code while still making a swap visible, and it means a swap to another
//    digest in the same class replays identically: the diff reports it as
//    identical instead of inventing a difference.
//  * A dispatch runs the `value * multiplier + addend` kernel over each storage
//    buffer the frame carries. A buffer the frame carries for a copy's
//    destination is not a storage buffer and is only written by the copy, which
//    is what keeps a copy's effect visible in the replay's own hash.
//  * A mesh dispatch covers the whole target with the pipeline's pixel stage.

constexpr std::size_t kVertexFloats = 7;
constexpr std::size_t kVertexBytes = kVertexFloats * sizeof(float);
constexpr std::uint32_t kVertexVariantCount = 3;
constexpr std::uint32_t kPixelVariantCount = 3;
constexpr std::uint32_t kComputeVariantCount = 3;

struct Vertex {
    double clip[4];
    double color[3];
};

// The colours a pixel stage can produce. Variant 0 leaves the interpolated
// colour alone, variant 1 inverts it and variant 2 takes its luminance: three
// answers that differ wherever the frame is not black.
// A colour channel clamped to the representable range. The `>` form also
// catches NaN, which a barycentric interpolation can produce on a degenerate
// triangle, and answers the same on every compiler.
double ClampChannel(double value) {
    if (!(value > 0.0)) return 0.0;
    if (value > 1.0) return 1.0;
    return value;
}

std::uint32_t ByteOf(double value) {
    return static_cast<std::uint32_t>(ClampChannel(value) * 255.0 + 0.5);
}

std::uint32_t PixelShade(std::uint32_t variant, const double color[3]) {
    double red = color[0];
    double green = color[1];
    double blue = color[2];
    switch (variant % kPixelVariantCount) {
        case 1:
            red = 1.0 - red;
            green = 1.0 - green;
            blue = 1.0 - blue;
            break;
        case 2: {
            const double luminance = 0.2126 * red + 0.7152 * green + 0.0722 * blue;
            red = green = blue = luminance;
            break;
        }
        default:
            break;
    }
    const std::uint32_t alpha = 0xFFu;
    return (alpha << 24) | (ByteOf(blue) << 16) | (ByteOf(green) << 8) | ByteOf(red);
}

// Variant 0 is the vertex as the capture recorded it, 1 mirrors it across the
// y axis and 2 shrinks it toward the origin.
void VertexShade(std::uint32_t variant, Vertex* vertex) {
    switch (variant % kVertexVariantCount) {
        case 1:
            vertex->clip[0] = -vertex->clip[0];
            break;
        case 2:
            vertex->clip[0] *= 0.5;
            vertex->clip[1] *= 0.5;
            break;
        default:
            break;
    }
}

void ComputeShade(std::uint32_t variant, std::uint32_t* multiplier, std::uint32_t* addend) {
    *multiplier = 3u + variant % kComputeVariantCount;
    *addend = 7u;
}

std::uint32_t PackBytes(const float color[4]) {
    return (ByteOf(color[3]) << 24) | (ByteOf(color[2]) << 16) | (ByteOf(color[1]) << 8) |
           ByteOf(color[0]);
}

const capture::ResourceSnapshot* FirstOfKind(const capture::Frame& frame,
                                             capture::ResourceKind kind) {
    for (const capture::ResourceSnapshot& resource : frame.resources) {
        if (resource.kind == kind) return &resource;
    }
    return nullptr;
}

std::uint32_t ReadU32(const std::vector<std::uint8_t>& bytes, std::uint64_t offset) {
    if (offset + 4 > bytes.size()) return 0;
    const std::uint8_t* at = bytes.data() + static_cast<std::size_t>(offset);
    return static_cast<std::uint32_t>(at[0]) | (static_cast<std::uint32_t>(at[1]) << 8) |
           (static_cast<std::uint32_t>(at[2]) << 16) | (static_cast<std::uint32_t>(at[3]) << 24);
}

// The replay's mutable state: the target, its depth buffer and the buffers the
// frame's dispatches write.
struct Machine {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::uint32_t> color;
    std::vector<double> depth;
    // Every buffer the frame carries, by the capture's resource id, and which
    // of them the compute kernel writes.
    std::vector<std::vector<std::uint8_t>> buffers;
    std::vector<std::uint32_t> buffer_ids;
    std::vector<std::size_t> compute_targets;
    // The pipeline a bind left selected, and the vertex and index buffer the
    // frame's draws read.
    const capture::PipelineSnapshot* pipeline = nullptr;
    const capture::ResourceSnapshot* vertices = nullptr;
    const capture::ResourceSnapshot* indices = nullptr;
    // The texel a pixel history is being taken of, and what it saw.
    bool watching = false;
    std::uint32_t watch_x = 0;
    std::uint32_t watch_y = 0;
    std::vector<PixelEvent> events;
    std::string label;
};

void Watch(Machine* machine, std::uint32_t sequence, const capture::PipelineSnapshot* pipeline,
           std::uint32_t texel, std::uint32_t before, std::uint32_t after, bool covered,
           bool depth_passed) {
    if (!machine->watching) return;
    const std::uint32_t watched = machine->watch_y * machine->width + machine->watch_x;
    if (texel != watched) return;
    PixelEvent event;
    event.sequence = sequence;
    event.label = machine->label;
    event.pipeline = pipeline != nullptr ? pipeline->id : 0;
    event.covered = covered;
    event.depth_passed = depth_passed;
    event.color_before = before;
    event.color_after = after;
    machine->events.push_back(std::move(event));
}

// One triangle through the reference rasteriser. Answers the number of texels
// the fragment stage wrote.
std::uint32_t Rasterise(Machine* machine, const Vertex triangle[3], std::uint32_t pixel_variant,
                        bool blend, std::uint32_t sequence, const capture::PipelineSnapshot* pipeline) {
    const double width = static_cast<double>(machine->width);
    const double height = static_cast<double>(machine->height);
    double screen[3][3];
    for (int corner = 0; corner < 3; ++corner) {
        const double w = triangle[corner].clip[3];
        const double inverse_w = (w != 0.0) ? 1.0 / w : 1.0;
        const double ndc_x = triangle[corner].clip[0] * inverse_w;
        const double ndc_y = triangle[corner].clip[1] * inverse_w;
        const double ndc_z = triangle[corner].clip[2] * inverse_w;
        screen[corner][0] = (ndc_x * 0.5 + 0.5) * width;
        screen[corner][1] = (0.5 - ndc_y * 0.5) * height;
        screen[corner][2] = ndc_z;
    }
    const double area = (screen[1][0] - screen[0][0]) * (screen[2][1] - screen[0][1]) -
                        (screen[1][1] - screen[0][1]) * (screen[2][0] - screen[0][0]);
    if (area == 0.0) return 0;
    const double sign = area > 0.0 ? 1.0 : -1.0;

    // The screen-space bounding box, clipped to the target.
    double minimum_x = screen[0][0];
    double maximum_x = screen[0][0];
    double minimum_y = screen[0][1];
    double maximum_y = screen[0][1];
    for (int corner = 1; corner < 3; ++corner) {
        minimum_x = std::fmin(minimum_x, screen[corner][0]);
        maximum_x = std::fmax(maximum_x, screen[corner][0]);
        minimum_y = std::fmin(minimum_y, screen[corner][1]);
        maximum_y = std::fmax(maximum_y, screen[corner][1]);
    }
    const auto clamp_axis = [](double value, double upper) {
        if (!(value > 0.0)) return 0;
        if (value > upper) return static_cast<int>(upper);
        return static_cast<int>(std::floor(value));
    };
    const int start_x = clamp_axis(minimum_x, width);
    const int end_x = clamp_axis(maximum_x + 1.0, width);
    const int start_y = clamp_axis(minimum_y, height);
    const int end_y = clamp_axis(maximum_y + 1.0, height);

    std::uint32_t written = 0;
    for (int y = start_y; y < end_y; ++y) {
        for (int x = start_x; x < end_x; ++x) {
            const double centre_x = static_cast<double>(x) + 0.5;
            const double centre_y = static_cast<double>(y) + 0.5;
            // The edge function of the edge opposite each corner, which is that
            // corner's barycentric weight before normalisation: the three of
            // them sum to twice the triangle's signed area.
            double weight[3];
            bool inside = true;
            for (int corner = 0; corner < 3; ++corner) {
                const int from = (corner + 1) % 3;
                const int to = (corner + 2) % 3;
                const double edge = (screen[to][0] - screen[from][0]) *
                                        (centre_y - screen[from][1]) -
                                    (screen[to][1] - screen[from][1]) *
                                        (centre_x - screen[from][0]);
                weight[corner] = sign * edge;
                if (weight[corner] < 0.0) inside = false;
            }
            const std::size_t texel = static_cast<std::size_t>(y) * machine->width +
                                      static_cast<std::size_t>(x);
            const std::uint32_t before = machine->color[texel];
            if (!inside) {
                Watch(machine, sequence, pipeline, static_cast<std::uint32_t>(texel), before, before,
                      false, false);
                continue;
            }
            const double total = weight[0] + weight[1] + weight[2];
            const double barycentric[3] = {total != 0.0 ? weight[0] / total : 0.0,
                                           total != 0.0 ? weight[1] / total : 0.0,
                                           total != 0.0 ? weight[2] / total : 0.0};
            const double z = barycentric[0] * screen[0][2] + barycentric[1] * screen[1][2] +
                             barycentric[2] * screen[2][2];
            const bool depth_passed = z <= machine->depth[texel];
            if (!depth_passed) {
                Watch(machine, sequence, pipeline, static_cast<std::uint32_t>(texel), before, before,
                      true, false);
                continue;
            }
            double color[3];
            for (int channel = 0; channel < 3; ++channel) {
                color[channel] = barycentric[0] * triangle[0].color[channel] +
                                 barycentric[1] * triangle[1].color[channel] +
                                 barycentric[2] * triangle[2].color[channel];
            }
            const std::uint32_t shaded = PixelShade(pixel_variant, color);
            std::uint32_t result = shaded;
            if (blend) {
                const std::uint32_t alpha = 0xFFu;
                const auto add = [](std::uint32_t low, std::uint32_t high) {
                    const std::uint32_t sum = low + high;
                    return sum > 255u ? 255u : sum;
                };
                const std::uint32_t red = add(before & 0xFFu, shaded & 0xFFu);
                const std::uint32_t green = add((before >> 8) & 0xFFu, (shaded >> 8) & 0xFFu);
                const std::uint32_t blue = add((before >> 16) & 0xFFu, (shaded >> 16) & 0xFFu);
                result = (alpha << 24) | (blue << 16) | (green << 8) | red;
            }
            machine->color[texel] = result;
            machine->depth[texel] = z;
            ++written;
            Watch(machine, sequence, pipeline, static_cast<std::uint32_t>(texel), before, result, true,
                  true);
        }
    }
    return written;
}

// Reads the vertices of one triangle, honouring the pipeline's stride and the
// base vertex the draw names.
bool LoadTriangle(const Machine& machine, const capture::PipelineSnapshot* pipeline,
                  std::uint32_t index /* the value of the index entry */, Vertex* out) {
    if (machine.vertices == nullptr) return false;
    const std::uint32_t stride = pipeline != nullptr && pipeline->vertex_stride != 0
                                     ? pipeline->vertex_stride
                                     : static_cast<std::uint32_t>(kVertexBytes);
    const std::uint64_t offset = static_cast<std::uint64_t>(index) * stride;
    const std::vector<std::uint8_t>& bytes = machine.vertices->bytes;
    if (offset + kVertexBytes > bytes.size()) return false;
    for (std::size_t component = 0; component < kVertexFloats; ++component) {
        float value = 0.0f;
        std::memcpy(&value, bytes.data() + offset + component * sizeof(float), sizeof(float));
        if (component < 4) {
            out->clip[component] = static_cast<double>(value);
        } else {
            out->color[component - 4] = static_cast<double>(value);
        }
    }
    return true;
}

// One indexed draw: `instance_count` copies of the same triangles, which is
// what a draw with one vertex stream and identical per-instance data does.
std::uint32_t DrawIndexed(Machine* machine, std::uint32_t index_count, std::uint32_t instance_count,
                          std::uint32_t first_index, std::int32_t base_vertex,
                          std::uint32_t sequence) {
    if (machine->indices == nullptr || machine->vertices == nullptr) return 0;
    const capture::PipelineSnapshot* pipeline = machine->pipeline;
    const std::uint32_t pixel_variant =
        pipeline != nullptr ? static_cast<std::uint32_t>(pipeline->shaders.pixel_digest % 256) : 0;
    const std::uint32_t vertex_variant =
        pipeline != nullptr ? static_cast<std::uint32_t>(pipeline->shaders.vertex_digest % 256) : 0;
    const bool blend = pipeline != nullptr && pipeline->blend_enable;
    const std::uint32_t instance_total = instance_count == 0 ? 1u : instance_count;

    std::uint32_t written = 0;
    for (std::uint32_t instance = 0; instance < instance_total; ++instance) {
        for (std::uint32_t corner = 0; corner + 3 <= index_count; corner += 3) {
            const std::uint64_t entry = (static_cast<std::uint64_t>(first_index) + corner) * 4u;
            const std::uint32_t centre =
                ReadU32(machine->indices->bytes, entry) +
                static_cast<std::uint32_t>(base_vertex);
            const std::uint32_t right = ReadU32(machine->indices->bytes, entry + 4u) +
                                        static_cast<std::uint32_t>(base_vertex);
            const std::uint32_t top = ReadU32(machine->indices->bytes, entry + 8u) +
                                      static_cast<std::uint32_t>(base_vertex);
            Vertex triangle[3];
            if (!LoadTriangle(*machine, pipeline, centre, &triangle[0]) ||
                !LoadTriangle(*machine, pipeline, right, &triangle[1]) ||
                !LoadTriangle(*machine, pipeline, top, &triangle[2])) {
                continue;
            }
            for (int vertex = 0; vertex < 3; ++vertex) {
                VertexShade(vertex_variant, &triangle[vertex]);
            }
            written += Rasterise(machine, triangle, pixel_variant, blend, sequence, pipeline);
        }
    }
    return written;
}

// The whole-target coverage a mesh dispatch becomes, and the same full-target
// triangle a mesh stage uses to prove it ran.
Vertex MeshTriangleCorner(int corner) {
    static const double kPositions[3][2] = {{-1.0, -1.0}, {3.0, -1.0}, {-1.0, 3.0}};
    Vertex vertex{};
    vertex.clip[0] = kPositions[corner][0];
    vertex.clip[1] = kPositions[corner][1];
    vertex.clip[2] = 0.5;
    vertex.clip[3] = 1.0;
    vertex.color[0] = 1.0;
    vertex.color[1] = 1.0;
    vertex.color[2] = 1.0;
    return vertex;
}

std::uint32_t DrawMesh(Machine* machine, std::uint32_t sequence) {
    const capture::PipelineSnapshot* pipeline = machine->pipeline;
    const std::uint32_t pixel_variant =
        pipeline != nullptr ? static_cast<std::uint32_t>(pipeline->shaders.pixel_digest % 256) : 0;
    const bool blend = pipeline != nullptr && pipeline->blend_enable;
    const Vertex triangle[3] = {MeshTriangleCorner(0), MeshTriangleCorner(1), MeshTriangleCorner(2)};
    return Rasterise(machine, triangle, pixel_variant, blend, sequence, pipeline);
}

// The reference compute kernel over every storage buffer the frame carries.
void RunCompute(Machine* machine, std::uint32_t multiplier, std::uint32_t addend) {
    for (const std::size_t target : machine->compute_targets) {
        std::vector<std::uint8_t>& buffer = machine->buffers[target];
        const std::size_t elements = buffer.size() / 4;
        for (std::size_t element = 0; element < elements; ++element) {
            std::uint32_t value = 0;
            std::memcpy(&value, buffer.data() + element * 4, 4);
            const std::uint32_t result = value * multiplier + addend;
            std::memcpy(buffer.data() + element * 4, &result, 4);
        }
    }
}

void CopyBuffer(Machine* machine, std::uint32_t source_id, std::uint64_t source_offset,
                std::uint32_t destination_id, std::uint64_t destination_offset, std::uint64_t size) {
    const auto find = [machine](std::uint32_t id) -> std::vector<std::uint8_t>* {
        for (std::size_t index = 0; index < machine->buffer_ids.size(); ++index) {
            if (machine->buffer_ids[index] == id) return &machine->buffers[index];
        }
        return nullptr;
    };
    std::vector<std::uint8_t>* source = find(source_id);
    std::vector<std::uint8_t>* destination = find(destination_id);
    if (source == nullptr || destination == nullptr) return;
    if (source == destination) return;
    const std::uint64_t available =
        source->size() > source_offset ? source->size() - source_offset : 0;
    const std::uint64_t room =
        destination->size() > destination_offset ? destination->size() - destination_offset : 0;
    const std::uint64_t count = size < available ? size : available;
    const std::uint64_t room_left = room;
    const std::uint64_t copied = count < room_left ? count : room_left;
    if (copied == 0) return;
    std::memcpy(destination->data() + static_cast<std::size_t>(destination_offset),
                source->data() + static_cast<std::size_t>(source_offset),
                static_cast<std::size_t>(copied));
}

std::string LabelAt(const bridge::Translation& translation, std::uint32_t sequence) {
    std::string label;
    for (const bridge::Label& entry : translation.labels) {
        if (entry.sequence > sequence) break;
        label = entry.text;
    }
    return label;
}

struct Options {
    bool watch = false;
    std::uint32_t watch_x = 0;
    std::uint32_t watch_y = 0;
};

FrameResult ReplayInternal(const capture::Frame& frame, const bridge::Features& features,
                           const Options& options, std::vector<PixelEvent>* events) {
    FrameResult result;
    result.width = frame.width;
    result.height = frame.height;
    FillWithClear(&result, frame);

    Machine machine;
    machine.width = frame.width;
    machine.height = frame.height;
    machine.color.assign(static_cast<std::size_t>(frame.width) * frame.height, 0u);
    machine.depth.assign(static_cast<std::size_t>(frame.width) * frame.height, 1.0);
    machine.vertices = FirstOfKind(frame, capture::ResourceKind::kVertexBuffer);
    machine.indices = FirstOfKind(frame, capture::ResourceKind::kIndexBuffer);
    const std::uint32_t clear = PackBytes(frame.clear_color);
    for (std::uint32_t& texel : machine.color) texel = clear;

    for (const capture::ResourceSnapshot& resource : frame.resources) {
        machine.buffers.push_back(resource.bytes);
        machine.buffer_ids.push_back(resource.id);
        if (resource.kind == capture::ResourceKind::kStorageBuffer) {
            machine.compute_targets.push_back(machine.buffers.size() - 1);
        }
    }
    machine.watching = options.watch;
    machine.watch_x = options.watch_x;
    machine.watch_y = options.watch_y;

    const bridge::Translation translation = bridge::TranslateFrame(frame, features);
    result.unsupported = translation.unsupported;
    result.complete = translation.complete;

    using Clock = std::chrono::steady_clock;
    for (const bridge::Command& command : translation.commands) {
        machine.label = LabelAt(translation, command.sequence);
        const auto started = Clock::now();
        DrawTiming timing;
        timing.sequence = command.sequence;
        timing.label = std::string(bridge::OpName(command.op));
        switch (command.op) {
            case bridge::Op::kBindPipeline:
                machine.pipeline = frame.FindPipeline(command.pipeline);
                break;
            case bridge::Op::kBindDescriptorSet:
            case bridge::Op::kPushConstants:
                // The reference model holds no descriptors: what a table binds
                // is already inside the resource snapshots a capture carries.
                break;
            case bridge::Op::kPipelineBarrier:
                // A barrier orders work; a single-threaded replay has nothing
                // to reorder.
                break;
            case bridge::Op::kDrawIndexed: {
                timing.pixels_written =
                    DrawIndexed(&machine, command.index_count, command.instance_count,
                                command.first_index, command.base_vertex, command.sequence);
                ++result.draws;
                break;
            }
            case bridge::Op::kDrawIndexedIndirect: {
                const capture::ResourceSnapshot* arguments = frame.FindResource(command.resource);
                if (arguments == nullptr) {
                    result.unsupported.push_back("an indirect draw names no argument buffer");
                    result.complete = false;
                    break;
                }
                for (std::uint32_t index = 0; index < command.draw_count; ++index) {
                    const std::uint64_t at =
                        command.offset + static_cast<std::uint64_t>(index) * command.stride;
                    const std::uint32_t index_count = ReadU32(arguments->bytes, at);
                    const std::uint32_t instance_count = ReadU32(arguments->bytes, at + 4);
                    const std::uint32_t first_index = ReadU32(arguments->bytes, at + 8);
                    const auto base_vertex = static_cast<std::int32_t>(ReadU32(arguments->bytes, at + 12));
                    timing.pixels_written += DrawIndexed(&machine, index_count, instance_count,
                                                         first_index, base_vertex, command.sequence);
                }
                ++result.draws;
                break;
            }
            case bridge::Op::kDrawIndirect: {
                const capture::ResourceSnapshot* arguments = frame.FindResource(command.resource);
                if (arguments == nullptr) {
                    result.unsupported.push_back("an indirect draw names no argument buffer");
                    result.complete = false;
                    break;
                }
                for (std::uint32_t index = 0; index < command.draw_count; ++index) {
                    const std::uint64_t at =
                        command.offset + static_cast<std::uint64_t>(index) * command.stride;
                    const std::uint32_t vertex_count = ReadU32(arguments->bytes, at);
                    const std::uint32_t instance_count = ReadU32(arguments->bytes, at + 4);
                    // A non-indexed draw has no index buffer of its own, so the
                    // reference model reads the frame's index buffer as a
                    // straight vertex list: the count still drives the work.
                    timing.pixels_written += DrawIndexed(&machine, vertex_count, instance_count, 0, 0,
                                                         command.sequence);
                }
                ++result.draws;
                break;
            }
            case bridge::Op::kDispatch:
            case bridge::Op::kDispatchIndirect: {
                std::uint32_t groups[3] = {command.groups[0], command.groups[1], command.groups[2]};
                std::uint32_t commands = 1;
                if (command.op == bridge::Op::kDispatchIndirect) {
                    const capture::ResourceSnapshot* arguments = frame.FindResource(command.resource);
                    if (arguments == nullptr) {
                        result.unsupported.push_back("an indirect dispatch names no argument buffer");
                        result.complete = false;
                        break;
                    }
                    groups[0] = ReadU32(arguments->bytes, command.offset);
                    groups[1] = ReadU32(arguments->bytes, command.offset + 4);
                    groups[2] = ReadU32(arguments->bytes, command.offset + 8);
                    commands = command.draw_count == 0 ? 1u : command.draw_count;
                }
                std::uint32_t multiplier = 3;
                std::uint32_t addend = 7;
                if (machine.pipeline != nullptr) {
                    ComputeShade(static_cast<std::uint32_t>(machine.pipeline->shaders.compute_digest % 256),
                                 &multiplier, &addend);
                }
                const bool empty = groups[0] == 0 && groups[1] == 0 && groups[2] == 0;
                if (!empty) {
                    for (std::uint32_t index = 0; index < commands; ++index) {
                        RunCompute(&machine, multiplier, addend);
                    }
                }
                ++result.dispatches;
                break;
            }
            case bridge::Op::kDrawMeshTasks:
                timing.pixels_written = DrawMesh(&machine, command.sequence);
                ++result.draws;
                break;
            case bridge::Op::kCopyBuffer:
                CopyBuffer(&machine, command.resource, command.offset, command.resource_destination,
                           command.destination_offset, command.size);
                break;
        }
        const auto finished = Clock::now();
        timing.microseconds =
            std::chrono::duration<double, std::micro>(finished - started).count();
        result.timings.push_back(std::move(timing));
    }

    result.framebuffer = machine.color;
    result.framebuffer_hash = HashBytes(result.framebuffer.data(),
                                        result.framebuffer.size() * sizeof(std::uint32_t));
    // Every buffer the frame carries is folded in, in the frame's order, so a
    // dispatch's result and a copy's destination are both compared.
    for (const std::vector<std::uint8_t>& buffer : machine.buffers) {
        const std::uint64_t hash = HashBytes(buffer.data(), buffer.size());
        result.storage_hash =
            result.storage_hash == 0 ? hash : (result.storage_hash * 1099511628211ull) ^ hash;
    }
    if (events != nullptr) *events = machine.events;
    return result;
}

}  // namespace

std::uint64_t HashBytes(const void* data, std::size_t size) {
    // FNV-1a, 64 bit: the basis and the prime are the published ones.
    std::uint64_t hash = 1469598103934665603ull;
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    for (std::size_t index = 0; index < size; ++index) {
        hash ^= static_cast<std::uint64_t>(bytes[index]);
        hash *= 1099511628211ull;
    }
    return hash;
}

void FillWithClear(FrameResult* result, const capture::Frame& frame) {
    result->width = frame.width;
    result->height = frame.height;
    result->framebuffer.assign(static_cast<std::size_t>(frame.width) * frame.height,
                               PackBytes(frame.clear_color));
    result->framebuffer_hash =
        HashBytes(result->framebuffer.data(), result->framebuffer.size() * sizeof(std::uint32_t));
}

FrameResult Replay(const capture::Frame& frame, const bridge::Features& features) {
    return ReplayInternal(frame, features, Options{}, nullptr);
}

std::vector<PixelEvent> PixelHistory(const capture::Frame& frame, std::uint32_t x, std::uint32_t y,
                                     const bridge::Features& features) {
    std::vector<PixelEvent> events;
    if (x >= frame.width || y >= frame.height) return events;
    Options options;
    options.watch = true;
    options.watch_x = x;
    options.watch_y = y;
    ReplayInternal(frame, features, options, &events);
    return events;
}

ShaderSwapDiff CompareShaderSwap(const capture::Frame& frame, ShaderStage stage,
                                 std::uint64_t swapped_digest, const bridge::Features& features) {
    ShaderSwapDiff diff;
    const FrameResult reference = Replay(frame, features);
    diff.reference_hash = reference.framebuffer_hash;

    // The capture is copied, and only the pipelines the stage belongs to are
    // touched, so the swap compares one variant and not a different frame.
    capture::Frame swapped = frame;
    for (capture::PipelineSnapshot& pipeline : swapped.pipelines) {
        switch (stage) {
            case ShaderStage::kVertex:
                if (pipeline.shaders.vertex_digest != 0) {
                    pipeline.shaders.vertex_digest = swapped_digest;
                }
                break;
            case ShaderStage::kPixel:
                if (pipeline.shaders.pixel_digest != 0) {
                    pipeline.shaders.pixel_digest = swapped_digest;
                }
                break;
            case ShaderStage::kCompute:
                if (pipeline.shaders.compute_digest != 0) {
                    pipeline.shaders.compute_digest = swapped_digest;
                }
                break;
        }
    }
    const FrameResult swapped_result = Replay(swapped, features);
    diff.swapped_hash = swapped_result.framebuffer_hash;
    for (std::size_t texel = 0; texel < reference.framebuffer.size(); ++texel) {
        if (reference.framebuffer[texel] == swapped_result.framebuffer[texel]) continue;
        if (diff.differing_pixels == 0) {
            diff.first_differing_texel = static_cast<std::uint32_t>(texel);
        }
        ++diff.differing_pixels;
    }
    diff.identical = diff.differing_pixels == 0;
    return diff;
}

}  // namespace blackwall::gpu::replay
