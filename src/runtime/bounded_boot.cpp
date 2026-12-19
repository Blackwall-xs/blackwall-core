// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/bounded_boot.h"

#include "blackwall/runtime/virtual_drive.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace blackwall::runtime {
namespace {

std::string QuoteArgument(const std::string& argument) {
    if (!argument.empty() && argument.find_first_of(" \t\n\v\"") == std::string::npos) {
        return argument;
    }
    std::string out = "\"";
    for (size_t i = 0; i < argument.size(); ++i) {
        size_t backslashes = 0;
        while (i < argument.size() && argument[i] == '\\') {
            ++i;
            ++backslashes;
        }
        if (i == argument.size()) {
            out.append(backslashes * 2, '\\');
            break;
        }
        if (argument[i] == '"') {
            out.append(backslashes * 2 + 1, '\\');
            out += '"';
        } else {
            out.append(backslashes, '\\');
            out += argument[i];
        }
    }
    out += '"';
    return out;
}

#if defined(_WIN32)
bool ReadEnvironmentValue(const char* name, std::string* value) {
    const DWORD needed = GetEnvironmentVariableA(name, nullptr, 0);
    if (needed == 0) return false;
    std::string buffer(needed, '\0');
    const DWORD written = GetEnvironmentVariableA(name, buffer.data(), needed);
    if (written == 0 || written >= needed) return false;
    buffer.resize(written);
    *value = std::move(buffer);
    return true;
}
#endif

}  // namespace

bool EnsureDirectory(const std::string& path) {
    std::error_code error;
    std::filesystem::create_directories(std::filesystem::path(path), error);
    return !error;
}

std::string ReadWholeFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::string();
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

bool WriteWholeFile(const std::string& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out << text;
    out.put('\n');
    return out.good();
}

std::string LocalTimestampName() {
#if defined(_WIN32)
    SYSTEMTIME now{};
    GetLocalTime(&now);
    char buffer[32] = {};
    std::snprintf(buffer, sizeof(buffer), "%04u%02u%02u-%02u%02u%02u",
                  static_cast<unsigned>(now.wYear), static_cast<unsigned>(now.wMonth),
                  static_cast<unsigned>(now.wDay), static_cast<unsigned>(now.wHour),
                  static_cast<unsigned>(now.wMinute), static_cast<unsigned>(now.wSecond));
    return buffer;
#else
    return "now";
#endif
}

std::string CurrentExecutablePath() {
#if defined(_WIN32)
    char buffer[MAX_PATH] = {};
    const DWORD length = GetModuleFileNameA(nullptr, buffer, MAX_PATH);
    if (length == 0 || length >= static_cast<DWORD>(MAX_PATH)) return "blackwall.exe";
    return buffer;
#else
    return "blackwall";
#endif
}

std::string BuildCommandLine(const std::string& executable,
                             const std::vector<std::string>& args) {
    std::string command_line = "\"" + executable + "\"";
    for (const std::string& arg : args) {
        command_line += ' ';
        command_line += QuoteArgument(arg);
    }
    return command_line;
}

void ArmForensicsEnvironment(const std::string& dxil_dir, const std::string& pso_dir,
                             const std::string& dump_dir, unsigned sample_interval_ms) {
#if defined(_WIN32)
    // The shims are separate DLLs with their own copy of the forensics code, so
    // the switches have to be in the child's environment before it starts.
    (void)_putenv_s("BLACKWALL_AV_TRACE", "1");
    (void)_putenv_s("BLACKWALL_SYNC_TRACE", "1");
    (void)_putenv_s("BLACKWALL_DRED", "1");
    const std::string sample = std::to_string(sample_interval_ms);
    (void)_putenv_s("BLACKWALL_THREAD_SAMPLE_MS", sample.c_str());
    (void)_putenv_s("BLACKWALL_DXIL_DUMP_DIR", dxil_dir.c_str());
    (void)_putenv_s("BLACKWALL_PSO_DUMP_DIR", pso_dir.c_str());
    (void)_putenv_s("BLACKWALL_MINIDUMP_DIR", dump_dir.c_str());
#else
    (void)dxil_dir;
    (void)pso_dir;
    (void)dump_dir;
    (void)sample_interval_ms;
#endif
}

BoundedBootOutcome RunBoundedBoot(const BoundedBootRequest& request) {
    BoundedBootOutcome outcome;
    outcome.log_path = request.log_path;
#if defined(_WIN32)
    // Save and set the child-only overrides. Setting an empty value removes a
    // variable, so the restore below puts the parent back where it was.
    struct SavedVariable {
        std::string name;
        bool existed = false;
        std::string value;
    };
    std::vector<SavedVariable> saved;
    saved.reserve(request.env.size());
    for (const auto& entry : request.env) {
        SavedVariable variable;
        variable.name = entry.first;
        variable.existed = ReadEnvironmentValue(variable.name.c_str(), &variable.value);
        (void)_putenv_s(entry.first.c_str(), entry.second.c_str());
        saved.push_back(std::move(variable));
    }
    const auto restore = [&saved]() {
        for (const SavedVariable& variable : saved) {
            (void)_putenv_s(variable.name.c_str(), variable.existed ? variable.value.c_str() : "");
        }
    };

    const std::string command = BuildCommandLine(request.executable, request.args);
    SECURITY_ATTRIBUTES attributes{};
    attributes.nLength = sizeof(attributes);
    attributes.bInheritHandle = TRUE;
    const HANDLE log = CreateFileA(request.log_path.c_str(), GENERIC_WRITE | GENERIC_READ,
                                   FILE_SHARE_READ, &attributes, CREATE_ALWAYS,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
    if (log == INVALID_HANDLE_VALUE) {
        std::cerr << "[" << request.label << "] cannot create " << request.log_path << "\n";
        restore();
        return outcome;
    }
    const HANDLE nul = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   &attributes, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

    STARTUPINFOA startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = nul;
    startup.hStdOutput = log;
    startup.hStdError = log;

    PROCESS_INFORMATION process{};
    std::vector<char> mutable_command(command.begin(), command.end());
    mutable_command.push_back('\0');
    const BOOL started = CreateProcessA(nullptr, mutable_command.data(), nullptr, nullptr, TRUE,
                                        CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process);
    CloseHandle(nul);
    if (!started) {
        std::cerr << "[" << request.label << "] could not start the boot (" << GetLastError()
                  << ")\n";
        CloseHandle(log);
        restore();
        return outcome;
    }
    outcome.ran = true;

    LARGE_INTEGER start{};
    LARGE_INTEGER frequency{};
    QueryPerformanceCounter(&start);
    QueryPerformanceFrequency(&frequency);
    const DWORD timeout_ms = request.timeout_seconds * 1000u;
    const DWORD waited = WaitForSingleObject(process.hProcess, timeout_ms);
    if (waited == WAIT_TIMEOUT || waited == WAIT_FAILED) {
        outcome.timed_out = true;
        TerminateProcess(process.hProcess, 0xDEADu);
        WaitForSingleObject(process.hProcess, 5000);
    }
    LARGE_INTEGER finish{};
    QueryPerformanceCounter(&finish);
    if (frequency.QuadPart != 0) {
        outcome.wall_ms = static_cast<uint64_t>(
            (finish.QuadPart - start.QuadPart) * 1000LL / frequency.QuadPart);
    }
    DWORD exit_code = 0;
    if (GetExitCodeProcess(process.hProcess, &exit_code)) {
        outcome.exit_code = static_cast<int>(exit_code);
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    CloseHandle(log);
    // A child killed at the timeout (or one that died abnormally) cannot
    // release its own DOS package drive mapping, so reclaim any mapping left
    // behind by a dead Blackwall process.
    for (char letter = 'A'; letter <= 'Z'; ++letter) {
        (void)vfs::RecoverStaleDrive(letter);
    }
    restore();
#else
    (void)request.label;
    std::cerr << "[" << request.label << "] the bounded boot needs Windows\n";
#endif
    return outcome;
}

}  // namespace blackwall::runtime
