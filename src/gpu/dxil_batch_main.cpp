// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define _CRT_SECURE_NO_WARNINGS

// #356: the offline DXIL batch validator.
//
// The only entry point that runs dxil.dll over a set of lifted modules.  It
// walks a directory of modules the boot dumped (`*-lifted.bin`, the i318 dump
// naming), validates each in one pass, groups the refusals by the class the
// validator's own message names, and writes a capped set of examples per class
// beside the summary so a class can be studied without a boot.
//
// Where the modules come from: a boot under `BLACKWALL_DXIL_DUMP_DIR` writes
// every container the lift produced into that directory (the runtime path no
// longer judges them, so the dump is the batch's input), and a dump taken while
// the runtime validator was still on carries the refused ones under the same
// `-lifted.bin` names.
//
//   blackwall_dxil_batch --dir <dump-dir> [--out <report-dir>] [--cap N]
//   blackwall_dxil_batch --module <file.bin> [--module ...] [--out <dir>]
//   blackwall_dxil_batch --hash-contract [--out <dir>]
//
// `--hash-contract` runs the question the issue leaves open: does the D3D12
// runtime itself refuse a container whose header hash is wrong?  It builds one
// trivial compute module, creates a compute pipeline state from it twice - the
// hash BuildDxbcContainer wrote, and a deliberately wrong one - and states
// which of the two the device accepted.  The answer decides whether the batch
// has to sign what it validates.

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "blackwall/gpu/dxil_batch.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <d3d12.h>

#include "blackwall/gpu/dxbc_linkage.h"
#include "blackwall/gpu/rdna2_lifter.h"
#include "blackwall/gpu/rdna2_native.h"
#endif

namespace dxil = blackwall::dxil;

namespace {

void Usage() {
    std::fprintf(stderr,
                 "usage: blackwall_dxil_batch --dir <dump-dir> [--out <dir>] [--cap N]\n"
                 "       blackwall_dxil_batch --module <file.bin> [--module ...] [--out <dir>]\n"
                 "       blackwall_dxil_batch --hash-contract [--out <dir>]\n"
                 "\n"
                 "  --dir      a boot dump directory; every *-lifted.bin in it is validated\n"
                 "  --module   one container file, repeatable\n"
                 "  --out      where the report and the capped examples go\n"
                 "  --cap      examples kept per class (default 8)\n"
                 "  --hash-contract  does the runtime refuse a container whose hash is wrong?\n");
}

bool ReadFileBytes(const std::filesystem::path& path, std::vector<uint8_t>* out,
                   std::string* error) {
    out->clear();
    std::FILE* in = std::fopen(path.string().c_str(), "rb");
    if (in == nullptr) {
        *error = "cannot open " + path.string();
        return false;
    }
    std::fseek(in, 0, SEEK_END);
    const long size = std::ftell(in);
    std::fseek(in, 0, SEEK_SET);
    if (size <= 0) {
        std::fclose(in);
        *error = "empty file " + path.string();
        return false;
    }
    out->resize(static_cast<size_t>(size));
    const size_t got = std::fread(out->data(), 1, out->size(), in);
    std::fclose(in);
    if (got != out->size()) {
        *error = "short read from " + path.string();
        return false;
    }
    return true;
}

// Every module the dump carries: the i318 naming puts a refused block's lifted
// container in `<dir>\dxil-rec<N>-blk<K>-lifted.bin`.
std::vector<std::filesystem::path> LiftModulesInDirectory(const std::filesystem::path& dir) {
    std::vector<std::filesystem::path> found;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        const std::string name = entry.path().filename().string();
        static constexpr const char kSuffix[] = "-lifted.bin";
        const size_t suffix_len = sizeof(kSuffix) - 1u;
        if (name.size() <= suffix_len) continue;
        if (name.compare(name.size() - suffix_len, suffix_len, kSuffix) == 0) {
            found.push_back(entry.path());
        }
    }
    std::sort(found.begin(), found.end());
    return found;
}

#if defined(_WIN32)
// #356's open question.  A trivial compute program is lifted and its container
// is created twice: once as the container builder wrote it (the header hash
// covers bytes 20..end) and once with a deliberately wrong 16-byte digest.  A
// device that accepts the control and refuses the wrong-hash container is a
// device whose runtime checks the hash, which is what decides whether the
// offline batch must sign what it validates.
int RunHashContract(const std::filesystem::path& out_dir) {
    using blackwall::rdna2::HwStage;
    using blackwall::rdna2::NativeProgram;

    std::vector<uint8_t> code;
    const auto push_word = [&code](uint32_t w) {
        for (int i = 0; i < 4; ++i) code.push_back(static_cast<uint8_t>((w >> (8 * i)) & 0xFFu));
    };
    push_word((0x3Fu << 25) | (0u << 17) | (1u << 9) | 0u);  // v_mov_b32 v0, 0
    push_word((0x17Fu << 23) | (1u << 16));                  // s_endpgm
    NativeProgram prog{};
    prog.stage = HwStage::Cs;
    prog.threads = {64u, 1u, 1u};
    prog.wave64 = false;
    prog.vgprs = 16;
    prog.sgprs = 16;
    prog.code = std::move(code);

    std::vector<uint8_t> container;
    blackwall::rdna2::LiftOptions options{};
    options.optimize = false;
    const blackwall::Status lifted =
        blackwall::rdna2::LiftRdna2ToDxil(prog, container, options);
    if (!lifted.ok() || container.size() < 20u) {
        std::fprintf(stderr, "[dxil-batch] the probe program did not lift: %s\n",
                     lifted.message.empty() ? "unknown reason" : lifted.message.c_str());
        return 1;
    }
    std::vector<uint8_t> wrong_hash = container;
    for (size_t i = 4; i < 20u; ++i) wrong_hash[i] = 0xAAu;

    ID3D12Device* device = nullptr;
    const HRESULT device_hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0,
                                                __uuidof(ID3D12Device),
                                                reinterpret_cast<void**>(&device));
    if (FAILED(device_hr) || device == nullptr) {
        std::fprintf(stderr, "[dxil-batch] no D3D12 device for the hash contract: hr=0x%08lx\n",
                     static_cast<unsigned long>(device_hr));
        return 1;
    }
    D3D12_ROOT_SIGNATURE_DESC rs{};
    rs.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
    ID3DBlob* signature = nullptr;
    ID3DBlob* signature_error = nullptr;
    HRESULT hr = D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1_0, &signature,
                                             &signature_error);
    if (signature_error != nullptr) signature_error->Release();
    ID3D12RootSignature* root = nullptr;
    if (SUCCEEDED(hr) && signature != nullptr) {
        hr = device->CreateRootSignature(0, signature->GetBufferPointer(),
                                         signature->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                         reinterpret_cast<void**>(&root));
        signature->Release();
    }
    if (FAILED(hr) || root == nullptr) {
        std::fprintf(stderr, "[dxil-batch] the probe root signature did not build: hr=0x%08lx\n",
                     static_cast<unsigned long>(hr));
        device->Release();
        return 1;
    }

    const auto create_state = [&](const std::vector<uint8_t>& bytes) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = root;
        desc.CS.pShaderBytecode = bytes.data();
        desc.CS.BytecodeLength = bytes.size();
        ID3D12PipelineState* state = nullptr;
        const HRESULT state_hr = device->CreateComputePipelineState(
            &desc, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&state));
        if (state != nullptr) state->Release();
        return state_hr;
    };
    const HRESULT control = create_state(container);
    const HRESULT wrong = create_state(wrong_hash);
    root->Release();
    device->Release();

    const char* answer = "inconclusive: the device refused the control container too";
    if (SUCCEEDED(control) && FAILED(wrong)) {
        answer = "the runtime checks the container hash: the batch must sign what it validates";
    } else if (SUCCEEDED(control) && SUCCEEDED(wrong)) {
        answer = "the runtime does not check the container hash: an unsigned batch result stands";
    }

    char line[512];
    std::snprintf(line, sizeof(line),
                  "dxil-batch hash-contract\n"
                  "  container: %zu bytes, %s\n"
                  "  control (hash as written):  hr=0x%08lx\n"
                  "  wrong header hash (bytes 4..20 set to 0xAA): hr=0x%08lx\n"
                  "  answer: %s\n",
                  container.size(),
                  blackwall::gpu::DxbcContainerHasDxilProgram(container) ? "carries a DXIL part"
                                                                        : "no DXIL part",
                  static_cast<unsigned long>(control), static_cast<unsigned long>(wrong), answer);
    std::fputs(line, stdout);
    if (!out_dir.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(out_dir, ec);
        const std::filesystem::path path = out_dir / "dxil-batch-hash-contract.txt";
        if (std::FILE* out = std::fopen(path.string().c_str(), "wb")) {
            std::fwrite(line, 1, std::strlen(line), out);
            std::fclose(out);
        }
        // The control container is kept beside the answer, so the experiment
        // is reproducible: the same bytes, one hash edited, on another host.
        const std::filesystem::path control_path =
            out_dir / "dxil-batch-hash-contract-control.bin";
        if (std::FILE* out = std::fopen(control_path.string().c_str(), "wb")) {
            std::fwrite(container.data(), 1, container.size(), out);
            std::fclose(out);
        }
    }
    return 0;
}
#endif  // _WIN32

}  // namespace

int main(int argc, char** argv) {
    std::vector<std::string> dump_dirs;
    std::vector<std::string> module_paths;
    std::string out_dir;
    size_t cap = 8;
    bool hash_contract = false;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        const auto next = [&](const char* what) -> std::string {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "[dxil-batch] %s needs a value\n", what);
                std::exit(2);
            }
            return argv[++i];
        };
        if (arg == "--dir") {
            dump_dirs.push_back(next("--dir"));
        } else if (arg == "--module") {
            module_paths.push_back(next("--module"));
        } else if (arg == "--out") {
            out_dir = next("--out");
        } else if (arg == "--cap") {
            const std::string value = next("--cap");
            cap = static_cast<size_t>(std::strtoul(value.c_str(), nullptr, 10));
        } else if (arg == "--hash-contract") {
            hash_contract = true;
        } else if (arg == "--help" || arg == "-h") {
            Usage();
            return 0;
        } else {
            std::fprintf(stderr, "[dxil-batch] unknown argument '%s'\n", arg.c_str());
            Usage();
            return 2;
        }
    }

    if (hash_contract) {
#if defined(_WIN32)
        return RunHashContract(std::filesystem::path(out_dir));
#else
        std::fprintf(stderr, "[dxil-batch] the hash contract needs a Windows device\n");
        return 2;
#endif
    }

    std::vector<dxil::DxilBatchModule> modules;
    std::vector<std::string> unreadable;
    for (const std::string& dir : dump_dirs) {
        std::error_code ec;
        if (!std::filesystem::is_directory(dir, ec)) {
            std::fprintf(stderr, "[dxil-batch] '%s' is not a directory\n", dir.c_str());
            return 2;
        }
        for (const std::filesystem::path& path : LiftModulesInDirectory(dir)) {
            dxil::DxilBatchModule module;
            module.name = path.filename().string();
            std::string error;
            if (!ReadFileBytes(path, &module.container, &error)) {
                unreadable.push_back(error);
                continue;
            }
            // A dump is written while a title runs, so a file cut short of its
            // write is expected input, not a tool failure: it is named here and
            // filed as the batch's `truncated` class, and the rest of the dump
            // still gets its report.
            const std::string shape = dxil::DxilContainerShapeError(module.container);
            if (!shape.empty()) {
                std::fprintf(stderr, "[dxil-batch] truncated: %s (%zu bytes): %s\n",
                             module.name.c_str(), module.container.size(), shape.c_str());
            }
            modules.push_back(std::move(module));
        }
        if (out_dir.empty()) out_dir = (std::filesystem::path(dir) / "dxil-batch").string();
    }
    for (const std::string& path : module_paths) {
        dxil::DxilBatchModule module;
        module.name = std::filesystem::path(path).filename().string();
        std::string error;
        if (!ReadFileBytes(path, &module.container, &error)) {
            unreadable.push_back(error);
            continue;
        }
        const std::string shape = dxil::DxilContainerShapeError(module.container);
        if (!shape.empty()) {
            std::fprintf(stderr, "[dxil-batch] truncated: %s (%zu bytes): %s\n",
                         module.name.c_str(), module.container.size(), shape.c_str());
        }
        modules.push_back(std::move(module));
    }
    for (const std::string& error : unreadable) {
        std::fprintf(stderr, "[dxil-batch] skipped: %s\n", error.c_str());
    }
    if (modules.empty()) {
        std::fprintf(stderr,
                     "[dxil-batch] no module to validate: name a --dir of *-lifted.bin dumps or "
                     "--module files\n");
        return 2;
    }

    dxil::DxilBatchOptions options;
    options.example_cap = cap;
    options.dump_dir = out_dir;
    const dxil::DxilBatchReport report = dxil::ValidateDxilBatch(modules, options);

    std::fputs(report.summary.c_str(), stdout);
    // A class with no example kept is a class the report cannot show a module
    // of; saying so is cheaper than a reader assuming the absence of examples
    // means the absence of the class.
    for (const dxil::DxilBatchClassReport& entry : report.classes) {
        if (entry.examples.empty() && entry.count != 0u) {
            std::printf("[dxil-batch] %s: %u modules, no example kept (cap %zu)\n",
                        dxil::DxilRefusalClassName(entry.klass), entry.count, cap);
        }
    }

    if (!out_dir.empty()) {
        std::string error;
        if (!dxil::WriteDxilBatchReport(report, out_dir, &error)) {
            std::fprintf(stderr, "[dxil-batch] the report was not written: %s\n", error.c_str());
            return 1;
        }
        std::printf("[dxil-batch] report written under %s\n", out_dir.c_str());
    }
    return 0;
}
