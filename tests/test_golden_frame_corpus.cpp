// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #854 and #1117: the synthetic golden frame corpus.
//
// Synthetic scenes are rendered through the d3d12_xs synthetic device and each
// is compared against the committed manifest and PPM fixtures under
// tests/fixtures/golden:
//
//   * clear-textured-raster: a known clear colour plus a rasterised triangle
//     whose pixel shader draws a procedural checker and gradient;
//   * compute-readback: a compute dispatch writing a deterministic RGBA8
//     gradient into a UAV that is read back to the CPU;
//   * srgb-linear-clear: a linear clear and a linear pixel shader written to an
//     R8G8B8A8_UNORM_SRGB render target (issue #1117);
//   * msaa4-resolve: a 4x MSAA render target resolved to one sample (issue
//     #1117), marked adapter=discrete in the manifest and skipped on WARP;
//   * hdr10-pq-readback: a compute dispatch writing 16-bit PQ code values, read
//     back into a 16-bit PPM (maxval 65535) fixture (issue #1117).
//
// A host with no D3D12 adapter (hardware or WARP) reports the CTest skip line
// and exits 77 through tests/skip_report.h. An entry marked adapter=discrete
// is reported through ReportSkippedPart on the software adapter. Run with
// `--regenerate` to rewrite the fixtures and manifest hashes from a fresh
// render, and with `--hardware` to request the discrete adapter instead of
// WARP.

#include "skip_report.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <d3d12.h>
#endif

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4201)  // anonymous structs and unions in the GDK ABI headers
#endif
#include "blackwall/gpu/d3d12_xs_abi.h"
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
#include "blackwall/gpu/shader_ir.h"
#include "sx_check.h"

namespace {

constexpr int kRasterWidth = 64;
constexpr int kRasterHeight = 64;
constexpr int kComputeWidth = 16;
constexpr int kComputeHeight = 16;
constexpr int kSrgbWidth = 32;
constexpr int kSrgbHeight = 32;
constexpr int kMsaaWidth = 32;
constexpr int kMsaaHeight = 32;
constexpr int kHdrWidth = 8;
constexpr int kHdrHeight = 8;

constexpr const char* kRasterVertexSource = R"(
struct VSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
VSOut main(uint vid : SV_VertexID) {
    float2 p[3] = { float2(-0.90f, -0.90f), float2(0.90f, -0.90f), float2(0.00f, 0.90f) };
    VSOut o;
    o.pos = float4(p[vid], 0.0f, 1.0f);
    o.uv = float2((p[vid].x + 1.0f) * 0.5f, 1.0f - (p[vid].y + 1.0f) * 0.5f);
    return o;
}
)";

constexpr const char* kRasterPixelSource = R"(
struct PSIn { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
float4 main(PSIn i) : SV_TARGET {
    float2 cell = floor(i.uv * 8.0f);
    float check = fmod(abs(cell.x) + abs(cell.y), 2.0f);
    float3 a = float3(0.86f, 0.30f, 0.12f);
    float3 b = float3(0.12f, 0.52f, 0.84f);
    float3 col = lerp(a, b, check);
    col *= 0.75f + 0.25f * frac(i.uv.x * 4.0f);
    return float4(col, 1.0f);
}
)";

constexpr const char* kComputeSource = R"(
RWByteAddressBuffer OutBuf : register(u0);
[numthreads(16, 16, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    uint index = tid.y * 16u + tid.x;
    uint r = (tid.x * 16u) & 255u;
    uint g = (tid.y * 16u) & 255u;
    uint b = ((tid.x ^ tid.y) * 17u) & 255u;
    OutBuf.Store(index * 4u, r | (g << 8) | (b << 16) | (0xFFu << 24));
}
)";

// Linear values written to an sRGB target: the hardware encodes them, so the
// fixture bytes differ from the shader's linear inputs.
constexpr const char* kSrgbPixelSource = R"(
struct PSIn { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
float4 main(PSIn i) : SV_TARGET {
    float3 a = float3(0.02f, 0.18f, 0.50f);
    float3 b = float3(0.85f, 0.62f, 0.10f);
    float t = saturate((i.uv.x + i.uv.y) * 0.5f);
    return float4(lerp(a, b, t), 1.0f);
}
)";

// A diagonal gradient drawn into a 4x MSAA target and resolved to one sample.
constexpr const char* kMsaaPixelSource = R"(
struct PSIn { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
float4 main(PSIn i) : SV_TARGET {
    float3 a = float3(0.10f, 0.40f, 0.80f);
    float3 b = float3(0.90f, 0.35f, 0.15f);
    float t = saturate(i.uv.x * 0.65f + i.uv.y * 0.35f);
    return float4(lerp(a, b, t), 1.0f);
}
)";

// HDR10 PQ (ST 2084) code values written as three 16-bit samples per pixel,
// packed into two 32-bit words (R | G << 16 and B).
constexpr const char* kHdr10PqSource = R"(
RWByteAddressBuffer OutBuf : register(u0);
float PqOetf(float linear_value) {
    const float m1 = 0.1593017578125f;
    const float m2 = 78.84375f;
    const float c1 = 0.8359375f;
    const float c2 = 18.8515625f;
    const float c3 = 18.6875f;
    float lm = pow(max(linear_value, 0.0f), m1);
    return pow((c1 + c2 * lm) / (1.0f + c3 * lm), m2);
}
[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    uint index = tid.y * 8u + tid.x;
    float x = (float(tid.x) + 0.5f) / 8.0f;
    float y = (float(tid.y) + 0.5f) / 8.0f;
    float lr = x * x;
    float lg = (x + y) * 0.5f;
    float lb = (1.0f - y) * (1.0f - y);
    uint r = uint(clamp(PqOetf(lr), 0.0f, 1.0f) * 65535.0f + 0.5f);
    uint g = uint(clamp(PqOetf(lg), 0.0f, 1.0f) * 65535.0f + 0.5f);
    uint b = uint(clamp(PqOetf(lb), 0.0f, 1.0f) * 65535.0f + 0.5f);
    OutBuf.Store(index * 8u, r | (g << 16));
    OutBuf.Store(index * 8u + 4u, b);
}
)";

struct Image {
    int width = 0;
    int height = 0;
    int maxval = 255;
    std::vector<uint8_t> rgb;
    std::vector<uint16_t> rgb16;
};

struct Entry {
    std::string id;
    std::string file;
    std::string rule;
    std::string adapter = "any";
    int width = 0;
    int height = 0;
    int maxval = 255;
    int max_channel_delta = 0;
    double max_differing_fraction = 0.0;
    uint64_t hash = 0;
};

std::uint64_t Fnv1a64(const std::vector<uint8_t>& bytes) {
    std::uint64_t hash = 14695981039346656037ull;
    for (const std::uint8_t byte : bytes) {
        hash ^= byte;
        hash *= 1099511628211ull;
    }
    return hash;
}

std::string FormatHash(std::uint64_t hash) {
    char buffer[32] = {};
    std::snprintf(buffer, sizeof(buffer), "0x%016llx", static_cast<unsigned long long>(hash));
    return std::string(buffer);
}

// The hash is the FNV-1a of the pixel sample bytes in row-major order: one byte
// per channel at maxval 255, big-endian two bytes per channel at maxval 65535.
std::uint64_t ImageHash(const Image& image) {
    if (image.maxval == 255) {
        return Fnv1a64(image.rgb);
    }
    std::vector<uint8_t> bytes;
    bytes.reserve(image.rgb16.size() * 2u);
    for (const uint16_t sample : image.rgb16) {
        bytes.push_back(static_cast<uint8_t>(sample >> 8));
        bytes.push_back(static_cast<uint8_t>(sample & 0xFFu));
    }
    return Fnv1a64(bytes);
}

// Reads an RGB PPM, P3 text or P6 binary, at maxval 255 or 65535. The shim
// writes the raster scenes as P6 at 8 bits and the committed fixtures are P3.
bool ReadPpm(const std::filesystem::path& path, Image& out, std::string& error) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        error = "cannot open " + path.string();
        return false;
    }
    std::vector<uint8_t> data((std::istreambuf_iterator<char>(input)),
                              std::istreambuf_iterator<char>());
    std::size_t offset = 0;
    auto next_token = [&](std::string& token) -> bool {
        const std::size_t size = data.size();
        while (offset < size) {
            const uint8_t byte = data[offset];
            if (byte == ' ' || byte == '\t' || byte == '\r' || byte == '\n') {
                ++offset;
            } else if (byte == '#') {
                while (offset < size && data[offset] != '\r' && data[offset] != '\n') ++offset;
            } else {
                break;
            }
        }
        const std::size_t start = offset;
        while (offset < size && data[offset] != ' ' && data[offset] != '\t' &&
               data[offset] != '\r' && data[offset] != '\n' && data[offset] != '#') {
            ++offset;
        }
        if (start == offset) return false;
        token.assign(reinterpret_cast<const char*>(data.data() + start), offset - start);
        return true;
    };
    std::string magic;
    std::string width_text;
    std::string height_text;
    std::string maxval_text;
    if (!next_token(magic) || !next_token(width_text) || !next_token(height_text) ||
        !next_token(maxval_text)) {
        error = path.string() + ": truncated PPM header";
        return false;
    }
    if (magic != "P3" && magic != "P6") {
        error = path.string() + ": unsupported PPM magic " + magic;
        return false;
    }
    out.width = std::atoi(width_text.c_str());
    out.height = std::atoi(height_text.c_str());
    out.maxval = std::atoi(maxval_text.c_str());
    if (out.width <= 0 || out.height <= 0 ||
        (out.maxval != 255 && out.maxval != 65535)) {
        error = path.string() + ": unsupported PPM dimensions or maxval";
        return false;
    }
    const std::size_t count = static_cast<std::size_t>(out.width) * out.height * 3u;
    const std::size_t sample_bytes = out.maxval == 255 ? 1u : 2u;
    out.rgb.clear();
    out.rgb16.clear();
    out.rgb.reserve(sample_bytes == 1u ? count : 0u);
    out.rgb16.reserve(sample_bytes == 2u ? count : 0u);
    if (magic == "P6") {
        if (offset >= data.size() || (data[offset] != ' ' && data[offset] != '\t' &&
                                       data[offset] != '\r' && data[offset] != '\n')) {
            error = path.string() + ": P6 header has no whitespace before the pixels";
            return false;
        }
        ++offset;
        const std::size_t bytes = count * sample_bytes;
        if (data.size() - offset < bytes) {
            error = path.string() + ": P6 pixel data is short";
            return false;
        }
        if (sample_bytes == 1u) {
            out.rgb.assign(data.begin() + static_cast<std::ptrdiff_t>(offset),
                           data.begin() + static_cast<std::ptrdiff_t>(offset + bytes));
        } else {
            for (std::size_t sample = 0; sample < count; ++sample) {
                const std::size_t at = offset + sample * 2u;
                out.rgb16.push_back(static_cast<uint16_t>(
                    (static_cast<uint16_t>(data[at]) << 8) | data[at + 1u]));
            }
        }
    } else if (sample_bytes == 1u) {
        while (out.rgb.size() < count) {
            std::string token;
            if (!next_token(token)) {
                error = path.string() + ": P3 pixel data is short";
                return false;
            }
            const int value = std::atoi(token.c_str());
            if (value < 0 || value > 255) {
                error = path.string() + ": P3 value outside 0..255";
                return false;
            }
            out.rgb.push_back(static_cast<uint8_t>(value));
        }
    } else {
        while (out.rgb16.size() < count) {
            std::string token;
            if (!next_token(token)) {
                error = path.string() + ": P3 pixel data is short";
                return false;
            }
            const long value = std::strtol(token.c_str(), nullptr, 10);
            if (value < 0 || value > 65535) {
                error = path.string() + ": P3 value outside 0..65535";
                return false;
            }
            out.rgb16.push_back(static_cast<uint16_t>(value));
        }
    }
    return true;
}

bool WritePpm3(const std::filesystem::path& path, const Image& image, std::string& error) {
    std::ofstream output(path, std::ios::binary);
    if (!output) {
        error = "cannot write " + path.string();
        return false;
    }
    const int maxval = image.maxval == 255 ? 255 : 65535;
    output << "P3\n" << image.width << " " << image.height << "\n" << maxval << "\n";
    for (int y = 0; y < image.height; ++y) {
        for (int x = 0; x < image.width * 3; ++x) {
            if (x != 0) output << ' ';
            const std::size_t index = static_cast<std::size_t>(y) * static_cast<std::size_t>(image.width) * 3u +
                                      static_cast<std::size_t>(x);
            if (maxval == 255) {
                output << static_cast<int>(image.rgb[index]);
            } else {
                output << static_cast<int>(image.rgb16[index]);
            }
        }
        output << '\n';
    }
    return output.good();
}

bool ParseManifestLine(const std::string& line, Entry& entry) {
    const std::size_t reason_at = line.find("reason=");
    const std::string fields = reason_at == std::string::npos ? line : line.substr(0, reason_at);
    std::istringstream stream(fields);
    std::string token;
    if (!(stream >> token) || token != "image") return false;
    while (stream >> token) {
        const std::size_t equals = token.find('=');
        if (equals == std::string::npos) continue;
        const std::string key = token.substr(0, equals);
        const std::string value = token.substr(equals + 1);
        if (key == "id") entry.id = value;
        else if (key == "file") entry.file = value;
        else if (key == "rule") entry.rule = value;
        else if (key == "adapter") entry.adapter = value;
        else if (key == "width") entry.width = std::atoi(value.c_str());
        else if (key == "height") entry.height = std::atoi(value.c_str());
        else if (key == "maxval") entry.maxval = std::atoi(value.c_str());
        else if (key == "max_channel_delta") entry.max_channel_delta = std::atoi(value.c_str());
        else if (key == "max_differing_fraction") entry.max_differing_fraction = std::atof(value.c_str());
        else if (key == "hash") entry.hash = std::strtoull(value.c_str(), nullptr, 0);
    }
    return !entry.id.empty() && !entry.file.empty() && !entry.rule.empty();
}

bool ReadManifest(const std::filesystem::path& path, std::vector<Entry>& entries,
                  std::vector<std::string>& lines, std::string& error) {
    std::ifstream input(path);
    if (!input) {
        error = "cannot open " + path.string();
        return false;
    }
    std::string line;
    bool header_seen = false;
    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
        if (!header_seen) {
            if (line.rfind("blackwall-golden 1", 0) != 0) {
                error = path.string() + ": missing blackwall-golden 1 header";
                return false;
            }
            header_seen = true;
            continue;
        }
        if (line.empty() || line[0] == '#') continue;
        if (line.rfind("image ", 0) == 0) {
            Entry entry;
            if (!ParseManifestLine(line, entry)) {
                error = path.string() + ": malformed image line";
                return false;
            }
            entries.push_back(entry);
        }
    }
    if (!header_seen || entries.empty()) {
        error = path.string() + ": no image entries";
        return false;
    }
    return true;
}

struct CompareResult {
    bool ok = false;
    unsigned long long differing_pixels = 0;
    int max_channel_delta = 0;
    double differing_fraction = 0.0;
    std::string message;
};

CompareResult CompareImages(const Image& actual, const Image& golden, const Entry& entry) {
    CompareResult result;
    const std::size_t total = static_cast<std::size_t>(golden.width) * static_cast<std::size_t>(golden.height);
    if (actual.width != golden.width || actual.height != golden.height) {
        result.differing_pixels = total;
        result.max_channel_delta = golden.maxval;
        result.differing_fraction = 1.0;
        result.message = "FAIL " + entry.file + ": dimension mismatch";
        return result;
    }
    if (actual.maxval != golden.maxval) {
        result.differing_pixels = total;
        result.max_channel_delta = golden.maxval;
        result.differing_fraction = 1.0;
        result.message = "FAIL " + entry.file + ": sample depth mismatch";
        return result;
    }
    const int allowed_delta = entry.rule == "exact" ? 0 : entry.max_channel_delta;
    std::size_t differing = 0;
    int max_delta = 0;
    for (std::size_t pixel = 0; pixel < total; ++pixel) {
        int pixel_delta = 0;
        for (int channel = 0; channel < 3; ++channel) {
            const std::size_t index = pixel * 3u + static_cast<std::size_t>(channel);
            int delta = 0;
            if (golden.maxval == 255) {
                delta = std::abs(static_cast<int>(actual.rgb[index]) -
                                 static_cast<int>(golden.rgb[index]));
            } else {
                delta = std::abs(static_cast<int>(actual.rgb16[index]) -
                                 static_cast<int>(golden.rgb16[index]));
            }
            if (delta > pixel_delta) pixel_delta = delta;
        }
        if (pixel_delta > max_delta) max_delta = pixel_delta;
        if (pixel_delta > 0) ++differing;
    }
    result.differing_pixels = differing;
    result.max_channel_delta = max_delta;
    result.differing_fraction = total ? static_cast<double>(differing) / static_cast<double>(total) : 0.0;
    if (entry.rule == "exact") {
        result.ok = differing == 0;
    } else {
        result.ok = max_delta <= allowed_delta && result.differing_fraction <= entry.max_differing_fraction;
    }
    char buffer[256] = {};
    std::snprintf(buffer, sizeof(buffer),
                  " differing_pixels=%llu max_channel_delta=%d differing_fraction=%.4f",
                  result.differing_pixels, result.max_channel_delta, result.differing_fraction);
    result.message = std::string(result.ok ? "PASS " : "FAIL ") + entry.file + ":" + buffer;
    return result;
}

bool RenderRasterScene(uint64_t device, uint32_t width, uint32_t height, uint32_t rtv_format,
                       uint32_t sample_count, const char* vs_source, const char* ps_source,
                       const char* temp_name, Image& out, std::string& error) {
    std::vector<uint8_t> vertex;
    std::vector<uint8_t> pixel;
    if (!blackwall::CompileHlslToDxbc(vs_source, "main", "vs_5_0", vertex).ok() ||
        !blackwall::CompileHlslToDxbc(ps_source, "main", "ps_5_0", pixel).ok()) {
        error = std::string(temp_name) + ": raster shaders did not compile";
        return false;
    }
    D3D12XBOX_ROOT_SIGNATURE_DESC rs_desc{};
    uint64_t root = 0;
    SX_REQUIRE(D3D12XboxCreateRootSignature(device, &rs_desc, &root) == 0);
    D3D12XBOX_GRAPHICS_PSO_DESC pso_desc{};
    pso_desc.RootSignatureHandle = root;
    pso_desc.VS = {vertex.data(), vertex.size()};
    pso_desc.PS = {pixel.data(), pixel.size()};
    pso_desc.RtvFormat = rtv_format;
    pso_desc.SampleCount = sample_count;
    uint64_t pso = 0;
    const int32_t created = D3D12XboxCreateGraphicsPipelineState(device, &pso_desc, &pso);
    if (created != 0) {
        D3D12XboxDestroyRootSignature(device, root);
        error = std::string(temp_name) + ": raster pipeline state was refused";
        return false;
    }
    const std::filesystem::path temp =
        std::filesystem::path(BLACKWALL_BINARY_DIR) / temp_name;
    uint64_t pixel_hash = 0;
    const int32_t drawn = D3D12XboxRenderWithPipelineState(
        device, pso, width, height, 3, temp.string().c_str(), &pixel_hash);
    D3D12XboxDestroyPipelineState(device, pso);
    D3D12XboxDestroyRootSignature(device, root);
    if (drawn != 0) {
        error = std::string(temp_name) + ": raster frame was not drawn";
        return false;
    }
    const bool read = ReadPpm(temp, out, error);
    std::error_code ignored;
    std::filesystem::remove(temp, ignored);
    if (!read) return false;
    if (out.width != static_cast<int>(width) || out.height != static_cast<int>(height)) {
        error = std::string(temp_name) + ": raster frame has unexpected dimensions";
        return false;
    }
    return true;
}

bool RenderRaster(uint64_t device, Image& out, std::string& error) {
    return RenderRasterScene(device, kRasterWidth, kRasterHeight, 28u, 1u, kRasterVertexSource,
                             kRasterPixelSource, "test_golden_frame_corpus_raster.ppm", out,
                             error);
}

bool RenderSrgbRaster(uint64_t device, Image& out, std::string& error) {
    return RenderRasterScene(device, kSrgbWidth, kSrgbHeight, 29u, 1u, kRasterVertexSource,
                             kSrgbPixelSource, "test_golden_frame_corpus_srgb.ppm", out,
                             error);
}

bool RenderMsaa4Resolve(uint64_t device, Image& out, std::string& error) {
    return RenderRasterScene(device, kMsaaWidth, kMsaaHeight, 28u, 4u, kRasterVertexSource,
                             kMsaaPixelSource, "test_golden_frame_corpus_msaa.ppm", out,
                             error);
}

bool RenderCompute(uint64_t device, Image& out, std::string& error) {
    std::vector<uint8_t> shader;
    if (!blackwall::CompileHlslToDxbc(kComputeSource, "main", "cs_5_0", shader).ok()) {
        error = "compute shader did not compile";
        return false;
    }
    D3D12XBOX_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.NumUavs = 1;
    uint64_t root = 0;
    SX_REQUIRE(D3D12XboxCreateRootSignature(device, &rs_desc, &root) == 0);
    D3D12XBOX_COMPUTE_PSO_DESC pso_desc{};
    pso_desc.RootSignatureHandle = root;
    pso_desc.CS = {shader.data(), shader.size()};
    uint64_t pso = 0;
    const int32_t created = D3D12XboxCreateComputePipelineState(device, &pso_desc, &pso);
    if (created != 0) {
        D3D12XboxDestroyRootSignature(device, root);
        error = "compute pipeline state was refused";
        return false;
    }
    const std::uint32_t byte_count = static_cast<std::uint32_t>(kComputeWidth * kComputeHeight * 4);
    std::vector<uint8_t> readback(byte_count, 0);
    const int32_t ran = D3D12XboxDispatchCompute(device, pso, 1, 1, 1, nullptr, 0,
                                                 readback.data(), byte_count);
    D3D12XboxDestroyPipelineState(device, pso);
    D3D12XboxDestroyRootSignature(device, root);
    if (ran != 0) {
        error = "compute dispatch failed";
        return false;
    }
    out.maxval = 255;
    out.width = kComputeWidth;
    out.height = kComputeHeight;
    out.rgb.resize(static_cast<std::size_t>(kComputeWidth) * kComputeHeight * 3u);
    for (int pixel = 0; pixel < kComputeWidth * kComputeHeight; ++pixel) {
        out.rgb[static_cast<std::size_t>(pixel) * 3u + 0] = readback[static_cast<std::size_t>(pixel) * 4u + 0];
        out.rgb[static_cast<std::size_t>(pixel) * 3u + 1] = readback[static_cast<std::size_t>(pixel) * 4u + 1];
        out.rgb[static_cast<std::size_t>(pixel) * 3u + 2] = readback[static_cast<std::size_t>(pixel) * 4u + 2];
    }
    return true;
}

bool RenderHdr10PqCompute(uint64_t device, Image& out, std::string& error) {
    std::vector<uint8_t> shader;
    if (!blackwall::CompileHlslToDxbc(kHdr10PqSource, "main", "cs_5_0", shader).ok()) {
        error = "HDR10 PQ shader did not compile";
        return false;
    }
    D3D12XBOX_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.NumUavs = 1;
    uint64_t root = 0;
    SX_REQUIRE(D3D12XboxCreateRootSignature(device, &rs_desc, &root) == 0);
    D3D12XBOX_COMPUTE_PSO_DESC pso_desc{};
    pso_desc.RootSignatureHandle = root;
    pso_desc.CS = {shader.data(), shader.size()};
    uint64_t pso = 0;
    const int32_t created = D3D12XboxCreateComputePipelineState(device, &pso_desc, &pso);
    if (created != 0) {
        D3D12XboxDestroyRootSignature(device, root);
        error = "HDR10 PQ pipeline state was refused";
        return false;
    }
    const std::uint32_t byte_count =
        static_cast<std::uint32_t>(kHdrWidth * kHdrHeight * 8);
    std::vector<uint8_t> readback(byte_count, 0);
    const int32_t ran = D3D12XboxDispatchCompute(device, pso, 1, 1, 1, nullptr, 0,
                                                 readback.data(), byte_count);
    D3D12XboxDestroyPipelineState(device, pso);
    D3D12XboxDestroyRootSignature(device, root);
    if (ran != 0) {
        error = "HDR10 PQ compute dispatch failed";
        return false;
    }
    out.maxval = 65535;
    out.width = kHdrWidth;
    out.height = kHdrHeight;
    out.rgb16.resize(static_cast<std::size_t>(kHdrWidth) * kHdrHeight * 3u);
    for (int pixel = 0; pixel < kHdrWidth * kHdrHeight; ++pixel) {
        std::uint32_t word0 = 0;
        std::uint32_t word1 = 0;
        std::memcpy(&word0, readback.data() + static_cast<std::size_t>(pixel) * 8u, 4u);
        std::memcpy(&word1, readback.data() + static_cast<std::size_t>(pixel) * 8u + 4u, 4u);
        out.rgb16[static_cast<std::size_t>(pixel) * 3u + 0] =
            static_cast<uint16_t>(word0 & 0xFFFFu);
        out.rgb16[static_cast<std::size_t>(pixel) * 3u + 1] =
            static_cast<uint16_t>((word0 >> 16) & 0xFFFFu);
        out.rgb16[static_cast<std::size_t>(pixel) * 3u + 2] =
            static_cast<uint16_t>(word1 & 0xFFFFu);
    }
    return true;
}

const Image* FindImage(const std::string& id, const std::map<std::string, Image>& images) {
    const auto it = images.find(id);
    return it == images.end() ? nullptr : &it->second;
}

}  // namespace

int main(int argc, char** argv) {
#if !defined(_WIN32)
    (void)argc;
    (void)argv;
    return blackwall::test::ReportSkip("test_golden_frame_corpus", "not a Windows host");
#else
    bool regenerate = false;
    bool hardware = false;
    for (int index = 1; index < argc; ++index) {
        if (std::strcmp(argv[index], "--regenerate") == 0) {
            regenerate = true;
        } else if (std::strcmp(argv[index], "--hardware") == 0) {
            hardware = true;
        } else {
            std::fprintf(stderr, "usage: test_golden_frame_corpus [--regenerate] [--hardware]\n");
            return 2;
        }
    }

    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = hardware ? 0u : 1u;
    uint64_t device = 0;
    if (D3D12XboxCreateSyntheticDevice(&params, &device) != 0) {
        return blackwall::test::ReportSkip("test_golden_frame_corpus",
                                           "no D3D12 adapter (hardware or WARP) available");
    }
    void* native = nullptr;
    if (D3D12XboxGetNativeDevice(device, &native) != 0 || native == nullptr) {
        D3D12XboxDestroyDevice(device);
        return blackwall::test::ReportSkip("test_golden_frame_corpus",
                                           "no D3D12 adapter (hardware or WARP) available");
    }
    static_cast<ID3D12Device*>(native)->Release();

    D3D12XBOX_CAPABILITIES caps{};
    bool is_warp = true;
    if (D3D12XboxQueryCapabilities(device, &caps) == 0) {
        is_warp = caps.IsWarpAdapter != 0;
    }

    const std::filesystem::path fixtures =
        std::filesystem::path(BLACKWALL_SOURCE_DIR) / "tests" / "fixtures" / "golden";
    const std::filesystem::path manifest_path = fixtures / "manifest.txt";
    std::vector<Entry> entries;
    std::vector<std::string> manifest_lines;
    std::string error;
    if (!ReadManifest(manifest_path, entries, manifest_lines, error)) {
        D3D12XboxDestroyDevice(device);
        std::fprintf(stderr, "test_golden_frame_corpus: %s\n", error.c_str());
        return 1;
    }

    std::map<std::string, Image> images;
    Image raster;
    Image compute;
    Image srgb;
    Image msaa;
    Image hdr;
    bool rendered = RenderRaster(device, raster, error) &&
                    RenderCompute(device, compute, error) &&
                    RenderSrgbRaster(device, srgb, error) &&
                    RenderMsaa4Resolve(device, msaa, error) &&
                    RenderHdr10PqCompute(device, hdr, error);
    D3D12XboxDestroyDevice(device);
    if (!rendered) {
        std::fprintf(stderr, "test_golden_frame_corpus: %s\n", error.c_str());
        return 1;
    }
    images.emplace("clear-textured-raster", std::move(raster));
    images.emplace("compute-readback", std::move(compute));
    images.emplace("srgb-linear-clear", std::move(srgb));
    images.emplace("msaa4-resolve", std::move(msaa));
    images.emplace("hdr10-pq-readback", std::move(hdr));

    if (regenerate) {
        for (const Entry& entry : entries) {
            if (entry.adapter == "discrete" && is_warp) {
                std::printf("SKIPPED %s: needs a discrete adapter\n", entry.file.c_str());
                continue;
            }
            const Image* image = FindImage(entry.id, images);
            if (image == nullptr) {
                std::fprintf(stderr, "test_golden_frame_corpus: no rendered image for %s\n",
                             entry.id.c_str());
                return 1;
            }
            if (!WritePpm3(fixtures / entry.file, *image, error)) {
                std::fprintf(stderr, "test_golden_frame_corpus: %s\n", error.c_str());
                return 1;
            }
            const std::string replacement = FormatHash(ImageHash(*image));
            for (std::string& line : manifest_lines) {
                if (line.rfind("image ", 0) != 0 || line.find("id=" + entry.id + " ") == std::string::npos) {
                    continue;
                }
                const std::size_t hash_at = line.find("hash=");
                if (hash_at == std::string::npos) continue;
                const std::size_t hash_end = line.find(' ', hash_at);
                line = line.substr(0, hash_at + 5) + replacement +
                       (hash_end == std::string::npos ? "" : line.substr(hash_end));
            }
            std::printf("UPDATED %s hash=%s\n", entry.file.c_str(), replacement.c_str());
        }
        std::ofstream output(manifest_path, std::ios::binary);
        if (!output) {
            std::fprintf(stderr, "test_golden_frame_corpus: cannot write manifest\n");
            return 1;
        }
        for (const std::string& line : manifest_lines) output << line << "\n";
        return 0;
    }

    int failures = 0;
    unsigned ran = 0;
    unsigned skipped = 0;
    for (const Entry& entry : entries) {
        if (entry.adapter == "discrete" && is_warp) {
            blackwall::test::ReportSkippedPart("test_golden_frame_corpus", entry.file,
                                               "needs a discrete adapter");
            ++skipped;
            continue;
        }
        const Image* image = FindImage(entry.id, images);
        if (image == nullptr) {
            std::fprintf(stderr, "FAIL %s: no rendered image for id %s\n",
                         entry.file.c_str(), entry.id.c_str());
            ++failures;
            continue;
        }
        Image golden;
        if (!ReadPpm(fixtures / entry.file, golden, error)) {
            std::fprintf(stderr, "FAIL %s: %s\n", entry.file.c_str(), error.c_str());
            ++failures;
            continue;
        }
        if (golden.width != entry.width || golden.height != entry.height) {
            std::fprintf(stderr, "FAIL %s: fixture dimensions do not match the manifest\n",
                         entry.file.c_str());
            ++failures;
            continue;
        }
        if (golden.maxval != entry.maxval) {
            std::fprintf(stderr, "FAIL %s: fixture maxval %d does not match manifest %d\n",
                         entry.file.c_str(), golden.maxval, entry.maxval);
            ++failures;
            continue;
        }
        const std::uint64_t golden_hash = ImageHash(golden);
        if (golden_hash != entry.hash) {
            std::fprintf(stderr, "FAIL %s: fixture hash %s does not match manifest %s\n",
                         entry.file.c_str(), FormatHash(golden_hash).c_str(),
                         FormatHash(entry.hash).c_str());
            ++failures;
            continue;
        }
        const CompareResult result = CompareImages(*image, golden, entry);
        std::printf("%s\n", result.message.c_str());
        ++ran;
        if (!result.ok) ++failures;
    }
    if (skipped != 0u) {
        blackwall::test::ReportSkipSummary("test_golden_frame_corpus", ran, skipped);
    }
    if (failures != 0) {
        std::fprintf(stderr, "test_golden_frame_corpus: %d golden frame(s) failed\n", failures);
        return 1;
    }
    std::printf("test_golden_frame_corpus: all checks passed\n");
    return 0;
#endif
}
