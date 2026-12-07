// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "blackwall/gdk/xgameruntime_abi.h"

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      std::cerr << "[test_xgameruntime_abi] FAILED: " #cond << " at line "     \
                << __LINE__ << "\n";                                           \
      return 1;                                                                \
    }                                                                          \
  } while (0)

namespace {

std::atomic<int> g_manual_work_hits{0};
std::atomic<int> g_delayed_hits{0};
std::atomic<int> g_monitor_hits{0};
std::atomic<int> g_async_work_hits{0};
std::atomic<int> g_async_comp_hits{0};
std::atomic<int> g_term_cb_hits{0};

std::atomic<int> g_custom_allocs{0};
std::atomic<int> g_custom_frees{0};

void BLACKWALL_GDK_CALLBACK ManualWorkCb(void *ctx, bool canceled) {
  if (!canceled && ctx) {
    auto *val = static_cast<int *>(ctx);
    *val += 10;
    g_manual_work_hits.fetch_add(1);
  }
}

void BLACKWALL_GDK_CALLBACK DelayedWorkCb(void * /*ctx*/, bool canceled) {
  if (!canceled) {
    g_delayed_hits.fetch_add(1);
  }
}

void BLACKWALL_GDK_CALLBACK MonitorCb(void * /*ctx*/, XTaskQueueHandle /*q*/,
                                      XTaskQueuePort /*port*/) {
  g_monitor_hits.fetch_add(1);
}

void BLACKWALL_GDK_CALLBACK TerminatedCb(void * /*ctx*/) {
  g_term_cb_hits.fetch_add(1);
}

XGameResult BLACKWALL_GDK_CALLBACK AsyncWorkFn(XAsyncBlock *block) {
  g_async_work_hits.fetch_add(1);
  if (block && block->context) {
    *static_cast<int *>(block->context) = 42;
  }
  return XGR_S_OK;
}

void BLACKWALL_GDK_CALLBACK AsyncCompletionFn(XAsyncBlock * /*block*/) {
  g_async_comp_hits.fetch_add(1);
}

bool BLACKWALL_GDK_CALLBACK EnumContainersCb(const XGameSaveContainerInfo *info,
                                             void *ctx) {
  auto *names = static_cast<std::vector<std::string> *>(ctx);
  if (info && info->name) {
    names->emplace_back(info->name);
  }
  return true;
}

bool BLACKWALL_GDK_CALLBACK EnumBlobsCb(const XGameSaveBlobInfo *info,
                                        void *ctx) {
  auto *names = static_cast<std::vector<std::string> *>(ctx);
  if (info && info->name) {
    names->emplace_back(info->name);
  }
  return true;
}

struct ReentrantEnum {
  XGameSaveProviderHandle provider = nullptr;
  int quota_calls = 0;
};

bool BLACKWALL_GDK_CALLBACK
ReentrantContainersCb(const XGameSaveContainerInfo * /*info*/, void *ctx) {
  auto *reentrant = static_cast<ReentrantEnum *>(ctx);
  int64_t quota = 0;
  if (XGameSaveGetRemainingQuota(reentrant->provider, &quota) == XGR_S_OK) {
    ++reentrant->quota_calls;
  }
  return true;
}

bool BLACKWALL_GDK_CALLBACK ReentrantBlobsCb(const XGameSaveBlobInfo * /*info*/,
                                             void *ctx) {
  auto *reentrant = static_cast<ReentrantEnum *>(ctx);
  int64_t quota = 0;
  if (XGameSaveGetRemainingQuota(reentrant->provider, &quota) == XGR_S_OK) {
    ++reentrant->quota_calls;
  }
  return true;
}

void *BLACKWALL_GDK_CALLBACK CustomAlloc(size_t sz, uint64_t attr) {
  g_custom_allocs.fetch_add(1);
  return XMemAllocDefault(sz, attr);
}

void BLACKWALL_GDK_CALLBACK CustomFree(void *ptr, uint64_t attr) {
  g_custom_frees.fetch_add(1);
  XMemFreeDefault(ptr, attr);
}

} // namespace

int main() {
  // Isolate GameSave directory for this test run.
  namespace fs = std::filesystem;
  fs::path sandbox = fs::temp_directory_path() / "blackwall_test_gamesave_abi";
  // Nested so that a name escaping the save root still lands in the sandbox.
  fs::path save_root = sandbox / "a" / "b" / "saves";
  std::error_code ec;
  fs::remove_all(sandbox, ec);
#if defined(_WIN32)
  _putenv_s("BLACKWALL_SAVE_ROOT", save_root.string().c_str());
#else
  setenv("BLACKWALL_SAVE_ROOT", save_root.string().c_str(), 1);
#endif

  // 1. Runtime init + feature probes + title ID
  CHECK(XGameRuntimeInitialize() == XGR_S_OK);

  bool avail = false;
  CHECK(XGameRuntimeIsFeatureAvailable(XGameRuntimeFeature_XTaskQueue,
                                       &avail) == XGR_S_OK &&
        avail);
  CHECK(XGameRuntimeIsFeatureAvailable(XGameRuntimeFeature_XAsync, &avail) ==
            XGR_S_OK &&
        avail);
  CHECK(XGameRuntimeIsFeatureAvailable(XGameRuntimeFeature_XUser, &avail) ==
            XGR_S_OK &&
        avail);
  CHECK(XGameRuntimeIsFeatureAvailable(XGameRuntimeFeature_XGameSave, &avail) ==
            XGR_S_OK &&
        avail);
  CHECK(XGameRuntimeIsFeatureAvailable(XGameRuntimeFeature_XMem, &avail) ==
            XGR_S_OK &&
        avail);

  uint32_t title_id = 0;
  CHECK(XGameGetXboxTitleId(&title_id) == XGR_S_OK && title_id != 0);

  // 2. XSystem
  CHECK(XSystemGetDeviceType() == 7u); // XboxScarlettAnaconda
  XSystemAnalyticsInfo analytics = XSystemGetAnalyticsInfo();
  CHECK(analytics.osVersion.major == 10);
  CHECK(std::strcmp(analytics.family, "Xbox") == 0);
  CHECK(std::strcmp(analytics.form, "Xbox Series X") == 0);

  XSystemRuntimeInfo rt_info = XSystemGetRuntimeInfo();
  CHECK(rt_info.runtimeVersion.major == 10);

  char buf[128]{};
  size_t used = 0;
  CHECK(XSystemGetAppSpecificDeviceId(4, buf, &used) ==
        XGR_E_NOT_SUFFICIENT_BUFFER);
  CHECK(used > 4);
  CHECK(XSystemGetAppSpecificDeviceId(sizeof(buf), buf, &used) == XGR_S_OK);
  CHECK(std::strlen(buf) > 0);

  CHECK(XSystemGetConsoleId(sizeof(buf), buf, &used) == XGR_S_OK);
  CHECK(std::strlen(buf) > 0);

  CHECK(XSystemGetXboxLiveSandboxId(sizeof(buf), buf, &used) == XGR_S_OK);
  CHECK(std::strcmp(buf, "RETAIL") == 0);

  // 3. XTaskQueue (manual + monitor + delayed + duplicate + terminate)
  XTaskQueueHandle manual_q = nullptr;
  CHECK(XTaskQueueCreate(XTaskQueueDispatchMode_Manual,
                         XTaskQueueDispatchMode_Manual, &manual_q) == XGR_S_OK);
  CHECK(manual_q != nullptr);
  CHECK(XSystemIsHandleValid(manual_q));

  XTaskQueueRegistrationToken mon_token{};
  CHECK(XTaskQueueRegisterMonitor(manual_q, nullptr, MonitorCb, &mon_token) ==
        XGR_S_OK);

  int counter = 5;
  CHECK(XTaskQueueSubmitCallback(manual_q, XTaskQueuePort_Work, &counter,
                                 ManualWorkCb) == XGR_S_OK);
  CHECK(g_monitor_hits.load() == 1);
  CHECK(XTaskQueueDispatch(manual_q, XTaskQueuePort_Work, 0) == true);
  CHECK(counter == 15);
  CHECK(g_manual_work_hits.load() == 1);
  CHECK(XTaskQueueDispatch(manual_q, XTaskQueuePort_Work, 0) == false);

  CHECK(XTaskQueueSubmitDelayedCallback(manual_q, XTaskQueuePort_Work, 25,
                                        nullptr, DelayedWorkCb) == XGR_S_OK);
  CHECK(XTaskQueueDispatch(manual_q, XTaskQueuePort_Work, 500) == true);
  CHECK(g_delayed_hits.load() == 1);

  XTaskQueueUnregisterMonitor(manual_q, mon_token);

  XTaskQueueHandle dup_q = nullptr;
  CHECK(XTaskQueueDuplicateHandle(manual_q, &dup_q) == XGR_S_OK &&
        dup_q == manual_q);
  XTaskQueueCloseHandle(dup_q);
  CHECK(XSystemIsHandleValid(manual_q)); // still alive (refcount 1)

  CHECK(XTaskQueueTerminate(manual_q, true, nullptr, TerminatedCb) == XGR_S_OK);
  CHECK(g_term_cb_hits.load() == 1);
  XTaskQueueCloseHandle(manual_q);
  CHECK(!XSystemIsHandleValid(manual_q));

  // Process default queue
  XTaskQueueHandle proc_q = nullptr;
  CHECK(XTaskQueueGetCurrentProcessTaskQueue(&proc_q) == true &&
        proc_q != nullptr);
  XTaskQueueCloseHandle(proc_q);

  // 4. XAsyncRun on ThreadPool queue
  XTaskQueueHandle tp_q = nullptr;
  CHECK(XTaskQueueCreate(XTaskQueueDispatchMode_ThreadPool,
                         XTaskQueueDispatchMode_Manual, &tp_q) == XGR_S_OK);

  int async_result_val = 0;
  XAsyncBlock async_block{};
  async_block.queue = tp_q;
  async_block.context = &async_result_val;
  async_block.callback = AsyncCompletionFn;
  CHECK(XAsyncRun(&async_block, AsyncWorkFn) == XGR_S_OK);
  CHECK(XAsyncGetStatus(&async_block, true) == XGR_S_OK);
  CHECK(async_result_val == 42);
  CHECK(g_async_work_hits.load() == 1);
  CHECK(XTaskQueueDispatch(tp_q, XTaskQueuePort_Completion, 500) == true);
  CHECK(g_async_comp_hits.load() == 1);

  // 5. XUser
  XAsyncBlock user_async{};
  user_async.queue = tp_q;
  CHECK(XUserAddAsync(XUserAddOptions_AddDefaultUserSilently, &user_async) ==
        XGR_S_OK);
  XUserHandle user = nullptr;
  CHECK(XUserAddResult(&user_async, &user) == XGR_S_OK && user != nullptr);
  CHECK(XSystemIsHandleValid(user));

  uint64_t xuid = 0;
  CHECK(XUserGetId(user, &xuid) == XGR_S_OK && xuid != 0);
  XUserLocalId local_id{};
  CHECK(XUserGetLocalId(user, &local_id) == XGR_S_OK && local_id.value != 0);

  char gt[64]{};
  size_t gt_used = 0;
  CHECK(XUserGetGamertag(user, XUserGamertagComponent_Classic, 2, gt,
                         &gt_used) == XGR_E_NOT_SUFFICIENT_BUFFER);
  CHECK(XUserGetGamertag(user, XUserGamertagComponent_Classic, sizeof(gt), gt,
                         &gt_used) == XGR_S_OK);
  CHECK(std::strlen(gt) > 0);
  CHECK(XUserGetGamertag(user, XUserGamertagComponent_UniqueModern, sizeof(gt),
                         gt, &gt_used) == XGR_S_OK);
  CHECK(std::strchr(gt, '#') != nullptr);

  XUserState ustate = XUserState_SignedOut;
  CHECK(XUserGetState(user, &ustate) == XGR_S_OK &&
        ustate == XUserState_SignedIn);
  XUserAgeGroup age = XUserAgeGroup_Unknown;
  CHECK(XUserGetAgeGroup(user, &age) == XGR_S_OK && age == XUserAgeGroup_Adult);
  bool is_guest = true;
  CHECK(XUserGetIsGuest(user, &is_guest) == XGR_S_OK && !is_guest);
  uint32_t max_users = 0;
  CHECK(XUserGetMaxUsers(&max_users) == XGR_S_OK && max_users >= 1);
  bool has_priv = false;
  XUserPrivilegeDenyReason deny = XUserPrivilegeDenyReason_Unknown;
  CHECK(XUserCheckPrivilege(user, XUserPrivilegeOptions_None,
                            XUserPrivilege_Multiplayer, &has_priv,
                            &deny) == XGR_S_OK);
  CHECK(has_priv && deny == XUserPrivilegeDenyReason_None);

  // 6. XGameSave (async init, write, sync + async read, enumerate, delete)
  XAsyncBlock save_init_async{};
  save_init_async.queue = tp_q;
  CHECK(XGameSaveInitializeProviderAsync(user,
                                         "00000000-0000-0000-0000-00005ca00001",
                                         false, &save_init_async) == XGR_S_OK);
  XGameSaveProviderHandle provider = nullptr;
  CHECK(XGameSaveInitializeProviderResult(&save_init_async, &provider) ==
            XGR_S_OK &&
        provider != nullptr);

  int64_t quota = 0;
  CHECK(XGameSaveGetRemainingQuota(provider, &quota) == XGR_S_OK && quota > 0);

  XGameSaveContainerHandle container = nullptr;
  CHECK(XGameSaveCreateContainer(provider, "slot_0", &container) == XGR_S_OK &&
        container != nullptr);

  // Names made only of dots resolve to the provider directory or above it.
  const fs::path sentinel = save_root / "sentinel";
  std::ofstream(sentinel).put('x');
  XGameSaveUpdateHandle dot_update = nullptr;
  CHECK(XGameSaveCreateUpdate(container, nullptr, &dot_update) == XGR_S_OK);
  for (const char *dots : {"..", ".", "..."}) {
    XGameSaveProviderHandle dot_provider = nullptr;
    XGameSaveContainerHandle dot_container = nullptr;
    XGameSaveBlob dot_blob{};
    uint32_t dot_count = 1;
    XAsyncBlock dot_async{};
    CHECK(XGameSaveDeleteContainer(provider, dots) == XGR_E_INVALIDARG);
    CHECK(XGameSaveCreateContainer(provider, dots, &dot_container) ==
          XGR_E_INVALIDARG);
    CHECK(XGameSaveInitializeProvider(user, dots, false, &dot_provider) ==
          XGR_E_INVALIDARG);
    CHECK(XGameSaveSubmitBlobWrite(dot_update, dots, nullptr, 0) ==
          XGR_E_INVALIDARG);
    CHECK(XGameSaveSubmitBlobDelete(dot_update, dots) == XGR_E_INVALIDARG);
    CHECK(XGameSaveReadBlobData(container, &dots, &dot_count, sizeof(dot_blob),
                                &dot_blob) == XGR_E_INVALIDARG);
    CHECK(XGameSaveReadBlobDataAsync(container, &dots, 1, &dot_async) ==
          XGR_E_INVALIDARG);
  }
  XGameSaveCloseUpdate(dot_update);
  CHECK(fs::exists(sentinel));

  XGameSaveUpdateHandle update = nullptr;
  CHECK(XGameSaveCreateUpdate(container, "Slot 0", &update) == XGR_S_OK &&
        update != nullptr);
  const std::string payload = "Blackwall_SaveData_v1_HP=100_LV=99";
  CHECK(XGameSaveSubmitBlobWrite(
            update, "profile.dat",
            reinterpret_cast<const uint8_t *>(payload.data()),
            payload.size()) == XGR_S_OK);

  XAsyncBlock submit_async{};
  submit_async.queue = tp_q;
  CHECK(XGameSaveSubmitUpdateAsync(update, &submit_async) == XGR_S_OK);
  CHECK(XGameSaveSubmitUpdateResult(&submit_async) == XGR_S_OK);
  XGameSaveCloseUpdate(update);

  // Enumerate containers & blobs
  std::vector<std::string> containers;
  CHECK(XGameSaveEnumerateContainerInfo(provider, &containers,
                                        EnumContainersCb) == XGR_S_OK);
  CHECK(containers.size() == 1 && containers[0] == "slot_0");

  std::vector<std::string> blobs;
  CHECK(XGameSaveEnumerateBlobInfo(container, &blobs, EnumBlobsCb) == XGR_S_OK);
  CHECK(blobs.size() == 1 && blobs[0] == "profile.dat");

  // Enumeration callbacks may call back into XGameSave
  ReentrantEnum reentrant{provider};
  CHECK(XGameSaveEnumerateContainerInfo(provider, &reentrant,
                                        ReentrantContainersCb) == XGR_S_OK);
  CHECK(reentrant.quota_calls == 1);
  CHECK(XGameSaveEnumerateBlobInfo(container, &reentrant, ReentrantBlobsCb) ==
        XGR_S_OK);
  CHECK(reentrant.quota_calls == 2);

  // Sync read
  const char *read_names[] = {"profile.dat"};
  uint32_t read_count = 1;
  std::vector<uint8_t> read_buf(1024, 0);
  auto *blob_out = reinterpret_cast<XGameSaveBlob *>(read_buf.data());
  CHECK(XGameSaveReadBlobData(container, read_names, &read_count,
                              read_buf.size(), blob_out) == XGR_S_OK);
  CHECK(read_count == 1);
  CHECK(blob_out[0].info.size == payload.size());
  CHECK(std::memcmp(blob_out[0].data, payload.data(), payload.size()) == 0);

  // Async read
  XAsyncBlock read_async{};
  read_async.queue = tp_q;
  CHECK(XGameSaveReadBlobDataAsync(container, read_names, 1, &read_async) ==
        XGR_S_OK);
  CHECK(XAsyncGetStatus(&read_async, true) == XGR_S_OK);
  size_t req_size = 0;
  CHECK(XAsyncGetResultSize(&read_async, &req_size) == XGR_S_OK &&
        req_size >= sizeof(XGameSaveBlob) + payload.size());
  std::vector<uint8_t> async_read_buf(req_size, 0);
  uint32_t async_read_count = 0;
  auto *async_blob_out =
      reinterpret_cast<XGameSaveBlob *>(async_read_buf.data());
  CHECK(XGameSaveReadBlobDataResult(&read_async, async_read_buf.size(),
                                    async_blob_out,
                                    &async_read_count) == XGR_S_OK);
  CHECK(async_read_count == 1);
  CHECK(async_blob_out[0].info.size == payload.size());
  CHECK(std::memcmp(async_blob_out[0].data, payload.data(), payload.size()) ==
        0);

  // Blob delete + verify empty enumeration
  XGameSaveUpdateHandle del_update = nullptr;
  CHECK(XGameSaveCreateUpdate(container, "Delete blob", &del_update) ==
        XGR_S_OK);
  CHECK(XGameSaveSubmitBlobDelete(del_update, "profile.dat") == XGR_S_OK);
  CHECK(XGameSaveSubmitUpdate(del_update) == XGR_S_OK);
  XGameSaveCloseUpdate(del_update);

  std::vector<std::string> blobs_after_del;
  CHECK(XGameSaveEnumerateBlobInfo(container, &blobs_after_del, EnumBlobsCb) ==
        XGR_S_OK);
  CHECK(blobs_after_del.empty());

  XGameSaveCloseContainer(container);
  CHECK(XGameSaveDeleteContainer(provider, "slot_0") == XGR_S_OK);
  XGameSaveCloseProvider(provider);

  // 7. XMem hooks & VirtualAlloc
  XMemAllocFunction *orig_alloc = nullptr;
  XMemFreeFunction *orig_free = nullptr;
  CHECK(XMemGetAllocationHooks(&orig_alloc, &orig_free) == XGR_S_OK);
  CHECK(orig_alloc != nullptr && orig_free != nullptr);

  CHECK(XMemSetAllocationHooks(CustomAlloc, CustomFree) == XGR_S_OK);
  void *mem = XMemAlloc(256, 0);
  CHECK(mem != nullptr);
  XMemFree(mem, 0);
  CHECK(g_custom_allocs.load() == 1 && g_custom_frees.load() == 1);
  CHECK(XMemSetAllocationHooks(nullptr, nullptr) == XGR_S_OK);

  void *vmem = XMemVirtualAlloc(nullptr, 65536, 0, 0, 0);
  CHECK(vmem != nullptr);
  std::memset(vmem, 0xAB, 4096);
  CHECK(XMemVirtualFree(vmem, 0, 0) == true);

  // The call a title makes: commit only, XMem flags 1, PAGE_READWRITE.
  vmem = XMemVirtualAlloc(nullptr, 3 * 4096 + 1, 0x1000, 1, 0x04);
  CHECK(vmem != nullptr);
  std::memset(vmem, 0xCD, 4 * 4096);
  CHECK(XMemVirtualFree(vmem, 0, 0) == true);

  // Console page sizes: 64 KB (0x20400000) and 2 MB (0x20000000).
  vmem = XMemVirtualAlloc(nullptr, 100, 0x20400000u | 0x3000, 1, 0x04);
  CHECK(vmem != nullptr && (reinterpret_cast<uintptr_t>(vmem) & 0xFFFF) == 0);
  std::memset(vmem, 0xEF, 0x10000);
  CHECK(XMemVirtualFree(vmem, 0, 0) == true);
  vmem = XMemVirtualAlloc(nullptr, 0x200001, 0x20000000u | 0x3000, 1, 0x04);
  CHECK(vmem != nullptr && (reinterpret_cast<uintptr_t>(vmem) & 0x1FFFFF) == 0);
  std::memset(vmem, 0x12, 0x400000);
  CHECK(XMemVirtualFree(vmem, 0, 0) == true);

  // MEM_GRAPHICS (0x10000000) + 64 KB pages (0x20400000) + MEM_RESERVE | MEM_COMMIT.
  vmem = XMemVirtualAlloc(nullptr, 4096, 0x10000000u | 0x20400000u | 0x3000u, 1, 0x04);
  CHECK(vmem != nullptr && (reinterpret_cast<uintptr_t>(vmem) & 0xFFFF) == 0);
  std::memset(vmem, 0x55, 0x10000);
  CHECK(XMemVirtualFree(vmem, 0, 0) == true);

  // 8. XThread
  CHECK(XThreadIsTimeSensitive() == false);
  CHECK(XThreadSetTimeSensitive(true) == XGR_S_OK);
  CHECK(XThreadIsTimeSensitive() == true);
  CHECK(XThreadSetTimeSensitive(false) == XGR_S_OK);
  XThreadAssertNotTimeSensitive();

  // 9. Extended XUser coverage (Find, GamerPicture, TokenAndSignature,
  // UI/Deferral)
  {
    XUserLocalId lid{};
    CHECK(XUserGetLocalId(user, &lid) == XGR_S_OK);
    uint64_t xuid = 0;
    CHECK(XUserGetId(user, &xuid) == XGR_S_OK);

    XUserHandle by_local = nullptr;
    CHECK(XUserFindUserByLocalId(lid, &by_local) == XGR_S_OK &&
          by_local != nullptr);
    CHECK(XUserCompare(user, by_local) == 0);
    XUserCloseHandle(by_local);

    XUserHandle by_id = nullptr;
    CHECK(XUserFindUserById(xuid, &by_id) == XGR_S_OK && by_id != nullptr);
    CHECK(XUserCompare(user, by_id) == 0);
    XUserCloseHandle(by_id);

    XUserHandle missing_user = nullptr;
    CHECK(XUserFindUserById(0xDEADull, &missing_user) != XGR_S_OK &&
          missing_user == nullptr);

    // GamerPicture
    XAsyncBlock pic_blk{};
    pic_blk.queue = tp_q;
    CHECK(XUserGetGamerPictureAsync(user, XUserGamerPictureSize_Small,
                                    &pic_blk) == XGR_S_OK);
    size_t pic_sz = 0;
    CHECK(XUserGetGamerPictureResultSize(&pic_blk, &pic_sz) == XGR_S_OK &&
          pic_sz >= 8);
    std::vector<uint8_t> pic_buf(pic_sz);
    size_t pic_used = 0;
    CHECK(XUserGetGamerPictureResult(&pic_blk, pic_buf.size(), pic_buf.data(),
                                     &pic_used) == XGR_S_OK);
    CHECK(pic_used == pic_sz && pic_buf[0] == 0x89 && pic_buf[1] == 'P');

    // TokenAndSignature (UTF-8)
    XAsyncBlock tok_blk{};
    tok_blk.queue = tp_q;
    CHECK(XUserGetTokenAndSignatureAsync(
              user, XUserGetTokenAndSignatureOptions_None, "GET",
              "https://example.invalid/", 0, nullptr, 0, nullptr,
              &tok_blk) == XGR_S_OK);
    size_t tok_sz = 0;
    CHECK(XUserGetTokenAndSignatureResultSize(&tok_blk, &tok_sz) == XGR_S_OK &&
          tok_sz > sizeof(XUserGetTokenAndSignatureData));
    std::vector<uint8_t> tok_buf(tok_sz);
    XUserGetTokenAndSignatureData *tok_data = nullptr;
    size_t tok_used = 0;
    CHECK(XUserGetTokenAndSignatureResult(&tok_blk, tok_buf.size(),
                                          tok_buf.data(), &tok_data,
                                          &tok_used) == XGR_S_OK);
    CHECK(tok_data != nullptr && tok_data->token != nullptr &&
          tok_data->signature != nullptr);
    CHECK(std::strncmp(tok_data->token, "XBL3.0 ", 7) == 0);
    CHECK(tok_used == tok_sz);

    // TokenAndSignature (UTF-16)
    XAsyncBlock tok16_blk{};
    tok16_blk.queue = tp_q;
    CHECK(XUserGetTokenAndSignatureUtf16Async(
              user, XUserGetTokenAndSignatureOptions_None, L"POST",
              L"https://example.invalid/", 0, nullptr, 0, nullptr,
              &tok16_blk) == XGR_S_OK);
    size_t tok16_sz = 0;
    CHECK(XUserGetTokenAndSignatureUtf16ResultSize(&tok16_blk, &tok16_sz) ==
              XGR_S_OK &&
          tok16_sz > sizeof(XUserGetTokenAndSignatureUtf16Data));
    std::vector<uint8_t> tok16_buf(tok16_sz);
    XUserGetTokenAndSignatureUtf16Data *tok16_data = nullptr;
    size_t tok16_used = 0;
    CHECK(XUserGetTokenAndSignatureUtf16Result(&tok16_blk, tok16_buf.size(),
                                               tok16_buf.data(), &tok16_data,
                                               &tok16_used) == XGR_S_OK);
    CHECK(tok16_data != nullptr && tok16_data->token != nullptr &&
          tok16_data->signature != nullptr);
    CHECK(std::wcsncmp(tok16_data->token, L"XBL3.0 ", 7) == 0);

    // UI & SignOutDeferral
    XAsyncBlock ui_blk{};
    ui_blk.queue = tp_q;
    CHECK(XUserResolvePrivilegeWithUiAsync(user, XUserPrivilegeOptions_None,
                                           XUserPrivilege_Multiplayer,
                                           &ui_blk) == XGR_S_OK);
    CHECK(XUserResolvePrivilegeWithUiResult(&ui_blk) == XGR_S_OK);

    XAsyncBlock iss_blk{};
    iss_blk.queue = tp_q;
    CHECK(XUserResolveIssueWithUiAsync(user, "https://example.invalid/",
                                       &iss_blk) == XGR_S_OK);
    CHECK(XUserResolveIssueWithUiResult(&iss_blk) == XGR_S_OK);

    XUserSignOutDeferralHandle deferral = nullptr;
    CHECK(XUserGetSignOutDeferral(&deferral) == XGR_S_OK &&
          deferral != nullptr);
    XUserCloseSignOutDeferralHandle(deferral);

    // Refcount & DuplicateHandle: closing one handle keeps the other valid
    XUserHandle dup_user = nullptr;
    CHECK(XUserDuplicateHandle(user, &dup_user) == XGR_S_OK &&
          dup_user == user);
    uint64_t dup_xuid = 0;
    CHECK(XUserGetId(dup_user, &dup_xuid) == XGR_S_OK && dup_xuid == xuid);
    XUserCloseHandle(dup_user);
    CHECK(XSystemIsHandleValid(user));

    // Gamertag component & insufficient-buffer / null-guard checks
    size_t gt_used = 0;
    CHECK(XUserGetGamertag(user, XUserGamertagComponent_UniqueModern, 0,
                           nullptr, &gt_used) == XGR_E_NOT_SUFFICIENT_BUFFER &&
          gt_used > 1);
    char tiny_gt[2]{};
    CHECK(XUserGetGamertag(user, XUserGamertagComponent_UniqueModern,
                           sizeof(tiny_gt), tiny_gt,
                           &gt_used) == XGR_E_NOT_SUFFICIENT_BUFFER);
    CHECK(XUserCheckPrivilege(nullptr, XUserPrivilegeOptions_None,
                              XUserPrivilege_Multiplayer, nullptr,
                              nullptr) == XGR_E_INVALIDARG);

    // TokenAndSignature insufficient-buffer check
    XAsyncBlock tok_small{};
    tok_small.queue = tp_q;
    CHECK(XUserGetTokenAndSignatureAsync(
              user, XUserGetTokenAndSignatureOptions_ForceRefresh, "POST",
              "https://example.invalid/", 0, nullptr, 0, nullptr,
              &tok_small) == XGR_S_OK);
    uint8_t small_tok_buf[8]{};
    XUserGetTokenAndSignatureData *small_ptr = nullptr;
    CHECK(XUserGetTokenAndSignatureResult(&tok_small, sizeof(small_tok_buf),
                                          small_tok_buf, &small_ptr, nullptr) ==
          XGR_E_NOT_SUFFICIENT_BUFFER);
    CHECK(small_ptr == nullptr);
    // Drain the still-valid async result cleanly
    size_t full_sz = 0;
    CHECK(XUserGetTokenAndSignatureResultSize(&tok_small, &full_sz) ==
          XGR_S_OK);
    std::vector<uint8_t> drain_buf(full_sz);
    CHECK(XUserGetTokenAndSignatureResult(&tok_small, drain_buf.size(),
                                          drain_buf.data(), &small_ptr,
                                          nullptr) == XGR_S_OK);

    // Change-event registration invalid args & double-unregister
    XTaskQueueRegistrationToken ch_tok{};
    CHECK(XUserRegisterForChangeEvent(nullptr, nullptr, nullptr, &ch_tok) ==
          XGR_E_INVALIDARG);
    auto dummy_cb = [](void *, XUserLocalId, uint32_t) {};
    CHECK(XUserRegisterForChangeEvent(tp_q, nullptr, +dummy_cb, &ch_tok) ==
          XGR_S_OK);
    CHECK(XUserUnregisterForChangeEvent(ch_tok, true) == true);
    CHECK(XUserUnregisterForChangeEvent(XTaskQueueRegistrationToken{}, true) ==
          false);

    // Manual-queue XGameSave async quota & delete verification
    XTaskQueueHandle m_q = nullptr;
    CHECK(XTaskQueueCreate(XTaskQueueDispatchMode_Manual,
                           XTaskQueueDispatchMode_Manual, &m_q) == XGR_S_OK);
    XGameSaveProviderHandle gs_prov = nullptr;
    CHECK(XGameSaveInitializeProvider(user, "test_cfg_deep", false, &gs_prov) ==
          XGR_S_OK);

    XAsyncBlock q_before{};
    q_before.queue = m_q;
    CHECK(XGameSaveGetRemainingQuotaAsync(gs_prov, &q_before) == XGR_S_OK);
    CHECK(XTaskQueueDispatch(m_q, XTaskQueuePort_Work, 100) == true);
    int64_t quota1 = 0;
    CHECK(XGameSaveGetRemainingQuotaResult(&q_before, &quota1) == XGR_S_OK &&
          quota1 > 0);

    XGameSaveContainerHandle c_deep = nullptr;
    CHECK(XGameSaveCreateContainer(gs_prov, "deep_slot", &c_deep) == XGR_S_OK);
    XGameSaveUpdateHandle upd_deep = nullptr;
    CHECK(XGameSaveCreateUpdate(c_deep, "Deep Slot", &upd_deep) == XGR_S_OK);
    std::vector<uint8_t> big_blob(4096, 0x5A);
    CHECK(XGameSaveSubmitBlobWrite(upd_deep, "payload", big_blob.data(),
                                   big_blob.size()) == XGR_S_OK);
    CHECK(XGameSaveSubmitUpdate(upd_deep) == XGR_S_OK);
    XGameSaveCloseUpdate(upd_deep);
    XGameSaveCloseContainer(c_deep);

    XAsyncBlock q_after{};
    q_after.queue = m_q;
    CHECK(XGameSaveGetRemainingQuotaAsync(gs_prov, &q_after) == XGR_S_OK);
    CHECK(XTaskQueueDispatch(m_q, XTaskQueuePort_Work, 100) == true);
    int64_t quota2 = 0;
    CHECK(XGameSaveGetRemainingQuotaResult(&q_after, &quota2) == XGR_S_OK);
    CHECK(quota1 - quota2 >= static_cast<int64_t>(big_blob.size()));

    XAsyncBlock del_deep{};
    del_deep.queue = m_q;
    CHECK(XGameSaveDeleteContainerAsync(gs_prov, "deep_slot", &del_deep) ==
          XGR_S_OK);
    CHECK(XTaskQueueDispatch(m_q, XTaskQueuePort_Work, 100) == true);
    CHECK(XGameSaveDeleteContainerResult(&del_deep) == XGR_S_OK);

    std::vector<std::string> remaining_containers;
    CHECK(XGameSaveEnumerateContainerInfo(gs_prov, &remaining_containers,
                                          EnumContainersCb) == XGR_S_OK);
    for (const auto &cname : remaining_containers) {
      CHECK(cname != "deep_slot");
    }

    XGameSaveCloseProvider(gs_prov);
    XTaskQueueTerminate(m_q, true, nullptr, nullptr);
    XTaskQueueCloseHandle(m_q);
  }

  // 10. Rigid stress, cancellation, and hostile-input tests
  {
    // Null / hostile argument guards
    CHECK(XUserCompare(nullptr, nullptr) == 0);
    CHECK(XUserCompare(user, nullptr) > 0);
    CHECK(XUserCompare(nullptr, user) < 0);
    XUserCloseSignOutDeferralHandle(nullptr);

    XAsyncBlock bad_blk{};
    bad_blk.queue = tp_q;
    CHECK(XUserGetTokenAndSignatureAsync(
              nullptr, XUserGetTokenAndSignatureOptions_None, "GET",
              "https://x/", 0, nullptr, 0, nullptr,
              &bad_blk) == XGR_E_INVALIDARG);
    CHECK(XUserGetTokenAndSignatureAsync(
              user, XUserGetTokenAndSignatureOptions_None, nullptr,
              "https://x/", 0, nullptr, 0, nullptr,
              &bad_blk) == XGR_E_INVALIDARG);
    CHECK(XUserGetTokenAndSignatureAsync(
              user, XUserGetTokenAndSignatureOptions_None, "GET", nullptr, 0,
              nullptr, 0, nullptr, &bad_blk) == XGR_E_INVALIDARG);
    CHECK(XUserGetTokenAndSignatureAsync(
              user, XUserGetTokenAndSignatureOptions_None, "GET", "https://x/",
              0, nullptr, 0, nullptr, nullptr) == XGR_E_INVALIDARG);

    // Exact header-only buffer (too small for token/signature strings)
    XAsyncBlock hdr_only{};
    hdr_only.queue = tp_q;
    CHECK(XUserGetTokenAndSignatureAsync(
              user, XUserGetTokenAndSignatureOptions_None, "GET", "https://x/",
              0, nullptr, 0, nullptr, &hdr_only) == XGR_S_OK);
    uint8_t exact_hdr[sizeof(XUserGetTokenAndSignatureData)]{};
    XUserGetTokenAndSignatureData *ptr = nullptr;
    CHECK(XUserGetTokenAndSignatureResult(&hdr_only, sizeof(exact_hdr),
                                          exact_hdr, &ptr, nullptr) ==
          XGR_E_NOT_SUFFICIENT_BUFFER);
    CHECK(XUserGetTokenAndSignatureResult(&hdr_only, sizeof(exact_hdr),
                                          exact_hdr, nullptr,
                                          nullptr) == XGR_E_INVALIDARG);
    size_t hdr_sz = 0;
    CHECK(XUserGetTokenAndSignatureResultSize(&hdr_only, &hdr_sz) == XGR_S_OK);
    std::vector<uint8_t> ok_buf(hdr_sz);
    CHECK(XUserGetTokenAndSignatureResult(&hdr_only, ok_buf.size(),
                                          ok_buf.data(), &ptr,
                                          nullptr) == XGR_S_OK);

    // Cancellation before manual queue dispatch
    XTaskQueueHandle cancel_q = nullptr;
    CHECK(XTaskQueueCreate(XTaskQueueDispatchMode_Manual,
                           XTaskQueueDispatchMode_Manual,
                           &cancel_q) == XGR_S_OK);
    XAsyncBlock cancel_tok{};
    cancel_tok.queue = cancel_q;
    CHECK(XUserGetTokenAndSignatureAsync(
              user, XUserGetTokenAndSignatureOptions_None, "GET", "https://x/",
              0, nullptr, 0, nullptr, &cancel_tok) == XGR_S_OK);
    XAsyncCancel(&cancel_tok);
    XTaskQueueDispatch(cancel_q, XTaskQueuePort_Work, 50);
    const XGameResult cancel_hr = XAsyncGetStatus(&cancel_tok, false);
    CHECK(cancel_hr == static_cast<XGameResult>(0x80004004u) ||
          cancel_hr == XGR_S_OK);
    if (cancel_hr == XGR_S_OK) {
      size_t csz = 0;
      CHECK(XUserGetTokenAndSignatureResultSize(&cancel_tok, &csz) == XGR_S_OK);
      std::vector<uint8_t> cbuf(csz);
      XUserGetTokenAndSignatureData *cptr = nullptr;
      CHECK(XUserGetTokenAndSignatureResult(&cancel_tok, cbuf.size(),
                                            cbuf.data(), &cptr,
                                            nullptr) == XGR_S_OK);
    }
    XTaskQueueTerminate(cancel_q, true, nullptr, nullptr);
    XTaskQueueCloseHandle(cancel_q);

    // XGameSave hostile inputs
    XGameSaveProviderHandle gs2 = nullptr;
    CHECK(XGameSaveInitializeProvider(user, "test_cfg_rigid", false, &gs2) ==
          XGR_S_OK);
    XAsyncBlock gs_bad{};
    gs_bad.queue = tp_q;
    CHECK(XGameSaveGetRemainingQuotaAsync(nullptr, &gs_bad) ==
          XGR_E_INVALIDARG);
    CHECK(XGameSaveGetRemainingQuotaAsync(gs2, nullptr) == XGR_E_INVALIDARG);
    CHECK(XGameSaveDeleteContainerAsync(gs2, "", &gs_bad) == XGR_E_INVALIDARG);
    CHECK(XGameSaveDeleteContainerAsync(gs2, nullptr, &gs_bad) ==
          XGR_E_INVALIDARG);
    // Deleting a non-existent valid container succeeds idempotently
    CHECK(XGameSaveDeleteContainerAsync(gs2, "never_created_slot", &gs_bad) ==
          XGR_S_OK);
    CHECK(XGameSaveDeleteContainerResult(&gs_bad) == XGR_S_OK);
    XGameSaveCloseProvider(gs2);

    // Multi-threaded concurrency stress (4 threads x 25 iterations)
    std::atomic<int> thread_failures{0};
    uint64_t expected_xuid = 0;
    CHECK(XUserGetId(user, &expected_xuid) == XGR_S_OK);
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
      workers.emplace_back([&, expected_xuid]() {
        for (int iter = 0; iter < 25; ++iter) {
          XUserHandle found = nullptr;
          if (XUserFindUserById(expected_xuid, &found) != XGR_S_OK || !found) {
            thread_failures.fetch_add(1);
            continue;
          }
          XAsyncBlock b{};
          b.queue = tp_q;
          if (XUserGetTokenAndSignatureAsync(
                  found, XUserGetTokenAndSignatureOptions_None, "GET",
                  "https://x/", 0, nullptr, 0, nullptr, &b) != XGR_S_OK) {
            thread_failures.fetch_add(1);
            XUserCloseHandle(found);
            continue;
          }
          size_t sz = 0;
          if (XUserGetTokenAndSignatureResultSize(&b, &sz) != XGR_S_OK ||
              sz == 0) {
            thread_failures.fetch_add(1);
            XUserCloseHandle(found);
            continue;
          }
          std::vector<uint8_t> buf(sz);
          XUserGetTokenAndSignatureData *d = nullptr;
          if (XUserGetTokenAndSignatureResult(&b, buf.size(), buf.data(), &d,
                                              nullptr) != XGR_S_OK ||
              !d || !d->token || std::strncmp(d->token, "XBL3.0 ", 7) != 0) {
            thread_failures.fetch_add(1);
          }
          XUserCloseHandle(found);
        }
      });
    }
    for (auto &w : workers) {
      w.join();
    }
    CHECK(thread_failures.load() == 0);

    // XMem physical-virtual aliasing via xgameruntime.dll
    uint64_t phys_id = 0;
    CHECK(XMemAllocatePhysical(128u * 1024u, 65536ull, 1u, &phys_id) == XGR_S_OK);
    CHECK(phys_id != 0);
    void *alias_a = nullptr;
    void *alias_b = nullptr;
    CHECK(XMemMapVirtual(phys_id, 0, 65536u, 0u, &alias_a) == XGR_S_OK);
    CHECK(XMemMapVirtual(phys_id, 0, 65536u, 1u, &alias_b) == XGR_S_OK);
    CHECK(alias_a != nullptr && alias_b != nullptr && alias_a != alias_b);
    *reinterpret_cast<volatile uint32_t *>(alias_a) = 0xCAFEBABEu;
    CHECK(*reinterpret_cast<volatile uint32_t *>(alias_b) == 0xCAFEBABEu);
    XMEM_PHYSICAL_MEMORY_STATS xstats{};
    CHECK(XMemGetPhysicalMemoryStats(&xstats) == XGR_S_OK);
    CHECK(xstats.ActivePhysicalCount >= 1);
    CHECK(xstats.ActiveVirtualMappingCount >= 2);
    XMEM_TITLE_MEMORY_INFO tinfo{};
    CHECK(XMemGetTitleMemoryInfo(&tinfo) == XGR_S_OK);
    CHECK(tinfo.TotalTitleMemoryBytes > tinfo.AllocatedPhysicalBytes);
    CHECK(XThreadGetCurrentThreadId() != 0);
    CHECK(XMemUnmapVirtual(alias_a) == XGR_S_OK);
    CHECK(XMemUnmapVirtual(alias_b) == XGR_S_OK);
    CHECK(XMemFreePhysical(phys_id) == XGR_S_OK);

    // XSAPI (Xbl*) & WinRT (XWinRT*) offline HLE
    XblInitArgs xbl_args{};
    xbl_args.queue = tp_q;
    xbl_args.scid = "00000000-0000-0000-0000-000000001234";
    CHECK(XblInitialize(&xbl_args) == XGR_S_OK);
    XblContextHandle xbl_ctx = nullptr;
    CHECK(XblContextCreateHandle(user, &xbl_ctx) == XGR_S_OK);
    CHECK(xbl_ctx != nullptr);

    XAsyncBlock prof_async{};
    prof_async.queue = tp_q;
    CHECK(XblProfileGetUserProfileAsync(xbl_ctx, 0, &prof_async) == XGR_S_OK);
    CHECK(XAsyncGetStatus(&prof_async, true) == XGR_S_OK);
    XblUserProfile prof{};
    CHECK(XblProfileGetUserProfileResult(&prof_async, &prof) == XGR_S_OK);
    CHECK(std::strcmp(prof.gamertag, "Blackwall") == 0 && prof.gamerscore == 1000u);

    XAsyncBlock ach_upd{};
    ach_upd.queue = tp_q;
    CHECK(XblAchievementsUpdateAchievementAsync(xbl_ctx, prof.xboxUserId, "ACH_1", 100u, &ach_upd) == XGR_S_OK);
    CHECK(XAsyncGetStatus(&ach_upd, true) == XGR_S_OK);
    XAsyncBlock ach_get{};
    ach_get.queue = tp_q;
    CHECK(XblAchievementsGetAchievementsForTitleIdAsync(xbl_ctx, prof.xboxUserId, 0, 0, true, 0, 0, 10, &ach_get) == XGR_S_OK);
    CHECK(XAsyncGetStatus(&ach_get, true) == XGR_S_OK);
    XblAchievementsResultHandle ach_res = nullptr;
    CHECK(XblAchievementsGetAchievementsForTitleIdResult(&ach_get, &ach_res) == XGR_S_OK);
    const XblAchievement *ach_ptr = nullptr;
    size_t ach_cnt = 0;
    CHECK(XblAchievementsResultGetAchievements(ach_res, &ach_ptr, &ach_cnt) == XGR_S_OK);
    CHECK(ach_cnt == 1 && ach_ptr && ach_ptr[0].progressState == 1u);
    XblAchievementsResultCloseHandle(ach_res);

    XblMultiplayerSessionHandle mp_sess = nullptr;
    CHECK(XblMultiplayerCreateSessionHandle(prof.xboxUserId, xbl_args.scid, "Match", "Lobby1", &mp_sess) == XGR_S_OK);
    CHECK(XblMultiplayerSessionJoin(mp_sess, "{}", true, true) == XGR_S_OK);
    XblMultiplayerSessionCloseHandle(mp_sess);
    XblContextCloseHandle(xbl_ctx);
    XblCleanup();

    CHECK(XWinRTInitialize(1) == XGR_S_OK);
    XWinRTStringHandle hstr = nullptr;
    CHECK(XWinRTCreateString("Windows.Xbox.System", 19, &hstr) == XGR_S_OK);
    uint32_t hlen = 0;
    CHECK(std::strcmp(XWinRTGetStringRawBuffer(hstr, &hlen), "Windows.Xbox.System") == 0 && hlen == 19);
    XWinRTDeleteString(hstr);
    XWinRTUninitialize();
  }

  // F18 parity tail tests
  {
    CHECK(!XTaskQueueIsTerminated(tp_q));
    XTaskQueueHandle term_q = nullptr;
    CHECK(XTaskQueueCreate(XTaskQueueDispatchMode_Manual, XTaskQueueDispatchMode_Manual, &term_q) == XGR_S_OK);
    CHECK(!XTaskQueueIsTerminated(term_q));
    CHECK(XTaskQueueTerminate(term_q, true, nullptr, nullptr) == XGR_S_OK);
    CHECK(XTaskQueueIsTerminated(term_q));
    XTaskQueueCloseHandle(term_q);

    CHECK(XSystemGetProcessHandle() != nullptr);
    CHECK(XSystemGetConsoleType() == XSystemGetDeviceType());

    CHECK(XMemGetPageSize(0) == 4096u);
    CHECK(XMemGetPageSize(0x20000000ULL) == 65536u);
    CHECK(XMemGetPageSize(0x40000000ULL) == 4u * 1024u * 1024u);
    CHECK(XMemUnmapPhysicalPages(nullptr, 0) == 0);

    XGameSaveProviderHandle gs_p = nullptr;
    CHECK(XGameSaveInitializeProvider(user, "00000000-0000-0000-0000-000000000000", false, &gs_p) == XGR_S_OK);
    XGameSaveContainerHandle gs_c = nullptr;
    CHECK(XGameSaveCreateContainer(gs_p, "f18_tail", &gs_c) == XGR_S_OK);
    XGameSaveUpdateHandle gs_u = nullptr;
    CHECK(XGameSaveCreateUpdate(gs_c, "f18_tail", &gs_u) == XGR_S_OK);
    const uint8_t payload[4] = {1, 2, 3, 4};
    CHECK(XGameSaveSubmitBlobWrite(gs_u, "alpha_blob", payload, sizeof(payload)) == XGR_S_OK);
    CHECK(XGameSaveSubmitBlobWrite(gs_u, "beta_blob", payload, sizeof(payload)) == XGR_S_OK);
    CHECK(XGameSaveSubmitUpdate(gs_u) == XGR_S_OK);
    XGameSaveCloseUpdate(gs_u);

    int c_hits = 0;
    CHECK(XGameSaveEnumerateContainerInfoByName(
              gs_p, "f18_", &c_hits,
              [](const XGameSaveContainerInfo*, void* ctx) -> bool {
                ++(*static_cast<int*>(ctx));
                return true;
              }) == XGR_S_OK);
    CHECK(c_hits >= 1);

    int exact_hits = 0;
    CHECK(XGameSaveGetContainerInfo(
              gs_p, "f18_tail", &exact_hits,
              [](const XGameSaveContainerInfo* info, void* ctx) -> bool {
                if (std::strcmp(info->name, "f18_tail") == 0) {
                  ++(*static_cast<int*>(ctx));
                }
                return true;
              }) == XGR_S_OK);
    CHECK(exact_hits == 1);

    int b_hits = 0;
    CHECK(XGameSaveEnumerateBlobInfoByName(
              gs_c, "alpha_", &b_hits,
              [](const XGameSaveBlobInfo*, void* ctx) -> bool {
                ++(*static_cast<int*>(ctx));
                return true;
              }) == XGR_S_OK);
    CHECK(b_hits == 1);

    XGameSaveCloseContainer(gs_c);
    XGameSaveCloseProvider(gs_p);
  }

  // Cleanup
  XUserCloseHandle(user);
  XTaskQueueTerminate(tp_q, true, nullptr, nullptr);
  XTaskQueueCloseHandle(tp_q);
  XGameRuntimeUninitialize();

  fs::remove_all(sandbox, ec);

  std::cout << "[test_xgameruntime_abi] PASSED (XTaskQueue, XAsync, XSystem, "
               "XUser, XGameSave, XMem, XThread)\n";
  return 0;
}
