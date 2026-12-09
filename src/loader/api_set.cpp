// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/loader/api_set.h"

#include <algorithm>
#include <cstring>
#include <vector>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <winternl.h>
#endif

namespace blackwall {

namespace {

// `_API_SET_NAMESPACE`, version 6, as the host keeps it at PEB::ApiSetMap.
constexpr uint32_t kNamespaceHeaderBytes = 7 * sizeof(uint32_t);
constexpr uint32_t kEntryBytes = 6 * sizeof(uint32_t);
constexpr uint32_t kValueBytes = 5 * sizeof(uint32_t);

// Field offsets, in bytes from the start of each structure.
constexpr uint32_t kHeaderVersion = 0;
constexpr uint32_t kHeaderSize = 4;
constexpr uint32_t kHeaderCount = 12;
constexpr uint32_t kHeaderEntryOffset = 16;

constexpr uint32_t kEntryNameOffset = 4;
constexpr uint32_t kEntryNameLength = 8;
constexpr uint32_t kEntryValueOffset = 16;
constexpr uint32_t kEntryValueCount = 20;

constexpr uint32_t kValueNameOffset = 4;
constexpr uint32_t kValueNameLength = 8;
constexpr uint32_t kValueValueOffset = 12;
constexpr uint32_t kValueValueLength = 16;

bool InSnapshot(uint64_t offset, uint64_t length, size_t size) {
    return offset <= size && length <= static_cast<uint64_t>(size) - offset;
}

uint32_t LoadU32(const uint8_t* base, size_t size, uint64_t offset) {
    uint32_t value = 0;
    if (InSnapshot(offset, sizeof(value), size)) {
        std::memcpy(&value, base + offset, sizeof(value));
    }
    return value;
}

// UTF-16LE bytes to ASCII, lower case. Contract and DLL names are ASCII; a
// non-ASCII word makes the snapshot entry unusable rather than guessed at.
bool ReadUtf16AsciiLower(const uint8_t* base, size_t size, uint64_t offset, uint32_t byte_length,
                         std::string* out) {
    out->clear();
    if (byte_length == 0) {
        return true;
    }
    if (byte_length % 2 != 0 || !InSnapshot(offset, byte_length, size)) {
        return false;
    }
    out->reserve(byte_length / 2);
    for (uint32_t i = 0; i < byte_length; i += 2) {
        char16_t word = 0;
        std::memcpy(&word, base + offset + i, sizeof(word));
        if (word == 0 || word > 0x7F) {
            return false;
        }
        char c = static_cast<char>(word);
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c + 32);
        }
        out->push_back(c);
    }
    return true;
}

#if defined(_WIN32)
// The PEB of this process. `ApiSetMap` is the first pointer after the process
// parameters in every x64 PEB the runner targets; it is read by offset rather
// than through the SDK's PEB, which does not declare the field before Windows
// 10 1803 headers.
constexpr size_t kPebApiSetMapOffset = 0x68;

void* PebApiSetMap() {
    const TEB* teb = NtCurrentTeb();
    auto* peb = teb ? reinterpret_cast<uint8_t*>(teb->ProcessEnvironmentBlock) : nullptr;
    if (!peb) {
        return nullptr;
    }
    void* map = nullptr;
    std::memcpy(&map, peb + kPebApiSetMapOffset, sizeof(map));
    return map;
}

// True when [address, address + length) is committed and readable, so the
// namespace walk cannot fault on a range the PEB only partly describes.
bool IsReadableRange(const void* address, size_t length) {
    auto* cursor = static_cast<const uint8_t*>(address);
    const auto* end = cursor + length;
    while (cursor < end) {
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(cursor, &info, sizeof(info)) != sizeof(info)) {
            return false;
        }
        if (info.State != MEM_COMMIT || (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) {
            return false;
        }
        const auto* region_end = static_cast<const uint8_t*>(info.BaseAddress) + info.RegionSize;
        if (region_end <= cursor) {
            return false;
        }
        cursor = region_end;
    }
    return true;
}
#endif

}  // namespace

std::string ApiSetContractName(const std::string& dll_name) {
    std::string name = dll_name;
    static const char kSuffix[] = ".dll";
    if (name.size() > sizeof(kSuffix) - 1) {
        const size_t at = name.size() - (sizeof(kSuffix) - 1);
        bool matches = true;
        for (size_t i = 0; i < sizeof(kSuffix) - 1; ++i) {
            char c = name[at + i];
            if (c >= 'A' && c <= 'Z') {
                c = static_cast<char>(c + 32);
            }
            if (c != kSuffix[i]) {
                matches = false;
                break;
            }
        }
        if (matches) {
            name.resize(at);
        }
    }
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) {
        return static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    });
    return name;
}

Status ResolveApiSetContract(const uint8_t* map, size_t size, const std::string& contract,
                             std::string* host_dll) {
    if (map == nullptr || host_dll == nullptr) {
        return Status::Error(StatusCode::InvalidArgument, "ApiSet namespace needs a snapshot and a result");
    }
    if (!InSnapshot(0, kNamespaceHeaderBytes, size)) {
        return Status::Error(StatusCode::ParseError, "ApiSet namespace header is truncated");
    }
    const uint32_t version = LoadU32(map, size, kHeaderVersion);
    if (version != kApiSetNamespaceVersion) {
        return Status::Error(StatusCode::UnsupportedFormat,
                             "ApiSet namespace version " + std::to_string(version) +
                                 " is not the documented version 6 layout");
    }
    const uint32_t declared_size = LoadU32(map, size, kHeaderSize);
    if (declared_size < kNamespaceHeaderBytes || declared_size > size) {
        return Status::Error(StatusCode::ParseError,
                             "ApiSet namespace size field is not inside the snapshot");
    }
    const uint32_t count = LoadU32(map, size, kHeaderCount);
    const uint32_t entry_offset = LoadU32(map, size, kHeaderEntryOffset);
    if (count == 0) {
        return Status::Error(StatusCode::NotFound, "ApiSet namespace has no contracts");
    }
    if (!InSnapshot(entry_offset, static_cast<uint64_t>(count) * kEntryBytes, size)) {
        return Status::Error(StatusCode::ParseError, "ApiSet namespace entries are out of bounds");
    }

    const std::string wanted = ApiSetContractName(contract);
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t entry = static_cast<uint64_t>(entry_offset) + static_cast<uint64_t>(i) * kEntryBytes;
        std::string name;
        if (!ReadUtf16AsciiLower(map, size, LoadU32(map, size, entry + kEntryNameOffset),
                                 LoadU32(map, size, entry + kEntryNameLength), &name)) {
            continue;
        }
        if (name != wanted) {
            continue;
        }
        const uint32_t values = LoadU32(map, size, entry + kEntryValueCount);
        const uint32_t value_offset = LoadU32(map, size, entry + kEntryValueOffset);
        if (values == 0) {
            // A contract the host implements itself: no module name.
            host_dll->clear();
            return Status::Ok();
        }
        if (!InSnapshot(value_offset, static_cast<uint64_t>(values) * kValueBytes, size)) {
            return Status::Error(StatusCode::ParseError, "ApiSet value entries are out of bounds");
        }
        // A value entry carries a *condition* name and the host module that
        // serves the contract. An empty condition is the unconditional entry a
        // title gets; a named one ("kernel32.dll") applies only to that
        // importer, so it is kept as the fallback rather than the answer.
        std::string fallback;
        for (uint32_t v = 0; v < values; ++v) {
            const uint64_t value = static_cast<uint64_t>(value_offset) + static_cast<uint64_t>(v) * kValueBytes;
            std::string condition;
            if (!ReadUtf16AsciiLower(map, size, LoadU32(map, size, value + kValueNameOffset),
                                     LoadU32(map, size, value + kValueNameLength), &condition)) {
                continue;
            }
            std::string module;
            if (!ReadUtf16AsciiLower(map, size, LoadU32(map, size, value + kValueValueOffset),
                                     LoadU32(map, size, value + kValueValueLength), &module)) {
                continue;
            }
            if (module.empty()) {
                continue;
            }
            if (!condition.empty()) {
                if (fallback.empty()) {
                    fallback = module;
                }
                continue;
            }
            *host_dll = module;
            if (host_dll->size() < 4 || host_dll->compare(host_dll->size() - 4, 4, ".dll") != 0) {
                *host_dll += ".dll";
            }
            return Status::Ok();
        }
        if (!fallback.empty()) {
            *host_dll = fallback;
            if (host_dll->size() < 4 || host_dll->compare(host_dll->size() - 4, 4, ".dll") != 0) {
                *host_dll += ".dll";
            }
            return Status::Ok();
        }
        host_dll->clear();
        return Status::Ok();
    }
    return Status::Error(StatusCode::NotFound, "ApiSet contract is not in the namespace");
}

std::string ResolveApiSetDllFromPeb(const std::string& dll_name) {
#if defined(_WIN32)
    const std::string contract = ApiSetContractName(dll_name);
    if (contract.rfind("api-", 0) != 0 && contract.rfind("ext-", 0) != 0) {
        return {};
    }
    void* map = PebApiSetMap();
    if (map == nullptr) {
        return {};
    }
    if (!IsReadableRange(map, kNamespaceHeaderBytes)) {
        return {};
    }
    const auto* bytes = static_cast<const uint8_t*>(map);
    uint32_t declared_size = 0;
    std::memcpy(&declared_size, bytes + kHeaderSize, sizeof(declared_size));
    if (declared_size < kNamespaceHeaderBytes || declared_size > kApiSetNamespaceMaxBytes) {
        return {};
    }
    if (!IsReadableRange(map, declared_size)) {
        return {};
    }
    std::string host_dll;
    if (!ResolveApiSetContract(bytes, declared_size, contract, &host_dll).ok()) {
        return {};
    }
    return host_dll;
#else
    (void)dll_name;
    return {};
#endif
}

}  // namespace blackwall
