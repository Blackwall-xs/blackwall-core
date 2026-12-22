// N09: static TLS redirection and thread lifecycle dispatch.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Two halves. The first builds a PE image in memory and checks the redirect on
// it directly: the block moves out of the image, its bytes come along, and the
// directory is rewritten and restored. The second drives a real module with
// static TLS through the mapper, so a thread's block is seeded from runner
// memory and not from a section of the image.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>

#include "../src/loader/pe_headers.h"
#include "blackwall/loader/pe_mapper.h"
#include "blackwall/loader/pe_tls.h"
#include "blackwall/loader/thread_lifecycle.h"
#include "sx_check.h"

using namespace blackwall;

namespace {

// ---------------------------------------------------------------------------
// A PE32+ image in memory, laid out flat (RVA == offset from the base)
// ---------------------------------------------------------------------------
constexpr uint32_t kImageSize = 0x4000;
constexpr uint32_t kTlsRva = 0x200;
constexpr uint32_t kTemplateRva = 0x300;
constexpr uint32_t kTemplateBytes = 16;
constexpr uint32_t kZeroFill = 0x28;
constexpr uint64_t kSentinel[] = {0x1122334455667788ull, 0x99AABBCCDDEEFF00ull};

struct FakeImage {
    alignas(16) uint8_t bytes[kImageSize];
};

void BuildFakeImage(FakeImage* image) {
    std::memset(image, 0, sizeof(*image));
    uint8_t* base = image->bytes;

    pe::DosHeader dos{};
    dos.e_magic = pe::kDosSignature;
    dos.e_lfanew = 0x40;
    std::memcpy(base, &dos, sizeof(dos));

    const uint32_t nt = static_cast<uint32_t>(dos.e_lfanew);
    const uint32_t signature = pe::kNtSignature;
    std::memcpy(base + nt, &signature, sizeof(signature));

    pe::FileHeader file{};
    file.machine = 0x8664;  // IMAGE_FILE_MACHINE_AMD64
    file.number_of_sections = 1;
    file.size_of_optional_header = sizeof(pe::OptionalHeader64);
    file.characteristics = 0x2022;  // executable image, large address aware, DLL
    std::memcpy(base + nt + 4, &file, sizeof(file));

    pe::OptionalHeader64 optional{};
    optional.magic = pe::kPe32PlusMagic;
    optional.image_base = reinterpret_cast<uint64_t>(base);
    optional.section_alignment = 0x1000;
    optional.file_alignment = 0x200;
    optional.size_of_image = kImageSize;
    optional.size_of_headers = 0x400;
    optional.number_of_rva_and_sizes = 16;
    optional.data_directory[pe::kTlsDirectoryIndex].virtual_address = kTlsRva;
    optional.data_directory[pe::kTlsDirectoryIndex].size = sizeof(pe::TlsDirectory64);
    std::memcpy(base + nt + 4 + sizeof(file), &optional, sizeof(optional));

    std::memcpy(base + kTemplateRva, kSentinel, sizeof(kSentinel));
    pe::TlsDirectory64 tls{};
    tls.start_address_of_raw_data = reinterpret_cast<uint64_t>(base) + kTemplateRva;
    tls.end_address_of_raw_data = tls.start_address_of_raw_data + kTemplateBytes;
    tls.address_of_index = 0;
    tls.address_of_call_backs = 0;
    tls.size_of_zero_fill = kZeroFill;
    std::memcpy(base + kTlsRva, &tls, sizeof(tls));
}

const pe::TlsDirectory64* DirectoryOf(const FakeImage& image) {
    return reinterpret_cast<const pe::TlsDirectory64*>(image.bytes + kTlsRva);
}

void TestStaticTlsRedirectUnit() {
    FakeImage image;
    BuildFakeImage(&image);
    const uint8_t* base = image.bytes;

    SX_REQUIRE(FindImageTlsDirectory(base, kImageSize) == base + kTlsRva);
    // A directory outside the image is not one this loader will follow.
    SX_REQUIRE(FindImageTlsDirectory(base, kTlsRva) == nullptr);
    SX_REQUIRE(FindImageTlsDirectory(nullptr, kImageSize) == nullptr);

    const pe::TlsDirectory64 original = *DirectoryOf(image);
    PeTlsStaticBlock block;
    Status st = RedirectStaticTls(image.bytes, kImageSize, DirectoryOf(image), &block);
    if (!st.ok()) {
        std::fprintf(stderr, "RedirectStaticTls failed: %s\n", st.message.c_str());
    }
    SX_REQUIRE(st.ok());
    SX_REQUIRE(block.redirected);
    SX_REQUIRE(block.raw_size == kTemplateBytes);
    SX_REQUIRE(block.block_size >= kTemplateBytes + kZeroFill);
    SX_REQUIRE(block.block_size % 16 == 0);
    SX_REQUIRE(block.source_start == original.start_address_of_raw_data);

    const pe::TlsDirectory64* redirected = DirectoryOf(image);
    // The directory now names runner memory, not the image.
    SX_REQUIRE(redirected->start_address_of_raw_data == block.address);
    SX_REQUIRE(redirected->end_address_of_raw_data == block.address + kTemplateBytes);
    SX_REQUIRE(redirected->start_address_of_raw_data < reinterpret_cast<uint64_t>(base) ||
               redirected->start_address_of_raw_data >=
                   reinterpret_cast<uint64_t>(base) + kImageSize);
    // The data came along and the tail is zeroed, so a thread seeded from this
    // block sees the image's template followed by zeros.
    const auto* copy = reinterpret_cast<const uint8_t*>(block.address);
    SX_REQUIRE(std::memcmp(copy, kSentinel, sizeof(kSentinel)) == 0);
    for (uint32_t i = kTemplateBytes; i < block.block_size; ++i) {
        SX_REQUIRE(copy[i] == 0);
    }

    RestoreStaticTls(&block);
    SX_REQUIRE(!block.redirected);
    SX_REQUIRE(DirectoryOf(image)->start_address_of_raw_data == original.start_address_of_raw_data);
    SX_REQUIRE(DirectoryOf(image)->end_address_of_raw_data == original.end_address_of_raw_data);
    RestoreStaticTls(&block);  // a second restore is a no-op, not a second free

    // Refusals: every one of them leaves the directory alone.
    PeTlsStaticBlock refused;
    SX_REQUIRE(!RedirectStaticTls(nullptr, kImageSize, DirectoryOf(image), &refused).ok());
    SX_REQUIRE(!RedirectStaticTls(image.bytes, kImageSize, nullptr, &refused).ok());
    SX_REQUIRE(!RedirectStaticTls(image.bytes, kImageSize, DirectoryOf(image), nullptr).ok());
    // A directory pointer outside the image.
    SX_REQUIRE(!RedirectStaticTls(image.bytes, kImageSize, image.bytes + kImageSize, &refused).ok());

    // A block that runs past the image, and a block that ends before it starts.
    pe::TlsDirectory64* writable = const_cast<pe::TlsDirectory64*>(DirectoryOf(image));
    writable->end_address_of_raw_data = writable->start_address_of_raw_data + kImageSize;
    SX_REQUIRE(!RedirectStaticTls(image.bytes, kImageSize, DirectoryOf(image), &refused).ok());
    writable->end_address_of_raw_data = writable->start_address_of_raw_data - 1;
    SX_REQUIRE(!RedirectStaticTls(image.bytes, kImageSize, DirectoryOf(image), &refused).ok());

    // A zero fill larger than the loader accepts.
    *writable = original;
    writable->size_of_zero_fill = kPeTlsMaxBlockBytes + 1;
    SX_REQUIRE(!RedirectStaticTls(image.bytes, kImageSize, DirectoryOf(image), &refused).ok());
    SX_REQUIRE(!refused.redirected);
    SX_REQUIRE(DirectoryOf(image)->start_address_of_raw_data == original.start_address_of_raw_data);
}

// ---------------------------------------------------------------------------
// Thread lifecycle dispatch
// ---------------------------------------------------------------------------
std::atomic<int> g_calls[3][2];  // [callback][attach=0, detach=1]
std::atomic<void*> g_last_module[3];
std::atomic<uint32_t> g_last_reason[3];

void RecordedCallback(int index, void* module, uint32_t reason) {
    g_calls[index][reason == 2 ? 0 : 1].fetch_add(1);
    g_last_module[index].store(module);
    g_last_reason[index].store(reason);
}

void CallbackA(void* module, uint32_t reason, void*) { RecordedCallback(0, module, reason); }
void CallbackB(void* module, uint32_t reason, void*) { RecordedCallback(1, module, reason); }
void CallbackC(void* module, uint32_t reason, void*) { RecordedCallback(2, module, reason); }

void ResetRecording() {
    for (auto& per_callback : g_calls) {
        per_callback[0].store(0);
        per_callback[1].store(0);
    }
    for (auto& module : g_last_module) {
        module.store(nullptr);
    }
}

void TestThreadLifecycleDispatch() {
    ThreadLifecycleDispatch& dispatch = ThreadLifecycleDispatch::Instance();
    ResetRecording();

    static const ThreadLifecycleCallback kCallbacksA[] = {&CallbackA, &CallbackB, nullptr};
    static const ThreadLifecycleCallback kCallbacksC[] = {&CallbackC, nullptr};
    uint8_t image_a[0x100] = {};
    uint8_t image_c[0x100] = {};

    SX_REQUIRE(dispatch.RegisterModule(image_a, kCallbacksA, "a.dll").ok());
    SX_REQUIRE(dispatch.RegisterModule(image_c, kCallbacksC, "c.dll").ok());
    SX_REQUIRE(dispatch.Contains(image_a) && dispatch.Contains(image_c));
    SX_REQUIRE(dispatch.ModuleCount() == 2);
    // Nothing is delivered until a module is enabled.
    ThreadLifecycleDispatchResult result = dispatch.Dispatch(ThreadLifecycleEvent::Attach);
    SX_REQUIRE(result.callbacks_invoked == 0 && g_calls[0][0].load() == 0);

    dispatch.EnableModule(image_a, true);
    result = dispatch.Dispatch(ThreadLifecycleEvent::Attach);
    SX_REQUIRE(result.modules == 2);
    SX_REQUIRE(result.callbacks_invoked == 2);
    SX_REQUIRE(g_calls[0][0].load() == 1 && g_calls[1][0].load() == 1);
    SX_REQUIRE(g_calls[2][0].load() == 0);  // module c was not enabled
    SX_REQUIRE(g_last_module[0].load() == image_a);
    SX_REQUIRE(g_last_reason[0].load() == ThreadLifecycleReasonCode(ThreadLifecycleEvent::Attach));

    // The event is delivered to exactly the modules that are enabled.
    result = dispatch.Dispatch(ThreadLifecycleEvent::Detach);
    SX_REQUIRE(result.callbacks_invoked == 2);
    SX_REQUIRE(g_calls[0][1].load() == 1 && g_calls[1][1].load() == 1);
    SX_REQUIRE(g_calls[2][1].load() == 0);  // module c is still disabled

    dispatch.EnableModule(image_c, true);
    result = dispatch.Dispatch(ThreadLifecycleEvent::Detach);
    SX_REQUIRE(result.callbacks_invoked == 3);
    SX_REQUIRE(g_calls[0][1].load() == 2 && g_calls[1][1].load() == 2 && g_calls[2][1].load() == 1);
    SX_REQUIRE(g_last_reason[2].load() == ThreadLifecycleReasonCode(ThreadLifecycleEvent::Detach));
    SX_REQUIRE(g_last_module[2].load() == image_c);

    // An unsubscribed image is never called again.
    dispatch.UnregisterModule(image_a);
    SX_REQUIRE(!dispatch.Contains(image_a) && dispatch.ModuleCount() == 1);
    result = dispatch.Dispatch(ThreadLifecycleEvent::Attach);
    SX_REQUIRE(result.modules == 1 && result.callbacks_invoked == 1);
    SX_REQUIRE(g_calls[0][0].load() == 1 && g_calls[2][0].load() == 1);

    // Registering the same base twice replaces the entry, and a replaced entry
    // starts disabled again: the image has to be enabled once it is executable.
    SX_REQUIRE(dispatch.RegisterModule(image_c, kCallbacksC, "c.dll").ok());
    SX_REQUIRE(dispatch.ModuleCount() == 1);
    dispatch.EnableModule(image_c, true);

    // Real threads: every one of them delivers its own attach and detach, both
    // through the runner's TLS callback and through the explicit calls below.
    dispatch.ResetStats();
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i) {
        threads.emplace_back([] {
            ThreadLifecycleDispatch::Instance().Dispatch(ThreadLifecycleEvent::Attach);
            ThreadLifecycleDispatch::Instance().Dispatch(ThreadLifecycleEvent::Detach);
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    SX_REQUIRE(dispatch.AttachDispatchCount() == 8);
    SX_REQUIRE(dispatch.DetachDispatchCount() == 8);
    // One enabled module with one callback, attached and detached twice per thread.
    SX_REQUIRE(dispatch.CallbackCount() == 16);
    // One attach and one detach before the threads, then two of each per thread.
    SX_REQUIRE(g_calls[2][0].load() == 9 && g_calls[2][1].load() == 9);

    dispatch.UnregisterModule(image_c);
    SX_REQUIRE(dispatch.ModuleCount() == 0);
}

// ---------------------------------------------------------------------------
// The same redirect on a module the mapper maps, and the default that leaves it
// alone
// ---------------------------------------------------------------------------
constexpr uint64_t kProbeEpoch = 0x5A17C0DEull;

uint64_t CallEpoch(const MappedPeImage& image) {
    auto* fn = reinterpret_cast<uint64_t(__cdecl*)()>(image.GetExportAddress("TlsProbeEpoch"));
    SX_REQUIRE(fn != nullptr);
    return fn();
}

void SetEpoch(const MappedPeImage& image, uint64_t value) {
    auto* fn = reinterpret_cast<void(__cdecl*)(uint64_t)>(image.GetExportAddress("TlsProbeSetEpoch"));
    SX_REQUIRE(fn != nullptr);
    fn(value);
}

bool BlockHoldsSentinel(uint64_t address, uint32_t bytes) {
    const auto* p = reinterpret_cast<const uint8_t*>(address);
    for (uint32_t i = 0; i + sizeof(kProbeEpoch) <= bytes; ++i) {
        uint64_t value = 0;
        std::memcpy(&value, p + i, sizeof(value));
        if (value == kProbeEpoch) {
            return true;
        }
    }
    return false;
}

void TestMappedStaticTlsRedirect() {
    const std::string path = std::string(BLACKWALL_BINARY_DIR) + "/packages/iat_probe/tls_probe.dll";
    DllRedirectionTable redirects;
    HleSymbolRegistry hle;

    {
        MappedPeImage image;
        PeMapOptions options;
        options.redirect_static_tls = true;
        Status st = image.MapFile(path, redirects, hle, options);
        if (!st.ok()) {
            std::fprintf(stderr, "MapFile(tls_probe) failed: %s\n", st.message.c_str());
        }
        SX_REQUIRE(st.ok());

        const uint8_t* base = reinterpret_cast<const uint8_t*>(image.MappedBase());
        const auto* directory = static_cast<const pe::TlsDirectory64*>(
            FindImageTlsDirectory(base, image.SizeOfImage()));
        SX_REQUIRE(directory != nullptr);
        const uint64_t block = directory->start_address_of_raw_data;
        SX_REQUIRE(block < reinterpret_cast<uint64_t>(base) ||
                   block >= reinterpret_cast<uint64_t>(base) + image.SizeOfImage());
        SX_REQUIRE(directory->end_address_of_raw_data > block);
        SX_REQUIRE(BlockHoldsSentinel(block, static_cast<uint32_t>(
                                                directory->end_address_of_raw_data - block)));

        // This thread's block was seeded from the runner copy.
        SX_REQUIRE(CallEpoch(image) == kProbeEpoch);
        // A thread that starts later gets its own block, also seeded from it.
        uint64_t seen = 0;
        std::thread worker([&] { seen = CallEpoch(image); });
        worker.join();
        SX_REQUIRE(seen == kProbeEpoch);

        // Per-thread storage: a write here is not visible there.
        SetEpoch(image, 0xBEEFull);
        SX_REQUIRE(CallEpoch(image) == 0xBEEFull);
        std::thread other([&] { seen = CallEpoch(image); });
        other.join();
        SX_REQUIRE(seen == kProbeEpoch);
        image.Unmap();
    }

    // The default leaves the image alone: with the switch off the directory still
    // names the block inside the image.
    MappedPeImage image;
    Status st = image.MapFile(path, redirects, hle);
    SX_REQUIRE(st.ok());
    const uint8_t* base = reinterpret_cast<const uint8_t*>(image.MappedBase());
    const auto* directory =
        static_cast<const pe::TlsDirectory64*>(FindImageTlsDirectory(base, image.SizeOfImage()));
    SX_REQUIRE(directory != nullptr);
    SX_REQUIRE(directory->start_address_of_raw_data >= reinterpret_cast<uint64_t>(base));
    SX_REQUIRE(directory->start_address_of_raw_data <
               reinterpret_cast<uint64_t>(base) + image.SizeOfImage());
    SX_REQUIRE(CallEpoch(image) == kProbeEpoch);
    image.Unmap();
}

}  // namespace

int main() {
    TestStaticTlsRedirectUnit();
    TestThreadLifecycleDispatch();
    TestMappedStaticTlsRedirect();
    std::printf("[test_loader_tls_lifecycle] all checks passed\n");
    return 0;
}
