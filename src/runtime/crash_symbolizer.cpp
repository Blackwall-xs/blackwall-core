// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/crash_symbolizer.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "../loader/pe_headers.h"
#include "../loader/guest_modules.h"

#if defined(_WIN32)
#  include <windows.h>
#endif

namespace blackwall {

namespace {

const char kSeparator = static_cast<char>(92);

std::string BaseName(const std::string& path) {
    size_t start = 0;
    for (size_t i = 0; i < path.size(); ++i) {
        if (path[i] == '/' || path[i] == kSeparator) {
            start = i + 1;
        }
    }
    return path.substr(start);
}

// The named export with the largest address at or below `target`, found by
// walking the image's own export directory. Everything is bounded against the
// image, so a corrupted directory yields no symbol instead of a wild read.
bool NearestExport(const uint8_t* image, uint32_t image_size, uint64_t target,
                   std::string* out_name, uint64_t* out_address) {
    const pe::DataDirectory* entry = pe::DataDirectoryOf(image, image_size, pe::kExportDirectoryIndex);
    if (entry == nullptr) {
        return false;
    }
    const uint64_t directory_address = reinterpret_cast<uint64_t>(image) + entry->virtual_address;
    if (!pe::RangeInImage(directory_address, sizeof(pe::ExportDirectory), image, image_size)) {
        return false;
    }
    pe::ExportDirectory exports{};
    std::memcpy(&exports, reinterpret_cast<const void*>(directory_address), sizeof(exports));

    const auto read_u32 = [&](uint64_t address, uint32_t* value) {
        if (!pe::RangeInImage(address, sizeof(uint32_t), image, image_size)) {
            return false;
        }
        std::memcpy(value, reinterpret_cast<const void*>(address), sizeof(uint32_t));
        return true;
    };
    // The name-ordinal table is an array of 16-bit ordinals, and reading it as
    // 32-bit words would pick up the neighbouring entry.
    const auto read_u16 = [&](uint64_t address, uint16_t* value) {
        if (!pe::RangeInImage(address, sizeof(uint16_t), image, image_size)) {
            return false;
        }
        std::memcpy(value, reinterpret_cast<const void*>(address), sizeof(uint16_t));
        return true;
    };

    bool found = false;
    uint64_t best_address = 0;
    std::string best_name;
    const uint64_t names = reinterpret_cast<uint64_t>(image) + exports.address_of_names;
    const uint64_t ordinals = reinterpret_cast<uint64_t>(image) + exports.address_of_name_ordinals;
    const uint64_t functions = reinterpret_cast<uint64_t>(image) + exports.address_of_functions;
    for (uint32_t i = 0; i < exports.number_of_names; ++i) {
        uint32_t name_rva = 0;
        uint16_t ordinal = 0;
        uint32_t function_rva = 0;
        if (!read_u32(names + static_cast<uint64_t>(i) * 4, &name_rva) ||
            !read_u16(ordinals + static_cast<uint64_t>(i) * 2, &ordinal) ||
            !read_u32(functions + static_cast<uint64_t>(ordinal) * 4, &function_rva)) {
            continue;
        }
        const uint64_t name_address = reinterpret_cast<uint64_t>(image) + name_rva;
        if (!pe::RangeInImage(name_address, 1, image, image_size)) {
            continue;
        }
        const auto* name = reinterpret_cast<const char*>(name_address);
        const size_t room = static_cast<size_t>(image_size - (name_address - reinterpret_cast<uint64_t>(image)));
        size_t length = 0;
        while (length < room && name[length] != 0) {
            ++length;
        }
        if (length == 0 || length == room) {
            continue;
        }
        const uint64_t symbol_address = reinterpret_cast<uint64_t>(image) + function_rva;
        if (symbol_address > target || symbol_address == 0) {
            continue;
        }
        if (!found || symbol_address > best_address) {
            found = true;
            best_address = symbol_address;
            best_name.assign(name, length);
        }
    }
    if (!found) {
        return false;
    }
    *out_name = std::move(best_name);
    *out_address = best_address;
    return true;
}

void FillFromModule(SymbolizedFrame* frame, const std::string& path, uint64_t base, uint32_t size,
                    bool guest_module) {
    frame->module = BaseName(path);
    frame->module_base = base;
    frame->module_offset = frame->address - base;
    frame->guest_module = guest_module;
    std::string symbol;
    uint64_t symbol_address = 0;
    if (NearestExport(reinterpret_cast<const uint8_t*>(base), size, frame->address, &symbol,
                      &symbol_address)) {
        frame->symbol = std::move(symbol);
        frame->symbol_address = symbol_address;
        frame->symbol_offset = frame->address - symbol_address;
    }
}

// Issue #774: the fixed-buffer forms below mirror the allocating ones above so
// the crash path resolves the same module, base name and nearest export with no
// heap use. Only the file name of a path is kept.
void CopyBaseName(const char* path, char* out, size_t capacity) {
    if (out == nullptr || capacity == 0) return;
    out[0] = '\0';
    if (path == nullptr) return;
    const char* base = path;
    for (const char* p = path; *p != '\0'; ++p) {
        if (*p == '/' || *p == kSeparator) base = p + 1;
    }
    size_t count = 0;
    while (base[count] != '\0' && count + 1 < capacity) ++count;
    std::memcpy(out, base, count);
    out[count] = '\0';
}

bool NearestExportFixed(const uint8_t* image, uint32_t image_size, uint64_t target,
                        char* out_name, size_t name_capacity, uint64_t* out_address) {
    const pe::DataDirectory* entry =
        pe::DataDirectoryOf(image, image_size, pe::kExportDirectoryIndex);
    if (entry == nullptr) return false;
    const uint64_t directory_address = reinterpret_cast<uint64_t>(image) + entry->virtual_address;
    if (!pe::RangeInImage(directory_address, sizeof(pe::ExportDirectory), image, image_size)) {
        return false;
    }
    pe::ExportDirectory exports{};
    std::memcpy(&exports, reinterpret_cast<const void*>(directory_address), sizeof(exports));
    const auto read_u32 = [&](uint64_t address, uint32_t* value) {
        if (!pe::RangeInImage(address, sizeof(uint32_t), image, image_size)) return false;
        std::memcpy(value, reinterpret_cast<const void*>(address), sizeof(uint32_t));
        return true;
    };
    const auto read_u16 = [&](uint64_t address, uint16_t* value) {
        if (!pe::RangeInImage(address, sizeof(uint16_t), image, image_size)) return false;
        std::memcpy(value, reinterpret_cast<const void*>(address), sizeof(uint16_t));
        return true;
    };
    bool found = false;
    uint64_t best_address = 0;
    const uint64_t names = reinterpret_cast<uint64_t>(image) + exports.address_of_names;
    const uint64_t ordinals = reinterpret_cast<uint64_t>(image) + exports.address_of_name_ordinals;
    const uint64_t functions = reinterpret_cast<uint64_t>(image) + exports.address_of_functions;
    for (uint32_t i = 0; i < exports.number_of_names; ++i) {
        uint32_t name_rva = 0;
        uint16_t ordinal = 0;
        uint32_t function_rva = 0;
        if (!read_u32(names + static_cast<uint64_t>(i) * 4, &name_rva) ||
            !read_u16(ordinals + static_cast<uint64_t>(i) * 2, &ordinal) ||
            !read_u32(functions + static_cast<uint64_t>(ordinal) * 4, &function_rva)) {
            continue;
        }
        const uint64_t name_address = reinterpret_cast<uint64_t>(image) + name_rva;
        if (!pe::RangeInImage(name_address, 1, image, image_size)) continue;
        const auto* name = reinterpret_cast<const char*>(name_address);
        const size_t room =
            static_cast<size_t>(image_size - (name_address - reinterpret_cast<uint64_t>(image)));
        size_t length = 0;
        while (length < room && name[length] != 0) ++length;
        if (length == 0 || length == room) continue;
        const uint64_t symbol_address = reinterpret_cast<uint64_t>(image) + function_rva;
        if (symbol_address > target || symbol_address == 0) continue;
        if (!found || symbol_address > best_address) {
            found = true;
            best_address = symbol_address;
            const size_t count = length < name_capacity - 1 ? length : name_capacity - 1;
            std::memcpy(out_name, name, count);
            out_name[count] = '\0';
        }
    }
    if (!found) return false;
    *out_address = best_address;
    return true;
}

void FillFromModuleFixed(FixedSymbolizedFrame* frame, const char* path, uint64_t base,
                         uint32_t size, bool guest_module) {
    CopyBaseName(path, frame->module, sizeof(frame->module));
    frame->module_offset = frame->address - base;
    frame->guest_module = guest_module;
    uint64_t symbol_address = 0;
    if (NearestExportFixed(reinterpret_cast<const uint8_t*>(base), size, frame->address,
                           frame->symbol, sizeof(frame->symbol), &symbol_address)) {
        frame->symbol_offset = frame->address - symbol_address;
    }
}

void SymbolizeAddressFixed(uint64_t address, FixedSymbolizedFrame* frame) {
    *frame = FixedSymbolizedFrame{};
    frame->address = address;
    guest::FixedModuleDescription description;
    if (guest::DescribeModuleFixed(reinterpret_cast<const void*>(address), &description)) {
        FillFromModuleFixed(frame, description.path,
                            reinterpret_cast<uint64_t>(description.base), description.size, true);
        return;
    }
#if defined(_WIN32)
    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info)) != 0 &&
        info.AllocationBase != nullptr && info.Type == MEM_IMAGE) {
        const auto base = reinterpret_cast<uint64_t>(info.AllocationBase);
        const auto* image = static_cast<const uint8_t*>(info.AllocationBase);
        uint32_t size = 0;
        const auto header_room =
            static_cast<uint32_t>(std::min<uint64_t>(info.RegionSize, 0x10000));
        if (const pe::OptionalHeader64* optional = pe::OptionalHeaderOf(image, header_room)) {
            size = optional->size_of_image;
        }
        char path[MAX_PATH] = {};
        const DWORD length = GetModuleFileNameA(reinterpret_cast<HMODULE>(info.AllocationBase),
                                               path, static_cast<DWORD>(sizeof(path)));
        if (length > 0 && length < sizeof(path)) {
            FillFromModuleFixed(frame, path, base, size, false);
        } else {
            FillFromModuleFixed(frame, "", base, size, false);
        }
    }
#endif
}

void AppendFormat(char* out, size_t cap, size_t* used, const char* format, ...) {
    if (out == nullptr || *used >= cap) return;
    va_list args;
    va_start(args, format);
    const int written = std::vsnprintf(out + *used, cap - *used, format, args);
    va_end(args);
    if (written < 0) return;
    const size_t count = static_cast<size_t>(written);
    *used = *used + count < cap ? *used + count : cap - 1;
}

}  // namespace

const char* ExceptionCodeName(uint32_t code) noexcept {
    switch (code) {
        case 0xC0000005u:  // EXCEPTION_ACCESS_VIOLATION
            return "ACCESS_VIOLATION";
        case 0xC0000006u:  // EXCEPTION_IN_PAGE_ERROR
            return "IN_PAGE_ERROR";
        case 0xC0000008u:  // EXCEPTION_INVALID_HANDLE
            return "INVALID_HANDLE";
        case 0xC000001Du:  // EXCEPTION_ILLEGAL_INSTRUCTION
            return "ILLEGAL_INSTRUCTION";
        case 0xC0000025u:  // EXCEPTION_NONCONTINUABLE_EXCEPTION
            return "NONCONTINUABLE_EXCEPTION";
        case 0xC000008Cu:  // EXCEPTION_ARRAY_BOUNDS_EXCEEDED
            return "ARRAY_BOUNDS_EXCEEDED";
        case 0xC000008Du:  // EXCEPTION_FLT_DENORMAL_OPERAND
            return "FLT_DENORMAL_OPERAND";
        case 0xC000008Eu:  // EXCEPTION_FLT_DIVIDE_BY_ZERO
            return "FLT_DIVIDE_BY_ZERO";
        case 0xC000008Fu:  // EXCEPTION_FLT_INEXACT_RESULT
            return "FLT_INEXACT_RESULT";
        case 0xC0000090u:  // EXCEPTION_FLT_INVALID_OPERATION
            return "FLT_INVALID_OPERATION";
        case 0xC0000091u:  // EXCEPTION_FLT_OVERFLOW
            return "FLT_OVERFLOW";
        case 0xC0000092u:  // EXCEPTION_FLT_STACK_CHECK
            return "FLT_STACK_CHECK";
        case 0xC0000093u:  // EXCEPTION_FLT_UNDERFLOW
            return "FLT_UNDERFLOW";
        case 0xC0000094u:  // EXCEPTION_INT_DIVIDE_BY_ZERO
            return "INT_DIVIDE_BY_ZERO";
        case 0xC0000095u:  // EXCEPTION_INT_OVERFLOW
            return "INT_OVERFLOW";
        case 0xC0000096u:  // EXCEPTION_PRIV_INSTRUCTION
            return "PRIV_INSTRUCTION";
        case 0xC00000FDu:  // EXCEPTION_STACK_OVERFLOW
            return "STACK_OVERFLOW";
        case 0xC0000135u:  // STATUS_DLL_NOT_FOUND
            return "DLL_NOT_FOUND";
        case 0xC0000142u:  // STATUS_DLL_INIT_FAILED
            return "DLL_INIT_FAILED";
        case 0xC0000409u:  // STATUS_STACK_BUFFER_OVERRUN (the host CRT's fast fail)
            return "STACK_BUFFER_OVERRUN";
        case 0x80000003u:  // EXCEPTION_BREAKPOINT
            return "BREAKPOINT";
        case 0x80000004u:  // EXCEPTION_SINGLE_STEP
            return "SINGLE_STEP";
        default:
            return nullptr;
    }
}

SymbolizedFrame SymbolizeAddress(uint64_t address) {
    SymbolizedFrame frame;
    frame.address = address;

    // The mapped title first: those images are not in the host's module list.
    guest::ModuleDescription description;
    if (guest::DescribeModule(reinterpret_cast<const void*>(address), &description)) {
        FillFromModule(&frame, description.path, reinterpret_cast<uint64_t>(description.base),
                       description.size, true);
        return frame;
    }

#if defined(_WIN32)
    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info)) != 0 &&
        info.AllocationBase != nullptr && info.Type == MEM_IMAGE) {
        const auto base = reinterpret_cast<uint64_t>(info.AllocationBase);
        const auto* image = static_cast<const uint8_t*>(info.AllocationBase);
        uint32_t size = 0;
        const auto header_room = static_cast<uint32_t>(
            std::min<uint64_t>(info.RegionSize, 0x10000));
        if (const pe::OptionalHeader64* optional = pe::OptionalHeaderOf(image, header_room)) {
            size = optional->size_of_image;
        }
        char path[MAX_PATH] = {};
        const DWORD length = GetModuleFileNameA(reinterpret_cast<HMODULE>(info.AllocationBase), path,
                                               static_cast<DWORD>(sizeof(path)));
        const std::string module_path =
            length > 0 ? std::string(path, length) : std::string();
        FillFromModule(&frame, module_path, base, size, false);
    }
#endif
    return frame;
}

CrashSymbol SymbolizeCrash(uint32_t code, uint64_t fault_address,
                           const uint64_t* stack, size_t stack_frames, size_t max_frames) {
    CrashSymbol symbol;
    symbol.code = code;
    symbol.fault_address = fault_address;
    if (const char* name = ExceptionCodeName(code)) {
        char buffer[64] = {};
        std::snprintf(buffer, sizeof(buffer), "%s (0x%08X)", name, code);
        symbol.code_name = buffer;
    } else {
        char buffer[32] = {};
        std::snprintf(buffer, sizeof(buffer), "0x%08X", code);
        symbol.code_name = buffer;
    }

    if (max_frames == 0) {
        return symbol;
    }
    if (fault_address != 0) {
        symbol.frames.push_back(SymbolizeAddress(fault_address));
    }
    uint64_t previous = fault_address;
    // Guest frames form the live call chain that ends at the fault. Host
    // frames below them are stale return addresses left by earlier shim calls
    // that still sit on the guest thread's stack. Once the walk leaves the
    // guest image, the remaining frames are not part of this fault: eliminate
    // them so they cannot pollute attribution. The faulting address itself is
    // always kept.
    bool guest_seen = false;
    for (size_t i = 0; stack != nullptr && i < stack_frames; ++i) {
        const uint64_t address = stack[i];
        if (address == 0 || address == previous) {
            continue;
        }
        previous = address;
        const SymbolizedFrame frame = SymbolizeAddress(address);
        if (guest_seen && !frame.guest_module) {
            // Stale host frame from an earlier shim call: stop here, the
            // frames below it are older leftovers too.
            break;
        }
        guest_seen = guest_seen || frame.guest_module;
        symbol.frames.push_back(frame);
        if (symbol.frames.size() >= max_frames) {
            break;
        }
    }
    return symbol;
}

CrashSymbol SymbolizeException(const void* exception_pointers) {
    CrashSymbol symbol;
    symbol.code_name = "NO_EXCEPTION";
    if (exception_pointers == nullptr) {
        return symbol;
    }
#if defined(_WIN32)
    const auto* pointers = static_cast<const EXCEPTION_POINTERS*>(exception_pointers);
    if (pointers->ExceptionRecord == nullptr) {
        return symbol;
    }
    uint64_t stack[32] = {};
    size_t stack_size = 0;
    if (pointers->ContextRecord != nullptr) {
        stack[stack_size++] = static_cast<uint64_t>(pointers->ContextRecord->Rip);
    }
    const USHORT captured = RtlCaptureStackBackTrace(
        0, static_cast<DWORD>(sizeof(stack) / sizeof(stack[0]) - stack_size), reinterpret_cast<void**>(stack + stack_size), nullptr);
    stack_size += captured;
    return SymbolizeCrash(pointers->ExceptionRecord->ExceptionCode,
                          reinterpret_cast<uint64_t>(pointers->ExceptionRecord->ExceptionAddress),
                          stack, stack_size);
#else
    return symbol;
#endif
}

void SymbolizeExceptionFixed(const void* exception_pointers, FixedCrashSymbol* out) {
    if (out == nullptr) return;
    *out = FixedCrashSymbol{};
    std::snprintf(out->code_name, sizeof(out->code_name), "NO_EXCEPTION");
    if (exception_pointers == nullptr) return;
#if defined(_WIN32)
    const auto* pointers = static_cast<const EXCEPTION_POINTERS*>(exception_pointers);
    if (pointers->ExceptionRecord == nullptr) return;
    const uint32_t code = pointers->ExceptionRecord->ExceptionCode;
    const uint64_t fault_address =
        reinterpret_cast<uint64_t>(pointers->ExceptionRecord->ExceptionAddress);
    out->fault_address = fault_address;
    if (const char* name = ExceptionCodeName(code)) {
        std::snprintf(out->code_name, sizeof(out->code_name), "%s (0x%08X)", name, code);
    } else {
        std::snprintf(out->code_name, sizeof(out->code_name), "0x%08X", code);
    }
    uint64_t stack[32] = {};
    size_t stack_size = 0;
    if (pointers->ContextRecord != nullptr) {
        stack[stack_size++] = static_cast<uint64_t>(pointers->ContextRecord->Rip);
    }
    const USHORT captured = RtlCaptureStackBackTrace(
        0, static_cast<DWORD>(sizeof(stack) / sizeof(stack[0]) - stack_size),
        reinterpret_cast<void**>(stack + stack_size), nullptr);
    stack_size += captured;
    constexpr size_t kMaxFrames = sizeof(out->frames) / sizeof(out->frames[0]);
    if (fault_address != 0) {
        SymbolizeAddressFixed(fault_address, &out->frames[out->frame_count]);
        out->frame_count = 1;
    }
    uint64_t previous = fault_address;
    bool guest_seen = false;
    for (size_t i = 0; i < stack_size; ++i) {
        const uint64_t address = stack[i];
        if (address == 0 || address == previous) continue;
        previous = address;
        FixedSymbolizedFrame frame;
        SymbolizeAddressFixed(address, &frame);
        if (guest_seen && !frame.guest_module) break;
        guest_seen = guest_seen || frame.guest_module;
        if (out->frame_count >= kMaxFrames) break;
        out->frames[out->frame_count++] = frame;
    }
#else
    (void)out;
#endif
}

size_t FormatCrashSymbolText(const FixedCrashSymbol& symbol, char* out, size_t cap) {
    if (out == nullptr || cap == 0) return 0;
    out[0] = '\0';
    size_t used = 0;
    AppendFormat(out, cap, &used, "%s", symbol.code_name);
    if (symbol.frame_count != 0 || symbol.fault_address != 0) {
        AppendFormat(out, cap, &used, " at 0x%016llX",
                     static_cast<unsigned long long>(symbol.fault_address));
    }
    for (size_t i = 0; i < symbol.frame_count; ++i) {
        const FixedSymbolizedFrame& frame = symbol.frames[i];
        if (frame.module[0] != '\0') {
            AppendFormat(out, cap, &used, "\n#%zu 0x%016llX %s+0x%llX", i,
                         static_cast<unsigned long long>(frame.address), frame.module,
                         static_cast<unsigned long long>(frame.module_offset));
        } else {
            AppendFormat(out, cap, &used, "\n#%zu 0x%016llX <unmapped>", i,
                         static_cast<unsigned long long>(frame.address));
        }
        if (frame.symbol[0] != '\0') {
            AppendFormat(out, cap, &used, " %s+0x%llX", frame.symbol,
                         static_cast<unsigned long long>(frame.symbol_offset));
        }
        if (frame.guest_module) {
            AppendFormat(out, cap, &used, " (guest)");
        }
    }
    return used;
}

std::string CrashSymbol::Text() const {
    std::string text = code_name;
    char line[256] = {};
    if (!frames.empty() || fault_address != 0) {
        text += " at ";
        std::snprintf(line, sizeof(line), "0x%016llX",
                      static_cast<unsigned long long>(fault_address));
        text += line;
    }
    for (size_t i = 0; i < frames.size(); ++i) {
        const SymbolizedFrame& frame = frames[i];
        if (!frame.module.empty()) {
            std::snprintf(line, sizeof(line), "\n#%zu 0x%016llX %s+0x%llX", i,
                          static_cast<unsigned long long>(frame.address), frame.module.c_str(),
                          static_cast<unsigned long long>(frame.module_offset));
        } else {
            std::snprintf(line, sizeof(line), "\n#%zu 0x%016llX <unmapped>", i,
                          static_cast<unsigned long long>(frame.address));
        }
        text += line;
        if (!frame.symbol.empty()) {
            std::snprintf(line, sizeof(line), " %s+0x%llX", frame.symbol.c_str(),
                          static_cast<unsigned long long>(frame.symbol_offset));
            text += line;
        }
        if (frame.guest_module) {
            text += " (guest)";
        }
    }
    return text;
}

}  // namespace blackwall
