// SPDX-License-Identifier: GPL-3.0-or-later
//
// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.

// Issue #310: the zero-progress allocator-window diagnostic. A per-thread
// allocator window is a console placeholder-style reservation the shim serves
// through the in-reservation commit path and the placeholder replacement
// path. The three arms the issue pins:
//   1. a window released having served zero committed bytes while its owning
//      thread created device resources in between emits exactly one line;
//   2. a window that received committed bytes emits none;
//   3. a process with no active window emits none, whatever the thread does.
// A fourth arm pins the other half of the trigger: zero served with no device
// resource created in between is silent too.

#include <cstdint>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>

#if defined(_WIN32)
#include <windows.h>

// The xmem surface the window travels through, declared here rather than
// pulled from the runtime ABI header, whose guest structs are not warning
// clean at /W4. Signatures match that header; the hooks the d3d12_xs shim
// resolves by name and the loader calls on a whole-reservation release carry
// no public declaration at all.
extern "C" {
void* XMemVirtualAlloc(void* lpAddress, size_t dwSize, uint32_t flAllocationType,
                       uint64_t dwXMemFlags, uint32_t flProtect);
bool XMemVirtualFree(void* address, size_t size, uint32_t freeType);
int32_t XMemAllocatePhysicalPages(uint64_t dwXMemFlags, size_t* pNumberOfPages,
                                  size_t* pPageArray);
void* XMemMapPhysicalPages(void* lpAddress, size_t numberOfPages,
                           const size_t* pPageArray);
void BlackwallThreadDeviceResourceCreated(void);
void __stdcall BlackwallAllocatorWindowRelease(LPVOID address);
}

namespace {

// Console 64 KB page bits (both set, MEM_COMMIT clear), the shape a commit
// inside a recorded reservation takes and the shape the window reservation
// itself is asked by. Same constants test_xmem_console_reservation pins.
constexpr uint32_t kConsole64KPages = 0x20400000u;
constexpr size_t kWindowBytes = 0x40000;                     // 256 KiB
constexpr size_t kBigReserveBytes = (1ull << 30) + 0x40000;  // past the 1 GiB
                                                             // section-backed
                                                             // limit: plain
                                                             // reservation
constexpr const char* kMarker = "allocator-window zero-progress";

void* Offset(void* base, uintptr_t bytes) {
    return reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(base) + bytes);
}

// The shim's diagnostics go out through the CRT stderr FILE, so the capture
// reassociates that FILE with a temp file. The reopen holds the file locked
// against readers, so Text() releases it back to NUL before reading, and the
// next Restart() truncates it for the following arm.
class StderrCapture {
   public:
    StderrCapture() {
        char dir[MAX_PATH] = {};
        GetTempPathA(MAX_PATH, dir);
        GetTempFileNameA(dir, "xwin", 0, path_);
    }
    ~StderrCapture() { DeleteFileA(path_); }
    void Restart() {
        FILE* redirected = nullptr;
        freopen_s(&redirected, path_, "w", stderr);
    }
    std::string Text() {
        FILE* sink = nullptr;
        freopen_s(&sink, "NUL", "w", stderr);
        std::ifstream in(path_, std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    }

   private:
    char path_[MAX_PATH] = {};
};

size_t CountMarker(const std::string& text) {
    size_t count = 0;
    size_t pos = text.find(kMarker);
    while (pos != std::string::npos) {
        ++count;
        pos = text.find(kMarker, pos + 1);
    }
    return count;
}

// The fragments one diagnostic line has to name: the thread, the backend
// descriptor and the requested-vs-served counters.
std::string ExpectedLine(void* window, size_t bytes) {
    char fragment[128] = {};
    std::string line;
    ::snprintf(fragment, sizeof(fragment), "tid=%lu",
               static_cast<unsigned long>(GetCurrentThreadId()));
    line += fragment;
    ::snprintf(fragment, sizeof(fragment), " base=%p", window);
    line += fragment;
    ::snprintf(fragment, sizeof(fragment), " bytes=0x%zX", bytes);
    line += fragment;
    line += " requested=0 served=0";
    return line;
}

}  // namespace

int main() {
    std::string failures;
    auto check = [&failures](bool cond, const char* what) {
        if (!cond) {
            failures += std::string("FAILED: ") + what + "\n";
        }
    };

    StderrCapture capture;
    capture.Restart();

    // Arm 1: zero served, device resources created in between by the owning
    // thread: exactly one diagnostic line.
    void* window = XMemVirtualAlloc(nullptr, kWindowBytes, kConsole64KPages, 0, 0);
    check(window != nullptr, "window reservation taken");
    BlackwallThreadDeviceResourceCreated();
    BlackwallThreadDeviceResourceCreated();
    check(XMemVirtualFree(window, 0, MEM_RELEASE), "window released");
    {
        const std::string text = capture.Text();
        check(CountMarker(text) == 1, "arm 1 emits exactly one line");
        check(text.find(ExpectedLine(window, kWindowBytes)) != std::string::npos,
              "arm 1 line names thread, descriptor and counters");
    }

    capture.Restart();

    // Arm 2: the window received committed bytes through the placeholder
    // replacement path, so the release stays silent even though the owning
    // thread created a device resource in between.
    void* window2 = XMemVirtualAlloc(nullptr, kWindowBytes, kConsole64KPages, 0, 0);
    check(window2 != nullptr, "second window reservation taken");
    BlackwallThreadDeviceResourceCreated();
    size_t page_count = 4;
    size_t pages[4] = {};
    check(XMemAllocatePhysicalPages(0, &page_count, pages) != 0,
          "physical pages for the map");
    check(page_count == 4, "four physical pages handed out");
    void* view = XMemMapPhysicalPages(window2, 4, pages);
    check(view == window2, "map serves the window's pages");
    check(static_cast<unsigned char*>(view)[0x123] == 0, "served pages readable");
    static_cast<unsigned char*>(view)[0x123] = 0xAB;
    check(static_cast<unsigned char*>(view)[0x123] == 0xAB,
          "served pages writable");
    // The view goes back first: a release with an active section view is one
    // the host refuses, window or no window.
    check(XMemMapPhysicalPages(window2, 4, nullptr) == window2, "view unmapped");
    check(XMemVirtualFree(window2, 0, MEM_RELEASE), "second window released");
    check(CountMarker(capture.Text()) == 0, "arm 2 emits no line");

    capture.Restart();

    // Arm 2b: the same served-bytes silence through the in-reservation commit
    // path. A reservation above the section-backed limit is always a plain
    // host reservation, so the commit at the requested address succeeds on
    // every host, with or without VirtualAlloc2.
    void* big = XMemVirtualAlloc(nullptr, kBigReserveBytes,
                                 kConsole64KPages | MEM_RESERVE, 0, 0);
    check(big != nullptr, "plain-shape window reservation taken");
    BlackwallThreadDeviceResourceCreated();
    void* piece = XMemVirtualAlloc(Offset(big, 0x10000), 0x10000,
                                   kConsole64KPages, 0, PAGE_READWRITE);
    check(piece == Offset(big, 0x10000), "in-reservation commit served");
    static_cast<unsigned char*>(piece)[0x4567] = 0xCD;
    check(static_cast<unsigned char*>(piece)[0x4567] == 0xCD,
          "committed piece writable");
    check(XMemVirtualFree(big, 0, MEM_RELEASE), "plain-shape window released");
    check(CountMarker(capture.Text()) == 0, "arm 2b emits no line");

    capture.Restart();

    // Arm 3: no active window. The reporting hook, the loader's release hook
    // and a plain non-window allocation all stay silent.
    BlackwallThreadDeviceResourceCreated();
    BlackwallAllocatorWindowRelease(Offset(big, 0x10000));
    void* plain = XMemVirtualAlloc(nullptr, 0x10000, MEM_RESERVE | MEM_COMMIT, 0,
                                   PAGE_READWRITE);
    check(plain != nullptr, "plain non-window allocation taken");
    check(XMemVirtualFree(plain, 0, MEM_RELEASE), "plain allocation released");
    check(CountMarker(capture.Text()) == 0, "arm 3 emits no line");

    capture.Restart();

    // Arm 4: zero served with no device resource created in between is silent
    // as well, whatever the thread's counter read before the window opened.
    void* window3 = XMemVirtualAlloc(nullptr, kWindowBytes, kConsole64KPages, 0, 0);
    check(window3 != nullptr, "third window reservation taken");
    check(XMemVirtualFree(window3, 0, MEM_RELEASE), "third window released");
    check(CountMarker(capture.Text()) == 0, "arm 4 emits no line");

    if (!failures.empty()) {
        std::cout << "[test_xmem_allocator_window] " << failures;
        return 1;
    }
    std::cout << "[test_xmem_allocator_window] ok\n";
    return 0;
}

#else

int main() {
    std::cout << "[test_xmem_allocator_window] not-win32: nothing to pin\n";
    return 0;
}

#endif
