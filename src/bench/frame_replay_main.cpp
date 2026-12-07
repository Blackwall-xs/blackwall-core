// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// `blackwall_frame_capture` - the COM-boundary frame recorder and offline
// replayer as a command.
//
// Two jobs, one binary:
//
//   * record a frame at the boundary and write it as text, so the stream a
//     title (or the synthetic frame the tests use) recorded is a file that can
//     be read, diffed and kept;
//   * replay that file offline - without a title, a device or a driver - and
//     report the framebuffer hash, the per-command cost, the history of one
//     texel, and the difference a swapped shader makes.
//
// Nothing here needs a GPU: the replay runs the reference interpreter of
// `frame_replay.cpp` over the capture's own resource snapshots.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

#include "blackwall/gpu/frame_capture.h"
#include "blackwall/gpu/frame_replay.h"
#include "blackwall/gpu/vulkan_bridge.h"

namespace {

using blackwall::gpu::capture::Frame;
using blackwall::gpu::bridge::Features;

void PrintUsage() {
    std::printf(
        "usage: blackwall_frame_capture [options]\n"
        "\n"
        "  --synthetic                record the synthetic title frame\n"
        "  --capture PATH             read a capture file instead\n"
        "  --write PATH               also write the capture as text\n"
        "  --replay                   replay the frame (the default when a capture is read)\n"
        "  --pixel X,Y                report the history of one texel\n"
        "  --swap-stage STAGE         pixel, vertex or compute: the stage to swap\n"
        "  --swap-digest HEX          the digest the swapped stage runs\n"
        "  --timings                  print every command's cost, not just the summary\n"
        "  --no-mesh                  replay against a device without VK_EXT_mesh_shader\n"
        "  --no-indirect              replay against a device without indirect draws\n"
        "  --no-bindless              replay against a device without descriptor indexing\n"
        "  --json PATH                also write the report as JSON\n"
        "  --quiet                    print only the hash line\n"
        "\n"
        "The replay is a reference interpreter, not a driver: it answers what the\n"
        "recorded command stream does, so two runs of one capture agree on any host.\n");
}

struct Options {
    bool synthetic = false;
    std::string capture_path;
    std::string write_path;
    bool replay = false;
    bool timings = false;
    bool quiet = false;
    bool has_pixel = false;
    std::uint32_t pixel_x = 0;
    std::uint32_t pixel_y = 0;
    bool has_swap = false;
    blackwall::gpu::replay::ShaderStage swap_stage = blackwall::gpu::replay::ShaderStage::kPixel;
    std::uint64_t swap_digest = 0;
    std::string json_path;
    Features features{};
    bool ok = true;
};

bool ParseU64(const std::string& text, std::uint64_t* out) {
    if (text.empty()) return false;
    char* end = nullptr;
    const unsigned long long value = std::strtoull(text.c_str(), &end, 0);
    if (end == text.c_str() || *end != '\0') return false;
    *out = static_cast<std::uint64_t>(value);
    return true;
}

// The value after `--option`: the same argument when it is `--option=value`,
// otherwise the next one.
bool ValueOf(int argc, char** argv, int* index, std::string* out) {
    const std::string argument = argv[*index];
    const std::size_t equals = argument.find('=');
    if (equals != std::string::npos) {
        *out = argument.substr(equals + 1);
        return true;
    }
    if (*index + 1 >= argc) {
        std::fprintf(stderr, "%s needs a value\n", argument.c_str());
        return false;
    }
    ++(*index);
    *out = argv[*index];
    return true;
}

bool ParsePixel(const std::string& text, Options* options) {
    const std::size_t comma = text.find(',');
    if (comma == std::string::npos) return false;
    std::uint64_t x = 0;
    std::uint64_t y = 0;
    if (!ParseU64(text.substr(0, comma), &x) || !ParseU64(text.substr(comma + 1), &y)) return false;
    options->has_pixel = true;
    options->pixel_x = static_cast<std::uint32_t>(x);
    options->pixel_y = static_cast<std::uint32_t>(y);
    return true;
}

bool ParseStage(const std::string& text, blackwall::gpu::replay::ShaderStage* out) {
    if (text == "pixel") {
        *out = blackwall::gpu::replay::ShaderStage::kPixel;
        return true;
    }
    if (text == "vertex") {
        *out = blackwall::gpu::replay::ShaderStage::kVertex;
        return true;
    }
    if (text == "compute") {
        *out = blackwall::gpu::replay::ShaderStage::kCompute;
        return true;
    }
    return false;
}

Options ParseArguments(int argc, char** argv) {
    Options options;
    // The tool replays against a device that has everything the bridge can
    // emit unless a `--no-*` flag says otherwise, so a full capture replays
    // whole by default.
    options.features.mesh_shader = true;
    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        std::string value;
        if (argument == "--help" || argument == "-h") {
            PrintUsage();
            options.ok = false;
            return options;
        }
        if (argument == "--synthetic") {
            options.synthetic = true;
        } else if (argument == "--replay") {
            options.replay = true;
        } else if (argument == "--timings") {
            options.timings = true;
        } else if (argument == "--quiet") {
            options.quiet = true;
        } else if (argument == "--no-mesh") {
            options.features.mesh_shader = false;
        } else if (argument == "--no-indirect") {
            options.features.indirect_draw = false;
        } else if (argument == "--no-bindless") {
            options.features.bindless_descriptor_indexing = false;
        } else if (argument == "--capture" || argument.rfind("--capture=", 0) == 0) {
            if (!ValueOf(argc, argv, &index, &options.capture_path)) {
                options.ok = false;
                return options;
            }
        } else if (argument == "--write" || argument.rfind("--write=", 0) == 0) {
            if (!ValueOf(argc, argv, &index, &options.write_path)) {
                options.ok = false;
                return options;
            }
        } else if (argument == "--json" || argument.rfind("--json=", 0) == 0) {
            if (!ValueOf(argc, argv, &index, &options.json_path)) {
                options.ok = false;
                return options;
            }
        } else if (argument == "--pixel" || argument.rfind("--pixel=", 0) == 0) {
            if (!ValueOf(argc, argv, &index, &value) || !ParsePixel(value, &options)) {
                std::fprintf(stderr, "--pixel wants X,Y\n");
                options.ok = false;
                return options;
            }
        } else if (argument == "--swap-stage" || argument.rfind("--swap-stage=", 0) == 0) {
            if (!ValueOf(argc, argv, &index, &value) || !ParseStage(value, &options.swap_stage)) {
                std::fprintf(stderr, "--swap-stage wants pixel, vertex or compute\n");
                options.ok = false;
                return options;
            }
        } else if (argument == "--swap-digest" || argument.rfind("--swap-digest=", 0) == 0) {
            if (!ValueOf(argc, argv, &index, &value) || !ParseU64(value, &options.swap_digest)) {
                std::fprintf(stderr, "--swap-digest wants a number\n");
                options.ok = false;
                return options;
            }
            options.has_swap = true;
        } else {
            std::fprintf(stderr, "unknown option '%s'\n", argument.c_str());
            options.ok = false;
            return options;
        }
    }
    return options;
}

std::string ReadFile(const std::string& path, bool* ok) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        *ok = false;
        return {};
    }
    std::string text;
    std::filebuf* buffer = file.rdbuf();
    text.resize(static_cast<std::size_t>(buffer->pubseekoff(0, std::ios::end, std::ios::in)));
    buffer->pubseekpos(0, std::ios::in);
    if (!text.empty()) buffer->sgetn(&text[0], static_cast<std::streamsize>(text.size()));
    *ok = true;
    return text;
}

bool WriteFile(const std::string& path, const std::string& text) {
    std::ofstream file(path, std::ios::binary);
    if (!file) return false;
    file.write(text.data(), static_cast<std::streamsize>(text.size()));
    return file.good();
}

std::string EscapeJson(const std::string& text) {
    std::string out;
    for (const char character : text) {
        if (character == '"' || character == '\\') {
            out.push_back('\\');
            out.push_back(character);
        } else if (character == '\n') {
            out.append("\\n");
        } else {
            out.push_back(character);
        }
    }
    return out;
}

const char* StageName(blackwall::gpu::replay::ShaderStage stage) {
    switch (stage) {
        case blackwall::gpu::replay::ShaderStage::kVertex:
            return "vertex";
        case blackwall::gpu::replay::ShaderStage::kPixel:
            return "pixel";
        case blackwall::gpu::replay::ShaderStage::kCompute:
            return "compute";
    }
    return "unknown";
}

}  // namespace

int main(int argc, char** argv) {
    const Options options = ParseArguments(argc, argv);
    if (!options.ok) return 0;
    if (!options.synthetic && options.capture_path.empty()) {
        PrintUsage();
        return 1;
    }

    // --- Record ---
    Frame frame;
    if (options.synthetic) {
        frame = blackwall::gpu::capture::SyntheticTitleFrame();
        if (!options.quiet) {
            std::printf("recorded '%s' %ux%u: %zu pipelines, %zu resources, %zu calls\n",
                        frame.name.c_str(), frame.width, frame.height, frame.pipelines.size(),
                        frame.resources.size(), frame.calls.size());
        }
    } else {
        bool read_ok = false;
        const std::string text = ReadFile(options.capture_path, &read_ok);
        if (!read_ok) {
            std::fprintf(stderr, "cannot read '%s'\n", options.capture_path.c_str());
            return 1;
        }
        std::string error;
        if (!blackwall::gpu::capture::ReadCapture(text, &frame, &error)) {
            std::fprintf(stderr, "'%s' is not a capture: %s\n", options.capture_path.c_str(),
                         error.c_str());
            return 1;
        }
        if (!options.quiet) {
            std::printf("read '%s' %ux%u: %zu pipelines, %zu resources, %zu calls\n",
                        frame.name.c_str(), frame.width, frame.height, frame.pipelines.size(),
                        frame.resources.size(), frame.calls.size());
        }
    }

    if (!options.write_path.empty()) {
        const std::string text = blackwall::gpu::capture::WriteCapture(frame);
        if (!WriteFile(options.write_path, text)) {
            std::fprintf(stderr, "cannot write '%s'\n", options.write_path.c_str());
            return 1;
        }
        if (!options.quiet) {
            std::printf("wrote '%s' (%zu bytes)\n", options.write_path.c_str(), text.size());
        }
    }

    // --- Translate ---
    const blackwall::gpu::bridge::Translation translation =
        blackwall::gpu::bridge::TranslateFrame(frame, options.features);
    if (!options.quiet) {
        std::printf("bridge: %zu Vulkan commands, %zu labels\n", translation.commands.size(),
                    translation.labels.size());
        for (const std::string& note : translation.unsupported) {
            std::printf("bridge: unsupported: %s\n", note.c_str());
        }
    }

    // --- Replay ---
    const bool should_replay = options.replay || options.synthetic || !options.capture_path.empty();
    if (!should_replay) return 0;

    const blackwall::gpu::replay::FrameResult result =
        blackwall::gpu::replay::Replay(frame, options.features);
    std::printf("framebuffer %016llx storage %016llx draws %u dispatches %u complete %s\n",
                static_cast<unsigned long long>(result.framebuffer_hash),
                static_cast<unsigned long long>(result.storage_hash), result.draws,
                result.dispatches, result.complete ? "yes" : "no");

    double total_microseconds = 0.0;
    for (const blackwall::gpu::replay::DrawTiming& timing : result.timings) {
        total_microseconds += timing.microseconds;
    }
    if (!options.quiet) {
        std::printf("replay: %zu commands in %.1f us\n", result.timings.size(),
                    total_microseconds);
        std::printf("replay: %s\n", result.complete ? "every recorded call ran"
                                                    : "some recorded calls could not run");
    }
    if (options.timings) {
        for (const blackwall::gpu::replay::DrawTiming& timing : result.timings) {
            std::printf("  seq %-3u %-20s %8.1f us  %6u texels\n", timing.sequence,
                        timing.label.c_str(), timing.microseconds, timing.pixels_written);
        }
    }

    // --- Pixel history ---
    std::vector<blackwall::gpu::replay::PixelEvent> history;
    if (options.has_pixel) {
        history = blackwall::gpu::replay::PixelHistory(frame, options.pixel_x, options.pixel_y,
                                                       options.features);
        std::printf("pixel (%u,%u): %zu events\n", options.pixel_x, options.pixel_y,
                    history.size());
        for (const blackwall::gpu::replay::PixelEvent& event : history) {
            std::printf("  seq %-3u %-20s pipeline %-2u covered %u depth %u %08x -> %08x\n",
                        event.sequence, event.label.c_str(), event.pipeline, event.covered ? 1u : 0u,
                        event.depth_passed ? 1u : 0u, event.color_before, event.color_after);
        }
    }

    // --- Shader swap ---
    bool has_swap = false;
    blackwall::gpu::replay::ShaderSwapDiff diff{};
    if (options.has_swap) {
        diff = blackwall::gpu::replay::CompareShaderSwap(frame, options.swap_stage,
                                                         options.swap_digest, options.features);
        has_swap = true;
        std::printf("swap %s -> %016llx: %s (%u texels differ, first %u)\n",
                    StageName(options.swap_stage),
                    static_cast<unsigned long long>(options.swap_digest),
                    diff.identical ? "identical" : "differs", diff.differing_pixels,
                    diff.first_differing_texel);
        std::printf("swap hashes: %016llx -> %016llx\n",
                    static_cast<unsigned long long>(diff.reference_hash),
                    static_cast<unsigned long long>(diff.swapped_hash));
    }

    // --- JSON ---
    if (!options.json_path.empty()) {
        std::string json = "{\n";
        json += "  \"frame\": \"" + EscapeJson(frame.name) + "\",\n";
        json += "  \"width\": " + std::to_string(frame.width) + ",\n";
        json += "  \"height\": " + std::to_string(frame.height) + ",\n";
        json += "  \"calls\": " + std::to_string(frame.calls.size()) + ",\n";
        json += "  \"commands\": " + std::to_string(translation.commands.size()) + ",\n";
        json += "  \"framebuffer_hash\": \"" + std::to_string(result.framebuffer_hash) + "\",\n";
        json += "  \"storage_hash\": \"" + std::to_string(result.storage_hash) + "\",\n";
        json += "  \"draws\": " + std::to_string(result.draws) + ",\n";
        json += "  \"dispatches\": " + std::to_string(result.dispatches) + ",\n";
        json += std::string("  \"complete\": ") + (result.complete ? "true" : "false") + ",\n";
        json += "  \"unsupported\": [";
        for (std::size_t index = 0; index < result.unsupported.size(); ++index) {
            if (index > 0) json += ", ";
            json += "\"" + EscapeJson(result.unsupported[index]) + "\"";
        }
        json += "],\n";
        json += "  \"timings\": [";
        for (std::size_t index = 0; index < result.timings.size(); ++index) {
            if (index > 0) json += ", ";
            json += "{\"sequence\": " + std::to_string(result.timings[index].sequence) +
                    ", \"label\": \"" + EscapeJson(result.timings[index].label) +
                    "\", \"microseconds\": " + std::to_string(result.timings[index].microseconds) +
                    ", \"pixels_written\": " +
                    std::to_string(result.timings[index].pixels_written) + "}";
        }
        json += "],\n";
        json += "  \"pixel_history\": [";
        for (std::size_t index = 0; index < history.size(); ++index) {
            if (index > 0) json += ", ";
            json += "{\"sequence\": " + std::to_string(history[index].sequence) +
                    ", \"label\": \"" + EscapeJson(history[index].label) +
                    "\", \"pipeline\": " + std::to_string(history[index].pipeline) +
                    ", \"covered\": " + (history[index].covered ? "true" : "false") +
                    ", \"depth_passed\": " + (history[index].depth_passed ? "true" : "false") +
                    ", \"color_before\": " + std::to_string(history[index].color_before) +
                    ", \"color_after\": " + std::to_string(history[index].color_after) + "}";
        }
        json += "]";
        if (has_swap) {
            json += ",\n  \"swap\": {\"stage\": \"" + std::string(StageName(options.swap_stage)) +
                    "\", \"reference_hash\": \"" + std::to_string(diff.reference_hash) +
                    "\", \"swapped_hash\": \"" + std::to_string(diff.swapped_hash) +
                    "\", \"differing_pixels\": " + std::to_string(diff.differing_pixels) +
                    ", \"first_differing_texel\": " + std::to_string(diff.first_differing_texel) +
                    ", \"identical\": " + (diff.identical ? "true" : "false") + "}";
        }
        json += "\n}\n";
        if (!WriteFile(options.json_path, json)) {
            std::fprintf(stderr, "cannot write '%s'\n", options.json_path.c_str());
            return 1;
        }
        if (!options.quiet) {
            std::printf("wrote '%s'\n", options.json_path.c_str());
        }
    }
    return result.complete ? 0 : 2;
}
