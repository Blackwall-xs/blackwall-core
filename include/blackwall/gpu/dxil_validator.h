// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace blackwall::dxil {

/// Result of validating a DXBC container with the system dxil.dll.
struct DxilValidationResult {
    /// True when dxil.dll was found and an IDxcValidator was created.
    bool available = false;
    /// True when validation succeeded (container is valid DXIL).
    bool passed = false;
    /// True when the IDxcValidator::Validate call itself failed (a negative
    /// HRESULT or no operation result came back) instead of answering for the
    /// container.  That is the tool failing, not the container being refused:
    /// a module this happened to carries no verdict, so a caller that drops
    /// stages on `!passed` alone would drop a module nobody has judged.
    bool call_failed = false;
    /// The HRESULT the failed Validate call returned, when `call_failed`.
    uint32_t call_hr = 0;
    /// On failure: the validator error text, or the DLL load failure reason.
    std::string error;
    /// The path dxil.dll was loaded from (empty when using default search).
    std::string dll_path;
};

/// Validates a full DXBC container (must contain a DXIL part) using the
/// system dxil.dll (IDxcValidator). The container is copied internally so
/// the caller's data is not modified. Returns a result indicating whether
/// the DLL was available and whether validation passed.
DxilValidationResult ValidateDxbcContainer(const std::vector<uint8_t>& container);

/// Resolves the dxil.dll path that ValidateDxbcContainer would use:
/// env BLACKWALL_DXIL if set, else the newest Windows Kits
/// bin\<version>\x64\dxil.dll. Empty when relying on the DLL search path.
std::string FindDxilDllPath();

}  // namespace blackwall::dxil
