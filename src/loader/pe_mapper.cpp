// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/loader/pe_mapper.h"
#include "blackwall/loader/api_set.h"
#include "blackwall/loader/console_insn.h"
#include "blackwall/loader/load_config.h"
#include "blackwall/loader/pe_tls.h"
#include "blackwall/loader/tls_slot0.h"
#include "blackwall/loader/title_thread_attach.h"
#include "blackwall/runtime/boot_trace.h"
#include "blackwall/runtime/console_reservation.h"
#include "blackwall/runtime/hle_api.h"

#include "guest_modules.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace blackwall {

namespace {

// The route an import took, as the start-up trace names it.
const char* RouteName(ImportResolutionKind kind) {
    switch (kind) {
        case ImportResolutionKind::HleRegistry:
            return "hle";
        case ImportResolutionKind::HostDll:
            return "host";
        case ImportResolutionKind::TitleDll:
            return "title-dll";
        case ImportResolutionKind::StubThunk:
            return "stub";
    }
    return "unknown";
}

#if defined(_WIN32)
// Host-process registrations made for a mapped image; undone in Unmap().
struct LoaderState {
    guest::TlsBinding tls;
    PeTlsStaticBlock static_tls;
    // The image's guest TLS slot-0 redirection (F33), undone before the image is
    // released.
    TlsSlot0Redirect tls_slot0;
    // The image's LOAD_CONFIG cookie and CFG pointers, restored before release.
    LoadConfigState load_config;
    PRUNTIME_FUNCTION function_table = nullptr;
    uint8_t* registered_base = nullptr;
};

// True when [rva, rva + size) lies inside the committed image. Both terms are
// widened to 64 bits so a crafted RVA/size pair cannot wrap the sum. The image
// is one VirtualAlloc of exactly SizeOfImage bytes, so the first byte past it is
// not part of the object and must never be read.
bool PeRangeInImage(uint64_t rva, uint64_t size, size_t image_size) {
    return rva <= image_size && size <= static_cast<uint64_t>(image_size) - rva;
}

// True when the PE string at `rva` is NUL-terminated before the end of the
// image. Bounding where a name starts is not enough: a name that starts inside
// the image and only ends past it is still an out-of-image read.
bool PeStringInImage(const uint8_t* image, size_t image_size, uint64_t rva) {
    if (!image || !PeRangeInImage(rva, 1, image_size)) {
        return false;
    }
    return std::memchr(image + rva, 0, image_size - static_cast<size_t>(rva)) != nullptr;
}

// Copies the NUL-terminated PE string at `rva`; false when it leaves the image.
bool PeStringAt(const uint8_t* image, size_t image_size, uint64_t rva, std::string* out) {
    if (!PeStringInImage(image, image_size, rva)) {
        return false;
    }
    out->assign(reinterpret_cast<const char*>(image + rva));
    return true;
}

// Walks the export directory and confirms that the directory, its three
// address/name/ordinal arrays and every exported name stay inside the image.
// Returns a message for the first range that leaves it, else nullptr.
const char* CheckExportDirectory(const uint8_t* image, size_t image_size, uint64_t dir_rva,
                                 uint64_t dir_size) {
    if (!PeRangeInImage(dir_rva, sizeof(IMAGE_EXPORT_DIRECTORY), image_size) ||
        (dir_size != 0 && !PeRangeInImage(dir_rva, dir_size, image_size))) {
        return "Export directory exceeds PE image size";
    }
    const auto* exp = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(image + dir_rva);
    if (exp->NumberOfFunctions != 0 &&
        !PeRangeInImage(exp->AddressOfFunctions,
                        static_cast<uint64_t>(exp->NumberOfFunctions) * sizeof(uint32_t),
                        image_size)) {
        return "Export address table is out of bounds";
    }
    if (exp->NumberOfNames != 0 &&
        !PeRangeInImage(exp->AddressOfNames,
                        static_cast<uint64_t>(exp->NumberOfNames) * sizeof(uint32_t),
                        image_size)) {
        return "Export name table is out of bounds";
    }
    if (exp->NumberOfNames != 0 &&
        !PeRangeInImage(exp->AddressOfNameOrdinals,
                        static_cast<uint64_t>(exp->NumberOfNames) * sizeof(uint16_t),
                        image_size)) {
        return "Export ordinal table is out of bounds";
    }
    const auto* names = reinterpret_cast<const uint32_t*>(image + exp->AddressOfNames);
    for (DWORD i = 0; i < exp->NumberOfNames; ++i) {
        if (!PeStringInImage(image, image_size, names[i])) {
            return "Export name is out of bounds";
        }
    }
    return nullptr;
}

// Checks every PE directory the mapper dereferences or hands to the host loader
// before that happens. AddressOfCallBacks is a VA, so it is converted back to an
// RVA and the callback array is walked slot by slot inside the image; an array
// without a terminating null slot is rejected instead of followed. Returns a
// message for the first directory that leaves the image, else nullptr.
const char* CheckPeDirectories(const uint8_t* image, size_t image_size, uint64_t image_base,
                               const IMAGE_NT_HEADERS64* nt) {
    const DWORD dir_count = nt->OptionalHeader.NumberOfRvaAndSizes;
    const auto& dirs = nt->OptionalHeader.DataDirectory;

    if (dir_count > IMAGE_DIRECTORY_ENTRY_TLS &&
        dirs[IMAGE_DIRECTORY_ENTRY_TLS].VirtualAddress != 0) {
        const uint64_t tls_rva = dirs[IMAGE_DIRECTORY_ENTRY_TLS].VirtualAddress;
        if (!PeRangeInImage(tls_rva, sizeof(IMAGE_TLS_DIRECTORY64), image_size)) {
            return "TLS directory exceeds PE image size";
        }
        const auto* tls = reinterpret_cast<const IMAGE_TLS_DIRECTORY64*>(image + tls_rva);
        if (tls->AddressOfCallBacks != 0) {
            if (tls->AddressOfCallBacks < image_base) {
                return "TLS callbacks exceed PE image size";
            }
            const uint64_t callbacks_rva = tls->AddressOfCallBacks - image_base;
            for (uint64_t slot = 0;; ++slot) {
                const uint64_t slot_rva = callbacks_rva + slot * sizeof(uint64_t);
                if (!PeRangeInImage(slot_rva, sizeof(uint64_t), image_size)) {
                    return "TLS callbacks exceed PE image size";
                }
                if (*reinterpret_cast<const uint64_t*>(image + slot_rva) == 0) {
                    break;
                }
            }
        }
    }

    if (dir_count > IMAGE_DIRECTORY_ENTRY_EXCEPTION &&
        dirs[IMAGE_DIRECTORY_ENTRY_EXCEPTION].VirtualAddress != 0) {
        const uint64_t rva = dirs[IMAGE_DIRECTORY_ENTRY_EXCEPTION].VirtualAddress;
        const uint64_t size = dirs[IMAGE_DIRECTORY_ENTRY_EXCEPTION].Size;
        if (!PeRangeInImage(rva, size, image_size)) {
            return "Exception directory exceeds PE image size";
        }
        if (size % sizeof(RUNTIME_FUNCTION) != 0) {
            return "Exception directory is not a whole number of runtime functions";
        }
    }

    if (dir_count > IMAGE_DIRECTORY_ENTRY_EXPORT &&
        dirs[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress != 0) {
        if (const char* why = CheckExportDirectory(
                image, image_size, dirs[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress,
                dirs[IMAGE_DIRECTORY_ENTRY_EXPORT].Size)) {
            return why;
        }
    }
    return nullptr;
}
#endif

// How deep a chain of side-by-side package DLLs is followed before an import
// falls through to a stub. A title ships a handful of levels at most; the cap is
// what keeps a crafted or cyclic package from recursing without end.
constexpr size_t kTitleMapDepthLimit = 8;

// The package DLLs currently being mapped on this thread, by path. A DLL that
// imports itself, or that closes a cycle through another package DLL, is not
// mapped again while it is still on the stack.
std::vector<std::string>& TitleMapStack() {
    thread_local std::vector<std::string> stack;
    return stack;
}

std::string ToLowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

bool StartsWith(const std::string& s, const char* prefix) {
    const size_t n = std::strlen(prefix);
    return s.size() >= n && s.compare(0, n, prefix) == 0;
}

std::string MakeNamedKey(const std::string& dll, const std::string& sym) {
    return ToLowerAscii(dll) + "!" + sym;
}

std::string MakeOrdinalKey(const std::string& dll, uint16_t ordinal) {
    return ToLowerAscii(dll) + "!#" + std::to_string(ordinal);
}

#if defined(_WIN32)
using GuestAtExitFn = void(__cdecl*)();

std::mutex& GuestAtExitMutex() {
    static std::mutex m;
    return m;
}

std::vector<GuestAtExitFn>& GuestAtExitTable() {
    static std::vector<GuestAtExitFn> table;
    return table;
}

int __cdecl GuestIsolatedAtExit(GuestAtExitFn fn) {
    if (!fn) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(GuestAtExitMutex());
    GuestAtExitTable().push_back(fn);
    return 0;
}

// _register_thread_local_exe_atexit_callback returns non-zero on success, and
// the guest CRT start-up aborts the process when it reports failure, so it
// must answer success while we hold the callback in the same isolated table.
int __cdecl GuestIsolatedThreadLocalAtExit(GuestAtExitFn fn) {
    if (!fn) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(GuestAtExitMutex());
    GuestAtExitTable().push_back(fn);
    return 1;
}

void RunAndClearGuestAtExitInRange(const uint8_t* base, size_t size) {
    if (!base || size == 0) {
        return;
    }
    const uintptr_t lo = reinterpret_cast<uintptr_t>(base);
    const uintptr_t hi = lo + size;
    std::vector<GuestAtExitFn> to_run;
    {
        std::lock_guard<std::mutex> lock(GuestAtExitMutex());
        auto& table = GuestAtExitTable();
        for (auto it = table.rbegin(); it != table.rend();) {
            const uintptr_t addr = reinterpret_cast<uintptr_t>(*it);
            if (addr >= lo && addr < hi) {
                to_run.push_back(*it);
                it = std::vector<GuestAtExitFn>::reverse_iterator(table.erase(std::next(it).base()));
            } else {
                ++it;
            }
        }
    }
    for (GuestAtExitFn fn : to_run) {
        fn();
    }
}

// The directory the HLE shims are loaded from. The mapper records it on every
// MapFile and the LoadLibrary hooks read it on whichever thread a title calls
// from, so both sides share one copy under a lock instead of racing on a plain
// static string.
struct GuestShimDirectoryState {
    std::mutex mutex;
    std::string directory;
};

GuestShimDirectoryState& GuestShimState() {
    static GuestShimDirectoryState state;
    return state;
}

std::string GuestShimDirectory() {
    GuestShimDirectoryState& state = GuestShimState();
    std::lock_guard<std::mutex> lock(state.mutex);
    return state.directory;
}

void SetGuestShimDirectory(const std::string& directory) {
    GuestShimDirectoryState& state = GuestShimState();
    std::lock_guard<std::mutex> lock(state.mutex);
    state.directory = directory;
}

bool IsHleShimFilename(const std::string& lower_name) {
    static const char* const kShims[] = {
        "xgameruntime.dll",
        "xmem.dll",
        "d3d12_xs.dll",
        "xg_xs.dll",
        "acphal.dll",
        "xapu.dll",
        "chad.dll",
        "xboxbvhbuilder.dll",
        "gameinput.dll",
        "xaudio2_9.dll",
        "dstorage.dll",
        "dstorage_xs.dll",
        "xcrdapi.dll",
        "bink2scarlett.dll",
        "amd_fidelityfx_loader_xbox.dll",
        "amd_fidelityfx_upscaler_xbox.dll",
        "libhttpclient.gdk.dll",
        "xcurl.dll",
    };
    for (const char* s : kShims) {
        if (lower_name == s) return true;
    }
    return false;
}

std::string ExtractBasenameLower(const std::string& path_str) {
    const size_t pos = path_str.find_last_of("\\/");
    const std::string base = (pos == std::string::npos) ? path_str : path_str.substr(pos + 1);
    return ToLowerAscii(base);
}

HMODULE TryLoadGuestShimA(const char* name) {
    if (!name || !*name) return nullptr;
    const std::string shim_dir = GuestShimDirectory();
    if (shim_dir.empty()) return nullptr;
    const std::string base = ExtractBasenameLower(name);
    if (!IsHleShimFilename(base)) return nullptr;
    const auto candidate = std::filesystem::path(shim_dir) / base;
    if (std::filesystem::exists(candidate)) {
        HMODULE mod = LoadLibraryA(candidate.string().c_str());
        const DWORD error = mod ? 0 : GetLastError();
        if (mod) {
            std::fprintf(stderr, "[Blackwall][loader] Redirected dynamic load '%s' -> '%s' (handle=%p)\n",
                         name, candidate.string().c_str(), static_cast<void*>(mod));
        } else {
            std::fprintf(stderr, "[Blackwall][loader] Redirected dynamic load '%s' -> '%s' FAILED (error %lu)\n",
                         name, candidate.string().c_str(), error);
            SetLastError(error);
        }
        return mod;
    }
    return nullptr;
}

// A title DLL loaded by the host loader still has to see the guest image when
// it asks which module it runs in.
HMODULE AdoptHostModule(HMODULE mod) {
    if (mod) {
        const DWORD saved_error = GetLastError();
        guest::PatchHostModuleForGuests(mod);
        SetLastError(saved_error);
    }
    return mod;
}

HMODULE WINAPI GuestLoadLibraryExA(LPCSTR lpLibFileName, HANDLE hFile, DWORD dwFlags) {
    if (HMODULE mod = TryLoadGuestShimA(lpLibFileName)) {
        return mod;
    }
    return AdoptHostModule(LoadLibraryExA(lpLibFileName, hFile, dwFlags));
}

HMODULE WINAPI GuestLoadLibraryA(LPCSTR lpLibFileName) {
    if (HMODULE mod = TryLoadGuestShimA(lpLibFileName)) {
        return mod;
    }
    return AdoptHostModule(LoadLibraryA(lpLibFileName));
}

HMODULE WINAPI GuestLoadLibraryExW(LPCWSTR lpLibFileName, HANDLE hFile, DWORD dwFlags) {
    if (lpLibFileName && *lpLibFileName) {
        std::string narrow;
        for (const wchar_t* p = lpLibFileName; *p; ++p) {
            narrow.push_back(*p < 128 ? static_cast<char>(*p) : '?');
        }
        if (HMODULE mod = TryLoadGuestShimA(narrow.c_str())) {
            return mod;
        }
    }
    return AdoptHostModule(LoadLibraryExW(lpLibFileName, hFile, dwFlags));
}

HMODULE WINAPI GuestLoadLibraryW(LPCWSTR lpLibFileName) {
    return GuestLoadLibraryExW(lpLibFileName, nullptr, 0);
}

DWORD SectionCharsToPageProtect(uint32_t ch) {
    const bool exec = (ch & IMAGE_SCN_MEM_EXECUTE) != 0;
    const bool read = (ch & IMAGE_SCN_MEM_READ) != 0;
    const bool write = (ch & IMAGE_SCN_MEM_WRITE) != 0;
    if (exec) {
        if (write) return PAGE_EXECUTE_READWRITE;
        if (read) return PAGE_EXECUTE_READ;
        return PAGE_EXECUTE;
    }
    if (write) return PAGE_READWRITE;
    if (read) return PAGE_READONLY;
    return PAGE_NOACCESS;
}

// IMAGE_DELAYLOAD_DESCRIPTOR (ImgDelayDescr). windows.h does not expose it.
// Field order matters: the module handle sits between the name and the IAT.
// Attributes bit 0 (dlattrRva) selects RVA-based fields.
struct ImageDelayLoadDescriptor {
    uint32_t attributes;
    uint32_t name;
    uint32_t module_handle;
    uint32_t import_address_table;
    uint32_t import_name_table;
    uint32_t bound_import_address_table;
    uint32_t unload_information_table;
    uint32_t timestamp;
};
#endif

}  // namespace

namespace {

// True when a stock Windows x64 host can resolve the module name. The probe
// loads it as a data file, so no host DllMain runs during classification.
bool HostModuleResolvable(const std::string& module_name) {
#if defined(_WIN32)
    if (module_name.empty()) {
        return false;
    }
    const std::string host_name = ResolveApiSetDll(module_name);
    HMODULE mod = LoadLibraryExA(host_name.c_str(), nullptr,
                                 LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
    if (!mod) {
        return false;
    }
    FreeLibrary(mod);
    return true;
#else
    (void)module_name;
    return false;
#endif
}

}  // namespace

std::string ResolveApiSetDll(const std::string& dll_name) {
    const std::string lower = ToLowerAscii(dll_name);
    // The host's own ApiSet namespace answers first: it is the only source that
    // knows which DLL implements a contract on this Windows build, and a
    // contract can move between DLLs between releases. The table below is the
    // fallback for hosts without a readable namespace (and for the contracts a
    // host does not carry at all).
    const std::string from_host = ResolveApiSetDllFromPeb(lower);
    if (!from_host.empty()) {
        return from_host;
    }
    if (StartsWith(lower, "api-ms-win-crt-")) {
        return "ucrtbase.dll";
    }
    if (StartsWith(lower, "api-ms-win-core-com-")) {
        return "combase.dll";
    }
    if (StartsWith(lower, "api-ms-win-core-winrt-")) {
        return "combase.dll";
    }
    if (StartsWith(lower, "api-ms-win-security-")) {
        return "advapi32.dll";
    }
    if (StartsWith(lower, "api-ms-win-core-registry-")) {
        return "advapi32.dll";
    }
    if (StartsWith(lower, "api-ms-win-core-psm-appnotify-")) {
        return "twinapi.appcore.dll";
    }
    if (StartsWith(lower, "ext-ms-win-rtcore-ntuser-")) {
        return "user32.dll";
    }
    if (StartsWith(lower, "api-ms-win-core-rtlsupport-")) {
        return "ntdll.dll";
    }
    if (StartsWith(lower, "api-ms-win-core-synch-l1-2-")) {
        return "kernelbase.dll";
    }
    if (StartsWith(lower, "api-ms-win-core-") || StartsWith(lower, "ext-ms-win-core-")) {
        return "kernel32.dll";
    }
    return dll_name;
}

void HleSymbolRegistry::RegisterSymbol(const std::string& dll_name,
                                       const std::string& symbol_name,
                                       void* address) {
    named_symbols_[MakeNamedKey(dll_name, symbol_name)] = address;
}

void HleSymbolRegistry::RegisterOrdinal(const std::string& dll_name,
                                        uint16_t ordinal,
                                        void* address) {
    ordinal_symbols_[MakeOrdinalKey(dll_name, ordinal)] = address;
}

void* HleSymbolRegistry::LookupSymbol(const std::string& dll_name,
                                      const std::string& symbol_name) const {
    auto it = named_symbols_.find(MakeNamedKey(dll_name, symbol_name));
    return it == named_symbols_.end() ? nullptr : it->second;
}

void* HleSymbolRegistry::LookupOrdinal(const std::string& dll_name, uint16_t ordinal) const {
    auto it = ordinal_symbols_.find(MakeOrdinalKey(dll_name, ordinal));
    return it == ordinal_symbols_.end() ? nullptr : it->second;
}

MappedPeImage::~MappedPeImage() {
    Unmap();
}

void MappedPeImage::Unmap() {
#if defined(_WIN32)
    if (mapped_base_ && size_of_image_ > 0) {
        RunAndClearGuestAtExitInRange(mapped_base_, size_of_image_);
    }
    if (mapped_base_ && is_dll_ && dll_attached_ && entry_point_rva_ != 0) {
        // The detach notification is the last call this image ever sees, so
        // the thread-attach registration goes first: after DETACH the image
        // must not hear about threads again.
        loader::UnregisterThreadAttachDll(mapped_base_);
        using DllMainFn = BOOL(WINAPI*)(HINSTANCE, DWORD, LPVOID);
        auto fn = reinterpret_cast<DllMainFn>(mapped_base_ + entry_point_rva_);
        fn(reinterpret_cast<HINSTANCE>(mapped_base_), DLL_PROCESS_DETACH, nullptr);
        dll_attached_ = false;
    }
    if (auto* state = static_cast<LoaderState*>(loader_state_)) {
        // The safety-net function table EnsureModuleUnwindRegistered added is
        // named only in the module registry, and a table left registered over
        // released memory outlives the image it describes. Mapping's own
        // table (state->function_table) is deleted just below and is never
        // touched here.
        guest::RemoveModuleUnwindTable(state->registered_base, state->function_table);
        if (state->registered_base) {
            guest::UnregisterModule(state->registered_base);
        }
        if (state->function_table) {
            RtlDeleteFunctionTable(state->function_table);
        }
        // The redirection patches this image's own code, so it goes back before
        // anything else is undone and long before the image is released.
        state->tls_slot0.Remove();
        guest::DetachTls(&state->tls);
        // After the carrier is gone -- it was seeded from the block -- and
        // before the image is released, which still holds the directory.
        RestoreStaticTls(&state->static_tls);
        RestoreLoadConfig(&state->load_config);
        delete state;
        loader_state_ = nullptr;
    }
    for (void* mod : loaded_modules_) {
        if (mod) {
            FreeLibrary(static_cast<HMODULE>(mod));
        }
    }
    loaded_modules_.clear();
    // A package DLL this image mapped imports the host and the HLE shims, not
    // this image, so it is released before the image it was loaded for. The
    // graph owns every package DLL of the load, so releasing the owner releases
    // them all; a nested image only drops its borrowed view of the graph.
    title_graph_owner_.reset();
    title_graph_ = nullptr;
    title_modules_mapped_ = 0;
    tls_slot0_sites_ = 0;
    load_config_applied_ = false;
    if (mapped_base_) {
        VirtualFree(mapped_base_, 0, MEM_RELEASE);
        mapped_base_ = nullptr;
    }
#endif
    preferred_image_base_ = 0;
    size_of_image_ = 0;
    entry_point_rva_ = 0;
    export_dir_rva_ = 0;
    export_dir_size_ = 0;
    relocations_applied_ = 0;
    is_dll_ = false;
    dll_attached_ = false;
    resolutions_.clear();
    delay_load_imports_ = 0;
    router_ = ImportRouter{};
    // The generated stub trampolines are host pages this image made executable;
    // they and the records that name them go back with it, so no pointer a
    // guest cached before the unmap can still reach the image that is gone.
    stubs_.Reset();
}

ImportRoutingSummary MappedPeImage::RoutingSummary() const noexcept {
    ImportRoutingSummary summary;
    for (const auto& resolution : resolutions_) {
        summary.CountClass(resolution.bound_class);
        if (resolution.predicted_class != ImportRouteClass::Unverified &&
            resolution.bound_class != ImportRouteClass::Unverified &&
            resolution.predicted_class != resolution.bound_class) {
            ImportDisagreementRow row;
            row.module = NormalizeModuleName(resolution.dll_name);
            row.symbol = resolution.by_ordinal
                             ? "#" + std::to_string(resolution.ordinal)
                             : resolution.symbol_name;
            row.predicted = resolution.predicted_class;
            row.bound = resolution.bound_class;
            summary.RecordDisagreement(row);
        }
    }
    return summary;
}

LoaderResidualState ResidualLoaderState() {
    LoaderResidualState state;
    state.guest_modules = guest::RegisteredModuleCount();
    state.guest_tls_slots = guest::ActiveTlsSlotCount();
#if defined(_WIN32)
    {
        std::lock_guard<std::mutex> lock(GuestAtExitMutex());
        state.guest_at_exit_entries = GuestAtExitTable().size();
    }
#endif
    return state;
}

Status MappedPeImage::MapFile(const std::string& pe_path,
                              const DllRedirectionTable& redirects,
                              const HleSymbolRegistry& hle_registry,
                              const PeMapOptions& options) {
    return MapFileInternal(pe_path, redirects, hle_registry, options, nullptr);
}

Status MappedPeImage::MapFileInternal(const std::string& pe_path,
                                      const DllRedirectionTable& redirects,
                                      const HleSymbolRegistry& hle_registry,
                                      const PeMapOptions& options,
                                      TitleModuleGraph* inherited_graph) {
    Unmap();
#if !defined(_WIN32)
    (void)pe_path;
    (void)redirects;
    (void)hle_registry;
    (void)options;
    return Status::Error(StatusCode::NotImplemented,
                         "In-process PE64 mapping currently requires Windows x64");
#else
    // A package DLL mapped by another image of the load joins that image's
    // graph, so its own package dependencies land in the same cache and a DLL
    // reachable by two paths is still mapped once.
    if (inherited_graph != nullptr) {
        title_graph_ = inherited_graph;
    }
    std::ifstream ifs(pe_path, std::ios::binary);
    if (!ifs) {
        return Status::Error(StatusCode::NotFound, "Cannot open PE64 file: " + pe_path);
    }
    std::vector<uint8_t> raw((std::istreambuf_iterator<char>(ifs)),
                             std::istreambuf_iterator<char>());
    if (raw.size() < sizeof(IMAGE_DOS_HEADER)) {
        return Status::Error(StatusCode::ParseError, "PE64 file smaller than DOS header");
    }

    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(raw.data());
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        return Status::Error(StatusCode::UnsupportedFormat, "Invalid DOS signature");
    }
    if (dos->e_lfanew < 0 ||
        static_cast<size_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64) > raw.size()) {
        return Status::Error(StatusCode::ParseError, "Truncated NT64 headers");
    }

    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(raw.data() + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) {
        return Status::Error(StatusCode::UnsupportedFormat, "Invalid PE signature");
    }
    if (nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return Status::Error(StatusCode::UnsupportedFormat,
                             "Expected x86-64 PE32+ image for Scarlett");
    }
    const size_t section_table = static_cast<size_t>(dos->e_lfanew) +
                                 offsetof(IMAGE_NT_HEADERS64, OptionalHeader) +
                                 nt->FileHeader.SizeOfOptionalHeader;
    if (section_table + nt->FileHeader.NumberOfSections * sizeof(IMAGE_SECTION_HEADER) >
        raw.size()) {
        return Status::Error(StatusCode::ParseError, "Truncated section table");
    }

    preferred_image_base_ = nt->OptionalHeader.ImageBase;
    size_of_image_ = nt->OptionalHeader.SizeOfImage;
    entry_point_rva_ = nt->OptionalHeader.AddressOfEntryPoint;
    is_dll_ = (nt->FileHeader.Characteristics & IMAGE_FILE_DLL) != 0;

    if (nt->OptionalHeader.NumberOfRvaAndSizes > IMAGE_DIRECTORY_ENTRY_EXPORT) {
        const auto& exp = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
        export_dir_rva_ = exp.VirtualAddress;
        export_dir_size_ = exp.Size;
    }

    // Issue #646: the title image range was reserved at process entry. The
    // image mapping is the guest allocation it was held for, so the reservation
    // is handed back right before the preferred-base allocation. A run with the
    // reservation unarmed or already released has nothing to give back.
    runtime::ReleaseConsoleRange(runtime::ConsoleReservationPurpose::TitleImage);

    // 1. Allocate image memory. When force_relocate is set, reserve a dummy page
    //    at preferred_image_base_ only if needed, or simply pass nullptr to
    //    VirtualAlloc (and retry once if it happened to land on preferred base).
    void* base = nullptr;
    void* blocker = nullptr;
    if (!options.force_relocate) {
        base = VirtualAlloc(reinterpret_cast<LPVOID>(preferred_image_base_), size_of_image_,
                            MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    }
    if (!base) {
        base = VirtualAlloc(nullptr, size_of_image_, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (options.force_relocate &&
            reinterpret_cast<uint64_t>(base) == preferred_image_base_) {
            blocker = base;
            base = VirtualAlloc(nullptr, size_of_image_, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            VirtualFree(blocker, 0, MEM_RELEASE);
        }
    }
    if (!base) {
        return Status::Error(StatusCode::OutOfMemory, "VirtualAlloc failed for guest PE64 image");
    }
    mapped_base_ = static_cast<uint8_t*>(base);
    if (WasRelocated() && (nt->FileHeader.Characteristics & IMAGE_FILE_RELOCS_STRIPPED) != 0) {
        std::ostringstream msg;
        msg << "Image with stripped relocations cannot be mapped away from its preferred base 0x"
            << std::hex << preferred_image_base_;
        Unmap();
        return Status::Error(StatusCode::UnsupportedFormat, msg.str());
    }

    // 2. Copy headers and sections.
    const size_t headers_copy =
        std::min<size_t>(nt->OptionalHeader.SizeOfHeaders, std::min<size_t>(raw.size(), size_of_image_));
    std::memcpy(mapped_base_, raw.data(), headers_copy);

    const auto* sections = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        const auto& sec = sections[i];
        if (sec.SizeOfRawData == 0) {
            continue;
        }
        // A section's raw data may be longer than its virtual size: the linker
        // pads the last section of the file up to the file alignment, so the
        // bytes past VirtualSize have no address in the image. The loader copies
        // min(SizeOfRawData, VirtualSize) and so does this mapper; copying the
        // whole raw range would either run past the committed image or overwrite
        // the next section with file padding. The raw range itself still has to
        // be in the file, because a truncated section is a truncated image.
        const size_t copy_size = sec.Misc.VirtualSize == 0
                                     ? static_cast<size_t>(sec.SizeOfRawData)
                                     : std::min<size_t>(sec.SizeOfRawData, sec.Misc.VirtualSize);
        if (static_cast<size_t>(sec.PointerToRawData) + sec.SizeOfRawData > raw.size() ||
            static_cast<size_t>(sec.VirtualAddress) + copy_size > size_of_image_) {
            Unmap();
            return Status::Error(StatusCode::ParseError, "Section bounds exceed PE image size");
        }
        std::memcpy(mapped_base_ + sec.VirtualAddress,
                    raw.data() + sec.PointerToRawData,
                    copy_size);
    }

    // 3. Apply base relocations if mapped away from preferred ImageBase.
    const int64_t delta = static_cast<int64_t>(MappedBase() - preferred_image_base_);
    if (delta != 0 && nt->OptionalHeader.NumberOfRvaAndSizes > IMAGE_DIRECTORY_ENTRY_BASERELOC) {
        const auto& reloc_dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC];
        if (reloc_dir.VirtualAddress != 0 && reloc_dir.Size > 0) {
            if (static_cast<size_t>(reloc_dir.VirtualAddress) + reloc_dir.Size > size_of_image_) {
                Unmap();
                return Status::Error(StatusCode::ParseError,
                                     "Relocation directory exceeds PE image size");
            }
            size_t offset = 0;
            while (offset + sizeof(IMAGE_BASE_RELOCATION) <= reloc_dir.Size) {
                const auto* block = reinterpret_cast<const IMAGE_BASE_RELOCATION*>(
                    mapped_base_ + reloc_dir.VirtualAddress + offset);
                if (block->SizeOfBlock < sizeof(IMAGE_BASE_RELOCATION)) {
                    break;
                }
                if (block->SizeOfBlock > reloc_dir.Size - offset) {
                    Unmap();
                    return Status::Error(StatusCode::ParseError,
                                         "Relocation block exceeds relocation directory");
                }
                const size_t entry_count =
                    (block->SizeOfBlock - sizeof(IMAGE_BASE_RELOCATION)) / sizeof(uint16_t);
                const auto* entries = reinterpret_cast<const uint16_t*>(block + 1);
                for (size_t e = 0; e < entry_count; ++e) {
                    const uint16_t type = entries[e] >> 12;
                    const uint16_t rel_off = entries[e] & 0x0FFFu;
                    const size_t target_rva = static_cast<size_t>(block->VirtualAddress) + rel_off;
                    if (type == IMAGE_REL_BASED_ABSOLUTE) {
                        continue;
                    } else if (type == IMAGE_REL_BASED_DIR64) {
                        if (target_rva + sizeof(uint64_t) <= size_of_image_) {
                            uint64_t val = 0;
                            std::memcpy(&val, mapped_base_ + target_rva, sizeof(val));
                            val = static_cast<uint64_t>(static_cast<int64_t>(val) + delta);
                            std::memcpy(mapped_base_ + target_rva, &val, sizeof(val));
                            ++relocations_applied_;
                        }
                    } else if (type == IMAGE_REL_BASED_HIGHLOW) {
                        if (target_rva + sizeof(uint32_t) <= size_of_image_) {
                            uint32_t val = 0;
                            std::memcpy(&val, mapped_base_ + target_rva, sizeof(val));
                            val = static_cast<uint32_t>(static_cast<int64_t>(val) + delta);
                            std::memcpy(mapped_base_ + target_rva, &val, sizeof(val));
                            ++relocations_applied_;
                        }
                    }
                }
                offset += block->SizeOfBlock;
            }
        }
    }

    // 4. Resolve the import address table.
    //    Order: HleSymbolRegistry -> redirected/API-set host DLL -> x86-64
    //    StubThunkTable. With PeMapOptions::import_routing on, the ordered E1
    //    routing table decides the bucket of every import first; with the switch
    //    off the resolution order above is unchanged and no table is built.
    if (!options.shim_directory.empty()) {
        SetGuestShimDirectory(options.shim_directory);
    }
    stubs_.SetVerboseLogging(options.verbose_stub_logging);
    std::unordered_map<std::string, HMODULE> module_cache;
    std::unordered_map<std::string, bool> host_probe_cache;
    delay_load_imports_ = 0;

    auto load_target_module = [&](const std::string& target_dll, bool is_hle) -> HMODULE {
        const std::string key = ToLowerAscii(target_dll);
        auto it = module_cache.find(key);
        if (it != module_cache.end()) {
            return it->second;
        }
        HMODULE mod = nullptr;
        if (is_hle && !options.shim_directory.empty()) {
            const auto candidate = std::filesystem::path(options.shim_directory) / target_dll;
            if (std::filesystem::exists(candidate)) {
                mod = LoadLibraryA(candidate.string().c_str());
            }
        }
        if (!mod) {
            mod = LoadLibraryA(target_dll.c_str());
        }
        if (mod) {
            loaded_modules_.push_back(mod);
        }
        module_cache[key] = mod;
        return mod;
    };

    // E1 rule 2: a module that ships side-by-side with the title is loaded from
    // the package directory, never from the host search path. F33: it is mapped
    // by this loader (MappedPeImage) instead of raw LoadLibraryExA, so a package
    // DLL resolves its own imports through the HLE registry first - the order the
    // title itself gets - and the guest registry still answers GetModuleHandle,
    // GetProcAddress and RtlPcToFileHeader for it.
    auto map_title_module = [&](const std::string& target_dll) -> MappedPeImage* {
        if (options.title_module_directory.empty()) {
            return nullptr;
        }
        if (title_graph_ == nullptr) {
            title_graph_owner_ = std::make_shared<TitleModuleGraph>();
            title_graph_ = title_graph_owner_.get();
        }
        TitleModuleGraph& graph = *title_graph_;
        const std::string key = ToLowerAscii(target_dll);
        auto cached = graph.cache.find(key);
        if (cached != graph.cache.end()) {
            return cached->second;
        }
        std::error_code ec;
        const auto candidate = std::filesystem::absolute(
            std::filesystem::path(options.title_module_directory) / key, ec);
        if (ec || !std::filesystem::exists(candidate, ec) || ec) {
            graph.cache[key] = nullptr;
            return nullptr;
        }
        const std::string path = candidate.string();
        std::vector<std::string>& stack = TitleMapStack();
        if (stack.size() >= kTitleMapDepthLimit ||
            std::find(stack.begin(), stack.end(), path) != stack.end()) {
            // A package DLL that imports itself, or a chain longer than the cap,
            // is not mapped again: the import falls through to a stub instead of
            // recursing without end.
            graph.cache[key] = nullptr;
            return nullptr;
        }
        PeMapOptions nested = options;
        // The package DLL cannot be allowed to land on the image that imported
        // it, and its own side-by-sides come from its own directory.
        nested.force_relocate = true;
        nested.title_module_directory = candidate.parent_path().string();
        auto image = std::make_unique<MappedPeImage>();
        stack.push_back(path);
        const Status mapped_st =
            image->MapFileInternal(path, redirects, hle_registry, nested, title_graph_);
        stack.pop_back();
        if (!mapped_st.ok()) {
            std::fprintf(stderr, "[Blackwall][loader] package module '%s' not mapped: %s\n",
                         path.c_str(), mapped_st.message.c_str());
            graph.cache[key] = nullptr;
            return nullptr;
        }
        MappedPeImage* raw = image.get();
        graph.images.push_back(std::move(image));
        graph.cache[key] = raw;
        ++title_modules_mapped_;
        return raw;
    };

    // (a) In-process HLE symbol registry, the guest CRT atexit isolation, the
    //     LoadLibrary* interception and the guest API overrides. Shared by the
    //     replacement symbol probe and the resolution below.
    auto lookup_replacement = [&](const std::string& guest_dll, const std::string& target_dll,
                                  const std::string& sym_name, bool by_ordinal,
                                  uint16_t ordinal) -> void* {
        void* resolved = by_ordinal ? hle_registry.LookupOrdinal(guest_dll, ordinal)
                                    : hle_registry.LookupSymbol(guest_dll, sym_name);
        if (!resolved && ToLowerAscii(target_dll) != ToLowerAscii(guest_dll)) {
            resolved = by_ordinal ? hle_registry.LookupOrdinal(target_dll, ordinal)
                                  : hle_registry.LookupSymbol(target_dll, sym_name);
        }
        if (!resolved && !by_ordinal) {
            const std::string target_lower = ToLowerAscii(target_dll);
            if ((target_lower == "ucrtbase.dll" || target_lower == "msvcrt.dll") &&
                (sym_name == "_crt_atexit" || sym_name == "atexit" ||
                 sym_name == "_crt_at_quick_exit")) {
                resolved = reinterpret_cast<void*>(&GuestIsolatedAtExit);
            } else if (target_lower == "ucrtbase.dll" &&
                       sym_name == "_register_thread_local_exe_atexit_callback") {
                resolved = reinterpret_cast<void*>(&GuestIsolatedThreadLocalAtExit);
            } else if (!options.shim_directory.empty() &&
                       (target_lower == "kernel32.dll" || target_lower == "kernelbase.dll")) {
                if (sym_name == "LoadLibraryExA") {
                    resolved = reinterpret_cast<void*>(&GuestLoadLibraryExA);
                } else if (sym_name == "LoadLibraryA") {
                    resolved = reinterpret_cast<void*>(&GuestLoadLibraryA);
                } else if (sym_name == "LoadLibraryExW") {
                    resolved = reinterpret_cast<void*>(&GuestLoadLibraryExW);
                } else if (sym_name == "LoadLibraryW") {
                    resolved = reinterpret_cast<void*>(&GuestLoadLibraryW);
                }
            }
        }
        if (!resolved) {
            const std::string target_lower = ToLowerAscii(target_dll);
            if (void* replacement =
                    by_ordinal
                        ? hle::LookupOverride(target_lower, std::string(), true, ordinal)
                        : guest::LookupImportOverride(target_lower, sym_name)) {
                resolved = replacement;
            }
        }
        return resolved;
    };

    if (options.import_routing) {
        router_ = ImportRouter{};
        router_.SetShimDirectory(options.shim_directory);
        router_.SetTitleModuleDirectory(options.title_module_directory);
        redirects.ForEachRedirect(
            [&](const std::string& guest_dll, const std::string& host_dll, bool is_hle) {
                if (is_hle) {
                    router_.RegisterReplacementModule(guest_dll);
                    router_.RegisterReplacementModule(host_dll);
                }
            });
        router_.SetHostModuleProbe([&](const std::string& module) {
            auto it = host_probe_cache.find(module);
            if (it != host_probe_cache.end()) {
                return it->second;
            }
            const bool available = HostModuleResolvable(module);
            host_probe_cache.emplace(module, available);
            return available;
        });
        router_.SetReplacementSymbolProbe(
            [&](const std::string& module, const std::string& symbol, bool by_ordinal,
                uint16_t ordinal) {
                return lookup_replacement(module, module, symbol, by_ordinal, ordinal) != nullptr;
            });
    }

    // Resolves one thunk, records the route of the import, and patches the IAT
    // slot. The recorded bucket follows what actually happened, so the table can
    // never claim a replacement that fell through to the host or a stub.
    //
    // The slot is what the start-up trace may change: with the trace armed it
    // holds a tracing thunk that records the call and jumps to `resolved`, and
    // the resolution the report names is still `resolved` itself.
    auto slot_value = [&](const PeImportResolution& res, void* resolved) -> void* {
        if (resolved == nullptr) {
            return nullptr;
        }
        const std::string symbol = res.by_ordinal ? "#" + std::to_string(res.ordinal)
                                                  : res.symbol_name;
        return blackwall::TraceImportResolution(res.dll_name, symbol, RouteName(res.kind),
                                                resolved);
    };
    auto resolve_thunk = [&](const std::string& guest_dll, const std::string& target_dll,
                             bool is_hle, const std::string& sym_name, bool by_ordinal,
                             uint16_t ordinal, IMAGE_THUNK_DATA64* iat_slot,
                             bool delay_load = false) -> Status {
        PeImportResolution res;
        res.dll_name = guest_dll;
        res.target_dll = target_dll;
        res.symbol_name = sym_name;
        res.ordinal = ordinal;
        res.by_ordinal = by_ordinal;
        res.delay_load = delay_load;

        // With routing off the only buckets main's order can reach are a
        // replacement or a host DLL; the stub fallback follows below.
        ImportBucket bucket = ImportBucket::WindowsDll;
        if (options.import_routing) {
            bucket = router_.Classify(guest_dll, sym_name, by_ordinal, ordinal).bucket;
            res.predicted_class = ImportRouteClassFromBucket(bucket);
        }
        res.bucket = bucket;

        void* resolved = nullptr;
        if (bucket == ImportBucket::Replacement || bucket == ImportBucket::WindowsDll) {
            resolved = lookup_replacement(guest_dll, target_dll, sym_name, by_ordinal, ordinal);
            if (resolved) {
                res.kind = ImportResolutionKind::HleRegistry;
            }
        }
        if (!resolved &&
            (bucket == ImportBucket::Replacement || bucket == ImportBucket::WindowsDll)) {
            HMODULE mod = load_target_module(target_dll, is_hle);
            if (mod) {
                FARPROC proc = by_ordinal
                                   ? GetProcAddress(mod, MAKEINTRESOURCEA(ordinal))
                                   : GetProcAddress(mod, sym_name.c_str());
                if (proc) {
                    resolved = reinterpret_cast<void*>(proc);
                    res.kind = ImportResolutionKind::HostDll;
                }
            }
        }

        if (!resolved && bucket == ImportBucket::TitleDll) {
            // HLE first: a package DLL's export may be served by the runner
            // without the image being mapped at all, and a package DLL's own
            // imports reach the shims before the host.
            resolved = lookup_replacement(guest_dll, target_dll, sym_name, by_ordinal, ordinal);
            if (resolved) {
                res.kind = ImportResolutionKind::HleRegistry;
            }
            if (!resolved) {
                MappedPeImage* image = map_title_module(guest_dll);
                if (!image && ToLowerAscii(guest_dll) != ToLowerAscii(target_dll)) {
                    image = map_title_module(target_dll);
                }
                if (image) {
                    void* address = by_ordinal ? image->GetExportAddress(ordinal)
                                               : image->GetExportAddress(sym_name);
                    if (address) {
                        resolved = address;
                        res.kind = ImportResolutionKind::TitleDll;
                    }
                }
            }
        }

        if (resolved) {
            res.resolved_address = reinterpret_cast<uint64_t>(resolved);
            iat_slot->u1.Function = reinterpret_cast<ULONGLONG>(slot_value(res, resolved));
        } else {
            if (!options.auto_stub_missing) {
                res.bound_class = ImportRouteClass::Missing;
                resolutions_.push_back(std::move(res));
                return Status::Error(StatusCode::NotFound,
                                     "Unresolved import: " + guest_dll + "!" +
                                         (by_ordinal ? ("#" + std::to_string(ordinal))
                                                     : sym_name));
            }
            uint32_t stub_id = 0;
            Status st = stubs_.AllocateStub(guest_dll, sym_name, by_ordinal, ordinal,
                                            options.default_stub_return, resolved, &stub_id);
            if (!st.ok()) {
                return st;
            }
            res.kind = ImportResolutionKind::StubThunk;
            res.stub_id = stub_id;
            res.resolved_address = reinterpret_cast<uint64_t>(resolved);
            iat_slot->u1.Function = reinterpret_cast<ULONGLONG>(slot_value(res, resolved));
        }

        if (res.kind == ImportResolutionKind::HleRegistry) {
            res.bucket = ImportBucket::Replacement;
        } else if (res.kind == ImportResolutionKind::StubThunk) {
            res.bucket = ImportBucket::LoggedStub;
        } else if (res.kind == ImportResolutionKind::TitleDll) {
            res.bucket = ImportBucket::TitleDll;
        } else if (res.kind == ImportResolutionKind::HostDll) {
            res.bucket = (router_.IsReplacementModule(guest_dll) ||
                          router_.IsReplacementModule(target_dll))
                             ? ImportBucket::Replacement
                             : ImportBucket::WindowsDll;
        }
        res.bound_class = ImportRouteClassFromBucket(res.bucket);
        if (!delay_load && res.predicted_class != ImportRouteClass::Unverified &&
            res.bound_class != ImportRouteClass::Unverified &&
            res.predicted_class != res.bound_class) {
            ImportDisagreementRow row;
            row.module = NormalizeModuleName(guest_dll);
            row.symbol = by_ordinal ? "#" + std::to_string(ordinal) : sym_name;
            row.predicted = res.predicted_class;
            row.bound = res.bound_class;
            std::cerr << FormatImportPredictionMiss(row) << "\n";
        }
        resolutions_.push_back(std::move(res));
        return Status::Ok();
    };

    if (nt->OptionalHeader.NumberOfRvaAndSizes > IMAGE_DIRECTORY_ENTRY_IMPORT) {
        const auto& imp_dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        if (imp_dir.VirtualAddress != 0) {
            // An import directory is the one part of the image the mapper both
            // follows into host calls and writes through, so every step is
            // checked against the image that was actually committed. A
            // directory, descriptor, name or IAT slot that leaves it is a wild
            // read at best and, for the IAT slots, a write into whatever host
            // allocation happens to follow the image.
            if (imp_dir.VirtualAddress >= size_of_image_ ||
                static_cast<size_t>(imp_dir.VirtualAddress) + imp_dir.Size > size_of_image_) {
                Unmap();
                return Status::Error(StatusCode::ParseError,
                                     "Import directory exceeds PE image size");
            }
            const auto* desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(
                mapped_base_ + imp_dir.VirtualAddress);
            for (;; ++desc) {
                if (reinterpret_cast<const uint8_t*>(desc + 1) >
                    mapped_base_ + size_of_image_) {
                    Unmap();
                    return Status::Error(StatusCode::ParseError,
                                         "Import descriptor table is out of bounds");
                }
                if (desc->Name == 0) {
                    break;
                }
                if (desc->Name >= size_of_image_) {
                    Unmap();
                    return Status::Error(StatusCode::ParseError,
                                         "Import descriptor name is out of bounds");
                }
                std::string guest_dll;
                if (!PeStringAt(mapped_base_, size_of_image_, desc->Name, &guest_dll)) {
                    Unmap();
                    return Status::Error(
                        StatusCode::ParseError,
                        "Import descriptor name is not terminated inside the image");
                }
                std::string target_dll;
                bool is_hle = false;
                if (!redirects.Resolve(guest_dll, target_dll, is_hle)) {
                    target_dll = ResolveApiSetDll(guest_dll);
                    is_hle = false;
                }

                if (desc->FirstThunk >= size_of_image_ ||
                    (desc->OriginalFirstThunk != 0 &&
                     desc->OriginalFirstThunk >= size_of_image_)) {
                    Unmap();
                    return Status::Error(StatusCode::ParseError,
                                         "Import thunk table is out of bounds");
                }
                const auto* orig_thunk = reinterpret_cast<const IMAGE_THUNK_DATA64*>(
                    mapped_base_ +
                    (desc->OriginalFirstThunk != 0 ? desc->OriginalFirstThunk : desc->FirstThunk));
                auto* iat_thunk =
                    reinterpret_cast<IMAGE_THUNK_DATA64*>(mapped_base_ + desc->FirstThunk);

                for (;;) {
                    if (reinterpret_cast<const uint8_t*>(orig_thunk + 1) >
                            mapped_base_ + size_of_image_ ||
                        reinterpret_cast<const uint8_t*>(iat_thunk + 1) >
                            mapped_base_ + size_of_image_) {
                        Unmap();
                        return Status::Error(StatusCode::ParseError,
                                             "Import thunk table is out of bounds");
                    }
                    if (orig_thunk->u1.AddressOfData == 0) {
                        break;
                    }
                    const bool by_ordinal = IMAGE_SNAP_BY_ORDINAL64(orig_thunk->u1.Ordinal) != 0;
                    uint16_t ordinal = 0;
                    std::string sym_name;
                    if (by_ordinal) {
                        ordinal = static_cast<uint16_t>(IMAGE_ORDINAL64(orig_thunk->u1.Ordinal));
                    } else {
                        if (!PeRangeInImage(orig_thunk->u1.AddressOfData,
                                            sizeof(IMAGE_IMPORT_BY_NAME), size_of_image_)) {
                            Unmap();
                            return Status::Error(StatusCode::ParseError,
                                                 "Import name is out of bounds");
                        }
                        if (!PeStringAt(mapped_base_, size_of_image_,
                                        orig_thunk->u1.AddressOfData +
                                            offsetof(IMAGE_IMPORT_BY_NAME, Name),
                                        &sym_name)) {
                            Unmap();
                            return Status::Error(
                                StatusCode::ParseError,
                                "Import name is not terminated inside the image");
                        }
                    }

                    Status st = resolve_thunk(guest_dll, target_dll, is_hle, sym_name, by_ordinal,
                                              ordinal, iat_thunk);
                    if (!st.ok()) {
                        Unmap();
                        return st;
                    }
                    ++orig_thunk;
                    ++iat_thunk;
                }
            }
        }
    }

    // 4.4 Delay-load imports. The delay IAT is resolved eagerly through the
    //     same routing table, so a lazily loaded Windows DLL or logged stub
    //     behaves exactly like a static one.
    if (options.import_routing && options.resolve_delay_imports &&
        nt->OptionalHeader.NumberOfRvaAndSizes > IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT) {
        const auto& delay_dir =
            nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT];
        if (delay_dir.VirtualAddress != 0 &&
            static_cast<size_t>(delay_dir.VirtualAddress) + delay_dir.Size > size_of_image_) {
            Unmap();
            return Status::Error(StatusCode::ParseError,
                                 "Delay-load directory exceeds PE image size");
        }
        const uint32_t descriptor_count =
            delay_dir.VirtualAddress != 0
                ? delay_dir.Size / static_cast<uint32_t>(sizeof(ImageDelayLoadDescriptor))
                : 0;
        for (uint32_t d = 0; d < descriptor_count; ++d) {
            const auto* desc = reinterpret_cast<const ImageDelayLoadDescriptor*>(
                mapped_base_ + delay_dir.VirtualAddress + d * sizeof(ImageDelayLoadDescriptor));
            if (desc->name == 0) {
                break;
            }
            const uint32_t name_rva =
                DelayLoadFieldToRva(desc->attributes, desc->name, preferred_image_base_);
            const uint32_t int_rva = DelayLoadFieldToRva(desc->attributes,
                                                         desc->import_name_table,
                                                         preferred_image_base_);
            const uint32_t iat_rva = DelayLoadFieldToRva(
                desc->attributes, desc->import_address_table, preferred_image_base_);
            if (name_rva == 0 || name_rva >= size_of_image_ || iat_rva == 0 ||
                iat_rva >= size_of_image_) {
                Unmap();
                return Status::Error(StatusCode::ParseError,
                                     "Delay-load descriptor field is out of bounds");
            }

            std::string guest_dll;
            if (!PeStringAt(mapped_base_, size_of_image_, name_rva, &guest_dll)) {
                Unmap();
                return Status::Error(
                    StatusCode::ParseError,
                    "Delay-load descriptor name is not terminated inside the image");
            }
            std::string target_dll;
            bool is_hle = false;
            if (!redirects.Resolve(guest_dll, target_dll, is_hle)) {
                target_dll = ResolveApiSetDll(guest_dll);
                is_hle = false;
            }

            const uint32_t thunk_source = int_rva != 0 ? int_rva : iat_rva;
            if (thunk_source >= size_of_image_) {
                Unmap();
                return Status::Error(StatusCode::ParseError,
                                     "Delay-load thunk table is out of bounds");
            }
            const auto* orig_thunk =
                reinterpret_cast<const IMAGE_THUNK_DATA64*>(mapped_base_ + thunk_source);
            auto* iat_thunk = reinterpret_cast<IMAGE_THUNK_DATA64*>(mapped_base_ + iat_rva);
            for (;;) {
                if (reinterpret_cast<const uint8_t*>(orig_thunk + 1) >
                        mapped_base_ + size_of_image_ ||
                    reinterpret_cast<const uint8_t*>(iat_thunk + 1) >
                        mapped_base_ + size_of_image_) {
                    Unmap();
                    return Status::Error(StatusCode::ParseError,
                                         "Delay-load thunk table is out of bounds");
                }
                if (orig_thunk->u1.AddressOfData == 0) {
                    break;
                }
                const bool by_ordinal = IMAGE_SNAP_BY_ORDINAL64(orig_thunk->u1.Ordinal) != 0;
                uint16_t ordinal = 0;
                std::string sym_name;
                if (by_ordinal) {
                    ordinal = static_cast<uint16_t>(IMAGE_ORDINAL64(orig_thunk->u1.Ordinal));
                } else {
                    if (!PeRangeInImage(orig_thunk->u1.AddressOfData,
                                        sizeof(IMAGE_IMPORT_BY_NAME), size_of_image_)) {
                        Unmap();
                        return Status::Error(StatusCode::ParseError,
                                             "Delay-load import name is out of bounds");
                    }
                    if (!PeStringAt(mapped_base_, size_of_image_,
                                    orig_thunk->u1.AddressOfData +
                                        offsetof(IMAGE_IMPORT_BY_NAME, Name),
                                    &sym_name)) {
                        Unmap();
                        return Status::Error(
                            StatusCode::ParseError,
                            "Delay-load import name is not terminated inside the image");
                    }
                }
                Status st = resolve_thunk(guest_dll, target_dll, is_hle, sym_name, by_ordinal,
                                          ordinal, iat_thunk, true);
                if (!st.ok()) {
                    Unmap();
                    return st;
                }
                // This is the runner's `__delayLoadHelper2`: the resolution the
                // runner just made is recorded, with the symbol the guest will
                // call through, so a lazy import that bound nothing (or bound a
                // logged stub) is visible in the trace instead of only in the
                // import router's JSON report.
                if (blackwall::BootTraceEnabled()) {
                    blackwall::RecordBootDelayLoad(
                        guest_dll, by_ordinal ? "#" + std::to_string(ordinal) : sym_name,
                        iat_thunk->u1.Function != 0);
                }
                ++delay_load_imports_;
                ++orig_thunk;
                ++iat_thunk;
            }
        }
    }

    // 4.5 Host-process registrations: implicit TLS (while the index variable is
    //     still writable), unwind tables, and the guest module registry. Every
    //     directory that is dereferenced here or handed to the host loader is
    //     bounded against the committed image first, so a directory RVA that
    //     points past SizeOfImage is a ParseError instead of a wild read.
    {
        if (const char* why = CheckPeDirectories(mapped_base_, size_of_image_, MappedBase(), nt)) {
            Unmap();
            return Status::Error(StatusCode::ParseError, why);
        }
        auto* state = new LoaderState();
        loader_state_ = state;
        const auto& dirs = nt->OptionalHeader.DataDirectory;
        const DWORD dir_count = nt->OptionalHeader.NumberOfRvaAndSizes;
        // F33: the security cookie and the CFG pointers of a manually mapped
        // image. The host loader normally rewrites them; without that a /GS
        // prologue reads a cookie inside a read-only section and a /guard:cf
        // image fails its first indirect call.
        if (dir_count > IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG &&
            dirs[IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG].VirtualAddress != 0) {
            Status config_st = PrepareLoadConfig(
                mapped_base_, size_of_image_,
                mapped_base_ + dirs[IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG].VirtualAddress,
                dirs[IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG].Size, &state->load_config);
            if (!config_st.ok()) {
                Unmap();
                return config_st;
            }
            load_config_applied_ = state->load_config.applied;
        }
        if (dir_count > IMAGE_DIRECTORY_ENTRY_TLS && dirs[IMAGE_DIRECTORY_ENTRY_TLS].VirtualAddress != 0) {
            void* tls_directory = mapped_base_ + dirs[IMAGE_DIRECTORY_ENTRY_TLS].VirtualAddress;
            if (options.redirect_static_tls) {
                // The static block moves into runner memory before the host
                // loader is told about it, so every thread's copy is seeded from
                // the runner's block and not from a section of the image.
                Status redirect_st = RedirectStaticTls(mapped_base_, size_of_image_,
                                                       tls_directory, &state->static_tls);
                if (!redirect_st.ok()) {
                    Unmap();
                    return redirect_st;
                }
            }
            Status tls_st = guest::AttachTls(mapped_base_, tls_directory, !is_dll_, &state->tls,
                                             size_of_image_);
            if (!tls_st.ok()) {
                Unmap();
                return tls_st;
            }
            // F33: guest code reads its TLS array through `gs:[0x58]`, and an
            // executable's own `_tls_index` is 0 - the host's slot 0. Rather than
            // shadowing that slot (which corrupts the host's CRT and MSVCP140
            // state on every thread), the loads are rewritten to a thunk that
            // hands back the guest's own array for the calling thread. Only
            // images with TLS are patched: without a block there is nothing for
            // the thunk to name.
            if (options.redirect_tls_slot0) {
                std::vector<TlsCodeRange> ranges;
                for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
                    const auto& sec = sections[i];
                    if ((sec.Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0) {
                        continue;
                    }
                    const size_t range_size = std::max<size_t>(sec.Misc.VirtualSize,
                                                               sec.SizeOfRawData);
                    if (range_size == 0 ||
                        static_cast<size_t>(sec.VirtualAddress) + range_size > size_of_image_) {
                        continue;
                    }
                    ranges.push_back(
                        TlsCodeRange{mapped_base_ + sec.VirtualAddress, range_size});
                }
                Status slot0_st = state->tls_slot0.Install(mapped_base_, size_of_image_, ranges);
                if (!slot0_st.ok()) {
                    Unmap();
                    return slot0_st;
                }
                tls_slot0_sites_ = state->tls_slot0.Stats().sites_patched;
            }
        }
        if (dir_count > IMAGE_DIRECTORY_ENTRY_EXCEPTION &&
            dirs[IMAGE_DIRECTORY_ENTRY_EXCEPTION].VirtualAddress != 0) {
            auto* table = reinterpret_cast<PRUNTIME_FUNCTION>(
                mapped_base_ + dirs[IMAGE_DIRECTORY_ENTRY_EXCEPTION].VirtualAddress);
            const DWORD count = dirs[IMAGE_DIRECTORY_ENTRY_EXCEPTION].Size / sizeof(RUNTIME_FUNCTION);
            if (count != 0 &&
                RtlAddFunctionTable(table, count, reinterpret_cast<DWORD64>(mapped_base_))) {
                state->function_table = table;
            }
        }
        guest::RegisterModule(mapped_base_, size_of_image_,
                              std::filesystem::absolute(pe_path).string(), !is_dll_);
        state->registered_base = mapped_base_;
        // What this map did about the image's exception function table, for
        // the guest C++ throw hook to re-read when an exception rises from an
        // image whose table mapping did not register.
        guest::SetModuleUnwindState(
            mapped_base_, state->function_table,
            state->function_table != nullptr
                ? static_cast<uint32_t>(dirs[IMAGE_DIRECTORY_ENTRY_EXCEPTION].Size /
                                        sizeof(RUNTIME_FUNCTION))
                : 0u,
            state->function_table != nullptr);
        for (void* mod : loaded_modules_) {
            guest::PatchHostModuleForGuests(mod);
        }
    }

    // 5. Apply per-section memory protections and flush instruction cache.
    DWORD old_prot = 0;
    if (!VirtualProtect(mapped_base_, nt->OptionalHeader.SizeOfHeaders, PAGE_READONLY, &old_prot)) {
        const DWORD error = GetLastError();
        Unmap();
        return Status::Error(StatusCode::DeviceError,
                             "Cannot protect mapped PE headers (error " +
                                 std::to_string(error) + ")");
    }
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        const auto& sec = sections[i];
        if (sec.VirtualAddress >= size_of_image_) {
            Unmap();
            return Status::Error(StatusCode::ParseError,
                                 "Section protection exceeds PE image size");
        }
        // A last section's raw size is padded to the file alignment and can
        // reach past the image: the protection run is clamped to the image so
        // VirtualProtect never names a page the allocation does not cover.
        const size_t prot_size =
            std::min<size_t>(std::max<size_t>(sec.Misc.VirtualSize, sec.SizeOfRawData),
                             size_of_image_ - sec.VirtualAddress);
        if (prot_size == 0) {
            continue;
        }
        const DWORD prot = SectionCharsToPageProtect(sec.Characteristics);
        if (!VirtualProtect(mapped_base_ + sec.VirtualAddress, prot_size, prot, &old_prot)) {
            const DWORD error = GetLastError();
            Unmap();
            return Status::Error(StatusCode::DeviceError,
                                 "Cannot protect mapped PE section (error " +
                                     std::to_string(error) + ")");
        }
    }
    FlushInstructionCache(GetCurrentProcess(), mapped_base_, size_of_image_);

    // Install Zen 2 console CPU instruction emulator (CLWB/CLZERO/RDPRU/MONITORX/MWAITX/RDPID/EXTRQ/INSERTQ)
    // before executing guest TLS callbacks or entry point.
    console_insn::InstallVectoredHandler();

    // 6. Execute TLS callbacks if present. The callback array was walked and
    //    bound inside the image in step 4.5, so this walk is bounded too.
    if (options.run_tls_callbacks &&
        nt->OptionalHeader.NumberOfRvaAndSizes > IMAGE_DIRECTORY_ENTRY_TLS) {
        const auto& tls_dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];
        if (tls_dir.VirtualAddress != 0) {
            const auto* tls = reinterpret_cast<const IMAGE_TLS_DIRECTORY64*>(
                mapped_base_ + tls_dir.VirtualAddress);
            if (tls->AddressOfCallBacks != 0) {
                const auto* cb = reinterpret_cast<const PIMAGE_TLS_CALLBACK*>(tls->AddressOfCallBacks);
                while (cb && *cb) {
                    (*cb)(mapped_base_, DLL_PROCESS_ATTACH, nullptr);
                    ++cb;
                }
            }
            if (auto* state = static_cast<LoaderState*>(loader_state_)) {
                guest::EnableTlsCallbacks(&state->tls);
            }
        }
    }

    // The routing probes capture mapping-local state (caches, the options and
    // the HLE registry). Drop them so the router stays safe after MapFile.
    router_.SetHostModuleProbe(nullptr);
    router_.SetReplacementSymbolProbe(nullptr);

    // 7. For DLL images, invoke DllMain(DLL_PROCESS_ATTACH).
    if (is_dll_ && entry_point_rva_ != 0) {
        using DllMainFn = BOOL(WINAPI*)(HINSTANCE, DWORD, LPVOID);
        auto fn = reinterpret_cast<DllMainFn>(mapped_base_ + entry_point_rva_);
        if (!fn(reinterpret_cast<HINSTANCE>(mapped_base_), DLL_PROCESS_ATTACH, nullptr)) {
            Unmap();
            return Status::Error(StatusCode::DeviceError,
                                 "Guest DLL DllMain(DLL_PROCESS_ATTACH) returned FALSE");
        }
        dll_attached_ = true;
        // The host loader never sees a manually mapped DLL, so its
        // DLL_THREAD_ATTACH / DLL_THREAD_DETACH notifications are forwarded
        // by the runner's own .CRT$XLX TLS callback. Registered only after
        // PROCESS_ATTACH succeeded: a DLL that refused to start must not see
        // threads.
        loader::RegisterThreadAttachDll(mapped_base_, fn);
    }

    return Status::Ok();
#endif
}

void* MappedPeImage::TlsSlot0ThunkPage() const noexcept {
#if defined(_WIN32)
    if (auto* state = static_cast<LoaderState*>(loader_state_)) {
        return state->tls_slot0.ThunkPage();
    }
#endif
    return nullptr;
}

void* MappedPeImage::EntryPointAddress() const noexcept {
    if (!mapped_base_ || entry_point_rva_ == 0) {
        return nullptr;
    }
    return mapped_base_ + entry_point_rva_;
}

void* MappedPeImage::GetExportAddress(const std::string& export_name) const {
#if defined(_WIN32)
    if (!mapped_base_ || export_dir_rva_ == 0) {
        return nullptr;
    }
    // The directory was checked when the image was mapped; it is rechecked here
    // so a name lookup can never read a table or a name outside the image.
    if (CheckExportDirectory(mapped_base_, size_of_image_, export_dir_rva_, export_dir_size_) !=
        nullptr) {
        return nullptr;
    }
    const auto* exp = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(mapped_base_ + export_dir_rva_);
    const auto* names = reinterpret_cast<const uint32_t*>(mapped_base_ + exp->AddressOfNames);
    const auto* ordinals =
        reinterpret_cast<const uint16_t*>(mapped_base_ + exp->AddressOfNameOrdinals);
    const auto* funcs = reinterpret_cast<const uint32_t*>(mapped_base_ + exp->AddressOfFunctions);

    for (DWORD i = 0; i < exp->NumberOfNames; ++i) {
        if (!PeStringInImage(mapped_base_, size_of_image_, names[i])) {
            return nullptr;
        }
        const char* name = reinterpret_cast<const char*>(mapped_base_ + names[i]);
        if (export_name == name) {
            const uint16_t ord_idx = ordinals[i];
            if (ord_idx < exp->NumberOfFunctions) {
                const uint32_t func_rva = funcs[ord_idx];
                if (func_rva == 0 || !PeRangeInImage(func_rva, 1, size_of_image_)) {
                    return nullptr;
                }
                // A forwarder's "address" is the RVA of a string inside the
                // export directory. Following it would mean resolving another
                // module for the caller; GuestGetProcAddress refuses the same
                // shape (guest_modules.cpp), so this lookup refuses it too.
                if (func_rva >= export_dir_rva_ &&
                    func_rva - export_dir_rva_ < export_dir_size_) {
                    return nullptr;
                }
                return mapped_base_ + func_rva;
            }
        }
    }
#else
    (void)export_name;
#endif
    return nullptr;
}

void* MappedPeImage::GetExportAddress(uint16_t ordinal) const {
#if defined(_WIN32)
    if (!mapped_base_ || export_dir_rva_ == 0) {
        return nullptr;
    }
    if (CheckExportDirectory(mapped_base_, size_of_image_, export_dir_rva_, export_dir_size_) !=
        nullptr) {
        return nullptr;
    }
    const auto* exp = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(mapped_base_ + export_dir_rva_);
    if (ordinal < exp->Base) {
        return nullptr;
    }
    const uint32_t idx = static_cast<uint32_t>(ordinal - exp->Base);
    if (idx >= exp->NumberOfFunctions) {
        return nullptr;
    }
    const auto* funcs = reinterpret_cast<const uint32_t*>(mapped_base_ + exp->AddressOfFunctions);
    const uint32_t func_rva = funcs[idx];
    if (func_rva == 0 || !PeRangeInImage(func_rva, 1, size_of_image_)) {
        return nullptr;
    }
    // Forwarded exports are refused for the ordinal lookup as well, matching
    // the named lookup above and GuestGetProcAddress.
    if (func_rva >= export_dir_rva_ && func_rva - export_dir_rva_ < export_dir_size_) {
        return nullptr;
    }
    return mapped_base_ + func_rva;
#else
    (void)ordinal;
    return nullptr;
#endif
}

Status MappedPeImage::CallExportedEntry(const std::string& export_name, int& out_exit_code) const {
    out_exit_code = -1;
    void* addr = GetExportAddress(export_name);
    if (!addr) {
        return Status::Error(StatusCode::NotFound,
                             "Exported guest entry not found: " + export_name);
    }
    using GuestEntryFn = int (*)();
    auto fn = reinterpret_cast<GuestEntryFn>(addr);
    out_exit_code = fn();
    return Status::Ok();
}

Status MappedPeImage::CallEntryPoint(int& out_exit_code) const {
    out_exit_code = -1;
    void* addr = EntryPointAddress();
    if (!addr) {
        return Status::Error(StatusCode::NotFound, "PE image has no entry point");
    }
    using NativeEntryFn = int (*)();
    auto fn = reinterpret_cast<NativeEntryFn>(addr);
    out_exit_code = fn();
    return Status::Ok();
}

}  // namespace blackwall
