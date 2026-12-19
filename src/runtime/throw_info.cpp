// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/runtime/throw_info.h"

#include <cstring>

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

// The magic values the thrower stamps into ExceptionInformation[0]. 0x19930520
// is VC6 and later; the two newer values carry extra fields the decoder does
// not need.
constexpr uintptr_t kThrowMagicBase = 0x19930520u;

// The x64 layouts, all offsets in bytes and all cross-references 32-bit RVAs
// against the module base (ehdata.h, x64 form).
struct ThrowInfoX64 {
    uint32_t attributes;
    uint32_t pmfn_unwind;
    uint32_t p_forward_compat;
    uint32_t p_catchable_type_array;
};
static_assert(sizeof(ThrowInfoX64) == 16, "x64 ThrowInfo layout");

struct CatchableTypeArrayX64 {
    int32_t count;
    // uint32_t arrayOfCatchableTypes[count] follows.
};
static_assert(sizeof(CatchableTypeArrayX64) == 4, "x64 CatchableTypeArray layout");

struct CatchableTypeX64 {
    uint32_t properties;
    uint32_t p_type;       // RVA of the TypeDescriptor
    int32_t this_displacement_mdisp;
    int32_t this_displacement_pdisp;
    int32_t this_displacement_vdisp;
    uint32_t size_or_offset;
    uint32_t copy_function;
};
static_assert(sizeof(CatchableTypeX64) == 28, "x64 CatchableType layout");

struct TypeDescriptorHeaderX64 {
    uint64_t vftable;  // full pointer, not an RVA
    uint64_t spare;
    // char name[] follows, NUL-terminated.
};
static_assert(sizeof(TypeDescriptorHeaderX64) == 16, "x64 TypeDescriptor layout");

constexpr uint32_t kMaxCatchableTypes = 16;      // more means a corrupted array
constexpr size_t kMaxTypeNameLength = 256;

size_t BoundedStrlen(const char* text, size_t cap) {
    size_t len = 0;
    while (len < cap && text[len] != 0) ++len;
    return len;
}

// The image base the RVAs are relative to: the allocation the exception
// address lives in, which for code is the module the thrower ran from. The
// walk stops at the allocation boundary and reports zero when the address is
// outside anything mapped, so a bogus record yields no base and no decode.
#if defined(_WIN32)
uint64_t ImageBaseForAddress(uint64_t address) {
    if (address == 0) return 0;
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(reinterpret_cast<void*>(address), &mbi, sizeof(mbi)) == 0) {
        return 0;
    }
    if (mbi.Type != MEM_IMAGE) return 0;
    return reinterpret_cast<uint64_t>(mbi.AllocationBase);
}
#endif

// The bounded in-process read the crash reporter uses. VirtualQuery bounds
// the region first; the __try guard covers the window between the query and
// the copy, which a concurrent unmap could open. A dump must never fault.
#if defined(_WIN32)
bool BoundedInProcessRead(uint64_t address, void* out, size_t size) {
    if (address == 0 || size == 0) return false;
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(reinterpret_cast<void*>(static_cast<uintptr_t>(address)),
                     &mbi, sizeof(mbi)) == 0) {
        return false;
    }
    if (mbi.State != MEM_COMMIT) return false;
    const uint32_t read_flags = PAGE_READONLY | PAGE_READWRITE |
                                PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                                PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if ((mbi.Protect & read_flags) == 0) return false;
    const uint64_t region_end =
        reinterpret_cast<uint64_t>(mbi.BaseAddress) + mbi.RegionSize;
    if (address + size > region_end) return false;
    __try {
        std::memcpy(out, reinterpret_cast<const void*>(
                             static_cast<uintptr_t>(address)), size);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
#endif

// Issue #774: the crash path decodes into a fixed buffer, so the parser appends
// into a bounded text target instead of a std::string.
struct ThrowText {
    char* data;
    size_t capacity;
    size_t used = 0;
    ThrowText(char* buffer, size_t size) : data(buffer), capacity(size) {
        if (capacity > 0) data[0] = '\0';
    }
    bool Append(const char* text, size_t count) {
        if (count == 0) return true;
        if (used + count >= capacity) return false;
        std::memcpy(data + used, text, count);
        used += count;
        data[used] = '\0';
        return true;
    }
};

// ".?AVstd@runtime_error@@" and its siblings. The leading token says what the
// type is: ".?A" marks a data type and the next character the kind (V class,
// U struct, T union, W4 a 4-byte enum); P, Q and S prefixes in front of the
// A are pointer and array decorations. The name after it is
// name@scope@scope@@, the first component the type itself and the rest the
// enclosing scopes, the trailing @@ closing the name.
bool DemangleInto(const char* name, size_t len, ThrowText* out) {
    if (!name || len < 6 || name[0] != '.' || name[1] != '?') return false;
    size_t at = 2;
    auto is_kind = [](const char c) {
        return c == 'V' || c == 'U' || c == 'T' || c == 'W' || c == 'Z' ||
               c == 'X' || c == 'D' || c == 'N' || c == 'O';
    };
    // Pointer and array decorations come before the data-type marker. An 'A'
    // here is only a reference prefix when the character after it is not the
    // kind that follows the data-type marker; plain ".?AV..." must stop on
    // its own A, not swallow it.
    while (at < len && (name[at] == 'P' || name[at] == 'Q' ||
                        name[at] == 'S' || name[at] == 'Y' ||
                        (name[at] == 'A' && at + 1 < len &&
                         !is_kind(name[at + 1])))) {
        ++at;
    }
    if (at >= len || name[at] != 'A') return false;
    ++at;
    if (at >= len) return false;
    const char kind = name[at];
    if (is_kind(kind)) {
        ++at;
        if (kind == 'W' && at < len && name[at] == '4') ++at;  // W4 enum
    } else {
        return false;
    }
    if (at >= len) return false;
    // The components run name@scope@scope@@: the first is the type itself, the
    // rest its enclosing scopes. A template or array decoration can appear;
    // the decoder keeps what it understands and stops at the first character it
    // cannot place. Each component is a slice of the descriptor name.
    struct Slice {
        size_t start = 0;
        size_t length = 0;
    };
    Slice components[16];
    unsigned component_count = 0;
    size_t current_start = 0;
    size_t current_length = 0;
    auto commit = [&]() {
        if (current_length != 0 && component_count < 16) {
            components[component_count++] = Slice{current_start, current_length};
        }
        current_length = 0;
    };
    while (at < len) {
        const char c = name[at];
        if (c == '@') {
            if (at + 1 < len && name[at + 1] == '@') {
                ++at;  // the @@ terminator; what accumulated is the last part
                break;
            }
            commit();
            ++at;
            current_start = at;
            continue;
        }
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '$' || c == '<' ||
            c == '>') {
            if (current_length == 0) current_start = at;
            ++current_length;
            ++at;
            continue;
        }
        break;  // an unknown decoration: keep what was parsed
    }
    commit();
    if (component_count == 0) return false;
    // The string order is innermost first: name@scope@scope@@. The first
    // component is the type itself, the rest its enclosing scopes from the
    // deepest out, so the printed form is scope::...::name.
    for (unsigned i = component_count - 1; i > 0; --i) {
        if (!out->Append(name + components[i].start, components[i].length)) return false;
        if (!out->Append("::", 2)) return false;
    }
    return out->Append(name + components[0].start, components[0].length);
}

// The whole decode into a fixed buffer. The public forms wrap this one, so the
// std::string report and the allocation-free crash path decode identically.
bool DecodeThrowInto(const uintptr_t* exception_information,
                     uint32_t exception_information_count,
                     uint64_t exception_address, ThrowInfoRead read_memory,
                     char* out_names, size_t out_capacity) {
    if (!exception_information || exception_information_count < 2 ||
        !read_memory || !out_names || out_capacity == 0) {
        return false;
    }
    if (exception_information[0] < kThrowMagicBase ||
        exception_information[0] > kThrowMagicBase + 8) {
        return false;
    }
    // The ThrowInfo and CatchableType structures carry 32-bit RVAs against
    // the image base (ehdata.h, x64 form). Which parameter holds the
    // ThrowInfo, and what that value is relative to, differs between
    // toolchains: the retail MSVC the guest titles ship with records the
    // ThrowInfo at index 1, while the toolchain this runner itself is built
    // with records the exception object at index 1, the ThrowInfo pointer at
    // index 2 and the image base explicitly at index 3. The decode therefore
    // validates every candidate against the structure's own invariants and
    // takes the first one that holds: a wrong candidate rejects on the
    // attribute word, the array count, or the type-descriptor name, never on
    // a blind read.

    // The base the RVAs are relative to: the module the exception address
    // lives in when it is mapped, and the base a record that carries one
    // states explicitly. Either alone is enough.
    uint64_t bases[2];
    unsigned base_count = 0;
#if defined(_WIN32)
    const uint64_t from_address = ImageBaseForAddress(exception_address);
    if (from_address != 0) bases[base_count++] = from_address;
#endif
    if (exception_information_count >= 4) {
        const uint64_t stated = exception_information[3];
        // A stated image base is a full user-space pointer, 64 KB aligned
        // like every module base on x64; anything else is not a base.
        if (stated >= 0x10000ull && stated < 0x0000800000000000ull &&
            (stated & 0xFFFFull) == 0 &&
            (base_count == 0 || stated != bases[0]) && base_count < 2) {
            bases[base_count++] = stated;
        }
    }
    if (base_count == 0) {
        // Without a mapped exception address or a stated base an RVA-only
        // record cannot be resolved; the decode is refused rather than
        // guessed.
        return false;
    }

    // One candidate ThrowInfo address, decoded or rejected on the
    // structure's own invariants.
    auto try_decode = [&](uint64_t image_base,
                          uint64_t throw_info_address) -> bool {
        ThrowInfoX64 throw_info;
        if (!read_memory(throw_info_address, &throw_info,
                         sizeof(throw_info))) {
            return false;
        }
        // A real attributes word is a small flag set; an object pointer or
        // a vtable low dword read here is not.
        if (throw_info.attributes > 0x0000FFFFu) return false;
        if (throw_info.p_catchable_type_array == 0) return false;
        const uint64_t array_address =
            image_base + throw_info.p_catchable_type_array;
        CatchableTypeArrayX64 array;
        if (!read_memory(array_address, &array, sizeof(array))) return false;
        if (array.count <= 0 ||
            array.count > static_cast<int32_t>(kMaxCatchableTypes)) {
            return false;
        }

        char names[4096] = {};
        ThrowText text(names, sizeof(names));
        bool any = false;
        for (int32_t i = 0; i < array.count; ++i) {
            // The array holds one 32-bit RVA per catchable type, and each
            // named structure carries the RVA of its type descriptor.
            uint32_t entry_rva = 0;
            const uint64_t entry_address =
                array_address + sizeof(CatchableTypeArrayX64) +
                static_cast<uint64_t>(i) * 4;
            if (!read_memory(entry_address, &entry_rva, sizeof(entry_rva))) {
                return false;
            }
            if (entry_rva == 0) return false;
            CatchableTypeX64 catchable;
            if (!read_memory(image_base + entry_rva, &catchable,
                             sizeof(catchable))) {
                return false;
            }
            if (catchable.p_type == 0) return false;
            const uint64_t type_address = image_base + catchable.p_type;
            TypeDescriptorHeaderX64 header;
            if (!read_memory(type_address, &header, sizeof(header))) {
                return false;
            }
            char name[kMaxTypeNameLength];
            if (!read_memory(type_address + sizeof(header), name,
                             sizeof(name) - 1)) {
                return false;
            }
            name[sizeof(name) - 1] = 0;
            // A type descriptor name always starts with the ".?" decoration;
            // anything else is a wrong candidate, not a type.
            if (name[0] != '.' || name[1] != '?') return false;
            const size_t len = BoundedStrlen(name, sizeof(name) - 1);
            char demangled[640] = {};
            ThrowText demangled_text(demangled, sizeof(demangled));
            // The raw descriptor name is still worth having when the decoder
            // cannot dress it up.
            const bool dressed = DemangleInto(name, len, &demangled_text);
            if (any && !text.Append(", ", 2)) return false;
            if (!text.Append(dressed ? demangled : name, dressed ? demangled_text.used : len)) {
                return false;
            }
            any = true;
        }
        if (!any) return false;
        const size_t count = text.used < out_capacity - 1 ? text.used : out_capacity - 1;
        std::memcpy(out_names, names, count);
        out_names[count] = '\0';
        return true;
    };

    // The candidate ThrowInfo references: both the indices toolchains have
    // been seen to use, each as a full pointer and as an RVA. Validation
    // sorts them out.
    for (unsigned b = 0; b < base_count; ++b) {
        for (uint32_t index = 1;
             index < exception_information_count && index < 3; ++index) {
            const uintptr_t field = exception_information[index];
            if (field == 0) continue;
            if (field > 0xFFFFFFFFull) {
                // A full-pointer candidate; a stack or heap address read as
                // a ThrowInfo fails the invariants above.
                if (try_decode(bases[b], field)) return true;
            } else {
                if (try_decode(bases[b],
                               bases[b] + static_cast<uint32_t>(field))) {
                    return true;
                }
                // A full pointer that happens to fit 32 bits also tries as
                // a raw address.
                if (try_decode(bases[b], field)) return true;
            }
        }
    }
    return false;
}

}  // namespace

bool IsMsvcCppException(uint32_t code) {
    return code == kMsvcCppExceptionCode;
}

bool DemangleMsvcTypeName(const char* name, size_t len, std::string* out) {
    if (out == nullptr) return false;
    char buffer[640] = {};
    ThrowText text(buffer, sizeof(buffer));
    if (!DemangleInto(name, len, &text)) return false;
    *out = buffer;
    return true;
}

bool DecodeMsvcThrowTypes(const uintptr_t* exception_information,
                          uint32_t exception_information_count,
                          uint64_t exception_address, ThrowInfoRead read_memory,
                          std::string* out_names) {
    if (out_names == nullptr) return false;
    char buffer[4096] = {};
    if (!DecodeThrowInto(exception_information, exception_information_count,
                         exception_address, read_memory, buffer, sizeof(buffer))) {
        return false;
    }
    *out_names = buffer;
    return true;
}

bool DecodeMsvcThrowTypesFromRecord(uint32_t exception_code,
                                    const uintptr_t* exception_information,
                                    uint32_t exception_information_count,
                                    uint64_t exception_address,
                                    std::string* out_names) {
    if (!IsMsvcCppException(exception_code)) return false;
#if defined(_WIN32)
    return DecodeMsvcThrowTypes(exception_information,
                                exception_information_count, exception_address,
                                &BoundedInProcessRead, out_names);
#else
    (void)exception_information;
    (void)exception_information_count;
    (void)exception_address;
    (void)out_names;
    return false;
#endif
}

bool DecodeMsvcThrowTypesFromRecordFixed(uint32_t exception_code,
                                         const uintptr_t* exception_information,
                                         uint32_t exception_information_count,
                                         uint64_t exception_address,
                                         char* out_names, size_t out_capacity) {
    if (out_names == nullptr || out_capacity == 0) return false;
    out_names[0] = '\0';
    if (!IsMsvcCppException(exception_code)) return false;
#if defined(_WIN32)
    return DecodeThrowInto(exception_information, exception_information_count,
                           exception_address, &BoundedInProcessRead, out_names,
                           out_capacity);
#else
    (void)exception_information;
    (void)exception_information_count;
    (void)exception_address;
    return false;
#endif
}

}  // namespace blackwall::runtime
