// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #422: the diagnose report's aggregation and formatting.
//
// The test feeds the exact text blocks the runner and its shims write - the
// stub line, the refusal lines, the sync trace, the thread samples, the
// first-chance fault, the crash report and the start-up trace - and holds the
// ranked report against them. Nothing is booted, no device is opened and no
// guest image is read: the aggregation is a pure function of the log.

#include "blackwall/runtime/diagnose_report.h"

#include "blackwall/runtime/diag_mcp.h"
#include "blackwall/runtime/frame_stall_watchdog.h"
#include "sx_check.h"

#include <cstdlib>
#include <string>
#include <vector>

namespace {

using blackwall::diagnose::ArtifactSummary;
using blackwall::diagnose::BootOutcome;
using blackwall::diagnose::BuildDiagnoseReport;
using blackwall::diagnose::DiagnoseOptions;
using blackwall::diagnose::DiagnoseReport;
using blackwall::diagnose::FormatDiagnoseJson;
using blackwall::diagnose::FormatDiagnoseMarkdown;
using blackwall::diagnose::RefusalClass;
using blackwall::diagnose::SyncObject;
using blackwall::diagnose::StubHit;
using blackwall::diag::Json;

const char* const kRecordedLog =
    "[Blackwall][d3d12_xs] DXIL pass-through policy: BLACKWALL_DXIL_PASSTHROUGH=(unset) vendor=amd -> refuse\n"
    "[Blackwall][d3d12_xs] pipeline-cache records: seen=256 created=200 refused=4 struct_blocks=1 "
    "dxil_refused=2 dxil_call_failed=0 dxil_policy_refused=0 dxil_unvalidated=0 sig_underbound=1 "
    "sig_coverage=0\n"
    "[Blackwall][sync] CreateSemaphoreExW initial=0 max=1 name=0000000000000000 -> 00000000000000A0 "
    "caller=guest+0x1000\n"
    "[Blackwall][sync] CreateSemaphoreExW initial=0 max=1 name=0000000000000000 -> 00000000000000A1 "
    "caller=guest+0x1000\n"
    "[Blackwall][sync] CreateEventW manual=1 initial=0 name=0000000000000000 -> 00000000000000B0 "
    "caller=guest+0x1100\n"
    "[Blackwall][sync] ReleaseSemaphore handle=00000000000000A1 count=1 -> 1 caller=guest+0x2000\n"
    "[Blackwall][sync] CreateSemaphoreW initial=1 max=1 name=0000000000000000 -> 00000000000000C0 "
    "caller=guest+0x3000\n"
    "[Blackwall][STUB] xgameruntime.dll!XMemAllocatePhysicalPages (hit #1) -> returning 0x0\n"
    "[Blackwall][STUB] xgameruntime.dll!XMemAllocatePhysicalPages (hit #7) -> returning 0x0\n"
    "[Blackwall][STUB] d3d12_xs.dll!D3D12XboxPrivateState (hit #2) -> returning 0x0\n"
    "[Blackwall][d3d12_xs] PSO desc refused [tag-1] (hr=0x80070057):\n"
    "[Blackwall][d3d12_xs] pipeline-cache record create@0x1234 refused: input layout is empty "
    "(hr=0x80070057)\n"
    "[Blackwall][d3d12_xs] pipeline-cache record create@0x1235 refused: input layout is empty "
    "(hr=0x80070057)\n"
    "[Blackwall][d3d12_xs] pipeline-cache rec#7 @0x1234 block 3 (128 bytes) was refused: unsupported "
    "opcode 0xDEAD\n"
    "[Blackwall][d3d12_xs] pipeline-cache rec#8 @0x1235 block 3 (128 bytes) was refused: unsupported "
    "opcode 0xBEEF\n"
    "[Blackwall][d3d12_xs] pipeline-cache block 2 module failed DXIL validation: Invalid predicate in "
    "FCmp instruction!\n"
    "[Blackwall][d3d12_xs] pipeline-cache block 2 module failed DXIL validation: Invalid predicate in "
    "FCmp instruction!\n"
    "[Blackwall][tsample] t=1000 ms pause=0 repub=0 scan=1 pub=1 stop=0 handler=0 worker_flag=0 "
    "worker_gate=0\n"
    "[Blackwall][tsample] thread 100 rip=g+0x401234 rcx=a0 rdx=1 created=1\n"
    "    f1=g+0x401200\n"
    "    f2=g+0x402200\n"
    "[Blackwall][tsample] thread 101 rip=g+0x401234 rcx=a0 rdx=1 created=1\n"
    "    f1=g+0x401200\n"
    "    f2=g+0x402200\n"
    "[Blackwall][tsample] thread 102 rip=g+0x403300 rcx=b0 rdx=1 created=1\n"
    "    f1=g+0x404400\n"
    "[Blackwall][av-trace] first-chance 0xC0000005 at 0x140020040 params=2 p0=0x1 p1=0x0 "
    "rip=0x140020040\n"
    "[Blackwall][av-trace]   [00] blackwall.exe+0x1000\n"
    "[Blackwall][av-trace]   [01] ntdll.dll+0x2000\n"
    "[Blackwall][av-trace] stack[03] 0x140001100 rva=0x1100\n"
    "[Blackwall][av-trace] stack[04] 0x140002200 rva=0x2200\n"
    "[Blackwall][av-trace] veh: last shim results\n"
    "shim[7] thread 200 api=CreateGraphicsPipelineState detail=desc refused result=0x80070057\n"
    "shim[8] thread 200 api=stub detail=xgameruntime.dll!XMemAllocatePhysicalPages result=0x0\n"
    "[Blackwall][crash] in-process guest entry\n"
    "  ACCESS_VIOLATION (0xC0000005) at 0x0000000140020040\n"
    "  #0 0x0000000140020040 guest.dll+0x20040 entry+0x4 (guest)\n"
    "  #1 0x0000000140001100 guest.dll+0x1100 (guest)\n"
    "  #2 0x00007ff6a1b41002 blackwall.exe+0x1002\n"
    "  #3 0x00007ff6a1b42000 blackwall.exe+0x2000\n"
    "[Blackwall][boot-trace] in-process start-up, times are ms after the trace was armed\n"
    "  files opened:           12  last +3.1 ms  package\\data.bin [opened]\n"
    "  shim opens:              0  (none recorded)\n"
    "  delay-loads:             0  (none recorded)\n"
    "  imports resolved:       300  last +5.2 ms  d3d12_xs.dll!D3D12XboxCreateDevice [stub]\n"
    "  routed calls:         5000  last              xgameruntime.dll!XMemAllocatePhysicalPages\n";

const RefusalClass* FindClass(const DiagnoseReport& report, const char* category,
                              const char* reason) {
    for (const RefusalClass& refusal : report.refusals) {
        if (refusal.category == category && refusal.reason == reason) return &refusal;
    }
    return nullptr;
}

void TestRecordedLog() {
    DiagnoseOptions options;
    options.package = "bundle";
    BootOutcome outcome;
    outcome.ran = true;
    outcome.exit_code = static_cast<int>(0xC0000005u);
    outcome.wall_ms = 48400;
    outcome.log_path = "boot.log";
    ArtifactSummary artifacts;
    artifacts.dxil_modules = 3;
    artifacts.pso_states = 4;
    artifacts.minidumps = 1;

    const DiagnoseReport report =
        BuildDiagnoseReport(kRecordedLog, options, outcome, artifacts);

    // The stub table keeps the highest hit count per import, not every line.
    SX_REQUIRE(report.stubs.size() == 2);
    SX_REQUIRE(report.stubs[0].symbol == "xgameruntime.dll!XMemAllocatePhysicalPages");
    SX_REQUIRE(report.stubs[0].hits == 7);
    SX_REQUIRE(report.stubs[1].hits == 2);

    // Two identical cache-record refusals are one class; the two opcode
    // refusals differ only by the opcode number, which folds out.
    const RefusalClass* record = FindClass(report, "cache-record", "input layout is empty");
    SX_REQUIRE(record != nullptr);
    SX_REQUIRE(record->count == 2);
    const RefusalClass* block = FindClass(report, "cache-block", "unsupported opcode 0x<num>");
    SX_REQUIRE(block != nullptr);
    SX_REQUIRE(block->count == 2);
    const RefusalClass* dxil = FindClass(report, "dxil", "Invalid predicate in FCmp instruction!");
    SX_REQUIRE(dxil != nullptr);
    SX_REQUIRE(dxil->count == 2);
    SX_REQUIRE(FindClass(report, "pso-desc", "hr 0x80070057") != nullptr);
    SX_REQUIRE(report.refusals.size() == 4);
    SX_REQUIRE(report.refusals.front().count == 2);
    SX_REQUIRE(report.pso_cache_summary.find("dxil_refused=2") != std::string::npos);
    // Issue #616: no stall line in this log, so the counter stays at zero.
    SX_REQUIRE(report.stalled_compiles == 0u);

    // The barrier semaphore and the event were never signalled; the released
    // semaphore and the one that started with a count are not defects.
    SX_REQUIRE(report.unreleased.size() == 2);
    SX_REQUIRE(report.unreleased[0].handle == "0xa0");
    SX_REQUIRE(report.unreleased[0].waiters == 2);
    SX_REQUIRE(report.unreleased[1].handle == "0xb0");
    SX_REQUIRE(report.unreleased[1].waiters == 1);

    // Two threads share the sampled barrier chain; the third is alone.
    SX_REQUIRE(report.wait_groups.size() == 2);
    SX_REQUIRE(report.wait_groups[0].threads == 2);
    SX_REQUIRE(report.wait_groups[0].wait_handle == "0xa0");
    SX_REQUIRE(report.wait_groups[0].chain.find("g+0x401234") != std::string::npos);

    // The terminating fault, its two stacks, the last shim result and the
    // start-up trace's last import and routed call.
    SX_REQUIRE(report.fault.present);
    SX_REQUIRE(report.fault.code == 0xC0000005u);
    SX_REQUIRE(report.fault.address == "0x140020040");
    SX_REQUIRE(report.fault.guest_rva == "0x20040");
    SX_REQUIRE(report.fault.guest_stack.size() == 4);
    // The av-trace `[NN]` host frames come first, then the crash report's `#N`.
    SX_REQUIRE(report.fault.host_stack.size() == 4);
    SX_REQUIRE(report.fault.host_stack[0] == "[00] blackwall.exe+0x1000");
    SX_REQUIRE(report.fault.host_stack[1] == "[01] ntdll.dll+0x2000");
    SX_REQUIRE(report.fault.host_stack[2] == "#2 0x00007ff6a1b41002 blackwall.exe+0x1002");
    SX_REQUIRE(report.fault.last_shim.find("shim[8]") == 0);
    SX_REQUIRE(report.fault.last_import == "d3d12_xs.dll!D3D12XboxCreateDevice");
    SX_REQUIRE(report.fault.last_import_route == "stub");
    SX_REQUIRE(report.fault.last_call == "xgameruntime.dll!XMemAllocatePhysicalPages");
    SX_REQUIRE(report.fault.boot_trace.find("routed calls:") != std::string::npos);

    // The ranking puts the fault first, then the refusal classes, then the
    // wait and sync evidence, and the stub noise last.
    SX_REQUIRE(!report.findings.empty());
    SX_REQUIRE(report.findings.front().kind == "fault");
    SX_REQUIRE(report.findings.front().score >= 1000);
    bool saw_refusal = false;
    bool saw_wait = false;
    bool saw_stub = false;
    for (const auto& finding : report.findings) {
        if (finding.kind == "refusal") saw_refusal = true;
        if (finding.kind == "wait-chain") saw_wait = true;
        if (finding.kind == "stub") saw_stub = true;
    }
    SX_REQUIRE(saw_refusal);
    SX_REQUIRE(saw_wait);
    SX_REQUIRE(saw_stub);

    // JSON: one parseable document, and the ranks are the report's own.
    const std::string json = FormatDiagnoseJson(report);
    Json document;
    std::string error;
    SX_REQUIRE(Json::Parse(json, &document, &error));
    const Json* schema = document.Find("schema");
    SX_REQUIRE(schema != nullptr && schema->text == "blackwall.diagnose/1");
    const Json* findings = document.Find("ranked_findings");
    SX_REQUIRE(findings != nullptr && findings->type == Json::Type::kArray);
    SX_REQUIRE(!findings->array.empty());
    const Json* first_kind = findings->array.front().Find("kind");
    SX_REQUIRE(first_kind != nullptr && first_kind->text == "fault");
    const Json* fault = document.Find("fault");
    SX_REQUIRE(fault != nullptr);
    const Json* guest_rva = fault->Find("guest_rva");
    SX_REQUIRE(guest_rva != nullptr && guest_rva->text == "0x20040");
    const Json* unreleased = document.Find("unreleased_sync");
    SX_REQUIRE(unreleased != nullptr && unreleased->array.size() == 2);
    const Json* chains = document.Find("wait_chains");
    SX_REQUIRE(chains != nullptr && !chains->array.empty());

    // Markdown: derived from the same value, so the same ranks and counts.
    const std::string markdown = FormatDiagnoseMarkdown(report);
    SX_REQUIRE(markdown.find("# Blackwall diagnose report") == 0);
    SX_REQUIRE(markdown.find("## Ranked findings") != std::string::npos);
    SX_REQUIRE(markdown.find("## Terminating fault") != std::string::npos);
    SX_REQUIRE(markdown.find("0x20040") != std::string::npos);
    SX_REQUIRE(markdown.find("[00] blackwall.exe+0x1000") != std::string::npos);
    SX_REQUIRE(markdown.find("## Refusal classes") != std::string::npos);
    SX_REQUIRE(markdown.find("## Unreleased sync objects") != std::string::npos);
    SX_REQUIRE(markdown.find("## Stubbed imports") != std::string::npos);
}

// Issue #616: every `[Blackwall][pipeline] compile_stalled` line the shim wrote
// is one host pipeline compile the stall bound refused. The count is carried in
// the report, the JSON and the Markdown, and no other line adds to it.
void TestStalledCompileLines() {
    const char* const log =
        "[Blackwall][pipeline] compile_stalled state=00000000006160a5 wait_ms=250 slot=3 role=caller\n"
        "[Blackwall][pipeline] compile_stalled state=00000000006160b6 wait_ms=250 slot=3 role=worker\n"
        "[Blackwall][pipeline] compile_stalled state=00000000006160c7 wait_ms=250 slot=3 role=caller\n"
        "[Blackwall][d3d12_xs] pipeline-cache records: seen=8 created=6 refused=0 struct_blocks=0 "
        "dxil_refused=0 dxil_call_failed=0 dxil_policy_refused=0 dxil_unvalidated=0 "
        "sig_underbound=0 sig_coverage=8\n";
    DiagnoseOptions options;
    options.package = "bundle";
    BootOutcome outcome;
    outcome.ran = true;
    outcome.exit_code = 0;
    outcome.wall_ms = 1500;
    ArtifactSummary artifacts;

    const DiagnoseReport report = BuildDiagnoseReport(log, options, outcome, artifacts);
    SX_REQUIRE(report.stalled_compiles == 3u);
    SX_REQUIRE(report.refusals.empty());

    const std::string json = FormatDiagnoseJson(report);
    Json document;
    std::string error;
    SX_REQUIRE(Json::Parse(json, &document, &error));
    const Json* stalled = document.Find("stalled_compiles");
    SX_REQUIRE(stalled != nullptr && stalled->type == Json::Type::kNumber);
    SX_REQUIRE(stalled->number == 3.0);

    const std::string markdown = FormatDiagnoseMarkdown(report);
    SX_REQUIRE(markdown.find("Stalled host compiles") != std::string::npos);
    SX_REQUIRE(markdown.find("refused them): 3") != std::string::npos);
}

void TestEmptyAndTimedOutLogs() {
    DiagnoseOptions options;
    options.package = "bundle";
    BootOutcome outcome;
    outcome.ran = true;
    outcome.timed_out = true;
    outcome.wall_ms = 120000;
    const DiagnoseReport report = BuildDiagnoseReport("", options, outcome, ArtifactSummary{});
    SX_REQUIRE(!report.fault.present);
    SX_REQUIRE(report.refusals.empty());
    SX_REQUIRE(report.stubs.empty());
    SX_REQUIRE(report.verdict.find("terminated after 120000 ms") != std::string::npos);
    SX_REQUIRE(report.verdict.find("without a terminating fault") != std::string::npos);
    SX_REQUIRE(report.findings.empty());

    // A log that ends without a fatality still reports the classes it saw and
    // says plainly that no terminating fault was recorded.
    const std::string clean =
        "[Blackwall][d3d12_xs] pipeline-cache record create@1 refused: stage is absent "
        "(hr=0x80070057)\n";
    const DiagnoseReport clean_report =
        BuildDiagnoseReport(clean, options, outcome, ArtifactSummary{});
    SX_REQUIRE(!clean_report.fault.present);
    SX_REQUIRE(clean_report.refusals.size() == 1);
    SX_REQUIRE(clean_report.findings.size() == 1);
    SX_REQUIRE(clean_report.findings.front().kind == "refusal");
}

// A fail-fast that never reaches the unhandled filter leaves its host stack only
// in the av-trace `[NN]` lines; the report must carry them, not say none was
// recorded.
void TestFaultHostStackFromAvTrace() {
    DiagnoseOptions options;
    options.package = "bundle";
    BootOutcome outcome;
    outcome.ran = true;
    outcome.exit_code = static_cast<int>(0xC0000005u);
    outcome.wall_ms = 1500;
    const std::string log =
        "[Blackwall][av-trace] first-chance 0xC0000005 at 0x140020040 params=2 p0=0x1 p1=0x0 "
        "rip=0x140020040\n"
        "[Blackwall][av-trace]   [00] blackwall.exe+0x1000\n"
        "[Blackwall][av-trace]   [01] ntdll.dll+0x3000\n"
        "[Blackwall][av-trace] stack[02] 0x140001100 rva=0x1100\n"
        "[Blackwall][av-trace] veh: last shim results\n";
    const DiagnoseReport report =
        BuildDiagnoseReport(log, options, outcome, ArtifactSummary{});
    SX_REQUIRE(report.fault.present);
    SX_REQUIRE(report.fault.host_stack.size() == 2);
    SX_REQUIRE(report.fault.host_stack[0] == "[00] blackwall.exe+0x1000");
    SX_REQUIRE(report.fault.host_stack[1] == "[01] ntdll.dll+0x3000");
    SX_REQUIRE(report.fault.guest_stack.size() == 1);
    const std::string json = FormatDiagnoseJson(report);
    SX_REQUIRE(json.find("blackwall.exe+0x1000") != std::string::npos);
    const std::string markdown = FormatDiagnoseMarkdown(report);
    SX_REQUIRE(markdown.find("**Host stack**\n\nNone recorded.") == std::string::npos);
    SX_REQUIRE(markdown.find("[00] blackwall.exe+0x1000") != std::string::npos);
}

// The validator-call producer writes `(0x%08x)` and the formatter adds the
// prefix; the class must carry one 0x, never `0x0x`.
void TestValidatorCallReasonHexPrefix() {
    DiagnoseOptions options;
    options.package = "bundle";
    BootOutcome outcome;
    outcome.ran = true;
    const std::string log =
        "[Blackwall][d3d12_xs] pipeline-cache block 2 validator call failed (0x80004005), "
        "module passed through\n"
        "[Blackwall][d3d12_xs] pipeline-cache block 3 validator call failed (0x80004005), "
        "module refused by pass-through policy\n";
    const DiagnoseReport report =
        BuildDiagnoseReport(log, options, outcome, ArtifactSummary{});
    SX_REQUIRE(report.refusals.size() == 2);
    for (const RefusalClass& refusal : report.refusals) {
        SX_REQUIRE(refusal.category == "dxil");
        SX_REQUIRE(refusal.reason.find("0x0x") == std::string::npos);
    }
    SX_REQUIRE(FindClass(report, "dxil", "call failed 0x<num>, passed through") != nullptr);
    SX_REQUIRE(FindClass(report, "dxil", "call failed 0x<num>, refused by policy") != nullptr);
}

// Issue #624: the newest crash evidence record beside the dumps folds into the
// diagnose document; a malformed record or another schema tag folds nothing.
void TestCrashEvidenceFolded() {
    DiagnoseOptions options;
    options.package = "bundle";
    BootOutcome outcome;
    outcome.ran = true;
    outcome.exit_code = static_cast<int>(0xC0000005u);
    ArtifactSummary artifacts;
    artifacts.minidumps = 1;
    artifacts.crash_evidence =
        "{\"schema\":\"blackwall.crash-evidence/1\",\"phase\":\"unhandled\","
        "\"exception\":{\"code\":\"0xc0000005\",\"name\":\"ACCESS_VIOLATION\","
        "\"thread_id\":9},"
        "\"fault\":{\"address\":\"0x7ff612345678\",\"address_class\":\"host-module\","
        "\"module\":\"test_crash_report.exe\",\"module_offset\":\"0x5678\"},"
        "\"dump_written\":true,\"frames\":[\"test_crash_report.exe+0x5678\"],"
        "\"boot_trace\":{\"enabled\":false},"
        "\"switches\":[\"BLACKWALL_AV_TRACE\",\"BLACKWALL_MINIDUMP_DIR\"]}";
    const DiagnoseReport report = BuildDiagnoseReport("", options, outcome, artifacts);
    SX_REQUIRE(report.crash_evidence.present);
    SX_REQUIRE(report.crash_evidence.schema == "blackwall.crash-evidence/1");
    SX_REQUIRE(report.crash_evidence.phase == "unhandled");
    SX_REQUIRE(report.crash_evidence.exception_code == "0xc0000005");
    SX_REQUIRE(report.crash_evidence.exception_name == "ACCESS_VIOLATION");
    SX_REQUIRE(report.crash_evidence.address_class == "host-module");
    SX_REQUIRE(report.crash_evidence.module == "test_crash_report.exe");
    SX_REQUIRE(report.crash_evidence.module_offset == "0x5678");
    SX_REQUIRE(report.crash_evidence.dump_written);
    SX_REQUIRE(report.crash_evidence.frames.size() == 1u);
    SX_REQUIRE(report.crash_evidence.switches.size() == 2u);
    const std::string json = FormatDiagnoseJson(report);
    SX_REQUIRE(json.find("\"crash_evidence\":{\"present\":true") != std::string::npos);
    SX_REQUIRE(json.find("blackwall.crash-evidence/1") != std::string::npos);
    SX_REQUIRE(json.find("\"module\":\"test_crash_report.exe\"") != std::string::npos);
    SX_REQUIRE(json.find("\"address_class\":\"host-module\"") != std::string::npos);
    const std::string markdown = FormatDiagnoseMarkdown(report);
    SX_REQUIRE(markdown.find("## Crash evidence record") != std::string::npos);
    SX_REQUIRE(markdown.find("test_crash_report.exe") != std::string::npos);
    SX_REQUIRE(markdown.find("ACCESS_VIOLATION") != std::string::npos);

    // Note 6: a crafted local record with a backtick or a newline cannot break
    // the Markdown section; the characters are folded to plain single-line text.
    ArtifactSummary crafted;
    crafted.crash_evidence =
        "{\"schema\":\"blackwall.crash-evidence/1\",\"phase\":\"unhandled\","
        "\"exception\":{\"code\":\"0xc0000005\",\"name\":\"ACCESS\\nVIOLATION\","
        "\"thread_id\":9},"
        "\"fault\":{\"address\":\"0x7ff612345678\",\"address_class\":\"host-module\","
        "\"module\":\"evil`tick\\nline\",\"module_offset\":\"0x1\"},"
        "\"dump_written\":true,"
        "\"switches\":[\"BLACK`WALL\\nX\"]}";
    const DiagnoseReport crafted_report = BuildDiagnoseReport("", options, outcome, crafted);
    SX_REQUIRE(crafted_report.crash_evidence.present);
    const std::string crafted_markdown = FormatDiagnoseMarkdown(crafted_report);
    SX_REQUIRE(crafted_markdown.find("- Module: `evil'tick line`+0x1") != std::string::npos);
    SX_REQUIRE(crafted_markdown.find("- Exception: ACCESS VIOLATION (0xc0000005)") !=
               std::string::npos);
    SX_REQUIRE(crafted_markdown.find("`BLACK'WALL X`") != std::string::npos);

    // A record that does not parse, or carries another schema tag, folds
    // nothing and never fails the report.
    ArtifactSummary malformed;
    malformed.crash_evidence = "{not json";
    SX_REQUIRE(!BuildDiagnoseReport("", options, outcome, malformed).crash_evidence.present);
    ArtifactSummary other_schema;
    other_schema.crash_evidence =
        "{\"schema\":\"blackwall.crash-evidence/2\",\"phase\":\"guest\"}";
    SX_REQUIRE(!BuildDiagnoseReport("", options, outcome, other_schema).crash_evidence.present);

    // No record at all: present false, and the Markdown says so.
    const DiagnoseReport none = BuildDiagnoseReport("", options, outcome, ArtifactSummary{});
    SX_REQUIRE(!none.crash_evidence.present);
    SX_REQUIRE(FormatDiagnoseJson(none).find("\"crash_evidence\":{\"present\":false") !=
               std::string::npos);
    SX_REQUIRE(FormatDiagnoseMarkdown(none).find("No crash evidence record was found.") !=
               std::string::npos);
}

// Issue #617: the frame-stall watchdog exit code is classified `stall` with a
// ranked finding and a verdict sentence naming the watchdog while
// BLACKWALL_FRAME_STALL_MS is armed. With the switch off the same exit code
// adds no exit class and no finding, so the report equals the pre-#617 one.
void TestFrameStallExitCodeClassified() {
#if defined(_WIN32)
    _putenv_s("BLACKWALL_FRAME_STALL_MS", "250");
#else
    setenv("BLACKWALL_FRAME_STALL_MS", "250", 1);
#endif
    DiagnoseOptions options;
    options.package = "bundle";
    BootOutcome outcome;
    outcome.ran = true;
    outcome.exit_code = blackwall::runtime::kFrameStallExitCode;
    outcome.wall_ms = 1500;
    const std::string log =
        "[Blackwall][frame-stall] FRAME STALL: no frame presented for 320 ms "
        "(threshold 250 ms, grace 0 ms)\n"
        "[Blackwall][frame-stall] end\n";
    const DiagnoseReport report =
        BuildDiagnoseReport(log, options, outcome, ArtifactSummary{});
    SX_REQUIRE(report.boot_exit_class == "stall");
    SX_REQUIRE(!report.findings.empty());
    SX_REQUIRE(report.findings.front().kind == "stall");
    SX_REQUIRE(report.findings.front().score == 900);
    SX_REQUIRE(report.verdict.find("frame stall watchdog") != std::string::npos);
    SX_REQUIRE(FormatDiagnoseJson(report).find("\"exit_class\":\"stall\"") != std::string::npos);
    SX_REQUIRE(FormatDiagnoseMarkdown(report).find("exit class stall") != std::string::npos);

#if defined(_WIN32)
    _putenv_s("BLACKWALL_FRAME_STALL_MS", "");
#else
    unsetenv("BLACKWALL_FRAME_STALL_MS");
#endif
    const DiagnoseReport unarmed =
        BuildDiagnoseReport(log, options, outcome, ArtifactSummary{});
    SX_REQUIRE(unarmed.boot_exit_class.empty());
    SX_REQUIRE(FormatDiagnoseJson(unarmed).find("exit_class") == std::string::npos);
    SX_REQUIRE(FormatDiagnoseMarkdown(unarmed).find("exit class") == std::string::npos);
    bool unarmed_stall = false;
    for (const auto& finding : unarmed.findings) {
        if (finding.kind == "stall") unarmed_stall = true;
    }
    SX_REQUIRE(!unarmed_stall);
}

// A timed-out run that still saw a fatal first-chance must not say both that it
// ended without a terminating fault and that it terminated in one.
void TestVerdictTimedOutWithFault() {
    DiagnoseOptions options;
    options.package = "bundle";
    BootOutcome outcome;
    outcome.ran = true;
    outcome.timed_out = true;
    outcome.wall_ms = 5000;
    const std::string log =
        "[Blackwall][av-trace] first-chance 0xC0000005 at 0x140020040 params=2 p0=0x1 p1=0x0 "
        "rip=0x140020040\n";
    const DiagnoseReport report =
        BuildDiagnoseReport(log, options, outcome, ArtifactSummary{});
    SX_REQUIRE(report.fault.present);
    SX_REQUIRE(report.verdict.find("terminated after 5000 ms") != std::string::npos);
    SX_REQUIRE(report.verdict.find("without a terminating fault") == std::string::npos);
    SX_REQUIRE(report.verdict.find("It terminated in ACCESS_VIOLATION") != std::string::npos);
    SX_REQUIRE(report.verdict.find("at 0x140020040") != std::string::npos);
}

}  // namespace

int main() {
    TestRecordedLog();
    TestEmptyAndTimedOutLogs();
    TestFaultHostStackFromAvTrace();
    TestValidatorCallReasonHexPrefix();
    TestVerdictTimedOutWithFault();
    TestCrashEvidenceFolded();
    TestStalledCompileLines();
    TestFrameStallExitCodeClassified();
    return 0;
}
