// Host-process services the in-process loader provides for mapped guest
// SPDX-License-Identifier: GPL-3.0-or-later
// images: implicit TLS, module queries and the package drive mapping, plus the
// F33 loader fidelity pieces: guest TLS slot-0 redirection, GetProcAddress on a
// mapped image, the side-by-side package DLL route, the section copy bounds, the
// LOAD_CONFIG directory, the ApiSet namespace reader and the console allocation
// translation.

#define _CRT_SECURE_NO_WARNINGS

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>

#include "../src/loader/guest_modules.h"
#include "blackwall/loader/api_set.h"
#include "blackwall/loader/load_config.h"
#include "blackwall/loader/pe_mapper.h"
#include "blackwall/loader/pe_tls.h"
#include "blackwall/loader/tls_slot0.h"
#include "blackwall/runtime/console_alloc.h"
#include "blackwall/runtime/virtual_drive.h"
#include "sx_check.h"

using namespace blackwall;

namespace {

// Shaped like an MSVC image's TLS data: the magic-static epoch (INT_MIN) at +4.
const uint8_t kTemplate[16] = {0, 0, 0, 0, 0, 0, 0, 0x80, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};

struct FakeImage {
    uint8_t tls_data[16];
    uint32_t tls_index;
    PIMAGE_TLS_CALLBACK callbacks[2];
    IMAGE_TLS_DIRECTORY64 directory;
};

std::atomic<int> g_thread_attach{0};
std::atomic<int> g_thread_detach{0};
std::atomic<void*> g_callback_image{nullptr};

void NTAPI CountingTlsCallback(PVOID image, DWORD reason, PVOID) {
    g_callback_image.store(image);
    if (reason == DLL_THREAD_ATTACH) {
        g_thread_attach.fetch_add(1);
    } else if (reason == DLL_THREAD_DETACH) {
        g_thread_detach.fetch_add(1);
    }
}

void InitFakeImage(FakeImage* image) {
    std::memset(image, 0, sizeof(*image));
    std::memcpy(image->tls_data, kTemplate, sizeof(kTemplate));
    image->tls_index = 0xFFFFFFFFu;
    image->callbacks[0] = &CountingTlsCallback;
    image->directory.StartAddressOfRawData = reinterpret_cast<ULONGLONG>(image->tls_data);
    image->directory.EndAddressOfRawData = image->directory.StartAddressOfRawData + sizeof(kTemplate);
    image->directory.AddressOfIndex = reinterpret_cast<ULONGLONG>(&image->tls_index);
    image->directory.AddressOfCallBacks = reinterpret_cast<ULONGLONG>(image->callbacks);
    image->directory.SizeOfZeroFill = 48;
}

void** TlsArray() {
    return *reinterpret_cast<void***>(reinterpret_cast<uint8_t*>(NtCurrentTeb()) + 0x58);
}

// The block as compiled guest code reaches it: both DLLs and executables read
// through _tls_index, which AttachTls patches to the carrier's slot. Slot 0 is
// never shadowed: host CRT code on this process's threads (including worker
// threads spawned by XTaskQueue/D3D12) expects slot 0 to be the host's block.
uint8_t* GuestBlock(const FakeImage& image, bool /*is_exe*/) {
    return static_cast<uint8_t*>(TlsArray()[image.tls_index]);
}

bool BlockIsFreshTemplate(const uint8_t* block) {
    if (!block || std::memcmp(block, kTemplate, sizeof(kTemplate)) != 0) {
        return false;
    }
    for (size_t i = sizeof(kTemplate); i < sizeof(kTemplate) + 48; ++i) {
        if (block[i] != 0) {
            return false;
        }
    }
    return true;
}

void TestImplicitTls(bool is_exe) {
    FakeImage image;
    InitFakeImage(&image);
    g_thread_attach = 0;
    g_thread_detach = 0;
    void* const original_slot0 = TlsArray()[0];

    guest::TlsBinding binding;
    Status st = guest::AttachTls(reinterpret_cast<uint8_t*>(&image), &image.directory, is_exe, &binding);
    if (!st.ok()) {
        std::fprintf(stderr, "AttachTls failed: %s\n", st.message.c_str());
    }
    SX_REQUIRE(st.ok());
    SX_REQUIRE(image.tls_index == binding.index);
    SX_REQUIRE(image.tls_index != 0xFFFFFFFFu);

    uint8_t* main_block = GuestBlock(image, is_exe);
    SX_REQUIRE(BlockIsFreshTemplate(main_block));

    // Until the mapper enables them, thread callbacks must not run: the image
    // is not executable yet and has not seen process attach.
    std::thread early([] {});
    early.join();
    SX_REQUIRE(g_thread_attach.load() == 0 && g_thread_detach.load() == 0);
    guest::EnableTlsCallbacks(&binding);
    // Guest code reads TLS through _tls_index (the carrier's slot, patched by
    // AttachTls) for both DLLs and executables. Slot 0 is never shadowed, so the
    // host's slot 0 stays untouched on every thread.
    SX_REQUIRE(TlsArray()[binding.index] != nullptr);
    main_block[8] = 0xAA;  // this thread's copy only

    for (int round = 0; round < 8; ++round) {
        uint8_t* seen = nullptr;
        bool fresh = false;
        std::thread worker([&] {
            seen = GuestBlock(image, is_exe);
            fresh = BlockIsFreshTemplate(seen);
            if (seen) {
                seen[9] = 0xBB;
            }
        });
        worker.join();
                SX_REQUIRE(fresh);
        SX_REQUIRE(seen != main_block);
    }
    SX_REQUIRE(main_block[8] == 0xAA && main_block[9] == kTemplate[9]);
    SX_REQUIRE(g_thread_attach.load() == 8);
    SX_REQUIRE(g_thread_detach.load() == 8);
    SX_REQUIRE(g_callback_image.load() == &image);

    guest::DetachTls(&binding);
    SX_REQUIRE(binding.helper_module == nullptr);
    SX_REQUIRE(TlsArray()[0] == original_slot0);

    // A thread started after detach must not reach the unloaded image.
    std::thread late([] {});
    late.join();
    SX_REQUIRE(g_thread_attach.load() == 8);
}

void TestModuleQueries() {
    using GetHandleW = HMODULE(WINAPI*)(LPCWSTR);
    using GetHandleA = HMODULE(WINAPI*)(LPCSTR);
    using GetHandleExW = BOOL(WINAPI*)(DWORD, LPCWSTR, HMODULE*);
    using GetFileNameA = DWORD(WINAPI*)(HMODULE, LPSTR, DWORD);
    using PcToFileHeader = PVOID(WINAPI*)(PVOID, PVOID*);
    const auto handle_w = reinterpret_cast<GetHandleW>(guest::LookupImportOverride("kernel32.dll", "GetModuleHandleW"));
    const auto handle_a = reinterpret_cast<GetHandleA>(guest::LookupImportOverride("kernelbase.dll", "GetModuleHandleA"));
    const auto handle_ex = reinterpret_cast<GetHandleExW>(guest::LookupImportOverride("kernel32.dll", "GetModuleHandleExW"));
    const auto file_name = reinterpret_cast<GetFileNameA>(guest::LookupImportOverride("kernel32.dll", "GetModuleFileNameA"));
    const auto pc_to_header = reinterpret_cast<PcToFileHeader>(guest::LookupImportOverride("ntdll.dll", "RtlPcToFileHeader"));
    SX_REQUIRE(handle_w && handle_a && handle_ex && file_name && pc_to_header);
    SX_REQUIRE(guest::LookupImportOverride("kernel32.dll", "CreateFileW") != nullptr);
    SX_REQUIRE(guest::LookupImportOverride("kernel32.dll", "GetTickCount64") == nullptr);
    // PR #280 registers user32.dll GetModuleHandleW under the window family
    // (guest_modules.cpp kEntries), so it now answers through the guest override.
    SX_REQUIRE(guest::LookupImportOverride("user32.dll", "GetModuleHandleW") != nullptr);

    // Without a guest executable the host answers.
    SX_REQUIRE(handle_w(nullptr) == GetModuleHandleW(nullptr));

    static uint8_t fake_exe[0x3000];
    static uint8_t fake_dll[0x2000];
    const std::string exe_path = "X:/package/Mount/Game.exe";
    guest::RegisterModule(fake_exe, sizeof(fake_exe), exe_path, true);
    guest::RegisterModule(fake_dll, sizeof(fake_dll), "X:/package/Mount/Plugin.dll", false);

    SX_REQUIRE(handle_w(nullptr) == reinterpret_cast<HMODULE>(fake_exe));
    SX_REQUIRE(handle_a(nullptr) == reinterpret_cast<HMODULE>(fake_exe));
    SX_REQUIRE(handle_a("GAME.EXE") == reinterpret_cast<HMODULE>(fake_exe));
    SX_REQUIRE(handle_a("plugin") == reinterpret_cast<HMODULE>(fake_dll));
    SX_REQUIRE(handle_w(L"kernel32.dll") == GetModuleHandleW(L"kernel32.dll"));

    HMODULE from_address = nullptr;
    SX_REQUIRE(handle_ex(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                         reinterpret_cast<LPCWSTR>(fake_dll + 0x1234), &from_address));
    SX_REQUIRE(from_address == reinterpret_cast<HMODULE>(fake_dll));

    char path[MAX_PATH] = {};
    SX_REQUIRE(file_name(nullptr, path, sizeof(path)) == exe_path.size());
    SX_REQUIRE(exe_path == path);
    char tiny[8] = {};
    SX_REQUIRE(file_name(nullptr, tiny, sizeof(tiny)) == sizeof(tiny));
    SX_REQUIRE(GetLastError() == ERROR_INSUFFICIENT_BUFFER && tiny[7] == 0);

    PVOID base = nullptr;
    SX_REQUIRE(pc_to_header(fake_exe + 0x2FFF, &base) == fake_exe && base == fake_exe);
    SX_REQUIRE(pc_to_header(fake_exe + sizeof(fake_exe) + sizeof(fake_dll) + 0x100000, &base) !=
               fake_exe);
    SX_REQUIRE(guest::FindModuleBase(fake_dll) == fake_dll);

    guest::UnregisterModule(fake_exe);
    guest::UnregisterModule(fake_dll);
    SX_REQUIRE(guest::FindModuleBase(fake_dll) == nullptr);
    SX_REQUIRE(handle_w(nullptr) == GetModuleHandleW(nullptr));
}

char FreeDriveLetter() {
    const DWORD drives = GetLogicalDrives();
    for (char letter = 'Y'; letter >= 'H'; --letter) {
        if ((drives & (1u << (letter - 'A'))) == 0) {
            return letter;
        }
    }
    return 0;
}

bool DriveExists(char letter) {
    return (GetLogicalDrives() & (1u << (letter - 'A'))) != 0;
}

int CrashChild(char letter, const char* target) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    if (!vfs::MapPackageDrive(letter, target)) {
        return 3;
    }
    volatile int* bad = nullptr;
    *bad = 1;  // unhandled access violation
    return 4;
}

void TestPackageDrive(const char* self_path) {
    const char letter = FreeDriveLetter();
    SX_REQUIRE(letter != 0);
    const std::string target = std::filesystem::temp_directory_path().string();
    const std::string trimmed =
        (target.size() > 3 && (target.back() == '/' || target.back() == 92))
            ? target.substr(0, target.size() - 1) : target;

    // Normal lifetime.
    SX_REQUIRE(vfs::MapPackageDrive(letter, trimmed));
    SX_REQUIRE(DriveExists(letter));
    vfs::UnmapPackageDrive();
    vfs::UnmapPackageDrive();
    SX_REQUIRE(!DriveExists(letter));

    // A process that dies on an unhandled exception removes its mapping.
    std::string command = std::string(1, '"') + self_path + std::string(1, '"') + " --crash-child " +
                          std::string(1, letter) + " " + std::string(1, '"') + trimmed + std::string(1, '"');
    STARTUPINFOA startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION child{};
    SX_REQUIRE(CreateProcessA(nullptr, &command[0], nullptr, nullptr, FALSE, 0, nullptr, nullptr,
                              &startup, &child));
    SX_REQUIRE(WaitForSingleObject(child.hProcess, 60000) == WAIT_OBJECT_0);
    DWORD exit_code = 0;
    GetExitCodeProcess(child.hProcess, &exit_code);
    const DWORD dead_pid = child.dwProcessId;
    CloseHandle(child.hThread);
    CloseHandle(child.hProcess);
    SX_REQUIRE(exit_code != 0 && exit_code != 3 && exit_code != 4);
    SX_REQUIRE(!DriveExists(letter));

    // A mapping left by a killed process is removed by the next run.
    const char device[3] = {letter, ':', 0};
    SX_REQUIRE(DefineDosDeviceA(0, device, trimmed.c_str()));
    const std::string marker = target + (target.back() == 92 || target.back() == '/' ? "" : "/") +
                               "blackwall_drive_" + std::string(1, letter) + ".txt";
    std::FILE* file = std::fopen(marker.c_str(), "wb");
    SX_REQUIRE(file != nullptr);
    std::fprintf(file, "%lu%c%s", static_cast<unsigned long>(dead_pid), 10, trimmed.c_str());
    std::fclose(file);
    SX_REQUIRE(vfs::RecoverStaleDrive(letter));
    SX_REQUIRE(!DriveExists(letter));
    SX_REQUIRE(!std::filesystem::exists(marker));
    SX_REQUIRE(!vfs::RecoverStaleDrive(letter));
}

// ---------------------------------------------------------------------------
// F33: guest TLS slot-0 redirection
// ---------------------------------------------------------------------------

std::string LowerOf(const std::string& text) {
    std::string out = text;
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c + 32);
        }
    }
    return out;
}

std::filesystem::path PackageDir() {
    return std::filesystem::path(BLACKWALL_BINARY_DIR) / "packages" / "iat_probe";
}

blackwall::PeMapOptions LoaderOptions() {
    blackwall::PeMapOptions options;
    options.force_relocate = true;
    options.shim_directory = BLACKWALL_BINARY_DIR;
    options.title_module_directory = PackageDir().string();
    options.import_routing = true;
    options.auto_stub_missing = true;
    options.default_stub_return = 0x55AA1234ull;
    return options;
}

// `mov rcx, gs:[0x58] ; mov rax, [rcx] ; ret` - the access an executable makes
// to its own thread-local storage, and the one the redirect rewrites.
const uint8_t kGuestTlsSlot0Code[13] = {0x65, 0x48, 0x8B, 0x0C, 0x25, 0x58, 0x00, 0x00, 0x00,
                                        0x48, 0x8B, 0x01, 0xC3};

uint8_t* AllocateGuestCode(const uint8_t* code, size_t size) {
    void* page = VirtualAlloc(nullptr, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (page == nullptr) {
        std::fprintf(stderr, "VirtualAlloc failed for guest code\n");
    }
    SX_REQUIRE(page != nullptr);
    std::memcpy(page, code, size);
    FlushInstructionCache(GetCurrentProcess(), page, size);
    return static_cast<uint8_t*>(page);
}

void TestTlsArrayLoadScan() {
    std::vector<uint8_t> code(64, 0x90);
    const uint8_t rax_form[9] = {0x65, 0x48, 0x8B, 0x04, 0x25, 0x58, 0, 0, 0};
    // Same shape with a different modrm: not a `gs:[0x58]` load. This is the
    // 8-byte RIP-relative form; the next byte is the NOP padding at offset 17.
    const uint8_t near_miss[8] = {0x65, 0x48, 0x8B, 0x05, 0x25, 0x58, 0, 0};
    const uint8_t r9_form[9] = {0x65, 0x4C, 0x8B, 0x0C, 0x25, 0x58, 0, 0, 0};
    const uint8_t rsp_form[9] = {0x65, 0x48, 0x8B, 0x24, 0x25, 0x58, 0, 0, 0};
    std::memcpy(code.data(), rax_form, sizeof(rax_form));
    std::memcpy(code.data() + 9, near_miss, sizeof(near_miss));
    std::memcpy(code.data() + 18, r9_form, sizeof(r9_form));
    std::memcpy(code.data() + 27, rsp_form, sizeof(rsp_form));

    std::vector<blackwall::TlsArrayLoadSite> sites;
    SX_REQUIRE(blackwall::FindTlsArrayLoads(code.data(), code.size(), &sites) == 3);
    SX_REQUIRE(sites.size() == 3);
    SX_REQUIRE(sites[0].offset == 0 && sites[0].target_register == 0);   // rax
    SX_REQUIRE(sites[1].offset == 18 && sites[1].target_register == 9);  // r9
    SX_REQUIRE(sites[2].offset == 27 && sites[2].target_register == 4);  // rsp
    // Without an output the scan still counts, and a range shorter than one
    // instruction is not a site at all.
    SX_REQUIRE(blackwall::FindTlsArrayLoads(code.data(), code.size(), nullptr) == 3);
    SX_REQUIRE(blackwall::FindTlsArrayLoads(code.data(), 8, nullptr) == 0);
    SX_REQUIRE(blackwall::FindTlsArrayLoads(nullptr, 64, nullptr) == 0);

    // A matching byte sequence inside a movabs immediate (spanning into the
    // next instruction) is not at an instruction boundary and must be skipped.
    std::vector<uint8_t> embedded(32, 0x90);
    const uint8_t hidden_in_imm[] = {0x48, 0xB8, 0x65, 0x48, 0x8B, 0x04,
                                     0x25, 0x58, 0x00, 0x00, 0x00, 0xC0};
    std::memcpy(embedded.data(), hidden_in_imm, sizeof(hidden_in_imm));
    std::memcpy(embedded.data() + 12, rax_form, sizeof(rax_form));
    std::vector<blackwall::TlsArrayLoadSite> boundary_sites;
    SX_REQUIRE(blackwall::FindTlsArrayLoads(embedded.data(), embedded.size(), &boundary_sites) ==
               1);
    SX_REQUIRE(boundary_sites.size() == 1);
    SX_REQUIRE(boundary_sites[0].offset == 12 && boundary_sites[0].target_register == 0);

    // The same bytes alone in the immediate are not counted at all.
    const uint8_t only_hidden[] = {0x48, 0xB8, 0x65, 0x48, 0x8B, 0x04,
                                   0x25, 0x58, 0x00, 0x00, 0x00, 0xC0, 0xC3};
    SX_REQUIRE(blackwall::FindTlsArrayLoads(only_hidden, sizeof(only_hidden), nullptr) == 0);
}

// Issue #1066: `66 0F 78 /r ib ib` is the SSE4a EXTRQ imm8, imm8 form. Both
// immediate bytes belong to the instruction, so a scan that stopped after the
// ModRM would read `65 48 ...` as the start of a guest TLS load.
void TestTlsArrayLoadScanExtrqImmediates() {
    const uint8_t extrq_hides_load[] = {
        0x66, 0x0F, 0x78, 0xC1,                          // extrq xmm0, imm8, imm8
        0x65, 0x48,                                      // the two immediate bytes
        0x8B, 0x04, 0x25, 0x58, 0x00, 0x00, 0x00,        // would complete a false load
    };
    SX_REQUIRE(blackwall::FindTlsArrayLoads(extrq_hides_load, sizeof(extrq_hides_load), nullptr) == 0);

    // A real `mov rcx, gs:[0x58]` placed after the EXTRQ is still found at its
    // own instruction boundary.
    const uint8_t extrq_then_load[] = {
        0x66, 0x0F, 0x78, 0xC1, 0x11, 0x22,              // extrq xmm0, 0x11, 0x22
        0x65, 0x48, 0x8B, 0x0C, 0x25, 0x58, 0x00, 0x00, 0x00,  // mov rcx, gs:[0x58]
    };
    std::vector<blackwall::TlsArrayLoadSite> sites;
    SX_REQUIRE(blackwall::FindTlsArrayLoads(extrq_then_load, sizeof(extrq_then_load), &sites) == 1);
    SX_REQUIRE(sites.size() == 1);
    SX_REQUIRE(sites[0].offset == 6 && sites[0].target_register == 1);  // rcx
}

// Issue #1073: `.pdata` bound TLS scanning and multi-module slot-0 replay.
void PokeU16(uint8_t* at, uint16_t value) { std::memcpy(at, &value, sizeof(value)); }
void PokeU32(uint8_t* at, uint32_t value) { std::memcpy(at, &value, sizeof(value)); }

uint8_t* AllocTlsPdataTestImage() {
    auto* image = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 0x10000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    SX_REQUIRE(image != nullptr);
    std::memset(image, 0, 0x10000);
    PokeU16(image, 0x5A4Du);  // IMAGE_DOS_SIGNATURE
    PokeU32(image + 0x3C, 0x80u);
    PokeU32(image + 0x80, 0x00004550u);  // IMAGE_NT_SIGNATURE
    uint8_t* optional = image + 0x80 + 24;
    PokeU16(optional, 0x20Bu);  // PE32+
    PokeU32(optional + 108, 16u);
    PokeU32(optional + 112 + 3 * 8, 0x2000u);  // exception directory RVA
    return image;
}

void TestTlsPdataBoundedScan() {
    uint8_t* image = AllocTlsPdataTestImage();
    const uint8_t tls_load_rax[9] = {0x65, 0x48, 0x8B, 0x04, 0x25, 0x58, 0, 0, 0};
    const uint8_t tls_load_rcx[9] = {0x65, 0x48, 0x8B, 0x0C, 0x25, 0x58, 0, 0, 0};
    // Function 1: padding then a real load, ending in ret.
    std::memset(image + 0x1000, 0x90, 16);
    std::memcpy(image + 0x1010, tls_load_rax, sizeof(tls_load_rax));
    image[0x1019] = 0xC3;
    std::memset(image + 0x101A, 0xCC, 0x26);
    // Inline data in the gap between the two functions: the same byte pattern,
    // but not inside any RUNTIME_FUNCTION range and not a leaf function.
    std::memset(image + 0x1040, 0xCC, 0x10);
    std::memcpy(image + 0x1050, tls_load_rax, sizeof(tls_load_rax));
    std::memset(image + 0x1059, 0xCC, 0x27);
    // Function 2: a load at its entry.
    std::memcpy(image + 0x1080, tls_load_rcx, sizeof(tls_load_rcx));
    image[0x1089] = 0xC3;
    std::memset(image + 0x108A, 0xCC, 0x36);

    uint8_t* pdata = image + 0x2000;
    PokeU32(pdata + 0, 0x1000u);
    PokeU32(pdata + 4, 0x1040u);
    PokeU32(pdata + 12, 0x1080u);
    PokeU32(pdata + 16, 0x10C0u);
    PokeU32(image + 0x80 + 24 + 112 + 3 * 8 + 4, 24u);

    std::vector<blackwall::TlsCodeRange> functions;
    SX_REQUIRE(blackwall::DecodeRuntimeFunctionRanges(image, 0x10000, &functions) == 2);
    SX_REQUIRE(functions.size() == 2);
    SX_REQUIRE(functions[0].start == image + 0x1000 && functions[0].size == 0x40);
    SX_REQUIRE(functions[1].start == image + 0x1080 && functions[1].size == 0x40);

    std::vector<blackwall::TlsArrayLoadSite> bounded;
    SX_REQUIRE(blackwall::FindTlsArrayLoadsInFunctions(image, 0x10000, functions, &bounded) == 2);
    SX_REQUIRE(bounded.size() == 2);
    SX_REQUIRE(bounded[0].offset == 0x1010 && bounded[0].target_register == 0);
    SX_REQUIRE(bounded[1].offset == 0x1080 && bounded[1].target_register == 1);
    // The old blind byte walk would also count the inline constant.
    SX_REQUIRE(blackwall::FindTlsArrayLoads(image + 0x1000, 0x200, nullptr) == 3);

    const std::vector<blackwall::TlsCodeRange> ranges{blackwall::TlsCodeRange{image + 0x1000, 0x200}};
    blackwall::TlsSlot0Redirect redirect;
    const Status installed = redirect.Install(image, 0x10000, ranges);
    SX_REQUIRE(installed.ok());
    SX_REQUIRE(redirect.Stats().sites_found == 2);
    SX_REQUIRE(redirect.Stats().sites_patched == 2);
    SX_REQUIRE(std::memcmp(image + 0x1010, tls_load_rax, sizeof(tls_load_rax)) != 0);
    SX_REQUIRE(std::memcmp(image + 0x1080, tls_load_rcx, sizeof(tls_load_rcx)) != 0);
    SX_REQUIRE(std::memcmp(image + 0x1050, tls_load_rax, sizeof(tls_load_rax)) == 0);
    redirect.Remove();
    SX_REQUIRE(std::memcmp(image + 0x1010, tls_load_rax, sizeof(tls_load_rax)) == 0);
    SX_REQUIRE(std::memcmp(image + 0x1080, tls_load_rcx, sizeof(tls_load_rcx)) == 0);
    VirtualFree(image, 0, MEM_RELEASE);
}

void TestTlsPdataRedundantLoadElision() {
    uint8_t* image = AllocTlsPdataTestImage();
    const uint8_t tls_load_rcx[9] = {0x65, 0x48, 0x8B, 0x0C, 0x25, 0x58, 0, 0, 0};
    std::memcpy(image + 0x1000, tls_load_rcx, sizeof(tls_load_rcx));
    // mov rax, [rcx]: reads rcx, so the next load into rcx is redundant.
    image[0x1009] = 0x48;
    image[0x100A] = 0x8B;
    image[0x100B] = 0x01;
    std::memcpy(image + 0x100C, tls_load_rcx, sizeof(tls_load_rcx));
    image[0x1015] = 0xC3;
    std::memset(image + 0x1016, 0xCC, 0x2A);
    uint8_t* pdata = image + 0x2000;
    PokeU32(pdata + 0, 0x1000u);
    PokeU32(pdata + 4, 0x1040u);
    PokeU32(image + 0x80 + 24 + 112 + 3 * 8 + 4, 12u);

    const std::vector<blackwall::TlsCodeRange> ranges{blackwall::TlsCodeRange{image + 0x1000, 0x40}};
    blackwall::TlsSlot0Options options;
    options.elide_redundant_loads = true;
    blackwall::TlsSlot0Redirect redirect;
    SX_REQUIRE(redirect.Install(image, 0x10000, ranges, options).ok());
    SX_REQUIRE(redirect.Stats().sites_found == 2);
    SX_REQUIRE(redirect.Stats().sites_patched == 1);
    SX_REQUIRE(redirect.Stats().sites_elided == 1);
    SX_REQUIRE(image[0x1000] == 0xE8);
    for (int i = 0; i < 9; ++i) {
        SX_REQUIRE(image[0x100C + i] == 0x90);
    }
    redirect.Remove();
    SX_REQUIRE(std::memcmp(image + 0x1000, tls_load_rcx, sizeof(tls_load_rcx)) == 0);
    SX_REQUIRE(std::memcmp(image + 0x100C, tls_load_rcx, sizeof(tls_load_rcx)) == 0);
    VirtualFree(image, 0, MEM_RELEASE);
}

void TestTlsSlot0MultiModuleIsolation() {
    FakeImage image_a;
    FakeImage image_b;
    InitFakeImage(&image_a);
    InitFakeImage(&image_b);
    image_a.tls_data[0] = 0xA1;
    image_b.tls_data[0] = 0xB2;

    uint8_t* code_a = AllocateGuestCode(kGuestTlsSlot0Code, sizeof(kGuestTlsSlot0Code));
    uint8_t* code_b = AllocateGuestCode(kGuestTlsSlot0Code, sizeof(kGuestTlsSlot0Code));
    guest::TlsBinding binding_a;
    guest::TlsBinding binding_b;
    SX_REQUIRE(guest::AttachTls(code_a, &image_a.directory, true, &binding_a, 0x1000).ok());
    SX_REQUIRE(guest::AttachTls(code_b, &image_b.directory, true, &binding_b, 0x1000).ok());
    uint8_t* block_a = GuestBlock(image_a, true);
    uint8_t* block_b = GuestBlock(image_b, true);
    SX_REQUIRE(block_a != nullptr && block_b != nullptr && block_a != block_b);
    SX_REQUIRE(block_a[0] == 0xA1 && block_b[0] == 0xB2);
    void* const host_slot0 = TlsArray()[0];

    blackwall::TlsSlot0Redirect redirect_a;
    blackwall::TlsSlot0Redirect redirect_b;
    SX_REQUIRE(redirect_a.Install(code_a, 0x1000,
                                  {blackwall::TlsCodeRange{code_a, 0x1000}}).ok());
    SX_REQUIRE(redirect_b.Install(code_b, 0x1000,
                                  {blackwall::TlsCodeRange{code_b, 0x1000}}).ok());
    using Slot0Fn = void* (*)();
    auto slot0_a = reinterpret_cast<Slot0Fn>(code_a);
    auto slot0_b = reinterpret_cast<Slot0Fn>(code_b);
    SX_REQUIRE(slot0_a() == block_a);
    SX_REQUIRE(slot0_b() == block_b);
    SX_REQUIRE(slot0_a() == block_a);
    SX_REQUIRE(slot0_b() == block_b);
    void** array_a = static_cast<void**>(
        guest::GuestTlsArrayForCurrentThread(reinterpret_cast<uintptr_t>(code_a) + 5));
    void** array_b = static_cast<void**>(
        guest::GuestTlsArrayForCurrentThread(reinterpret_cast<uintptr_t>(code_b) + 5));
    SX_REQUIRE(array_a != nullptr && array_b != nullptr && array_a != array_b);
    SX_REQUIRE(array_a[0] == block_a);
    SX_REQUIRE(array_b[0] == block_b);
    SX_REQUIRE(TlsArray()[0] == host_slot0);

    redirect_a.Remove();
    redirect_b.Remove();
    guest::DetachTls(&binding_a);
    guest::DetachTls(&binding_b);
    VirtualFree(code_a, 0, MEM_RELEASE);
    VirtualFree(code_b, 0, MEM_RELEASE);
}

void TestTlsSlot0XmmPreservation() {
    FakeImage image;
    InitFakeImage(&image);
    guest::TlsBinding binding;
    const Status attach = guest::AttachTls(reinterpret_cast<uint8_t*>(&image), &image.directory,
                                           true, &binding);
    SX_REQUIRE(attach.ok());

    std::vector<uint8_t> bytes;
    const auto emit = [&](std::initializer_list<uint8_t> values) {
        bytes.insert(bytes.end(), values);
    };
    emit({0xF3, 0x0F, 0x6F, 0x01});        // movdqu xmm0, [rcx]
    emit({0xF3, 0x0F, 0x6F, 0x49, 0x10});  // movdqu xmm1, [rcx+0x10]
    emit({0xF3, 0x0F, 0x6F, 0x51, 0x20});  // movdqu xmm2, [rcx+0x20]
    emit({0xF3, 0x0F, 0x6F, 0x59, 0x30});  // movdqu xmm3, [rcx+0x30]
    emit({0xF3, 0x0F, 0x6F, 0x61, 0x40});  // movdqu xmm4, [rcx+0x40]
    emit({0xF3, 0x0F, 0x6F, 0x69, 0x50});  // movdqu xmm5, [rcx+0x50]
    // mov rax, gs:[0x58] (target register 0, the shorter thunk shape)
    emit({0x65, 0x48, 0x8B, 0x04, 0x25, 0x58, 0x00, 0x00, 0x00});
    emit({0xF3, 0x0F, 0x7F, 0x02});        // movdqu [rdx], xmm0
    emit({0xF3, 0x0F, 0x7F, 0x4A, 0x10});  // movdqu [rdx+0x10], xmm1
    emit({0xF3, 0x0F, 0x7F, 0x52, 0x20});  // movdqu [rdx+0x20], xmm2
    emit({0xF3, 0x0F, 0x7F, 0x5A, 0x30});  // movdqu [rdx+0x30], xmm3
    emit({0xF3, 0x0F, 0x7F, 0x62, 0x40});  // movdqu [rdx+0x40], xmm4
    emit({0xF3, 0x0F, 0x7F, 0x6A, 0x50});  // movdqu [rdx+0x50], xmm5
    emit({0xC3});

    uint8_t* code = AllocateGuestCode(bytes.data(), bytes.size());
    blackwall::TlsSlot0Redirect redirect;
    const Status installed = redirect.Install(
        code, 0x1000, {blackwall::TlsCodeRange{code, bytes.size()}});
    SX_REQUIRE(installed.ok());
    SX_REQUIRE(redirect.Stats().sites_found == 1);
    SX_REQUIRE(redirect.Stats().sites_patched == 1);

    alignas(16) uint8_t input[96];
    alignas(16) uint8_t output[96];
    for (size_t i = 0; i < sizeof(input); ++i) {
        input[i] = static_cast<uint8_t>(i * 7u + 3u);
    }
    std::memset(output, 0, sizeof(output));
    using Function = void (*)(const void*, void*);
    reinterpret_cast<Function>(code)(input, output);
    SX_REQUIRE(std::memcmp(input, output, sizeof(input)) == 0);

    // The first thunk (target rax) saves and restores XMM0-XMM5 in its frame.
    const auto* thunk = static_cast<const uint8_t*>(redirect.ThunkPage());
    const uint8_t store_xmm5[6] = {0xF3, 0x0F, 0x7F, 0x6C, 0x24, 0x70};
    const uint8_t load_xmm5[6] = {0xF3, 0x0F, 0x6F, 0x6C, 0x24, 0x70};
    bool found_store = false;
    bool found_load = false;
    for (size_t i = 0; i + sizeof(store_xmm5) <= 128; ++i) {
        if (std::memcmp(thunk + i, store_xmm5, sizeof(store_xmm5)) == 0) {
            found_store = true;
        }
        if (std::memcmp(thunk + i, load_xmm5, sizeof(load_xmm5)) == 0) {
            found_load = true;
        }
    }
    SX_REQUIRE(found_store && found_load);

    redirect.Remove();
    VirtualFree(code, 0, MEM_RELEASE);
    guest::DetachTls(&binding);
}

void TestTlsSlot0Redirect() {
    FakeImage image;
    InitFakeImage(&image);
    guest::TlsBinding binding;
    const Status attach = guest::AttachTls(reinterpret_cast<uint8_t*>(&image), &image.directory, true,
                                           &binding);
    if (!attach.ok()) {
        std::fprintf(stderr, "AttachTls failed: %s\n", attach.message.c_str());
    }
    SX_REQUIRE(attach.ok());
    void* const host_slot0 = TlsArray()[0];
    uint8_t* const guest_block = GuestBlock(image, true);
    SX_REQUIRE(guest_block != nullptr);
    SX_REQUIRE(guest_block != host_slot0);

    uint8_t* code = AllocateGuestCode(kGuestTlsSlot0Code, sizeof(kGuestTlsSlot0Code));
    using Slot0Fn = void* (*)();
    auto slot0 = reinterpret_cast<Slot0Fn>(code);
    // Before the redirect the guest load reaches the host's own slot 0.
    SX_REQUIRE(slot0() == host_slot0);

    blackwall::TlsSlot0Redirect redirect;
    const std::vector<blackwall::TlsCodeRange> ranges{blackwall::TlsCodeRange{code, 0x1000}};
    const Status installed = redirect.Install(code, 0x1000, ranges);
    SX_REQUIRE(installed.ok());
    SX_REQUIRE(redirect.IsInstalled());
    SX_REQUIRE(redirect.Stats().sites_found == 1);
    SX_REQUIRE(redirect.Stats().sites_patched == 1);
    SX_REQUIRE(redirect.ThunkPage() != nullptr);
    {
        const auto thunk_page = reinterpret_cast<DWORD64>(redirect.ThunkPage());
        DWORD64 unwind_base = 0;
        SX_REQUIRE(RtlLookupFunctionEntry(thunk_page, &unwind_base, nullptr) != nullptr);
        SX_REQUIRE(unwind_base == thunk_page);
        DWORD64 inner_base = 0;
        SX_REQUIRE(RtlLookupFunctionEntry(thunk_page + 16, &inner_base, nullptr) != nullptr);
        SX_REQUIRE(inner_base == thunk_page);
    }

    // The same instruction now reads the guest's slot 0 ...
    SX_REQUIRE(slot0() == guest_block);
    // ... and the host's slot 0 is untouched, which is the whole point: host CRT
    // and MSVCP140 state on this thread is still where it was.
    SX_REQUIRE(TlsArray()[0] == host_slot0);
    {
        static thread_local int host_marker = 41;
        ++host_marker;
        SX_REQUIRE(host_marker == 42);
    }
    // A thread that has never run guest code gets its own guest block, and its
    // own host slot 0 is left alone as well.
    {
        void* on_thread = nullptr;
        void* host_slot0_on_thread = nullptr;
        std::thread worker([&] {
            host_slot0_on_thread = TlsArray()[0];
            on_thread = slot0();
        });
        worker.join();
        SX_REQUIRE(on_thread != nullptr);
        SX_REQUIRE(on_thread != guest_block);
        SX_REQUIRE(host_slot0_on_thread != nullptr);
        SX_REQUIRE(on_thread != TlsArray()[0]);
    }

    // Removing the redirect puts the original instruction back and deregisters
    // the thunk function table.
    const DWORD64 removed_thunk_page = reinterpret_cast<DWORD64>(redirect.ThunkPage());
    redirect.Remove();
    SX_REQUIRE(!redirect.IsInstalled());
    {
        DWORD64 gone_base = 0;
        SX_REQUIRE(RtlLookupFunctionEntry(removed_thunk_page, &gone_base, nullptr) == nullptr);
    }
    SX_REQUIRE(slot0() == TlsArray()[0]);
    SX_REQUIRE(TlsArray()[0] == host_slot0);

    // An image with no `gs:[0x58]` load is not an error, and a redirect without
    // an image base is refused.
    std::vector<uint8_t> quiet(64, 0xCC);
    uint8_t* quiet_code = AllocateGuestCode(quiet.data(), quiet.size());
    blackwall::TlsSlot0Redirect empty;
    SX_REQUIRE(empty.Install(quiet_code, 0x1000, {blackwall::TlsCodeRange{quiet_code, 0x1000}}).ok());
    SX_REQUIRE(empty.Stats().sites_found == 0 && empty.Stats().sites_patched == 0);
    SX_REQUIRE(!empty.IsInstalled());
    blackwall::TlsSlot0Redirect refused;
    SX_REQUIRE(!refused.Install(nullptr, 0, {}).ok());

    guest::DetachTls(&binding);
    SX_REQUIRE(TlsArray()[0] == host_slot0);
    VirtualFree(code, 0, MEM_RELEASE);
    VirtualFree(quiet_code, 0, MEM_RELEASE);
}

// Issue #1066: Remove() restores the original bytes and flushes the
// instruction cache for every site. The code page here is PAGE_EXECUTE_READ,
// so the round trip also proves the protection comes back, and the restored
// instruction runs with no test-side flush.
void TestTlsSlot0RemoveFlush() {
    FakeImage image;
    InitFakeImage(&image);
    guest::TlsBinding binding;
    SX_REQUIRE(guest::AttachTls(reinterpret_cast<uint8_t*>(&image), &image.directory, true,
                                &binding).ok());
    void* const host_slot0 = TlsArray()[0];
    uint8_t* const guest_block = GuestBlock(image, true);

    uint8_t* code = AllocateGuestCode(kGuestTlsSlot0Code, sizeof(kGuestTlsSlot0Code));
    DWORD old = 0;
    SX_REQUIRE(VirtualProtect(code, 0x1000, PAGE_EXECUTE_READ, &old) != FALSE);
    using Slot0Fn = void* (*)();
    auto slot0 = reinterpret_cast<Slot0Fn>(code);
    SX_REQUIRE(slot0() == host_slot0);

    {
        blackwall::TlsSlot0Redirect redirect;
        SX_REQUIRE(redirect.Install(code, 0x1000,
                                    {blackwall::TlsCodeRange{code, 0x1000}}).ok());
        SX_REQUIRE(redirect.Stats().sites_patched == 1);
        SX_REQUIRE(std::memcmp(code, kGuestTlsSlot0Code, sizeof(kGuestTlsSlot0Code)) != 0);
        SX_REQUIRE(slot0() == guest_block);
        redirect.Remove();
        SX_REQUIRE(!redirect.IsInstalled());
    }
    SX_REQUIRE(std::memcmp(code, kGuestTlsSlot0Code, sizeof(kGuestTlsSlot0Code)) == 0);
    MEMORY_BASIC_INFORMATION mbi{};
    SX_REQUIRE(VirtualQuery(code, &mbi, sizeof(mbi)) == sizeof(mbi));
    SX_REQUIRE(mbi.Protect == PAGE_EXECUTE_READ);
    SX_REQUIRE(slot0() == host_slot0);

    guest::DetachTls(&binding);
    VirtualFree(code, 0, MEM_RELEASE);
}

// Issue #1066: a host TLS array with fewer committed entries than a used
// guest slot needs must not advance the thread's generation, or the guest
// array keeps nullptr for that slot forever. Once the array covers the slot,
// the next lookup fills it.
void TestGuestTlsArrayLateGrowth() {
    FakeImage image;
    InitFakeImage(&image);
    guest::TlsBinding binding;
    SX_REQUIRE(guest::AttachTls(reinterpret_cast<uint8_t*>(&image), &image.directory, false,
                                &binding).ok());
    std::thread worker([&] {
        // The thread's own TEB TLS array, which the loader sized to cover the
        // carrier slot when this worker started.
        void** const host_array = TlsArray();
        void* const expected_block = host_array[binding.index];
        SX_REQUIRE(expected_block != nullptr);
        // The host array as an unexpanded TEB presents it: only the entries
        // below `binding.index` exist, so the carrier slot is not readable yet.
        std::vector<void*> short_array(64, nullptr);
        for (size_t i = 0; i < binding.index && i < short_array.size(); ++i) {
            short_array[i] = host_array[i];
        }
        short_array[binding.index] = expected_block;
        void* filled = guest::GuestTlsArrayFromHostArrayForTest(short_array.data(),
                                                                binding.index);
        SX_REQUIRE(filled != nullptr);
        SX_REQUIRE(static_cast<void**>(filled)[binding.index] == nullptr);

        // The real lookup now sees the grown TEB array. The stale generation
        // forces a refill, and the slot resolves instead of staying null.
        void* resolved = guest::GuestTlsArrayForCurrentThread();
        SX_REQUIRE(resolved != nullptr);
        SX_REQUIRE(static_cast<void**>(resolved)[binding.index] == expected_block);
    });
    worker.join();
    guest::DetachTls(&binding);
}

// ---------------------------------------------------------------------------
// F33: a mapped image answers for itself
// ---------------------------------------------------------------------------

bool TryCallGuarded(uint64_t (*fn)(), uint64_t* out, void** fault) {
    __try {
        *out = fn();
        return true;
    } __except ((*fault = GetExceptionInformation()->ExceptionRecord->ExceptionAddress,
                 EXCEPTION_EXECUTE_HANDLER)) {
        return false;
    }
}

void TestMappedModuleQueries() {
    const std::filesystem::path module = PackageDir() / "tls_probe.dll";
    SX_REQUIRE(std::filesystem::exists(module));
    blackwall::DllRedirectionTable redirects;
    blackwall::HleSymbolRegistry hle;
    blackwall::PeMapOptions options = LoaderOptions();
    options.redirect_static_tls = true;
    options.redirect_tls_slot0 = true;

    blackwall::MappedPeImage image;
    const Status st = image.MapFile(module.string(), redirects, hle, options);
    if (!st.ok()) {
        std::fprintf(stderr, "MapFile(%s) failed: %s\n", module.string().c_str(),
                     st.message.c_str());
    }
    SX_REQUIRE(st.ok());

    // The LOAD_CONFIG directory: the image ships none of its own cookie, so the
    // loader gives it a runner-owned one, and its CFG check pointer names runner
    // code instead of the image the host's CFG bitmap does not know about.
    SX_REQUIRE(image.LoadConfigApplied());
    const auto* bytes = reinterpret_cast<const uint8_t*>(image.MappedBase());
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(
        bytes + reinterpret_cast<const IMAGE_DOS_HEADER*>(bytes)->e_lfanew);
    const auto& config_dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG];
    SX_REQUIRE(config_dir.VirtualAddress != 0);
    const auto* config =
        reinterpret_cast<const IMAGE_LOAD_CONFIG_DIRECTORY64*>(bytes + config_dir.VirtualAddress);
    const auto outside_image = [&](uint64_t address) {
        return address < image.MappedBase() || address >= image.MappedBase() + image.SizeOfImage();
    };
    // The image carries its own cookie in .data (a /GS image does), so this one
    // is its own and stays where it is; the CFG variables are pointed at runner
    // code, which is what a /guard:cf image needs on a host that never mapped it.
    SX_REQUIRE(config->SecurityCookie != 0);
    SX_REQUIRE(!outside_image(config->SecurityCookie));
    SX_REQUIRE(config->GuardCFCheckFunctionPointer != 0);
    const uint64_t check_target =
        *reinterpret_cast<const uint64_t*>(config->GuardCFCheckFunctionPointer);
    SX_REQUIRE(check_target != 0 && outside_image(check_target));

    // The TLS slot-0 redirection ran on a real image: its `thread_local` access
    // went through a generated thunk, and that thunk page is runner memory rather
    // than part of the image.
    SX_REQUIRE(image.TlsSlot0SitesPatched() > 0);
    SX_REQUIRE(image.TlsSlot0ThunkPage() != nullptr);
    SX_REQUIRE(outside_image(reinterpret_cast<uint64_t>(image.TlsSlot0ThunkPage())));
    void* guest_array = guest::GuestTlsArrayForCurrentThread();
    SX_REQUIRE(guest_array != nullptr);
    SX_REQUIRE(guest_array != reinterpret_cast<void*>(TlsArray()));
    SX_REQUIRE(*static_cast<void**>(guest_array) != TlsArray()[0]);

    // GetProcAddress for the manually mapped module: by name and by ordinal,
    // both answered out of the mapped image.
    void* by_name = guest::GuestGetProcAddress(reinterpret_cast<void*>(image.MappedBase()),
                                               "TlsProbeEpoch");
    SX_REQUIRE(by_name != nullptr);
    SX_REQUIRE(by_name == image.GetExportAddress("TlsProbeEpoch"));
    SX_REQUIRE(guest::GuestGetProcAddress(reinterpret_cast<void*>(image.MappedBase()),
                                          MAKEINTRESOURCEA(1)) == by_name);
    SetLastError(0);
    SX_REQUIRE(guest::GuestGetProcAddress(reinterpret_cast<void*>(image.MappedBase()),
                                          "NoSuchExport") == nullptr);
    SX_REQUIRE(GetLastError() == ERROR_PROC_NOT_FOUND);
    // A host module still gets the host's answer.
    HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    SX_REQUIRE(guest::GuestGetProcAddress(kernel32, "GetLastError") ==
               reinterpret_cast<void*>(GetProcAddress(kernel32, "GetLastError")));

    using EpochFn = uint64_t (*)();
    using SetEpochFn = void (*)(uint64_t);
    auto epoch = reinterpret_cast<EpochFn>(by_name);
    auto set_epoch = reinterpret_cast<SetEpochFn>(guest::GuestGetProcAddress(
        reinterpret_cast<void*>(image.MappedBase()), "TlsProbeSetEpoch"));
    SX_REQUIRE(set_epoch != nullptr);
    // The call is guarded so a fault in guest TLS access is reported as a failed
    // check with the faulting address, not as a dead test process.
    uint64_t probed = 0;
    void* fault = nullptr;
    if (!TryCallGuarded(epoch, &probed, &fault)) {
        std::fprintf(stderr, "guest export faulted while reading its TLS: %p\n", fault);
    }
    SX_REQUIRE(probed == 0x5A17C0DEull);
    set_epoch(0x1234ull);
    SX_REQUIRE(epoch() == 0x1234ull);
    {
        uint64_t on_thread = 0;
        std::thread worker([&] { on_thread = epoch(); });
        worker.join();
        SX_REQUIRE(on_thread == 0x5A17C0DEull);
    }
    SX_REQUIRE(epoch() == 0x1234ull);

    image.Unmap();
    SX_REQUIRE(!image.IsMapped());
}

uint64_t HleTitleSideValue() { return 0x11112222ull; }

void TestTitleDllRouting() {
    const std::filesystem::path module = PackageDir() / "iat_probe.dll";
    SX_REQUIRE(std::filesystem::exists(module));
    blackwall::DllRedirectionTable redirects;
    blackwall::HleSymbolRegistry hle;
    blackwall::PeMapOptions options = LoaderOptions();

    // The package DLL is not a host module before or after the mapping: this
    // loader maps it itself instead of handing it to LoadLibraryExA.
    SX_REQUIRE(GetModuleHandleW(L"xtitleside.dll") == nullptr);
    const size_t modules_before = guest::RegisteredModuleCount();
    blackwall::MappedPeImage image;
    const Status st = image.MapFile(module.string(), redirects, hle, options);
    if (!st.ok()) {
        std::fprintf(stderr, "MapFile(%s) failed: %s\n", module.string().c_str(),
                     st.message.c_str());
    }
    SX_REQUIRE(st.ok());
    SX_REQUIRE(image.TitleModulesMapped() >= 1);
    bool saw_title = false;
    for (const auto& resolution : image.Resolutions()) {
        if (LowerOf(resolution.dll_name) != "xtitleside.dll") {
            continue;
        }
        SX_REQUIRE(resolution.kind == blackwall::ImportResolutionKind::TitleDll);
        SX_REQUIRE(resolution.bucket == blackwall::ImportBucket::TitleDll);
        saw_title = true;
    }
    SX_REQUIRE(saw_title);
    SX_REQUIRE(GetModuleHandleW(L"xtitleside.dll") == nullptr);
    using Fn = uint64_t (*)();
    auto title_value = reinterpret_cast<Fn>(image.GetExportAddress("ProbeTitleDllImport"));
    SX_REQUIRE(title_value != nullptr);
    SX_REQUIRE(title_value() == 0xB1AC0DEull);
    image.Unmap();
    // The image and the package DLL it mapped are gone from the guest registry:
    // their registrations named memory that has been released.
    SX_REQUIRE(guest::RegisteredModuleCount() == modules_before);

    // HLE first: an override for the package symbol wins, and the DLL is never
    // mapped for it.
    blackwall::HleSymbolRegistry overriding;
    overriding.RegisterSymbol("xtitleside.dll", "XTitleSideValue",
                              reinterpret_cast<void*>(&HleTitleSideValue));
    blackwall::MappedPeImage hle_image;
    SX_REQUIRE(hle_image.MapFile(module.string(), redirects, overriding, options).ok());
    SX_REQUIRE(hle_image.TitleModulesMapped() == 0);
    bool saw_hle_title = false;
    for (const auto& resolution : hle_image.Resolutions()) {
        if (LowerOf(resolution.dll_name) != "xtitleside.dll") {
            continue;
        }
        SX_REQUIRE(resolution.kind == blackwall::ImportResolutionKind::HleRegistry);
        saw_hle_title = true;
    }
    SX_REQUIRE(saw_hle_title);
    auto hle_value = reinterpret_cast<Fn>(hle_image.GetExportAddress("ProbeTitleDllImport"));
    SX_REQUIRE(hle_value != nullptr);
    SX_REQUIRE(hle_value() == 0x11112222ull);
    hle_image.Unmap();
}

// ---------------------------------------------------------------------------
// F33: the section copy bounds
// ---------------------------------------------------------------------------

const uint8_t kSectionPattern[16] = {0xDE, 0xAD, 0xBE, 0xEF, 0x01, 0x23, 0x45, 0x67,
                                     0x89, 0xAB, 0xCD, 0xEF, 0x10, 0x20, 0x30, 0x40};

// A one-section PE32+ image whose raw range and virtual size can disagree, so the
// copy the mapper makes is the one the test names.
std::vector<uint8_t> MakeSyntheticPe(uint32_t virtual_size, uint32_t raw_size, uint32_t image_size,
                                     bool truncate_raw) {
    constexpr uint32_t kHeaders = 0x200;
    constexpr uint32_t kTextRva = 0x1000;
    std::vector<uint8_t> file(kHeaders + raw_size, 0xA5);
    std::fill(file.begin(), file.begin() + kHeaders, uint8_t{0});
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(file.data());
    dos->e_magic = IMAGE_DOS_SIGNATURE;
    dos->e_lfanew = 0x80;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(file.data() + dos->e_lfanew);
    nt->Signature = IMAGE_NT_SIGNATURE;
    nt->FileHeader.Machine = IMAGE_FILE_MACHINE_AMD64;
    nt->FileHeader.NumberOfSections = 1;
    nt->FileHeader.SizeOfOptionalHeader = sizeof(IMAGE_OPTIONAL_HEADER64);
    nt->FileHeader.Characteristics = IMAGE_FILE_EXECUTABLE_IMAGE | IMAGE_FILE_LARGE_ADDRESS_AWARE;
    auto& oh = nt->OptionalHeader;
    oh.Magic = IMAGE_NT_OPTIONAL_HDR64_MAGIC;
    oh.ImageBase = 0x140000000ull;
    oh.SectionAlignment = 0x1000;
    oh.FileAlignment = 0x200;
    oh.SizeOfImage = image_size;
    oh.SizeOfHeaders = kHeaders;
    oh.Subsystem = IMAGE_SUBSYSTEM_WINDOWS_CUI;
    oh.NumberOfRvaAndSizes = IMAGE_NUMBEROF_DIRECTORY_ENTRIES;
    auto* section = IMAGE_FIRST_SECTION(nt);
    std::memcpy(section->Name, ".text", 6);
    section->Misc.VirtualSize = virtual_size;
    section->VirtualAddress = kTextRva;
    section->SizeOfRawData = raw_size;
    section->PointerToRawData = kHeaders;
    section->Characteristics = IMAGE_SCN_CNT_CODE | IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_MEM_READ;
    std::memcpy(file.data() + kHeaders, kSectionPattern, sizeof(kSectionPattern));
    if (truncate_raw) {
        file.resize(kHeaders + raw_size / 2);
    }
    return file;
}

void TestSectionCopyBounds() {
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "blackwall_f33_sections";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    SX_REQUIRE(!ec);
    const auto write = [&](const std::vector<uint8_t>& bytes, const char* name) {
        const std::filesystem::path path = dir / name;
        std::ofstream(path, std::ios::binary)
            .write(reinterpret_cast<const char*>(bytes.data()),
                   static_cast<std::streamsize>(bytes.size()));
        return path;
    };
    blackwall::DllRedirectionTable redirects;
    blackwall::HleSymbolRegistry hle;
    blackwall::PeMapOptions options;
    options.force_relocate = true;

    // Raw data padded past the image's virtual size. Only min(SizeOfRawData,
    // VirtualSize) bytes belong at the section's address, and the image ends at
    // that virtual size, so copying the whole raw range would run past it.
    {
        const auto path =
            write(MakeSyntheticPe(0x10, 0x200, 0x1010, false), "padded_section.dll");
        blackwall::MappedPeImage image;
        const Status st = image.MapFile(path.string(), redirects, hle, options);
        if (!st.ok()) {
            std::fprintf(stderr, "padded section image refused: %s\n", st.message.c_str());
        }
        SX_REQUIRE(st.ok());
        SX_REQUIRE(std::memcmp(reinterpret_cast<const void*>(image.MappedBase() + 0x1000),
                               kSectionPattern, sizeof(kSectionPattern)) == 0);
    }
    // Virtual size beyond the image is still a truncated image.
    {
        const auto path =
            write(MakeSyntheticPe(0x200, 0x200, 0x1010, false), "beyond_image.dll");
        blackwall::MappedPeImage image;
        SX_REQUIRE(image.MapFile(path.string(), redirects, hle, options).message ==
                   "Section bounds exceed PE image size");
    }
    // A raw range that is not in the file is a truncated image, whatever the
    // virtual size says.
    {
        const auto path = write(MakeSyntheticPe(0x10, 0x200, 0x1010, true), "truncated.dll");
        blackwall::MappedPeImage image;
        SX_REQUIRE(image.MapFile(path.string(), redirects, hle, options).message ==
                   "Section bounds exceed PE image size");
    }
    std::filesystem::remove_all(dir, ec);
}

// ---------------------------------------------------------------------------
// F33: the LOAD_CONFIG directory
// ---------------------------------------------------------------------------

uint64_t HostGuardCheckSentinel() { return 0; }
uint64_t HostGuardDispatchSentinel() { return 0; }

void TestLoadConfigPreparation() {
    constexpr size_t kImageSize = 0x2000;
    constexpr size_t kDirectoryOffset = 0x100;
    void* memory = VirtualAlloc(nullptr, kImageSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    SX_REQUIRE(memory != nullptr);
    auto* image = static_cast<uint8_t*>(memory);
    const uint64_t image_base = reinterpret_cast<uint64_t>(image);
    auto* config =
        reinterpret_cast<IMAGE_LOAD_CONFIG_DIRECTORY64*>(image + kDirectoryOffset);
    config->Size = sizeof(IMAGE_LOAD_CONFIG_DIRECTORY64);
    const auto outside = [&](uint64_t address) {
        return address < image_base || address >= image_base + kImageSize;
    };
    blackwall::LoadConfigState state;

    // 1. No cookie and no CFG: the loader owns a cookie for the image.
    SX_REQUIRE(blackwall::PrepareLoadConfig(image, kImageSize, config,
                                            sizeof(IMAGE_LOAD_CONFIG_DIRECTORY64), &state)
                   .ok());
    SX_REQUIRE(state.applied);
    SX_REQUIRE(state.cookie_replaced);
    SX_REQUIRE(config->SecurityCookie != 0 && outside(config->SecurityCookie));
    // No CFG dispatch pointer in this image, so no dispatch thunk page is
    // allocated for it (issue #1012).
    SX_REQUIRE(state.guard_dispatch_thunk == nullptr);
    blackwall::RestoreLoadConfig(&state);
    SX_REQUIRE(config->SecurityCookie == 0);
    SX_REQUIRE(!state.applied);

    // 2. A cookie inside the image is the image's own and is left alone.
    auto* image_cookie = reinterpret_cast<uint64_t*>(image + 0x800);
    *image_cookie = 0x1122334455667788ull;
    config->SecurityCookie = reinterpret_cast<uint64_t>(image_cookie);
    SX_REQUIRE(blackwall::PrepareLoadConfig(image, kImageSize, config,
                                            sizeof(IMAGE_LOAD_CONFIG_DIRECTORY64), &state)
                   .ok());
    SX_REQUIRE(!state.cookie_replaced);
    SX_REQUIRE(config->SecurityCookie == reinterpret_cast<uint64_t>(image_cookie));
    blackwall::RestoreLoadConfig(&state);
    config->SecurityCookie = 0;

    // 3. A directory outside the image is refused instead of written through.
    SX_REQUIRE(!blackwall::PrepareLoadConfig(image, kImageSize, image + kImageSize,
                                             sizeof(IMAGE_LOAD_CONFIG_DIRECTORY64), &state)
                    .ok());
    SX_REQUIRE(!blackwall::PrepareLoadConfig(image, kImageSize, config, 0, nullptr).ok());

    // 4. The CFG check and dispatch variables are pointed at runner code and put
    //    back when the image is given up.
    auto* check_slot = reinterpret_cast<uint64_t*>(image + 0x900);
    auto* dispatch_slot = reinterpret_cast<uint64_t*>(image + 0x980);
    *check_slot = reinterpret_cast<uint64_t>(&HostGuardCheckSentinel);
    *dispatch_slot = reinterpret_cast<uint64_t>(&HostGuardDispatchSentinel);
    config->GuardCFCheckFunctionPointer = reinterpret_cast<uint64_t>(check_slot);
    config->GuardCFDispatchFunctionPointer = reinterpret_cast<uint64_t>(dispatch_slot);
    SX_REQUIRE(blackwall::PrepareLoadConfig(image, kImageSize, config,
                                            sizeof(IMAGE_LOAD_CONFIG_DIRECTORY64), &state)
                   .ok());
    SX_REQUIRE(state.guard_replaced);
    SX_REQUIRE(*check_slot != reinterpret_cast<uint64_t>(&HostGuardCheckSentinel) &&
               outside(*check_slot));
    SX_REQUIRE(*dispatch_slot != reinterpret_cast<uint64_t>(&HostGuardDispatchSentinel) &&
               outside(*dispatch_slot));
    blackwall::RestoreLoadConfig(&state);
    SX_REQUIRE(*check_slot == reinterpret_cast<uint64_t>(&HostGuardCheckSentinel));
    SX_REQUIRE(*dispatch_slot == reinterpret_cast<uint64_t>(&HostGuardDispatchSentinel));

    // 5. A guard variable outside the image is refused rather than written
    //    through: it is not this loader's memory to rewrite.
    uint64_t outside_variable = reinterpret_cast<uint64_t>(&HostGuardCheckSentinel);
    config->GuardCFCheckFunctionPointer = reinterpret_cast<uint64_t>(&outside_variable);
    config->GuardCFDispatchFunctionPointer = 0;
    const Status refused = blackwall::PrepareLoadConfig(
        image, kImageSize, config, sizeof(IMAGE_LOAD_CONFIG_DIRECTORY64), &state);
    SX_REQUIRE(!refused.ok());
    SX_REQUIRE(!state.applied);

    VirtualFree(memory, 0, MEM_RELEASE);
}

// ---------------------------------------------------------------------------
// F33: the ApiSet namespace
// ---------------------------------------------------------------------------

void PutUtf16(std::vector<uint8_t>* blob, size_t at, const wchar_t* text) {
    SX_REQUIRE(at + wcslen(text) * 2 <= blob->size());
    std::memcpy(blob->data() + at, text, wcslen(text) * sizeof(wchar_t));
}

void TestApiSetResolution() {
    // A synthetic version-6 namespace for one contract, with two value entries:
    // a conditional one that only applies to an importer called "special.dll",
    // and the unconditional one every other module gets. The unconditional entry
    // is the answer, and its module name is normalized to a DLL name.
    std::vector<uint8_t> blob(0x200, 0);
    const uint32_t contract_offset = 0x80;
    const uint32_t condition_offset = 0xC0;
    const uint32_t conditional_module_offset = 0xE0;
    const uint32_t default_module_offset = 0x120;
    const wchar_t* contract = L"api-ms-win-core-synch-l1-2-0";
    const wchar_t* condition = L"special.dll";
    const wchar_t* conditional_module = L"user32.dll";
    const wchar_t* default_module = L"kernelbase";
    PutUtf16(&blob, contract_offset, contract);
    PutUtf16(&blob, condition_offset, condition);
    PutUtf16(&blob, conditional_module_offset, conditional_module);
    PutUtf16(&blob, default_module_offset, default_module);
    const auto put32 = [&](size_t at, uint32_t value) {
        std::memcpy(blob.data() + at, &value, sizeof(value));
    };
    put32(0, 6);      // Version
    put32(4, 0x200);  // Size
    put32(8, 0);      // Flags
    put32(12, 1);     // Count
    put32(16, 0x20);  // EntryOffset: the entry table starts after the header
    put32(0x20 + 0, 0);                                        // entry Flags
    put32(0x20 + 4, contract_offset);                          // NameOffset
    put32(0x20 + 8, static_cast<uint32_t>(wcslen(contract) * 2));
    put32(0x20 + 12, static_cast<uint32_t>(wcslen(contract) * 2));  // HashedLength
    put32(0x20 + 16, 0x40);                                    // ValueOffset
    put32(0x20 + 20, 2);                                       // ValueCount
    // value 0: the conditional entry, which is not the answer for a title.
    put32(0x40 + 0, 0);
    put32(0x40 + 4, condition_offset);
    put32(0x40 + 8, static_cast<uint32_t>(wcslen(condition) * 2));
    put32(0x40 + 12, conditional_module_offset);
    put32(0x40 + 16, static_cast<uint32_t>(wcslen(conditional_module) * 2));
    // value 1: the unconditional entry.
    put32(0x40 + 20 + 0, 0);
    put32(0x40 + 20 + 4, 0);
    put32(0x40 + 20 + 8, 0);
    put32(0x40 + 20 + 12, default_module_offset);
    put32(0x40 + 20 + 16, static_cast<uint32_t>(wcslen(default_module) * 2));

    std::string host;
    SX_REQUIRE(blackwall::ResolveApiSetContract(blob.data(), blob.size(),
                                                 "api-ms-win-core-synch-l1-2-0", &host).ok());
    SX_REQUIRE(host == "kernelbase.dll");
    // The contract is accepted in the form an import descriptor spells it.
    host.clear();
    SX_REQUIRE(blackwall::ResolveApiSetContract(blob.data(), blob.size(),
                                                "api-ms-win-core-synch-l1-2-0.dll", &host)
                   .ok());
    SX_REQUIRE(host == "kernelbase.dll");
    // A contract the namespace does not carry is not guessed at.
    SX_REQUIRE(!blackwall::ResolveApiSetContract(blob.data(), blob.size(),
                                                 "api-ms-win-core-file-l1-1-0", &host)
                    .ok());
    // Only the namespace version this parser knows is read.
    put32(0, 2);
    SX_REQUIRE(!blackwall::ResolveApiSetContract(blob.data(), blob.size(),
                                                 "api-ms-win-core-synch-l1-2-0", &host).ok());
    put32(0, 6);
    // A truncated snapshot is bounded, never walked past.
    SX_REQUIRE(!blackwall::ResolveApiSetContract(blob.data(), 8,
                                                 "api-ms-win-core-synch-l1-2-0", &host).ok());
    SX_REQUIRE(!blackwall::ResolveApiSetContract(nullptr, blob.size(),
                                                 "api-ms-win-core-synch-l1-2-0", &host).ok());

    // The host's own namespace: at least one of the contracts every Windows 10+
    // build carries resolves to a module name through the PEB, and the public
    // resolver returns exactly that answer.
    const char* const contracts[] = {
        "api-ms-win-core-synch-l1-2-0",      "api-ms-win-core-synch-l1-2-1",
        "api-ms-win-core-file-l1-2-0",       "api-ms-win-core-file-l1-2-1",
        "api-ms-win-core-heap-l1-1-0",       "api-ms-win-core-processthreads-l1-1-0",
    };
    size_t resolved_from_host = 0;
    for (const char* contract_name : contracts) {
        const std::string from_host = blackwall::ResolveApiSetDllFromPeb(contract_name);
        if (from_host.empty()) {
            continue;
        }
        ++resolved_from_host;
        SX_REQUIRE(from_host.size() > 4);
        SX_REQUIRE(from_host.compare(from_host.size() - 4, 4, ".dll") == 0);
        SX_REQUIRE(blackwall::ResolveApiSetDll(contract_name) == from_host);
    }
    SX_REQUIRE(resolved_from_host >= 1);
    // A contract the host does not carry still resolves through the fallback
    // table, and a plain DLL name is not a contract at all.
    SX_REQUIRE(!blackwall::ResolveApiSetDll("api-ms-win-core-synch-l1-2-0.dll").empty());
    SX_REQUIRE(blackwall::ResolveApiSetDll("kernel32.dll") == "kernel32.dll");
    SX_REQUIRE(blackwall::ApiSetContractName("API-MS-Win-Core-File-L1-1-0.DLL") ==
               "api-ms-win-core-file-l1-1-0");
}

// ---------------------------------------------------------------------------
// F33: the console's VirtualAlloc
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Issue #332: guest window title override
// ---------------------------------------------------------------------------

void TestWindowTitleOverrideLookup() {
    // The window family (user32.dll and the ntuser forwards) answers through
    // the guest overrides for these symbols.
    SX_REQUIRE(guest::LookupImportOverride("user32.dll", "CreateWindowExW") != nullptr);
    SX_REQUIRE(guest::LookupImportOverride("user32.dll", "SetWindowTextA") != nullptr);
    SX_REQUIRE(guest::LookupImportOverride("user32.dll", "SetWindowTextW") != nullptr);
    SX_REQUIRE(guest::LookupImportOverride("ext-ms-win-rtcore-ntuser-l1-1-0.dll",
                                           "CreateWindowExW") != nullptr);
    SX_REQUIRE(guest::LookupImportOverride("api-ms-win-ntuser-window-l1-1-0.dll",
                                           "SetWindowTextW") != nullptr);
    // Unrelated symbols still resolve through their own paths.
    SX_REQUIRE(guest::LookupImportOverride("user32.dll", "GetMessageA") == nullptr);
}

void TestWindowTitleOverrideCreate() {
    const HWND hwnd = guest::GuestCreateWindowExW(
        0, L"Static", L"guest internal title", WS_OVERLAPPEDWINDOW, 0, 0, 100, 100, nullptr,
        nullptr, GetModuleHandleA(nullptr), nullptr);
    SX_REQUIRE(hwnd != nullptr);
    char actual[128] = {};
    GetWindowTextA(hwnd, actual, sizeof(actual));
    SX_REQUIRE(std::strcmp(actual, "Blackwall - Xbox Series X|S") == 0);
    DestroyWindow(hwnd);
}

void TestWindowTitleOverrideSetTextA() {
    const HWND hwnd = CreateWindowExA(0, "Static", "anything", WS_OVERLAPPEDWINDOW, 0, 0, 100,
                                      100, nullptr, nullptr, GetModuleHandleA(nullptr), nullptr);
    SX_REQUIRE(hwnd != nullptr);
    SX_REQUIRE(guest::GuestSetWindowTextA(hwnd, "guest title") != 0);
    char actual[128] = {};
    GetWindowTextA(hwnd, actual, sizeof(actual));
    SX_REQUIRE(std::strcmp(actual, "Blackwall - Xbox Series X|S") == 0);
    DestroyWindow(hwnd);
}

void TestWindowTitleOverrideSetTextW() {
    const HWND hwnd = CreateWindowExW(0, L"Static", L"anything", WS_OVERLAPPEDWINDOW, 0, 0, 100,
                                      100, nullptr, nullptr, GetModuleHandleA(nullptr), nullptr);
    SX_REQUIRE(hwnd != nullptr);
    SX_REQUIRE(guest::GuestSetWindowTextW(hwnd, L"guest title") != 0);
    wchar_t actual[128] = {};
    GetWindowTextW(hwnd, actual, sizeof(actual) / sizeof(actual[0]));
    SX_REQUIRE(std::wcscmp(actual, L"Blackwall - Xbox Series X|S") == 0);
    DestroyWindow(hwnd);
}

void TestConsoleAllocation() {
    using blackwall::hle::TranslateConsoleAllocation;
    const auto graphics =
        TranslateConsoleAllocation(0, 0x10000, 0x10000000u | 0x1000u | 0x2000u, PAGE_READWRITE);
    SX_REQUIRE(graphics.graphics);
    SX_REQUIRE((graphics.host_alloc_type & 0x10000000u) == 0);
    SX_REQUIRE((graphics.host_alloc_type & (0x1000u | 0x2000u)) == (0x1000u | 0x2000u));
    SX_REQUIRE(graphics.host_protect == PAGE_READWRITE);
    const auto large = TranslateConsoleAllocation(0, 0x100000,
                                                  0x20000000u | 0x00400000u | 0x2000u,
                                                  PAGE_READWRITE);
    SX_REQUIRE(large.large_pages);
    SX_REQUIRE(!large.host_large_pages);
    SX_REQUIRE((large.host_alloc_type & 0x20000000u) == 0);
    SX_REQUIRE((large.host_alloc_type & 0x00400000u) == 0);
    const auto large_enabled = TranslateConsoleAllocation(
        0, 0x100000, 0x20000000u | 0x00400000u | 0x2000u, PAGE_READWRITE, true);
    SX_REQUIRE(large_enabled.large_pages);
    SX_REQUIRE(large_enabled.host_large_pages);
    SX_REQUIRE((large_enabled.host_alloc_type & 0x20000000u) != 0);
    SX_REQUIRE((large_enabled.host_alloc_type & 0x00400000u) == 0);
    SX_REQUIRE(TranslateConsoleAllocation(0x40000000ull, 0x1000, 0x2000u, PAGE_NOACCESS).low_4gib);
    SX_REQUIRE(!TranslateConsoleAllocation(0x7FF000000000ull, 0x1000, 0x3000u, PAGE_NOACCESS)
                    .low_4gib);
    // A reservation of a size that fits below 4 GiB counts as a low request.
    SX_REQUIRE(TranslateConsoleAllocation(0, 0x100000, 0x2000u, PAGE_NOACCESS).low_4gib);

    using VirtualAllocFn = void* (WINAPI*)(void*, size_t, uint32_t, uint32_t);
    auto hle_alloc =
        reinterpret_cast<VirtualAllocFn>(guest::LookupImportOverride("kernel32.dll", "VirtualAlloc"));
    SX_REQUIRE(hle_alloc != nullptr);
    // A request carrying the console's memory-type bits is placed, not refused.
    void* block = hle_alloc(nullptr, 0x10000, 0x10000000u | 0x1000u | 0x2000u, PAGE_READWRITE);
    SX_REQUIRE(block != nullptr);
    std::memset(block, 0x5A, 0x10000);
    SX_REQUIRE(static_cast<const uint8_t*>(block)[0xFFFF] == 0x5A);
    SX_REQUIRE(VirtualFree(block, 0, MEM_RELEASE) != FALSE);
    // A reservation the title wants below 4 GiB stays below 4 GiB.
    void* low = hle_alloc(reinterpret_cast<void*>(0x60000000ull), 0x10000, MEM_RESERVE,
                          PAGE_NOACCESS);
    SX_REQUIRE(low != nullptr);
    SX_REQUIRE(reinterpret_cast<uintptr_t>(low) < 0x100000000ull);
    SX_REQUIRE(VirtualFree(low, 0, MEM_RELEASE) != FALSE);
}

void TestLargePageSupportAndFallback() {
    using namespace blackwall::hle;
    struct FakeProbe {
        bool privilege_ok = false;
        uint32_t error = 1300;
        uint64_t minimum = 0x200000ull;
        int acquire_calls = 0;
        int minimum_calls = 0;
    };
    auto acquire = [](void* context, uint32_t* out_error) {
        auto* probe = static_cast<FakeProbe*>(context);
        ++probe->acquire_calls;
        if (out_error != nullptr) *out_error = probe->error;
        return probe->privilege_ok;
    };
    auto minimum = [](void* context) {
        auto* probe = static_cast<FakeProbe*>(context);
        ++probe->minimum_calls;
        return probe->minimum;
    };

    FakeProbe off;
    LargePageProbeOps off_ops;
    off_ops.context = &off;
    off_ops.acquire_lock_memory_privilege = acquire;
    off_ops.large_page_minimum = minimum;
    const LargePageSupport off_support = ProbeLargePageSupport(false, off_ops);
    SX_REQUIRE(!off_support.armed);
    SX_REQUIRE(!off_support.available);
    SX_REQUIRE(off.acquire_calls == 0 && off.minimum_calls == 0);

    FakeProbe denied;
    denied.privilege_ok = false;
    denied.error = 1300;
    LargePageProbeOps denied_ops;
    denied_ops.context = &denied;
    denied_ops.acquire_lock_memory_privilege = acquire;
    denied_ops.large_page_minimum = minimum;
    const LargePageSupport denied_support = ProbeLargePageSupport(true, denied_ops);
    SX_REQUIRE(denied_support.armed);
    SX_REQUIRE(!denied_support.privilege_available);
    SX_REQUIRE(!denied_support.available);
    SX_REQUIRE(denied_support.privilege_error == 1300u);
    SX_REQUIRE(denied.minimum_calls == 0);

    FakeProbe granted;
    granted.privilege_ok = true;
    granted.error = 0;
    LargePageProbeOps granted_ops;
    granted_ops.context = &granted;
    granted_ops.acquire_lock_memory_privilege = acquire;
    granted_ops.large_page_minimum = minimum;
    const LargePageSupport granted_support = ProbeLargePageSupport(true, granted_ops);
    SX_REQUIRE(granted_support.available);
    SX_REQUIRE(granted_support.privilege_available);
    SX_REQUIRE(granted_support.large_page_minimum == 0x200000ull);
    SX_REQUIRE(granted.minimum_calls == 1);

    struct FakeAlloc {
        void* large_result = nullptr;
        void* standard_result = reinterpret_cast<void*>(static_cast<uintptr_t>(0x1000));
        uint32_t large_error = 0;
        uint32_t standard_error = 0;
        int calls = 0;
        bool saw_large = false;
        bool saw_standard = false;
        size_t large_size = 0;
        size_t standard_size = 0;
        uint32_t large_type = 0;
        uint32_t standard_type = 0;
        uint32_t protect = 0;
        void* address = nullptr;
    };
    auto allocate = [](void* context, void* address, size_t size, uint32_t alloc_type,
                       uint32_t protect, uint32_t* out_error) -> void* {
        auto* allocation = static_cast<FakeAlloc*>(context);
        ++allocation->calls;
        allocation->address = address;
        allocation->protect = protect;
        if ((alloc_type & 0x20000000u) != 0) {
            allocation->saw_large = true;
            allocation->large_size = size;
            allocation->large_type = alloc_type;
            if (out_error != nullptr) *out_error = allocation->large_error;
            return allocation->large_result;
        }
        allocation->saw_standard = true;
        allocation->standard_size = size;
        allocation->standard_type = alloc_type;
        if (out_error != nullptr) *out_error = allocation->standard_error;
        return allocation->standard_result;
    };
    ConsoleLargePageOps alloc_ops;
    alloc_ops.allocate = allocate;

    // Switch off: no token probe, no large allocation, ordinary fallback.
    ResetLargePageTelemetryForTest();
    FakeAlloc switched_off;
    alloc_ops.context = &switched_off;
    ConsoleLargePageAllocation fallback = AllocateConsoleLargePage(
        nullptr, 0x300000, 0x3000u, PAGE_READWRITE, true, off_support, alloc_ops);
    SX_REQUIRE(fallback.address == switched_off.standard_result);
    SX_REQUIRE(!fallback.used_large_pages);
    SX_REQUIRE(fallback.fell_back);
    SX_REQUIRE(!fallback.large_attempted);
    SX_REQUIRE(!switched_off.saw_large);
    SX_REQUIRE(switched_off.saw_standard);
    SX_REQUIRE(switched_off.standard_size == 0x300000u);
    SX_REQUIRE((switched_off.standard_type & 0x20000000u) == 0);
    LargePageTelemetry telemetry = LargePageTelemetrySnapshot();
    SX_REQUIRE(telemetry.attempts == 1u);
    SX_REQUIRE(telemetry.large_allocations == 0u);
    SX_REQUIRE(telemetry.fallbacks == 1u);

    // Privilege denied: fallback again, first_error keeps ERROR_NOT_ALL_ASSIGNED.
    ResetLargePageTelemetryForTest();
    FakeAlloc denied_alloc;
    alloc_ops.context = &denied_alloc;
    fallback = AllocateConsoleLargePage(nullptr, 0x1000, 0x3000u, PAGE_READWRITE, true,
                                        denied_support, alloc_ops);
    SX_REQUIRE(fallback.fell_back);
    SX_REQUIRE(!fallback.used_large_pages);
    SX_REQUIRE(fallback.first_error == 1300u);
    SX_REQUIRE(denied_alloc.standard_size == 0x10000u);
    SX_REQUIRE(LargePageTelemetrySnapshot().fallbacks == 1u);

    // Privilege granted: one MEM_RESERVE | MEM_COMMIT | MEM_LARGE_PAGES call at
    // the host large-page alignment.
    ResetLargePageTelemetryForTest();
    FakeAlloc large_ok;
    large_ok.large_result = reinterpret_cast<void*>(static_cast<uintptr_t>(0x200000));
    alloc_ops.context = &large_ok;
    ConsoleLargePageAllocation allocated = AllocateConsoleLargePage(
        nullptr, 0x300000, 0x3000u, PAGE_READWRITE, true, granted_support, alloc_ops);
    SX_REQUIRE(allocated.address == large_ok.large_result);
    SX_REQUIRE(allocated.used_large_pages);
    SX_REQUIRE(!allocated.fell_back);
    SX_REQUIRE(allocated.large_attempted);
    SX_REQUIRE(allocated.size == 0x400000u);
    SX_REQUIRE(large_ok.calls == 1);
    SX_REQUIRE(large_ok.saw_large && !large_ok.saw_standard);
    SX_REQUIRE(large_ok.large_size == 0x400000u);
    SX_REQUIRE((large_ok.large_type & 0x20000000u) != 0);
    SX_REQUIRE((large_ok.large_type & 0x00003000u) == 0x00003000u);
    telemetry = LargePageTelemetrySnapshot();
    SX_REQUIRE(telemetry.attempts == 1u);
    SX_REQUIRE(telemetry.large_allocations == 1u);
    SX_REQUIRE(telemetry.fallbacks == 0u);

    // Large allocation refused: automatic 64 KiB fallback with the large bit
    // stripped, and both errors recorded.
    ResetLargePageTelemetryForTest();
    FakeAlloc large_failed;
    large_failed.large_result = nullptr;
    large_failed.large_error = 1455u;
    alloc_ops.context = &large_failed;
    fallback = AllocateConsoleLargePage(nullptr, 0x1000, 0x3000u, PAGE_READWRITE, true,
                                        granted_support, alloc_ops);
    SX_REQUIRE(fallback.address == large_failed.standard_result);
    SX_REQUIRE(!fallback.used_large_pages);
    SX_REQUIRE(fallback.fell_back);
    SX_REQUIRE(fallback.large_attempted);
    SX_REQUIRE(fallback.first_error == 1455u);
    SX_REQUIRE(large_failed.calls == 2);
    SX_REQUIRE(large_failed.saw_large && large_failed.saw_standard);
    SX_REQUIRE(large_failed.standard_size == 0x10000u);
    SX_REQUIRE((large_failed.standard_type & 0x20000000u) == 0);
    telemetry = LargePageTelemetrySnapshot();
    SX_REQUIRE(telemetry.attempts == 1u);
    SX_REQUIRE(telemetry.fallbacks == 1u);
    SX_REQUIRE(telemetry.fallback_failures == 0u);

    // Both the large call and the fallback refused: the failed fallback is
    // counted and no address is returned.
    ResetLargePageTelemetryForTest();
    FakeAlloc both_failed;
    both_failed.large_result = nullptr;
    both_failed.large_error = 1455u;
    both_failed.standard_result = nullptr;
    both_failed.standard_error = 8u;
    alloc_ops.context = &both_failed;
    fallback = AllocateConsoleLargePage(nullptr, 0x1000, 0x3000u, PAGE_READWRITE, true,
                                        granted_support, alloc_ops);
    SX_REQUIRE(fallback.address == nullptr);
    SX_REQUIRE(fallback.fell_back);
    SX_REQUIRE(fallback.first_error == 1455u);
    SX_REQUIRE(fallback.fallback_error == 8u);
    telemetry = LargePageTelemetrySnapshot();
    SX_REQUIRE(telemetry.fallbacks == 1u);
    SX_REQUIRE(telemetry.fallback_failures == 1u);

    // Switch parsing is exact-word and off by default.
    const char* previous = std::getenv(kLargePagesSwitchName);
    const std::string saved = previous != nullptr ? previous : "";
    _putenv_s(kLargePagesSwitchName, "1");
    SX_REQUIRE(LargePagesEnabledFromEnvironment());
    _putenv_s(kLargePagesSwitchName, "true");
    SX_REQUIRE(LargePagesEnabledFromEnvironment());
    _putenv_s(kLargePagesSwitchName, "0");
    SX_REQUIRE(!LargePagesEnabledFromEnvironment());
    _putenv_s(kLargePagesSwitchName, saved.c_str());
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 4 && std::strcmp(argv[1], "--crash-child") == 0) {
        return CrashChild(argv[2][0], argv[3]);
    }
    TestImplicitTls(false);
    TestImplicitTls(true);
    TestImplicitTls(true);  // attach again after a full detach
    TestModuleQueries();
    TestTlsArrayLoadScan();
    TestTlsArrayLoadScanExtrqImmediates();
    TestTlsPdataBoundedScan();
    TestTlsPdataRedundantLoadElision();
    TestTlsSlot0MultiModuleIsolation();
    TestTlsSlot0Redirect();
    TestTlsSlot0RemoveFlush();
    TestTlsSlot0XmmPreservation();
    TestGuestTlsArrayLateGrowth();
    TestMappedModuleQueries();
    TestSectionCopyBounds();
    TestLoadConfigPreparation();
    TestApiSetResolution();
    TestConsoleAllocation();
    TestLargePageSupportAndFallback();
    TestTitleDllRouting();
    TestPackageDrive(argv[0]);
    TestWindowTitleOverrideLookup();
    TestWindowTitleOverrideCreate();
    TestWindowTitleOverrideSetTextA();
    TestWindowTitleOverrideSetTextW();
    std::printf("[test_guest_loader] all checks passed\n");
    return 0;
}
