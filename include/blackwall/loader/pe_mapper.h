// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "blackwall/core/status.h"
#include "blackwall/loader/import_router.h"
#include "blackwall/loader/pe_loader.h"
#include "blackwall/loader/stub_thunk.h"

namespace blackwall {

enum class ImportResolutionKind {
    HleRegistry,
    HostDll,
    TitleDll,
    StubThunk,
};

struct PeImportResolution {
    std::string dll_name;
    std::string target_dll;
    std::string symbol_name;
    uint16_t ordinal = 0;
    bool by_ordinal = false;
    ImportResolutionKind kind = ImportResolutionKind::HostDll;
    // The routing table's decision for this import. Filled only when
    // PeMapOptions::import_routing is on; otherwise it follows the kind.
    ImportBucket bucket = ImportBucket::WindowsDll;
    // Issue #1232: the offline prediction and the class the loader actually
    // bound, both in the fixed run-report class vocabulary. `predicted_class`
    // stays Unverified when the classifier did not speak; `bound_class` stays
    // Unverified when the loader did not bind a route.
    ImportRouteClass predicted_class = ImportRouteClass::Unverified;
    ImportRouteClass bound_class = ImportRouteClass::Unverified;
    bool delay_load = false;
    uint64_t resolved_address = 0;
    uint32_t stub_id = 0;
};

// In-process HLE symbol override table (checked before host DLLs or stub thunks).
class HleSymbolRegistry {
public:
    void RegisterSymbol(const std::string& dll_name, const std::string& symbol_name, void* address);
    void RegisterOrdinal(const std::string& dll_name, uint16_t ordinal, void* address);

    void* LookupSymbol(const std::string& dll_name, const std::string& symbol_name) const;
    void* LookupOrdinal(const std::string& dll_name, uint16_t ordinal) const;

private:
    std::unordered_map<std::string, void*> named_symbols_;
    std::unordered_map<std::string, void*> ordinal_symbols_;
};

struct PeMapOptions {
    bool force_relocate = false;
    bool auto_stub_missing = true;
    // E1 import routing (off by default): classify every import into one of the
    // four buckets and record it. With the switch off the loader resolves
    // imports exactly as before and keeps no routing table.
    bool import_routing = false;
    // Resolve the delay-load IAT eagerly through the routing table instead of
    // leaving it to the Windows delay-load helper. Only taken with
    // import_routing on.
    bool resolve_delay_imports = true;
    uint64_t default_stub_return = 0;
    bool run_tls_callbacks = true;
    // N09 static TLS redirection (off by default): move the image's static TLS
    // block into runner-owned memory and point the image's TLS directory at the
    // copy, so every thread's block is seeded from runner memory rather than
    // from a section of the mapped image.
    bool redirect_static_tls = false;
    // F33 guest TLS slot-0 redirection (off by default): rewrite every
    // `mov reg, gs:[0x58]` in the image's executable sections to a thunk that
    // loads the calling thread's guest TLS array. The host's own TLS slot 0 is
    // then never overwritten, which is what broke MSVCP140/CRT state on worker
    // threads when the mapper shadowed slot 0. See blackwall/loader/tls_slot0.h.
    bool redirect_tls_slot0 = false;
    bool verbose_stub_logging = false;
    std::string shim_directory;
    // Title package directory. DLLs that ship side-by-side with the title are
    // loaded from here (E1 rule 2) instead of from the host search path.
    std::string title_module_directory;
};

// Maps a PE32+ (x86-64) image directly into the current process, applies base
// relocations, resolves and patches IAT entries (supporting name, ordinal,
// API-set redirection, HLE registry overrides, and x86-64 auto-stub thunks),
// and applies per-section memory protections.
class MappedPeImage {
public:
    MappedPeImage() = default;
    ~MappedPeImage();

    MappedPeImage(const MappedPeImage&) = delete;
    MappedPeImage& operator=(const MappedPeImage&) = delete;

    Status MapFile(const std::string& pe_path,
                   const DllRedirectionTable& redirects,
                   const HleSymbolRegistry& hle_registry,
                   const PeMapOptions& options = {});

    void Unmap();

    bool IsMapped() const noexcept { return mapped_base_ != nullptr; }
    uint64_t MappedBase() const noexcept { return reinterpret_cast<uint64_t>(mapped_base_); }
    uint64_t PreferredImageBase() const noexcept { return preferred_image_base_; }
    bool WasRelocated() const noexcept { return MappedBase() != preferred_image_base_; }
    size_t RelocationsApplied() const noexcept { return relocations_applied_; }
    uint32_t SizeOfImage() const noexcept { return size_of_image_; }

    void* EntryPointAddress() const noexcept;
    void* GetExportAddress(const std::string& export_name) const;
    void* GetExportAddress(uint16_t ordinal) const;

    // Invokes an exported `int __cdecl Fn(void)` guest entry point in-process.
    Status CallExportedEntry(const std::string& export_name, int& out_exit_code) const;

    // Invokes the PE image's native AddressOfEntryPoint in-process.
    Status CallEntryPoint(int& out_exit_code) const;

    const std::vector<PeImportResolution>& Resolutions() const noexcept { return resolutions_; }
    const StubThunkTable& Stubs() const noexcept { return stubs_; }

    // The routing table of the mapped image and its per-bucket counts.
    const ImportRouter& Router() const noexcept { return router_; }
    ImportRoutingSummary RoutingSummary() const noexcept;
    size_t DelayLoadImportCount() const noexcept { return delay_load_imports_; }

    // F33 loader fidelity, all zero/false for an image that did not need them.
    // `tls_slot0_sites` is how many `gs:[0x58]` instructions were redirected,
    // `title_modules` how many side-by-side package DLLs were mapped by this
    // loader rather than by the host, and `load_config` whether the image's
    // LOAD_CONFIG directory was prepared (cookie and CFG pointers).
    size_t TlsSlot0SitesPatched() const noexcept { return tls_slot0_sites_; }
    // The generated thunk page the image's `gs:[0x58]` loads call, for a report
    // or a test. Null when nothing was redirected.
    void* TlsSlot0ThunkPage() const noexcept;
    size_t TitleModulesMapped() const noexcept { return title_modules_mapped_; }
    bool LoadConfigApplied() const noexcept { return load_config_applied_; }

private:
    // The package DLLs one load maps for itself and for every package DLL it
    // depends on (F33 E1 rule 2). One graph is shared by every image in the
    // load, so a DLL reachable through more than one path (a diamond) is mapped
    // once and every importer binds to the same image at the same address. The
    // graph owns the nested images and releases them with the image whose
    // MapFile started it.
    struct TitleModuleGraph {
        std::unordered_map<std::string, MappedPeImage*> cache;
        std::vector<std::unique_ptr<MappedPeImage>> images;
    };

    Status MapFileInternal(const std::string& pe_path,
                           const DllRedirectionTable& redirects,
                           const HleSymbolRegistry& hle_registry,
                           const PeMapOptions& options,
                           TitleModuleGraph* inherited_graph);

    uint8_t* mapped_base_ = nullptr;
    uint64_t preferred_image_base_ = 0;
    uint32_t size_of_image_ = 0;
    uint32_t entry_point_rva_ = 0;
    uint32_t export_dir_rva_ = 0;
    uint32_t export_dir_size_ = 0;
    size_t relocations_applied_ = 0;
    bool is_dll_ = false;
    bool dll_attached_ = false;

    std::vector<void*> loaded_modules_;
    // Side-by-side package DLLs mapped by this loader (E1 rule 2): the graph
    // owns them, so they are released with the image that imported them.
    std::shared_ptr<TitleModuleGraph> title_graph_owner_;
    // The graph this image maps package DLLs into. A nested image borrows the
    // graph of the load that mapped it; the owner above keeps it alive.
    TitleModuleGraph* title_graph_ = nullptr;
    void* loader_state_ = nullptr;  // TLS binding, unwind table and module registration
    ImportRouter router_;
    size_t tls_slot0_sites_ = 0;
    size_t title_modules_mapped_ = 0;
    bool load_config_applied_ = false;
    size_t delay_load_imports_ = 0;
    std::vector<PeImportResolution> resolutions_;
    StubThunkTable stubs_;
};

// Host-process state the loader holds on behalf of the images it has mapped.
//
// A mapping is not just the VirtualAlloc it returns: it also registers an
// unwind table, an implicit TLS slot, a guest module entry and, when the image
// registers one, a guest atexit entry with the host process. Every one of those
// outlives the `MapFile` call, so a map that reported success and is then given
// back has to leave none of them behind - an entry that still names a freed
// image is how a successful map turns into a later fatal runtime error in the
// host, which is the shape of the report behind issue #38. These counters make
// that teardown observable instead of a matter of trust.
struct LoaderResidualState {
    size_t guest_modules = 0;            // entries in the guest module registry
    size_t guest_tls_slots = 0;          // implicit TLS slots held for guest images
    size_t guest_at_exit_entries = 0;    // isolated guest atexit registrations
};

// The counts above, read now. All zero means no mapping is currently holding
// host state.
LoaderResidualState ResidualLoaderState();

// Resolves common Windows / Xbox Game Core API-set virtual DLL names
// (api-ms-win-core-*, api-ms-win-crt-*, ext-ms-win-*) to concrete host DLLs.
std::string ResolveApiSetDll(const std::string& dll_name);

}  // namespace blackwall
