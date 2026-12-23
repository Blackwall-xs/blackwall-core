// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Offline XSAPI: the Xbl* surfaces a title queries during boot (profile,
// presence, achievements, statistics and multiplayer session handles) answer
// with the same deterministic offline data every run. No Xbox Live request is
// made, and a title that never initializes XSAPI is told so instead of being
// handed a live-looking answer.

#define _CRT_SECURE_NO_WARNINGS

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>

#include "blackwall/gdk/xgameruntime_abi.h"

// Test-only diagnostic exported by the shim (deliberately not in the guest ABI).
extern "C" uint32_t XblAchievementsLiveResultCountForTest(void);

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      std::cerr << "[test_xbl_offline] FAILED: " #cond " at line "             \
                << __LINE__ << "\n";                                           \
      return 1;                                                                \
    }                                                                          \
  } while (0)

namespace {

constexpr const char* kScid = "00000000-0000-0000-0000-000000001234";

XUserHandle AddDefaultUser(XTaskQueueHandle queue) {
  XAsyncBlock add{};
  add.queue = queue;
  if (XUserAddAsync(XUserAddOptions_AddDefaultUserSilently, &add) != XGR_S_OK) {
    return nullptr;
  }
  XUserHandle user = nullptr;
  if (XUserAddResult(&add, &user) != XGR_S_OK) {
    return nullptr;
  }
  return user;
}

int Run(XTaskQueueHandle queue, XUserHandle user) {
  // Before initialization the shim says so instead of pretending.
  bool initialized = true;
  CHECK(XblIsInitialized(&initialized) == XGR_S_OK && !initialized);
  CHECK(XblIsInitialized(nullptr) == XGR_E_INVALIDARG);

  XblInitArgs args{};
  args.queue = queue;
  args.scid = kScid;
  CHECK(XblInitialize(&args) == XGR_S_OK);
  CHECK(XblIsInitialized(&initialized) == XGR_S_OK && initialized);

  char scid[64]{};
  size_t scid_used = 0;
  CHECK(XblGetScid(sizeof(scid), scid, &scid_used) == XGR_S_OK);
  CHECK(std::strcmp(scid, kScid) == 0 && scid_used == std::strlen(kScid) + 1);
  CHECK(XblGetScid(4, scid, &scid_used) == XGR_E_NOT_SUFFICIENT_BUFFER);
  CHECK(scid_used == std::strlen(kScid) + 1);

  XblContextHandle context = nullptr;
  CHECK(XblContextCreateHandle(user, &context) == XGR_S_OK && context != nullptr);
  uint64_t xuid = 0;
  CHECK(XUserGetId(user, &xuid) == XGR_S_OK && xuid != 0);

  // Profile: the record and the gamertag read the same offline player.
  XAsyncBlock profile_async{};
  profile_async.queue = queue;
  CHECK(XblProfileGetUserProfileAsync(context, 0, &profile_async) == XGR_S_OK);
  XblUserProfile profile{};
  CHECK(XblProfileGetUserProfileResult(&profile_async, &profile) == XGR_S_OK);
  CHECK(profile.xboxUserId == xuid);
  CHECK(std::strcmp(profile.gamertag, "Blackwall") == 0);
  CHECK(profile.gamerscore == 1000u);
  CHECK(XblProfileGetUserProfileResult(&profile_async, &profile) != XGR_S_OK);  // consumed once

  XAsyncBlock tag_async{};
  tag_async.queue = queue;
  CHECK(XblProfileGetGamertagAsync(context, xuid, &tag_async) == XGR_S_OK);
  char tag[64]{};
  size_t tag_used = 0;
  CHECK(XblProfileGetGamertagResult(&tag_async, sizeof(tag), tag, &tag_used) == XGR_S_OK);
  CHECK(std::string(tag) == std::string(profile.gamertag));
  CHECK(tag_used == std::strlen(tag) + 1);

  XAsyncBlock small_tag{};
  small_tag.queue = queue;
  CHECK(XblProfileGetGamertagAsync(context, xuid, &small_tag) == XGR_S_OK);
  char tiny[4]{};
  CHECK(XblProfileGetGamertagResult(&small_tag, sizeof(tiny), tiny, &tag_used) ==
        XGR_E_NOT_SUFFICIENT_BUFFER);
  CHECK(tag_used == std::strlen(profile.gamertag) + 1);

  // Presence: away until the title reports the user active, then online with
  // the status the title set.
  XAsyncBlock presence{};
  presence.queue = queue;
  CHECK(XblPresenceGetPresenceAsync(context, xuid, &presence) == XGR_S_OK);
  XblPresenceRecord presence_record{};
  CHECK(XblPresenceGetPresenceResult(&presence, &presence_record) == XGR_S_OK);
  CHECK(presence_record.xboxUserId == xuid);
  CHECK(presence_record.presenceState == XblPresenceState_Away);
  CHECK(presence_record.presenceText[0] == '\0');

  XAsyncBlock presence_set{};
  presence_set.queue = queue;
  CHECK(XblPresenceSetPresenceAsync(context, true, "In the garage", &presence_set) == XGR_S_OK);
  CHECK(XAsyncGetStatus(&presence_set, true) == XGR_S_OK);

  XAsyncBlock presence_again{};
  presence_again.queue = queue;
  CHECK(XblPresenceGetPresenceAsync(context, 0, &presence_again) == XGR_S_OK);
  CHECK(XblPresenceGetPresenceResult(&presence_again, &presence_record) == XGR_S_OK);
  CHECK(presence_record.presenceState == XblPresenceState_Online);
  CHECK(std::strcmp(presence_record.presenceText, "In the garage") == 0);
  CHECK(presence_record.xboxUserId == xuid);

  // Achievements: an unreported id reads as not started, an update is visible
  // to the whole-set query, and a duplicate of the result handle is independent
  // of the original.
  XAsyncBlock single{};
  single.queue = queue;
  CHECK(XblAchievementsGetAchievementAsync(context, xuid, "ACH_FIRST", &single) == XGR_S_OK);
  XblAchievement single_ach{};
  CHECK(XblAchievementsGetAchievementResult(&single, &single_ach) == XGR_S_OK);
  CHECK(std::strcmp(single_ach.id, "ACH_FIRST") == 0);
  CHECK(single_ach.progressState == 2u && single_ach.percentComplete == 0u);

  XAsyncBlock update{};
  update.queue = queue;
  CHECK(XblAchievementsUpdateAchievementAsync(context, xuid, "ACH_FIRST", 100u, &update) ==
        XGR_S_OK);
  CHECK(XAsyncGetStatus(&update, true) == XGR_S_OK);
  XAsyncBlock after{};
  after.queue = queue;
  CHECK(XblAchievementsGetAchievementAsync(context, xuid, "ACH_FIRST", &after) == XGR_S_OK);
  CHECK(XblAchievementsGetAchievementResult(&after, &single_ach) == XGR_S_OK);
  CHECK(single_ach.progressState == 1u && single_ach.percentComplete == 100u);

  XAsyncBlock list{};
  list.queue = queue;
  CHECK(XblAchievementsGetAchievementsForTitleIdAsync(context, xuid, 0, 0, true, 0, 0, 10,
                                                      &list) == XGR_S_OK);
  XblAchievementsResultHandle result = nullptr;
  CHECK(XblAchievementsGetAchievementsForTitleIdResult(&list, &result) == XGR_S_OK);
  CHECK(result != nullptr);
  CHECK(XblAchievementsLiveResultCountForTest() == 1u);
  const XblAchievement* items = nullptr;
  size_t item_count = 0;
  CHECK(XblAchievementsResultGetAchievements(result, &items, &item_count) == XGR_S_OK);
  CHECK(item_count == 1 && items != nullptr);
  CHECK(std::strcmp(items[0].id, "ACH_FIRST") == 0 && items[0].progressState == 1u);

  XblAchievementsResultHandle duplicate = nullptr;
  CHECK(XblAchievementsResultDuplicateHandle(result, &duplicate) == XGR_S_OK);
  CHECK(duplicate == result);
  XblAchievementsResultCloseHandle(duplicate);
  CHECK(XblAchievementsResultGetAchievements(result, &items, &item_count) == XGR_S_OK);
  CHECK(item_count == 1);
  XblAchievementsResultCloseHandle(result);
  CHECK(XblAchievementsLiveResultCountForTest() == 0u);

  // The unlocked-only filter hides an achievement the title only started.
  XAsyncBlock started{};
  started.queue = queue;
  CHECK(XblAchievementsUpdateAchievementAsync(context, xuid, "ACH_SECOND", 40u, &started) ==
        XGR_S_OK);
  CHECK(XAsyncGetStatus(&started, true) == XGR_S_OK);
  XAsyncBlock unlocked_only{};
  unlocked_only.queue = queue;
  CHECK(XblAchievementsGetAchievementsForTitleIdAsync(context, xuid, 0, 0, true, 0, 0, 10,
                                                      &unlocked_only) == XGR_S_OK);
  XblAchievementsResultHandle unlocked_result = nullptr;
  CHECK(XblAchievementsGetAchievementsForTitleIdResult(&unlocked_only, &unlocked_result) ==
        XGR_S_OK);
  CHECK(XblAchievementsResultGetAchievements(unlocked_result, &items, &item_count) == XGR_S_OK);
  CHECK(item_count == 1);
  XblAchievementsResultCloseHandle(unlocked_result);

  XAsyncBlock all{};
  all.queue = queue;
  CHECK(XblAchievementsGetAchievementsForTitleIdAsync(context, xuid, 0, 0, false, 0, 0, 10,
                                                      &all) == XGR_S_OK);
  XblAchievementsResultHandle all_result = nullptr;
  CHECK(XblAchievementsGetAchievementsForTitleIdResult(&all, &all_result) == XGR_S_OK);
  CHECK(XblAchievementsResultGetAchievements(all_result, &items, &item_count) == XGR_S_OK);
  CHECK(item_count == 2);
  XblAchievementsResultCloseHandle(all_result);
  CHECK(XblAchievementsLiveResultCountForTest() == 0u);

  // Cancelling a GetAchievementsForTitleIdAsync after its work allocated the
  // result object, but before the result was collected, closes the handle with
  // the async state instead of leaking it. Enough achievements are present that
  // the work copies for long enough to cancel it in that window.
  constexpr uint32_t kManyAchievements = 2048;
  for (uint32_t i = 0; i < kManyAchievements; ++i) {
    char id[32]{};
    std::snprintf(id, sizeof(id), "ACH_BULK_%u", i);
    XAsyncBlock bulk{};
    bulk.queue = queue;
    CHECK(XblAchievementsUpdateAchievementAsync(context, xuid, id, 100u, &bulk) == XGR_S_OK);
    CHECK(XAsyncGetStatus(&bulk, true) == XGR_S_OK);
  }
  CHECK(XblAchievementsLiveResultCountForTest() == 0u);

  bool aborted_in_work = false;
  for (int attempt = 0; attempt < 32 && !aborted_in_work; ++attempt) {
    XAsyncBlock cancel_async{};
    cancel_async.queue = queue;
    const uint32_t live_before = XblAchievementsLiveResultCountForTest();
    CHECK(XblAchievementsGetAchievementsForTitleIdAsync(context, xuid, 0, 0, false, 0, 0, 0,
                                                        &cancel_async) == XGR_S_OK);
    // Wait for the work function to allocate its result object, then cancel
    // while it is still building the list.
    for (int spin = 0; spin < 1000000; ++spin) {
      if (XblAchievementsLiveResultCountForTest() != live_before) break;
      std::this_thread::yield();
    }
    CHECK(XblAchievementsLiveResultCountForTest() == live_before + 1u);
    XAsyncCancel(&cancel_async);
    const XGameResult cancel_status = XAsyncGetStatus(&cancel_async, true);
    if (cancel_status == XGR_E_ABORT) {
      aborted_in_work = true;
    } else {
      CHECK(cancel_status == XGR_S_OK);
      XblAchievementsResultHandle collected = nullptr;
      CHECK(XblAchievementsGetAchievementsForTitleIdResult(&cancel_async, &collected) ==
            XGR_S_OK);
      CHECK(collected != nullptr);
      XblAchievementsResultCloseHandle(collected);
    }
    // The state's cleanup hook closes an aborted result; wait for that cleanup
    // to finish if the status became visible first.
    for (int spin = 0; spin < 1000000; ++spin) {
      if (XblAchievementsLiveResultCountForTest() == live_before) break;
      std::this_thread::yield();
    }
    CHECK(XblAchievementsLiveResultCountForTest() == live_before);
  }
  CHECK(aborted_in_work);

  // Statistics: tracking a set is accepted, and each statistic's value is
  // stable across calls and different between names.
  const char* names[] = {"Kills", "Distance"};
  CHECK(XblUserStatisticsTrackStatisticsAsync(context, xuid, names, 2) == XGR_S_OK);
  const char* bad_names[] = {nullptr};
  CHECK(XblUserStatisticsTrackStatisticsAsync(context, xuid, bad_names, 1) == XGR_E_INVALIDARG);
  CHECK(XblUserStatisticsTrackStatisticsAsync(context, xuid, nullptr, 0) == XGR_E_INVALIDARG);

  XAsyncBlock kills_async{};
  kills_async.queue = queue;
  CHECK(XblUserStatisticsGetSingleUserStatisticAsync(context, xuid, "Kills", &kills_async) ==
        XGR_S_OK);
  XblStatistic kills{};
  CHECK(XblUserStatisticsGetSingleUserStatisticResult(&kills_async, &kills) == XGR_S_OK);
  CHECK(std::strcmp(kills.name, "Kills") == 0 && kills.value[0] != '\0');

  XAsyncBlock kills_again{};
  kills_again.queue = queue;
  CHECK(XblUserStatisticsGetSingleUserStatisticAsync(context, xuid, "Kills", &kills_again) ==
        XGR_S_OK);
  XblStatistic kills_copy{};
  CHECK(XblUserStatisticsGetSingleUserStatisticResult(&kills_again, &kills_copy) == XGR_S_OK);
  CHECK(std::strcmp(kills.value, kills_copy.value) == 0);

  XAsyncBlock distance_async{};
  distance_async.queue = queue;
  CHECK(XblUserStatisticsGetSingleUserStatisticAsync(context, xuid, "Distance",
                                                     &distance_async) == XGR_S_OK);
  XblStatistic distance{};
  CHECK(XblUserStatisticsGetSingleUserStatisticResult(&distance_async, &distance) == XGR_S_OK);
  CHECK(std::strcmp(distance.name, "Distance") == 0);
  CHECK(std::strcmp(distance.value, kills.value) != 0);
  CHECK(XblUserStatisticsGetSingleUserStatisticAsync(context, xuid, "", &distance_async) ==
        XGR_E_INVALIDARG);

  // Multiplayer: a session handle carries the offline state a title reads back
  // through the same handle.
  XblMultiplayerSessionHandle session = nullptr;
  CHECK(XblMultiplayerCreateSessionHandle(xuid, kScid, "Match", "Lobby1", &session) == XGR_S_OK);
  XblMultiplayerSessionState state{};
  CHECK(XblMultiplayerSessionGetState(session, &state) == XGR_S_OK);
  CHECK(!state.joined && state.memberCount == 0u && !state.closed);
  CHECK(XblMultiplayerSessionJoin(session, "{}", true, false) == XGR_S_OK);
  CHECK(XblMultiplayerSessionGetState(session, &state) == XGR_S_OK);
  CHECK(state.joined && state.memberCount == 1u);
  CHECK(XblMultiplayerSessionSetVisibility(session, 3u) == XGR_S_OK);
  CHECK(XblMultiplayerSessionSetJoinRestriction(session, 4u) == XGR_S_OK);
  CHECK(XblMultiplayerSessionSetMemberCount(session, 4u) == XGR_S_OK);
  CHECK(XblMultiplayerSessionSetClosed(session, true) == XGR_S_OK);
  CHECK(XblMultiplayerSessionGetState(session, &state) == XGR_S_OK);
  CHECK(state.visibility == 3u && state.joinRestriction == 4u);
  CHECK(state.memberCount == 4u && state.closed);
  CHECK(XblMultiplayerSessionLeave(session) == XGR_S_OK);
  CHECK(XblMultiplayerSessionGetState(session, &state) == XGR_S_OK);
  CHECK(!state.joined && state.memberCount == 0u);
  CHECK(XblMultiplayerSessionGetState(nullptr, &state) == XGR_E_INVALIDARG);
  CHECK(XblMultiplayerSessionSetClosed(nullptr, true) == XGR_E_INVALIDARG);
  XblMultiplayerSessionCloseHandle(session);

  // Null arguments are refused rather than dereferenced.
  CHECK(XblContextCreateHandle(nullptr, &context) == XGR_E_INVALIDARG);
  XblContextHandle context_copy = nullptr;
  CHECK(XblContextDuplicateHandle(context, &context_copy) == XGR_S_OK);
  CHECK(context_copy == context);
  XblContextCloseHandle(context_copy);
  CHECK(XblProfileGetUserProfileAsync(nullptr, xuid, &profile_async) == XGR_E_INVALIDARG);
  CHECK(XblPresenceGetPresenceResult(&presence_again, nullptr) == XGR_E_INVALIDARG);

  // Cleanup drops the offline data: a fresh init starts from the same state.
  XblContextCloseHandle(context);
  XblCleanup();
  CHECK(XblIsInitialized(&initialized) == XGR_S_OK && !initialized);
  CHECK(XblInitialize(&args) == XGR_S_OK);
  XAsyncBlock after_cleanup{};
  after_cleanup.queue = queue;
  CHECK(XblAchievementsGetAchievementAsync(nullptr, xuid, "ACH_FIRST", &after_cleanup) ==
        XGR_E_INVALIDARG);
  XblContextHandle reopened = nullptr;
  CHECK(XblContextCreateHandle(user, &reopened) == XGR_S_OK);
  XAsyncBlock fresh_ach{};
  fresh_ach.queue = queue;
  CHECK(XblAchievementsGetAchievementAsync(reopened, xuid, "ACH_FIRST", &fresh_ach) == XGR_S_OK);
  XblAchievement fresh{};
  CHECK(XblAchievementsGetAchievementResult(&fresh_ach, &fresh) == XGR_S_OK);
  CHECK(fresh.progressState == 2u);
  XblContextCloseHandle(reopened);
  XblCleanup();
  return 0;
}

// Persisted offline achievements (issue #1079): when BLACKWALL_SAVE_ROOT names
// the profile storage, an achievement update is written through the atomic
// writer under <root>/profile and a cleanup plus re-init reads it back. With
// no root set the store stays in memory and the cleanup above clears it.
int RunPersistence(XTaskQueueHandle queue, XUserHandle user) {
  const char *saved_root = std::getenv("BLACKWALL_SAVE_ROOT");
  const std::string previous_root = saved_root ? saved_root : "";
  std::error_code ec;
  const std::filesystem::path root = std::filesystem::temp_directory_path(ec) /
                                     "blackwall_xbl_achievements_test";
  CHECK(!ec);
  std::filesystem::remove_all(root, ec);
#if defined(_WIN32)
  _putenv_s("BLACKWALL_SAVE_ROOT", root.string().c_str());
#else
  setenv("BLACKWALL_SAVE_ROOT", root.string().c_str(), 1);
#endif

  XblInitArgs args{};
  args.queue = queue;
  args.scid = kScid;
  uint64_t xuid = 0;
  CHECK(XUserGetId(user, &xuid) == XGR_S_OK && xuid != 0);

  CHECK(XblInitialize(&args) == XGR_S_OK);
  XblContextHandle context = nullptr;
  CHECK(XblContextCreateHandle(user, &context) == XGR_S_OK && context != nullptr);
  XAsyncBlock update{};
  update.queue = queue;
  CHECK(XblAchievementsUpdateAchievementAsync(context, xuid, "ACH_PERSIST", 100u, &update) ==
        XGR_S_OK);
  CHECK(XAsyncGetStatus(&update, true) == XGR_S_OK);
  CHECK(std::filesystem::exists(root / "profile" / "xbl_achievements.bin"));
  XblContextCloseHandle(context);
  XblCleanup();

  // A fresh init reads the persisted record back.
  CHECK(XblInitialize(&args) == XGR_S_OK);
  CHECK(XblContextCreateHandle(user, &context) == XGR_S_OK && context != nullptr);
  XAsyncBlock loaded{};
  loaded.queue = queue;
  CHECK(XblAchievementsGetAchievementAsync(context, xuid, "ACH_PERSIST", &loaded) == XGR_S_OK);
  XblAchievement ach{};
  CHECK(XblAchievementsGetAchievementResult(&loaded, &ach) == XGR_S_OK);
  CHECK(std::strcmp(ach.id, "ACH_PERSIST") == 0);
  CHECK(ach.progressState == 1u && ach.percentComplete == 100u);

  // A later update replaces the record, and the next init sees the new state.
  XAsyncBlock partial{};
  partial.queue = queue;
  CHECK(XblAchievementsUpdateAchievementAsync(context, xuid, "ACH_PERSIST", 40u, &partial) ==
        XGR_S_OK);
  CHECK(XAsyncGetStatus(&partial, true) == XGR_S_OK);
  XblContextCloseHandle(context);
  XblCleanup();
  CHECK(XblInitialize(&args) == XGR_S_OK);
  CHECK(XblContextCreateHandle(user, &context) == XGR_S_OK && context != nullptr);
  XAsyncBlock again{};
  again.queue = queue;
  CHECK(XblAchievementsGetAchievementAsync(context, xuid, "ACH_PERSIST", &again) == XGR_S_OK);
  XblAchievement partial_ach{};
  CHECK(XblAchievementsGetAchievementResult(&again, &partial_ach) == XGR_S_OK);
  CHECK(partial_ach.progressState == 3u && partial_ach.percentComplete == 40u);
  XblContextCloseHandle(context);
  XblCleanup();

#if defined(_WIN32)
  _putenv_s("BLACKWALL_SAVE_ROOT", previous_root.c_str());
#else
  if (previous_root.empty()) {
    unsetenv("BLACKWALL_SAVE_ROOT");
  } else {
    setenv("BLACKWALL_SAVE_ROOT", previous_root.c_str(), 1);
  }
#endif
  std::filesystem::remove_all(root, ec);
  return 0;
}

}  // namespace

int main() {
  CHECK(XGameRuntimeInitialize() == XGR_S_OK);

  XTaskQueueHandle queue = nullptr;
  CHECK(XTaskQueueCreate(XTaskQueueDispatchMode_ThreadPool, XTaskQueueDispatchMode_Manual,
                         &queue) == XGR_S_OK);
  XUserHandle user = AddDefaultUser(queue);
  CHECK(user != nullptr);

  int rc = Run(queue, user);
  if (rc == 0) {
    rc = RunPersistence(queue, user);
  }
  if (rc != 0) {
    return rc;
  }

  XUserCloseHandle(user);
  XTaskQueueTerminate(queue, true, nullptr, nullptr);
  XTaskQueueCloseHandle(queue);
  XGameRuntimeUninitialize();

  std::cout << "[test_xbl_offline] PASSED (offline profile, presence, achievements, statistics, "
               "multiplayer session state)\n";
  return 0;
}
