// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #620: the input evidence record and its GameInput shim producer.
//
// The checks here drive the real GameInput shim through its scripted C reading
// path and through the COM reading the synthetic Gen9 title uses, publish
// presented frames into the shared counter, and judge the
// `blackwall.input-evidence/1` document the module formats: counts that match
// the scripted events, a change frame stamped from the present counter, a
// bounded change-event ring, zero latency samples when nothing changed, the
// `present` boolean that tells a connected device from none, and the document
// accepted as the playability record's `input` member.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "blackwall/bench/playability.h"
#include "blackwall/input/gameinput_abi.h"
#include "blackwall/input/input_evidence.h"
#include "blackwall/runtime/diag_mcp.h"
#include "sx_check.h"

namespace {

using blackwall::input::FormatInputEvidenceJson;
using blackwall::input::InputEvidenceNotePresentedFrame;
using blackwall::input::InputEvidenceBeginRun;
using blackwall::input::InputEvidenceSnapshot;
using blackwall::input::InputKind;
using blackwall::input::InputKindCounts;
using blackwall::input::SnapshotInputEvidence;
using blackwall::input::kInputEvidenceChangeRingCapacity;
using blackwall::input::kInputEvidenceNoFrame;
using blackwall::input::kInputEvidenceSchema;
using blackwall::input::kInputEvidenceSwitchName;

#if defined(_WIN32)
#define GI_CALL __stdcall
#else
#define GI_CALL
#endif

template <typename... Args>
intptr_t Call(void* object, int slot, Args... args) {
    void** vtable = *reinterpret_cast<void***>(object);
    using Fn = intptr_t (GI_CALL*)(void*, Args...);
    return reinterpret_cast<Fn>(vtable[slot])(object, args...);
}

double Number(const blackwall::diag::Json& object, const char* key) {
    const blackwall::diag::Json* value = object.Find(key);
    SX_REQUIRE(value != nullptr && value->type == blackwall::diag::Json::Type::kNumber);
    return value->number;
}

bool Boolean(const blackwall::diag::Json& object, const char* key) {
    const blackwall::diag::Json* value = object.Find(key);
    SX_REQUIRE(value != nullptr && value->type == blackwall::diag::Json::Type::kBool);
    return value->boolean;
}

blackwall::diag::Json ParseDocument(const std::string& text) {
    blackwall::diag::Json doc;
    std::string error;
    SX_REQUIRE(blackwall::diag::Json::Parse(text, &doc, &error));
    SX_REQUIRE(doc.Find("schema") != nullptr);
    SX_REQUIRE(doc.Find("schema")->text == kInputEvidenceSchema);
    return doc;
}

// A playability evidence record whose `input` member is `input_document`.
std::string PlayabilityRecord(const std::string& input_document) {
    std::string record =
        "{\"schema\":\"blackwall.playability.evidence/1\",\"title_id\":\"synthetic-input-evidence\","
        "\"tier\":\"60fps\",\"boot_report\":{\"schema\":\"blackwall.boot-report/1\","
        "\"exit_class\":\"clean\",\"frames_presented\":5,\"device_lost\":false,\"fault\":null},"
        "\"sustained\":{\"presented_fps\":60.0,\"seconds\":60.0},"
        "\"pacing\":{\"p95_us\":16500,\"p99_us\":18000,\"hitches\":0,\"frames\":3600,"
        "\"seconds\":60.0},\"input\":";
    record += input_document;
    record += ",\"audio\":{\"present\":true},"
              "\"save\":{\"schema\":\"blackwall.save-evidence/1\","
              "\"key\":\"save-0123456789abcdef\",\"present\":true,\"write_count\":1,"
              "\"readback_count\":1,\"bytes_written\":64,\"sequence\":4,"
              "\"readback_ok\":true,\"restart_ok\":true},"
              "\"memory\":{\"measured\":true,\"peak_commit_bytes\":1000,\"budget_bytes\":2000,"
              "\"budget_status\":\"pass\"}}";
    return record;
}

void SetSwitch(const char* value) {
#if defined(_WIN32)
    _putenv_s(kInputEvidenceSwitchName, value);
#else
    setenv(kInputEvidenceSwitchName, value, 1);
#endif
}

void CheckKindCounts(const blackwall::diag::Json& counts, const char* kind, uint64_t devices,
                     uint64_t polls, uint64_t readings, uint64_t changes) {
    const blackwall::diag::Json* row = counts.Find(kind);
    SX_REQUIRE(row != nullptr && row->type == blackwall::diag::Json::Type::kObject);
    SX_REQUIRE(Number(*row, "devices_connected") == static_cast<double>(devices));
    SX_REQUIRE(Number(*row, "polls") == static_cast<double>(polls));
    SX_REQUIRE(Number(*row, "readings") == static_cast<double>(readings));
    SX_REQUIRE(Number(*row, "changes") == static_cast<double>(changes));
    SX_REQUIRE(Number(*row, "disconnects") == 0.0);
}

// Issue #620 review B2: a begin while the switch is unset is inert and leaves
// the page unarmed, and the armed check made there stores an off answer in the
// module's armed cache. A later armed begin in the same process must still arm
// the page, reset it and count fresh, because InputEvidenceBeginRun() reads the
// environment directly rather than trusting the off cache.
void TestUnarmedBeginThenArmedBegin() {
    SetSwitch("");
    InputEvidenceBeginRun();
    const InputEvidenceSnapshot cold = SnapshotInputEvidence();
    SX_REQUIRE(!cold.present);
    SX_REQUIRE(cold.presented_frames == 0);
    SX_REQUIRE(cold.counts[0].polls == 0);

    SetSwitch("1");
    InputEvidenceBeginRun();
    uint64_t gi = 0;
    SX_REQUIRE(GameInputCreate(&gi) == 0);
    InputEvidenceNotePresentedFrame();
    GAMEINPUT_GAMEPAD_STATE pad{};
    pad.Buttons = GAMEINPUT_GAMEPAD_A;
    SX_REQUIRE(GameInputInjectGamepadState(gi, 0, &pad) == 0);
    uint64_t reading = 0;
    SX_REQUIRE(GameInputGetCurrentReading(gi, GAMEINPUT_KIND_GAMEPAD, 0, &reading) == 0);
    const InputEvidenceSnapshot armed = SnapshotInputEvidence();
    SX_REQUIRE(armed.present);
    SX_REQUIRE(armed.presented_frames == 1);
    SX_REQUIRE(armed.counts[0].devices_connected == 1);
    SX_REQUIRE(armed.counts[0].polls == 1);
    SX_REQUIRE(armed.counts[0].readings == 1);
    SX_REQUIRE(armed.counts[0].changes == 1);
    GameInputDestroy(gi);
}

// Issue #620 review B2: an armed begin always resets the page, so counts and
// presented frames of an earlier armed run in the same process never leak into
// the next run's document.
void TestBeginRunClearsPreviousRun() {
    SetSwitch("1");
    InputEvidenceBeginRun();
    const InputEvidenceSnapshot cleared = SnapshotInputEvidence();
    SX_REQUIRE(!cleared.present);
    SX_REQUIRE(cleared.presented_frames == 0);
    SX_REQUIRE(cleared.changes_recorded == 0);
    SX_REQUIRE(cleared.change_events.empty());
    for (uint32_t k = 0; k < 3; ++k) {
        SX_REQUIRE(cleared.counts[k].devices_connected == 0);
        SX_REQUIRE(cleared.counts[k].polls == 0);
        SX_REQUIRE(cleared.counts[k].readings == 0);
        SX_REQUIRE(cleared.counts[k].changes == 0);
    }

    uint64_t gi = 0;
    SX_REQUIRE(GameInputCreate(&gi) == 0);
    InputEvidenceNotePresentedFrame();
    GAMEINPUT_GAMEPAD_STATE pad{};
    pad.Buttons = GAMEINPUT_GAMEPAD_A;
    SX_REQUIRE(GameInputInjectGamepadState(gi, 0, &pad) == 0);
    uint64_t reading = 0;
    SX_REQUIRE(GameInputGetCurrentReading(gi, GAMEINPUT_KIND_GAMEPAD, 0, &reading) == 0);
    const InputEvidenceSnapshot fresh = SnapshotInputEvidence();
    SX_REQUIRE(fresh.present);
    SX_REQUIRE(fresh.presented_frames == 1);
    SX_REQUIRE(fresh.counts[0].polls == 1);
    SX_REQUIRE(fresh.counts[0].readings == 1);
    SX_REQUIRE(fresh.counts[0].changes == 1);
    SX_REQUIRE(fresh.changes_recorded == 1);
    GameInputDestroy(gi);
}

// A run with no device: present false, every counter zero, zero latency
// samples, and the playability verifier's input_present criterion fails.
void TestNoDeviceRun() {
    SetSwitch("1");
    InputEvidenceBeginRun();
    const InputEvidenceSnapshot snapshot = SnapshotInputEvidence();
    SX_REQUIRE(!snapshot.present);
    SX_REQUIRE(snapshot.change_events.empty());
    const std::string document = FormatInputEvidenceJson(snapshot);
    const blackwall::diag::Json doc = ParseDocument(document);
    SX_REQUIRE(!Boolean(doc, "present"));
    const blackwall::diag::Json* counts = doc.Find("counts");
    SX_REQUIRE(counts != nullptr);
    CheckKindCounts(*counts, "gamepad", 0, 0, 0, 0);
    CheckKindCounts(*counts, "keyboard", 0, 0, 0, 0);
    CheckKindCounts(*counts, "mouse", 0, 0, 0, 0);
    SX_REQUIRE(Number(doc, "latency_sample_count") == 0.0);
    SX_REQUIRE(doc.Find("latency_samples") != nullptr && doc.Find("latency_samples")->array.empty());
    SX_REQUIRE(doc.Find("change_events") != nullptr && doc.Find("change_events")->array.empty());

    const blackwall::bench::PlayabilityVerdict verdict =
        blackwall::bench::VerifyPlayabilityEvidence(PlayabilityRecord(document));
    SX_REQUIRE(verdict.status == blackwall::bench::PlayabilityStatus::kCriteriaFailed);
    const blackwall::bench::PlayabilityCriterionResult* input =
        verdict.Find(blackwall::bench::PlayabilityCriterion::InputPresent);
    SX_REQUIRE(input != nullptr && !input->passed);
}

// A device was connected and the title read nothing: present true, zero
// changes, zero latency samples, and the playability criterion passes.
void TestConnectedNotRead() {
    SetSwitch("1");
    InputEvidenceBeginRun();
    uint64_t gi = 0;
    SX_REQUIRE(GameInputCreate(&gi) == 0);
    const InputEvidenceSnapshot snapshot = SnapshotInputEvidence();
    SX_REQUIRE(snapshot.present);
    for (uint32_t k = 0; k < 3; ++k) {
        SX_REQUIRE(snapshot.counts[k].devices_connected == 1);
        SX_REQUIRE(snapshot.counts[k].polls == 0);
        SX_REQUIRE(snapshot.counts[k].readings == 0);
        SX_REQUIRE(snapshot.counts[k].changes == 0);
    }
    const std::string document = FormatInputEvidenceJson(snapshot);
    const blackwall::diag::Json doc = ParseDocument(document);
    SX_REQUIRE(Boolean(doc, "present"));
    SX_REQUIRE(Number(doc, "latency_sample_count") == 0.0);
    SX_REQUIRE(doc.Find("latency_samples")->array.empty());

    const blackwall::bench::PlayabilityVerdict verdict =
        blackwall::bench::VerifyPlayabilityEvidence(PlayabilityRecord(document));
    SX_REQUIRE(verdict.status == blackwall::bench::PlayabilityStatus::kPass);
    const blackwall::bench::PlayabilityCriterionResult* input =
        verdict.Find(blackwall::bench::PlayabilityCriterion::InputPresent);
    SX_REQUIRE(input != nullptr && input->passed);
    SX_REQUIRE(verdict.missing_fields.empty());
    GameInputDestroy(gi);
}

// A scripted title that reads a gamepad, a keyboard key and a mouse button
// three times across three presented frames: the first poll of each kind
// reports a non-neutral state (a change from the shim's zero baseline), the
// second closes that change and reports the next one, the third closes the
// second and changes nothing.
void TestScriptedTitle() {
    SetSwitch("1");
    InputEvidenceBeginRun();
    uint64_t gi = 0;
    SX_REQUIRE(GameInputCreate(&gi) == 0);

    // Frames 0, 1 and 2 presented before the title's first poll.
    for (int i = 0; i < 3; ++i) InputEvidenceNotePresentedFrame();

    GAMEINPUT_GAMEPAD_STATE pad{};
    pad.Buttons = GAMEINPUT_GAMEPAD_A;
    GAMEINPUT_KEY_STATE key{};
    key.VirtualKey = 'W';
    key.CodePoint = 'w';
    GAMEINPUT_MOUSE_STATE mouse{};
    mouse.Buttons = GAMEINPUT_MOUSE_LEFT;
    mouse.PositionX = 100;
    mouse.PositionY = 50;
    uint64_t reading = 0;

    // Frame 3: the baseline states.
    SX_REQUIRE(GameInputInjectGamepadState(gi, 0, &pad) == 0);
    SX_REQUIRE(GameInputGetCurrentReading(gi, GAMEINPUT_KIND_GAMEPAD, 0, &reading) == 0);
    SX_REQUIRE(GameInputInjectKeyState(gi, 0, &key, 1) == 0);
    SX_REQUIRE(GameInputGetCurrentReading(gi, GAMEINPUT_KIND_KEYBOARD, 0, &reading) == 0);
    SX_REQUIRE(GameInputInjectMouseState(gi, 0, &mouse) == 0);
    SX_REQUIRE(GameInputGetCurrentReading(gi, GAMEINPUT_KIND_MOUSE, 0, &reading) == 0);

    // Frame 4: a button, a key and the mouse button change.
    InputEvidenceNotePresentedFrame();
    pad.Buttons = GAMEINPUT_GAMEPAD_A | GAMEINPUT_GAMEPAD_B;
    SX_REQUIRE(GameInputInjectGamepadState(gi, 0, &pad) == 0);
    SX_REQUIRE(GameInputGetCurrentReading(gi, GAMEINPUT_KIND_GAMEPAD, 0, &reading) == 0);
    GAMEINPUT_KEY_STATE other{};
    other.VirtualKey = 'A';
    other.CodePoint = 'a';
    SX_REQUIRE(GameInputInjectKeyState(gi, 0, &other, 1) == 0);
    SX_REQUIRE(GameInputGetCurrentReading(gi, GAMEINPUT_KIND_KEYBOARD, 0, &reading) == 0);
    mouse.Buttons = GAMEINPUT_MOUSE_RIGHT;
    SX_REQUIRE(GameInputInjectMouseState(gi, 0, &mouse) == 0);
    SX_REQUIRE(GameInputGetCurrentReading(gi, GAMEINPUT_KIND_MOUSE, 0, &reading) == 0);

    // Frame 5: the next polls close the second change and change nothing.
    InputEvidenceNotePresentedFrame();
    SX_REQUIRE(GameInputGetCurrentReading(gi, GAMEINPUT_KIND_GAMEPAD, 0, &reading) == 0);
    SX_REQUIRE(GameInputGetCurrentReading(gi, GAMEINPUT_KIND_KEYBOARD, 0, &reading) == 0);
    SX_REQUIRE(GameInputGetCurrentReading(gi, GAMEINPUT_KIND_MOUSE, 0, &reading) == 0);

    const InputEvidenceSnapshot snapshot = SnapshotInputEvidence();
    SX_REQUIRE(snapshot.present);
    SX_REQUIRE(snapshot.presented_frames == 5);
    SX_REQUIRE(snapshot.changes_recorded == 6);
    for (uint32_t k = 0; k < 3; ++k) {
        SX_REQUIRE(snapshot.counts[k].devices_connected == 1);
        SX_REQUIRE(snapshot.counts[k].polls == 3);
        SX_REQUIRE(snapshot.counts[k].readings == 3);
        SX_REQUIRE(snapshot.counts[k].changes == 2);
    }
    SX_REQUIRE(snapshot.change_events.size() == 6);
    // The six events, in order, read at frame 3 then frame 4 and closed at the
    // next poll, one presented frame later.
    const uint64_t expected_read[6] = {3, 3, 3, 4, 4, 4};
    const uint64_t expected_consumer[6] = {4, 4, 4, 5, 5, 5};
    for (size_t i = 0; i < 6; ++i) {
        SX_REQUIRE(snapshot.change_events[i].read_frame == expected_read[i]);
        SX_REQUIRE(snapshot.change_events[i].consumer_frame == expected_consumer[i]);
    }
    const InputKind expected_kind[6] = {InputKind::Gamepad, InputKind::Keyboard, InputKind::Mouse,
                                         InputKind::Gamepad, InputKind::Keyboard, InputKind::Mouse};
    const uint64_t expected_detail[6] = {GAMEINPUT_GAMEPAD_A,
                                         1,
                                         GAMEINPUT_MOUSE_LEFT,
                                         GAMEINPUT_GAMEPAD_A | GAMEINPUT_GAMEPAD_B,
                                         1,
                                         GAMEINPUT_MOUSE_RIGHT};
    for (size_t i = 0; i < 6; ++i) {
        SX_REQUIRE(snapshot.change_events[i].kind == expected_kind[i]);
        SX_REQUIRE(snapshot.change_events[i].detail == expected_detail[i]);
    }

    const std::string document = FormatInputEvidenceJson(snapshot);
    const blackwall::diag::Json doc = ParseDocument(document);
    SX_REQUIRE(Boolean(doc, "present"));
    const blackwall::diag::Json* counts = doc.Find("counts");
    SX_REQUIRE(counts != nullptr);
    CheckKindCounts(*counts, "gamepad", 1, 3, 3, 2);
    CheckKindCounts(*counts, "keyboard", 1, 3, 3, 2);
    CheckKindCounts(*counts, "mouse", 1, 3, 3, 2);
    const blackwall::diag::Json* totals = doc.Find("totals");
    SX_REQUIRE(totals != nullptr);
    SX_REQUIRE(Number(*totals, "devices_connected") == 3.0);
    SX_REQUIRE(Number(*totals, "polls") == 9.0);
    SX_REQUIRE(Number(*totals, "readings") == 9.0);
    SX_REQUIRE(Number(*totals, "changes") == 6.0);
    SX_REQUIRE(Number(*totals, "disconnects") == 0.0);
    const blackwall::diag::Json* high_water = doc.Find("high_water");
    SX_REQUIRE(high_water != nullptr);
    SX_REQUIRE(Number(*high_water, "presented_frames") == 5.0);
    SX_REQUIRE(Number(*high_water, "changes_recorded") == 6.0);
    SX_REQUIRE(Number(*high_water, "events_in_ring") == 6.0);
    SX_REQUIRE(Number(*high_water, "ring_capacity") ==
               static_cast<double>(kInputEvidenceChangeRingCapacity));
    SX_REQUIRE(Number(*high_water, "max_latency_frames") == 1.0);
    SX_REQUIRE(Number(doc, "latency_sample_count") == 6.0);
    const blackwall::diag::Json* samples = doc.Find("latency_samples");
    SX_REQUIRE(samples != nullptr && samples->array.size() == 6);
    for (const blackwall::diag::Json& sample : samples->array) {
        SX_REQUIRE(Number(sample, "frames") == 1.0);
        SX_REQUIRE(sample.Find("kind") != nullptr && sample.Find("sequence") != nullptr);
    }
    const blackwall::diag::Json* events = doc.Find("change_events");
    SX_REQUIRE(events != nullptr && events->array.size() == 6);
    SX_REQUIRE(Number(events->array[0], "read_frame") == 3.0);
    SX_REQUIRE(Number(events->array[0], "consumer_frame") == 4.0);
    SX_REQUIRE(Number(events->array[5], "read_frame") == 4.0);
    SX_REQUIRE(Number(events->array[5], "consumer_frame") == 5.0);

    const blackwall::bench::PlayabilityVerdict verdict =
        blackwall::bench::VerifyPlayabilityEvidence(PlayabilityRecord(document));
    SX_REQUIRE(verdict.status == blackwall::bench::PlayabilityStatus::kPass);
    const blackwall::bench::PlayabilityCriterionResult* input =
        verdict.Find(blackwall::bench::PlayabilityCriterion::InputPresent);
    SX_REQUIRE(input != nullptr && input->passed);
    SX_REQUIRE(verdict.missing_fields.empty());
    GameInputDestroy(gi);
}

// More changes than the ring holds: the ring keeps the most recent
// kInputEvidenceChangeRingCapacity, the total keeps counting, and the newest
// change has no consumer frame yet so its sample is not in the list.
void TestRingIsBounded() {
    SetSwitch("1");
    InputEvidenceBeginRun();
    uint64_t gi = 0;
    SX_REQUIRE(GameInputCreate(&gi) == 0);
    uint64_t first_handle = 0;
    const uint32_t changes = kInputEvidenceChangeRingCapacity + 4;
    for (uint32_t i = 0; i < changes; ++i) {
        GAMEINPUT_GAMEPAD_STATE pad{};
        pad.Buttons = (i % 2) == 0 ? GAMEINPUT_GAMEPAD_A : GAMEINPUT_GAMEPAD_B;
        SX_REQUIRE(GameInputInjectGamepadState(gi, 0, &pad) == 0);
        uint64_t reading = 0;
        SX_REQUIRE(GameInputGetCurrentReading(gi, GAMEINPUT_KIND_GAMEPAD, 0, &reading) == 0);
        if (i == 0) first_handle = reading;
    }
    const InputEvidenceSnapshot snapshot = SnapshotInputEvidence();
    SX_REQUIRE(snapshot.counts[0].changes == changes);
    SX_REQUIRE(snapshot.changes_recorded == changes);
    SX_REQUIRE(snapshot.change_events.size() == kInputEvidenceChangeRingCapacity);
    SX_REQUIRE(snapshot.change_events.front().sequence > first_handle);
    // Every event but the newest was closed by the poll after it.
    SX_REQUIRE(snapshot.change_events.back().consumer_frame == kInputEvidenceNoFrame);
    SX_REQUIRE(snapshot.change_events[0].read_frame == 0);
    SX_REQUIRE(snapshot.change_events[0].consumer_frame == 0);

    const std::string document = FormatInputEvidenceJson(snapshot);
    const blackwall::diag::Json doc = ParseDocument(document);
    SX_REQUIRE(Number(doc, "latency_sample_count") ==
               static_cast<double>(kInputEvidenceChangeRingCapacity - 1));
    const blackwall::diag::Json* events = doc.Find("change_events");
    SX_REQUIRE(events != nullptr && events->array.size() == kInputEvidenceChangeRingCapacity);
    const blackwall::diag::Json* newest = &events->array.back();
    SX_REQUIRE(newest->Find("consumer_frame") != nullptr &&
               newest->Find("consumer_frame")->type == blackwall::diag::Json::Type::kNull);
    // No presented frame was published, so every observed latency is zero.
    const blackwall::diag::Json* high_water = doc.Find("high_water");
    SX_REQUIRE(high_water != nullptr);
    SX_REQUIRE(Number(*high_water, "max_latency_frames") == 0.0);
    GameInputDestroy(gi);
}

// The COM reading path the synthetic Gen9 title's engine calls: the gamepad
// reading carries the injected state and every poll is counted.
void TestComReadingPath() {
    SetSwitch("1");
    InputEvidenceBeginRun();
    uint64_t gi = 0;
    SX_REQUIRE(GameInputCreate(&gi) == 0);
    void* input = reinterpret_cast<void*>(gi);
    constexpr int kGiGetCurrentReading = 4;
    constexpr int kReadRelease = 2;

    GAMEINPUT_GAMEPAD_STATE pressed{};
    pressed.Buttons = GAMEINPUT_GAMEPAD_A;
    SX_REQUIRE(GameInputInjectGamepadState(gi, 0, &pressed) == 0);
    void* reading = nullptr;
    SX_REQUIRE(Call(input, kGiGetCurrentReading, uintptr_t{GAMEINPUT_KIND_GAMEPAD},
                    static_cast<void*>(nullptr), &reading) == 0);
    SX_REQUIRE(reading != nullptr);
    Call(reading, kReadRelease);
    InputEvidenceNotePresentedFrame();
    pressed.Buttons = GAMEINPUT_GAMEPAD_A | GAMEINPUT_GAMEPAD_B;
    SX_REQUIRE(GameInputInjectGamepadState(gi, 0, &pressed) == 0);
    reading = nullptr;
    SX_REQUIRE(Call(input, kGiGetCurrentReading, uintptr_t{GAMEINPUT_KIND_GAMEPAD},
                    static_cast<void*>(nullptr), &reading) == 0);
    SX_REQUIRE(reading != nullptr);
    Call(reading, kReadRelease);

    const InputEvidenceSnapshot snapshot = SnapshotInputEvidence();
    const InputKindCounts& gamepad = snapshot.counts[0];
    SX_REQUIRE(gamepad.devices_connected == 1);
    SX_REQUIRE(gamepad.polls == 2);
    SX_REQUIRE(gamepad.readings == 2);
    SX_REQUIRE(gamepad.changes == 2);
    SX_REQUIRE(snapshot.presented_frames == 1);
    bool saw_gamepad = false;
    uint64_t last_detail = 0;
    for (const auto& event : snapshot.change_events) {
        if (event.kind != InputKind::Gamepad) continue;
        saw_gamepad = true;
        last_detail = event.detail;
    }
    SX_REQUIRE(saw_gamepad);
    SX_REQUIRE(last_detail == (GAMEINPUT_GAMEPAD_A | GAMEINPUT_GAMEPAD_B));
    GameInputDestroy(gi);
}

}  // namespace

int main() {
    TestUnarmedBeginThenArmedBegin();
    TestNoDeviceRun();
    TestConnectedNotRead();
    TestScriptedTitle();
    TestRingIsBounded();
    TestComReadingPath();
    TestBeginRunClearsPreviousRun();
    std::printf("[test_input_evidence] OK: counters, change frames, bounded ring, present "
                "boolean and the playability input_present row\n");
    return 0;
}
