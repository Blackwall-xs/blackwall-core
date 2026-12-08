// N09: the crash symbolizer.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Two halves. The first resolves addresses in a module the host loader never
// touched, so a guest image's exports are what get named. The second takes a
// real exception this process raises, catches it, and symbolizes what the
// runtime hands the handler -- the same record a crash report would be built
// from.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include <windows.h>

#include "blackwall/loader/pe_mapper.h"
#include "blackwall/runtime/crash_symbolizer.h"
#include "sx_check.h"

using namespace blackwall;

namespace {

bool Contains(const std::string& text, const char* needle) {
    return text.find(needle) != std::string::npos;
}

volatile int* g_null_target = nullptr;

void TestExceptionNames() {
    SX_REQUIRE(std::strcmp(ExceptionCodeName(0xC0000005u), "ACCESS_VIOLATION") == 0);
    SX_REQUIRE(std::strcmp(ExceptionCodeName(0xC0000094u), "INT_DIVIDE_BY_ZERO") == 0);
    SX_REQUIRE(std::strcmp(ExceptionCodeName(0xC0000409u), "STACK_BUFFER_OVERRUN") == 0);
    SX_REQUIRE(ExceptionCodeName(0xE0001234u) == nullptr);

    const CrashSymbol unknown = SymbolizeCrash(0xE0001234u, 0x10, nullptr, 0);
    SX_REQUIRE(unknown.code_name == "0xE0001234");
    SX_REQUIRE(unknown.frames.size() == 1);  // the faulting address, unmapped
    SX_REQUIRE(unknown.frames[0].module.empty());
    SX_REQUIRE(Contains(unknown.Text(), "<unmapped>"));

    // An address in no module at all.
    const SymbolizedFrame none = SymbolizeAddress(0x10);
    SX_REQUIRE(none.module.empty() && none.module_base == 0 && none.symbol.empty());
}

void TestGuestModuleSymbolization() {
    const std::string path =
        std::string(BLACKWALL_BINARY_DIR) + "/packages/iat_probe/xtitleside.dll";
    DllRedirectionTable redirects;
    HleSymbolRegistry hle;
    MappedPeImage image;
    Status st = image.MapFile(path, redirects, hle);
    if (!st.ok()) {
        std::fprintf(stderr, "MapFile(xtitleside) failed: %s\n", st.message.c_str());
    }
    SX_REQUIRE(st.ok());

    const uint64_t export_address =
        reinterpret_cast<uint64_t>(image.GetExportAddress("XTitleSideValue"));
    SX_REQUIRE(export_address != 0);

    const SymbolizedFrame exact = SymbolizeAddress(export_address);
    SX_REQUIRE(exact.guest_module);
    SX_REQUIRE(exact.module == "xtitleside.dll");
    SX_REQUIRE(exact.module_base == image.MappedBase());
    SX_REQUIRE(exact.module_offset == export_address - image.MappedBase());
    SX_REQUIRE(exact.symbol == "XTitleSideValue");
    SX_REQUIRE(exact.symbol_address == export_address);
    SX_REQUIRE(exact.symbol_offset == 0);

    // An address inside the same export reports the distance from it.
    const SymbolizedFrame inside = SymbolizeAddress(export_address + 5);
    SX_REQUIRE(inside.symbol == "XTitleSideValue" && inside.symbol_offset == 5);

    // The faulting address and the stack are both reported, once each, and the
    // report says which module and which export each frame is in.
    const uint64_t stack[] = {export_address + 5, export_address + 5, 0};
    const CrashSymbol crash = SymbolizeCrash(0xC0000005u, export_address + 5, stack, 3);
    SX_REQUIRE(crash.code_name == "ACCESS_VIOLATION (0xC0000005)");
    SX_REQUIRE(crash.fault_address == export_address + 5);
    SX_REQUIRE(crash.frames.size() == 1);  // the repeated and the zero entry are dropped
    const std::string text = crash.Text();
    SX_REQUIRE(Contains(text, "ACCESS_VIOLATION (0xC0000005)"));
    SX_REQUIRE(Contains(text, "xtitleside.dll+0x"));
    SX_REQUIRE(Contains(text, "XTitleSideValue+0x5"));
    SX_REQUIRE(Contains(text, "(guest)"));

    image.Unmap();
    SX_REQUIRE(SymbolizeAddress(export_address).module.empty());
}

// No object with a destructor may live in the function that holds __try, or the
// compiler refuses the frame (C2712). So the exception is captured as plain data
// and symbolized by the call the handler makes.
struct CrashSummary {
    bool caught = false;
    uint32_t code = 0;
    uint64_t address = 0;
    size_t frames = 0;
    bool in_this_module = false;
    char text[1024] = {};
};

void SummarizeLiveException(const void* pointers, CrashSummary* out) {
    const CrashSymbol symbol = SymbolizeException(pointers);
    out->code = symbol.code;
    out->address = symbol.fault_address;
    out->frames = symbol.frames.size();
    for (const auto& frame : symbol.frames) {
        if (Contains(frame.module, "test_crash_symbolizer")) {
            out->in_this_module = true;
        }
    }
    const std::string text = symbol.Text();
    std::snprintf(out->text, sizeof(out->text), "%s", text.c_str());
}

// The filter is where the loader makes GetExceptionInformation available.
LONG CaptureFilter(const void* pointers, CrashSummary* out) {
    out->caught = true;
    SummarizeLiveException(pointers, out);
    return EXCEPTION_EXECUTE_HANDLER;
}

void RaiseNullWrite(CrashSummary* out) {
    __try {
        *g_null_target = 1;
    } __except (CaptureFilter(GetExceptionInformation(), out)) {
        // The summary was filled by the filter, which the loader guarantees runs
        // before this block. Nothing with a destructor is constructed here.
    }
}

void TestRealException() {
    CrashSummary summary;
    RaiseNullWrite(&summary);
    SX_REQUIRE(summary.caught);
    SX_REQUIRE(summary.code == 0xC0000005u);
    // The recorded address is the faulting instruction, so the first frame is a
    // module this process mapped: the test binary itself.
    SX_REQUIRE(summary.address != 0);
    SX_REQUIRE(summary.frames >= 1);
    SX_REQUIRE(summary.in_this_module);
    SX_REQUIRE(Contains(summary.text, "ACCESS_VIOLATION (0xC0000005)"));
    SX_REQUIRE(Contains(summary.text, "test_crash_symbolizer.exe+0x"));

    // A null record symbolizes nothing rather than faulting.
    const CrashSymbol empty = SymbolizeException(nullptr);
    SX_REQUIRE(empty.code == 0);
    SX_REQUIRE(empty.frames.empty());
}

}  // namespace

int main() {
    TestExceptionNames();
    TestGuestModuleSymbolization();
    TestRealException();
    std::printf("[test_crash_symbolizer] all checks passed\n");
    return 0;
}
