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

#include "blackwall/runtime/crash_classification.h"
#include "blackwall/runtime/diag_mcp.h"
#include "blackwall/runtime/frame_stall_watchdog.h"
#include "sx_check.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace {

using blackwall::diagnose::ArtifactSummary;
using blackwall::diagnose::BootOutcome;
using blackwall::diagnose::BuildDiagnoseBootArgs;
using blackwall::diagnose::BuildDiagnoseReport;
using blackwall::diagnose::DiagnoseFromRunDirectory;
using blackwall::diagnose::DiagnoseOptions;
using blackwall::diagnose::DiagnoseReport;
using blackwall::diagnose::FormatDiagnoseJson;
using blackwall::diagnose::FormatDiagnoseMarkdown;
using blackwall::diagnose::RefusalClass;
using blackwall::diagnose::RunDiagnoseCommand;
using blackwall::diagnose::SyncObject;
using blackwall::diagnose::StubHit;
using blackwall::diag::Json;
using blackwall::runtime::ClassifyCrashEvidence;
using blackwall::runtime::CrashClass;
using blackwall::runtime::CrashClassificationInput;
using blackwall::runtime::CrashConfidence;
using blackwall::runtime::CrashRuleTable;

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

// Issue #758: the ordered crash classification table. One fixture per rule row
// names the class and its confidence label, and the ambiguous fixtures answer
// the first matching row in the documented order.
void TestCrashClassificationRuleTable() {
    size_t row_count = 0;
    const blackwall::runtime::CrashRuleRow* rows = CrashRuleTable(&row_count);
    SX_REQUIRE(rows != nullptr);
    SX_REQUIRE(row_count == 13u);
    // The table order is the documented order: device removed first, the
    // unclean-previous-end rule sits after no-boot and before clean-exit.
    SX_REQUIRE(rows[0].crash_class == CrashClass::DeviceRemoved);
    SX_REQUIRE(rows[0].confidence == CrashConfidence::High);
    SX_REQUIRE(rows[4].crash_class == CrashClass::OutOfMemory);
    SX_REQUIRE(rows[5].crash_class == CrashClass::AccessViolation);
    SX_REQUIRE(rows[7].crash_class == CrashClass::HangOrWatchdog);
    SX_REQUIRE(rows[9].crash_class == CrashClass::NoBoot);
    SX_REQUIRE(rows[10].crash_class == CrashClass::OtherFault);
    SX_REQUIRE(rows[10].confidence == CrashConfidence::Low);
    SX_REQUIRE(std::string(rows[10].rule).find("unclean previous end marker") !=
               std::string::npos);
    SX_REQUIRE(rows[11].crash_class == CrashClass::CleanExit);
    SX_REQUIRE(rows[12].crash_class == CrashClass::OtherFault);
    SX_REQUIRE(std::string(blackwall::runtime::CrashClassName(CrashClass::DeviceRemoved)) ==
               "device-removed");
    SX_REQUIRE(std::string(blackwall::runtime::CrashClassName(CrashClass::HangOrWatchdog)) ==
               "hang-or-watchdog");
    SX_REQUIRE(std::string(blackwall::runtime::CrashConfidenceName(CrashConfidence::High)) ==
               "high");
    SX_REQUIRE(std::string(blackwall::runtime::CrashConfidenceName(CrashConfidence::Medium)) ==
               "medium");
    SX_REQUIRE(std::string(blackwall::runtime::CrashConfidenceName(CrashConfidence::Low)) ==
               "low");

    // Row 1: device removed, high: the flag with a known reason.
    {
        CrashClassificationInput input;
        input.device_lost = true;
        input.device_lost_reason = "removed";
        const auto result = ClassifyCrashEvidence(input);
        SX_REQUIRE(result.matched);
        SX_REQUIRE(result.crash_class == CrashClass::DeviceRemoved);
        SX_REQUIRE(result.confidence == CrashConfidence::High);
        SX_REQUIRE(result.evidence == "device-lost flag (reason removed)");
    }
    // Row 1: device removed, high: a DXGI removal code.
    {
        CrashClassificationInput input;
        input.exit_code = 0x887A0005u;
        input.boot_exit_class = "host-fault";
        const auto result = ClassifyCrashEvidence(input);
        SX_REQUIRE(result.crash_class == CrashClass::DeviceRemoved);
        SX_REQUIRE(result.confidence == CrashConfidence::High);
        SX_REQUIRE(result.evidence == "device-lost code 0x887a0005");
    }
    // Row 2: device removed, medium: the flag with an unnamed reason.
    {
        CrashClassificationInput input;
        input.device_lost = true;
        input.device_lost_reason = "unknown";
        const auto result = ClassifyCrashEvidence(input);
        SX_REQUIRE(result.crash_class == CrashClass::DeviceRemoved);
        SX_REQUIRE(result.confidence == CrashConfidence::Medium);
    }
    // Row 2: device removed, medium: a known reason without the flag.
    {
        CrashClassificationInput input;
        input.device_lost_reason = "hung";
        const auto result = ClassifyCrashEvidence(input);
        SX_REQUIRE(result.crash_class == CrashClass::DeviceRemoved);
        SX_REQUIRE(result.confidence == CrashConfidence::Medium);
    }
    // Row 3: device removed, low: an unknown reason without the flag.
    {
        CrashClassificationInput input;
        input.device_lost_reason = "unknown";
        const auto result = ClassifyCrashEvidence(input);
        SX_REQUIRE(result.crash_class == CrashClass::DeviceRemoved);
        SX_REQUIRE(result.confidence == CrashConfidence::Low);
        SX_REQUIRE(result.evidence == "device-lost reason unknown");
    }
    // Row 4: out of memory, high: each named code and the commit limit class.
    {
        const uint32_t codes[] = {0xC0000017u, 0xC000012Du, 0x8007000Eu};
        for (uint32_t code : codes) {
            CrashClassificationInput input;
            input.boot_exit_class = "guest-fault";
            input.fault_code = code;
            const auto result = ClassifyCrashEvidence(input);
            SX_REQUIRE(result.crash_class == CrashClass::OutOfMemory);
            SX_REQUIRE(result.confidence == CrashConfidence::High);
        }
        CrashClassificationInput input;
        input.memory_class = "commit-limit";
        const auto result = ClassifyCrashEvidence(input);
        SX_REQUIRE(result.crash_class == CrashClass::OutOfMemory);
        SX_REQUIRE(result.confidence == CrashConfidence::High);
        SX_REQUIRE(result.evidence == "memory class commit-limit");
    }
    // Row 5: out of memory, medium: the commit-headroom shed.
    {
        CrashClassificationInput input;
        input.memory_class = "commit-headroom";
        const auto result = ClassifyCrashEvidence(input);
        SX_REQUIRE(result.crash_class == CrashClass::OutOfMemory);
        SX_REQUIRE(result.confidence == CrashConfidence::Medium);
        SX_REQUIRE(result.evidence == "memory class commit-headroom");
    }
    // Row 6: access violation, high: the code in the record text.
    {
        CrashClassificationInput input;
        input.record_present = true;
        input.record_phase = "unhandled";
        input.record_exception_code = "0xc0000005";
        const auto result = ClassifyCrashEvidence(input);
        SX_REQUIRE(result.crash_class == CrashClass::AccessViolation);
        SX_REQUIRE(result.confidence == CrashConfidence::High);
        SX_REQUIRE(result.evidence == "code 0xc0000005");
    }
    // Row 7: access violation, medium: the fault class without a code.
    {
        CrashClassificationInput input;
        input.fault_class = "access-violation";
        const auto result = ClassifyCrashEvidence(input);
        SX_REQUIRE(result.crash_class == CrashClass::AccessViolation);
        SX_REQUIRE(result.confidence == CrashConfidence::Medium);
        SX_REQUIRE(result.evidence == "fault class access-violation");
    }
    // Row 8: hang or watchdog, high: the stall exit class.
    {
        CrashClassificationInput input;
        input.boot_exit_class = "stall";
        const auto result = ClassifyCrashEvidence(input);
        SX_REQUIRE(result.crash_class == CrashClass::HangOrWatchdog);
        SX_REQUIRE(result.confidence == CrashConfidence::High);
        SX_REQUIRE(result.evidence == "boot class stall");
    }
    // Row 9: hang or watchdog, medium: the bounded-boot timeout.
    {
        CrashClassificationInput input;
        input.boot_exit_class = "timeout";
        const auto result = ClassifyCrashEvidence(input);
        SX_REQUIRE(result.crash_class == CrashClass::HangOrWatchdog);
        SX_REQUIRE(result.confidence == CrashConfidence::Medium);
        SX_REQUIRE(result.evidence == "boot class timeout");
    }
    // Row 10: no boot, high: the boot never reached the guest.
    {
        CrashClassificationInput input;
        input.boot_exit_class = "boot-error";
        const auto result = ClassifyCrashEvidence(input);
        SX_REQUIRE(result.crash_class == CrashClass::NoBoot);
        SX_REQUIRE(result.confidence == CrashConfidence::High);
        SX_REQUIRE(result.evidence == "boot class boot-error");
    }
    // Row 11: clean exit, high: nothing to report.
    {
        CrashClassificationInput input;
        input.boot_exit_class = "clean";
        input.fault_class = "none";
        const auto result = ClassifyCrashEvidence(input);
        SX_REQUIRE(result.crash_class == CrashClass::CleanExit);
        SX_REQUIRE(result.confidence == CrashConfidence::High);
        SX_REQUIRE(result.evidence == "boot class clean");
    }
    // Row 12: other fault, low: a fault code no named class owns, and a record
    // that carries no code at all.
    {
        CrashClassificationInput input;
        input.boot_exit_class = "guest-fault";
        input.fault_code = 0xC000001Du;
        input.fault_class = "illegal-instruction";
        const auto result = ClassifyCrashEvidence(input);
        SX_REQUIRE(result.crash_class == CrashClass::OtherFault);
        SX_REQUIRE(result.confidence == CrashConfidence::Low);
        SX_REQUIRE(result.evidence == "boot class guest-fault");

        CrashClassificationInput record_only;
        record_only.record_present = true;
        record_only.record_phase = "guest";
        const auto record_result = ClassifyCrashEvidence(record_only);
        SX_REQUIRE(record_result.crash_class == CrashClass::OtherFault);
        SX_REQUIRE(record_result.confidence == CrashConfidence::Low);
        SX_REQUIRE(record_result.evidence == "record phase guest");
    }
    // Nothing at all: no match, class none, low confidence.
    {
        const auto result = ClassifyCrashEvidence(CrashClassificationInput{});
        SX_REQUIRE(!result.matched);
        SX_REQUIRE(result.crash_class == CrashClass::None);
        SX_REQUIRE(result.confidence == CrashConfidence::Low);
    }
    // First-match precedence: an input that fits the device-removed row and the
    // access-violation row answers device-removed, the earlier row.
    {
        CrashClassificationInput input;
        input.device_lost = true;
        input.device_lost_reason = "removed";
        input.boot_exit_class = "guest-fault";
        input.fault_code = 0xC0000005u;
        input.exit_code = 0x887A0005u;
        input.fault_class = "access-violation";
        input.record_present = true;
        input.record_exception_code = "0xc0000005";
        const auto result = ClassifyCrashEvidence(input);
        SX_REQUIRE(result.crash_class == CrashClass::DeviceRemoved);
        SX_REQUIRE(result.confidence == CrashConfidence::High);
        SX_REQUIRE(result.evidence == "device-lost code 0x887a0005");
    }
    // First-match precedence: an access violation in the record beats the stall
    // exit class, because the access-violation rows sit above the stall row.
    {
        CrashClassificationInput input;
        input.boot_exit_class = "stall";
        input.record_present = true;
        input.record_exception_code = "0xc0000005";
        const auto result = ClassifyCrashEvidence(input);
        SX_REQUIRE(result.crash_class == CrashClass::AccessViolation);
        SX_REQUIRE(result.confidence == CrashConfidence::High);
    }
}

// Issue #1106: every distinct matched class is kept in the ordered events list
// while the legacy members stay the first-match answer.
void TestCrashClassificationMultipleEvents() {
    // Device removal followed by a terminal guest access violation: the primary
    // alias is the first match and the events list keeps both classes in table
    // order.
    {
        CrashClassificationInput input;
        input.device_lost = true;
        input.device_lost_reason = "removed";
        input.boot_exit_class = "guest-fault";
        input.fault_code = 0xC0000005u;
        input.fault_class = "access-violation";
        input.record_present = true;
        input.record_exception_code = "0xc0000005";
        const auto result = ClassifyCrashEvidence(input);
        SX_REQUIRE(result.matched);
        SX_REQUIRE(result.crash_class == CrashClass::DeviceRemoved);
        SX_REQUIRE(result.confidence == CrashConfidence::High);
        SX_REQUIRE(result.evidence == "device-lost flag (reason removed)");
        SX_REQUIRE(result.events.size() == 2u);
        SX_REQUIRE(result.events[0].row == 1u);
        SX_REQUIRE(result.events[0].crash_class == CrashClass::DeviceRemoved);
        SX_REQUIRE(result.events[0].confidence == CrashConfidence::High);
        SX_REQUIRE(result.events[0].evidence == "device-lost flag (reason removed)");
        SX_REQUIRE(result.events[1].row == 6u);
        SX_REQUIRE(result.events[1].crash_class == CrashClass::AccessViolation);
        SX_REQUIRE(result.events[1].confidence == CrashConfidence::High);
        SX_REQUIRE(result.events[1].evidence == "code 0xc0000005");
    }
    // A single-signal input returns one event and keeps the legacy members; the
    // catch-all row does not ride beside a named class.
    {
        CrashClassificationInput input;
        input.boot_exit_class = "guest-fault";
        input.fault_code = 0xC0000005u;
        const auto result = ClassifyCrashEvidence(input);
        SX_REQUIRE(result.matched);
        SX_REQUIRE(result.crash_class == CrashClass::AccessViolation);
        SX_REQUIRE(result.confidence == CrashConfidence::High);
        SX_REQUIRE(result.evidence == "code 0xc0000005");
        SX_REQUIRE(result.events.size() == 1u);
        SX_REQUIRE(result.events[0].row == 6u);
    }
    // Same-class rows collapse to the first matching row.
    {
        CrashClassificationInput input;
        input.device_lost = true;
        input.device_lost_reason = "removed";
        const auto result = ClassifyCrashEvidence(input);
        SX_REQUIRE(result.events.size() == 1u);
        SX_REQUIRE(result.events[0].row == 1u);
    }
    // Several specific classes stay in table order and carry their row numbers.
    {
        CrashClassificationInput input;
        input.boot_exit_class = "stall";
        input.memory_class = "commit-limit";
        input.fault_code = 0xC0000005u;
        input.device_lost = true;
        input.device_lost_reason = "hung";
        const auto result = ClassifyCrashEvidence(input);
        SX_REQUIRE(result.events.size() == 4u);
        SX_REQUIRE(result.events[0].row == 1u);
        SX_REQUIRE(result.events[0].crash_class == CrashClass::DeviceRemoved);
        SX_REQUIRE(result.events[1].row == 4u);
        SX_REQUIRE(result.events[1].crash_class == CrashClass::OutOfMemory);
        SX_REQUIRE(result.events[2].row == 6u);
        SX_REQUIRE(result.events[2].crash_class == CrashClass::AccessViolation);
        SX_REQUIRE(result.events[3].row == 8u);
        SX_REQUIRE(result.events[3].crash_class == CrashClass::HangOrWatchdog);
    }
    // A fallback row still answers alone (clean exit), and no-evidence input has
    // no events.
    {
        CrashClassificationInput clean;
        clean.boot_exit_class = "clean";
        clean.fault_class = "none";
        const auto clean_result = ClassifyCrashEvidence(clean);
        SX_REQUIRE(clean_result.events.size() == 1u);
        SX_REQUIRE(clean_result.events[0].row == 12u);
        SX_REQUIRE(clean_result.events[0].crash_class == CrashClass::CleanExit);

        const auto empty = ClassifyCrashEvidence(CrashClassificationInput{});
        SX_REQUIRE(!empty.matched);
        SX_REQUIRE(empty.events.empty());
    }
}

// Issue #758: the diagnose report carries the classification under the additive
// `crash_classification` JSON member and prints the class beside the verdict.
// A clean run and a malformed record emit nothing new.
void TestCrashClassificationInDiagnose() {
    DiagnoseOptions options;
    options.package = "bundle";

    // Access violation from the log's terminating fault.
    {
        BootOutcome outcome;
        outcome.ran = true;
        outcome.exit_code = static_cast<int>(0xC0000005u);
        outcome.wall_ms = 1200;
        const std::string log =
            "[Blackwall][av-trace] first-chance 0xC0000005 at 0x140020040 params=2 p0=0x1 "
            "p1=0x0 rip=0x140020040\n";
        const DiagnoseReport report =
            BuildDiagnoseReport(log, options, outcome, ArtifactSummary{});
        SX_REQUIRE(report.crash_classification.matched);
        SX_REQUIRE(report.crash_classification.crash_class == CrashClass::AccessViolation);
        SX_REQUIRE(report.crash_classification.confidence == CrashConfidence::High);
        SX_REQUIRE(report.crash_classification.events.size() == 1u);
        const std::string json = FormatDiagnoseJson(report);
        SX_REQUIRE(json.find("\"crash_classification\":{\"class\":\"access-violation\","
                             "\"confidence\":\"high\",\"evidence\":\"code 0xc0000005\","
                             "\"events\":[{\"row\":6,\"class\":\"access-violation\","
                             "\"confidence\":\"high\",\"evidence\":\"code 0xc0000005\"}]}") !=
                   std::string::npos);
        const std::string markdown = FormatDiagnoseMarkdown(report);
        const size_t verdict_at = markdown.find("**Verdict.**");
        const size_t class_at = markdown.find("**Crash class.**");
        SX_REQUIRE(verdict_at != std::string::npos);
        SX_REQUIRE(class_at != std::string::npos);
        SX_REQUIRE(class_at > verdict_at);
        SX_REQUIRE(markdown.find("**Crash class.** `access-violation` (confidence high): "
                                 "code 0xc0000005") != std::string::npos);
        SX_REQUIRE(markdown.find("**Crash classes.**") == std::string::npos);
        SX_REQUIRE(markdown.find("\n## Ranked findings") > class_at);
    }
    // Device removed: a DXGI removal exit code.
    {
        BootOutcome outcome;
        outcome.ran = true;
        outcome.exit_code = static_cast<int>(0x887A0005u);
        outcome.wall_ms = 900;
        const DiagnoseReport report =
            BuildDiagnoseReport("", options, outcome, ArtifactSummary{});
        SX_REQUIRE(report.crash_classification.crash_class == CrashClass::DeviceRemoved);
        SX_REQUIRE(report.crash_classification.confidence == CrashConfidence::High);
        SX_REQUIRE(report.crash_classification.evidence == "device-lost code 0x887a0005");
        SX_REQUIRE(FormatDiagnoseJson(report).find("\"class\":\"device-removed\"") !=
                   std::string::npos);
    }
    // Out of memory: the commit valve at its ceiling names the commit limit.
    {
        BootOutcome outcome;
        outcome.ran = true;
        outcome.exit_code = 1;
        outcome.wall_ms = 900;
        const std::string log =
            "[Blackwall][commit-valve] trim state=over-limit target=4096 planned=4096 deferred=0 "
            "cache_victims=1 staging_victims=0 shadow_victims=0 commit=1000000 ceiling=1000000\n";
        const DiagnoseReport report =
            BuildDiagnoseReport(log, options, outcome, ArtifactSummary{});
        SX_REQUIRE(report.crash_classification.crash_class == CrashClass::OutOfMemory);
        SX_REQUIRE(report.crash_classification.confidence == CrashConfidence::High);
        SX_REQUIRE(report.crash_classification.evidence == "memory class commit-limit");
        SX_REQUIRE(FormatDiagnoseMarkdown(report).find("`out-of-memory` (confidence high)") !=
                   std::string::npos);
    }
    // Out of memory: an exception code in the crash evidence record.
    {
        BootOutcome outcome;
        outcome.ran = true;
        outcome.exit_code = 0;
        ArtifactSummary artifacts;
        artifacts.crash_evidence =
            "{\"schema\":\"blackwall.crash-evidence/1\",\"phase\":\"unhandled\","
            "\"exception\":{\"code\":\"0xc0000017\",\"name\":\"STATUS_NO_MEMORY\"},"
            "\"fault\":{\"address_class\":\"unknown\"},\"dump_written\":false,"
            "\"frames\":[],\"switches\":[]}";
        const DiagnoseReport report =
            BuildDiagnoseReport("", options, outcome, artifacts);
        SX_REQUIRE(report.crash_evidence.present);
        SX_REQUIRE(report.crash_classification.crash_class == CrashClass::OutOfMemory);
        SX_REQUIRE(report.crash_classification.confidence == CrashConfidence::High);
    }
    // Hang or watchdog: the frame-stall exit class while the switch is armed.
    {
#if defined(_WIN32)
        _putenv_s("BLACKWALL_FRAME_STALL_MS", "250");
#else
        setenv("BLACKWALL_FRAME_STALL_MS", "250", 1);
#endif
        BootOutcome outcome;
        outcome.ran = true;
        outcome.exit_code = blackwall::runtime::kFrameStallExitCode;
        outcome.wall_ms = 1500;
        const DiagnoseReport report =
            BuildDiagnoseReport("", options, outcome, ArtifactSummary{});
        SX_REQUIRE(report.crash_classification.crash_class == CrashClass::HangOrWatchdog);
        SX_REQUIRE(report.crash_classification.confidence == CrashConfidence::High);
        SX_REQUIRE(report.crash_classification.evidence == "boot class stall");
#if defined(_WIN32)
        _putenv_s("BLACKWALL_FRAME_STALL_MS", "");
#else
        unsetenv("BLACKWALL_FRAME_STALL_MS");
#endif
    }
    // Hang or watchdog, medium: a bounded boot that outlived its timeout.
    {
        BootOutcome outcome;
        outcome.ran = true;
        outcome.timed_out = true;
        outcome.wall_ms = 120000;
        const DiagnoseReport report =
            BuildDiagnoseReport("", options, outcome, ArtifactSummary{});
        SX_REQUIRE(report.crash_classification.crash_class == CrashClass::HangOrWatchdog);
        SX_REQUIRE(report.crash_classification.confidence == CrashConfidence::Medium);
        SX_REQUIRE(FormatDiagnoseJson(report).find("\"confidence\":\"medium\"") !=
                   std::string::npos);
    }
    // No boot: the boot could not be started.
    {
        BootOutcome outcome;
        const DiagnoseReport report =
            BuildDiagnoseReport("", options, outcome, ArtifactSummary{});
        SX_REQUIRE(report.crash_classification.crash_class == CrashClass::NoBoot);
        SX_REQUIRE(report.crash_classification.confidence == CrashConfidence::High);
        SX_REQUIRE(FormatDiagnoseJson(report).find("\"class\":\"no-boot\"") !=
                   std::string::npos);
    }
    // Issue #1106: device removal and a terminal guest access violation keep
    // both classes in JSON and print one secondary Markdown line in table order.
    {
        BootOutcome outcome;
        outcome.ran = true;
        outcome.exit_code = static_cast<int>(0x887A0005u);
        outcome.wall_ms = 1200;
        ArtifactSummary artifacts;
        artifacts.crash_evidence =
            "{\"schema\":\"blackwall.crash-evidence/1\",\"phase\":\"unhandled\","
            "\"exception\":{\"code\":\"0xc0000005\",\"name\":\"ACCESS_VIOLATION\"},"
            "\"fault\":{\"address_class\":\"guest\"},\"dump_written\":false,"
            "\"frames\":[],\"switches\":[]}";
        const DiagnoseReport report =
            BuildDiagnoseReport("", options, outcome, artifacts);
        SX_REQUIRE(report.crash_classification.matched);
        SX_REQUIRE(report.crash_classification.crash_class == CrashClass::DeviceRemoved);
        SX_REQUIRE(report.crash_classification.confidence == CrashConfidence::High);
        SX_REQUIRE(report.crash_classification.evidence == "device-lost code 0x887a0005");
        SX_REQUIRE(report.crash_classification.events.size() == 2u);
        SX_REQUIRE(report.crash_classification.events[0].row == 1u);
        SX_REQUIRE(report.crash_classification.events[1].row == 6u);
        SX_REQUIRE(report.crash_classification.events[1].crash_class ==
                   CrashClass::AccessViolation);
        const std::string json = FormatDiagnoseJson(report);
        SX_REQUIRE(json.find("\"class\":\"device-removed\",\"confidence\":\"high\","
                             "\"evidence\":\"device-lost code 0x887a0005\",\"events\":["
                             "{\"row\":1,\"class\":\"device-removed\",\"confidence\":\"high\","
                             "\"evidence\":\"device-lost code 0x887a0005\"},"
                             "{\"row\":6,\"class\":\"access-violation\",\"confidence\":\"high\","
                             "\"evidence\":\"code 0xc0000005\"}]") != std::string::npos);
        const std::string markdown = FormatDiagnoseMarkdown(report);
        const size_t secondary = markdown.find("**Crash classes.**");
        SX_REQUIRE(secondary != std::string::npos);
        SX_REQUIRE(markdown.find("**Crash classes.** 2 matched: [row 1] `device-removed` "
                                 "(confidence high): device-lost code 0x887a0005; "
                                 "[row 6] `access-violation` (confidence high): "
                                 "code 0xc0000005") != std::string::npos);
        SX_REQUIRE(markdown.find("\n## Ranked findings") > secondary);
    }
    // A run with no crash evidence emits nothing new: a clean boot and a
    // malformed record both leave the JSON and Markdown as they were.
    {
        BootOutcome outcome;
        outcome.ran = true;
        outcome.exit_code = 0;
        outcome.wall_ms = 800;
        const DiagnoseReport clean =
            BuildDiagnoseReport("", options, outcome, ArtifactSummary{});
        SX_REQUIRE(!clean.crash_classification.matched);
        const std::string clean_json = FormatDiagnoseJson(clean);
        const std::string clean_markdown = FormatDiagnoseMarkdown(clean);
        SX_REQUIRE(clean_json.find("crash_classification") == std::string::npos);
        SX_REQUIRE(clean_markdown.find("Crash class") == std::string::npos);
        SX_REQUIRE(clean_markdown.find("exit class") == std::string::npos);
        Json document;
        std::string error;
        SX_REQUIRE(Json::Parse(clean_json, &document, &error));
        SX_REQUIRE(document.Find("crash_evidence") != nullptr);
        SX_REQUIRE(document.Find("ranked_findings") != nullptr);

        ArtifactSummary malformed;
        malformed.crash_evidence = "{not json";
        const DiagnoseReport bad =
            BuildDiagnoseReport("", options, outcome, malformed);
        SX_REQUIRE(!bad.crash_evidence.present);
        SX_REQUIRE(!bad.crash_classification.matched);
        SX_REQUIRE(FormatDiagnoseJson(bad) == clean_json);
        SX_REQUIRE(FormatDiagnoseMarkdown(bad) == clean_markdown);

        // The trap's startup arming notice is not a removal observation: a
        // clean run with BLACKWALL_D3D_LOST_TRAP armed keeps the pre-#758
        // JSON and Markdown.
        const DiagnoseReport armed = BuildDiagnoseReport(
            "[Blackwall][device-lost] trap installed\n", options, outcome, ArtifactSummary{});
        SX_REQUIRE(!armed.crash_classification.matched);
        SX_REQUIRE(FormatDiagnoseJson(armed) == clean_json);
        SX_REQUIRE(FormatDiagnoseMarkdown(armed) == clean_markdown);
    }
    // The trap's removal observation line still classifies the run.
    {
        BootOutcome outcome;
        outcome.ran = true;
        outcome.exit_code = 0;
        outcome.wall_ms = 800;
        const DiagnoseReport report = BuildDiagnoseReport(
            "[Blackwall][device-lost] thread 4321: DXGI_ERROR_DEVICE_REMOVED\n", options,
            outcome, ArtifactSummary{});
        SX_REQUIRE(report.crash_classification.matched);
        SX_REQUIRE(report.crash_classification.crash_class == CrashClass::DeviceRemoved);
        SX_REQUIRE(report.crash_classification.confidence == CrashConfidence::Medium);
    }
}

// Issue #768: a run whose XAudio2 mastering voice fell back to the silent null
// output engine gets one ranked finding naming the fallback, and a log with no
// fallback line keeps its report.
void TestSilentAudioFallbackFinding() {
    DiagnoseOptions options;
    options.package = "bundle";
    BootOutcome outcome;
    outcome.ran = true;
    outcome.exit_code = 0;
    outcome.wall_ms = 900;

    const std::string fallback_line =
        "[Blackwall][xaudio2_9] silent output fallback: no host audio device, every sample is "
        "discarded\n";
    const std::string log =
        "[Blackwall][xaudio2_9] CreateMasteringVoice failed on the host (0x80070490): no audio "
        "device, using silent output\n" +
        fallback_line;
    const DiagnoseReport report = BuildDiagnoseReport(log, options, outcome, ArtifactSummary{});
    SX_REQUIRE(report.silent_audio_fallbacks == 1u);
    std::string title;
    std::string detail;
    int64_t score = 0;
    size_t audio_findings = 0;
    for (const auto& finding : report.findings) {
        if (finding.kind != "audio") continue;
        ++audio_findings;
        title = finding.title;
        detail = finding.detail;
        score = finding.score;
    }
    SX_REQUIRE(audio_findings == 1u);
    SX_REQUIRE(score == 95);
    SX_REQUIRE(title.find("silent XAudio2 output fallback") != std::string::npos);
    SX_REQUIRE(detail.find("every sample was discarded") != std::string::npos);

    const std::string json = FormatDiagnoseJson(report);
    Json document;
    std::string error;
    SX_REQUIRE(Json::Parse(json, &document, &error));
    const Json* findings = document.Find("ranked_findings");
    SX_REQUIRE(findings != nullptr && findings->type == Json::Type::kArray);
    bool saw_audio = false;
    for (const Json& row : findings->array) {
        const Json* kind = row.Find("kind");
        if (kind != nullptr && kind->type == Json::Type::kString && kind->text == "audio") {
            saw_audio = true;
            const Json* row_title = row.Find("title");
            SX_REQUIRE(row_title != nullptr && row_title->type == Json::Type::kString);
            SX_REQUIRE(row_title->text.find("silent XAudio2 output fallback") != std::string::npos);
        }
    }
    SX_REQUIRE(saw_audio);
    SX_REQUIRE(FormatDiagnoseMarkdown(report).find("silent XAudio2 output fallback") !=
               std::string::npos);

    // Two silent engines count two, in one finding.
    const DiagnoseReport two =
        BuildDiagnoseReport(fallback_line + fallback_line, options, outcome, ArtifactSummary{});
    SX_REQUIRE(two.silent_audio_fallbacks == 2u);
    size_t two_audio = 0;
    for (const auto& finding : two.findings) {
        if (finding.kind == "audio") {
            ++two_audio;
            SX_REQUIRE(finding.detail.find("2 silent output engine") != std::string::npos);
        }
    }
    SX_REQUIRE(two_audio == 1u);

    // The mastering stderr line alone (no silent fallback line) is not a fact.
    const DiagnoseReport clean = BuildDiagnoseReport(
        "[Blackwall][xaudio2_9] CreateMasteringVoice failed on the host (0x80070490): no audio "
        "device, using silent output\n",
        options, outcome, ArtifactSummary{});
    SX_REQUIRE(clean.silent_audio_fallbacks == 0u);
    for (const auto& finding : clean.findings) {
        SX_REQUIRE(finding.kind != "audio");
    }
}

// Issue #766: the additive `av_trace` and `dred` objects of the crash evidence
// record fold into the diagnose report with a Markdown line each, bounded to
// 16 entries, and a malformed member or an older record folds nothing.
void TestCrashEvidenceAvTraceAndDred() {
    DiagnoseOptions options;
    options.package = "bundle";
    BootOutcome outcome;
    outcome.ran = true;
    outcome.exit_code = static_cast<int>(0xC0000005u);
    ArtifactSummary artifacts;
    artifacts.minidumps = 1;
    std::string record =
        "{\"schema\":\"blackwall.crash-evidence/1\",\"phase\":\"unhandled\","
        "\"av_trace\":{\"enabled\":true,\"readable\":true,\"recorded\":20,\"count\":20,"
        "\"entries\":[";
    for (int i = 0; i < 20; ++i) {
        char detail[32] = {};
        char result[32] = {};
        std::snprintf(detail, sizeof(detail), "size=0x%x", i);
        std::snprintf(result, sizeof(result), "0x%x", 0x1000 + i);
        if (i != 0) record += ",";
        record += "{\"seq\":" + std::to_string(i + 1) + ",\"api\":\"XMemAlloc\"," +
                  "\"detail\":\"" + detail + "\",\"result\":\"" + result + "\"}";
    }
    record +=
        "]},\"dred\":{\"armed\":true,\"capture_requested\":true,\"readable\":true,"
        "\"settings\":true,\"settings1\":true,\"auto_breadcrumbs\":true,"
        "\"page_fault\":true,\"breadcrumb_context\":true}}";
    artifacts.crash_evidence = record;
    const DiagnoseReport report = BuildDiagnoseReport("", options, outcome, artifacts);
    SX_REQUIRE(report.crash_evidence.present);
    SX_REQUIRE(report.crash_evidence.av_trace.present);
    SX_REQUIRE(report.crash_evidence.av_trace.enabled);
    SX_REQUIRE(report.crash_evidence.av_trace.readable);
    SX_REQUIRE(report.crash_evidence.av_trace.recorded == 20u);
    // Bounded: the record carried 20 entries, the report keeps 16.
    SX_REQUIRE(report.crash_evidence.av_trace.entries.size() == 16u);
    SX_REQUIRE(report.crash_evidence.av_trace.entries.front().seq == 1u);
    SX_REQUIRE(report.crash_evidence.av_trace.entries.back().seq == 16u);
    SX_REQUIRE(report.crash_evidence.av_trace.entries.back().api == "XMemAlloc");
    SX_REQUIRE(report.crash_evidence.av_trace.entries.back().detail == "size=0xf");
    SX_REQUIRE(report.crash_evidence.av_trace.entries.back().result == "0x100f");
    SX_REQUIRE(report.crash_evidence.dred.present);
    SX_REQUIRE(report.crash_evidence.dred.armed);
    SX_REQUIRE(report.crash_evidence.dred.capture_requested);
    SX_REQUIRE(report.crash_evidence.dred.readable);
    SX_REQUIRE(report.crash_evidence.dred.settings);
    SX_REQUIRE(report.crash_evidence.dred.settings1);
    SX_REQUIRE(report.crash_evidence.dred.auto_breadcrumbs);
    SX_REQUIRE(report.crash_evidence.dred.page_fault);
    SX_REQUIRE(report.crash_evidence.dred.breadcrumb_context);
    const std::string json = FormatDiagnoseJson(report);
    SX_REQUIRE(json.find("\"av_trace\":{\"enabled\":true,\"readable\":true,\"recorded\":20") !=
               std::string::npos);
    SX_REQUIRE(json.find("\"dred\":{\"armed\":true,\"capture_requested\":true") !=
               std::string::npos);
    const std::string markdown = FormatDiagnoseMarkdown(report);
    // One line each, with the newest kept entry named on the AV trace line.
    SX_REQUIRE(markdown.find("- AV trace: 16 entries of 20 recorded, newest `XMemAlloc` -> "
                             "`0x100f` (size=0xf)") != std::string::npos);
    SX_REQUIRE(markdown.find("- DRED: armed, capture requested (settings present, Settings1 "
                             "present, breadcrumb context on)") != std::string::npos);

    // Unreadable sections: a held lock keeps the fields false and the Markdown
    // says so on one line each.
    ArtifactSummary locked;
    locked.crash_evidence =
        "{\"schema\":\"blackwall.crash-evidence/1\",\"phase\":\"guest\","
        "\"av_trace\":{\"enabled\":true,\"readable\":false,\"recorded\":0,\"count\":0,"
        "\"entries\":[]},"
        "\"dred\":{\"armed\":false,\"capture_requested\":false,\"readable\":false}}";
    const DiagnoseReport locked_report = BuildDiagnoseReport("", options, outcome, locked);
    SX_REQUIRE(locked_report.crash_evidence.av_trace.present);
    SX_REQUIRE(!locked_report.crash_evidence.av_trace.readable);
    SX_REQUIRE(locked_report.crash_evidence.dred.present);
    SX_REQUIRE(!locked_report.crash_evidence.dred.readable);
    const std::string locked_markdown = FormatDiagnoseMarkdown(locked_report);
    SX_REQUIRE(locked_markdown.find("- AV trace: unreadable (ring lock held)") !=
               std::string::npos);
    SX_REQUIRE(locked_markdown.find("- DRED: unreadable (state lock held)") !=
               std::string::npos);

    // The trace off and no capture requested still print one line each.
    ArtifactSummary idle;
    idle.crash_evidence =
        "{\"schema\":\"blackwall.crash-evidence/1\",\"phase\":\"unhandled\","
        "\"av_trace\":{\"enabled\":false,\"readable\":true,\"recorded\":0,\"count\":0,"
        "\"entries\":[]},"
        "\"dred\":{\"armed\":false,\"capture_requested\":false,\"readable\":true}}";
    const std::string idle_markdown =
        FormatDiagnoseMarkdown(BuildDiagnoseReport("", options, outcome, idle));
    SX_REQUIRE(idle_markdown.find("- AV trace: not armed") != std::string::npos);
    SX_REQUIRE(idle_markdown.find("- DRED: not armed, no capture requested") !=
               std::string::npos);

    // Malformed members fold nothing: a wrong type for either object leaves the
    // JSON without the member and the Markdown without the line, and a junk
    // entry inside a valid object is skipped without failing the record.
    ArtifactSummary wrong_type;
    wrong_type.crash_evidence =
        "{\"schema\":\"blackwall.crash-evidence/1\",\"phase\":\"guest\","
        "\"av_trace\":\"not-an-object\",\"dred\":[1,2,3]}";
    const DiagnoseReport wrong = BuildDiagnoseReport("", options, outcome, wrong_type);
    SX_REQUIRE(wrong.crash_evidence.present);
    SX_REQUIRE(!wrong.crash_evidence.av_trace.present);
    SX_REQUIRE(!wrong.crash_evidence.dred.present);
    const std::string wrong_json = FormatDiagnoseJson(wrong);
    SX_REQUIRE(wrong_json.find("\"av_trace\"") == std::string::npos);
    SX_REQUIRE(wrong_json.find("\"dred\"") == std::string::npos);
    const std::string wrong_markdown = FormatDiagnoseMarkdown(wrong);
    SX_REQUIRE(wrong_markdown.find("- AV trace:") == std::string::npos);
    SX_REQUIRE(wrong_markdown.find("- DRED:") == std::string::npos);

    ArtifactSummary junk_entries;
    junk_entries.crash_evidence =
        "{\"schema\":\"blackwall.crash-evidence/1\",\"phase\":\"guest\","
        "\"av_trace\":{\"enabled\":true,\"readable\":true,\"recorded\":3,\"count\":3,"
        "\"entries\":[7,\"junk\",{\"seq\":\"x\",\"api\":1,\"detail\":[],\"result\":null}]},"
        "\"dred\":{\"armed\":\"yes\",\"capture_requested\":true}}";
    const DiagnoseReport junk = BuildDiagnoseReport("", options, outcome, junk_entries);
    SX_REQUIRE(junk.crash_evidence.av_trace.present);
    SX_REQUIRE(junk.crash_evidence.av_trace.entries.size() == 1u);
    SX_REQUIRE(junk.crash_evidence.av_trace.entries[0].api.empty());
    SX_REQUIRE(junk.crash_evidence.dred.present);
    // A member of another type falls back to its default rather than refusing.
    SX_REQUIRE(!junk.crash_evidence.dred.armed);
    SX_REQUIRE(junk.crash_evidence.dred.capture_requested);

    // A crafted newline or backtick in the newest entry cannot break the
    // Markdown line: the fields are folded to plain single-line text.
    ArtifactSummary crafted;
    crafted.crash_evidence =
        "{\"schema\":\"blackwall.crash-evidence/1\",\"phase\":\"guest\","
        "\"av_trace\":{\"enabled\":true,\"readable\":true,\"recorded\":1,\"count\":1,"
        "\"entries\":[{\"seq\":1,\"api\":\"evil`tick\\nline\","
        "\"detail\":\"de`tail\\nmore\",\"result\":\"0x1\"}]}}";
    const std::string crafted_markdown =
        FormatDiagnoseMarkdown(BuildDiagnoseReport("", options, outcome, crafted));
    SX_REQUIRE(crafted_markdown.find("- AV trace: 1 entries of 1 recorded, newest `evil'tick line` "
                                    "-> `0x1` (de'tail more)") != std::string::npos);

    // An older record without the two objects keeps the pre-#766 JSON shape.
    ArtifactSummary older;
    older.crash_evidence =
        "{\"schema\":\"blackwall.crash-evidence/1\",\"phase\":\"unhandled\","
        "\"dump_written\":false,\"switches\":[]}";
    const DiagnoseReport older_report = BuildDiagnoseReport("", options, outcome, older);
    SX_REQUIRE(older_report.crash_evidence.present);
    SX_REQUIRE(!older_report.crash_evidence.av_trace.present);
    SX_REQUIRE(!older_report.crash_evidence.dred.present);
    const std::string older_json = FormatDiagnoseJson(older_report);
    SX_REQUIRE(older_json.find("av_trace") == std::string::npos);
    SX_REQUIRE(older_json.find("dred") == std::string::npos);
    const std::string older_markdown = FormatDiagnoseMarkdown(older_report);
    SX_REQUIRE(older_markdown.find("- AV trace:") == std::string::npos);
    SX_REQUIRE(older_markdown.find("- DRED:") == std::string::npos);
}

// Issue #769: the bounded boot's launch flags pass through to the diagnose
// boot argument list and are carried into the diagnose JSON and Markdown.
void TestBootLaunchFlags() {
    DiagnoseOptions defaults;
    defaults.package = "bundle";
    const DiagnoseReport plain =
        BuildDiagnoseReport("", defaults, BootOutcome{}, ArtifactSummary{});
    SX_REQUIRE(!plain.boot_flags.safe_mode);
    SX_REQUIRE(plain.boot_flags.profile.empty());
    SX_REQUIRE(plain.boot_flags.package_drive.empty());
    SX_REQUIRE(plain.boot_flags.frames == 1u);

    // No flag given: the argument list is the one the command always built.
    const std::vector<std::string> base_args = BuildDiagnoseBootArgs(defaults);
    SX_REQUIRE(base_args.size() == 11);
    SX_REQUIRE(base_args[0] == "boot");
    SX_REQUIRE(base_args[1] == "bundle");
    SX_REQUIRE(base_args[4] == "--gpu");
    SX_REQUIRE(base_args[9] == "--frames");
    SX_REQUIRE(base_args[10] == "1");
    for (const std::string& arg : base_args) {
        SX_REQUIRE(arg != "--safe-mode");
        SX_REQUIRE(arg != "--profile");
        SX_REQUIRE(arg != "--package-drive");
    }

    // The resolved defaults are still named in the JSON and the Markdown header.
    const std::string plain_json = FormatDiagnoseJson(plain);
    SX_REQUIRE(plain_json.find("\"boot_flags\":{\"safe_mode\":false,\"profile\":\"\","
                               "\"package_drive\":\"\",\"frames\":1}") !=
               std::string::npos);
    const std::string plain_markdown = FormatDiagnoseMarkdown(plain);
    SX_REQUIRE(plain_markdown.find("- Boot flags: safe mode off, profile -, package drive -, "
                                   "frames 1") != std::string::npos);

    // Safe mode, a title profile, a package drive and the frame budget are
    // appended after the frame budget and carried into the report.
    DiagnoseOptions flagged;
    flagged.package = "bundle";
    flagged.safe_mode = true;
    flagged.profile_path = "profiles/demo.json";
    flagged.package_drive = "H";
    flagged.frames = 3;
    flagged.prefer_warp = true;
    const std::vector<std::string> args = BuildDiagnoseBootArgs(flagged);
    SX_REQUIRE(args.size() == 16);
    SX_REQUIRE(args[4] == "--warp");
    SX_REQUIRE(args[9] == "--frames");
    SX_REQUIRE(args[10] == "3");
    SX_REQUIRE(args[11] == "--safe-mode");
    SX_REQUIRE(args[12] == "--profile");
    SX_REQUIRE(args[13] == "profiles/demo.json");
    SX_REQUIRE(args[14] == "--package-drive");
    SX_REQUIRE(args[15] == "H");

    const DiagnoseReport report =
        BuildDiagnoseReport("", flagged, BootOutcome{}, ArtifactSummary{});
    SX_REQUIRE(report.boot_flags.safe_mode);
    SX_REQUIRE(report.boot_flags.profile == "profiles/demo.json");
    SX_REQUIRE(report.boot_flags.package_drive == "H");
    SX_REQUIRE(report.boot_flags.frames == 3u);

    const std::string json = FormatDiagnoseJson(report);
    Json document;
    std::string error;
    SX_REQUIRE(Json::Parse(json, &document, &error));
    const Json* boot_flags = document.Find("boot_flags");
    SX_REQUIRE(boot_flags != nullptr && boot_flags->type == Json::Type::kObject);
    const Json* safe_mode = boot_flags->Find("safe_mode");
    SX_REQUIRE(safe_mode != nullptr && safe_mode->type == Json::Type::kBool);
    SX_REQUIRE(safe_mode->boolean);
    const Json* profile = boot_flags->Find("profile");
    SX_REQUIRE(profile != nullptr && profile->text == "profiles/demo.json");
    const Json* package_drive = boot_flags->Find("package_drive");
    SX_REQUIRE(package_drive != nullptr && package_drive->text == "H");
    const Json* frames = boot_flags->Find("frames");
    SX_REQUIRE(frames != nullptr && frames->number == 3.0);

    const std::string markdown = FormatDiagnoseMarkdown(report);
    SX_REQUIRE(markdown.find("- Boot flags: safe mode on, profile `profiles/demo.json`, "
                             "package drive `H`, frames 3") != std::string::npos);

    // A profile path with a backtick or a newline cannot break the Markdown line.
    DiagnoseOptions crafted = flagged;
    crafted.profile_path = "evil`tick\nline";
    const DiagnoseReport crafted_report =
        BuildDiagnoseReport("", crafted, BootOutcome{}, ArtifactSummary{});
    const std::string crafted_markdown = FormatDiagnoseMarkdown(crafted_report);
    SX_REQUIRE(crafted_markdown.find("- Boot flags: safe mode on, profile `evil'tick line`, "
                                     "package drive `H`, frames 3") != std::string::npos);
}

// Issue #848: the bounded boot's own report is the classifier's preferred
// input, folded into the diagnose document and named as a finding when absent
// or malformed; a fixture without it keeps the prior shape.
void TestBootReportInput() {
    DiagnoseOptions defaults;
    defaults.package = "bundle";
    const std::vector<std::string> plain_args = BuildDiagnoseBootArgs(defaults);
    SX_REQUIRE(plain_args.size() == 11);
    for (const std::string& arg : plain_args) SX_REQUIRE(arg != "--report");

    DiagnoseOptions with_report = defaults;
    with_report.report_path = "artifacts/boot-report.json";
    const std::vector<std::string> report_args = BuildDiagnoseBootArgs(with_report);
    SX_REQUIRE(report_args.size() == 13);
    SX_REQUIRE(report_args[11] == "--report");
    SX_REQUIRE(report_args[12] == "artifacts/boot-report.json");

    // An older fixture with no report requested and no artifact keeps the
    // pre-#848 JSON, Markdown and findings.
    {
        BootOutcome outcome;
        outcome.ran = true;
        outcome.exit_code = 0;
        outcome.wall_ms = 700;
        const DiagnoseReport older =
            BuildDiagnoseReport("", defaults, outcome, ArtifactSummary{});
        SX_REQUIRE(older.boot_report.state.empty());
        const std::string json = FormatDiagnoseJson(older);
        SX_REQUIRE(json.find("boot_report") == std::string::npos);
        SX_REQUIRE(json.find("boot-report") == std::string::npos);
        SX_REQUIRE(FormatDiagnoseMarkdown(older).find("Boot report:") == std::string::npos);
    }

    // A parsed report folds its classification fields into the JSON object and
    // the Markdown line.
    {
        const char* const kBootReportGuestFault =
            "{\"schema\":\"blackwall.boot-report/1\",\"runner_version\":\"0.1.0\","
            "\"exit_class\":\"guest-fault\",\"fault_class\":\"access-violation\","
            "\"fault_code\":\"0xC0000005\",\"device_lost\":false,"
            "\"device_lost_reason\":\"none\"}";
        BootOutcome outcome;
        outcome.ran = true;
        outcome.exit_code = static_cast<int>(0xC0000005u);
        outcome.wall_ms = 900;
        ArtifactSummary artifacts;
        artifacts.boot_report = kBootReportGuestFault;
        const DiagnoseReport report =
            BuildDiagnoseReport("", with_report, outcome, artifacts);
        SX_REQUIRE(report.boot_report.present);
        SX_REQUIRE(report.boot_report.state == "parsed");
        SX_REQUIRE(report.boot_report.exit_class == "guest-fault");
        SX_REQUIRE(report.boot_report.fault_class == "access-violation");
        SX_REQUIRE(report.boot_report.fault_code == "0xC0000005");
        SX_REQUIRE(report.boot_report.fault_code_value == 0xC0000005u);
        // Issue #1208: an older report without last_stage keeps the shape.
        SX_REQUIRE(report.boot_report.last_stage.empty());
        SX_REQUIRE(FormatDiagnoseMarkdown(report).find("last stage") == std::string::npos);
        SX_REQUIRE(!report.boot_report.device_lost);
        SX_REQUIRE(report.boot_report.device_lost_reason == "none");
        const std::string json = FormatDiagnoseJson(report);
        SX_REQUIRE(json.find("\"boot_report\":{\"state\":\"parsed\","
                             "\"exit_class\":\"guest-fault\","
                             "\"fault_class\":\"access-violation\","
                             "\"fault_code\":\"0xC0000005\","
                             "\"device_lost\":false,\"device_lost_reason\":\"none\"}") !=
                   std::string::npos);
        const std::string markdown = FormatDiagnoseMarkdown(report);
        SX_REQUIRE(markdown.find("- Boot report: parsed, exit class `guest-fault`, fault class "
                                 "`access-violation`, fault code `0xC0000005`, device lost no "
                                 "(none)") != std::string::npos);
    }

    // With the report present the classification follows the report fields
    // over the log scrape: the log shows an access violation while the report
    // names a stall exit class, and the same log without the report keeps the
    // log scrape.
    {
        const char* const kBootReportStall =
            "{\"schema\":\"blackwall.boot-report/1\",\"runner_version\":\"0.1.0\","
            "\"exit_class\":\"stall\",\"fault_class\":\"none\",\"fault\":null,"
            "\"fault_code\":null,\"device_lost\":false,\"device_lost_reason\":\"none\"}";
        BootOutcome outcome;
        outcome.ran = true;
        outcome.exit_code = 0;
        outcome.wall_ms = 2600;
        const std::string log =
            "[Blackwall][av-trace] first-chance 0xC0000005 at 0x140020040 params=2 p0=0x1 "
            "p1=0x0 rip=0x140020040\n";
        ArtifactSummary artifacts;
        artifacts.boot_report = kBootReportStall;
        const DiagnoseReport report =
            BuildDiagnoseReport(log, with_report, outcome, artifacts);
        SX_REQUIRE(report.fault.present);
        SX_REQUIRE(report.crash_classification.matched);
        SX_REQUIRE(report.crash_classification.crash_class == CrashClass::HangOrWatchdog);
        SX_REQUIRE(report.crash_classification.confidence == CrashConfidence::High);
        SX_REQUIRE(report.crash_classification.evidence == "boot class stall");

        const DiagnoseReport scraped =
            BuildDiagnoseReport(log, with_report, outcome, ArtifactSummary{});
        SX_REQUIRE(!scraped.boot_report.present);
        SX_REQUIRE(scraped.boot_report.state == "missing");
        SX_REQUIRE(scraped.crash_classification.matched);
        SX_REQUIRE(scraped.crash_classification.crash_class == CrashClass::AccessViolation);
    }

    // The device-lost fields come from the report too: a clean log and a zero
    // exit code classify only from the report's flag and reason.
    {
        const char* const kBootReportDeviceLost =
            "{\"schema\":\"blackwall.boot-report/1\",\"exit_class\":\"host-fault\","
            "\"fault_class\":\"none\",\"fault_code\":null,\"device_lost\":true,"
            "\"device_lost_reason\":\"removed\"}";
        BootOutcome outcome;
        outcome.ran = true;
        outcome.exit_code = 0;
        outcome.wall_ms = 1100;
        ArtifactSummary artifacts;
        artifacts.boot_report = kBootReportDeviceLost;
        const DiagnoseReport report =
            BuildDiagnoseReport("", with_report, outcome, artifacts);
        SX_REQUIRE(report.boot_report.present);
        SX_REQUIRE(report.boot_report.device_lost);
        SX_REQUIRE(report.boot_report.device_lost_reason == "removed");
        SX_REQUIRE(report.crash_classification.matched);
        SX_REQUIRE(report.crash_classification.crash_class == CrashClass::DeviceRemoved);
        SX_REQUIRE(report.crash_classification.confidence == CrashConfidence::High);
        SX_REQUIRE(report.crash_classification.evidence ==
                   "device-lost flag (reason removed)");
        SX_REQUIRE(FormatDiagnoseMarkdown(report).find(
                       "fault code `none`, device lost yes (removed)") != std::string::npos);
    }

    // Issue #834: a clean capped boot report carries its presented frame count
    // and maximum-frames stop counter into the diagnose object and Markdown.
    {
        const char* const kBootReportCappedClean =
            "{\"schema\":\"blackwall.boot-report/1\",\"runner_version\":\"0.1.0\","
            "\"exit_class\":\"clean\",\"frames_presented\":3,\"frames_refused\":0,"
            "\"frames_missed\":0,\"frames_late\":0,\"max_frames_stops\":1,"
            "\"fault_class\":\"none\",\"fault\":null,\"fault_code\":null,"
            "\"device_lost\":false,\"device_lost_reason\":\"none\"}";
        BootOutcome outcome;
        outcome.ran = true;
        outcome.exit_code = 0;
        outcome.wall_ms = 800;
        ArtifactSummary artifacts;
        artifacts.boot_report = kBootReportCappedClean;
        const DiagnoseReport report =
            BuildDiagnoseReport("", with_report, outcome, artifacts);
        SX_REQUIRE(report.boot_report.present);
        SX_REQUIRE(report.boot_report.exit_class == "clean");
        SX_REQUIRE(report.boot_report.has_frames_presented);
        SX_REQUIRE(report.boot_report.frames_presented == 3u);
        SX_REQUIRE(report.boot_report.has_max_frames_stops);
        SX_REQUIRE(report.boot_report.max_frames_stops == 1u);
        SX_REQUIRE(!report.crash_classification.matched);
        const std::string json = FormatDiagnoseJson(report);
        SX_REQUIRE(json.find("\"boot_report\":{\"state\":\"parsed\","
                             "\"exit_class\":\"clean\",\"frames_presented\":3,"
                             "\"max_frames_stops\":1,") != std::string::npos);
        const std::string markdown = FormatDiagnoseMarkdown(report);
        SX_REQUIRE(markdown.find("- Boot report: parsed, exit class `clean`, frames 3, "
                                 "max frames stops 1, fault class `none`") != std::string::npos);
    }

    // A requested report that was not written is named as a missing finding.
    {
        BootOutcome outcome;
        outcome.ran = true;
        outcome.exit_code = 0;
        outcome.wall_ms = 800;
        const DiagnoseReport report =
            BuildDiagnoseReport("", with_report, outcome, ArtifactSummary{});
        SX_REQUIRE(!report.boot_report.present);
        SX_REQUIRE(report.boot_report.state == "missing");
        const std::string json = FormatDiagnoseJson(report);
        SX_REQUIRE(json.find("\"boot_report\":{\"state\":\"missing\"}") !=
                   std::string::npos);
        SX_REQUIRE(json.find("\"kind\":\"boot-report\",\"score\":130,"
                             "\"title\":\"boot report missing\"") != std::string::npos);
        const std::string markdown = FormatDiagnoseMarkdown(report);
        SX_REQUIRE(markdown.find("- Boot report: missing (the bounded boot wrote no report)") !=
                   std::string::npos);
        SX_REQUIRE(markdown.find("boot report missing") != std::string::npos);
    }

    // A malformed report is named as a malformed finding with the refusal
    // reason, and truncated JSON is malformed too.
    {
        ArtifactSummary artifacts;
        artifacts.boot_report =
            "{\"schema\":\"blackwall.boot-report/2\",\"exit_class\":\"clean\"}";
        BootOutcome outcome;
        outcome.ran = true;
        outcome.exit_code = 0;
        const DiagnoseReport report =
            BuildDiagnoseReport("", with_report, outcome, artifacts);
        SX_REQUIRE(!report.boot_report.present);
        SX_REQUIRE(report.boot_report.state == "malformed");
        SX_REQUIRE(report.boot_report.error.find("unknown boot report schema tag") !=
                   std::string::npos);
        const std::string json = FormatDiagnoseJson(report);
        SX_REQUIRE(json.find("\"boot_report\":{\"state\":\"malformed\",\"error\":"
                             "\"unknown boot report schema tag") != std::string::npos);
        SX_REQUIRE(json.find("\"title\":\"boot report malformed\"") != std::string::npos);
        SX_REQUIRE(FormatDiagnoseMarkdown(report).find(
                       "- Boot report: malformed (unknown boot report schema tag") !=
                   std::string::npos);

        ArtifactSummary truncated;
        truncated.boot_report = "{not json";
        const DiagnoseReport bad =
            BuildDiagnoseReport("", with_report, BootOutcome{}, truncated);
        SX_REQUIRE(bad.boot_report.state == "malformed");
        SX_REQUIRE(!bad.boot_report.error.empty());
        SX_REQUIRE(FormatDiagnoseMarkdown(bad).find("- Boot report: malformed (") !=
                   std::string::npos);
    }

    // A crafted newline in the refused schema tag stays on one Markdown line.
    {
        ArtifactSummary crafted;
        crafted.boot_report =
            "{\"schema\":\"evil`tick\\nline\",\"exit_class\":\"clean\"}";
        const std::string crafted_markdown =
            FormatDiagnoseMarkdown(BuildDiagnoseReport("", with_report, BootOutcome{}, crafted));
        const size_t line_at = crafted_markdown.find("- Boot report: malformed (");
        SX_REQUIRE(line_at != std::string::npos);
        const size_t line_end = crafted_markdown.find('\n', line_at);
        SX_REQUIRE(line_end != std::string::npos);
        SX_REQUIRE(crafted_markdown.substr(line_at, line_end - line_at)
                       .find("evil`tick line") != std::string::npos);
    }
}

// Issue #954: with BLACKWALL_UNCLEAN_END_DIR unset, no marker file is read,
// the JSON and Markdown stay byte-identical to the pre-#954 output and the
// crash classifier reads no unclean-end input.
void TestUncleanEndMarkerSwitchUnset() {
    DiagnoseOptions options;
    options.package = "bundle";
    BootOutcome outcome;
    outcome.ran = true;
    outcome.exit_code = 0;
    ArtifactSummary artifacts;
    artifacts.boot_report =
        "{\"schema\":\"blackwall.boot-report/1\",\"exit_class\":\"clean\"}";
#if defined(_WIN32)
    _putenv_s("BLACKWALL_UNCLEAN_END_DIR", "");
#else
    unsetenv("BLACKWALL_UNCLEAN_END_DIR");
#endif
    const DiagnoseReport report =
        BuildDiagnoseReport("", options, outcome, artifacts);
    SX_REQUIRE(report.artifacts.unclean_end_marker.empty());
    SX_REQUIRE(!report.unclean_end.present);
    SX_REQUIRE(!report.unclean_end.malformed);
    SX_REQUIRE(report.unclean_end.malformed_count == 0u);
    SX_REQUIRE(report.unclean_end.boot_id.empty());
    SX_REQUIRE(report.unclean_end.started_unix_ms == 0u);
    SX_REQUIRE(!report.unclean_end.safe_mode);
    const std::string json = FormatDiagnoseJson(report);
    SX_REQUIRE(json.find("\"unclean_end\"") == std::string::npos);
    SX_REQUIRE(json.find("\"boot_report\":{\"state\":\"parsed\",") != std::string::npos);
    const std::string markdown = FormatDiagnoseMarkdown(report);
    SX_REQUIRE(markdown.find("Unclean end") == std::string::npos);
    SX_REQUIRE(markdown.find("- Boot report: parsed") != std::string::npos);
}

// Issue #954: with the switch set but no marker file beside the artifacts,
// nothing is read and nothing new is emitted.
void TestUncleanEndMarkerMissing() {
    DiagnoseOptions options;
    options.package = "bundle";
    BootOutcome outcome;
    outcome.ran = true;
    outcome.exit_code = 0;
    ArtifactSummary artifacts;
    artifacts.boot_report =
        "{\"schema\":\"blackwall.boot-report/1\",\"exit_class\":\"clean\"}";
    const std::string dir = std::filesystem::temp_directory_path().generic_string() +
                            "/blackwall_unclean_end_missing";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    SX_REQUIRE(!ec);
    _putenv_s("BLACKWALL_UNCLEAN_END_DIR", dir.c_str());
    const DiagnoseReport report =
        BuildDiagnoseReport("", options, outcome, artifacts);
    SX_REQUIRE(report.artifacts.unclean_end_marker.empty());
    SX_REQUIRE(!report.unclean_end.present);
    SX_REQUIRE(!report.unclean_end.malformed);
    SX_REQUIRE(report.unclean_end.malformed_count == 0u);
    const std::string json = FormatDiagnoseJson(report);
    SX_REQUIRE(json.find("\"unclean_end\"") == std::string::npos);
    const std::string markdown = FormatDiagnoseMarkdown(report);
    SX_REQUIRE(markdown.find("Unclean end") == std::string::npos);
#if defined(_WIN32)
    _putenv_s("BLACKWALL_UNCLEAN_END_DIR", "");
#else
    unsetenv("BLACKWALL_UNCLEAN_END_DIR");
#endif
}

// Issue #954: a valid marker folds into the report, adds a ranked finding and
// feeds the unclean-previous-end rule to the crash classifier.
void TestUncleanEndMarkerValid() {
    DiagnoseOptions options;
    options.package = "bundle";
    BootOutcome outcome;
    outcome.ran = true;
    outcome.exit_code = 0;
    ArtifactSummary artifacts;
    artifacts.boot_report =
        "{\"schema\":\"blackwall.boot-report/1\",\"exit_class\":\"clean\"}";
    artifacts.unclean_end_marker =
        "schema=blackwall.unclean-end/1\n"
        "boot_id=0x0123456789abcdef\n"
        "started_unix_ms=1700000000000\n"
        "safe_mode=1\n";
    const DiagnoseReport report =
        BuildDiagnoseReport("", options, outcome, artifacts);
    SX_REQUIRE(report.unclean_end.present);
    SX_REQUIRE(!report.unclean_end.malformed);
    SX_REQUIRE(report.unclean_end.boot_id == "0x0123456789abcdef");
    SX_REQUIRE(report.unclean_end.started_unix_ms == 1700000000000u);
    SX_REQUIRE(report.unclean_end.safe_mode);
    const std::string json = FormatDiagnoseJson(report);
    SX_REQUIRE(json.find("\"unclean_end\":{\"present\":true") != std::string::npos);
    SX_REQUIRE(json.find("\"boot_id\":\"0x0123456789abcdef\"") != std::string::npos);
    SX_REQUIRE(json.find("\"started_unix_ms\":1700000000000") != std::string::npos);
    SX_REQUIRE(json.find("\"safe_mode\":true") != std::string::npos);
    SX_REQUIRE(json.find("\"kind\":\"unclean-end\"") != std::string::npos);
    SX_REQUIRE(json.find("\"class\":\"other-fault\"") != std::string::npos);
    SX_REQUIRE(json.find("\"confidence\":\"low\"") != std::string::npos);
    const std::string markdown = FormatDiagnoseMarkdown(report);
    SX_REQUIRE(markdown.find("Unclean end") != std::string::npos);
    SX_REQUIRE(markdown.find("0x0123456789abcdef") != std::string::npos);
}

// Issue #954: a malformed marker is counted once, sets nothing present, and
// emits nothing new in JSON or Markdown.
void TestUncleanEndMarkerMalformed() {
    DiagnoseOptions options;
    options.package = "bundle";
    BootOutcome outcome;
    outcome.ran = true;
    outcome.exit_code = 0;
    ArtifactSummary artifacts;
    artifacts.boot_report =
        "{\"schema\":\"blackwall.boot-report/1\",\"exit_class\":\"clean\"}";
    artifacts.unclean_end_marker = "not a marker record at all\n";
    const DiagnoseReport report =
        BuildDiagnoseReport("", options, outcome, artifacts);
    SX_REQUIRE(!report.unclean_end.present);
    SX_REQUIRE(report.unclean_end.malformed);
    SX_REQUIRE(report.unclean_end.malformed_count == 1u);
    SX_REQUIRE(report.unclean_end.boot_id.empty());
    SX_REQUIRE(report.unclean_end.started_unix_ms == 0u);
    SX_REQUIRE(!report.unclean_end.safe_mode);
    const std::string json = FormatDiagnoseJson(report);
    SX_REQUIRE(json.find("\"unclean_end\"") == std::string::npos);
    const std::string markdown = FormatDiagnoseMarkdown(report);
    SX_REQUIRE(markdown.find("Unclean end") == std::string::npos);
}

int CallDiagnoseCommand(const std::vector<std::string>& args);

// Issue #1200: the offline diagnose entry classifies one saved run directory
// per row of the rule table, names a missing boot report and a malformed crash
// record, and refuses an empty directory.
void TestOfflineDiagnoseFromRunDirectory() {
    const std::filesystem::path base =
        std::filesystem::temp_directory_path() / "blackwall_offline_diagnose";
    auto prepare = [&base](const std::string& name) {
        const std::filesystem::path dir = base / name;
        std::error_code error;
        std::filesystem::remove_all(dir, error);
        std::filesystem::create_directories(dir, error);
        SX_REQUIRE(!error);
        return dir;
    };
    auto write = [](const std::filesystem::path& path, const std::string& text) {
        std::error_code parent_error;
        std::filesystem::create_directories(path.parent_path(), parent_error);
        SX_REQUIRE(!parent_error);
        std::ofstream out(path, std::ios::binary);
        out << text;
        out.close();
        SX_REQUIRE(out.good());
    };
    const std::string clean_report =
        "{\"schema\":\"blackwall.boot-report/1\",\"exit_class\":\"clean\","
        "\"fault_class\":\"none\",\"fault\":null,\"fault_code\":null,"
        "\"device_lost\":false,\"device_lost_reason\":\"none\"}";

    // Device removed: the boot report carries the removal flag and reason.
    {
        const std::filesystem::path dir = prepare("device_removed");
        write(dir / "boot-report.json",
              "{\"schema\":\"blackwall.boot-report/1\",\"exit_class\":\"host-fault\","
              "\"fault_class\":\"other\",\"fault\":null,\"fault_code\":null,"
              "\"device_lost\":true,\"device_lost_reason\":\"removed\"}");
        const auto result = DiagnoseFromRunDirectory(dir.generic_string());
        SX_REQUIRE(result.ok);
        SX_REQUIRE(result.report.crash_classification.matched);
        SX_REQUIRE(result.report.crash_classification.crash_class == CrashClass::DeviceRemoved);
        SX_REQUIRE(result.report.crash_classification.confidence == CrashConfidence::High);
        SX_REQUIRE(result.report.crash_classification.events.size() == 1u);
        SX_REQUIRE(result.report.crash_classification.events[0].row == 1u);
        const std::string json = FormatDiagnoseJson(result.report);
        SX_REQUIRE(json.find("\"crash_classification\":{\"class\":\"device-removed\","
                             "\"confidence\":\"high\"") != std::string::npos);
        SX_REQUIRE(FormatDiagnoseMarkdown(result.report)
                       .find("**Crash class.** `device-removed` (confidence high): "
                             "device-lost flag (reason removed)") != std::string::npos);

        // The command entry writes the same JSON and Markdown into --out.
        const std::filesystem::path out = prepare("device_removed_out");
        std::vector<std::string> args = {"blackwall", "diagnose", "--from-run",
                                         dir.generic_string(), "--out",
                                         out.generic_string()};
        std::vector<char*> argv;
        for (std::string& arg : args) argv.push_back(arg.data());
        SX_REQUIRE(RunDiagnoseCommand(static_cast<int>(argv.size()), argv.data()) == 0);
        std::ifstream in(out / "diagnose.json", std::ios::binary);
        const std::string written((std::istreambuf_iterator<char>(in)),
                                  std::istreambuf_iterator<char>());
        SX_REQUIRE(written == json + "\n");
        SX_REQUIRE(std::filesystem::exists(out / "diagnose.md"));
    }

    // Out of memory: the newest crash evidence record carries the code.
    {
        const std::filesystem::path dir = prepare("out_of_memory");
        write(dir / "boot-report.json", clean_report);
        write(dir / "dumps" / "blackwall-crash-evidence-1-100-unhandled.json",
              "{\"schema\":\"blackwall.crash-evidence/1\",\"phase\":\"unhandled\","
              "\"exception\":{\"code\":\"0xc0000017\",\"name\":\"STATUS_NO_MEMORY\"},"
              "\"fault\":{\"address_class\":\"unknown\"},\"dump_written\":false,"
              "\"frames\":[],\"switches\":[]}");
        write(dir / "dumps" / "blackwall-crash-evidence-1-200-unhandled.json",
              "{\"schema\":\"blackwall.crash-evidence/1\",\"phase\":\"unhandled\","
              "\"exception\":{\"code\":\"0xc0000017\",\"name\":\"STATUS_NO_MEMORY\"},"
              "\"fault\":{\"address_class\":\"unknown\"},\"dump_written\":false,"
              "\"frames\":[],\"switches\":[]}");
        const auto result = DiagnoseFromRunDirectory(dir.generic_string());
        SX_REQUIRE(result.ok);
        SX_REQUIRE(result.report.crash_classification.crash_class == CrashClass::OutOfMemory);
        SX_REQUIRE(result.report.crash_classification.confidence == CrashConfidence::High);
        SX_REQUIRE(result.report.crash_classification.events.size() == 1u);
        SX_REQUIRE(result.report.crash_classification.events[0].row == 4u);
        SX_REQUIRE(FormatDiagnoseMarkdown(result.report)
                       .find("`out-of-memory` (confidence high): code 0xc0000017") !=
                   std::string::npos);
    }

    // Access violation: the boot report fault code names the class.
    {
        const std::filesystem::path dir = prepare("access_violation");
        write(dir / "boot-report.json",
              "{\"schema\":\"blackwall.boot-report/1\",\"exit_class\":\"guest-fault\","
              "\"fault_class\":\"access-violation\",\"fault\":\"ACCESS_VIOLATION\","
              "\"fault_code\":\"0xC0000005\",\"device_lost\":false,"
              "\"device_lost_reason\":\"none\"}");
        const auto result = DiagnoseFromRunDirectory(dir.generic_string());
        SX_REQUIRE(result.ok);
        SX_REQUIRE(result.report.crash_classification.crash_class ==
                   CrashClass::AccessViolation);
        SX_REQUIRE(result.report.crash_classification.confidence == CrashConfidence::High);
        SX_REQUIRE(result.report.crash_classification.events.size() == 1u);
        SX_REQUIRE(result.report.crash_classification.events[0].row == 6u);
    }

    // Stall: the boot report exit class names the hang or watchdog row.
    {
        const std::filesystem::path dir = prepare("stall");
        write(dir / "boot-report.json",
              "{\"schema\":\"blackwall.boot-report/1\",\"exit_class\":\"stall\","
              "\"fault_class\":\"none\",\"fault\":null,\"fault_code\":null,"
              "\"device_lost\":false,\"device_lost_reason\":\"none\"}");
        const auto result = DiagnoseFromRunDirectory(dir.generic_string());
        SX_REQUIRE(result.ok);
        SX_REQUIRE(result.report.crash_classification.crash_class ==
                   CrashClass::HangOrWatchdog);
        SX_REQUIRE(result.report.crash_classification.confidence == CrashConfidence::High);
        SX_REQUIRE(result.report.crash_classification.evidence == "boot class stall");
        SX_REQUIRE(result.report.crash_classification.events[0].row == 8u);
    }

    // Clean exit: the offline path prints the clean-exit row the live path
    // keeps out of its report.
    {
        const std::filesystem::path dir = prepare("clean_exit");
        write(dir / "boot-report.json", clean_report);
        const auto result = DiagnoseFromRunDirectory(dir.generic_string());
        SX_REQUIRE(result.ok);
        SX_REQUIRE(result.report.crash_classification.matched);
        SX_REQUIRE(result.report.crash_classification.crash_class == CrashClass::CleanExit);
        SX_REQUIRE(result.report.crash_classification.confidence == CrashConfidence::High);
        SX_REQUIRE(result.report.crash_classification.events.size() == 1u);
        SX_REQUIRE(result.report.crash_classification.events[0].row == 12u);
        SX_REQUIRE(FormatDiagnoseJson(result.report)
                       .find("\"class\":\"clean-exit\"") != std::string::npos);
        SX_REQUIRE(FormatDiagnoseMarkdown(result.report)
                       .find("**Crash class.** `clean-exit` (confidence high)") !=
                   std::string::npos);
    }

    // The optional run-evidence record folds a device-lost flag the boot
    // report did not state.
    {
        const std::filesystem::path dir = prepare("run_evidence_flag");
        write(dir / "boot-report.json", clean_report);
        write(dir / "run-evidence.json",
              "{\"schema\":\"blackwall.playability.evidence/1\",\"title_id\":\"synthetic\","
              "\"tier\":\"60fps\",\"boot_report\":{\"exit_class\":\"clean\","
              "\"device_lost\":true,\"fault\":null}}");
        const auto result = DiagnoseFromRunDirectory(dir.generic_string());
        SX_REQUIRE(result.ok);
        SX_REQUIRE(result.report.crash_classification.crash_class == CrashClass::DeviceRemoved);
        SX_REQUIRE(result.report.crash_classification.confidence == CrashConfidence::Medium);
    }

    // Empty directory: refused with a usage exit and a named reason.
    {
        const std::filesystem::path dir = prepare("empty");
        const auto result = DiagnoseFromRunDirectory(dir.generic_string());
        SX_REQUIRE(!result.ok);
        SX_REQUIRE(result.exit_code == 2);
        SX_REQUIRE(result.error.find("holds no run artifacts") != std::string::npos);
        SX_REQUIRE(CallDiagnoseCommand({"blackwall", "diagnose", "--from-run",
                                        dir.generic_string()}) == 2);
    }

    // Missing boot report: refused with a named reason.
    {
        const std::filesystem::path dir = prepare("missing_boot_report");
        write(dir / "blackwall-unclean-end.marker",
              "schema=blackwall.unclean-end/1\n"
              "boot_id=0x0123456789abcdef\n"
              "started_unix_ms=1700000000000\n"
              "safe_mode=0\n");
        const auto result = DiagnoseFromRunDirectory(dir.generic_string());
        SX_REQUIRE(!result.ok);
        SX_REQUIRE(result.exit_code == 1);
        SX_REQUIRE(result.error == "missing boot report: boot-report.json");
        SX_REQUIRE(CallDiagnoseCommand({"blackwall", "diagnose", "--from-run",
                                        dir.generic_string()}) == 1);
    }

    // Malformed crash evidence record: refused with the file name and reason.
    {
        const std::filesystem::path dir = prepare("malformed_crash_record");
        write(dir / "boot-report.json", clean_report);
        write(dir / "crash-evidence.json", "{not json");
        const auto result = DiagnoseFromRunDirectory(dir.generic_string());
        SX_REQUIRE(!result.ok);
        SX_REQUIRE(result.exit_code == 1);
        SX_REQUIRE(result.error.find("malformed crash evidence record crash-evidence.json") !=
                   std::string::npos);
        SX_REQUIRE(CallDiagnoseCommand({"blackwall", "diagnose", "--from-run",
                                        dir.generic_string()}) == 1);
    }

    std::error_code cleanup_error;
    std::filesystem::remove_all(base, cleanup_error);
}

int CallDiagnoseCommand(const std::vector<std::string>& args) {
    std::vector<std::string> owned = args;
    std::vector<char*> argv;
    argv.reserve(owned.size());
    for (std::string& arg : owned) argv.push_back(arg.data());
    return RunDiagnoseCommand(static_cast<int>(argv.size()), argv.data());
}

// Issue #769: a malformed package drive or an empty or missing profile path is
// a usage error (exit 2), never a boot.
void TestMalformedLaunchFlagsAreUsageErrors() {
    SX_REQUIRE(CallDiagnoseCommand({"blackwall", "diagnose", "bundle", "--package-drive",
                                    "HH"}) == 2);
    SX_REQUIRE(CallDiagnoseCommand({"blackwall", "diagnose", "bundle", "--package-drive",
                                    "1"}) == 2);
    SX_REQUIRE(CallDiagnoseCommand({"blackwall", "diagnose", "bundle", "--package-drive",
                                    std::string("H:") + "\\"}) == 2);
    SX_REQUIRE(CallDiagnoseCommand({"blackwall", "diagnose", "bundle", "--package-drive",
                                    ""}) == 2);
    SX_REQUIRE(CallDiagnoseCommand({"blackwall", "diagnose", "bundle", "--package-drive",
                                    "H", "--package-drive"}) == 2);
    SX_REQUIRE(CallDiagnoseCommand({"blackwall", "diagnose", "bundle", "--profile",
                                    ""}) == 2);
    SX_REQUIRE(CallDiagnoseCommand({"blackwall", "diagnose", "bundle", "--profile"}) == 2);
    SX_REQUIRE(CallDiagnoseCommand({"blackwall", "diagnose", "bundle", "--safe-mode",
                                    "--package-drive", "HH"}) == 2);
}

// Issue #1208: a report carrying the last stage mark prints it once in the
// readable diagnose form and carries it in the JSON.
void TestBootReportLastStagePrintedOnce() {
    const char* const kBootReportGuestFaultStage =
        "{\"schema\":\"blackwall.boot-report/1\",\"runner_version\":\"0.1.0\","
        "\"exit_class\":\"guest-fault\",\"fault_class\":\"access-violation\","
        "\"fault_code\":\"0xC0000005\",\"last_stage\":\"first state\","
        "\"device_lost\":false,\"device_lost_reason\":\"none\"}";
    DiagnoseOptions options;
    options.package = "bundle";
    options.report_path = "artifacts/boot-report.json";
    BootOutcome outcome;
    outcome.ran = true;
    outcome.exit_code = static_cast<int>(0xC0000005u);
    outcome.wall_ms = 900;
    ArtifactSummary artifacts;
    artifacts.boot_report = kBootReportGuestFaultStage;
    const DiagnoseReport report = BuildDiagnoseReport("", options, outcome, artifacts);
    SX_REQUIRE(report.boot_report.present);
    SX_REQUIRE(report.boot_report.last_stage == "first state");
    const std::string json = FormatDiagnoseJson(report);
    SX_REQUIRE(json.find("\"last_stage\":\"first state\"") != std::string::npos);
    const std::string markdown = FormatDiagnoseMarkdown(report);
    SX_REQUIRE(markdown.find(", last stage `first state`") != std::string::npos);
    // Printed once: one Markdown header line carries the member.
    SX_REQUIRE(markdown.find("last stage") == markdown.rfind("last stage"));
}

// Issue #1201: a report carrying the armed environment switches prints the
// member once in the readable diagnose form and carries it in the JSON.
void TestBootReportArmedEnvSwitchesPrinted() {
    const char* const kBootReportArmedEnv =
        "{\"schema\":\"blackwall.boot-report/1\",\"runner_version\":\"0.1.0\","
        "\"exit_class\":\"clean\",\"fault_class\":\"none\",\"fault_code\":null,"
        "\"device_lost\":false,\"device_lost_reason\":\"none\","
        "\"armed_env_switches\":{\"count\":2,\"switches\":["
        "{\"name\":\"BLACKWALL_ASYNC_SUBMIT\",\"value\":\"1\"},"
        "{\"name\":\"BLACKWALL_AUDIO_EVIDENCE\",\"value\":\"set\"}]}}";
    DiagnoseOptions options;
    options.package = "bundle";
    options.report_path = "artifacts/boot-report.json";
    BootOutcome outcome;
    outcome.ran = true;
    outcome.exit_code = 0;
    outcome.wall_ms = 700;
    ArtifactSummary artifacts;
    artifacts.boot_report = kBootReportArmedEnv;
    const DiagnoseReport report = BuildDiagnoseReport("", options, outcome, artifacts);
    SX_REQUIRE(report.boot_report.present);
    SX_REQUIRE(report.boot_report.has_armed_env_switches);
    SX_REQUIRE(report.boot_report.armed_env_switches_count == 2);
    SX_REQUIRE(report.boot_report.armed_env_switches.size() == 2);
    const std::string json = FormatDiagnoseJson(report);
    SX_REQUIRE(json.find("\"armed_env_switches\":{\"count\":2,\"switches\":[") !=
               std::string::npos);
    const std::string markdown = FormatDiagnoseMarkdown(report);
    SX_REQUIRE(markdown.find(", armed env switches 2 (`BLACKWALL_ASYNC_SUBMIT=1`, "
                             "`BLACKWALL_AUDIO_EVIDENCE=set`)") != std::string::npos);
    SX_REQUIRE(markdown.find("armed env switches") == markdown.rfind("armed env switches"));
}

}  // namespace

int main() {
    TestRecordedLog();
    TestEmptyAndTimedOutLogs();
    TestFaultHostStackFromAvTrace();
    TestValidatorCallReasonHexPrefix();
    TestVerdictTimedOutWithFault();
    TestCrashEvidenceFolded();
    TestCrashEvidenceAvTraceAndDred();
    TestStalledCompileLines();
    TestFrameStallExitCodeClassified();
    TestCrashClassificationRuleTable();
    TestCrashClassificationMultipleEvents();
    TestCrashClassificationInDiagnose();
    TestSilentAudioFallbackFinding();

    TestBootLaunchFlags();
    TestBootReportInput();
    TestBootReportLastStagePrintedOnce();
    TestBootReportArmedEnvSwitchesPrinted();
    TestUncleanEndMarkerSwitchUnset();
    TestUncleanEndMarkerMissing();
    TestUncleanEndMarkerValid();
    TestUncleanEndMarkerMalformed();
    TestOfflineDiagnoseFromRunDirectory();
    TestMalformedLaunchFlagsAreUsageErrors();
    return 0;
}
