// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#define _CRT_SECURE_NO_WARNINGS

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <io.h>
#include <process.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "blackwall/core/config.h"
#include "blackwall/gdk/xgameruntime_abi.h"
#include "blackwall/runtime/emulator.h"
#include "blackwall/runtime/virtual_drive.h"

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

// XPackage enumeration callbacks and the state they collect (issue #1079).
struct PackageEnumerationState {
  uint32_t packages = 0;
  std::string package_id;
  std::string display_name;
  uint32_t kind = 99;
  bool installing = true;
  uint32_t index = 99;
  uint32_t count = 0;
  std::string title_id;
  uint32_t features = 0;
  std::string feature_id;
  bool hidden = true;
  uint32_t chunks = 0;
  uint32_t chunk_ids = 0;
  std::vector<std::string> chunk_tags;
  bool all_ready = true;
};

bool BLACKWALL_GDK_CALLBACK CollectPackageCb(void *ctx, const XPackageDetails *details) {
  auto *state = static_cast<PackageEnumerationState *>(ctx);
  if (state && details) {
    ++state->packages;
    state->package_id = details->packageIdentifier ? details->packageIdentifier : "";
    state->display_name = details->displayName ? details->displayName : "";
    state->title_id = details->titleID ? details->titleID : "";
    state->kind = details->kind;
    state->installing = details->installing;
    state->index = details->index;
    state->count = details->count;
  }
  return true;
}

bool BLACKWALL_GDK_CALLBACK CollectFeatureCb(void *ctx, const XPackageFeature *feature) {
  auto *state = static_cast<PackageEnumerationState *>(ctx);
  if (state && feature) {
    ++state->features;
    state->feature_id = feature->id ? feature->id : "";
    state->hidden = feature->hidden;
  }
  return true;
}

bool BLACKWALL_GDK_CALLBACK CollectChunkCb(void *ctx, const XPackageChunkSelector *selector,
                                          XPackageChunkAvailability availability) {
  auto *state = static_cast<PackageEnumerationState *>(ctx);
  if (state && selector) {
    ++state->chunks;
    if (selector->type == XPackageChunkSelectorType_ChunkId) {
      ++state->chunk_ids;
    } else if (selector->tag) {
      state->chunk_tags.emplace_back(selector->tag);
    }
    if (availability != XPackageChunkAvailability_Ready) state->all_ready = false;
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

// A vtable slot of a QueryApiImpl table object, at its zero-based index.
template <typename Fn> Fn TableSlot(void *obj, int index) {
  void **vtbl = *reinterpret_cast<void ***>(obj);
  return reinterpret_cast<Fn>(vtbl[index]);
}

// The running process id, so a capture file name is unique per process and
// two concurrent test runs on one host cannot truncate or delete each other's.
long CurrentProcessId() {
#if defined(_WIN32)
  return static_cast<long>(_getpid());
#else
  return static_cast<long>(getpid());
#endif
}

// Captures what a call writes to stderr, so a test can check the slot name an
// unimplemented table slot logs. Windows CRT descriptor only; the non-Windows
// build captures nothing.
class StderrCapture {
public:
  explicit StderrCapture(const char *path) {
#if defined(_WIN32)
    path_ = path;
    saved_fd_ = _dup(_fileno(stderr));
    if (fopen_s(&file_, path_.c_str(), "w+") != 0) {
      file_ = nullptr;
    }
    if (file_ != nullptr) {
      _dup2(_fileno(file_), _fileno(stderr));
    }
#else
    (void)path;
#endif
  }

  ~StderrCapture() {
#if defined(_WIN32)
    if (saved_fd_ >= 0) {
      std::fflush(stderr);
      _dup2(saved_fd_, _fileno(stderr));
      _close(saved_fd_);
    }
    if (file_ != nullptr) {
      std::fclose(file_);
    }
#endif
  }

  StderrCapture(const StderrCapture &) = delete;
  StderrCapture &operator=(const StderrCapture &) = delete;

  std::string Text() {
#if defined(_WIN32)
    std::fflush(stderr);
    if (file_ == nullptr) {
      return {};
    }
    std::fflush(file_);
    if (std::fseek(file_, 0, SEEK_SET) != 0) {
      return {};
    }
    std::string out;
    char buffer[256];
    size_t got = 0;
    while ((got = std::fread(buffer, 1, sizeof(buffer), file_)) > 0) {
      out.append(buffer, got);
    }
    return out;
#else
    return {};
#endif
  }

private:
#if defined(_WIN32)
  std::string path_;
  std::FILE *file_ = nullptr;
  int saved_fd_ = -1;
#endif
};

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

  // 4b. Tier-1 QueryApiImpl COM slots reject unmapped calls instead of
  // dereferencing their first argument as an XAsyncBlock*, the speech stream
  // emits a valid 44-byte RIFF/WAVE PCM header, and the HDR slot reflects
  // BLACKWALL_HDR10.
  {
    struct Guid16 {
      uint32_t data1;
      uint16_t data2;
      uint16_t data3;
      uint8_t data4[8];
    };
    constexpr Guid16 kApiStore = {
        0x0DD112ACu, 0x7C24u, 0x448Cu,
        {0xB9, 0x2B, 0x39, 0x60, 0xFB, 0x5B, 0xD3, 0x0C}};
    constexpr Guid16 kIidStore2026 = {
        0xB09D803Cu, 0x2414u, 0x4A05u,
        {0x82, 0xC6, 0x66, 0xDF, 0xDC, 0x9E, 0x9A, 0x44}};
    constexpr Guid16 kApiGameUi = {
        0xDFCD4649u, 0x4FF8u, 0x4043u,
        {0xBA, 0x07, 0x35, 0xD6, 0x07, 0xDF, 0x98, 0xB0}};
    constexpr Guid16 kIidGameUi2026 = {
        0xEAF669DFu, 0x5542u, 0x4590u,
        {0x99, 0xA3, 0x8D, 0xC0, 0x61, 0xF8, 0x37, 0xCC}};
    constexpr Guid16 kApiSpeech = {
        0x3E241977u, 0x6237u, 0x41E9u,
        {0x85, 0x59, 0x10, 0x2C, 0x2D, 0x99, 0x83, 0xF1}};
    constexpr Guid16 kIidSpeech = {
        0xD722B373u, 0x8C4Du, 0x4692u,
        {0x9E, 0x51, 0xD6, 0xAD, 0x9B, 0x37, 0xAA, 0x7D}};
    constexpr Guid16 kApiHdr = {
        0x03F0FE74u, 0xFDD9u, 0x4E5Cu,
        {0xB6, 0x30, 0xF9, 0x33, 0x9C, 0x47, 0xAC, 0xC5}};
    constexpr Guid16 kIidHdr = {
        0x35F07670u, 0x706Eu, 0x4BFBu,
        {0x94, 0x76, 0x09, 0x07, 0x98, 0xC5, 0xEB, 0xF3}};
    using FnRelease = uint32_t(BLACKWALL_GDK_CALLBACK *)(void *);
    using FnUnimpl = XGameResult(BLACKWALL_GDK_CALLBACK *)(
        void *, uintptr_t, uintptr_t, uintptr_t);
    using FnSpeechCreate = XGameResult(BLACKWALL_GDK_CALLBACK *)(void *, void **);
    using FnSpeechStream = XGameResult(BLACKWALL_GDK_CALLBACK *)(
        void *, void *, const char *, void **);
    using FnSpeechSize = XGameResult(BLACKWALL_GDK_CALLBACK *)(void *, void *, size_t *);
    using FnSpeechData = XGameResult(BLACKWALL_GDK_CALLBACK *)(
        void *, void *, size_t, void *, size_t *);
    using FnTryHdr = int32_t(BLACKWALL_GDK_CALLBACK *)(void *, uint32_t *, void *);
    auto set_env = [](const char *name, const char *value) {
#if defined(_WIN32)
      _putenv_s(name, value ? value : "");
#else
      if (value) {
        setenv(name, value, 1);
      } else {
        unsetenv(name);
      }
#endif
    };

    void *store = nullptr;
    CHECK(QueryApiImpl(&kApiStore, &kIidStore2026, &store) == XGR_S_OK &&
          store != nullptr);
    CHECK(TableSlot<FnUnimpl>(store, 7)(store, 0x1234u, 0u, 0u) == XGR_E_NOTIMPL);
    CHECK(TableSlot<FnUnimpl>(store, 11)(store, 0x1234u, 0u, 0u) == XGR_E_NOTIMPL);
    CHECK(TableSlot<FnRelease>(store, 2)(store) == 0u);

    void *ui = nullptr;
    CHECK(QueryApiImpl(&kApiGameUi, &kIidGameUi2026, &ui) == XGR_S_OK &&
          ui != nullptr);
    CHECK(TableSlot<FnUnimpl>(ui, 3)(ui, 0x1234u, 0u, 0u) == XGR_E_NOTIMPL);
    CHECK(TableSlot<FnUnimpl>(ui, 16)(ui, 0x1234u, 0u, 0u) == XGR_E_NOTIMPL);
    CHECK(TableSlot<FnRelease>(ui, 2)(ui) == 0u);

    void *speech = nullptr;
    CHECK(QueryApiImpl(&kApiSpeech, &kIidSpeech, &speech) == XGR_S_OK &&
          speech != nullptr);
    CHECK(TableSlot<FnUnimpl>(speech, 3)(speech, 0x1234u, 0u, 0u) == XGR_E_NOTIMPL);
    CHECK(TableSlot<FnUnimpl>(speech, 20)(speech, 0x1234u, 0u, 0u) == XGR_E_NOTIMPL);
    void *synth = nullptr;
    void *stream = nullptr;
    CHECK(TableSlot<FnSpeechCreate>(speech, 9)(speech, &synth) == XGR_S_OK &&
          synth != nullptr);
    CHECK(TableSlot<FnSpeechStream>(speech, 13)(speech, synth, "Hello", &stream) ==
              XGR_S_OK &&
          stream != nullptr);
    size_t stream_size = 0;
    CHECK(TableSlot<FnSpeechSize>(speech, 15)(speech, stream, &stream_size) ==
              XGR_S_OK &&
          stream_size == 44u);
    uint8_t wav[48]{};
    size_t wav_used = 0;
    CHECK(TableSlot<FnSpeechData>(speech, 16)(speech, stream, sizeof(wav), wav,
                                              &wav_used) == XGR_S_OK);
    CHECK(wav_used == 44u);
    auto le16 = [&](size_t off) {
      return static_cast<uint16_t>(wav[off] | (wav[off + 1] << 8));
    };
    auto le32 = [&](size_t off) {
      return static_cast<uint32_t>(wav[off]) |
             (static_cast<uint32_t>(wav[off + 1]) << 8) |
             (static_cast<uint32_t>(wav[off + 2]) << 16) |
             (static_cast<uint32_t>(wav[off + 3]) << 24);
    };
    CHECK(std::memcmp(wav, "RIFF", 4) == 0 && le32(4) == 36u);
    CHECK(std::memcmp(wav + 8, "WAVE", 4) == 0);
    CHECK(std::memcmp(wav + 12, "fmt ", 4) == 0 && le32(16) == 16u);
    CHECK(le16(20) == 1u && le16(22) == 1u);
    CHECK(le32(24) == 16000u && le32(28) == 32000u);
    CHECK(le16(32) == 2u && le16(34) == 16u);
    CHECK(std::memcmp(wav + 36, "data", 4) == 0 && le32(40) == 0u);
    CHECK(TableSlot<FnRelease>(speech, 2)(speech) == 0u);

    void *hdr = nullptr;
    CHECK(QueryApiImpl(&kApiHdr, &kIidHdr, &hdr) == XGR_S_OK && hdr != nullptr);
    uint32_t hdr_mode = 99u;
    set_env("BLACKWALL_HDR10", "0");
    CHECK(TableSlot<FnTryHdr>(hdr, 3)(hdr, &hdr_mode, nullptr) == XGR_S_OK &&
          hdr_mode == 0u);
    set_env("BLACKWALL_HDR10", "1");
    hdr_mode = 99u;
    CHECK(TableSlot<FnTryHdr>(hdr, 3)(hdr, &hdr_mode, nullptr) == XGR_S_OK &&
          hdr_mode == 1u);
    set_env("BLACKWALL_HDR10", nullptr);
    CHECK(TableSlot<FnRelease>(hdr, 2)(hdr) == 0u);

    // Issue #1227: the XDisplay Capture table. With no capture bridge loaded
    // (this device-free test loads no d3d12_xs shim) the slot fails closed with
    // the named refusal and writes nothing into the run directory beside the
    // frame log; the written-path getter stays not-found.
    {
      constexpr Guid16 kApiCapture = {
          0xA4F1AEE2u, 0x4BF1u, 0x4485u,
          {0xB0, 0x08, 0xA7, 0xC2, 0x6D, 0x52, 0xAC, 0x27}};
      void *cap = nullptr;
      CHECK(QueryApiImpl(&kApiCapture, &kApiCapture, &cap) == XGR_S_OK &&
            cap != nullptr);
      const fs::path cap_dir =
          fs::temp_directory_path() /
          ("blackwall_test_xdisplay_capture_" + std::to_string(CurrentProcessId()));
      std::error_code cap_ec;
      fs::remove_all(cap_dir, cap_ec);
      fs::create_directories(cap_dir, cap_ec);
      const std::string frame_log = (cap_dir / "frame-log.txt").string();
      set_env("BLACKWALL_FRAME_LOG_PATH", frame_log.c_str());
      const std::string capture_stderr =
          (fs::temp_directory_path() /
           ("blackwall_test_xdisplay_capture_stderr_" +
            std::to_string(CurrentProcessId()) + ".txt"))
              .string();
      std::string capture_log;
      {
        StderrCapture capture(capture_stderr.c_str());
        using FnCapture = XGameResult(BLACKWALL_GDK_CALLBACK *)(void *, const char *);
        CHECK(TableSlot<FnCapture>(cap, 3)(cap, "shot") == XGR_E_FAIL);
        capture_log = capture.Text();
      }
      CHECK(capture_log.find("reason=capture-bridge-unavailable") !=
            std::string::npos);
      size_t cap_files = 0;
      for (const auto &entry : fs::directory_iterator(cap_dir)) {
        (void)entry;
        ++cap_files;
      }
      CHECK(cap_files == 0u);
      using FnPathSize = XGameResult(BLACKWALL_GDK_CALLBACK *)(void *, size_t *);
      size_t cap_path_size = 0;
      CHECK(TableSlot<FnPathSize>(cap, 4)(cap, &cap_path_size) == XGR_E_NOTFOUND);
      set_env("BLACKWALL_FRAME_LOG_PATH", nullptr);
      CHECK(TableSlot<FnRelease>(cap, 2)(cap) == 0u);
      fs::remove_all(cap_dir, cap_ec);
      fs::remove(capture_stderr, cap_ec);
    }
  }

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

  // Async handle retention: closing the caller's user, update or container
  // immediately after starting the async call must not free it before the
  // worker runs.
  {
    XTaskQueueHandle async_q = nullptr;
    CHECK(XTaskQueueCreate(XTaskQueueDispatchMode_Manual,
                           XTaskQueueDispatchMode_Manual, &async_q) == XGR_S_OK &&
          async_q != nullptr);

    XAsyncBlock user_ab{};
    user_ab.queue = async_q;
    CHECK(XUserAddAsync(XUserAddOptions_AddDefaultUserSilently, &user_ab) ==
          XGR_S_OK);
    CHECK(XTaskQueueDispatch(async_q, XTaskQueuePort_Work, 1000) == true);
    XUserHandle temp_user = nullptr;
    CHECK(XUserAddResult(&user_ab, &temp_user) == XGR_S_OK && temp_user != nullptr);
    XAsyncBlock init_ab{};
    init_ab.queue = async_q;
    CHECK(XGameSaveInitializeProviderAsync(
              temp_user, "00000000-0000-0000-0000-00005ca00002", false, &init_ab) ==
          XGR_S_OK);
    XUserCloseHandle(temp_user);
    CHECK(XTaskQueueDispatch(async_q, XTaskQueuePort_Work, 1000) == true);
    XGameSaveProviderHandle temp_provider = nullptr;
    CHECK(XGameSaveInitializeProviderResult(&init_ab, &temp_provider) ==
              XGR_S_OK &&
          temp_provider != nullptr);
    XGameSaveCloseProvider(temp_provider);

    XGameSaveContainerHandle held_container = nullptr;
    CHECK(XGameSaveCreateContainer(provider, "slot_async_hold",
                                   &held_container) == XGR_S_OK &&
          held_container != nullptr);
    XGameSaveUpdateHandle held_update = nullptr;
    CHECK(XGameSaveCreateUpdate(held_container, "Async Hold", &held_update) ==
              XGR_S_OK &&
          held_update != nullptr);
    const std::string async_payload = "held-across-close";
    CHECK(XGameSaveSubmitBlobWrite(
              held_update, "hold.dat",
              reinterpret_cast<const uint8_t *>(async_payload.data()),
              async_payload.size()) == XGR_S_OK);
    XAsyncBlock held_submit{};
    held_submit.queue = async_q;
    CHECK(XGameSaveSubmitUpdateAsync(held_update, &held_submit) == XGR_S_OK);
    XGameSaveCloseUpdate(held_update);
    CHECK(XTaskQueueDispatch(async_q, XTaskQueuePort_Work, 1000) == true);
    CHECK(XGameSaveSubmitUpdateResult(&held_submit) == XGR_S_OK);

    const char *held_names[] = {"hold.dat"};
    XAsyncBlock held_read{};
    held_read.queue = async_q;
    CHECK(XGameSaveReadBlobDataAsync(held_container, held_names, 1, &held_read) ==
          XGR_S_OK);
    XGameSaveCloseContainer(held_container);
    CHECK(XTaskQueueDispatch(async_q, XTaskQueuePort_Work, 1000) == true);
    CHECK(XAsyncGetStatus(&held_read, true) == XGR_S_OK);
    size_t held_size = 0;
    CHECK(XAsyncGetResultSize(&held_read, &held_size) == XGR_S_OK &&
          held_size >= sizeof(XGameSaveBlob) + async_payload.size());
    std::vector<uint8_t> held_buf(held_size, 0);
    uint32_t held_count = 0;
    auto *held_blob = reinterpret_cast<XGameSaveBlob *>(held_buf.data());
    CHECK(XGameSaveReadBlobDataResult(&held_read, held_buf.size(), held_blob,
                                      &held_count) == XGR_S_OK);
    CHECK(held_count == 1 && held_blob[0].info.size == async_payload.size());
    CHECK(std::memcmp(held_blob[0].data, async_payload.data(),
                      async_payload.size()) == 0);
    XTaskQueueCloseHandle(async_q);
  }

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

#if defined(_WIN32)
  // Issue #843: a failed guest allocation is counted once, keeps the last
  // host error, prints on stderr and never writes a relative file.
  {
    XMEM_VIRTUAL_ALLOC_STATS before{99u, 99u, 99u};
    CHECK(BlackwallXMemVirtualAllocStats(&before) == XGR_S_OK);
    CHECK(before.Reserved == 0u);
    CHECK(BlackwallXMemVirtualAllocStats(nullptr) == XGR_E_POINTER);

    const fs::path failure_dir =
        fs::temp_directory_path() /
        ("blackwall_test_xmem_alloc_failure_" + std::to_string(CurrentProcessId()));
    const fs::path capture_path =
        fs::temp_directory_path() /
        ("blackwall_test_xmem_alloc_failure_stderr_" + std::to_string(CurrentProcessId()) +
         ".txt");
    std::error_code failure_ec;
    fs::remove_all(failure_dir, failure_ec);
    fs::create_directories(failure_dir, failure_ec);
    CHECK(fs::exists(failure_dir));
    const fs::path saved_cwd = fs::current_path();
    fs::current_path(failure_dir);

    uint32_t first_error = 0;
    uint32_t second_error = 0;
    std::string fail_log;
    {
      StderrCapture capture(capture_path.string().c_str());

      // An unaligned, non-null commit address the host refuses: the general
      // path fails once.
      CHECK(XMemVirtualAlloc(reinterpret_cast<void *>(1), 0x1000, 0x1000, 0, 0x04) == nullptr);
      XMEM_VIRTUAL_ALLOC_STATS after_first{};
      CHECK(BlackwallXMemVirtualAllocStats(&after_first) == XGR_S_OK);
      CHECK(after_first.Failures == before.Failures + 1u);
      first_error = after_first.LastHostError;
      CHECK(first_error != 0u);

      // A 2 MiB page reservation past any host range: the aligned retry path
      // fails once more, so the counter moves exactly once for this call too.
      CHECK(XMemVirtualAlloc(nullptr, static_cast<size_t>(1) << 62,
                             0x20000000u | 0x3000u, 1, 0x04) == nullptr);
      XMEM_VIRTUAL_ALLOC_STATS after_second{};
      CHECK(BlackwallXMemVirtualAllocStats(&after_second) == XGR_S_OK);
      CHECK(after_second.Failures == before.Failures + 2u);
      second_error = after_second.LastHostError;
      CHECK(second_error != 0u);
      fail_log = capture.Text();
    }

    // Both stderr lines printed and no file appeared in the test working
    // directory.
    CHECK(fail_log.find("XMemVirtualAlloc FAIL addr=") != std::string::npos);
    CHECK(fail_log.find("XMemVirtualAlloc FAIL(aligned)") != std::string::npos);
    size_t working_entries = 0;
    for (const auto &entry : fs::directory_iterator(failure_dir)) {
      (void)entry;
      ++working_entries;
    }
    CHECK(working_entries == 0u);
    CHECK(!fs::exists(failure_dir / "XMemVirtualAlloc_null.log"));

    fs::current_path(saved_cwd);
    fs::remove_all(failure_dir, failure_ec);
    fs::remove(capture_path, failure_ec);
  }
#endif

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
    uint64_t user_xuid = 0;
    CHECK(XUserGetId(user, &user_xuid) == XGR_S_OK);

    XUserHandle by_local = nullptr;
    CHECK(XUserFindUserByLocalId(lid, &by_local) == XGR_S_OK &&
          by_local != nullptr);
    CHECK(XUserCompare(user, by_local) == 0);
    XUserCloseHandle(by_local);

    XUserHandle by_id = nullptr;
    CHECK(XUserFindUserById(user_xuid, &by_id) == XGR_S_OK && by_id != nullptr);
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
    CHECK(XUserGetId(dup_user, &dup_xuid) == XGR_S_OK && dup_xuid == user_xuid);
    XUserCloseHandle(dup_user);
    CHECK(XSystemIsHandleValid(user));

    // Gamertag component & insufficient-buffer / null-guard checks
    size_t gt_used_local = 0;
    CHECK(XUserGetGamertag(user, XUserGamertagComponent_UniqueModern, 0,
                           nullptr, &gt_used_local) == XGR_E_NOT_SUFFICIENT_BUFFER &&
          gt_used_local > 1);
    char tiny_gt[2]{};
    CHECK(XUserGetGamertag(user, XUserGamertagComponent_UniqueModern,
                           sizeof(tiny_gt), tiny_gt,
                           &gt_used_local) == XGR_E_NOT_SUFFICIENT_BUFFER);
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
    const uint8_t save_payload[4] = {1, 2, 3, 4};
    CHECK(XGameSaveSubmitBlobWrite(gs_u, "alpha_blob", save_payload, sizeof(save_payload)) == XGR_S_OK);
    CHECK(XGameSaveSubmitBlobWrite(gs_u, "beta_blob", save_payload, sizeof(save_payload)) == XGR_S_OK);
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

  // 11. The earlier XPackage interface table (issue #631): forty slots, the
  // earlier header's slot order, and the slots a title reaches answered from
  // the same offline package model as the latest table.
  {
    struct TestGuid {
      uint32_t d1;
      uint16_t d2;
      uint16_t d3;
      uint8_t d4[8];
    };
    constexpr TestGuid kApiPackage = {
        0xAF406016u, 0xE850u, 0x4AA8u, {0xA8, 0x8D, 0x2F, 0x3D, 0xCB, 0x9D, 0xAC, 0x7E}};
    constexpr TestGuid kIidPackageLater = {
        0xF92D8712u, 0x2B27u, 0x4D8Au, {0xBF, 0x01, 0x11, 0xA6, 0xF8, 0xE3, 0xEB, 0x42}};
    constexpr TestGuid kIidPackageEarlier = {
        0x0B9D556Eu, 0xAB70u, 0x43F4u, {0xBA, 0xA0, 0x99, 0x99, 0xAC, 0x4C, 0xB0, 0x40}};
    constexpr TestGuid kIidIUnknown = {
        0x00000000u, 0x0000u, 0x0000u, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
    // An interface id no XPackage table answers.
    constexpr TestGuid kIidNoInterface = {
        0x0BADF00Du, 0x1111u, 0x2222u, {0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xAA}};
    constexpr XGameResult kTooSmall = static_cast<XGameResult>(0x8007007Au);

    using FnQuery = XGameResult(BLACKWALL_GDK_CALLBACK *)(void *, const void *, void **);
    using FnRelease = uint32_t(BLACKWALL_GDK_CALLBACK *)(void *);
    using FnPackageId = XGameResult(BLACKWALL_GDK_CALLBACK *)(void *, size_t, char *);
    using FnIsPackaged = XGameResult(BLACKWALL_GDK_CALLBACK *)(void *, bool *);
    using FnPackageKind = XGameResult(BLACKWALL_GDK_CALLBACK *)(void *, const char *, uint32_t *);
    using FnEnumFeatures = XGameResult(BLACKWALL_GDK_CALLBACK *)(void *, const char *, void *, void *);
    using FnEnumChunks = XGameResult(BLACKWALL_GDK_CALLBACK *)(void *, const char *, uint32_t,
                                                              const void *, void *, void *);
    using FnFindChunk = XGameResult(BLACKWALL_GDK_CALLBACK *)(void *, const char *, uint32_t,
                                                              const void *, uint32_t *);
    using FnEstimate = XGameResult(BLACKWALL_GDK_CALLBACK *)(void *, const char *, uint32_t,
                                                             const void *, uint64_t *, void *);
    using FnInstallOrder = XGameResult(BLACKWALL_GDK_CALLBACK *)(void *, const char *, uint32_t,
                                                                 const void *);
    using FnLocale = XGameResult(BLACKWALL_GDK_CALLBACK *)(void *, size_t, char *);
    using FnProgress = XGameResult(BLACKWALL_GDK_CALLBACK *)(void *, uint64_t,
                                                             XPackageInstallationProgress *);
    using FnCreateMonitor = XGameResult(BLACKWALL_GDK_CALLBACK *)(void *, const char *, uint32_t,
                                                                  const void *, uint32_t,
                                                                  XTaskQueueHandle, uint64_t *);
    using FnUpdateMonitor = XGameResult(BLACKWALL_GDK_CALLBACK *)(void *, uint64_t);
    using FnCloseMonitor = bool(BLACKWALL_GDK_CALLBACK *)(void *, uint64_t);
    using FnRegProgress = XGameResult(BLACKWALL_GDK_CALLBACK *)(void *, uint64_t,
                                                               XTaskQueueHandle, void *, void *,
                                                               XTaskQueueRegistrationToken *);
    using FnUnregProgress = bool(BLACKWALL_GDK_CALLBACK *)(void *, XTaskQueueRegistrationToken, bool);
    using FnEnumerate = XGameResult(BLACKWALL_GDK_CALLBACK *)(void *, uint32_t, uint32_t, void *,
                                                              void *);
    using FnRegister = XGameResult(BLACKWALL_GDK_CALLBACK *)(void *, XTaskQueueHandle, void *,
                                                             void *, XTaskQueueRegistrationToken *);
    using FnPkgUnregister = bool(BLACKWALL_GDK_CALLBACK *)(void *, uint64_t, bool);
    using FnMount = XGameResult(BLACKWALL_GDK_CALLBACK *)(void *, const char *, uint64_t *);
    using FnMountAsync = XGameResult(BLACKWALL_GDK_CALLBACK *)(void *, const char *, XAsyncBlock *);
    using FnMountResult = XGameResult(BLACKWALL_GDK_CALLBACK *)(void *, XAsyncBlock *, uint64_t *);
    using FnCloseMount = bool(BLACKWALL_GDK_CALLBACK *)(void *, uint64_t);
    using FnPathSize = XGameResult(BLACKWALL_GDK_CALLBACK *)(void *, uint64_t, size_t *);
    using FnPath = XGameResult(BLACKWALL_GDK_CALLBACK *)(void *, uint64_t, size_t, char *, size_t *);
    using FnWriteStats = XGameResult(BLACKWALL_GDK_CALLBACK *)(void *, XPackageWriteStats *);
    using FnInstall = XGameResult(BLACKWALL_GDK_CALLBACK *)(void *, const char *, uint32_t,
                                                            const XPackageChunkSelector *, uint32_t, bool,
                                                            XTaskQueueHandle, uint64_t *);
    using FnInstallAsync = XGameResult(BLACKWALL_GDK_CALLBACK *)(void *, const char *, uint32_t,
                                                                 const XPackageChunkSelector *, uint32_t,
                                                                 bool, XAsyncBlock *);
    using FnInstallResult = XGameResult(BLACKWALL_GDK_CALLBACK *)(void *, XAsyncBlock *, uint64_t *);
    using FnUninstallChunks = XGameResult(BLACKWALL_GDK_CALLBACK *)(void *, const char *, uint32_t,
                                                                    const XPackageChunkSelector *);
    using FnUninstallPackage = bool(BLACKWALL_GDK_CALLBACK *)(void *, const char *);

    // The earlier id answers its own table, the same object on every ask.
    void *earlier = nullptr;
    CHECK(QueryApiImpl(&kApiPackage, &kIidPackageEarlier, &earlier) == XGR_S_OK &&
          earlier != nullptr);
    void *earlier_again = nullptr;
    CHECK(QueryApiImpl(&kApiPackage, &kIidPackageEarlier, &earlier_again) == XGR_S_OK &&
          earlier_again == earlier);
    void *latest = nullptr;
    CHECK(QueryApiImpl(&kApiPackage, &kIidPackageLater, &latest) == XGR_S_OK &&
          latest != nullptr && latest != earlier);

    // QueryInterface from the earlier table returns the earlier table itself
    // for its own id and for IUnknown, with pointer identity, and the latest
    // table for the later id. Slot 4 is the earlier header's re-query method
    // and answers the same way.
    for (const TestGuid &iid : {kIidPackageEarlier, kIidIUnknown}) {
      void *out = reinterpret_cast<void *>(static_cast<uintptr_t>(1));
      CHECK(TableSlot<FnQuery>(earlier, 0)(earlier, &iid, &out) == XGR_S_OK && out == earlier);
      out = reinterpret_cast<void *>(static_cast<uintptr_t>(1));
      CHECK(TableSlot<FnQuery>(earlier, 4)(earlier, &iid, &out) == XGR_S_OK && out == earlier);
    }
    void *out = reinterpret_cast<void *>(static_cast<uintptr_t>(1));
    CHECK(TableSlot<FnQuery>(earlier, 0)(earlier, &kIidPackageLater, &out) == XGR_S_OK &&
          out == latest);
    out = reinterpret_cast<void *>(static_cast<uintptr_t>(1));
    CHECK(TableSlot<FnQuery>(earlier, 4)(earlier, &kIidPackageLater, &out) == XGR_S_OK &&
          out == latest);
    out = reinterpret_cast<void *>(static_cast<uintptr_t>(1));
    CHECK(TableSlot<FnQuery>(earlier, 0)(earlier, &kIidNoInterface, &out) ==
          static_cast<XGameResult>(0x80004002u));

    // Identity and features (slots 3, 5, 6, 7), the same answers the latest
    // table gives from its own slots.
    char package_id[128] = {};
    CHECK(TableSlot<FnPackageId>(earlier, 3)(earlier, sizeof(package_id), package_id) == XGR_S_OK);
    CHECK(std::strlen(package_id) > 0u);
    char latest_id[128] = {};
    CHECK(TableSlot<FnPackageId>(latest, 4)(latest, sizeof(latest_id), latest_id) == XGR_S_OK);
    CHECK(std::strcmp(package_id, latest_id) == 0);
    char too_small[4] = {};
    CHECK(TableSlot<FnPackageId>(earlier, 3)(earlier, sizeof(too_small), too_small) == kTooSmall);

    bool packaged = false;
    CHECK(TableSlot<FnIsPackaged>(earlier, 5)(earlier, &packaged) == XGR_S_OK && packaged);
    CHECK(TableSlot<FnIsPackaged>(earlier, 5)(earlier, nullptr) == XGR_E_POINTER);

    uint32_t package_kind = 99u;
    CHECK(TableSlot<FnPackageKind>(earlier, 6)(earlier, package_id, &package_kind) == XGR_S_OK &&
          package_kind == 0u);
    CHECK(TableSlot<FnPackageKind>(earlier, 6)(earlier, "Blackwall.Other_1.0.0.0_x64__8wekyb3d8bbwe",
                                              &package_kind) == XGR_E_INVALIDARG);

    int dummy = 0;
    void *dummy_ptr = reinterpret_cast<void *>(&dummy);
    // Features (slot 7): the package metadata carries one feature, and a null
    // callback is refused.
    PackageEnumerationState feature_state;
    CHECK(TableSlot<FnEnumFeatures>(earlier, 7)(
              earlier, package_id, &feature_state,
              reinterpret_cast<void *>(&CollectFeatureCb)) == XGR_S_OK);
    CHECK(feature_state.features == 1u && feature_state.feature_id == "Game" &&
          !feature_state.hidden);
    CHECK(TableSlot<FnEnumFeatures>(earlier, 7)(earlier, package_id, nullptr, nullptr) ==
          XGR_E_INVALIDARG);

    // Chunks (slots 8 to 11): the running package is installed and Ready, any
    // other is Unavailable, and nothing is left to download. With no selectors
    // the enumeration walks the metadata chunk list; with selectors it answers
    // each one as Ready.
    PackageEnumerationState chunk_state;
    CHECK(TableSlot<FnEnumChunks>(earlier, 8)(
              earlier, package_id, 0, nullptr, &chunk_state,
              reinterpret_cast<void *>(&CollectChunkCb)) == XGR_S_OK);
    CHECK(chunk_state.chunks == 4u && chunk_state.chunk_ids == 1u && chunk_state.all_ready);
    CHECK(chunk_state.chunk_tags.size() == 3u && chunk_state.chunk_tags[0] == "en-US");
    PackageEnumerationState selected_chunk_state;
    const XPackageChunkSelector requested_tag{XPackageChunkSelectorType_Tag, 0u, "Game"};
    CHECK(TableSlot<FnEnumChunks>(earlier, 8)(
              earlier, package_id, 1u, &requested_tag, &selected_chunk_state,
              reinterpret_cast<void *>(&CollectChunkCb)) == XGR_S_OK);
    CHECK(selected_chunk_state.chunks == 1u && selected_chunk_state.all_ready);
    CHECK(TableSlot<FnEnumChunks>(earlier, 8)(earlier, package_id, 0, nullptr, nullptr, nullptr) ==
          XGR_E_INVALIDARG);
    uint32_t availability = 99u;
    CHECK(TableSlot<FnFindChunk>(earlier, 9)(earlier, package_id, 0, nullptr, &availability) ==
          XGR_S_OK);
    CHECK(availability == XPackageChunkAvailability_Ready);
    CHECK(TableSlot<FnFindChunk>(earlier, 9)(earlier, "Blackwall.Other_1.0.0.0_x64__8wekyb3d8bbwe",
                                            0, nullptr, &availability) == XGR_S_OK);
    CHECK(availability == XPackageChunkAvailability_Unavailable);
    uint64_t download_size = 7ull;
    CHECK(TableSlot<FnEstimate>(earlier, 10)(earlier, package_id, 0, nullptr, &download_size,
                                             nullptr) == XGR_S_OK);
    CHECK(download_size == 0ull);
    CHECK(TableSlot<FnInstallOrder>(earlier, 11)(earlier, package_id, 0, nullptr) == XGR_S_OK);

    // User locale (slot 12): the BLACKWALL_LOCALE override, as on the latest
    // table's slot 11.
    const char *saved_locale = std::getenv("BLACKWALL_LOCALE");
    const std::string previous_locale = saved_locale ? saved_locale : "";
#if defined(_WIN32)
    _putenv_s("BLACKWALL_LOCALE", "pt-BR");
#else
    setenv("BLACKWALL_LOCALE", "pt-BR", 1);
#endif
    char locale[32] = {};
    CHECK(TableSlot<FnLocale>(earlier, 12)(earlier, sizeof(locale), locale) == XGR_S_OK);
    CHECK(std::strcmp(locale, "pt-BR") == 0);
    char latest_locale[32] = {};
    CHECK(TableSlot<FnLocale>(latest, 11)(latest, sizeof(latest_locale), latest_locale) == XGR_S_OK);
    CHECK(std::strcmp(latest_locale, locale) == 0);
#if defined(_WIN32)
    _putenv_s("BLACKWALL_LOCALE", previous_locale.c_str());
#else
    setenv("BLACKWALL_LOCALE", previous_locale.c_str(), 1);
#endif

    // Installation monitor and progress registration (slots 13 to 17, 36).
    uint64_t monitor = 0;
    CHECK(TableSlot<FnCreateMonitor>(earlier, 14)(earlier, package_id, 0, nullptr, 250u, nullptr,
                                                  &monitor) == XGR_S_OK);
    CHECK(monitor != 0ull);
    XPackageInstallationProgress progress{};
    CHECK(TableSlot<FnProgress>(earlier, 13)(earlier, monitor, &progress) == XGR_S_OK);
    CHECK(progress.launchable == 1u && progress.totalChunks > 0u &&
          progress.installedChunks == progress.totalChunks);
    CHECK(TableSlot<FnUpdateMonitor>(earlier, 15)(earlier, monitor) == XGR_S_OK);
    CHECK(TableSlot<FnUpdateMonitor>(earlier, 15)(earlier, 0ull) == XGR_E_HANDLE);
    XTaskQueueRegistrationToken progress_token{};
    CHECK(TableSlot<FnRegProgress>(earlier, 17)(earlier, monitor, nullptr, nullptr, dummy_ptr,
                                                &progress_token) == XGR_S_OK);
    CHECK(progress_token.token != 0ull);
    CHECK(TableSlot<FnUnregProgress>(earlier, 36)(earlier, progress_token, false));
    CHECK(TableSlot<FnCloseMonitor>(earlier, 16)(earlier, monitor));
    CHECK(!TableSlot<FnCloseMonitor>(earlier, 16)(earlier, monitor));

    // Package enumeration and install notifications (slots 21, 22, 23, 29, 30,
    // 31, 37, 38, 39). A Content enumeration has no packages here; a Game
    // enumeration answers the running package from its metadata.
    for (int slot : {21, 29, 39}) {
      PackageEnumerationState content_state;
      CHECK(TableSlot<FnEnumerate>(earlier, slot)(
                earlier, static_cast<uint32_t>(XPackageKind_Content), 1u, &content_state,
                reinterpret_cast<void *>(&CollectPackageCb)) == XGR_S_OK);
      CHECK(content_state.packages == 0u);
      PackageEnumerationState game_state;
      CHECK(TableSlot<FnEnumerate>(earlier, slot)(
                earlier, static_cast<uint32_t>(XPackageKind_Game), 0u, &game_state,
                reinterpret_cast<void *>(&CollectPackageCb)) == XGR_S_OK);
      CHECK(game_state.packages == 1u && game_state.package_id == package_id &&
            game_state.display_name == "Blackwall" &&
            game_state.kind == static_cast<uint32_t>(XPackageKind_Game) &&
            !game_state.installing && game_state.index == 0u && game_state.count == 1u &&
            !game_state.title_id.empty());
      CHECK(TableSlot<FnEnumerate>(earlier, slot)(earlier, 1u, 1u, &content_state,
                                                  nullptr) == XGR_E_INVALIDARG);
    }
    XTaskQueueRegistrationToken installed_token{};
    for (int slot : {22, 30, 37}) {
      installed_token = {};
      CHECK(TableSlot<FnRegister>(earlier, slot)(earlier, nullptr, nullptr, dummy_ptr,
                                                 &installed_token) == XGR_S_OK);
      CHECK(installed_token.token != 0ull);
      CHECK(TableSlot<FnRegister>(earlier, slot)(earlier, nullptr, nullptr, nullptr,
                                                 &installed_token) == XGR_E_INVALIDARG);
    }
    CHECK(TableSlot<FnPkgUnregister>(earlier, 38)(earlier, installed_token.token, true));
    CHECK(!TableSlot<FnPkgUnregister>(earlier, 38)(earlier, 0ull, true));
    CHECK(TableSlot<FnPkgUnregister>(earlier, 23)(earlier, installed_token.token, true));
    CHECK(TableSlot<FnPkgUnregister>(earlier, 31)(earlier, installed_token.token, true));

    // Mount, the three mount shapes and the mount path (slots 24 to 28, 32),
    // then the write stats (slot 33).
    auto get_env = [](const char *name) -> std::string {
      const char *value = std::getenv(name);
      return value != nullptr ? value : "";
    };
    auto set_env = [](const char *name, const std::string &value) {
#if defined(_WIN32)
      _putenv_s(name, value.c_str());
#else
      if (value.empty()) {
        unsetenv(name);
      } else {
        setenv(name, value.c_str(), 1);
      }
#endif
    };
    const std::string saved_package_root = get_env("BLACKWALL_PACKAGE_ROOT");
    const std::string saved_package_drive = get_env("BLACKWALL_PACKAGE_DRIVE");
    auto read_mount_path = [&](void *table, int size_slot, int path_slot, uint64_t handle,
                               std::string *out) -> bool {
      size_t needed = 0;
      if (TableSlot<FnPathSize>(table, size_slot)(table, handle, &needed) != XGR_S_OK ||
          needed < 2u) {
        return false;
      }
      std::string buffer(needed, '\0');
      size_t used = 0;
      if (TableSlot<FnPath>(table, path_slot)(table, handle, buffer.size(), buffer.data(),
                                               &used) != XGR_S_OK) {
        return false;
      }
      if (used != needed || buffer.back() != '\0') {
        return false;
      }
      buffer.pop_back();
      *out = buffer;
      return true;
    };

    // Issue #745: the running package mounts at the mapped content root: the
    // published package root when no drive was published, the published drive
    // letter's root when one was. Both XPackage tables answer the same path
    // through PackageMount and PackageGetMountPath, GetMountPathSize is the
    // path length plus one, and a short buffer is refused.
    constexpr XGameResult kMountNotInstalled = static_cast<XGameResult>(0x89245208u);
    const char *unknown_package = "Blackwall.Other_1.0.0.0_x64__8wekyb3d8bbwe";
    const std::string expected_root = "Z:/blackwall_package_content";
    uint64_t mount = 0;
    for (int table_index = 0; table_index < 2; ++table_index) {
      void *table = table_index == 0 ? earlier : latest;
      const int mount_slot = table_index == 0 ? 24 : 23;
      const int close_slot = table_index == 0 ? 27 : 26;
      const int size_slot = table_index == 0 ? 28 : 27;
      const int path_slot = table_index == 0 ? 32 : 31;
      set_env("BLACKWALL_PACKAGE_DRIVE", "");
      set_env("BLACKWALL_PACKAGE_ROOT", "Z:/blackwall_package_content/");
      uint64_t handle = 0;
      CHECK(TableSlot<FnMount>(table, mount_slot)(table, package_id, &handle) == XGR_S_OK &&
            handle != 0ull);
      std::string path;
      CHECK(read_mount_path(table, size_slot, path_slot, handle, &path));
      CHECK(path == expected_root);
      size_t needed = 0;
      CHECK(TableSlot<FnPathSize>(table, size_slot)(table, handle, &needed) == XGR_S_OK);
      CHECK(needed == expected_root.size() + 1u);
      char short_path[2] = {};
      CHECK(TableSlot<FnPath>(table, path_slot)(table, handle, sizeof(short_path), short_path,
                                               nullptr) == kTooSmall);

      // The mapped drive letter wins over the package root, and a lower-case
      // letter with a colon is accepted the way the boot publishes it.
      set_env("BLACKWALL_PACKAGE_DRIVE", "q:");
      uint64_t drive_handle = 0;
      CHECK(TableSlot<FnMount>(table, mount_slot)(table, package_id, &drive_handle) ==
            XGR_S_OK && drive_handle != 0ull);
      std::string drive_path;
      CHECK(read_mount_path(table, size_slot, path_slot, drive_handle, &drive_path));
      CHECK(drive_path == "Q:\\");
      CHECK(TableSlot<FnPathSize>(table, size_slot)(table, drive_handle, &needed) == XGR_S_OK);
      CHECK(needed == drive_path.size() + 1u);
      CHECK(TableSlot<FnCloseMount>(table, close_slot)(table, drive_handle));

      // With neither published, a call outside a boot, the synthetic
      // packages/<identifier> directory stands in.
      set_env("BLACKWALL_PACKAGE_DRIVE", "");
      set_env("BLACKWALL_PACKAGE_ROOT", "");
      uint64_t fallback_handle = 0;
      CHECK(TableSlot<FnMount>(table, mount_slot)(table, package_id, &fallback_handle) ==
            XGR_S_OK && fallback_handle != 0ull);
      std::string fallback_path;
      CHECK(read_mount_path(table, size_slot, path_slot, fallback_handle, &fallback_path));
      CHECK(fallback_path.find("packages") != std::string::npos);
      const size_t id_length = std::strlen(package_id);
      CHECK(fallback_path.size() > id_length &&
            fallback_path.compare(fallback_path.size() - id_length, id_length, package_id) == 0);
      CHECK(TableSlot<FnCloseMount>(table, close_slot)(table, fallback_handle));

      CHECK(TableSlot<FnCloseMount>(table, close_slot)(table, handle));
      CHECK(!TableSlot<FnCloseMount>(table, close_slot)(table, handle));
      CHECK(TableSlot<FnPathSize>(table, size_slot)(table, handle, &needed) == XGR_E_HANDLE);

      // An unknown identifier is refused with the documented not-installed
      // code and hands back no mount handle; a null identifier is invalid
      // arguments. Enumeration still reports no packages at all, the running
      // main package included.
      uint64_t missing_mount = 7ull;
      CHECK(TableSlot<FnMount>(table, mount_slot)(table, unknown_package, &missing_mount) ==
            kMountNotInstalled);
      CHECK(missing_mount == 0ull);
      CHECK(TableSlot<FnMount>(table, mount_slot)(table, nullptr, &missing_mount) ==
            XGR_E_INVALIDARG);
    }

    set_env("BLACKWALL_PACKAGE_DRIVE", "");
    set_env("BLACKWALL_PACKAGE_ROOT", "Z:/blackwall_package_content/");
    XAsyncBlock mount_async{};
    uint64_t async_mount = 0;
    CHECK(TableSlot<FnMountAsync>(earlier, 25)(earlier, package_id, &mount_async) == XGR_S_OK);
    CHECK(XAsyncGetStatus(&mount_async, true) == XGR_S_OK);
    CHECK(TableSlot<FnMountResult>(earlier, 26)(earlier, &mount_async, &async_mount) == XGR_S_OK);
    CHECK(async_mount != 0ull);
    std::string async_path;
    CHECK(read_mount_path(earlier, 28, 32, async_mount, &async_path));
    CHECK(async_path == expected_root);
    CHECK(TableSlot<FnCloseMount>(earlier, 27)(earlier, async_mount));

    XAsyncBlock missing_async{};
    uint64_t missing_async_mount = 7ull;
    CHECK(TableSlot<FnMountAsync>(earlier, 25)(earlier, unknown_package, &missing_async) ==
          XGR_S_OK);
    CHECK(XAsyncGetStatus(&missing_async, true) == kMountNotInstalled);
    CHECK(TableSlot<FnMountResult>(earlier, 26)(earlier, &missing_async, &missing_async_mount) ==
          kMountNotInstalled);
    CHECK(missing_async_mount == 0ull);
    CHECK(TableSlot<FnMount>(earlier, 24)(earlier, nullptr, &mount) == XGR_E_INVALIDARG);

    // The content-root resolver: drive root from a published letter, package
    // root with a trailing separator trimmed, drive letter wins, empty when
    // neither was published.
    CHECK(blackwall::vfs::ResolvePackageContentRoot("Q", "Z:/pkg") == "Q:\\");
    CHECK(blackwall::vfs::ResolvePackageContentRoot("g:", "Z:/pkg") == "G:\\");
    CHECK(blackwall::vfs::ResolvePackageContentRoot("", "Z:/pkg/") == "Z:/pkg");
    CHECK(blackwall::vfs::ResolvePackageContentRoot("", "C:\\") == "C:\\");
    CHECK(blackwall::vfs::ResolvePackageContentRoot("", "").empty());
    CHECK(blackwall::vfs::ResolvePackageContentRoot("not-a-letter", "Z:/pkg") == "Z:/pkg");

    set_env("BLACKWALL_PACKAGE_ROOT", saved_package_root);
    set_env("BLACKWALL_PACKAGE_DRIVE", saved_package_drive);

    XPackageWriteStats write_stats{};
    write_stats.bytesWritten = 7ull;
    write_stats.writeCount = 3u;
    CHECK(TableSlot<FnWriteStats>(earlier, 33)(earlier, &write_stats) == XGR_S_OK);
    CHECK(write_stats.bytesWritten == 0ull && write_stats.writeCount == 0u);
    CHECK(TableSlot<FnWriteStats>(earlier, 33)(earlier, nullptr) == XGR_E_POINTER);

    // The install-chunk and uninstall slots (issue #636) answer from the same
    // offline package model on both tables and none of them reaches E_NOTIMPL:
    // latest 17, 18, 19, 33, 34 and earlier 18, 19, 20, 34, 35. The capture file
    // name carries the process id so concurrent runs do not share one path.
    const std::filesystem::path capture_path =
        std::filesystem::temp_directory_path() /
        ("blackwall_test_xgameruntime_abi_stderr_" + std::to_string(CurrentProcessId()) +
         ".txt");
    constexpr XGameResult kNoPackageId = static_cast<XGameResult>(0x89245208u);
    const XPackageChunkSelector tag_selector{XPackageChunkSelectorType_Tag, 0u, "BigMaps"};
    const XPackageChunkSelector language_selector{XPackageChunkSelectorType_Language, 0u, "en-US"};
    const XPackageChunkSelector feature_selector{XPackageChunkSelectorType_Feature, 0u, "Coop"};
    const XPackageChunkSelector chunk_id_selector{XPackageChunkSelectorType_ChunkId, 6000u, nullptr};
    const XPackageChunkSelector empty_tag_selector{XPackageChunkSelectorType_Tag, 0u, ""};
    const XPackageChunkSelector null_language_selector{XPackageChunkSelectorType_Language, 0u,
                                                        nullptr};
    const XPackageChunkSelector null_feature_selector{XPackageChunkSelectorType_Feature, 0u,
                                                       nullptr};
    const XPackageChunkSelector empty_language_selector{XPackageChunkSelectorType_Language, 0u, ""};
    const char *other_package = "Blackwall.Other_1.0.0.0_x64__8wekyb3d8bbwe";
    struct InstallTable {
      void *table;
      int install;
      int install_async;
      int install_result;
      int uninstall_chunks;
      int uninstall_package;
      int progress;
      int close_monitor;
    };
    const InstallTable install_tables[] = {
        {latest, 17, 18, 19, 33, 34, 12, 15},
        {earlier, 18, 19, 20, 34, 35, 13, 16},
    };
    {
      StderrCapture capture(capture_path.string().c_str());
      for (const InstallTable &t : install_tables) {
        // Synchronous install of the running package: its chunk set is already
        // held, so the call succeeds and hands back a monitor whose first read
        // is complete and launchable.
        uint64_t install_monitor = 0;
        CHECK(TableSlot<FnInstall>(t.table, t.install)(t.table, package_id, 1, &tag_selector, 1000u,
                                                       false, nullptr, &install_monitor) == XGR_S_OK);
        CHECK(install_monitor != 0ull);
        XPackageInstallationProgress installed{};
        CHECK(TableSlot<FnProgress>(t.table, t.progress)(t.table, install_monitor, &installed) ==
              XGR_S_OK);
        CHECK(installed.launchable == 1u && installed.totalChunks > 0u &&
              installed.installedChunks == installed.totalChunks);
        CHECK(TableSlot<FnInstall>(t.table, t.install)(t.table, package_id, 1, &tag_selector, 1000u,
                                                       false, nullptr, nullptr) == XGR_E_POINTER);
        uint64_t no_id_monitor = 0;
        CHECK(TableSlot<FnInstall>(t.table, t.install)(t.table, nullptr, 1, &tag_selector, 1000u,
                                                       false, nullptr, &no_id_monitor) ==
              XGR_E_INVALIDARG);
        CHECK(no_id_monitor == 0ull);
        CHECK(TableSlot<FnInstall>(t.table, t.install)(t.table, package_id, 1, nullptr, 1000u, false,
                                                       nullptr, &no_id_monitor) == XGR_E_INVALIDARG);
        CHECK(TableSlot<FnInstall>(t.table, t.install)(t.table, "", 1, &tag_selector, 1000u, false,
                                                       nullptr, &no_id_monitor) == XGR_E_INVALIDARG);
        // A package that is not installed and cannot be downloaded completes
        // with the documented not-installed result and no monitor.
        uint64_t missing_monitor = 7ull;
        CHECK(TableSlot<FnInstall>(t.table, t.install)(t.table, other_package, 1, &tag_selector,
                                                       1000u, false, nullptr, &missing_monitor) ==
              kNoPackageId);
        CHECK(missing_monitor == 0ull);

        // Async install of the running package: the begin call schedules
        // (S_OK), the block completes S_OK with the monitor payload, and the
        // result reads the monitor back, which the progress slot accepts.
        XAsyncBlock install_async{};
        CHECK(TableSlot<FnInstallAsync>(t.table, t.install_async)(t.table, package_id, 1,
                                                                  &tag_selector, 1000u, false,
                                                                  &install_async) == XGR_S_OK);
        CHECK(XAsyncGetStatus(&install_async, true) == XGR_S_OK);
        uint64_t async_monitor = 0;
        CHECK(TableSlot<FnInstallResult>(t.table, t.install_result)(t.table, &install_async,
                                                                    &async_monitor) == XGR_S_OK);
        CHECK(async_monitor != 0ull);
        XPackageInstallationProgress async_progress{};
        CHECK(TableSlot<FnProgress>(t.table, t.progress)(t.table, async_monitor, &async_progress) ==
              XGR_S_OK);
        CHECK(async_progress.launchable == 1u &&
              async_progress.installedChunks == async_progress.totalChunks);

        // Async install of a package that is not installed: the begin call
        // schedules, the completion carries the not-installed result, and the
        // result reports it without a monitor.
        XAsyncBlock missing_pkg_async{};
        CHECK(TableSlot<FnInstallAsync>(t.table, t.install_async)(t.table, other_package, 1,
                                                                  &tag_selector, 1000u, false,
                                                                  &missing_pkg_async) == XGR_S_OK);
        CHECK(XAsyncGetStatus(&missing_pkg_async, true) == kNoPackageId);
        uint64_t missing_async_monitor = 7ull;
        CHECK(TableSlot<FnInstallResult>(t.table, t.install_result)(t.table, &missing_pkg_async,
                                                                    &missing_async_monitor) ==
              kNoPackageId);
        CHECK(missing_async_monitor == 0ull);
        CHECK(TableSlot<FnInstallAsync>(t.table, t.install_async)(t.table, package_id, 1,
                                                                  &tag_selector, 1000u, false,
                                                                  nullptr) == XGR_E_INVALIDARG);
        XAsyncBlock invalid_async{};
        CHECK(TableSlot<FnInstallAsync>(t.table, t.install_async)(t.table, nullptr, 1, &tag_selector,
                                                                  1000u, false, &invalid_async) ==
              XGR_E_INVALIDARG);
        CHECK(TableSlot<FnInstallResult>(t.table, t.install_result)(t.table, nullptr,
                                                                    &async_monitor) ==
              XGR_E_INVALIDARG);
        CHECK(TableSlot<FnInstallResult>(t.table, t.install_result)(t.table, &install_async,
                                                                    nullptr) == XGR_E_INVALIDARG);

        // Uninstall chunks: E_INVALIDARG is the documented refusal for a
        // selector that names only the integer chunk id (and for a tag,
        // language or feature selector with no name string); an identifier
        // that is not installed answers the not-installed result; a valid
        // selector on the running package returns S_OK and removes nothing.
        CHECK(TableSlot<FnUninstallChunks>(t.table, t.uninstall_chunks)(
                  t.table, package_id, 1, &chunk_id_selector) == XGR_E_INVALIDARG);
        CHECK(TableSlot<FnUninstallChunks>(t.table, t.uninstall_chunks)(
                  t.table, package_id, 1, &empty_tag_selector) == XGR_E_INVALIDARG);
        CHECK(TableSlot<FnUninstallChunks>(t.table, t.uninstall_chunks)(
                  t.table, package_id, 1, &null_language_selector) == XGR_E_INVALIDARG);
        CHECK(TableSlot<FnUninstallChunks>(t.table, t.uninstall_chunks)(
                  t.table, package_id, 1, &null_feature_selector) == XGR_E_INVALIDARG);
        CHECK(TableSlot<FnUninstallChunks>(t.table, t.uninstall_chunks)(
                  t.table, package_id, 1, &empty_language_selector) == XGR_E_INVALIDARG);
        CHECK(TableSlot<FnUninstallChunks>(t.table, t.uninstall_chunks)(
                  t.table, nullptr, 1, &tag_selector) == XGR_E_INVALIDARG);
        CHECK(TableSlot<FnUninstallChunks>(t.table, t.uninstall_chunks)(
                  t.table, package_id, 1, nullptr) == XGR_E_INVALIDARG);
        CHECK(TableSlot<FnUninstallChunks>(t.table, t.uninstall_chunks)(
                  t.table, other_package, 1, &tag_selector) == kNoPackageId);
        CHECK(TableSlot<FnUninstallChunks>(t.table, t.uninstall_chunks)(
                  t.table, package_id, 1, &tag_selector) == XGR_S_OK);
        CHECK(TableSlot<FnUninstallChunks>(t.table, t.uninstall_chunks)(
                  t.table, package_id, 1, &language_selector) == XGR_S_OK);
        CHECK(TableSlot<FnUninstallChunks>(t.table, t.uninstall_chunks)(
                  t.table, package_id, 1, &feature_selector) == XGR_S_OK);

        // Uninstall package: the documented false, because the running package
        // is in use and no other package is installed to remove.
        CHECK(!TableSlot<FnUninstallPackage>(t.table, t.uninstall_package)(t.table, package_id));
        CHECK(!TableSlot<FnUninstallPackage>(t.table, t.uninstall_package)(t.table, other_package));
        CHECK(!TableSlot<FnUninstallPackage>(t.table, t.uninstall_package)(t.table, nullptr));

        CHECK(TableSlot<FnCloseMonitor>(t.table, t.close_monitor)(t.table, install_monitor));
        CHECK(TableSlot<FnCloseMonitor>(t.table, t.close_monitor)(t.table, async_monitor));
      }
#if defined(_WIN32)
      const std::string log = capture.Text();
      CHECK(log.find("E_NOTIMPL") == std::string::npos);
#else
      // StderrCapture redirects the CRT stderr descriptor on Windows only, so
      // the log line is checked there; the returned codes above are checked on
      // every platform.
      (void)capture;
#endif
    }
    std::error_code capture_ec;
    std::filesystem::remove(capture_path, capture_ec);

    // Nothing the uninstall calls touched the offline model: chunk availability
    // is still Ready and the package still mounts and reports no add-on content.
    uint32_t after_uninstall = 99u;
    CHECK(TableSlot<FnFindChunk>(latest, 8)(latest, package_id, 0, nullptr, &after_uninstall) ==
          XGR_S_OK);
    CHECK(after_uninstall == XPackageChunkAvailability_Ready);
    uint64_t after_mount = 0;
    CHECK(TableSlot<FnMount>(latest, 23)(latest, package_id, &after_mount) == XGR_S_OK &&
          after_mount != 0ull);
    CHECK(TableSlot<FnCloseMount>(latest, 26)(latest, after_mount));
    PackageEnumerationState after_content;
    CHECK(TableSlot<FnEnumerate>(latest, 20)(
              latest, static_cast<uint32_t>(XPackageKind_Content), 1u, &after_content,
              reinterpret_cast<void *>(&CollectPackageCb)) == XGR_S_OK);
    CHECK(after_content.packages == 0u);

    // The latest table's other answers are unchanged: identity, locale,
    // enumeration and write stats. Its feature, chunk and Game enumerations are
    // backed by the same mounted package metadata as the earlier table.
    CHECK(TableSlot<FnIsPackaged>(latest, 3)(latest, &packaged) == XGR_S_OK && packaged);
    PackageEnumerationState latest_packages;
    CHECK(TableSlot<FnEnumerate>(latest, 20)(
              latest, static_cast<uint32_t>(XPackageKind_Game),
              static_cast<uint32_t>(XPackageEnumerationScope_ThisAndRelated), &latest_packages,
              reinterpret_cast<void *>(&CollectPackageCb)) == XGR_S_OK);
    CHECK(latest_packages.packages == 1u && latest_packages.package_id == package_id &&
          latest_packages.count == 1u);
    PackageEnumerationState latest_features;
    CHECK(TableSlot<FnEnumFeatures>(latest, 6)(
              latest, package_id, &latest_features,
              reinterpret_cast<void *>(&CollectFeatureCb)) == XGR_S_OK);
    CHECK(latest_features.features == 1u && latest_features.feature_id == "Game");
    PackageEnumerationState latest_chunks;
    CHECK(TableSlot<FnEnumChunks>(latest, 7)(
              latest, package_id, 0u, nullptr, &latest_chunks,
              reinterpret_cast<void *>(&CollectChunkCb)) == XGR_S_OK);
    CHECK(latest_chunks.chunks == 4u && latest_chunks.all_ready);
    XPackageWriteStats latest_stats{};
    CHECK(TableSlot<FnWriteStats>(latest, 32)(latest, &latest_stats) == XGR_S_OK);
    CHECK(latest_stats.bytesWritten == 0ull && latest_stats.writeCount == 0u);
    // Ref counting still pairs AddRef with Release on both tables.
    using FnAddRef = uint32_t(BLACKWALL_GDK_CALLBACK *)(void *);
    const uint32_t earlier_refs = TableSlot<FnAddRef>(earlier, 1)(earlier);
    CHECK(TableSlot<FnRelease>(earlier, 2)(earlier) == earlier_refs - 1u);
    const uint32_t latest_refs = TableSlot<FnAddRef>(latest, 1)(latest);
    CHECK(TableSlot<FnRelease>(latest, 2)(latest) == latest_refs - 1u);
  }

#if defined(_WIN32)
  // Issue #745: a synthetic boot whose preferred package drive letter is
  // occupied (C: is always present on the host) falls back to another letter,
  // publishes the chosen letter in BLACKWALL_PACKAGE_DRIVE, and the shim
  // answers that letter's drive root for the running package.
  {
    auto get_env = [](const char *name) -> std::string {
      const char *value = std::getenv(name);
      return value != nullptr ? value : "";
    };
    auto set_env = [](const char *name, const std::string &value) {
      _putenv_s(name, value.c_str());
    };
    const std::string saved_root = get_env("BLACKWALL_PACKAGE_ROOT");
    const std::string saved_drive = get_env("BLACKWALL_PACKAGE_DRIVE");
    char saved_cwd[MAX_PATH] = {};
    const DWORD saved_cwd_len = GetCurrentDirectoryA(MAX_PATH, saved_cwd);
    const std::filesystem::path package_dir =
        std::filesystem::path(BLACKWALL_BINARY_DIR) / "packages" / "default_boot_probe";
    CHECK(std::filesystem::exists(package_dir / "MicrosoftGame.Config"));
    blackwall::EmulatorConfig config;
    config.package_drive = 'C';  // occupied by the host system volume
    blackwall::Emulator emulator(config);
    const blackwall::Status boot_status = emulator.BootPackage(package_dir.string());
    const blackwall::PackageDriveBootRecord record = emulator.LastBootPackageDrive();
    if (saved_cwd_len > 0 && saved_cwd_len < MAX_PATH) {
      SetCurrentDirectoryA(saved_cwd);
    }
    CHECK(boot_status.ok());
    CHECK(record.mapped);
    CHECK(record.collision);
    CHECK(record.requested == 'C');
    CHECK(record.chosen != 0 && record.chosen != 'C');
    CHECK(record.published == record.chosen);

    set_env("BLACKWALL_PACKAGE_DRIVE", std::string(1, record.published));
    struct BootGuid {
      uint32_t d1;
      uint16_t d2;
      uint16_t d3;
      uint8_t d4[8];
    };
    constexpr BootGuid kApiPackage = {
        0xAF406016u, 0xE850u, 0x4AA8u, {0xA8, 0x8D, 0x2F, 0x3D, 0xCB, 0x9D, 0xAC, 0x7E}};
    constexpr BootGuid kIidPackageLater = {
        0xF92D8712u, 0x2B27u, 0x4D8Au, {0xBF, 0x01, 0x11, 0xA6, 0xF8, 0xE3, 0xEB, 0x42}};
    void *table = nullptr;
    CHECK(QueryApiImpl(&kApiPackage, &kIidPackageLater, &table) == XGR_S_OK && table != nullptr);
    using FnMount = XGameResult(BLACKWALL_GDK_CALLBACK *)(void *, const char *, uint64_t *);
    using FnCloseMount = bool(BLACKWALL_GDK_CALLBACK *)(void *, uint64_t);
    using FnPathSize = XGameResult(BLACKWALL_GDK_CALLBACK *)(void *, uint64_t, size_t *);
    using FnPath = XGameResult(BLACKWALL_GDK_CALLBACK *)(void *, uint64_t, size_t, char *,
                                                         size_t *);
    const char kCurrentId[] = "Blackwall.Title_1.0.0.0_x64__8wekyb3d8bbwe";
    const std::string expected = std::string(1, record.chosen) + ":\\";
    uint64_t handle = 0;
    CHECK(TableSlot<FnMount>(table, 23)(table, kCurrentId, &handle) == XGR_S_OK &&
          handle != 0ull);
    size_t size = 0;
    CHECK(TableSlot<FnPathSize>(table, 27)(table, handle, &size) == XGR_S_OK);
    CHECK(size == expected.size() + 1u);
    std::string path(size, '\0');
    size_t path_used = 0;
    CHECK(TableSlot<FnPath>(table, 31)(table, handle, path.size(), path.data(), &path_used) ==
          XGR_S_OK);
    CHECK(path_used == size);
    path.pop_back();
    CHECK(path == expected);
    CHECK(TableSlot<FnCloseMount>(table, 26)(table, handle));
    set_env("BLACKWALL_PACKAGE_ROOT", saved_root);
    set_env("BLACKWALL_PACKAGE_DRIVE", saved_drive);
  }
#endif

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
