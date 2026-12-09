// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// API-set contract resolution from the host's own ApiSetMap.
//
// An image can import an API-set contract (`api-ms-win-core-processthreads-l1-1-0.dll`)
// instead of a DLL. On Windows the loader answers those names from the ApiSet
// namespace the PEB points at (`PEB::ApiSetMap`), which maps a contract to the
// one DLL that implements it on this host version. The loader keeps a small
// table of well-known prefixes as well; it is the fallback for hosts that have
// no readable namespace (and for contracts the namespace does not carry), not
// the first answer, because a contract can move between DLLs between Windows
// releases and only the host knows where it went.
//
// The namespace structures are not in the SDK, so the layout is spelled out
// here: Microsoft PE/COFF and the documented `_API_SET_NAMESPACE` (version 6)
// shape, names in UTF-16LE with byte lengths, every offset relative to the
// namespace base.

#include <cstddef>
#include <cstdint>
#include <string>

#include "blackwall/core/status.h"

namespace blackwall {

// The namespace version this parser understands: Windows 10 and later.
inline constexpr uint32_t kApiSetNamespaceVersion = 6;

// Upper bound on a namespace snapshot. The real one is tens of kilobytes.
inline constexpr uint32_t kApiSetNamespaceMaxBytes = 16u * 1024u * 1024u;

// The form the namespace stores a contract in: lower case, without the ".dll"
// suffix an import descriptor carries.
std::string ApiSetContractName(const std::string& dll_name);

// Resolves `contract` (already in ApiSetContractName form) inside a snapshot of
// an ApiSet namespace. On success `host_dll` is the module the contract maps to,
// e.g. "kernel32.dll"; an entry with no value name is a contract the host serves
// itself and resolves to the empty string. Fails with UnsupportedFormat when the
// snapshot is not version 6, and NotFound when no entry matches.
Status ResolveApiSetContract(const uint8_t* map, size_t size, const std::string& contract,
                             std::string* host_dll);

// Reads the calling process's PEB ApiSetMap and resolves `dll_name` there. Empty
// when the name is not a contract, the host has no readable namespace, or the
// namespace does not carry it.
std::string ResolveApiSetDllFromPeb(const std::string& dll_name);

}  // namespace blackwall
