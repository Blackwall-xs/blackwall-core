// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "guest_modules.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

#include "blackwall/loader/console_insn.h"
#include "blackwall/loader/thread_lifecycle.h"
#include "blackwall/loader/title_thread_attach.h"
#include "blackwall/runtime/hle_api.h"
#include "blackwall/runtime/boot_status.h"
#include "blackwall/runtime/window_geometry.h"

#if defined(_WIN32)
#  include <windows.h>
#  include <tlhelp32.h>
#endif

namespace blackwall {
namespace guest {

#if defined(_WIN32)

namespace {

// ---------------------------------------------------------------------------
// Implicit TLS
//
// Guest code reads thread-locals as gs:[0x58][_tls_index] + offset. That array
// belongs to the Windows loader, which only allocates slots for modules it
// loaded itself. So the guest's TLS directory is handed to the loader inside a
// small generated carrier DLL: same template, same zero fill, same alignment.
// The loader then gives every existing and future thread a correctly
// initialised block, and the guest uses the carrier's index.
// ---------------------------------------------------------------------------
constexpr char kBlackwallTitle[] = "Blackwall - Xbox Series X|S";
constexpr wchar_t kBlackwallTitleWide[] = L"Blackwall - Xbox Series X|S";

constexpr uint32_t kFileAlign = 0x200;
constexpr uint32_t kSectionAlign = 0x1000;
constexpr uint32_t kHeaderSize = 0x400;
constexpr uint32_t kTextRva = 0x1000;
constexpr uint32_t kDataRva = 0x2000;
constexpr uint32_t kTlsIndexOffset = 0x30;     // within .data; the directory is at 0
constexpr uint32_t kTlsCallbacksOffset = 0x38; // within .data: one null entry
constexpr uint32_t kImportDescOffset = 0x40;   // two descriptors, the second null
constexpr uint32_t kImportNamesOffset = 0x70;  // import lookup table, null-terminated
constexpr uint32_t kImportIatOffset = 0x80;
constexpr uint32_t kImportHintOffset = 0x90;
constexpr uint32_t kImportDllOffset = 0xA0;
constexpr uint32_t kTlsTemplateOffset = 0xC0;  // within .data
constexpr uint64_t kCarrierBase = 0x0000000171000000ull;
constexpr uint32_t kMaxTlsBytes = 64u * 1024u * 1024u;

struct TlsSlot {
    std::atomic<void*> helper{nullptr};
    std::atomic<uint8_t*> guest_base{nullptr};
    std::atomic<uintptr_t> guest_end{0};  // exclusive end of the module range; 0 when unknown
    std::atomic<const PIMAGE_TLS_CALLBACK*> callbacks{nullptr};
    // Off until the mapper has made the image executable and run its
    // process-attach callbacks; stays off if the mapper was told not to run them.
    std::atomic<bool> callbacks_enabled{false};
    uint32_t index = 0;
    // Executables are compiled to read TLS slot 0 directly instead of going
    // through _tls_index. For those, slot 0 of every thread is pointed at the
    // carrier's block; the thread's own slot-0 pointer is parked in the last
    // 8 bytes of that block (at saved_offset) and put back on thread exit.
    std::atomic<bool> takes_slot0{false};
    uint32_t saved_offset = 0;
    bool used = false;  // guarded by g_tls_mutex
};

TlsSlot g_tls_slots[32];

// A spinlock rather than std::mutex: every TLS-array load site in the title
// reaches GuestTlsArrayForCurrentThread, and dozens of guest threads start at
// once. A contended SRW mutex queues ntdll wait blocks on the waiting threads'
// stacks, and a release that walks a half-queued block faults inside ntdll.
// The critical sections here are a few hundred nanoseconds, so spinning is
// cheaper and never enters the kernel wait machinery.
class TlsSpinLock {
  public:
    void lock() {
        while (flag_.exchange(1u, std::memory_order_acquire) != 0) {
            while (flag_.load(std::memory_order_relaxed) != 0) {
#if defined(_WIN32)
                YieldProcessor();
#else
                std::this_thread::yield();
#endif
            }
        }
    }
    void unlock() { flag_.store(0u, std::memory_order_release); }

  private:
    std::atomic<uint32_t> flag_{0};
};

TlsSpinLock g_tls_mutex;
std::atomic<uint32_t> g_carrier_counter{0};
// Keeps the runner's .CRT$XLX TLS callback object linked whenever the guest
// TLS carrier is present: it is the single delivery path for guest thread
// notifications through ThreadLifecycleDispatch.
using TitleThreadAttachCallbackFn = void (*)(void*, uint32_t, void*);
TitleThreadAttachCallbackFn volatile g_thread_attach_callback_anchor =
    &blackwall::loader::TitleThreadAttachCallback;
// Bumped whenever the set of attached guest images changes, so a thread knows
// its guest TLS array was built against the current set. Guarded by g_tls_mutex.
std::atomic<uint32_t> g_tls_generation{1};

uint32_t AlignUp32(uint32_t value, uint32_t alignment) {
    return (value + alignment - 1) & ~(alignment - 1);
}

void** TlsArrayOf(void* teb) {
    return teb ? *reinterpret_cast<void***>(static_cast<uint8_t*>(teb) + 0x58) : nullptr;
}

void TakeSlot0(void* teb, const TlsSlot& slot) {
    void** tls = TlsArrayOf(teb);
    if (!tls || !tls[slot.index] || tls[0] == tls[slot.index]) {
        return;
    }
    std::memcpy(static_cast<uint8_t*>(tls[slot.index]) + slot.saved_offset, &tls[0], sizeof(void*));
    tls[0] = tls[slot.index];
}

void GiveBackSlot0(void* teb, const TlsSlot& slot) {
    void** tls = TlsArrayOf(teb);
    if (!tls || !tls[slot.index] || tls[0] != tls[slot.index]) {
        return;
    }
    std::memcpy(&tls[0], static_cast<uint8_t*>(tls[slot.index]) + slot.saved_offset, sizeof(void*));
}

// Applies fn to the TEB of every thread of this process. Other threads are
// suspended meanwhile; nothing in here may allocate or take a lock.
template <typename Fn>
void ForEachThreadTeb(Fn fn) {
    using QueryThreadFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
    const auto query = reinterpret_cast<QueryThreadFn>(reinterpret_cast<void*>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread")));
    fn(NtCurrentTeb());
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (!query || snapshot == INVALID_HANDLE_VALUE) {
        return;
    }
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    const DWORD pid = GetCurrentProcessId();
    const DWORD self = GetCurrentThreadId();
    for (BOOL ok = Thread32First(snapshot, &entry); ok; ok = Thread32Next(snapshot, &entry)) {
        if (entry.th32OwnerProcessID != pid || entry.th32ThreadID == self) {
            continue;
        }
        HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_QUERY_INFORMATION, FALSE,
                                   entry.th32ThreadID);
        if (!thread) {
            continue;
        }
        if (SuspendThread(thread) != static_cast<DWORD>(-1)) {
            struct {
                LONG exit_status;
                void* teb;
                void* client_id[2];
                ULONG_PTR affinity;
                LONG priority;
                LONG base_priority;
            } info{};
            if (query(thread, 0 /* ThreadBasicInformation */, &info, sizeof(info), nullptr) >= 0 &&
                info.teb) {
                fn(info.teb);
            }
            ResumeThread(thread);
        }
        CloseHandle(thread);
    }
    CloseHandle(snapshot);
}

// Entry point of every carrier DLL (reached through a jmp stub). Runs under the
// loader lock, like real TLS callbacks, and must not take g_tls_mutex.
//
// Guest thread notifications are delivered by the runner's .CRT$XLX callback
// through ThreadLifecycleDispatch, which keeps its own copy-on-write snapshot
// and never walks fields DetachTls can clear. This carrier keeps only the
// slot-0 giveback safety net; taking g_tls_mutex here would deadlock against
// AttachTls, which holds it while calling LoadLibraryW under the loader lock.
BOOL WINAPI TlsCarrierMain(HINSTANCE carrier, DWORD reason, LPVOID /*reserved*/) {
    (void)g_thread_attach_callback_anchor;
    if (reason != DLL_THREAD_ATTACH && reason != DLL_THREAD_DETACH) {
        return TRUE;
    }
    for (auto& slot : g_tls_slots) {
        if (slot.helper.load(std::memory_order_acquire) != carrier) {
            continue;
        }
        // Slot 0 shadowing is disabled here: guest code reads TLS through the
        // carrier's index (_tls_index, patched in AttachTls), not through slot 0.
        // Shadowing slot 0 replaces the host's TLS block on the thread and breaks
        // host CRT code (e.g. MSVCP140's _Mtx_lock) on worker threads created by
        // XTaskQueue/D3D12 after mapping. GiveBackSlot0 on DLL_THREAD_DETACH is
        // kept as a no-op safety net.
        if (slot.takes_slot0 && reason == DLL_THREAD_DETACH) {
            // The loader frees every slot of an exiting thread exactly once.
            GiveBackSlot0(NtCurrentTeb(), slot);
        }
        break;
    }
    return TRUE;
}

// The template is stored at its full size, zeros included: the Windows loader
// sizes a thread's block from the raw data range alone and ignores
// SizeOfZeroFill.
std::vector<uint8_t> BuildTlsCarrier(const uint8_t* tls_template, uint32_t raw_size,
                                     uint32_t block_size, uint32_t characteristics) {
    const uint32_t data_vsize = kTlsTemplateOffset + block_size;
    const uint32_t data_raw = AlignUp32(data_vsize, kFileAlign);
    const uint32_t reloc_rva = kDataRva + AlignUp32(data_vsize, kSectionAlign);
    const uint32_t text_off = kHeaderSize;
    const uint32_t data_off = text_off + kFileAlign;
    const uint32_t reloc_off = data_off + data_raw;
    std::vector<uint8_t> file(reloc_off + kFileAlign, 0);

    IMAGE_DOS_HEADER dos{};
    dos.e_magic = IMAGE_DOS_SIGNATURE;
    dos.e_lfanew = sizeof(IMAGE_DOS_HEADER);
    std::memcpy(file.data(), &dos, sizeof(dos));

    IMAGE_NT_HEADERS64 nt{};
    nt.Signature = IMAGE_NT_SIGNATURE;
    nt.FileHeader.Machine = IMAGE_FILE_MACHINE_AMD64;
    nt.FileHeader.NumberOfSections = 3;
    nt.FileHeader.SizeOfOptionalHeader = sizeof(IMAGE_OPTIONAL_HEADER64);
    nt.FileHeader.Characteristics =
        IMAGE_FILE_EXECUTABLE_IMAGE | IMAGE_FILE_LARGE_ADDRESS_AWARE | IMAGE_FILE_DLL;
    auto& oh = nt.OptionalHeader;
    oh.Magic = IMAGE_NT_OPTIONAL_HDR64_MAGIC;
    oh.MajorLinkerVersion = 14;
    oh.SizeOfCode = kFileAlign;
    oh.SizeOfInitializedData = data_raw + kFileAlign;
    oh.AddressOfEntryPoint = kTextRva;
    oh.BaseOfCode = kTextRva;
    oh.ImageBase = kCarrierBase;
    oh.SectionAlignment = kSectionAlign;
    oh.FileAlignment = kFileAlign;
    oh.MajorOperatingSystemVersion = 6;
    oh.MajorSubsystemVersion = 6;
    oh.SizeOfImage = reloc_rva + kSectionAlign;
    oh.SizeOfHeaders = kHeaderSize;
    oh.Subsystem = IMAGE_SUBSYSTEM_WINDOWS_CUI;
    oh.DllCharacteristics = IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE |
                            IMAGE_DLLCHARACTERISTICS_NX_COMPAT |
                            IMAGE_DLLCHARACTERISTICS_HIGH_ENTROPY_VA;
    oh.SizeOfStackReserve = 0x100000;
    oh.SizeOfStackCommit = 0x1000;
    oh.SizeOfHeapReserve = 0x100000;
    oh.SizeOfHeapCommit = 0x1000;
    oh.NumberOfRvaAndSizes = IMAGE_NUMBEROF_DIRECTORY_ENTRIES;
    oh.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress = kDataRva + kImportDescOffset;
    oh.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].Size = 2 * sizeof(IMAGE_IMPORT_DESCRIPTOR);
    oh.DataDirectory[IMAGE_DIRECTORY_ENTRY_IAT].VirtualAddress = kDataRva + kImportIatOffset;
    oh.DataDirectory[IMAGE_DIRECTORY_ENTRY_IAT].Size = 16;
    oh.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS].VirtualAddress = kDataRva;
    oh.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS].Size = sizeof(IMAGE_TLS_DIRECTORY64);
    oh.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC].VirtualAddress = reloc_rva;
    oh.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC].Size = 16;
    std::memcpy(file.data() + dos.e_lfanew, &nt, sizeof(nt));

    IMAGE_SECTION_HEADER sections[3]{};
    std::memcpy(sections[0].Name, ".text", 5);
    sections[0].Misc.VirtualSize = 12;
    sections[0].VirtualAddress = kTextRva;
    sections[0].SizeOfRawData = kFileAlign;
    sections[0].PointerToRawData = text_off;
    sections[0].Characteristics = IMAGE_SCN_CNT_CODE | IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_MEM_READ;
    std::memcpy(sections[1].Name, ".data", 5);
    sections[1].Misc.VirtualSize = data_vsize;
    sections[1].VirtualAddress = kDataRva;
    sections[1].SizeOfRawData = data_raw;
    sections[1].PointerToRawData = data_off;
    sections[1].Characteristics =
        IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE;
    std::memcpy(sections[2].Name, ".reloc", 6);
    sections[2].Misc.VirtualSize = 16;
    sections[2].VirtualAddress = reloc_rva;
    sections[2].SizeOfRawData = kFileAlign;
    sections[2].PointerToRawData = reloc_off;
    sections[2].Characteristics =
        IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_DISCARDABLE | IMAGE_SCN_MEM_READ;
    std::memcpy(file.data() + dos.e_lfanew + sizeof(nt), sections, sizeof(sections));

    // .text: mov rax, &TlsCarrierMain ; jmp rax
    uint8_t* text = file.data() + text_off;
    const uint64_t target = reinterpret_cast<uint64_t>(&TlsCarrierMain);
    text[0] = 0x48;
    text[1] = 0xB8;
    std::memcpy(text + 2, &target, sizeof(target));
    text[10] = 0xFF;
    text[11] = 0xE0;

    // .data: TLS directory, index variable, template.
    IMAGE_TLS_DIRECTORY64 dir{};
    dir.StartAddressOfRawData = kCarrierBase + kDataRva + kTlsTemplateOffset;
    dir.EndAddressOfRawData = dir.StartAddressOfRawData + block_size;
    dir.AddressOfIndex = kCarrierBase + kDataRva + kTlsIndexOffset;
    // An empty, null-terminated callback array, as compiler-built images have.
    dir.AddressOfCallBacks = kCarrierBase + kDataRva + kTlsCallbacksOffset;
    dir.Characteristics = characteristics;
    std::memcpy(file.data() + data_off, &dir, sizeof(dir));
    if (raw_size != 0) {
        std::memcpy(file.data() + data_off + kTlsTemplateOffset, tls_template, raw_size);
    }

    // One import. The Windows loader sets up implicit TLS while it resolves a
    // module's imports, and skips it for an image that has none.
    IMAGE_IMPORT_DESCRIPTOR import{};
    import.OriginalFirstThunk = kDataRva + kImportNamesOffset;
    import.Name = kDataRva + kImportDllOffset;
    import.FirstThunk = kDataRva + kImportIatOffset;
    std::memcpy(file.data() + data_off + kImportDescOffset, &import, sizeof(import));
    const uint64_t hint_rva = kDataRva + kImportHintOffset;
    std::memcpy(file.data() + data_off + kImportNamesOffset, &hint_rva, sizeof(hint_rva));
    std::memcpy(file.data() + data_off + kImportIatOffset, &hint_rva, sizeof(hint_rva));
    std::memcpy(file.data() + data_off + kImportHintOffset + 2, "Sleep", 6);
    std::memcpy(file.data() + data_off + kImportDllOffset, "KERNEL32.dll", 13);

    // .reloc: the four absolute addresses of the directory.
    IMAGE_BASE_RELOCATION block{};
    block.VirtualAddress = kDataRva;
    block.SizeOfBlock = 16;
    const uint16_t entries[4] = {
        static_cast<uint16_t>((IMAGE_REL_BASED_DIR64 << 12) |
                              offsetof(IMAGE_TLS_DIRECTORY64, StartAddressOfRawData)),
        static_cast<uint16_t>((IMAGE_REL_BASED_DIR64 << 12) |
                              offsetof(IMAGE_TLS_DIRECTORY64, EndAddressOfRawData)),
        static_cast<uint16_t>((IMAGE_REL_BASED_DIR64 << 12) |
                              offsetof(IMAGE_TLS_DIRECTORY64, AddressOfIndex)),
        static_cast<uint16_t>((IMAGE_REL_BASED_DIR64 << 12) |
                              offsetof(IMAGE_TLS_DIRECTORY64, AddressOfCallBacks)),
    };
    std::memcpy(file.data() + reloc_off, &block, sizeof(block));
    std::memcpy(file.data() + reloc_off + sizeof(block), entries, sizeof(entries));
    return file;
}

}  // namespace

Status AttachTls(uint8_t* image_base, const void* tls_directory, bool is_exe, TlsBinding* out,
                 uint32_t image_size) {
    const auto* dir = static_cast<const IMAGE_TLS_DIRECTORY64*>(tls_directory);
    if (!image_base || !dir || !out || dir->AddressOfIndex == 0 ||
        dir->EndAddressOfRawData < dir->StartAddressOfRawData ||
        dir->EndAddressOfRawData - dir->StartAddressOfRawData > kMaxTlsBytes ||
        dir->SizeOfZeroFill > kMaxTlsBytes) {
        return Status::Error(StatusCode::ParseError, "Guest TLS directory is malformed");
    }
    const auto raw_size = static_cast<uint32_t>(dir->EndAddressOfRawData - dir->StartAddressOfRawData);
    const auto* tls_template = reinterpret_cast<const uint8_t*>(dir->StartAddressOfRawData);
    // A directory without data still needs a valid index for its callbacks.
    uint32_t zero_fill = (raw_size == 0 && dir->SizeOfZeroFill == 0) ? 8 : dir->SizeOfZeroFill;
    uint32_t saved_offset = 0;
    if (is_exe) {
        // Host code in this process's executable reads slot 0 too, so the block
        // must be at least as large as the one it replaces.
        uint32_t block_size = AlignUp32(raw_size + zero_fill, 16);
        auto* host = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
        const auto* host_nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(
            host + reinterpret_cast<const IMAGE_DOS_HEADER*>(host)->e_lfanew);
        const auto& host_tls = host_nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];
        if (host_tls.VirtualAddress != 0) {
            const auto* host_dir =
                reinterpret_cast<const IMAGE_TLS_DIRECTORY64*>(host + host_tls.VirtualAddress);
            const uint64_t host_size = host_dir->EndAddressOfRawData -
                                       host_dir->StartAddressOfRawData + host_dir->SizeOfZeroFill;
            if (host_size > kMaxTlsBytes) {
                return Status::Error(StatusCode::DeviceError, "Host TLS block is too large to shadow");
            }
            block_size = (std::max)(block_size, AlignUp32(static_cast<uint32_t>(host_size), 16));
        }
        saved_offset = block_size;
        zero_fill = block_size + 16 - raw_size;
    }
    const std::vector<uint8_t> carrier =
        BuildTlsCarrier(tls_template, raw_size, raw_size + zero_fill, dir->Characteristics);

    wchar_t temp_dir[MAX_PATH + 1] = {};
    const DWORD temp_len = GetTempPathW(MAX_PATH, temp_dir);
    if (temp_len == 0 || temp_len > MAX_PATH) {
        return Status::Error(StatusCode::DeviceError, "GetTempPathW failed for the guest TLS carrier");
    }
    const std::wstring path = std::wstring(temp_dir) + L"blackwall_tls_" +
                              std::to_wstring(GetCurrentProcessId()) + L"_" +
                              std::to_wstring(g_carrier_counter.fetch_add(1)) + L".dll";

    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return Status::Error(StatusCode::DeviceError, "Cannot create the guest TLS carrier file");
    }
    DWORD written = 0;
    const BOOL write_ok = WriteFile(file, carrier.data(), static_cast<DWORD>(carrier.size()),
                                    &written, nullptr);
    CloseHandle(file);
    if (!write_ok || written != carrier.size()) {
        DeleteFileW(path.c_str());
        return Status::Error(StatusCode::DeviceError, "Cannot write the guest TLS carrier file");
    }

    std::lock_guard<TlsSpinLock> lock(g_tls_mutex);
    int slot_index = -1;
    for (int i = 0; i < static_cast<int>(sizeof(g_tls_slots) / sizeof(g_tls_slots[0])); ++i) {
        if (!g_tls_slots[i].used) {
            slot_index = i;
            break;
        }
    }
    if (slot_index < 0) {
        DeleteFileW(path.c_str());
        return Status::Error(StatusCode::DeviceError, "Too many guest images with TLS");
    }

    HMODULE module = LoadLibraryW(path.c_str());
    if (!module) {
        const DWORD err = GetLastError();
        DeleteFileW(path.c_str());
        return Status::Error(StatusCode::DeviceError,
                             "Loading the guest TLS carrier failed (Win32 error " +
                                 std::to_string(err) + ")");
    }

    DWORD index = 0;
    std::memcpy(&index, reinterpret_cast<const uint8_t*>(module) + kDataRva + kTlsIndexOffset,
                sizeof(index));

    // Check what the loader built for this thread before trusting it.
    void** tls_array = *reinterpret_cast<void***>(reinterpret_cast<uint8_t*>(NtCurrentTeb()) + 0x58);
    const uint8_t* block = tls_array ? static_cast<const uint8_t*>(tls_array[index]) : nullptr;
    if (!block || (raw_size != 0 && std::memcmp(block, tls_template, raw_size) != 0)) {
        FreeLibrary(module);
        DeleteFileW(path.c_str());
        return Status::Error(StatusCode::DeviceError,
                             "The host loader did not provide a TLS block for the guest image");
    }

    std::memcpy(reinterpret_cast<void*>(dir->AddressOfIndex), &index, sizeof(index));

    TlsSlot& slot = g_tls_slots[slot_index];
    slot.used = true;
    ++g_tls_generation;
    const uintptr_t range_end =
        image_size != 0 ? reinterpret_cast<uintptr_t>(image_base) + image_size
                        : reinterpret_cast<uintptr_t>(image_base);
    slot.guest_end.store(range_end, std::memory_order_release);
    slot.guest_base.store(image_base, std::memory_order_release);
    slot.callbacks.store(reinterpret_cast<const PIMAGE_TLS_CALLBACK*>(dir->AddressOfCallBacks),
                         std::memory_order_release);
    slot.index = index;
    slot.takes_slot0 = is_exe && index != 0;
    slot.saved_offset = saved_offset;
    slot.helper.store(module, std::memory_order_release);
    if (slot.takes_slot0) {
        // Slot 0 shadowing is disabled. Guest code accesses TLS via the carrier's
        // index (_tls_index, patched above), not via slot 0. Shadowing slot 0
        // replaces the host's TLS block on the thread and breaks host CRT code:
        // MSVCP140's _Mtx_lock on worker threads created by XTaskQueue/D3D12,
        // and GDK/CRT functions on the main thread while host code is on the stack.
        // ForEachThreadTeb shadowing is not used; TlsCarrierMain no longer
        // shadows slot 0 on DLL_THREAD_ATTACH either. If a future guest image
        // truly reads slot 0 directly, its code will need to be patched to use
        // the carrier's index instead.
    }

    out->helper_module = module;
    out->helper_path = path;
    out->index = index;
    out->slot = slot_index;
    return Status::Ok();
}

void EnableTlsCallbacks(TlsBinding* binding) {
    if (!binding || !binding->helper_module || binding->slot < 0) {
        return;
    }
    std::lock_guard<TlsSpinLock> lock(g_tls_mutex);
    TlsSlot& slot = g_tls_slots[binding->slot];
    slot.callbacks_enabled.store(true, std::memory_order_release);
    // Subscribed here rather than in AttachTls: until this point the image is
    // not executable and its process-attach callbacks have not run, so a thread
    // notification must not reach it.
    void* const guest_base = slot.guest_base.load(std::memory_order_acquire);
    const auto* const callbacks = slot.callbacks.load(std::memory_order_acquire);
    ThreadLifecycleDispatch::Instance().RegisterModule(
        guest_base, reinterpret_cast<const ThreadLifecycleCallback*>(callbacks), std::string());
    ThreadLifecycleDispatch::Instance().EnableModule(guest_base, true);
}

void DetachTls(TlsBinding* binding) {
    if (!binding || !binding->helper_module) {
        return;
    }
    {
        std::lock_guard<TlsSpinLock> lock(g_tls_mutex);
        if (binding->slot >= 0) {
            TlsSlot& slot = g_tls_slots[binding->slot];
            if (slot.takes_slot0) {
                // Must happen before the carrier unloads and its blocks are freed.
                // TlsCarrierMain runs under the loader lock, so holding it here
                // keeps a starting thread from taking slot 0 after it was given
                // back.
                using LockFn = LONG(NTAPI*)(ULONG, ULONG*, ULONG_PTR*);
                using UnlockFn = LONG(NTAPI*)(ULONG, ULONG_PTR);
                const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
                const auto lock_loader = reinterpret_cast<LockFn>(
                    reinterpret_cast<void*>(GetProcAddress(ntdll, "LdrLockLoaderLock")));
                const auto unlock_loader = reinterpret_cast<UnlockFn>(
                    reinterpret_cast<void*>(GetProcAddress(ntdll, "LdrUnlockLoaderLock")));
                ULONG_PTR cookie = 0;
                const bool locked =
                    lock_loader && unlock_loader && lock_loader(0, nullptr, &cookie) >= 0;
                slot.takes_slot0 = false;
                ForEachThreadTeb([&](void* teb) { GiveBackSlot0(teb, slot); });
                if (locked) {
                    unlock_loader(0, cookie);
                }
            }
            slot.callbacks_enabled.store(false, std::memory_order_release);
            // Withdrawn before the image can be unmapped: the subscription holds
            // a pointer into it.
            ThreadLifecycleDispatch::Instance().UnregisterModule(
                slot.guest_base.load(std::memory_order_acquire));
            slot.helper.store(nullptr, std::memory_order_release);
            slot.callbacks.store(nullptr, std::memory_order_release);
            slot.guest_base.store(nullptr, std::memory_order_release);
            slot.guest_end.store(0, std::memory_order_release);
            slot.used = false;
            ++g_tls_generation;
        }
    }
    // Takes the loader lock, so a thread still inside TlsCarrierMain finishes first.
    FreeLibrary(static_cast<HMODULE>(binding->helper_module));
    DeleteFileW(binding->helper_path.c_str());
    *binding = TlsBinding{};
}

// ---------------------------------------------------------------------------
// The guest's own TLS array
//
// A title reaches its thread-locals through `gs:[0x58]`, and an executable's own
// `_tls_index` is 0, so it reads slot 0 of the host's array - the slot the host's
// CRT and C++ runtime keep their thread state in. Rather than shadowing that
// slot (which corrupts host state on every thread, the report behind issue #150),
// the loader hands guest code its own array: the same entries as the host's,
// except that slot 0 and every attached image's slot name the guest block.
// ---------------------------------------------------------------------------
namespace {

// The arrays are per thread and only rebuilt when the set of attached images
// changes; they are freed when the thread exits. Each slot-0 executable gets
// its own array so two modules that both claim slot 0 cannot overwrite each
// other's replay.
constexpr uint32_t kGuestTlsSlots = 64;  // TEB::TlsSlots
constexpr uint32_t kGuestTlsKeyedModules = 8;

struct GuestTlsArrayBlock {
    void** slots = nullptr;
    uint32_t capacity = 0;
    uint32_t generation = 0;
};

struct GuestTlsArray {
    GuestTlsArrayBlock fallback;
    struct KeyedBlock {
        uintptr_t module_base = 0;
        GuestTlsArrayBlock block;
    };
    KeyedBlock keyed[kGuestTlsKeyedModules];

    // Freed by ReleaseGuestTlsArraysForCurrentThread from the runner's
    // thread-detach callback, after guest DllMain and TLS callbacks have run.
    // A thread_local destructor runs before that callback and would leave
    // guest detach code reading a freed guest TLS array.
};

thread_local GuestTlsArray g_thread_tls_array;

void** EnsureGuestTlsSlots(GuestTlsArrayBlock& block) {
    if (block.slots == nullptr) {
        block.slots = static_cast<void**>(std::calloc(kGuestTlsSlots, sizeof(void*)));
        if (block.slots == nullptr) {
            return nullptr;
        }
        block.capacity = kGuestTlsSlots;
        block.generation = 0;  // forces the fill below
    }
    return block.slots;
}

size_t HostCommittedTlsSlots(void** host_array) {
    size_t host_slots = kGuestTlsSlots;
    MEMORY_BASIC_INFORMATION mbi = {};
    if (VirtualQuery(host_array, &mbi, sizeof(mbi)) != 0 && mbi.State == MEM_COMMIT) {
        const uintptr_t region_end =
            reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        const size_t available =
            (region_end - reinterpret_cast<uintptr_t>(host_array)) / sizeof(void*);
        host_slots = available < kGuestTlsSlots ? available : kGuestTlsSlots;
    }
    return host_slots;
}

// Copies the host TLS array into the thread's guest array, given how many
// entries the host array actually has committed. Returns false when a used
// guest slot lies past the committed part: the array still answers null for
// it, but the caller must not mark the thread's generation current, so the
// next call fills again once the host array has grown to cover that slot.
// `slot0_module_base` selects which slot-0 executable owns slot 0; zero uses
// the shared fallback selection.
bool FillGuestTlsArray(GuestTlsArrayBlock& mine, void** host_array, size_t host_slots,
                       uintptr_t slot0_module_base) {
    for (uint32_t i = 0; i < kGuestTlsSlots; ++i) {
        mine.slots[i] = i < host_slots ? host_array[i] : nullptr;
    }
    void* primary_block = nullptr;
    void* module_block = nullptr;
    bool host_array_complete = true;
    for (const auto& slot : g_tls_slots) {
        if (!slot.used || slot.index >= kGuestTlsSlots) {
            continue;
        }
        if (slot.index >= host_slots) {
            // Issue #1066: the host array (TEB+0x58) has not been sized to
            // this slot yet, so the guest array keeps nullptr for it and the
            // generation stays stale to retry on the next call.
            host_array_complete = false;
            continue;
        }
        void* block = host_array[slot.index];
        if (block == nullptr) {
            continue;
        }
        mine.slots[slot.index] = block;
        // The slot-0 image is the title's executable when there is one:
        // its own `_tls_index` is 0 on the console.
        if (primary_block == nullptr || slot.takes_slot0.load(std::memory_order_acquire)) {
            primary_block = block;
        }
        if (slot0_module_base != 0 && slot.takes_slot0.load(std::memory_order_acquire) &&
            reinterpret_cast<uintptr_t>(slot.guest_base.load(std::memory_order_acquire)) ==
                slot0_module_base) {
            module_block = block;
        }
    }
    void* chosen = module_block != nullptr ? module_block : primary_block;
    if (chosen != nullptr) {
        mine.slots[0] = chosen;
    }
    return host_array_complete;
}

// Lock-free range lookup over the attached slot-0 images. A guest return
// address names its module, so the caller's slot 0 is replayed from the block
// of that module rather than from whichever executable was attached last.
uintptr_t Slot0ModuleBaseForRip(uintptr_t guest_rip) {
    if (guest_rip == 0) {
        return 0;
    }
    for (const auto& slot : g_tls_slots) {
        if (!slot.takes_slot0.load(std::memory_order_acquire)) {
            continue;
        }
        const uint8_t* base = slot.guest_base.load(std::memory_order_acquire);
        if (base == nullptr) {
            continue;
        }
        const uintptr_t begin = reinterpret_cast<uintptr_t>(base);
        const uintptr_t end = slot.guest_end.load(std::memory_order_acquire);
        if (guest_rip >= begin && guest_rip < end) {
            return begin;
        }
    }
    return 0;
}

}  // namespace

void* GuestTlsArrayForCurrentThread() { return GuestTlsArrayForCurrentThread(0); }

void* GuestTlsArrayForCurrentThread(uintptr_t guest_rip) {
    void** host_array = TlsArrayOf(NtCurrentTeb());
    if (host_array == nullptr) {
        return nullptr;
    }
    GuestTlsArray& mine = g_thread_tls_array;
    const uint32_t generation = g_tls_generation.load(std::memory_order_acquire);
    const uintptr_t module_base = Slot0ModuleBaseForRip(guest_rip);
    GuestTlsArrayBlock* block = &mine.fallback;
    if (module_base != 0) {
        GuestTlsArray::KeyedBlock* chosen = nullptr;
        int empty_index = -1;
        for (uint32_t i = 0; i < kGuestTlsKeyedModules; ++i) {
            if (mine.keyed[i].module_base == module_base) {
                chosen = &mine.keyed[i];
                break;
            }
            if (empty_index < 0 && mine.keyed[i].module_base == 0) {
                empty_index = static_cast<int>(i);
            }
        }
        if (chosen == nullptr) {
            const uint32_t index = empty_index >= 0
                                       ? static_cast<uint32_t>(empty_index)
                                       : static_cast<uint32_t>((module_base >> 12) %
                                                               kGuestTlsKeyedModules);
            chosen = &mine.keyed[index];
            if (chosen->module_base != module_base) {
                chosen->module_base = module_base;
                chosen->block.generation = 0;
            }
        }
        block = &chosen->block;
    }
    if (EnsureGuestTlsSlots(*block) == nullptr) {
        return nullptr;
    }
    // Fast path: the per-thread array is current, so no lock is taken. Every
    // TLS-array load site in the title lands here, so the steady state has to
    // be lock-free; the fill below runs once per thread (and once per
    // generation change) under the spinlock.
    if (block->generation == generation) {
        return block->slots;
    }
    {
        std::lock_guard<TlsSpinLock> lock(g_tls_mutex);
        if (block->generation != g_tls_generation.load(std::memory_order_acquire)) {
            // The host's per-thread TLS array (TEB+0x58) is sized on demand and
            // can hold fewer than the 64 slots guest code assumes. Copy only the
            // committed part; beyond it the guest array answers null, which is
            // what an unused slot reads back as.
            const size_t host_slots = HostCommittedTlsSlots(host_array);
            if (FillGuestTlsArray(*block, host_array, host_slots, module_base)) {
                block->generation = g_tls_generation.load(std::memory_order_relaxed);
            }
        }
    }
    return block->slots;
}

void ReleaseGuestTlsArraysForCurrentThread() {
    GuestTlsArray& mine = g_thread_tls_array;
    std::free(mine.fallback.slots);
    mine.fallback = {};
    for (auto& entry : mine.keyed) {
        std::free(entry.block.slots);
        entry.module_base = 0;
        entry.block = {};
    }
}

// Issue #1066 test seam: fills the calling thread's guest TLS array as if the
// host TLS array had `committed_slots` committed entries, without querying
// the TEB. Lets a test drive the short host-array path and then confirm the
// real lookup resolves the slot once the array has grown.
void* GuestTlsArrayFromHostArrayForTest(void** host_array, size_t committed_slots) {
    if (host_array == nullptr) {
        return nullptr;
    }
    GuestTlsArray& mine = g_thread_tls_array;
    if (EnsureGuestTlsSlots(mine.fallback) == nullptr) {
        return nullptr;
    }
    std::lock_guard<TlsSpinLock> lock(g_tls_mutex);
    if (FillGuestTlsArray(mine.fallback, host_array, committed_slots, 0)) {
        mine.fallback.generation = g_tls_generation.load(std::memory_order_relaxed);
    }
    return mine.fallback.slots;
}

// ---------------------------------------------------------------------------
// Guest module registry and the host queries answered from it
// ---------------------------------------------------------------------------
namespace {

struct Module {
    uint8_t* base = nullptr;
    uint32_t size = 0;
    std::string path;
    std::wstring wide_path;
    std::string name_lower;
    bool is_exe = false;
    // What mapping did about the image's exception function table. The C++
    // throw hook re-reads this: an exception raised from an image whose
    // table never reached the unwinder does not unwind at all.
    void* unwind_functions = nullptr;
    uint32_t unwind_count = 0;
    bool unwind_registered = false;
};

std::mutex g_modules_mutex;
std::vector<Module> g_modules;

const char kBackslash = static_cast<char>(92);

std::string BaseNameLower(const std::string& path) {
    size_t start = 0;
    for (size_t i = 0; i < path.size(); ++i) {
        if (path[i] == '/' || path[i] == kBackslash) {
            start = i + 1;
        }
    }
    std::string name = path.substr(start);
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) {
        return static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    });
    return name;
}

std::wstring Widen(const std::string& s) {
    if (s.empty()) {
        return std::wstring();
    }
    const int len = MultiByteToWideChar(CP_ACP, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>(len > 0 ? len : 0), L'x');
    if (len > 0) {
        MultiByteToWideChar(CP_ACP, 0, s.c_str(), static_cast<int>(s.size()), &out[0], len);
    }
    return out;
}

std::string Narrow(const wchar_t* s) {
    if (!s) {
        return std::string();
    }
    const int len = WideCharToMultiByte(CP_ACP, 0, s, -1, nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(len > 1 ? len - 1 : 0), 'x');
    if (len > 1) {
        WideCharToMultiByte(CP_ACP, 0, s, -1, &out[0], len, nullptr, nullptr);
    }
    return out;
}

bool FindByAddress(const void* address, Module* out) {
    const auto* p = static_cast<const uint8_t*>(address);
    std::lock_guard<std::mutex> lock(g_modules_mutex);
    for (const auto& m : g_modules) {
        if (p >= m.base && p < m.base + m.size) {
            *out = m;
            return true;
        }
    }
    return false;
}

bool FindPrimaryExe(Module* out) {
    std::lock_guard<std::mutex> lock(g_modules_mutex);
    for (const auto& m : g_modules) {
        if (m.is_exe) {
            *out = m;
            return true;
        }
    }
    return false;
}

bool FindByName(const std::string& name, Module* out) {
    const std::string wanted = BaseNameLower(name);
    std::lock_guard<std::mutex> lock(g_modules_mutex);
    for (const auto& m : g_modules) {
        if (m.name_lower == wanted || m.name_lower == wanted + ".dll" ||
            m.name_lower == wanted + ".exe") {
            *out = m;
            return true;
        }
    }
    return false;
}

// NULL means "the process image", which for guest code is the guest executable.
bool ResolveHandle(HMODULE handle, Module* out) {
    if (!handle) {
        return FindPrimaryExe(out);
    }
    Module m;
    if (FindByAddress(handle, &m) && m.base == reinterpret_cast<uint8_t*>(handle)) {
        *out = m;
        return true;
    }
    return false;
}

HMODULE WINAPI GuestGetModuleHandleA(LPCSTR name) {
    Module m;
    if (name ? FindByName(name, &m) : FindPrimaryExe(&m)) {
        return reinterpret_cast<HMODULE>(m.base);
    }
    return GetModuleHandleA(name);
}

HMODULE WINAPI GuestGetModuleHandleW(LPCWSTR name) {
    Module m;
    if (name ? FindByName(Narrow(name), &m) : FindPrimaryExe(&m)) {
        return reinterpret_cast<HMODULE>(m.base);
    }
    return GetModuleHandleW(name);
}

bool ResolveHandleEx(DWORD flags, const void* name, bool wide, HMODULE* module) {
    Module m;
    bool found = false;
    if (flags & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS) {
        found = FindByAddress(name, &m);
    } else if (!name) {
        found = FindPrimaryExe(&m);
    } else {
        found = FindByName(wide ? Narrow(static_cast<const wchar_t*>(name))
                                : std::string(static_cast<const char*>(name)), &m);
    }
    if (found && module) {
        *module = reinterpret_cast<HMODULE>(m.base);
    }
    return found && module;
}

BOOL WINAPI GuestGetModuleHandleExA(DWORD flags, LPCSTR name, HMODULE* module) {
    if (ResolveHandleEx(flags, name, false, module)) {
        return TRUE;
    }
    return GetModuleHandleExA(flags, name, module);
}

BOOL WINAPI GuestGetModuleHandleExW(DWORD flags, LPCWSTR name, HMODULE* module) {
    if (ResolveHandleEx(flags, name, true, module)) {
        return TRUE;
    }
    return GetModuleHandleExW(flags, name, module);
}

template <typename Char, typename String>
DWORD CopyModulePath(const String& path, Char* buffer, DWORD size) {
    if (!buffer || size == 0) {
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return 0;
    }
    const DWORD length = static_cast<DWORD>(path.size());
    const DWORD copied = length < size ? length : size - 1;
    std::copy(path.begin(), path.begin() + copied, buffer);
    buffer[copied] = 0;
    if (length >= size) {
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return size;
    }
    SetLastError(ERROR_SUCCESS);
    return copied;
}

DWORD WINAPI GuestGetModuleFileNameA(HMODULE module, LPSTR buffer, DWORD size) {
    Module m;
    if (ResolveHandle(module, &m)) {
        return CopyModulePath(m.path, buffer, size);
    }
    return GetModuleFileNameA(module, buffer, size);
}

DWORD WINAPI GuestGetModuleFileNameW(HMODULE module, LPWSTR buffer, DWORD size) {
    Module m;
    if (ResolveHandle(module, &m)) {
        return CopyModulePath(m.wide_path, buffer, size);
    }
    return GetModuleFileNameW(module, buffer, size);
}

PVOID WINAPI GuestRtlPcToFileHeader(PVOID pc, PVOID* base) {
    Module m;
    if (FindByAddress(pc, &m)) {
        if (base) {
            *base = m.base;
        }
        return m.base;
    }
    // Taken from ntdll itself, so that no redirected import can lead back here.
    using Fn = PVOID(WINAPI*)(PVOID, PVOID*);
    static const Fn real = reinterpret_cast<Fn>(reinterpret_cast<void*>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlPcToFileHeader")));
    if (!real) {
        if (base) {
            *base = nullptr;
        }
        return nullptr;
    }
    return real(pc, base);
}

// The console's VirtualFree accepts a size together with MEM_RELEASE: it frees
// the sub-range [lpAddress, lpAddress + dwSize) and keeps the rest of the
// reservation alive, which is how a title splits one large reservation into
// the regions it tracks separately. The host API refuses a size with
// MEM_RELEASE and rejects the console-only flag bits, so every such call
// failed, the failure paths skipped recording the region bases, and the first
// later dereference of a region pointer died on null. The translation is:
// MEM_RELEASE with a size becomes MEM_DECOMMIT of that range (the reservation
// stays, and a later commit of it succeeds either way); a size of zero with
// MEM_RELEASE, and plain MEM_DECOMMIT, pass through.
// The title creates its engine window during early initialisation and asserts
// when RegisterClassExA answers zero, which on the host happens when the class
// name is already registered (a second boot inside one process, or another
// module registering the same name). The atom itself is only used as a success
// marker here: CreateWindowExA looks the class up by name, so a synthetic atom
// keeps the start-up sequence intact without hiding the real answer.
ATOM WINAPI GuestRegisterClassExA(const WNDCLASSEXA* window_class) {
    const ATOM atom = RegisterClassExA(window_class);
    if (atom != 0) {
        char line[192] = {};
        std::snprintf(line, sizeof(line),
                      "[Blackwall][user32] RegisterClassExA ok atom=0x%X name=%s\n",
                      static_cast<unsigned>(atom),
                      window_class && window_class->lpszClassName ? window_class->lpszClassName : "(null)");
        std::fputs(line, stderr);
        std::fflush(stderr);
        return atom;
    }
    const DWORD error = GetLastError();
    char line[256] = {};
    std::snprintf(line, sizeof(line),
                  "[Blackwall][user32] RegisterClassExA failed (err=%lu) name=%s hInstance=%p\n",
                  error,
                  window_class && window_class->lpszClassName ? window_class->lpszClassName : "(null)",
                  window_class ? reinterpret_cast<void*>(window_class->hInstance) : nullptr);
    std::fputs(line, stderr);
    std::fflush(stderr);
    if (error == ERROR_CLASS_ALREADY_EXISTS) {
        return static_cast<ATOM>(0xC0DE);
    }
    return atom;
}

BOOL WINAPI GuestVirtualFree(LPVOID lpAddress, SIZE_T dwSize, DWORD dwFreeType) {
    using Fn = BOOL(WINAPI*)(LPVOID, SIZE_T, DWORD);
    static const Fn real = reinterpret_cast<Fn>(reinterpret_cast<void*>(
        GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "VirtualFree")));
    if (!real) {
        return FALSE;
    }
    constexpr DWORD kHostFreeTypes = MEM_RELEASE | MEM_DECOMMIT | MEM_COALESCE_PLACEHOLDERS |
                                     MEM_PRESERVE_PLACEHOLDER;
    const bool release_with_size = dwSize != 0 && (dwFreeType & MEM_RELEASE) != 0;
    // A split of a console placeholder reservation (MEM_RELEASE with
    // MEM_PRESERVE_PLACEHOLDER and a size): the runner reserved that region as
    // a plain reservation, so the split is bookkeeping only. The pages stay
    // reserved either way and the title commits the sub-ranges afterwards.
    using SplitsFn = BOOL(WINAPI*)(LPVOID, SIZE_T);
    static const SplitsFn splits = []() -> SplitsFn {
        const HMODULE xgr = GetModuleHandleW(L"xgameruntime.dll");
        return xgr ? reinterpret_cast<SplitsFn>(
                         GetProcAddress(xgr, "BlackwallConsoleReservationSplits"))
                   : nullptr;
    }();
    // Issue #310: a MEM_RELEASE a title asks for directly is the release the
    // xmem export never sees, so the allocator window the base registered ends
    // here. Resolved like the splits query above; the hook itself is inert
    // while no window is live.
    using WindowReleaseFn = void(WINAPI*)(LPVOID);
    static const WindowReleaseFn window_release = []() -> WindowReleaseFn {
        const HMODULE xgr = GetModuleHandleW(L"xgameruntime.dll");
        return xgr ? reinterpret_cast<WindowReleaseFn>(
                         GetProcAddress(xgr, "BlackwallAllocatorWindowRelease"))
                   : nullptr;
    }();
    if (window_release && lpAddress && (dwFreeType & MEM_RELEASE) != 0) {
        window_release(lpAddress);
    }
    if (release_with_size && (dwFreeType & MEM_PRESERVE_PLACEHOLDER) != 0 && splits &&
        splits(lpAddress, dwSize)) {
        char line[192] = {};
        std::snprintf(line, sizeof(line),
                      "[Blackwall][memory] VirtualFree placeholder split: addr=%p size=0x%llX "
                      "type=0x%08X -> bookkeeping\n",
                      lpAddress, static_cast<unsigned long long>(dwSize), dwFreeType);
        std::fputs(line, stderr);
        std::fflush(stderr);
        return TRUE;
    }
    if (!release_with_size) {
        const DWORD host_type = dwFreeType & kHostFreeTypes;
        if (host_type != dwFreeType) {
            char line[160] = {};
            std::snprintf(line, sizeof(line),
                          "[Blackwall][memory] VirtualFree masked console bits: addr=%p size=0x%llX "
                          "type=0x%08X -> 0x%08X\n",
                          lpAddress, static_cast<unsigned long long>(dwSize), dwFreeType, host_type);
            std::fputs(line, stderr);
            std::fflush(stderr);
        }
        const BOOL freed = real(lpAddress, dwSize, host_type);
        // Issue #697: a plain release or decommit reshapes the range a region
        // query reports; it used to return before the permission epoch moved.
        if (freed) {
            blackwall::console_insn::InvalidatePermissionCache();
        }
        return freed;
    }
    const BOOL decommitted = real(lpAddress, dwSize, MEM_DECOMMIT);
    {
        char line[192] = {};
        std::snprintf(line, sizeof(line),
                      "[Blackwall][memory] VirtualFree console sub-range: addr=%p size=0x%llX "
                      "type=0x%08X decommit=%d err=%lu\n",
                      lpAddress, static_cast<unsigned long long>(dwSize), dwFreeType,
                      static_cast<int>(decommitted), decommitted ? 0ul : GetLastError());
        std::fputs(line, stderr);
        std::fflush(stderr);
    }
    // A decommit changes page permissions the VEH emulator's thread-local
    // permission cache may hold stale.
    if (decommitted) {
        blackwall::console_insn::InvalidatePermissionCache();
    }
    return TRUE;
}

bool ImageRange(uint64_t offset, uint64_t length, size_t image_size) {
    return offset <= image_size && length <= static_cast<uint64_t>(image_size) - offset;
}

}  // namespace

namespace {

static_assert(runtime::kWindowDefaultCoord == CW_USEDEFAULT);
static_assert(runtime::kShowHide == SW_HIDE);
static_assert(runtime::kShowMinimize == SW_MINIMIZE);
static_assert(runtime::kShowMinNoActive == SW_SHOWMINNOACTIVE);
static_assert(runtime::kShowForceMinimize == SW_FORCEMINIMIZE);

bool GuestWindowHeadless() {
    return runtime::IsHeadlessEnvValue(std::getenv("BLACKWALL_HEADLESS"));
}

void AdjustGuestTopLevelWindow(DWORD& style, int& x, int& y, int& width, int& height,
                               HWND parent) {
    if ((style & WS_CHILD) != 0) return;
    const bool headless = GuestWindowHeadless();
    // Owned popups have a non-null parent but are still top-level windows, so
    // the headless WS_VISIBLE strip must run before the owned early return or
    // a headless run would open visible owned windows.
    style = static_cast<DWORD>(
        runtime::AdjustTopLevelWindowStyle(static_cast<uint32_t>(style), headless,
                                           static_cast<uint32_t>(WS_VISIBLE)));
    if (parent != nullptr) return;

    runtime::WindowRect work{};
    runtime::WindowRect monitor_rect{};
    // Explicit placements pick the monitor nearest the requested rect so
    // guests keep their intended screen on multi-monitor hosts. A
    // CW_USEDEFAULT origin has no requested rect, so those (and any failed
    // monitor query) fall back to the primary work area. monitor_rect stays
    // invalid in the fallback and the borderless fullscreen protection is
    // skipped instead of guessing monitor bounds there.
    if (x != CW_USEDEFAULT && y != CW_USEDEFAULT && width > 0 && height > 0 &&
        width != CW_USEDEFAULT && height != CW_USEDEFAULT) {
        RECT req{};
        req.left = static_cast<LONG>(x);
        req.top = static_cast<LONG>(y);
        const int64_t req_right = static_cast<int64_t>(x) + static_cast<int64_t>(width);
        const int64_t req_bottom = static_cast<int64_t>(y) + static_cast<int64_t>(height);
        if (req_right <= static_cast<int64_t>(INT32_MAX) &&
            req_bottom <= static_cast<int64_t>(INT32_MAX)) {
            req.right = static_cast<LONG>(req_right);
            req.bottom = static_cast<LONG>(req_bottom);
            const HMONITOR monitor = MonitorFromRect(&req, MONITOR_DEFAULTTONEAREST);
            MONITORINFO info{};
            info.cbSize = sizeof(info);
            if (monitor != nullptr && GetMonitorInfoA(monitor, &info)) {
                work = runtime::WindowRect{
                    info.rcWork.left, info.rcWork.top, info.rcWork.right, info.rcWork.bottom};
                monitor_rect = runtime::WindowRect{info.rcMonitor.left, info.rcMonitor.top,
                                                   info.rcMonitor.right,
                                                   info.rcMonitor.bottom};
            }
        }
    }
    if (work.right <= work.left || work.bottom <= work.top) {
        RECT primary{};
        if (!SystemParametersInfoA(SPI_GETWORKAREA, 0, &primary, 0)) return;
        work = runtime::WindowRect{primary.left, primary.top, primary.right, primary.bottom};
    }
    const int orig_w = width;
    const int orig_h = height;
    const runtime::WindowPlacement fit = runtime::FitWindowToWorkArea(
        x, y, width, height, work, 0, 0, monitor_rect, (style & WS_CAPTION) == 0);
    if (!fit.adjusted) return;
    x = fit.x;
    y = fit.y;
    width = fit.width;
    height = fit.height;
    static std::atomic<uint32_t> s_logged{0};
    if (s_logged.fetch_add(1, std::memory_order_relaxed) < 8) {
        char line[256] = {};
        std::snprintf(line, sizeof(line),
                      "[Blackwall][user32] clamped guest window %dx%d -> %dx%d at (%d,%d) "
                      "(work=%ldx%ld headless=%d)\n",
                      orig_w, orig_h, width, height, x, y,
                      static_cast<long>(work.right - work.left),
                      static_cast<long>(work.bottom - work.top), headless ? 1 : 0);
        std::fputs(line, stderr);
        std::fflush(stderr);
    }
}

BOOL WINAPI GuestShowWindow(HWND window, int cmd_show) {
    if (runtime::ShouldSuppressWindowShow(GuestWindowHeadless(), window != nullptr, cmd_show)) {
        return IsWindowVisible(window);
    }
    return ShowWindow(window, cmd_show);
}

}  // namespace

// Guest window-title overrides so guest-created or guest-updated host windows
// display Blackwall's own title instead of the guest's internal window name.
HWND WINAPI GuestCreateWindowExA(DWORD ex_style, LPCSTR class_name, LPCSTR window_name,
                                 DWORD style, int x, int y, int width, int height,
                                 HWND parent, HMENU menu, HINSTANCE instance, LPVOID param) {
    AdjustGuestTopLevelWindow(style, x, y, width, height, parent);
    const HWND window = CreateWindowExA(ex_style, class_name, kBlackwallTitle, style, x, y, width,
                                        height, parent, menu, instance, param);
    if (window == nullptr) {
        char line[256] = {};
        std::snprintf(line, sizeof(line),
                      "[Blackwall][user32] CreateWindowExA failed (err=%lu) class=%s name=%s\n",
                      GetLastError(), class_name ? class_name : "(null)",
                      window_name ? window_name : "(null)");
        std::fputs(line, stderr);
        std::fflush(stderr);
    } else {
        runtime::AttachBootStatusToWindow(window);
    }
    return window;
}

HWND WINAPI GuestCreateWindowExW(DWORD ex_style, LPCWSTR class_name, LPCWSTR window_name,
                                 DWORD style, int x, int y, int width, int height,
                                 HWND parent, HMENU menu, HINSTANCE instance, LPVOID param) {
    AdjustGuestTopLevelWindow(style, x, y, width, height, parent);
    const HWND window = CreateWindowExW(ex_style, class_name, kBlackwallTitleWide, style, x, y,
                                        width, height, parent, menu, instance, param);
    if (window == nullptr) {
        char line[256] = {};
        std::snprintf(line, sizeof(line),
                      "[Blackwall][user32] CreateWindowExW failed (err=%lu) class=%ls name=%ls\n",
                      GetLastError(), class_name ? class_name : L"(null)",
                      window_name ? window_name : L"(null)");
        std::fputs(line, stderr);
        std::fflush(stderr);
    } else {
        runtime::AttachBootStatusToWindow(window);
    }
    return window;
}

int WINAPI GuestSetWindowTextA(HWND window, LPCSTR text) {
    const int result = SetWindowTextA(window, kBlackwallTitle);
    char line[224] = {};
    std::snprintf(line, sizeof(line),
                  "[Blackwall][user32] SetWindowTextA hwnd=%p from='%s' -> '%s'\n", window,
                  text ? text : "(null)", kBlackwallTitle);
    std::fputs(line, stderr);
    std::fflush(stderr);
    return result;
}

int WINAPI GuestSetWindowTextW(HWND window, LPCWSTR text) {
    const int result = SetWindowTextW(window, kBlackwallTitleWide);
    char line[224] = {};
    std::snprintf(line, sizeof(line),
                  "[Blackwall][user32] SetWindowTextW hwnd=%p from='%ls' -> '%ls'\n", window,
                  text ? text : L"(null)", kBlackwallTitleWide);
    std::fputs(line, stderr);
    std::fflush(stderr);
    return result;
}

// The console-shape VirtualFree as a linkable service.
// HleVirtualFree answers the routed api-ms VirtualFree import too, and the
// title's memory-layout stage splits its placeholder reservation with
// VirtualFree(address, size, MEM_RELEASE|MEM_PRESERVE_PLACEHOLDER) and a
// nonzero size, which the host rejects with ERROR_INVALID_PARAMETER. Both
// import names therefore answer through this shape.
int GuestVirtualFreeShape(void* lpAddress, size_t dwSize, uint32_t dwFreeType) {
    return static_cast<int>(GuestVirtualFree(static_cast<LPVOID>(lpAddress),
                                             static_cast<SIZE_T>(dwSize),
                                             static_cast<DWORD>(dwFreeType)));
}

void* FindExportInImage(const uint8_t* image, size_t image_size, const char* name,
                        uint16_t ordinal, bool by_ordinal) {
    if (image == nullptr || image_size < sizeof(IMAGE_DOS_HEADER)) {
        return nullptr;
    }
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < 0 ||
        !ImageRange(static_cast<uint64_t>(dos->e_lfanew), sizeof(IMAGE_NT_HEADERS64), image_size)) {
        return nullptr;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_EXPORT) {
        return nullptr;
    }
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (dir.VirtualAddress == 0) {
        return nullptr;
    }
    const uint64_t export_rva = dir.VirtualAddress;
    if (!ImageRange(export_rva, sizeof(IMAGE_EXPORT_DIRECTORY), image_size)) {
        return nullptr;
    }
    const auto* exp = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(image + export_rva);
    const uint64_t functions = exp->AddressOfFunctions;
    const uint64_t names = exp->AddressOfNames;
    const uint64_t name_ordinals = exp->AddressOfNameOrdinals;
    if (exp->NumberOfFunctions != 0 &&
        !ImageRange(functions, static_cast<uint64_t>(exp->NumberOfFunctions) * sizeof(uint32_t),
                    image_size)) {
        return nullptr;
    }
    if (exp->NumberOfNames != 0 &&
        (!ImageRange(names, static_cast<uint64_t>(exp->NumberOfNames) * sizeof(uint32_t),
                     image_size) ||
         !ImageRange(name_ordinals,
                     static_cast<uint64_t>(exp->NumberOfNames) * sizeof(uint16_t), image_size))) {
        return nullptr;
    }
    const auto* function_table = reinterpret_cast<const uint32_t*>(image + functions);
    uint32_t slot = 0;
    if (by_ordinal) {
        if (ordinal < exp->Base) {
            return nullptr;
        }
        slot = static_cast<uint32_t>(ordinal - exp->Base);
        if (slot >= exp->NumberOfFunctions) {
            return nullptr;
        }
    } else {
        if (name == nullptr) {
            return nullptr;
        }
        const auto* name_table = reinterpret_cast<const uint32_t*>(image + names);
        const auto* ordinal_table = reinterpret_cast<const uint16_t*>(image + name_ordinals);
        bool found = false;
        for (DWORD i = 0; i < exp->NumberOfNames; ++i) {
            const uint64_t at = name_table[i];
            if (!ImageRange(at, 1, image_size)) {
                return nullptr;
            }
            if (std::strcmp(reinterpret_cast<const char*>(image + at), name) != 0) {
                continue;
            }
            slot = ordinal_table[i];
            found = true;
            break;
        }
        if (!found || slot >= exp->NumberOfFunctions) {
            return nullptr;
        }
    }
    const uint32_t function_rva = function_table[slot];
    if (function_rva == 0 || function_rva >= image_size) {
        return nullptr;
    }
    // A forwarder's "address" is the RVA of a string inside the export
    // directory. Following it would mean resolving another module for the guest,
    // which is not what GetProcAddress answers here.
    if (dir.Size != 0 && function_rva >= export_rva &&
        function_rva - export_rva < dir.Size) {
        return nullptr;
    }
    return const_cast<uint8_t*>(image + function_rva);
}

void* GuestGetProcAddress(void* module, const char* name) {
    Module m;
    if (ResolveHandle(static_cast<HMODULE>(module), &m)) {
        const uintptr_t value = reinterpret_cast<uintptr_t>(name);
        void* found = (value >> 16) == 0
                          ? FindExportInImage(m.base, m.size, nullptr,
                                              static_cast<uint16_t>(value), true)
                          : FindExportInImage(m.base, m.size, name, 0, false);
        if (found == nullptr) {
            SetLastError(ERROR_PROC_NOT_FOUND);
        }
        return found;
    }
    return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(module), name));
}

void RegisterModule(uint8_t* base, uint32_t size, const std::string& path, bool is_exe) {
    Module m;
    m.base = base;
    m.size = size;
    m.path = path;
    m.wide_path = Widen(path);
    m.name_lower = BaseNameLower(path);
    m.is_exe = is_exe;
    std::lock_guard<std::mutex> lock(g_modules_mutex);
    g_modules.push_back(std::move(m));
}

void UnregisterModule(uint8_t* base) {
    std::lock_guard<std::mutex> lock(g_modules_mutex);
    g_modules.erase(std::remove_if(g_modules.begin(), g_modules.end(),
                                   [&](const Module& m) { return m.base == base; }),
                    g_modules.end());
}

void SetModuleUnwindState(void* image_base, void* runtime_functions, uint32_t count,
                          bool registered) {
    std::lock_guard<std::mutex> lock(g_modules_mutex);
    for (auto& m : g_modules) {
        if (m.base == image_base) {
            m.unwind_functions = runtime_functions;
            m.unwind_count = count;
            m.unwind_registered = registered;
            return;
        }
    }
}

bool EnsureModuleUnwindRegistered(const void* pc) {
    void* base = nullptr;
    size_t image_size = 0;
    {
        std::lock_guard<std::mutex> lock(g_modules_mutex);
        const auto* p = static_cast<const uint8_t*>(pc);
        for (const auto& m : g_modules) {
            if (p >= m.base && p < m.base + m.size) {
                if (m.unwind_registered) {
                    return true;
                }
                base = m.base;
                image_size = m.size;
                break;
            }
        }
        if (base == nullptr) {
            return false;
        }
    }

    // Read the exception directory out of the image, bounded like every
    // other read this registry does, and register it with the OS unwinder
    // outside the registry mutex (RtlAddFunctionTable takes a lock of its
    // own, and nothing here wants to hold two).
    const auto* image = static_cast<const uint8_t*>(base);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE ||
        !ImageRange(static_cast<uint64_t>(dos->e_lfanew), sizeof(IMAGE_NT_HEADERS64),
                    image_size)) {
        return false;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_EXCEPTION) {
        return false;
    }
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    if (dir.VirtualAddress == 0 || dir.Size < sizeof(RUNTIME_FUNCTION)) {
        // No table to register: the image unwinds by having nothing to find.
        std::lock_guard<std::mutex> lock(g_modules_mutex);
        for (auto& m : g_modules) {
            if (m.base == base) {
                m.unwind_registered = true;
                return true;
            }
        }
        return true;
    }
    const uint32_t count = dir.Size / sizeof(RUNTIME_FUNCTION);
    void* functions = const_cast<uint8_t*>(image) + dir.VirtualAddress;
    const bool registered = RtlAddFunctionTable(
        reinterpret_cast<PRUNTIME_FUNCTION>(functions), count,
        reinterpret_cast<DWORD64>(base)) != 0;
    std::lock_guard<std::mutex> lock(g_modules_mutex);
    for (auto& m : g_modules) {
        if (m.base == base) {
            m.unwind_functions = registered ? functions : nullptr;
            m.unwind_count = registered ? count : 0;
            m.unwind_registered = registered;
            return registered;
        }
    }
    // The module was unregistered while the table was being read and
    // registered: the table names memory the unmap is about to release, so
    // it comes back out here instead of outliving the image.
    if (registered) {
        RtlDeleteFunctionTable(reinterpret_cast<PRUNTIME_FUNCTION>(functions));
    }
    return registered;
}

void RemoveModuleUnwindTable(void* image_base, void* mapping_table) {
    if (image_base == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_modules_mutex);
    for (auto& m : g_modules) {
        if (m.base != image_base) {
            continue;
        }
        if (m.unwind_functions != nullptr && m.unwind_functions != mapping_table) {
            // The safety net registered this one on demand; mapping's own
            // table is the caller's to delete and is never touched here.
            RtlDeleteFunctionTable(reinterpret_cast<PRUNTIME_FUNCTION>(m.unwind_functions));
        }
        m.unwind_functions = nullptr;
        m.unwind_count = 0;
        m.unwind_registered = false;
        return;
    }
}

void* FindModuleBase(const void* address) {
    Module m;
    return FindByAddress(address, &m) ? m.base : nullptr;
}

bool DescribeModule(const void* address, ModuleDescription* out) {
    if (out == nullptr) {
        return false;
    }
    Module m;
    if (!FindByAddress(address, &m)) {
        return false;
    }
    out->base = m.base;
    out->size = m.size;
    out->path = m.path;
    out->is_exe = m.is_exe;
    return true;
}

bool DescribeModuleFixed(const void* address, FixedModuleDescription* out) {
    if (out == nullptr) return false;
    *out = FixedModuleDescription{};
    const auto* p = static_cast<const uint8_t*>(address);
    std::unique_lock<std::mutex> lock(g_modules_mutex, std::try_to_lock);
    if (!lock.owns_lock()) return false;
    for (const auto& m : g_modules) {
        if (p >= m.base && p < m.base + m.size) {
            out->base = m.base;
            out->size = m.size;
            out->is_exe = m.is_exe;
            const size_t room = sizeof(out->path) - 1;
            const size_t count = m.path.size() < room ? m.path.size() : room;
            std::memcpy(out->path, m.path.data(), count);
            out->path[count] = '\0';
            return true;
        }
    }
    return false;
}

size_t RegisteredModuleCount() {
    std::lock_guard<std::mutex> lock(g_modules_mutex);
    return g_modules.size();
}

size_t ActiveTlsSlotCount() {
    std::lock_guard<TlsSpinLock> lock(g_tls_mutex);
    size_t count = 0;
    for (const auto& slot : g_tls_slots) {
        if (slot.used) {
            ++count;
        }
    }
    return count;
}

namespace {

// Unambiguous function pointers for the window-title overrides: taking the
// address of a WINAPI function directly can be ambiguous under some toolchains
// (the symbol collides with the window-text macro/overload set), so each entry
// in kEntries points at a dedicated wrapper instead.
HWND WINAPI kCreateWindowExW(DWORD ex_style, LPCWSTR class_name, LPCWSTR window_name,
                             DWORD style, int x, int y, int width, int height,
                             HWND parent, HMENU menu, HINSTANCE instance, LPVOID param) {
    return GuestCreateWindowExW(ex_style, class_name, window_name, style, x, y, width,
                                height, parent, menu, instance, param);
}
int WINAPI kSetWindowTextA(HWND window, LPCSTR text) {
    return GuestSetWindowTextA(window, text);
}
int WINAPI kSetWindowTextW(HWND window, LPCWSTR text) {
    return GuestSetWindowTextW(window, text);
}

}  // namespace

void* LookupImportOverride(const std::string& target_dll_lower, const std::string& symbol) {
    // The guest API emulation (the virtual drives, the offline network, the
    // console's identity in the registry and the GUID calls).
    if (void* emulated = hle::LookupOverride(target_dll_lower, symbol, false, 0)) {
        if (symbol == "VirtualFree" || symbol == "VirtualAlloc" ||
        symbol == "RegisterClassExA" || symbol == "CreateWindowExA") {
            std::fprintf(stderr, "[Blackwall][memory] hle override answered dll=%s sym=%s\n",
                         target_dll_lower.c_str(), symbol.c_str());
            std::fflush(stderr);
        }
        return emulated;
    }
    if (symbol == "VirtualFree" || symbol == "VirtualAlloc" ||
        symbol == "RegisterClassExA" || symbol == "CreateWindowExA") {
        std::fprintf(stderr, "[Blackwall][memory] lookup dll=%s sym=%s\n",
                     target_dll_lower.c_str(), symbol.c_str());
        std::fflush(stderr);
    }
    // The memory family answers for the api-ms-win-core-memory forwards too:
    // the console semantics of VirtualFree do not depend on which name the
    // title imported it under. The window family covers the ntuser forwards
    // the title uses for its engine window.
    const bool memory_family = target_dll_lower == "kernel32.dll" ||
                               target_dll_lower == "kernelbase.dll" ||
                               target_dll_lower.rfind("api-ms-win-core-memory", 0) == 0 ||
                               target_dll_lower.rfind("api-ms-win-core-kernel32", 0) == 0;
    const bool window_family = target_dll_lower == "user32.dll" ||
                               target_dll_lower.rfind("ext-ms-win-rtcore-ntuser", 0) == 0 ||
                               target_dll_lower.rfind("api-ms-win-ntuser", 0) == 0;
    if (!memory_family && !window_family && target_dll_lower != "ntdll.dll") {
        return nullptr;
    }
    struct Entry {
        const char* name;
        void* address;
    };
    static const Entry kEntries[] = {
        {"GetModuleHandleA", reinterpret_cast<void*>(&GuestGetModuleHandleA)},
        {"GetModuleHandleW", reinterpret_cast<void*>(&GuestGetModuleHandleW)},
        {"GetModuleHandleExA", reinterpret_cast<void*>(&GuestGetModuleHandleExA)},
        {"GetModuleHandleExW", reinterpret_cast<void*>(&GuestGetModuleHandleExW)},
        {"GetModuleFileNameA", reinterpret_cast<void*>(&GuestGetModuleFileNameA)},
        {"GetModuleFileNameW", reinterpret_cast<void*>(&GuestGetModuleFileNameW)},
        {"VirtualFree", reinterpret_cast<void*>(&GuestVirtualFree)},
        {"RegisterClassExA", reinterpret_cast<void*>(&GuestRegisterClassExA)},
        {"CreateWindowExA", reinterpret_cast<void*>(&GuestCreateWindowExA)},
        {"CreateWindowExW", reinterpret_cast<void*>(&kCreateWindowExW)},
        {"ShowWindow", reinterpret_cast<void*>(&GuestShowWindow)},
        {"SetWindowTextA", reinterpret_cast<void*>(&kSetWindowTextA)},
        {"SetWindowTextW", reinterpret_cast<void*>(&kSetWindowTextW)},
        // A module the runner mapped itself is not in the host loader's module
        // list, so the host's GetProcAddress cannot answer for it: the export is
        // read out of the mapped image instead.
        {"GetProcAddress", reinterpret_cast<void*>(&GuestGetProcAddress)},
        {"RtlPcToFileHeader", reinterpret_cast<void*>(&GuestRtlPcToFileHeader)},
    };
    for (const auto& e : kEntries) {
        if (symbol == e.name) {
            return e.address;
        }
    }
    return nullptr;
}

namespace {

std::wstring LowerWide(std::wstring s) {
    for (auto& c : s) {
        if (c >= L'A' && c <= L'Z') {
            c = static_cast<wchar_t>(c + 32);
        }
    }
    return s;
}

// True for a host-loaded DLL that lives in the guest executable's directory
// tree, i.e. one that shipped with the title.
bool IsPackageModule(void* host_module) {
    Module exe;
    if (!FindPrimaryExe(&exe)) {
        return false;
    }
    std::wstring dir = LowerWide(exe.wide_path);
    size_t cut = std::wstring::npos;
    for (size_t i = 0; i < dir.size(); ++i) {
        if (dir[i] == L'/' || dir[i] == static_cast<wchar_t>(kBackslash)) {
            cut = i;
        }
    }
    if (cut == std::wstring::npos) {
        return false;
    }
    dir.resize(cut + 1);
    wchar_t path[MAX_PATH + 1] = {};
    const DWORD len = GetModuleFileNameW(static_cast<HMODULE>(host_module), path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return false;
    }
    return LowerWide(path).compare(0, dir.size(), dir) == 0;
}

}  // namespace

void PatchHostModuleForGuests(void* host_module) {
    auto* base = static_cast<uint8_t*>(host_module);
    // Low bits are set on data-file and image-resource handles.
    if (!base || (reinterpret_cast<uintptr_t>(base) & 0xFFFF) != 0) {
        return;
    }
    // The overrides fall back to the real functions through this module's own
    // imports, so those must stay as they are.
    HMODULE self = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&GuestRtlPcToFileHeader), &self) &&
        self == host_module) {
        return;
    }
    // Only two kinds of host-loaded module are touched: the C++ runtime, whose
    // throw looks up the image that owns the exception's type data, and DLLs
    // that shipped with the title. System DLLs keep their imports.
    const bool package_module = IsPackageModule(host_module);
    wchar_t module_path[MAX_PATH + 1] = {};
    GetModuleFileNameW(static_cast<HMODULE>(host_module), module_path, MAX_PATH);
    const bool runtime_module = BaseNameLower(Narrow(module_path)).compare(0, 9, "vcruntime") == 0;
    if (!package_module && !runtime_module) {
        return;
    }
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        return;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_IMPORT) {
        return;
    }
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (dir.VirtualAddress == 0) {
        return;
    }
    for (const auto* desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
         desc->Name != 0; ++desc) {
        if (desc->OriginalFirstThunk == 0) {
            continue;
        }
        const auto* names = reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + desc->OriginalFirstThunk);
        auto* iat = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + desc->FirstThunk);
        for (; names->u1.AddressOfData != 0; ++names, ++iat) {
            if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal)) {
                continue;
            }
            const auto* by_name =
                reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
            const char* symbol = reinterpret_cast<const char*>(by_name->Name);
            void* replacement = nullptr;
            if (std::strcmp(symbol, "RtlPcToFileHeader") == 0) {
                replacement = reinterpret_cast<void*>(&GuestRtlPcToFileHeader);
            } else if (package_module) {
                replacement = LookupImportOverride("kernel32.dll", symbol);
            }
            if (!replacement) {
                continue;
            }
            DWORD old_protect = 0;
            if (VirtualProtect(&iat->u1.Function, sizeof(ULONGLONG), PAGE_READWRITE, &old_protect)) {
                iat->u1.Function = reinterpret_cast<ULONGLONG>(replacement);
                VirtualProtect(&iat->u1.Function, sizeof(ULONGLONG), old_protect, &old_protect);
            }
        }
    }
}

#else  // !_WIN32

Status AttachTls(uint8_t*, const void*, bool, TlsBinding*, uint32_t) {
    return Status::Error(StatusCode::NotImplemented, "Guest TLS requires Windows x64");
}
void EnableTlsCallbacks(TlsBinding*) {}
void DetachTls(TlsBinding*) {}
void RegisterModule(uint8_t*, uint32_t, const std::string&, bool) {}
void UnregisterModule(uint8_t*) {}
void SetModuleUnwindState(void*, void*, uint32_t, bool) {}
void RemoveModuleUnwindTable(void*, void*) {}
bool EnsureModuleUnwindRegistered(const void*) { return false; }
void* FindModuleBase(const void*) { return nullptr; }
bool DescribeModule(const void*, ModuleDescription*) { return false; }
bool DescribeModuleFixed(const void*, FixedModuleDescription*) { return false; }
void* LookupImportOverride(const std::string&, const std::string&) { return nullptr; }
void* GuestTlsArrayForCurrentThread() { return nullptr; }
void* GuestTlsArrayForCurrentThread(uintptr_t) { return nullptr; }
void* GuestTlsArrayFromHostArrayForTest(void**, size_t) { return nullptr; }
void* FindExportInImage(const uint8_t*, size_t, const char*, uint16_t, bool) { return nullptr; }
void* GuestGetProcAddress(void*, const char*) { return nullptr; }
void PatchHostModuleForGuests(void*) {}
size_t RegisteredModuleCount() { return 0; }
size_t ActiveTlsSlotCount() { return 0; }

#endif

}  // namespace guest
}  // namespace blackwall
