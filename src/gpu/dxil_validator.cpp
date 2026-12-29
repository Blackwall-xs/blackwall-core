// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/dxil_validator.h"

#include <cstdio>
#include <cstdlib>

// ---------------------------------------------------------------------------
// i378: the DXIL pass-through policy.  Pure value-in value-out code, defined
// for every platform so the tests and both decision sites read one answer.
// ---------------------------------------------------------------------------
namespace blackwall::dxil {

namespace {

// ASCII-only case-insensitive compare of the variable's value against one of
// the three state words.  A longer value is not a match: `onx` is garbage,
// not `on`.
bool MatchesState(const char* value, const char* state) {
    for (size_t i = 0;; ++i) {
        const char vc = value[i];
        const char sc = state[i];
        if (sc == '\0') return vc == '\0';
        if (vc == '\0') return false;
        const char v = (vc >= 'A' && vc <= 'Z') ? static_cast<char>(vc - 'A' + 'a') : vc;
        const char s = (sc >= 'A' && sc <= 'Z') ? static_cast<char>(sc - 'A' + 'a') : sc;
        if (v != s) return false;
    }
}

}  // namespace

const char* DxilPassthroughPolicyName(DxilPassthroughPolicy policy) noexcept {
    switch (policy) {
        case DxilPassthroughPolicy::kPassThrough: return "pass-through";
        case DxilPassthroughPolicy::kRefuse: break;
    }
    return "refuse";
}

DxilPassthroughDecision ResolveDxilPassthrough(const gpu::AdapterVendorClass vendor,
                                               const char* env_value) noexcept {
    DxilPassthroughDecision decision;
    if (env_value != nullptr && env_value[0] != '\0') {
        if (MatchesState(env_value, "on")) {
            decision.from_environment = true;
            decision.policy = DxilPassthroughPolicy::kPassThrough;
            return decision;
        }
        if (MatchesState(env_value, "off")) {
            decision.from_environment = true;
            decision.policy = DxilPassthroughPolicy::kRefuse;
            return decision;
        }
        if (!MatchesState(env_value, "auto")) {
            // Garbage behaves like auto, but is reported so a typo cannot
            // silently change which side a run took.
            decision.unparseable = true;
        }
    }
    // auto, unset and empty: the vendor decides.  AMD is the vendor the
    // pass-through behaviour was measured on; every other vendor, and an
    // adapter no one could classify, resolves to the strict side - a run on
    // an unknown board is never handed an unjudged module.
    decision.policy = (vendor == gpu::AdapterVendorClass::kAmd)
                          ? DxilPassthroughPolicy::kPassThrough
                          : DxilPassthroughPolicy::kRefuse;
    return decision;
}

DxilModuleOutcome ClassifyDxilOutcome(const DxilValidationResult& result,
                                      DxilPassthroughPolicy policy) noexcept {
    if (!result.available) return DxilModuleOutcome::kUnavailable;
    if (result.passed) return DxilModuleOutcome::kValidated;
    if (result.call_failed) {
        return policy == DxilPassthroughPolicy::kPassThrough
                   ? DxilModuleOutcome::kCallFailedPassthrough
                   : DxilModuleOutcome::kCallFailedRefused;
    }
    return DxilModuleOutcome::kJudgedRefusal;
}

// #356: the runtime path's switch.  Off unless the variable names one of the
// enabling words, which is what keeps the validator off the boot's own path
// while leaving one boot able to ask for its verdict.
RuntimeValidateDecision ResolveRuntimeDxilValidation(const char* env_value) noexcept {
    RuntimeValidateDecision decision;
    if (env_value == nullptr || env_value[0] == '\0') return decision;
    if (MatchesState(env_value, "on") || MatchesState(env_value, "1") ||
        MatchesState(env_value, "true") || MatchesState(env_value, "yes")) {
        decision.enabled = true;
        return decision;
    }
    if (MatchesState(env_value, "off") || MatchesState(env_value, "0") ||
        MatchesState(env_value, "false") || MatchesState(env_value, "no")) {
        return decision;
    }
    // Anything else keeps the default and is reported, so a typo cannot put
    // the validator back on the hot path without a line saying so.
    decision.unparseable = true;
    return decision;
}

bool RuntimeDxilValidationEnabled() noexcept {
    static const bool s_enabled = [] {
        const char* raw = std::getenv(kRuntimeValidateEnv);
        const RuntimeValidateDecision decision = ResolveRuntimeDxilValidation(raw);
        if (decision.unparseable) {
            std::fprintf(stderr,
                         "[Blackwall][dxil] %s='%s' is not one of on/1/true/yes, behaving as "
                         "off (the offline batch is where the validator runs)\n",
                         kRuntimeValidateEnv, raw != nullptr ? raw : "");
            std::fflush(stderr);
        }
        return decision.enabled;
    }();
    return s_enabled;
}

}  // namespace blackwall::dxil

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "blackwall/gpu/fp_state_guard.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>



namespace blackwall::dxil {

namespace {

// COM GUIDs for IDxcValidator (from dxcapi.h, hand-rolled to avoid SDK dep).
struct Guid {
    uint32_t a;
    uint16_t b;
    uint16_t c;
    uint8_t d[8];
};

static constexpr Guid kClsidDxcValidator = {
    0x8CA3E215, 0xF728, 0x4CF3, {0x8C, 0xDD, 0x88, 0xAF, 0x91, 0x75, 0x87, 0xA1}};
static constexpr Guid kIidIdxcValidator = {
    0xA6E82BD2, 0x1FD7, 0x4826, {0x98, 0x11, 0x28, 0x57, 0xE7, 0x97, 0xF4, 0x9A}};
static constexpr Guid kIidUnknown = {
    0x00000000, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
static constexpr Guid kIidIdxcBlob = {
    0x8FBA5FB8, 0x5195, 0x40E2, {0xAC, 0x58, 0x0D, 0x98, 0x9C, 0x3A, 0x01, 0x02}};

static constexpr uint32_t kInPlaceEdit = 1;

using Hresult = int32_t;
using Object = void**;

template <typename F>
static F VtableMethod(Object obj, size_t slot) {
    // Read the vtable entry as a raw pointer-sized integer, then cast to F.
    // Object is void**, so *obj is the vtable (void*), which we treat as an
    // array of pointer-sized slots.
    const auto* vtable = reinterpret_cast<const uintptr_t*>(*obj);
    return reinterpret_cast<F>(vtable[slot]);
}

// One COM interface owned by this call: released exactly once when it is reset
// or when the guard goes out of scope.  The guard is always declared after the
// dxil.dll module handle so every interface is released before the module is
// unloaded.
struct ComObject {
    void* raw = nullptr;

    ComObject() = default;
    ComObject(const ComObject&) = delete;
    ComObject& operator=(const ComObject&) = delete;
    ~ComObject() { Reset(); }

    Object Get() const { return static_cast<Object>(raw); }
    bool Valid() const { return raw != nullptr; }
    // DxcCreateInstance writes a bare interface pointer (void*), while the
    // vtable calls take the same pointer as Object (void**).
    void** OutVoid() { return &raw; }
    Object* OutObject() { return reinterpret_cast<Object*>(&raw); }

    void Reset() {
        if (raw == nullptr) return;
        Object obj = static_cast<Object>(raw);
        raw = nullptr;
        auto release = VtableMethod<uint32_t(__stdcall*)(Object)>(obj, 2);
        release(obj);
    }
};

// The loaded dxil.dll, unloaded explicitly after every COM interface it
// created has been released.
struct ModuleHandle {
    HMODULE mod = nullptr;

    ModuleHandle() = default;
    ModuleHandle(const ModuleHandle&) = delete;
    ModuleHandle& operator=(const ModuleHandle&) = delete;
    ~ModuleHandle() { Unload(); }

    void Unload() {
        if (mod == nullptr) return;
        HMODULE current = mod;
        mod = nullptr;
        FreeLibrary(current);
    }
};

// Minimal IDxcBlob implementation for passing container data to the validator.
struct BlobVtable;
struct Blob {
    const BlobVtable* vtable;
    uint8_t* data;
    size_t len;
};

struct BlobVtable {
    Hresult(__stdcall* qi)(Blob*, const Guid*, void**);
    uint32_t(__stdcall* add_ref)(Blob*);
    uint32_t(__stdcall* release)(Blob*);
    uint8_t*(__stdcall* get_buffer_pointer)(Blob*);
    size_t(__stdcall* get_buffer_size)(Blob*);
};

static Hresult __stdcall BlobQi(Blob* self, const Guid* iid, void** out) {
    if (!iid || !out) return static_cast<Hresult>(0x80004003u);  // E_POINTER
    if (std::memcmp(iid, &kIidUnknown, sizeof(Guid)) == 0 ||
        std::memcmp(iid, &kIidIdxcBlob, sizeof(Guid)) == 0) {
        *out = self;
        return 0;
    }
    *out = nullptr;
    return static_cast<Hresult>(0x80004002u);  // E_NOINTERFACE
}
static uint32_t __stdcall BlobAddRef(Blob*) { return 1; }
static uint32_t __stdcall BlobRelease(Blob*) { return 1; }
static uint8_t* __stdcall BlobGetPtr(Blob* self) { return self->data; }
static size_t __stdcall BlobGetSize(Blob* self) { return self->len; }

static const BlobVtable kBlobVtable = {BlobQi, BlobAddRef, BlobRelease, BlobGetPtr, BlobGetSize};

static bool GuidEqual(const Guid& a, const Guid& b) {
    return std::memcmp(&a, &b, sizeof(Guid)) == 0;
}

// Find the newest dxil.dll under Windows Kits\10\bin\<ver>\x64\.
static std::string FindNewestKitsDll() {
    namespace fs = std::filesystem;
    const fs::path kits = R"(C:\Program Files (x86)\Windows Kits\10\bin)";
    if (!fs::exists(kits)) return {};

    std::string best;
    std::vector<uint64_t> best_ver;
    try {
        for (const auto& entry : fs::directory_iterator(kits)) {
            if (!entry.is_directory()) continue;
            const auto dll = entry.path() / "x64" / "dxil.dll";
            if (!fs::exists(dll)) continue;
            // Parse version from directory name (e.g., "10.0.26100.0")
            std::vector<uint64_t> ver;
            std::string name = entry.path().filename().string();
            size_t pos = 0;
            while (pos < name.size()) {
                size_t dot = name.find('.', pos);
                std::string part = (dot == std::string::npos) ? name.substr(pos) : name.substr(pos, dot - pos);
                try { ver.push_back(std::stoull(part)); } catch (...) { break; }
                if (dot == std::string::npos) break;
                pos = dot + 1;
            }
            if (ver.empty()) continue;
            if (ver > best_ver || (ver == best_ver && dll.string() > best)) {
                best_ver = std::move(ver);
                best = dll.string();
            }
        }
    } catch (...) {}
    return best;
}

// Issue #1016: the loaded dxil.dll and its validator are kept for the process
// instead of being resolved, loaded and unloaded once per shader. Every
// ValidateDxbcContainer call used to scan Windows Kits for the newest dxil.dll,
// load the module with LoadLibraryW, create a validator and free the module
// again, which paid a directory walk and a load/unload pair per module. The pair
// now lives in one cache, built on first use, and the validation call itself is
// serialised on one mutex because the cached IDxcValidator is one COM object.
// UnloadDxilValidator releases the validator and the module on demand and drops
// the cached verdict so the next call resolves the dll again.
struct DxilValidatorState {
    // Declared before the validator on purpose: the COM interface is released
    // before the module its vtable lives in is unloaded, both on the explicit
    // hook and when the process lets the cache go.
    ModuleHandle module;
    ComObject validator;
    std::string dll_path;
    std::string error;
    bool resolved = false;  // the load was tried once (success or failure)
    bool callable = false;  // module and validator are held
};

std::mutex g_validator_mutex;

DxilValidatorState& ValidatorState() {
    static DxilValidatorState state;
    return state;
}

// Loads dxil.dll and creates the validator once. Called with g_validator_mutex
// held. A failure is kept too, so a machine without dxil.dll does not pay the
// Kits scan and the load attempt on every shader.
bool EnsureValidatorLocked(DxilValidatorState& state) {
    if (state.resolved) return state.callable;
    state.resolved = true;
    state.dll_path = FindDxilDllPath();
    std::wstring wpath;
    if (!state.dll_path.empty()) {
        wpath.assign(state.dll_path.begin(), state.dll_path.end());
    }
    state.module.mod = wpath.empty() ? LoadLibraryW(L"dxil.dll") : LoadLibraryW(wpath.c_str());
    if (!state.module.mod) {
        state.error = state.dll_path.empty() ? "dxil.dll not found in search path"
                                             : "cannot load " + state.dll_path;
        return false;
    }
    auto create_fn =
        reinterpret_cast<Hresult(__stdcall*)(const Guid*, const Guid*, void**)>(
            GetProcAddress(state.module.mod, "DxcCreateInstance"));
    if (!create_fn) {
        state.error = "dxil.dll lacks DxcCreateInstance";
        state.module.Unload();
        return false;
    }
    Hresult hr = create_fn(&kClsidDxcValidator, &kIidIdxcValidator, state.validator.OutVoid());
    if (hr < 0 || !state.validator.Valid()) {
        state.validator.Reset();
        state.error = "DxcCreateInstance(validator) failed: " + std::to_string(hr);
        state.module.Unload();
        return false;
    }
    state.callable = true;
    return true;
}

}  // namespace

std::string FindDxilDllPath() {
    // Environment override
    const char* env = std::getenv("BLACKWALL_DXIL");
    if (env && env[0] != '\0') return std::string(env);
    return FindNewestKitsDll();
}

void UnloadDxilValidator() noexcept {
    std::lock_guard<std::mutex> lock(g_validator_mutex);
    DxilValidatorState& state = ValidatorState();
    // The interface goes before the module it came from, so the call that drops
    // the last reference runs inside the still-loaded dxil.dll.
    state.validator.Reset();
    state.module.Unload();
    state.dll_path.clear();
    state.error.clear();
    state.resolved = false;
    state.callable = false;
}

namespace {

struct DxilCacheKey {
    uint64_t h1 = 0;
    uint64_t h2 = 0;
    size_t size = 0;
    bool operator==(const DxilCacheKey& o) const {
        return h1 == o.h1 && h2 == o.h2 && size == o.size;
    }
};

struct DxilCacheKeyHash {
    size_t operator()(const DxilCacheKey& k) const noexcept {
        return static_cast<size_t>(k.h1 ^ (k.h2 * 0x9E3779B97F4A7C15ull) ^ (k.size * 0xBF58476D1CE4E5B9ull));
    }
};

DxilCacheKey MakeDxilCacheKey(const std::vector<uint8_t>& container) {
    uint64_t h1 = 14695981039346656037ull;
    uint64_t h2 = 0x9E3779B97F4A7C15ull;
    for (uint8_t b : container) {
        h1 ^= b;
        h1 *= 1099511628211ull;
        h2 ^= static_cast<uint64_t>(b) + 0x9E3779B97F4A7C15ull + (h2 << 6) + (h2 >> 2);
    }
    return DxilCacheKey{h1, h2, container.size()};
}

std::mutex g_dxil_result_cache_mutex;
std::unordered_map<DxilCacheKey, DxilValidationResult, DxilCacheKeyHash> g_dxil_result_cache;
constexpr size_t kMaxDxilResultCacheEntries = 65536;

}  // namespace

DxilValidationResult ValidateDxbcContainer(const std::vector<uint8_t>& container) {
    DxilValidationResult result;
    if (container.empty()) {
        result.error = "empty container";
        return result;
    }

    const DxilCacheKey cache_key = MakeDxilCacheKey(container);
    {
        std::lock_guard<std::mutex> cache_lock(g_dxil_result_cache_mutex);
        const auto it = g_dxil_result_cache.find(cache_key);
        if (it != g_dxil_result_cache.end()) {
            return it->second;
        }
    }

    // Everything from here on runs inside dxil.dll's own code: its DxcCreateInstance,
    // its validate pass, and the error-blob read-back. Guest code may have left MXCSR
    // with DAZ/FTZ set or an FP exception unmasked, and LLVM does not survive either,
    // so the whole in-process call runs under the default FP state and the guest's
    // state is restored whatever the tool does - including on the failure paths.
    const gpu::FpStateGuard fp_guard;

    // Issue #1016: the module and the validator are the cached pair, shared by
    // every call; the lock serialises the calls because one COM validator is
    // used by all of them.
    std::lock_guard<std::mutex> lock(g_validator_mutex);
    DxilValidatorState& state = ValidatorState();
    const bool ready = EnsureValidatorLocked(state);
    result.dll_path = state.dll_path;
    if (!ready) {
        result.error = state.error;
        return result;
    }
    result.available = true;
    ComObject& validator = state.validator;
    Hresult hr = 0;

    // Prepare blob with a mutable copy of the container (InPlaceEdit may modify it)
    std::vector<uint8_t> buf(container);
    Blob blob{&kBlobVtable, buf.data(), buf.size()};

    // Call IDxcValidator::Validate (vtable slot 3)
    using ValidateFn = Hresult(__stdcall*)(Object, Blob*, uint32_t, Object*);
    auto validate = VtableMethod<ValidateFn>(validator.Get(), 3);
    ComObject op_result;
    hr = validate(validator.Get(), &blob, kInPlaceEdit, op_result.OutObject());
    if (hr < 0 || !op_result.Valid()) {
        // The tool failed on this call: dxil.dll has been seen to answer one
        // with a bare error HRESULT and no operation result, which says nothing
        // about the container.  The caller gets `call_failed` so it can pass
        // the module through with its own accounting instead of treating the
        // call's failure as the container's verdict.  Release any result it
        // still returned; the cached validator stays loaded for the next module.
        op_result.Reset();
        result.call_failed = true;
        result.call_hr = static_cast<uint32_t>(hr);
        char call_buf[32];
        std::snprintf(call_buf, sizeof(call_buf), "0x%08x", static_cast<uint32_t>(hr));
        result.error = "Validate call failed: " + std::string(call_buf);
        return result;
    }

    // GetStatus (slot 3 of IDxcOperationResult)
    using GetStatusFn = Hresult(__stdcall*)(Object, Hresult*);
    auto get_status = VtableMethod<GetStatusFn>(op_result.Get(), 3);
    Hresult status = 0;
    get_status(op_result.Get(), &status);

    if (status >= 0) {
        result.passed = true;
    } else {
        // GetErrorBuffer (slot 5 of IDxcOperationResult)
        using GetErrorsFn = Hresult(__stdcall*)(Object, Object*);
        auto get_errors = VtableMethod<GetErrorsFn>(op_result.Get(), 5);
        ComObject err_blob;
        if (get_errors(op_result.Get(), err_blob.OutObject()) >= 0 && err_blob.Valid()) {
            using BufPtrFn = uint8_t*(__stdcall*)(Object);
            using BufSizeFn = size_t(__stdcall*)(Object);
            auto ptr_fn = VtableMethod<BufPtrFn>(err_blob.Get(), 3);
            auto size_fn = VtableMethod<BufSizeFn>(err_blob.Get(), 4);
            const uint8_t* p = ptr_fn(err_blob.Get());
            size_t n = size_fn(err_blob.Get());
            if (p && n > 0) {
                // Trim trailing NULs and whitespace
                while (n > 0 && (p[n - 1] == '\0' || p[n - 1] == '\n' || p[n - 1] == '\r')) --n;
                result.error.assign(reinterpret_cast<const char*>(p), n);
            }
            err_blob.Reset();
        }
        if (result.error.empty()) {
            char buf_hex[32];
            std::snprintf(buf_hex, sizeof(buf_hex), "rejected (0x%08x)", static_cast<uint32_t>(status));
            result.error = buf_hex;
        }
    }

    // Only the per-call operation result goes: the module and the validator are
    // the cached pair and stay loaded for the next module.
    op_result.Reset();
    if (!result.call_failed) {
        std::lock_guard<std::mutex> cache_lock(g_dxil_result_cache_mutex);
        if (g_dxil_result_cache.size() >= kMaxDxilResultCacheEntries) {
            g_dxil_result_cache.clear();
        }
        g_dxil_result_cache.emplace(cache_key, result);
    }
    return result;
}

}  // namespace blackwall::dxil

#else  // !_WIN32

namespace blackwall::dxil {

std::string FindDxilDllPath() { return {}; }

DxilValidationResult ValidateDxbcContainer(const std::vector<uint8_t>&) {
    DxilValidationResult r;
    r.error = "dxil validation requires Windows";
    return r;
}

void UnloadDxilValidator() noexcept {}

}  // namespace blackwall::dxil

#endif  // _WIN32
