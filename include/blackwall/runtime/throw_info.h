// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <string>

// The MSVC C++ exception type decoder for crash reports.
//
// A guest or host exception with code 0xE06D7363 ("msc" + 0xE0) is a thrown
// C++ exception, and its EXCEPTION_RECORD carries the ThrowInfo of the type
// that was thrown. Reading the CatchableTypeArray out of it names the type -
// `std::runtime_error`, or the title's own class - which is usually the one
// fact that explains the crash, and it costs no symbols.
//
// On x64 the structures carry 32-bit RVAs against the image base of the
// module the exception was raised in, so the base has to be recovered first:
// from the record's own image-base parameter when it states one, otherwise
// from the module the ExceptionAddress lives in. Which parameter holds the
// ThrowInfo differs between toolchains, so every candidate is validated
// against the structure's own invariants before it is trusted. Every read is
// bounded: a record from a corrupted or hostile image yields no name, never
// a wild read.

namespace blackwall::runtime {

/// The MSVC C++ throw exception code.
constexpr uint32_t kMsvcCppExceptionCode = 0xE06D7363u;

/// True when `code` is the MSVC C++ throw code.
bool IsMsvcCppException(uint32_t code);

/// Decodes the type name (or names, for a multi-catchable-type throw, joined
/// with ", ") from an EXCEPTION_RECORD's parameter array.
///
/// `exception_information` points at ExceptionInformation[0] with
/// `exception_information_count` entries; `exception_address` is the record's
/// ExceptionAddress, which fixes the image base the RVAs are relative to
/// when the record does not state one itself. `read_memory` reads `size`
/// bytes from `address` into `out` and returns false when the read must not
/// happen - in the crash reporter it is a bounded read; a test can hand it a
/// fake image instead.
///
/// Returns false when the record is not an MSVC C++ throw, the magic does not
/// match, or the type could not be read.
using ThrowInfoRead = bool (*)(uint64_t address, void* out, size_t size);

bool DecodeMsvcThrowTypes(const uintptr_t* exception_information,
                          uint32_t exception_information_count,
                          uint64_t exception_address, ThrowInfoRead read_memory,
                          std::string* out_names);

/// The demangled form of one MSVC type descriptor name: ".?AVstd@runtime_error@@"
/// becomes "std::runtime_error". Returns false when the text does not look
/// like a type descriptor name, in which case `out` is untouched.
bool DemangleMsvcTypeName(const char* name, size_t len, std::string* out);

/// The convenience form the crash reporter uses: a bounded in-process read.
/// Returns false when the record does not name a C++ exception type.
bool DecodeMsvcThrowTypesFromRecord(uint32_t exception_code,
                                    const uintptr_t* exception_information,
                                    uint32_t exception_information_count,
                                    uint64_t exception_address,
                                    std::string* out_names);

/// Issue #774: the same decode into a fixed buffer, no heap allocation, for the
/// crash report's fixed formatting path. Writes the names NUL-terminated into
/// `out_names` and answers false when the record names no type or does not fit.
bool DecodeMsvcThrowTypesFromRecordFixed(uint32_t exception_code,
                                         const uintptr_t* exception_information,
                                         uint32_t exception_information_count,
                                         uint64_t exception_address,
                                         char* out_names, size_t out_capacity);

}  // namespace blackwall::runtime
