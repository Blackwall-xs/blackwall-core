// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Offline XSAPI: the Xbl* surfaces a title queries during boot (profile,
// presence, achievements, statistics and multiplayer session handles) answer
// with the same deterministic offline data every run. No Xbox Live request is
// made, and a title that never initializes XSAPI is told so instead of being
// handed a live-looking answer.
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

#include "blackwall/gdk/xgameruntime_abi.h"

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

}  // namespace

int main() {
  CHECK(XGameRuntimeInitialize() == XGR_S_OK);

  XTaskQueueHandle queue = nullptr;
  CHECK(XTaskQueueCreate(XTaskQueueDispatchMode_ThreadPool, XTaskQueueDispatchMode_Manual,
                         &queue) == XGR_S_OK);
  XUserHandle user = AddDefaultUser(queue);
  CHECK(user != nullptr);

  const int rc = Run(queue, user);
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
