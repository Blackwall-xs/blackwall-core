// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #854: the synthetic golden frame corpus.
//
// Two synthetic scenes are rendered through the d3d12_xs synthetic device on
// the default software-raster adapter (WARP) and each is compared against the
// committed manifest and PPM fixtures under tests/fixtures/golden:
//
//   * clear-textured-raster: a known clear colour plus a rasterised triangle
//     whose pixel shader draws a procedural checker and gradient;
//   * compute-readback: a compute dispatch writing a deterministic RGBA8
//     gradient into a UAV that is read back to the CPU.
//
// A host with no D3D12 adapter (hardware or WARP) reports the CTest skip line
// and exits 77 through tests/skip_report.h. Run with `--regenerate` to rewrite
// the fixtures and the manifest hashes from a fresh render.

#include "skip_report.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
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

struct Image {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> rgb;
};

struct Entry {
    std::string id;
    std::string file;
    std::string rule;
    int width = 0;
    int height = 0;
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

// Reads an 8-bit RGB PPM, P3 text or P6 binary. The shim writes the raster
// scene as P6 and the committed fixtures are P3.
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
    if (out.width <= 0 || out.height <= 0 || std::atoi(maxval_text.c_str()) != 255) {
        error = path.string() + ": unsupported PPM dimensions or maxval";
        return false;
    }
    const std::size_t count = static_cast<std::size_t>(out.width) * out.height * 3u;
    out.rgb.clear();
    out.rgb.reserve(count);
    if (magic == "P6") {
        if (offset >= data.size() || (data[offset] != ' ' && data[offset] != '\t' &&
                                       data[offset] != '\r' && data[offset] != '\n')) {
            error = path.string() + ": P6 header has no whitespace before the pixels";
            return false;
        }
        ++offset;
        if (data.size() - offset < count) {
            error = path.string() + ": P6 pixel data is short";
            return false;
        }
        out.rgb.assign(data.begin() + static_cast<std::ptrdiff_t>(offset),
                       data.begin() + static_cast<std::ptrdiff_t>(offset + count));
    } else {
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
    }
    return true;
}

bool WritePpm3(const std::filesystem::path& path, const Image& image, std::string& error) {
    std::ofstream output(path, std::ios::binary);
    if (!output) {
        error = "cannot write " + path.string();
        return false;
    }
    output << "P3\n" << image.width << " " << image.height << "\n255\n";
    for (int y = 0; y < image.height; ++y) {
        for (int x = 0; x < image.width * 3; ++x) {
            if (x != 0) output << ' ';
            const std::size_t index = static_cast<std::size_t>(y) * static_cast<std::size_t>(image.width) * 3u +
                                      static_cast<std::size_t>(x);
            output << static_cast<int>(image.rgb[index]);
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
        else if (key == "width") entry.width = std::atoi(value.c_str());
        else if (key == "height") entry.height = std::atoi(value.c_str());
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
        result.max_channel_delta = 255;
        result.differing_fraction = 1.0;
        result.message = "FAIL " + entry.file + ": dimension mismatch";
        return result;
    }
    const int allowed_delta = entry.rule == "exact" ? 0 : entry.max_channel_delta;
    std::size_t differing = 0;
    int max_delta = 0;
    for (std::size_t pixel = 0; pixel < total; ++pixel) {
        int pixel_delta = 0;
        for (int channel = 0; channel < 3; ++channel) {
            const std::size_t index = pixel * 3u + static_cast<std::size_t>(channel);
            const int delta = std::abs(static_cast<int>(actual.rgb[index]) -
                                       static_cast<int>(golden.rgb[index]));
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

bool RenderRaster(uint64_t device, Image& out, std::string& error) {
    std::vector<uint8_t> vertex;
    std::vector<uint8_t> pixel;
    if (!blackwall::CompileHlslToDxbc(kRasterVertexSource, "main", "vs_5_0", vertex).ok() ||
        !blackwall::CompileHlslToDxbc(kRasterPixelSource, "main", "ps_5_0", pixel).ok()) {
        error = "raster shaders did not compile";
        return false;
    }
    D3D12XBOX_ROOT_SIGNATURE_DESC rs_desc{};
    uint64_t root = 0;
    SX_REQUIRE(D3D12XboxCreateRootSignature(device, &rs_desc, &root) == 0);
    D3D12XBOX_GRAPHICS_PSO_DESC pso_desc{};
    pso_desc.RootSignatureHandle = root;
    pso_desc.VS = {vertex.data(), vertex.size()};
    pso_desc.PS = {pixel.data(), pixel.size()};
    pso_desc.RtvFormat = 28;  // DXGI_FORMAT_R8G8B8A8_UNORM
    uint64_t pso = 0;
    const int32_t created = D3D12XboxCreateGraphicsPipelineState(device, &pso_desc, &pso);
    if (created != 0) {
        D3D12XboxDestroyRootSignature(device, root);
        error = "raster pipeline state was refused";
        return false;
    }
    const std::filesystem::path temp =
        std::filesystem::path(BLACKWALL_BINARY_DIR) / "test_golden_frame_corpus_raster.ppm";
    uint64_t pixel_hash = 0;
    const int32_t drawn = D3D12XboxRenderWithPipelineState(
        device, pso, kRasterWidth, kRasterHeight, 3, temp.string().c_str(), &pixel_hash);
    D3D12XboxDestroyPipelineState(device, pso);
    D3D12XboxDestroyRootSignature(device, root);
    if (drawn != 0) {
        error = "raster frame was not drawn";
        return false;
    }
    const bool read = ReadPpm(temp, out, error);
    std::error_code ignored;
    std::filesystem::remove(temp, ignored);
    if (!read) return false;
    if (out.width != kRasterWidth || out.height != kRasterHeight) {
        error = "raster frame has unexpected dimensions";
        return false;
    }
    return true;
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

const Image* FindImage(const std::string& id, const Image& raster, const Image& compute) {
    if (id == "clear-textured-raster") return &raster;
    if (id == "compute-readback") return &compute;
    return nullptr;
}

}  // namespace

int main(int argc, char** argv) {
#if !defined(_WIN32)
    (void)argc;
    (void)argv;
    return blackwall::test::ReportSkip("test_golden_frame_corpus", "not a Windows host");
#else
    bool regenerate = false;
    for (int index = 1; index < argc; ++index) {
        if (std::strcmp(argv[index], "--regenerate") == 0) {
            regenerate = true;
        } else {
            std::fprintf(stderr, "usage: test_golden_frame_corpus [--regenerate]\n");
            return 2;
        }
    }

    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = 1;
    params.PreferWarp = 1;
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

    Image raster;
    Image compute;
    std::string error;
    if (!RenderRaster(device, raster, error)) {
        D3D12XboxDestroyDevice(device);
        std::fprintf(stderr, "test_golden_frame_corpus: %s\n", error.c_str());
        return 1;
    }
    if (!RenderCompute(device, compute, error)) {
        D3D12XboxDestroyDevice(device);
        std::fprintf(stderr, "test_golden_frame_corpus: %s\n", error.c_str());
        return 1;
    }
    D3D12XboxDestroyDevice(device);

    const std::filesystem::path fixtures =
        std::filesystem::path(BLACKWALL_SOURCE_DIR) / "tests" / "fixtures" / "golden";
    const std::filesystem::path manifest_path = fixtures / "manifest.txt";
    std::vector<Entry> entries;
    std::vector<std::string> manifest_lines;
    if (!ReadManifest(manifest_path, entries, manifest_lines, error)) {
        std::fprintf(stderr, "test_golden_frame_corpus: %s\n", error.c_str());
        return 1;
    }

    if (regenerate) {
        for (const Entry& entry : entries) {
            const Image* image = FindImage(entry.id, raster, compute);
            if (image == nullptr) {
                std::fprintf(stderr, "test_golden_frame_corpus: no rendered image for %s\n",
                             entry.id.c_str());
                return 1;
            }
            if (!WritePpm3(fixtures / entry.file, *image, error)) {
                std::fprintf(stderr, "test_golden_frame_corpus: %s\n", error.c_str());
                return 1;
            }
            const std::string replacement = FormatHash(Fnv1a64(image->rgb));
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
    for (const Entry& entry : entries) {
        const Image* image = FindImage(entry.id, raster, compute);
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
        const std::uint64_t golden_hash = Fnv1a64(golden.rgb);
        if (golden_hash != entry.hash) {
            std::fprintf(stderr, "FAIL %s: fixture hash %s does not match manifest %s\n",
                         entry.file.c_str(), FormatHash(golden_hash).c_str(),
                         FormatHash(entry.hash).c_str());
            ++failures;
            continue;
        }
        const CompareResult result = CompareImages(*image, golden, entry);
        std::printf("%s\n", result.message.c_str());
        if (!result.ok) ++failures;
    }
    if (failures != 0) {
        std::fprintf(stderr, "test_golden_frame_corpus: %d golden frame(s) failed\n", failures);
        return 1;
    }
    std::printf("test_golden_frame_corpus: all checks passed\n");
    return 0;
#endif
}
