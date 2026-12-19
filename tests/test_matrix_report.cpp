// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #424: the matrix command's planning, aggregation and result diffing.
//
// The test feeds recorded child output - the shim's present trace, the
// first-chance fault block, the crash report and a skipped assertion trap -
// and holds the comparison table and the diff against them. Nothing is booted,
// no device is opened and no guest image is read: the planning and the diff
// are pure functions of the configuration, the outcome and the log text.

#include "blackwall/runtime/matrix_report.h"

#include "blackwall/runtime/diag_mcp.h"
#include "sx_check.h"

#include <string>
#include <vector>

namespace {

using blackwall::diag::Json;
using blackwall::runtime::BoundedBootOutcome;
using blackwall::matrix::BaselineId;
using blackwall::matrix::BuildMatrixBootArgs;
using blackwall::matrix::BuildMatrixRunResult;
using blackwall::matrix::DiffMatrixResults;
using blackwall::matrix::FormatMatrixJson;
using blackwall::matrix::FormatMatrixText;
using blackwall::matrix::MatrixBootReportPath;
using blackwall::matrix::MatrixConfig;
using blackwall::matrix::MatrixDiff;
using blackwall::matrix::MatrixOptions;
using blackwall::matrix::MatrixRunResult;
using blackwall::matrix::PlanMatrixConfigs;
using blackwall::matrix::RunMatrixCommand;
using blackwall::matrix::SelectMatrixConfigs;

using BootOutcome = BoundedBootOutcome;

MatrixConfig ConfigById(const std::vector<MatrixConfig>& configs, const std::string& id) {
    for (const MatrixConfig& config : configs) {
        if (config.id == id) return config;
    }
    SX_REQUIRE(false);
    return MatrixConfig{};
}

const MatrixDiff& DiffById(const std::vector<MatrixDiff>& diffs, const std::string& id) {
    for (const MatrixDiff& diff : diffs) {
        if (diff.id == id) return diff;
    }
    SX_REQUIRE(false);
    return diffs.front();
}

const MatrixRunResult& ResultById(const std::vector<MatrixRunResult>& results,
                                  const std::string& id) {
    for (const MatrixRunResult& result : results) {
        if (result.config.id == id) return result;
    }
    SX_REQUIRE(false);
    return results.front();
}

bool HasField(const MatrixDiff& diff, const char* field) {
    for (const std::string& name : diff.changed_fields) {
        if (name == field) return true;
    }
    return false;
}

std::string TextField(const Json& object, const char* key) {
    const Json* field = object.Find(key);
    return field == nullptr ? std::string() : field->text;
}

bool BoolField(const Json& object, const char* key) {
    const Json* field = object.Find(key);
    return field != nullptr && field->boolean;
}

double NumberField(const Json& object, const char* key) {
    const Json* field = object.Find(key);
    return field == nullptr ? 0.0 : field->number;
}

// The recorded logs are generic blocks in the exact text the runner and its
// shims write; none of them names a title, a package or a real guest offset.
const char* const kFaultAtFirstPresent =
    "[Blackwall][d3d12_xs] Queue::PresentX(#1, q=0x1, src=0x2, planes=1, draws=1/0, clears=1, "
    "setRT=1) -> S_OK\n"
    "[Blackwall][av-trace] first-chance 0xC0000005 at 0x140020040 params=2 p0=0x1 p1=0x0 "
    "rip=0x140020040\n"
    "[Blackwall][av-trace]   [00] blackwall.exe+0x1000\n"
    "[Blackwall][crash] in-process guest entry\n"
    "  ACCESS_VIOLATION (0xC0000005) at 0x0000000140020040\n"
    "  #0 0x0000000140020040 guest.dll+0x20040 entry+0x4 (guest)\n"
    "  #1 0x00007ff6a1b41002 blackwall.exe+0x1002\n";

const char* const kCleanTwoFrames =
    "[Blackwall][d3d12_xs] Queue::PresentX(#1, q=0x1, src=0x2, planes=1, draws=1/0, clears=1, "
    "setRT=1) -> S_OK\n"
    "[Blackwall][d3d12_xs] Queue::PresentX(#2, q=0x1, src=0x2, planes=1, draws=1/0, clears=1, "
    "setRT=1) -> S_OK\n";

const char* const kTrapThenFastFail =
    "[Blackwall][d3d12_xs] Queue::PresentX(#1, q=0x1, src=0x2, planes=1) -> S_OK\n"
    "[Blackwall][d3d12_xs] Queue::PresentX(#2, q=0x1, src=0x2, planes=1) -> S_OK\n"
    "[Blackwall][d3d12_xs] Queue::PresentX(#3, q=0x1, src=0x2, planes=1) -> S_OK\n"
    "[Blackwall][guest-int3] skipped assertion trap at guest rva=0x1F40\n"
    "[Blackwall][av-trace] first-chance 0xC0000409 at 0x140001000 params=0 p0=0x0 p1=0x0 "
    "rip=0x140001000\n";

void TestPlan() {
    const std::vector<MatrixConfig> plan = PlanMatrixConfigs();
    SX_REQUIRE(plan.size() == 6);
    SX_REQUIRE(plan[0].id == "baseline");
    SX_REQUIRE(plan[1].id == "warp");
    SX_REQUIRE(plan[2].id == "vulkan");
    SX_REQUIRE(plan[3].id == "skip-bink");
    SX_REQUIRE(plan[4].id == "xaudio2-silent");
    SX_REQUIRE(plan[5].id == "gpu-skip-dispatch");

    // The baseline carries no toggle at all.
    SX_REQUIRE(!plan[0].prefer_warp && !plan[0].vulkan && plan[0].env.empty());
    SX_REQUIRE(plan[0].toggle == "(none)");

    // WARP and Vulkan are boot flags; each names its own switch.
    SX_REQUIRE(plan[1].prefer_warp && !plan[1].vulkan && plan[1].env.empty());
    SX_REQUIRE(plan[1].toggle == "--warp");
    SX_REQUIRE(!plan[2].prefer_warp && plan[2].vulkan && plan[2].env.empty());
    SX_REQUIRE(plan[2].toggle == "--vulkan");

    // The three environment switches are exactly the ones the shims answer.
    SX_REQUIRE(plan[3].env.size() == 1);
    SX_REQUIRE(plan[3].env[0].first == "BLACKWALL_SKIP_BINK");
    SX_REQUIRE(plan[3].env[0].second == "1");
    SX_REQUIRE(plan[4].env.size() == 1);
    SX_REQUIRE(plan[4].env[0].first == "BLACKWALL_XAUDIO2_SILENT");
    SX_REQUIRE(plan[4].env[0].second == "1");
    SX_REQUIRE(plan[5].env.size() == 1);
    SX_REQUIRE(plan[5].env[0].first == "BLACKWALL_GPU_SKIP_DISPATCH");
    SX_REQUIRE(plan[5].env[0].second == "1");
    for (size_t i = 3; i < plan.size(); ++i) {
        SX_REQUIRE(!plan[i].prefer_warp && !plan[i].vulkan);
        SX_REQUIRE(plan[i].toggle == plan[i].env[0].first + "=" + plan[i].env[0].second);
    }
}

void TestSelectConfigs() {
    std::vector<MatrixConfig> selected;
    SX_REQUIRE(SelectMatrixConfigs({}, &selected));
    SX_REQUIRE(selected.size() == 6);

    // A subset keeps the plan's order, whatever order the ids were given in.
    SX_REQUIRE(SelectMatrixConfigs({"skip-bink", "warp"}, &selected));
    SX_REQUIRE(selected.size() == 2);
    SX_REQUIRE(selected[0].id == "warp");
    SX_REQUIRE(selected[1].id == "skip-bink");

    // An unknown id is refused and leaves nothing selected.
    SX_REQUIRE(!SelectMatrixConfigs({"warp", "not-a-toggle"}, &selected));
    SX_REQUIRE(selected.empty());
}

void TestBootArgs() {
    const std::vector<MatrixConfig> plan = PlanMatrixConfigs();
    MatrixOptions options;
    options.package = "bundle";
    options.frames = 7;

    const std::vector<std::string> baseline =
        BuildMatrixBootArgs(options, ConfigById(plan, "baseline"));
    SX_REQUIRE(baseline.size() == 11);
    SX_REQUIRE(baseline[0] == "boot");
    SX_REQUIRE(baseline[1] == "bundle");
    SX_REQUIRE(baseline[2] == "--headless");
    SX_REQUIRE(baseline[3] == "--in-process");
    SX_REQUIRE(baseline[4] == "--gpu");
    SX_REQUIRE(baseline[9] == "--frames");
    SX_REQUIRE(baseline[10] == "7");
    bool saw_boot_trace = false;
    bool saw_trace = false;
    for (const std::string& arg : baseline) {
        if (arg == "--boot-trace") saw_boot_trace = true;
        if (arg == "--trace") saw_trace = true;
        if (arg.compare(0, 14, "BLACKWALL_SKIP") == 0) SX_REQUIRE(false);
    }
    SX_REQUIRE(saw_boot_trace);
    SX_REQUIRE(saw_trace);

    const std::vector<std::string> warp = BuildMatrixBootArgs(options, ConfigById(plan, "warp"));
    SX_REQUIRE(warp[4] == "--warp");
    bool saw_gpu = false;
    for (const std::string& arg : warp) {
        if (arg == "--gpu") saw_gpu = true;
    }
    SX_REQUIRE(!saw_gpu);

    const std::vector<std::string> vulkan =
        BuildMatrixBootArgs(options, ConfigById(plan, "vulkan"));
    SX_REQUIRE(vulkan[4] == "--vulkan");
    saw_gpu = false;
    for (const std::string& arg : vulkan) {
        if (arg == "--gpu") saw_gpu = true;
    }
    SX_REQUIRE(!saw_gpu);

    // An environment toggle changes the child's environment only; the boot
    // arguments stay the baseline's.
    const std::vector<std::string> skip_bink =
        BuildMatrixBootArgs(options, ConfigById(plan, "skip-bink"));
    SX_REQUIRE(skip_bink == baseline);

    // Issue #769: safe mode, a title profile and a package drive are appended
    // after the frame budget for every configuration; unset flags append nothing.
    MatrixOptions flagged;
    flagged.package = "bundle";
    flagged.frames = 7;
    flagged.safe_mode = true;
    flagged.profile_path = "profiles/demo.json";
    flagged.package_drive = "H";
    const std::vector<std::string> flagged_baseline =
        BuildMatrixBootArgs(flagged, ConfigById(plan, "baseline"));
    SX_REQUIRE(flagged_baseline.size() == 16);
    SX_REQUIRE(flagged_baseline[9] == "--frames");
    SX_REQUIRE(flagged_baseline[10] == "7");
    SX_REQUIRE(flagged_baseline[11] == "--safe-mode");
    SX_REQUIRE(flagged_baseline[12] == "--profile");
    SX_REQUIRE(flagged_baseline[13] == "profiles/demo.json");
    SX_REQUIRE(flagged_baseline[14] == "--package-drive");
    SX_REQUIRE(flagged_baseline[15] == "H");
    const std::vector<std::string> flagged_warp =
        BuildMatrixBootArgs(flagged, ConfigById(plan, "warp"));
    SX_REQUIRE(flagged_warp[4] == "--warp");
    SX_REQUIRE(flagged_warp.size() == flagged_baseline.size());
    for (size_t i = 11; i < flagged_baseline.size(); ++i) {
        SX_REQUIRE(flagged_warp[i] == flagged_baseline[i]);
    }
    const std::vector<std::string> flagged_env =
        BuildMatrixBootArgs(flagged, ConfigById(plan, "skip-bink"));
    SX_REQUIRE(flagged_env == flagged_baseline);
}

void TestResultFromRecordedLogs() {
    const std::vector<MatrixConfig> plan = PlanMatrixConfigs();
    MatrixOptions options;
    options.package = "bundle";

    // Baseline: the first present ran, then a terminating access violation with
    // the guest RVA the crash report printed.
    BootOutcome fault_boot;
    fault_boot.ran = true;
    fault_boot.exit_code = static_cast<int>(0xC0000005u);
    fault_boot.wall_ms = 4200;
    fault_boot.log_path = "baseline/boot.log";
    const MatrixRunResult baseline = BuildMatrixRunResult(
        ConfigById(plan, "baseline"), options, fault_boot, kFaultAtFirstPresent);
    SX_REQUIRE(baseline.failure_kind == "fault");
    SX_REQUIRE(baseline.fault_name == "ACCESS_VIOLATION");
    SX_REQUIRE(baseline.fault_code == "0xc0000005");
    SX_REQUIRE(baseline.fault_rva == "0x20040");
    SX_REQUIRE(baseline.trap_rva.empty());
    SX_REQUIRE(baseline.frames_rendered == 1);
    SX_REQUIRE(baseline.verdict.find("ACCESS_VIOLATION") != std::string::npos);
    SX_REQUIRE(baseline.verdict.find("guest 0x20040") != std::string::npos);

    // WARP: two presents and a clean exit.
    BootOutcome clean_boot;
    clean_boot.ran = true;
    clean_boot.exit_code = 0;
    clean_boot.wall_ms = 900;
    clean_boot.log_path = "warp/boot.log";
    const MatrixRunResult clean =
        BuildMatrixRunResult(ConfigById(plan, "warp"), options, clean_boot, kCleanTwoFrames);
    SX_REQUIRE(clean.failure_kind == "clean");
    SX_REQUIRE(clean.fault_name.empty());
    SX_REQUIRE(clean.fault_code.empty());
    SX_REQUIRE(clean.fault_rva.empty());
    SX_REQUIRE(clean.frames_rendered == 2);
    SX_REQUIRE(clean.verdict.find("exit code 0") != std::string::npos);

    // A skipped assertion trap and a fast-fail: the trap RVA and the fault RVA
    // are distinct, and the three presents are counted.
    BootOutcome trap_boot;
    trap_boot.ran = true;
    trap_boot.exit_code = static_cast<int>(0xC0000409u);
    trap_boot.wall_ms = 3100;
    trap_boot.log_path = "skip-bink/boot.log";
    const MatrixRunResult trap = BuildMatrixRunResult(ConfigById(plan, "skip-bink"), options,
                                                      trap_boot, kTrapThenFastFail);
    SX_REQUIRE(trap.failure_kind == "fault");
    SX_REQUIRE(trap.fault_name == "FAST_FAIL");
    SX_REQUIRE(trap.fault_code == "0xc0000409");
    SX_REQUIRE(trap.fault_rva == "0x1000");
    SX_REQUIRE(trap.trap_rva == "0x1f40");
    SX_REQUIRE(trap.frames_rendered == 3);

    // A configuration whose child never started is named as such.
    BootOutcome unstarted;
    unstarted.wall_ms = 0;
    const MatrixRunResult not_started =
        BuildMatrixRunResult(ConfigById(plan, "xaudio2-silent"), options, unstarted, "");
    SX_REQUIRE(not_started.failure_kind == "not-started");
    SX_REQUIRE(not_started.frames_rendered == 0);
    SX_REQUIRE(not_started.fault_rva.empty());

    // A non-zero exit with no fatal first-chance is an exit, not a fault.
    BootOutcome exit_boot;
    exit_boot.ran = true;
    exit_boot.exit_code = 5;
    exit_boot.wall_ms = 150;
    exit_boot.log_path = "gpu-skip-dispatch/boot.log";
    const MatrixRunResult nonzero = BuildMatrixRunResult(
        ConfigById(plan, "gpu-skip-dispatch"), options, exit_boot, kCleanTwoFrames);
    SX_REQUIRE(nonzero.failure_kind == "exit-nonzero");
    SX_REQUIRE(nonzero.fault_name.empty());
    SX_REQUIRE(nonzero.frames_rendered == 2);

    // A timeout with no fault recorded is a timeout.
    BootOutcome timeout_boot;
    timeout_boot.ran = true;
    timeout_boot.timed_out = true;
    timeout_boot.wall_ms = 120000;
    timeout_boot.log_path = "timeout/boot.log";
    const MatrixRunResult timed_out = BuildMatrixRunResult(
        ConfigById(plan, "vulkan"), options, timeout_boot, kCleanTwoFrames);
    SX_REQUIRE(timed_out.failure_kind == "timeout");
    SX_REQUIRE(timed_out.frames_rendered == 2);
}

std::vector<MatrixRunResult> BuildRecordedResults() {
    const std::vector<MatrixConfig> plan = PlanMatrixConfigs();
    MatrixOptions options;
    options.package = "bundle";
    std::vector<MatrixRunResult> results;

    BootOutcome fault_boot;
    fault_boot.ran = true;
    fault_boot.exit_code = static_cast<int>(0xC0000005u);
    fault_boot.wall_ms = 4200;
    fault_boot.log_path = "baseline/boot.log";
    results.push_back(BuildMatrixRunResult(ConfigById(plan, "baseline"), options, fault_boot,
                                           kFaultAtFirstPresent));

    BootOutcome clean_boot;
    clean_boot.ran = true;
    clean_boot.exit_code = 0;
    clean_boot.wall_ms = 900;
    clean_boot.log_path = "warp/boot.log";
    results.push_back(
        BuildMatrixRunResult(ConfigById(plan, "warp"), options, clean_boot, kCleanTwoFrames));

    // The same fault at the same RVA as the baseline: nothing changed.
    results.push_back(BuildMatrixRunResult(ConfigById(plan, "vulkan"), options, fault_boot,
                                           kFaultAtFirstPresent));

    BootOutcome trap_boot;
    trap_boot.ran = true;
    trap_boot.exit_code = static_cast<int>(0xC0000409u);
    trap_boot.wall_ms = 3100;
    trap_boot.log_path = "skip-bink/boot.log";
    results.push_back(BuildMatrixRunResult(ConfigById(plan, "skip-bink"), options, trap_boot,
                                           kTrapThenFastFail));

    BootOutcome unstarted;
    results.push_back(BuildMatrixRunResult(ConfigById(plan, "xaudio2-silent"), options, unstarted,
                                           ""));

    // The baseline fault again, but one configuration of it also timed out.
    BootOutcome timed_fault = fault_boot;
    timed_fault.timed_out = true;
    timed_fault.log_path = "gpu-skip-dispatch/boot.log";
    results.push_back(BuildMatrixRunResult(ConfigById(plan, "gpu-skip-dispatch"), options,
                                           timed_fault, kFaultAtFirstPresent));

    // A configuration that gets further before the same fault: progress only.
    MatrixRunResult deeper = results.front();
    deeper.config = MatrixConfig{"progress-only", "(synthetic)", false, false, {}};
    deeper.frames_rendered = 4;
    results.push_back(deeper);
    return results;
}

void TestDiff() {
    const std::vector<MatrixRunResult> results = BuildRecordedResults();
    const std::vector<MatrixDiff> diffs = DiffMatrixResults(results);
    SX_REQUIRE(diffs.size() == results.size());
    SX_REQUIRE(BaselineId(results) == "baseline");

    // The baseline is the reference and diffs against nothing.
    const MatrixDiff& baseline = DiffById(diffs, "baseline");
    SX_REQUIRE(!baseline.changes_failure_mode);
    SX_REQUIRE(baseline.changed_fields.empty());
    SX_REQUIRE(!baseline.changes_progress);
    SX_REQUIRE(baseline.frames_delta == 0);
    SX_REQUIRE(baseline.summary == "baseline");

    // WARP turns the same boot into a clean run: the mode, the exit code and
    // the fault fields all moved, and progress rose by one frame.
    const MatrixDiff& warp = DiffById(diffs, "warp");
    SX_REQUIRE(warp.changes_failure_mode);
    SX_REQUIRE(HasField(warp, "failure_kind"));
    SX_REQUIRE(HasField(warp, "exit_code"));
    SX_REQUIRE(HasField(warp, "fault_code"));
    SX_REQUIRE(HasField(warp, "fault_rva"));
    SX_REQUIRE(!HasField(warp, "timed_out"));
    SX_REQUIRE(!HasField(warp, "trap_rva"));
    SX_REQUIRE(warp.changes_progress);
    SX_REQUIRE(warp.frames_delta == 1);
    SX_REQUIRE(warp.summary.find("failure_mode fault -> clean") != std::string::npos);
    SX_REQUIRE(warp.summary.find("frames_rendered 1 -> 2") != std::string::npos);

    // The same fault at the same RVA is no change at all.
    const MatrixDiff& vulkan = DiffById(diffs, "vulkan");
    SX_REQUIRE(!vulkan.changes_failure_mode);
    SX_REQUIRE(vulkan.changed_fields.empty());
    SX_REQUIRE(!vulkan.changes_progress);
    SX_REQUIRE(vulkan.frames_delta == 0);
    SX_REQUIRE(vulkan.summary == "same failure mode and progress");

    // A different fault code and RVA, plus a trap RVA the baseline had not.
    const MatrixDiff& skip_bink = DiffById(diffs, "skip-bink");
    SX_REQUIRE(skip_bink.changes_failure_mode);
    SX_REQUIRE(skip_bink.changed_fields.size() == 4);
    SX_REQUIRE(HasField(skip_bink, "exit_code"));
    SX_REQUIRE(HasField(skip_bink, "fault_code"));
    SX_REQUIRE(HasField(skip_bink, "fault_rva"));
    SX_REQUIRE(HasField(skip_bink, "trap_rva"));
    SX_REQUIRE(!HasField(skip_bink, "failure_kind"));
    SX_REQUIRE(skip_bink.frames_delta == 2);
    SX_REQUIRE(skip_bink.summary.find("trap_rva - -> 0x1f40") != std::string::npos);

    // A configuration that never started differs in the mode and the fields.
    const MatrixDiff& silent = DiffById(diffs, "xaudio2-silent");
    SX_REQUIRE(silent.changes_failure_mode);
    SX_REQUIRE(HasField(silent, "failure_kind"));
    SX_REQUIRE(silent.frames_delta == -1);

    // A bounded boot that timed out around the same fault changes the mode via
    // the timed-out bit alone, even with the same fault fields.
    const MatrixDiff& dispatch = DiffById(diffs, "gpu-skip-dispatch");
    SX_REQUIRE(dispatch.changes_failure_mode);
    SX_REQUIRE(dispatch.changed_fields.size() == 1);
    SX_REQUIRE(HasField(dispatch, "timed_out"));
    SX_REQUIRE(!dispatch.changes_progress);

    // Getting further before the same fault is progress, not a new failure mode.
    const MatrixDiff& deeper = DiffById(diffs, "progress-only");
    SX_REQUIRE(!deeper.changes_failure_mode);
    SX_REQUIRE(deeper.changed_fields.empty());
    SX_REQUIRE(deeper.changes_progress);
    SX_REQUIRE(deeper.frames_delta == 3);
    SX_REQUIRE(deeper.summary == "frames_rendered 1 -> 4");
}

void TestFormatJsonAndText() {
    const std::vector<MatrixRunResult> results = BuildRecordedResults();
    const std::vector<MatrixDiff> diffs = DiffMatrixResults(results);
    MatrixOptions options;
    options.package = "bundle";
    options.timeout_seconds = 45;
    options.sample_interval_ms = 500;
    options.frames = 2;

    const std::string json_text = FormatMatrixJson(options, results, diffs);
    Json document;
    std::string error;
    SX_REQUIRE(Json::Parse(json_text, &document, &error));
    SX_REQUIRE(TextField(document, "schema") == "blackwall.matrix/1");
    SX_REQUIRE(TextField(document, "package") == "bundle");
    SX_REQUIRE(NumberField(document, "timeout_seconds") == 45.0);
    SX_REQUIRE(NumberField(document, "sample_interval_ms") == 500.0);
    SX_REQUIRE(NumberField(document, "frames") == 2.0);
    SX_REQUIRE(TextField(document, "baseline") == "baseline");

    const Json* configs = document.Find("configs");
    SX_REQUIRE(configs != nullptr && configs->type == Json::Type::kArray);
    SX_REQUIRE(configs->array.size() == results.size());
    const Json& baseline = configs->array.front();
    SX_REQUIRE(TextField(baseline, "id") == "baseline");
    SX_REQUIRE(TextField(baseline, "toggle") == "(none)");
    SX_REQUIRE(TextField(baseline, "failure_mode") == "fault");
    SX_REQUIRE(NumberField(baseline, "frames_rendered") == 1.0);
    SX_REQUIRE(TextField(baseline, "trap_rva").empty());
    const Json* fault = baseline.Find("fault");
    SX_REQUIRE(fault != nullptr);
    SX_REQUIRE(TextField(*fault, "name") == "ACCESS_VIOLATION");
    SX_REQUIRE(TextField(*fault, "code") == "0xc0000005");
    SX_REQUIRE(TextField(*fault, "rva") == "0x20040");
    const Json* boot = baseline.Find("boot");
    SX_REQUIRE(boot != nullptr);
    SX_REQUIRE(BoolField(*boot, "ran"));
    SX_REQUIRE(!BoolField(*boot, "timed_out"));
    SX_REQUIRE(NumberField(*boot, "exit_code") ==
               static_cast<double>(static_cast<int>(0xC0000005u)));
    SX_REQUIRE(NumberField(*boot, "wall_ms") == 4200.0);
    SX_REQUIRE(TextField(*boot, "log_path") == "baseline/boot.log");

    // The skip-bink row carries its environment toggle and its trap RVA.
    const Json& skip_bink = configs->array[3];
    SX_REQUIRE(TextField(skip_bink, "id") == "skip-bink");
    const Json* env = skip_bink.Find("env");
    SX_REQUIRE(env != nullptr && TextField(*env, "BLACKWALL_SKIP_BINK") == "1");
    SX_REQUIRE(TextField(skip_bink, "trap_rva") == "0x1f40");
    SX_REQUIRE(NumberField(skip_bink, "frames_rendered") == 3.0);

    const Json* diff_rows = document.Find("diff");
    SX_REQUIRE(diff_rows != nullptr && diff_rows->array.size() == diffs.size());
    const Json& warp_diff = diff_rows->array[1];
    SX_REQUIRE(TextField(warp_diff, "id") == "warp");
    SX_REQUIRE(BoolField(warp_diff, "changes_failure_mode"));
    const Json* changed = warp_diff.Find("changed_fields");
    SX_REQUIRE(changed != nullptr && !changed->array.empty());
    SX_REQUIRE(BoolField(warp_diff, "changes_progress"));
    SX_REQUIRE(NumberField(warp_diff, "frames_delta") == 1.0);

    const Json* failure_toggles = document.Find("failure_mode_changing_toggles");
    SX_REQUIRE(failure_toggles != nullptr && failure_toggles->array.size() == 4);
    bool listed_skip_bink = false;
    bool listed_vulkan = false;
    for (const Json& entry : failure_toggles->array) {
        if (entry.text == "skip-bink") listed_skip_bink = true;
        if (entry.text == "vulkan") listed_vulkan = true;
    }
    SX_REQUIRE(listed_skip_bink);
    SX_REQUIRE(!listed_vulkan);
    const Json* progress_toggles = document.Find("progress_changing_toggles");
    SX_REQUIRE(progress_toggles != nullptr && progress_toggles->array.size() == 1);
    SX_REQUIRE(progress_toggles->array.front().text == "progress-only");

    const std::string text = FormatMatrixText(options, results, diffs);
    SX_REQUIRE(text.find("Blackwall subsystem isolation matrix") == 0);
    SX_REQUIRE(!text.empty() && text.back() != '\n');
    SX_REQUIRE(text.find("package: bundle") != std::string::npos);
    SX_REQUIRE(text.find("timeout: 45 s per configuration") != std::string::npos);
    SX_REQUIRE(text.find("| config | toggle | exit code | timed out | wall ms | frames | "
                         "failure mode | fault | fault rva | trap rva | vs baseline |") !=
               std::string::npos);
    SX_REQUIRE(text.find("| baseline | (none) | 0xc0000005 | no | 4200 | 1 | fault | "
                         "ACCESS_VIOLATION (0xc0000005) | 0x20040 | - | baseline |") !=
               std::string::npos);
    SX_REQUIRE(text.find("| warp | --warp | 0 | no | 900 | 2 | clean | - | - | - |") !=
               std::string::npos);
    SX_REQUIRE(text.find("| skip-bink | BLACKWALL_SKIP_BINK=1 |") != std::string::npos);
    SX_REQUIRE(text.find("0x1f40") != std::string::npos);
    SX_REQUIRE(text.find("Toggles that change the failure mode: warp, skip-bink, "
                         "xaudio2-silent, gpu-skip-dispatch") != std::string::npos);
    SX_REQUIRE(text.find("Toggles that change frames rendered only: progress-only (1 -> 4)") !=
               std::string::npos);

    // Issue #769: the resolved launch flags are carried in the JSON and the
    // text header, with their defaults when no flag was given.
    const Json* boot_flags = document.Find("boot_flags");
    SX_REQUIRE(boot_flags != nullptr && boot_flags->type == Json::Type::kObject);
    const Json* safe_mode = boot_flags->Find("safe_mode");
    SX_REQUIRE(safe_mode != nullptr && safe_mode->type == Json::Type::kBool);
    SX_REQUIRE(!safe_mode->boolean);
    SX_REQUIRE(TextField(*boot_flags, "profile").empty());
    SX_REQUIRE(TextField(*boot_flags, "package_drive").empty());
    SX_REQUIRE(NumberField(*boot_flags, "frames") == 2.0);
    SX_REQUIRE(text.find("boot flags: safe mode no, profile -, package drive -, frames 2") !=
               std::string::npos);

    MatrixOptions flagged;
    flagged.package = "bundle";
    flagged.timeout_seconds = 45;
    flagged.sample_interval_ms = 500;
    flagged.frames = 2;
    flagged.safe_mode = true;
    flagged.profile_path = "profiles/demo.json";
    flagged.package_drive = "H";
    const std::string flagged_json = FormatMatrixJson(flagged, results, diffs);
    Json flagged_document;
    SX_REQUIRE(Json::Parse(flagged_json, &flagged_document, &error));
    const Json* flagged_flags = flagged_document.Find("boot_flags");
    SX_REQUIRE(flagged_flags != nullptr && flagged_flags->type == Json::Type::kObject);
    const Json* flagged_safe = flagged_flags->Find("safe_mode");
    SX_REQUIRE(flagged_safe != nullptr && flagged_safe->type == Json::Type::kBool);
    SX_REQUIRE(flagged_safe->boolean);
    SX_REQUIRE(TextField(*flagged_flags, "profile") == "profiles/demo.json");
    SX_REQUIRE(TextField(*flagged_flags, "package_drive") == "H");
    SX_REQUIRE(NumberField(*flagged_flags, "frames") == 2.0);
    const std::string flagged_text = FormatMatrixText(flagged, results, diffs);
    SX_REQUIRE(flagged_text.find("boot flags: safe mode yes, profile profiles/demo.json, "
                                 "package drive H, frames 2") != std::string::npos);
}

// Issue #848: once the run names an artifact directory, every configuration's
// bounded boot is given its own --report path beside its artifacts; without
// one the argument list is the one it always built.
void TestBootReportArgument() {
    const std::vector<MatrixConfig> plan = PlanMatrixConfigs();
    MatrixOptions options;
    options.package = "bundle";
    options.frames = 7;

    SX_REQUIRE(MatrixBootReportPath(options, ConfigById(plan, "baseline")).empty());
    const std::vector<std::string> plain =
        BuildMatrixBootArgs(options, ConfigById(plan, "baseline"));
    SX_REQUIRE(plain.size() == 11);
    for (const std::string& arg : plain) SX_REQUIRE(arg != "--report");

    options.output_dir = "artifacts";
    SX_REQUIRE(MatrixBootReportPath(options, ConfigById(plan, "baseline")) ==
               "artifacts/baseline/boot-report.json");
    SX_REQUIRE(MatrixBootReportPath(options, ConfigById(plan, "warp")) ==
               "artifacts/warp/boot-report.json");

    const std::vector<std::string> baseline =
        BuildMatrixBootArgs(options, ConfigById(plan, "baseline"));
    SX_REQUIRE(baseline.size() == 13);
    SX_REQUIRE(baseline[11] == "--report");
    SX_REQUIRE(baseline[12] == "artifacts/baseline/boot-report.json");

    const std::vector<std::string> warp = BuildMatrixBootArgs(options, ConfigById(plan, "warp"));
    SX_REQUIRE(warp.size() == 13);
    SX_REQUIRE(warp[4] == "--warp");
    SX_REQUIRE(warp[11] == "--report");
    SX_REQUIRE(warp[12] == "artifacts/warp/boot-report.json");

    const std::vector<std::string> skip_bink =
        BuildMatrixBootArgs(options, ConfigById(plan, "skip-bink"));
    SX_REQUIRE(skip_bink.size() == 13);
    SX_REQUIRE(skip_bink[11] == "--report");
    SX_REQUIRE(skip_bink[12] == "artifacts/skip-bink/boot-report.json");

    // The launch flags stay ahead of the report pair.
    MatrixOptions flagged = options;
    flagged.safe_mode = true;
    const std::vector<std::string> flagged_base =
        BuildMatrixBootArgs(flagged, ConfigById(plan, "baseline"));
    SX_REQUIRE(flagged_base.size() == 14);
    SX_REQUIRE(flagged_base[11] == "--safe-mode");
    SX_REQUIRE(flagged_base[12] == "--report");
    SX_REQUIRE(flagged_base[13] == "artifacts/baseline/boot-report.json");
}

int CallMatrixCommand(const std::vector<std::string>& args) {
    std::vector<std::string> owned = args;
    std::vector<char*> argv;
    argv.reserve(owned.size());
    for (std::string& arg : owned) argv.push_back(arg.data());
    return RunMatrixCommand(static_cast<int>(argv.size()), argv.data());
}

// Issue #769: a malformed package drive or an empty or missing profile path is
// a usage error (exit 2), never a boot.
void TestMalformedLaunchFlagsAreUsageErrors() {
    SX_REQUIRE(CallMatrixCommand({"blackwall", "matrix", "bundle", "--package-drive",
                                  "HH"}) == 2);
    SX_REQUIRE(CallMatrixCommand({"blackwall", "matrix", "bundle", "--package-drive",
                                  "1"}) == 2);
    SX_REQUIRE(CallMatrixCommand({"blackwall", "matrix", "bundle", "--package-drive",
                                  ""}) == 2);
    SX_REQUIRE(CallMatrixCommand({"blackwall", "matrix", "bundle", "--package-drive"}) == 2);
    SX_REQUIRE(CallMatrixCommand({"blackwall", "matrix", "bundle", "--profile", ""}) == 2);
    SX_REQUIRE(CallMatrixCommand({"blackwall", "matrix", "bundle", "--profile"}) == 2);
    SX_REQUIRE(CallMatrixCommand({"blackwall", "matrix", "bundle", "--safe-mode",
                                  "--package-drive", "HH"}) == 2);
}

}  // namespace

int main() {
    TestPlan();
    TestSelectConfigs();
    TestBootArgs();
    TestBootReportArgument();
    TestResultFromRecordedLogs();
    TestDiff();
    TestFormatJsonAndText();
    TestMalformedLaunchFlagsAreUsageErrors();
    return 0;
}
