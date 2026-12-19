// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// F29 - the plain-C structured-exception guard around the driver's pipeline
// compiler.
//
// Only one function in this file uses `__try`, and it owns nothing but scalars:
// the description, the modules and the out pointer a compile needs live in the
// caller's context, reached through a C function pointer. That split is what makes
// the guard legal under MSVC's /EHsc - a function that would have to unwind a C++
// object cannot use `__try` at all (C2712) - and it is why the guard can be called
// from inside the COM creation paths without changing what those paths own.
//
// The filter copies the exception code and the faulting address out of the
// exception record and nothing else: it runs in the exception's own context, so it
// does no allocation, no formatting and no logging. The record is finished,
// resolved to a module and its RVA, printed and stored by the caller-side
// function below, after the guard has returned to ordinary control flow.

#include "blackwall/gpu/pso_seh_guard.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace {

std::atomic<uint64_t> g_fault_count{0};
// The records themselves, written in order and read by index. A reader takes the
// mutex so it cannot observe a slot mid-write.
std::mutex g_fault_mutex;
BwPsoCompileFault g_faults[BW_PSO_SEH_FAULT_SLOTS] = {};
uint32_t g_fault_slots_used = 0;
// The faulting addresses already described on stderr, so a driver that faults on
// every state of a frame prints once instead of once per state.
constexpr uint32_t kLoggedAddresses = 32;
uint64_t g_logged_addresses[kLoggedAddresses] = {};
uint32_t g_logged_count = 0;

// Case-insensitive comparison against one lower-case word, whole string only.
bool MatchesWord(const char* value, const char* word) {
    if (value == nullptr || word == nullptr) return false;
    size_t i = 0;
    for (; value[i] != '\0' && word[i] != '\0'; ++i) {
        char c = value[i];
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if (c != word[i]) return false;
    }
    return value[i] == '\0' && word[i] == '\0';
}

void CopyText(char* destination, size_t capacity, const char* source) {
    if (destination == nullptr || capacity == 0) return;
    destination[0] = '\0';
    if (source == nullptr) return;
    size_t written = 0;
    while (source[written] != '\0' && written + 1 < capacity) {
        destination[written] = source[written];
        ++written;
    }
    destination[written] = '\0';
}

#if defined(_WIN32)
// The file name of the module holding `address`, without its directory, and the
// module's base. An address no module owns answers an empty name and a zero base.
void ResolveModule(uint64_t address, char* out_name, size_t name_chars, uint64_t* out_base) {
    if (out_name != nullptr && name_chars != 0) out_name[0] = '\0';
    if (out_base != nullptr) *out_base = 0;
    if (address == 0) return;
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(static_cast<uintptr_t>(address)), &module) ||
        module == nullptr) {
        return;
    }
    if (out_base != nullptr) *out_base = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(module));
    wchar_t full[MAX_PATH] = {};
    const DWORD length = GetModuleFileNameW(module, full, static_cast<DWORD>(MAX_PATH));
    if (length == 0) return;
    const wchar_t* name = full;
    for (DWORD i = 0; i < length; ++i) {
        if (full[i] == L'\\' || full[i] == L'/') name = &full[i] + 1;
    }
    if (out_name == nullptr || name_chars == 0) return;
    const int converted = WideCharToMultiByte(CP_UTF8, 0, name, -1, out_name,
                                              static_cast<int>(name_chars), nullptr, nullptr);
    if (converted <= 0) out_name[0] = '\0';
}
#else
void ResolveModule(uint64_t, char* out_name, size_t name_chars, uint64_t* out_base) {
    if (out_name != nullptr && name_chars != 0) out_name[0] = '\0';
    if (out_base != nullptr) *out_base = 0;
}
#endif

// Records the fault the guard caught: resolves the address, prints one line about
// the address the first time it is seen, and keeps the record for `FaultAt`.
// Issue #575: the record also carries the compute shape and the refusal the call
// answers with, so a contained compute fault names the shape it was building.
void RecordFault(uint32_t exception_code, uint64_t fault_address, const char* what,
                 uint64_t state_digest, uint64_t shader_hash, uint32_t compute_shape,
                 long refusal, BwPsoCompileFault* out_fault) {
    BwPsoCompileFault fault{};
    fault.handled = 1;
    fault.code = exception_code;
    fault.fault_address = fault_address;
    fault.state_digest = state_digest;
    fault.shader_hash = shader_hash;
    fault.compute_shape = compute_shape;
    CopyText(fault.what, sizeof(fault.what), what);
    ResolveModule(fault_address, fault.module, sizeof(fault.module), &fault.module_base);
    if (fault.module_base != 0 && fault_address >= fault.module_base) {
        fault.module_rva = fault_address - fault.module_base;
    }

    bool print = false;
    {
        std::lock_guard<std::mutex> lock(g_fault_mutex);
        bool seen = false;
        for (uint32_t i = 0; i < g_logged_count; ++i) {
            if (g_logged_addresses[i] == fault_address) seen = true;
        }
        if (!seen && g_logged_count < kLoggedAddresses) {
            g_logged_addresses[g_logged_count++] = fault_address;
            print = true;
        }
        g_faults[g_fault_slots_used % BW_PSO_SEH_FAULT_SLOTS] = fault;
        ++g_fault_slots_used;
    }
    if (print) {
        if (refusal == BW_PSO_SEH_E_COMPILE_FAULT) {
            std::fprintf(stderr,
                         "[Blackwall][d3d12_xs] %s faulted: exception 0x%08lx at %s+0x%llx "
                         "(address 0x%llx), state %016llx, shader %016llx, shape %s; the "
                         "state is refused with 0x%08lx\n",
                         fault.what[0] != '\0' ? fault.what : "pipeline compile",
                         static_cast<unsigned long>(fault.code),
                         fault.module[0] != '\0' ? fault.module : "unknown-module",
                         static_cast<unsigned long long>(fault.module_rva),
                         static_cast<unsigned long long>(fault.fault_address),
                         static_cast<unsigned long long>(fault.state_digest),
                         static_cast<unsigned long long>(fault.shader_hash),
                         BwPsoComputeShapeName(compute_shape),
                         static_cast<unsigned long>(static_cast<uint32_t>(refusal)));
        } else {
            std::fprintf(stderr,
                         "[Blackwall][d3d12_xs] %s faulted: exception 0x%08lx at %s+0x%llx "
                         "(address 0x%llx), state %016llx, shader %016llx; the state is "
                         "refused with E_FAIL\n",
                         fault.what[0] != '\0' ? fault.what : "pipeline compile",
                         static_cast<unsigned long>(fault.code),
                         fault.module[0] != '\0' ? fault.module : "unknown-module",
                         static_cast<unsigned long long>(fault.module_rva),
                         static_cast<unsigned long long>(fault.fault_address),
                         static_cast<unsigned long long>(fault.state_digest),
                         static_cast<unsigned long long>(fault.shader_hash));
        }
        std::fflush(stderr);
    }
    if (out_fault != nullptr) *out_fault = fault;
}

}  // namespace

#if defined(_WIN32)

// The filter. It runs inside the exception's context, so it copies the two values
// the record needs and asks for the handler; the record itself is finished by
// `RecordFault` after the guarded call has returned.
static long BwPsoCaptureFaultOf(struct _EXCEPTION_POINTERS* information, uint32_t* exception_code,
                               uint64_t* fault_address) {
    if (information == nullptr || information->ExceptionRecord == nullptr) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const uint32_t code = information->ExceptionRecord->ExceptionCode;
    // Only the access-violation class is the driver compiler fault this guard
    // contains. Any other exception is handed on to the process's own handlers.
    if (BwPsoGuardHandlesCode(code) == 0) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (exception_code != nullptr) *exception_code = code;
    if (fault_address != nullptr) {
        *fault_address =
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(information->ExceptionRecord->ExceptionAddress));
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

#endif

extern "C" long BW_PSO_SEH_CALL BwPsoGuardedComputeCompile(
    BwPsoCompileBody body, void* context, const char* what, uint64_t state_digest,
    uint64_t shader_hash, uint32_t compute_shape, int32_t contain, BwPsoCompileFault* out_fault) {
    // Scalars only: this function may not own anything that needs unwinding.
    const long refusal = contain != 0 ? BW_PSO_SEH_E_COMPILE_FAULT : BW_PSO_SEH_E_FAIL;
    long result = refusal;
    uint32_t exception_code = 0;
    uint64_t fault_address = 0;
    int32_t faulted = 0;
    if (out_fault != nullptr) std::memset(out_fault, 0, sizeof(*out_fault));
    if (body == nullptr) return refusal;
#if defined(_WIN32)
    __try {
        result = body(context);
    } __except (BwPsoCaptureFaultOf(GetExceptionInformation(), &exception_code, &fault_address)) {
        faulted = 1;
        result = refusal;
    }
#else
    result = body(context);
#endif
    if (faulted != 0) {
        g_fault_count.fetch_add(1, std::memory_order_relaxed);
        RecordFault(exception_code, fault_address, what, state_digest, shader_hash, compute_shape,
                    refusal, out_fault);
    }
    return result;
}

extern "C" long BW_PSO_SEH_CALL BwPsoGuardedCompile(BwPsoCompileBody body, void* context,
                                                    const char* what, uint64_t state_digest,
                                                    uint64_t shader_hash,
                                                    BwPsoCompileFault* out_fault) {
    // Issue #575: the shared guard, with no shape and the E_FAIL answer every
    // caller got before the compute containment existed.
    return BwPsoGuardedComputeCompile(body, context, what, state_digest, shader_hash,
                                      BW_PSO_COMPUTE_SHAPE_PLAIN, 0, out_fault);
}

extern "C" const char* BW_PSO_SEH_CALL BwPsoComputeShapeName(uint32_t compute_shape) {
    const uint32_t shape = compute_shape & (BW_PSO_COMPUTE_SHAPE_SPILL_ARENA |
                                            BW_PSO_COMPUTE_SHAPE_DESCRIPTOR_TABLE);
    switch (shape) {
        case BW_PSO_COMPUTE_SHAPE_PLAIN:
            return "plain";
        case BW_PSO_COMPUTE_SHAPE_SPILL_ARENA:
            return "spill-arena";
        case BW_PSO_COMPUTE_SHAPE_DESCRIPTOR_TABLE:
            return "descriptor-table";
        case BW_PSO_COMPUTE_SHAPE_SPILL_ARENA | BW_PSO_COMPUTE_SHAPE_DESCRIPTOR_TABLE:
            return "spill-arena+descriptor-table";
        default:
            return "unknown-shape";
    }
}

extern "C" int32_t BW_PSO_SEH_CALL BwPsoGuardHandlesCode(uint32_t exception_code) {
    // EXCEPTION_ACCESS_VIOLATION and EXCEPTION_IN_PAGE_ERROR. The numeric codes
    // are spelled here so this header needs no Windows SDK.
    return exception_code == 0xC0000005u || exception_code == 0xC0000006u ? 1 : 0;
}

extern "C" BwPsoGuardPolicy BW_PSO_SEH_CALL BwPsoGuardPolicyFromValue(const char* value) {
    // Auto is on for every adapter vendor. The guard caught driver compiler
    // faults on every vendor before issue #525, and the issue asked for an
    // override switch on top of the default, not for a vendor cut.
    BwPsoGuardPolicy policy{};
    policy.enabled = 1;
    if (value == nullptr || value[0] == '\0') return policy;
    if (MatchesWord(value, "on") || MatchesWord(value, "1") || MatchesWord(value, "true") ||
        MatchesWord(value, "yes")) {
        policy.enabled = 1;
        policy.from_environment = 1;
        return policy;
    }
    if (MatchesWord(value, "off") || MatchesWord(value, "0") || MatchesWord(value, "false") ||
        MatchesWord(value, "no")) {
        policy.enabled = 0;
        policy.from_environment = 1;
        return policy;
    }
    if (!MatchesWord(value, "auto")) {
        // Garbage behaves as auto, and is reported so a typo cannot silently
        // choose the side a run took.
        policy.unparseable = 1;
    }
    return policy;
}

extern "C" uint64_t BW_PSO_SEH_CALL BwPsoGuardFaultCount(void) {
    return g_fault_count.load(std::memory_order_relaxed);
}

extern "C" int32_t BW_PSO_SEH_CALL BwPsoGuardFaultAt(uint32_t index, BwPsoCompileFault* out_fault) {
    if (out_fault == nullptr) return -1;
    std::lock_guard<std::mutex> lock(g_fault_mutex);
    if (index >= g_fault_slots_used || index >= BW_PSO_SEH_FAULT_SLOTS) return -1;
    *out_fault = g_faults[index % BW_PSO_SEH_FAULT_SLOTS];
    return 0;
}

extern "C" void BW_PSO_SEH_CALL BwPsoGuardResetFaults(void) {
    std::lock_guard<std::mutex> lock(g_fault_mutex);
    std::memset(g_faults, 0, sizeof(g_faults));
    g_fault_slots_used = 0;
    g_logged_count = 0;
    // The run's total is not reset: it says how many faults the process caught.
}
