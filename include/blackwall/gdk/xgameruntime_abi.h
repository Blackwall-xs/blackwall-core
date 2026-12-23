// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <atomic>

#if defined(_WIN32)
#  if defined(BLACKWALL_BUILDING_XGAMERUNTIME)
#    define BLACKWALL_XGR_API __declspec(dllexport)
#  else
#    define BLACKWALL_XGR_API __declspec(dllimport)
#  endif
#  define BLACKWALL_GDK_CALLBACK __stdcall
#else
#  define BLACKWALL_XGR_API
#  define BLACKWALL_GDK_CALLBACK
#endif

extern "C" {

// Standard GDK HRESULT values (matches Windows / Xbox GDK ABI).
using XGameResult = int32_t;

constexpr XGameResult XGR_S_OK = 0x00000000;
constexpr XGameResult XGR_E_FAIL = static_cast<XGameResult>(0x80004005u);
constexpr XGameResult XGR_E_INVALIDARG = static_cast<XGameResult>(0x80070057u);
constexpr XGameResult XGR_E_POINTER = static_cast<XGameResult>(0x80004003u);
constexpr XGameResult XGR_E_OUTOFMEMORY = static_cast<XGameResult>(0x8007000Eu);
constexpr XGameResult XGR_E_HANDLE = static_cast<XGameResult>(0x80070006u);
constexpr XGameResult XGR_E_ABORT = static_cast<XGameResult>(0x80004004u);
constexpr XGameResult XGR_E_PENDING = static_cast<XGameResult>(0x8000000Au);
constexpr XGameResult XGR_E_NOT_SUFFICIENT_BUFFER = static_cast<XGameResult>(0x8007007Au);
constexpr XGameResult XGR_E_NOTFOUND = static_cast<XGameResult>(0x80070490u);
constexpr XGameResult XGR_E_UNEXPECTED = static_cast<XGameResult>(0x8000FFFFu);
constexpr XGameResult XGR_E_NOT_SUPPORTED = static_cast<XGameResult>(0x80070032u);
constexpr XGameResult XGR_E_NO_TASK_QUEUE = static_cast<XGameResult>(0x800701ABu);
constexpr XGameResult XGR_E_GAMERUNTIME_NOT_INITIALIZED = static_cast<XGameResult>(0x89240100u);
constexpr XGameResult XGR_E_GS_USER_NOT_REGISTERED = static_cast<XGameResult>(0x80830001u);
constexpr XGameResult XGR_E_GS_CONTAINER_NOT_IN_SYNC = static_cast<XGameResult>(0x80830002u);
constexpr XGameResult XGR_E_GS_BLOB_NOT_FOUND = static_cast<XGameResult>(0x80830008u);
constexpr XGameResult XGR_E_GS_PROVIDED_BUFFER_TOO_SMALL = static_cast<XGameResult>(0x80830007u);
constexpr XGameResult XGR_E_GS_QUOTA_EXCEEDED = static_cast<XGameResult>(0x80830006u);
constexpr XGameResult XGR_E_NOINTERFACE = static_cast<XGameResult>(0x80004002u);
constexpr XGameResult XGR_E_NOTIMPL = static_cast<XGameResult>(0x80004001u);
// Public GDK XPackage error code: the package named is not installed, so a
// chunk request against it has nothing to answer for.
constexpr XGameResult XGR_E_GAMEPACKAGE_NO_PACKAGE_IDENTIFIER = static_cast<XGameResult>(0x89245208u);
constexpr XGameResult XGR_RO_E_CLOSED = static_cast<XGameResult>(0x80000013u);
constexpr XGameResult XGR_CLASS_E_CLASSNOTAVAILABLE = static_cast<XGameResult>(0x80040111u);

// ---------------------------------------------------------------------------
// XGameRuntimeInit.h
// ---------------------------------------------------------------------------
enum XGameRuntimeFeature : uint32_t {
    XGameRuntimeFeature_XTaskQueue = 0,
    XGameRuntimeFeature_XAsync = 1,
    XGameRuntimeFeature_XUser = 2,
    XGameRuntimeFeature_XGameSave = 3,
    XGameRuntimeFeature_XSystem = 4,
    XGameRuntimeFeature_XMem = 5,
    XGameRuntimeFeature_XThread = 6,
};

struct XGameRuntimeOptions {
    uint32_t gameConfigSource;
    const char* gameConfig;
};

BLACKWALL_XGR_API XGameResult XGameRuntimeInitialize();
BLACKWALL_XGR_API XGameResult XGameRuntimeInitializeWithOptions(
    const XGameRuntimeOptions* options);
BLACKWALL_XGR_API void XGameRuntimeUninitialize();
BLACKWALL_XGR_API XGameResult XGameRuntimeIsFeatureAvailable(
    XGameRuntimeFeature feature,
    bool* isAvailable);

// ---------------------------------------------------------------------------
// XTaskQueue.h
// ---------------------------------------------------------------------------
typedef struct XTaskQueueObject* XTaskQueueHandle;

enum XTaskQueuePort : uint32_t {
    XTaskQueuePort_Work = 0,
    XTaskQueuePort_Completion = 1,
};

typedef struct XTaskQueuePortObject* XTaskQueuePortHandle;

// Values match the public XTaskQueue.h; guests pass them as raw integers.
enum XTaskQueueDispatchMode : uint32_t {
    XTaskQueueDispatchMode_Manual = 0,
    XTaskQueueDispatchMode_ThreadPool = 1,
    XTaskQueueDispatchMode_SerializedThreadPool = 2,
    XTaskQueueDispatchMode_Immediate = 3,
};

struct XTaskQueueRegistrationToken {
    uint64_t token;
};

typedef void(BLACKWALL_GDK_CALLBACK XTaskQueueCallback)(void* context, bool canceled);
typedef void(BLACKWALL_GDK_CALLBACK XTaskQueueTerminatedCallback)(void* context);
typedef void(BLACKWALL_GDK_CALLBACK XTaskQueueMonitorCallback)(
    void* context,
    XTaskQueueHandle queue,
    XTaskQueuePort port);

BLACKWALL_XGR_API XGameResult XTaskQueueCreate(
    XTaskQueueDispatchMode workDispatchMode,
    XTaskQueueDispatchMode completionDispatchMode,
    XTaskQueueHandle* queue);
BLACKWALL_XGR_API XGameResult XTaskQueueCreateComposite(
    XTaskQueuePortHandle workPort,
    XTaskQueuePortHandle completionPort,
    XTaskQueueHandle* queue);
BLACKWALL_XGR_API XGameResult XTaskQueueGetPort(
    XTaskQueueHandle queue,
    XTaskQueuePort port,
    XTaskQueuePortHandle* portHandle);
BLACKWALL_XGR_API XGameResult XTaskQueueDuplicateHandle(
    XTaskQueueHandle queueHandle,
    XTaskQueueHandle* duplicatedHandle);
BLACKWALL_XGR_API void XTaskQueueCloseHandle(XTaskQueueHandle queue);
BLACKWALL_XGR_API XGameResult XTaskQueueSubmitCallback(
    XTaskQueueHandle queue,
    XTaskQueuePort port,
    void* callbackContext,
    XTaskQueueCallback* callback);
BLACKWALL_XGR_API XGameResult XTaskQueueSubmitDelayedCallback(
    XTaskQueueHandle queue,
    XTaskQueuePort port,
    uint32_t delayMs,
    void* callbackContext,
    XTaskQueueCallback* callback);
BLACKWALL_XGR_API bool XTaskQueueDispatch(
    XTaskQueueHandle queue,
    XTaskQueuePort port,
    uint32_t timeoutInMs);
BLACKWALL_XGR_API XGameResult XTaskQueueTerminate(
    XTaskQueueHandle queue,
    bool wait,
    void* callbackContext,
    XTaskQueueTerminatedCallback* callback);
BLACKWALL_XGR_API bool XTaskQueueIsTerminated(XTaskQueueHandle queue);
// Returns false (and a null handle) when the process queue was set to null.
// On success the caller owns the returned handle and must close it.
BLACKWALL_XGR_API bool XTaskQueueGetCurrentProcessTaskQueue(
    XTaskQueueHandle* queue);
BLACKWALL_XGR_API void XTaskQueueSetCurrentProcessTaskQueue(
    XTaskQueueHandle queue);
BLACKWALL_XGR_API XGameResult XTaskQueueRegisterMonitor(
    XTaskQueueHandle queue,
    void* callbackContext,
    XTaskQueueMonitorCallback* callback,
    XTaskQueueRegistrationToken* token);
BLACKWALL_XGR_API void XTaskQueueUnregisterMonitor(
    XTaskQueueHandle queue,
    XTaskQueueRegistrationToken token);
// waitHandle is a Win32 waitable HANDLE. The callback is submitted to the port
// each time the handle is signaled, until the waiter is unregistered.
BLACKWALL_XGR_API XGameResult XTaskQueueRegisterWaiter(
    XTaskQueueHandle queue,
    XTaskQueuePort port,
    void* waitHandle,
    void* callbackContext,
    XTaskQueueCallback* callback,
    XTaskQueueRegistrationToken* token);
BLACKWALL_XGR_API void XTaskQueueUnregisterWaiter(
    XTaskQueueHandle queue,
    XTaskQueueRegistrationToken token);

// ---------------------------------------------------------------------------
// XAsync.h
// ---------------------------------------------------------------------------
struct XAsyncBlock;
typedef void(BLACKWALL_GDK_CALLBACK XAsyncCompletionRoutine)(XAsyncBlock* asyncBlock);
typedef XGameResult(BLACKWALL_GDK_CALLBACK XAsyncWork)(XAsyncBlock* asyncBlock);

struct XAsyncBlock {
    XTaskQueueHandle queue;
    void* context;
    XAsyncCompletionRoutine* callback;
    unsigned char internal[sizeof(void*) * 4];
};

BLACKWALL_XGR_API XGameResult XAsyncGetStatus(XAsyncBlock* asyncBlock, bool wait);
BLACKWALL_XGR_API XGameResult XAsyncGetResultSize(XAsyncBlock* asyncBlock, size_t* bufferSize);
BLACKWALL_XGR_API void XAsyncCancel(XAsyncBlock* asyncBlock);
BLACKWALL_XGR_API XGameResult XAsyncRun(XAsyncBlock* asyncBlock, XAsyncWork* work);

// ---------------------------------------------------------------------------
// XAsyncProvider.h
// ---------------------------------------------------------------------------
enum XAsyncOp : uint32_t {
    XAsyncOp_Begin = 0,
    XAsyncOp_DoWork = 1,
    XAsyncOp_GetResult = 2,
    XAsyncOp_Cancel = 3,
    XAsyncOp_Cleanup = 4,
};

struct XAsyncProviderData {
    XAsyncBlock* async;
    size_t bufferSize;
    void* buffer;
    void* context;
};

typedef XGameResult(BLACKWALL_GDK_CALLBACK XAsyncProvider)(
    XAsyncOp op,
    const XAsyncProviderData* data);

BLACKWALL_XGR_API XGameResult XAsyncBegin(
    XAsyncBlock* asyncBlock,
    void* context,
    const void* identity,
    const char* identityName,
    XAsyncProvider* provider);
BLACKWALL_XGR_API XGameResult XAsyncSchedule(XAsyncBlock* asyncBlock, uint32_t delayInMs);
BLACKWALL_XGR_API void XAsyncComplete(
    XAsyncBlock* asyncBlock,
    XGameResult result,
    size_t requiredBufferSize);
BLACKWALL_XGR_API XGameResult XAsyncGetResult(
    XAsyncBlock* asyncBlock,
    const void* identity,
    size_t bufferSize,
    void* buffer,
    size_t* bufferUsed);

// ---------------------------------------------------------------------------
// XSystem.h
// ---------------------------------------------------------------------------
// The version fields are read both as four 16-bit components and as one
// 64-bit value, the shape the console header uses. MSVC reports the anonymous
// struct inside the anonymous union as C4201 at /W4; the layout is intentional
// and matches the ABI, so silence that one warning around the declaration.
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4201)
#endif
struct XVersion {
    union {
        struct {
            uint16_t major;
            uint16_t minor;
            uint16_t build;
            uint16_t revision;
        };
        uint64_t Value;
    };
};
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

struct XSystemAnalyticsInfo {
    XVersion osVersion;
    XVersion hostingOsVersion;
    char family[64];
    char form[64];
};

struct XSystemRuntimeInfo {
    XVersion runtimeVersion;
    XVersion availableVersion;
};

BLACKWALL_XGR_API uint32_t XSystemGetDeviceType();
BLACKWALL_XGR_API XSystemAnalyticsInfo XSystemGetAnalyticsInfo();
BLACKWALL_XGR_API XSystemRuntimeInfo XSystemGetRuntimeInfo();
BLACKWALL_XGR_API XGameResult XSystemGetAppSpecificDeviceId(
    size_t appSpecificDeviceIdSize,
    char* appSpecificDeviceId,
    size_t* appSpecificDeviceIdUsed);
BLACKWALL_XGR_API XGameResult XSystemGetConsoleId(
    size_t consoleIdSize,
    char* consoleId,
    size_t* consoleIdUsed);
BLACKWALL_XGR_API XGameResult XSystemGetXboxLiveSandboxId(
    size_t sandboxIdSize,
    char* sandboxId,
    size_t* sandboxIdUsed);
BLACKWALL_XGR_API bool XSystemIsHandleValid(void* handle);
BLACKWALL_XGR_API void* XSystemGetProcessHandle();
BLACKWALL_XGR_API uint32_t XSystemGetConsoleType();

// ---------------------------------------------------------------------------
// XUser.h
// ---------------------------------------------------------------------------
typedef struct XUser* XUserHandle;

struct XUserLocalId {
    uint64_t value;
};

enum XUserAddOptions : uint32_t {
    XUserAddOptions_None = 0x00,
    XUserAddOptions_AddDefaultUserSilently = 0x01,
    XUserAddOptions_AllowGuests = 0x02,
    XUserAddOptions_AddDefaultUserAllowingUI = 0x04,
};

enum XUserGamertagComponent : uint32_t {
    XUserGamertagComponent_Classic = 0,
    XUserGamertagComponent_Modern = 1,
    XUserGamertagComponent_ModernSuffix = 2,
    XUserGamertagComponent_UniqueModern = 3,
};

enum XUserState : uint32_t {
    XUserState_SignedIn = 0,
    XUserState_SigningOut = 1,
    XUserState_SignedOut = 2,
};

enum XUserAgeGroup : uint32_t {
    XUserAgeGroup_Unknown = 0,
    XUserAgeGroup_Child = 1,
    XUserAgeGroup_Teen = 2,
    XUserAgeGroup_Adult = 3,
};

enum XUserPrivilegeOptions : uint32_t {
    XUserPrivilegeOptions_None = 0x00,
    XUserPrivilegeOptions_AllUsers = 0x01,
};

enum XUserPrivilege : uint32_t {
    XUserPrivilege_CrossPlay = 185,
    XUserPrivilege_Clubs = 188,
    XUserPrivilege_Sessions = 189,
    XUserPrivilege_Broadcast = 190,
    XUserPrivilege_ManageProfilePrivacy = 196,
    XUserPrivilege_GameDvr = 198,
    XUserPrivilege_MultiplayerParties = 203,
    XUserPrivilege_CloudManageSession = 207,
    XUserPrivilege_CloudJoinSession = 208,
    XUserPrivilege_CloudSavedGames = 209,
    XUserPrivilege_SocialNetworkSharing = 220,
    XUserPrivilege_UserGeneratedContent = 247,
    XUserPrivilege_Communications = 252,
    XUserPrivilege_Multiplayer = 254,
    XUserPrivilege_AddFriends = 255,
};

enum XUserPrivilegeDenyReason : uint32_t {
    XUserPrivilegeDenyReason_None = 0,
    XUserPrivilegeDenyReason_PurchaseRequired = 1,
    XUserPrivilegeDenyReason_Restricted = 2,
    XUserPrivilegeDenyReason_Banned = 3,
    XUserPrivilegeDenyReason_Unknown = 0xFFFFFFFFu,
};

enum XUserGamerPictureSize : uint32_t {
    XUserGamerPictureSize_Small = 0,
    XUserGamerPictureSize_Medium = 1,
    XUserGamerPictureSize_Large = 2,
    XUserGamerPictureSize_ExtraLarge = 3,
};

enum XUserGetTokenAndSignatureOptions : uint32_t {
    XUserGetTokenAndSignatureOptions_None = 0x00,
    XUserGetTokenAndSignatureOptions_ForceRefresh = 0x01,
    XUserGetTokenAndSignatureOptions_AllUsers = 0x02,
};

struct XUserGetTokenAndSignatureHttpHeader {
    const char* name;
    const char* value;
};

struct XUserGetTokenAndSignatureData {
    size_t tokenSize;
    size_t signatureSize;
    const char* token;
    const char* signature;
};

struct XUserGetTokenAndSignatureUtf16HttpHeader {
    const wchar_t* name;
    const wchar_t* value;
};

struct XUserGetTokenAndSignatureUtf16Data {
    size_t tokenSize;
    size_t signatureSize;
    const wchar_t* token;
    const wchar_t* signature;
};

typedef struct XUserSignOutDeferral* XUserSignOutDeferralHandle;
typedef void(BLACKWALL_GDK_CALLBACK XUserChangeEventCallback)(
    void* context,
    XUserLocalId userLocalId,
    uint32_t event);

BLACKWALL_XGR_API XGameResult XUserAddAsync(
    XUserAddOptions options,
    XAsyncBlock* async);
BLACKWALL_XGR_API XGameResult XUserAddResult(
    XAsyncBlock* async,
    XUserHandle* newUser);
BLACKWALL_XGR_API XGameResult XUserDuplicateHandle(
    XUserHandle handle,
    XUserHandle* duplicatedHandle);
BLACKWALL_XGR_API void XUserCloseHandle(XUserHandle user);
BLACKWALL_XGR_API int32_t XUserCompare(XUserHandle user1, XUserHandle user2);
BLACKWALL_XGR_API XGameResult XUserGetId(XUserHandle user, uint64_t* userId);
BLACKWALL_XGR_API XGameResult XUserGetLocalId(XUserHandle user, XUserLocalId* userLocalId);
BLACKWALL_XGR_API XGameResult XUserFindUserByLocalId(
    XUserLocalId userLocalId,
    XUserHandle* handle);
BLACKWALL_XGR_API XGameResult XUserFindUserById(
    uint64_t userId,
    XUserHandle* handle);
BLACKWALL_XGR_API XGameResult XUserGetGamertag(
    XUserHandle user,
    XUserGamertagComponent gamertagComponent,
    size_t gamertagSize,
    char* gamertag,
    size_t* gamertagUsed);
BLACKWALL_XGR_API XGameResult XUserGetGamerPictureAsync(
    XUserHandle user,
    XUserGamerPictureSize pictureSize,
    XAsyncBlock* async);
BLACKWALL_XGR_API XGameResult XUserGetGamerPictureResultSize(
    XAsyncBlock* async,
    size_t* bufferSize);
BLACKWALL_XGR_API XGameResult XUserGetGamerPictureResult(
    XAsyncBlock* async,
    size_t bufferSize,
    void* buffer,
    size_t* bufferUsed);
BLACKWALL_XGR_API XGameResult XUserGetState(XUserHandle user, XUserState* state);
BLACKWALL_XGR_API XGameResult XUserGetAgeGroup(XUserHandle user, XUserAgeGroup* ageGroup);
BLACKWALL_XGR_API XGameResult XUserGetIsGuest(XUserHandle user, bool* isGuest);
BLACKWALL_XGR_API XGameResult XUserGetMaxUsers(uint32_t* maxUsers);
BLACKWALL_XGR_API XGameResult XUserCheckPrivilege(
    XUserHandle user,
    XUserPrivilegeOptions options,
    XUserPrivilege privilege,
    bool* hasPrivilege,
    XUserPrivilegeDenyReason* reason);
BLACKWALL_XGR_API XGameResult XUserResolvePrivilegeWithUiAsync(
    XUserHandle user,
    XUserPrivilegeOptions options,
    XUserPrivilege privilege,
    XAsyncBlock* async);
BLACKWALL_XGR_API XGameResult XUserResolvePrivilegeWithUiResult(XAsyncBlock* async);
BLACKWALL_XGR_API XGameResult XUserGetTokenAndSignatureAsync(
    XUserHandle user,
    XUserGetTokenAndSignatureOptions options,
    const char* method,
    const char* url,
    size_t headerCount,
    const XUserGetTokenAndSignatureHttpHeader* headers,
    size_t bodySize,
    const void* bodyBuffer,
    XAsyncBlock* async);
BLACKWALL_XGR_API XGameResult XUserGetTokenAndSignatureResultSize(
    XAsyncBlock* async,
    size_t* bufferSize);
BLACKWALL_XGR_API XGameResult XUserGetTokenAndSignatureResult(
    XAsyncBlock* async,
    size_t bufferSize,
    void* buffer,
    XUserGetTokenAndSignatureData** ptrToBuffer,
    size_t* bufferUsed);
BLACKWALL_XGR_API XGameResult XUserGetTokenAndSignatureUtf16Async(
    XUserHandle user,
    XUserGetTokenAndSignatureOptions options,
    const wchar_t* method,
    const wchar_t* url,
    size_t headerCount,
    const XUserGetTokenAndSignatureUtf16HttpHeader* headers,
    size_t bodySize,
    const void* bodyBuffer,
    XAsyncBlock* async);
BLACKWALL_XGR_API XGameResult XUserGetTokenAndSignatureUtf16ResultSize(
    XAsyncBlock* async,
    size_t* bufferSize);
BLACKWALL_XGR_API XGameResult XUserGetTokenAndSignatureUtf16Result(
    XAsyncBlock* async,
    size_t bufferSize,
    void* buffer,
    XUserGetTokenAndSignatureUtf16Data** ptrToBuffer,
    size_t* bufferUsed);
BLACKWALL_XGR_API XGameResult XUserResolveIssueWithUiAsync(
    XUserHandle user,
    const char* url,
    XAsyncBlock* async);
BLACKWALL_XGR_API XGameResult XUserResolveIssueWithUiResult(XAsyncBlock* async);
BLACKWALL_XGR_API XGameResult XUserResolveIssueWithUiUtf16Async(
    XUserHandle user,
    const wchar_t* url,
    XAsyncBlock* async);
BLACKWALL_XGR_API XGameResult XUserResolveIssueWithUiUtf16Result(XAsyncBlock* async);
BLACKWALL_XGR_API XGameResult XUserRegisterForChangeEvent(
    XTaskQueueHandle queue,
    void* context,
    XUserChangeEventCallback* callback,
    XTaskQueueRegistrationToken* token);
BLACKWALL_XGR_API bool XUserUnregisterForChangeEvent(
    XTaskQueueRegistrationToken token,
    bool wait);
BLACKWALL_XGR_API XGameResult XUserGetSignOutDeferral(XUserSignOutDeferralHandle* deferral);
BLACKWALL_XGR_API void XUserCloseSignOutDeferralHandle(XUserSignOutDeferralHandle deferral);
// Legacy convenience helper retained for early synthetic tests.
BLACKWALL_XGR_API XGameResult XUserGetDefaultXuid(uint64_t* out_xuid);

// ---------------------------------------------------------------------------
// XGameSave.h
// ---------------------------------------------------------------------------
typedef struct XGameSaveProvider* XGameSaveProviderHandle;
typedef struct XGameSaveContainer* XGameSaveContainerHandle;
typedef struct XGameSaveUpdate* XGameSaveUpdateHandle;

struct XGameSaveContainerInfo {
    const char* name;
    const char* displayName;
    uint32_t blobCount;
    uint64_t totalSize;
    int64_t lastModifiedTime;
    bool needsSync;
};

struct XGameSaveBlobInfo {
    const char* name;
    uint32_t size;
};

struct XGameSaveBlob {
    XGameSaveBlobInfo info;
    uint8_t* data;
};

typedef bool(BLACKWALL_GDK_CALLBACK XGameSaveContainerInfoCallback)(
    const XGameSaveContainerInfo* container,
    void* context);
typedef bool(BLACKWALL_GDK_CALLBACK XGameSaveBlobInfoCallback)(
    const XGameSaveBlobInfo* info,
    void* context);

BLACKWALL_XGR_API XGameResult XGameSaveInitializeProvider(
    XUserHandle requestingUser,
    const char* configurationId,
    bool syncOnDemand,
    XGameSaveProviderHandle* provider);
BLACKWALL_XGR_API XGameResult XGameSaveInitializeProviderAsync(
    XUserHandle requestingUser,
    const char* configurationId,
    bool syncOnDemand,
    XAsyncBlock* async);
BLACKWALL_XGR_API XGameResult XGameSaveInitializeProviderResult(
    XAsyncBlock* async,
    XGameSaveProviderHandle* provider);
BLACKWALL_XGR_API void XGameSaveCloseProvider(XGameSaveProviderHandle provider);
BLACKWALL_XGR_API XGameResult XGameSaveGetRemainingQuota(
    XGameSaveProviderHandle provider,
    int64_t* remainingQuota);
BLACKWALL_XGR_API XGameResult XGameSaveGetRemainingQuotaAsync(
    XGameSaveProviderHandle provider,
    XAsyncBlock* async);
BLACKWALL_XGR_API XGameResult XGameSaveGetRemainingQuotaResult(
    XAsyncBlock* async,
    int64_t* remainingQuota);
BLACKWALL_XGR_API XGameResult XGameSaveCreateContainer(
    XGameSaveProviderHandle provider,
    const char* name,
    XGameSaveContainerHandle* containerContext);
BLACKWALL_XGR_API void XGameSaveCloseContainer(XGameSaveContainerHandle context);
BLACKWALL_XGR_API XGameResult XGameSaveDeleteContainer(
    XGameSaveProviderHandle provider,
    const char* name);
BLACKWALL_XGR_API XGameResult XGameSaveDeleteContainerAsync(
    XGameSaveProviderHandle provider,
    const char* name,
    XAsyncBlock* async);
BLACKWALL_XGR_API XGameResult XGameSaveDeleteContainerResult(XAsyncBlock* async);
BLACKWALL_XGR_API XGameResult XGameSaveEnumerateContainerInfo(
    XGameSaveProviderHandle provider,
    void* context,
    XGameSaveContainerInfoCallback* callback);
BLACKWALL_XGR_API XGameResult XGameSaveEnumerateContainerInfoByName(
    XGameSaveProviderHandle provider,
    const char* containerNamePrefix,
    void* context,
    XGameSaveContainerInfoCallback* callback);
BLACKWALL_XGR_API XGameResult XGameSaveGetContainerInfo(
    XGameSaveProviderHandle provider,
    const char* containerName,
    void* context,
    XGameSaveContainerInfoCallback* callback);
BLACKWALL_XGR_API XGameResult XGameSaveCreateUpdate(
    XGameSaveContainerHandle container,
    const char* displayName,
    XGameSaveUpdateHandle* updateContext);
BLACKWALL_XGR_API void XGameSaveCloseUpdate(XGameSaveUpdateHandle context);
BLACKWALL_XGR_API XGameResult XGameSaveSubmitBlobWrite(
    XGameSaveUpdateHandle updateContext,
    const char* blobName,
    const uint8_t* data,
    size_t byteCount);
BLACKWALL_XGR_API XGameResult XGameSaveSubmitBlobDelete(
    XGameSaveUpdateHandle updateContext,
    const char* blobName);
BLACKWALL_XGR_API XGameResult XGameSaveSubmitUpdate(
    XGameSaveUpdateHandle updateContext);
BLACKWALL_XGR_API XGameResult XGameSaveSubmitUpdateAsync(
    XGameSaveUpdateHandle updateContext,
    XAsyncBlock* async);
BLACKWALL_XGR_API XGameResult XGameSaveSubmitUpdateResult(XAsyncBlock* async);
BLACKWALL_XGR_API XGameResult XGameSaveReadBlobData(
    XGameSaveContainerHandle container,
    const char** blobNames,
    uint32_t* countOfBlobs,
    size_t blobsSize,
    XGameSaveBlob* blobData);
BLACKWALL_XGR_API XGameResult XGameSaveReadBlobDataAsync(
    XGameSaveContainerHandle container,
    const char** blobNames,
    uint32_t countOfBlobs,
    XAsyncBlock* async);
BLACKWALL_XGR_API XGameResult XGameSaveReadBlobDataResult(
    XAsyncBlock* async,
    size_t blobsSize,
    XGameSaveBlob* blobData,
    uint32_t* countOfBlobs);
BLACKWALL_XGR_API XGameResult XGameSaveEnumerateBlobInfo(
    XGameSaveContainerHandle container,
    void* context,
    XGameSaveBlobInfoCallback* callback);
BLACKWALL_XGR_API XGameResult XGameSaveEnumerateBlobInfoByName(
    XGameSaveContainerHandle container,
    const char* blobNamePrefix,
    void* context,
    XGameSaveBlobInfoCallback* callback);

// ---------------------------------------------------------------------------
// XGameSaveFiles.h
// ---------------------------------------------------------------------------
// The folder is a host directory the title reads and writes with ordinary
// file I/O. The result has no trailing separator.
BLACKWALL_XGR_API XGameResult XGameSaveFilesGetFolderWithUiAsync(
    XUserHandle requestingUser,
    const char* configurationId,
    XAsyncBlock* async);
BLACKWALL_XGR_API XGameResult XGameSaveFilesGetFolderWithUiResult(
    XAsyncBlock* async,
    size_t folderSize,
    char* folderResult);
BLACKWALL_XGR_API XGameResult XGameSaveFilesGetRemainingQuota(
    XUserHandle userContext,
    const char* configurationId,
    int64_t* remainingQuota);

// ---------------------------------------------------------------------------
// XPackage.h
// ---------------------------------------------------------------------------
// The host user's locale name ("en-US"), matched against the languages the
// package declares when there are any. BLACKWALL_LOCALE overrides it.
BLACKWALL_XGR_API XGameResult XPackageGetUserLocale(size_t localeSize, char* locale);

// How much of a chunk set is on the disk. Values match the public
// XPackage.h, and a guest passes them as raw integers through the API table.
enum XPackageChunkAvailability : uint32_t {
    XPackageChunkAvailability_Ready = 0,        // installed, readable now
    XPackageChunkAvailability_Pending = 1,      // not installed, install queued
    XPackageChunkAvailability_Installable = 2,  // not installed, could download
    XPackageChunkAvailability_Unavailable = 3,  // cannot be downloaded
};

// How a title names the chunks it asks about. Only the shape the offline shim
// reads is modelled: the selector kind, the chunk id it names, and the name
// string the tag, language and feature selectors carry at the same offset.
enum XPackageChunkSelectorType : uint32_t {
    XPackageChunkSelectorType_Language = 0,
    XPackageChunkSelectorType_Tag = 1,
    XPackageChunkSelectorType_ChunkId = 2,
    XPackageChunkSelectorType_Feature = 3,
};

struct XPackageChunkSelector {
    uint32_t type;      // XPackageChunkSelectorType
    uint32_t chunkId;   // the ChunkId selector's id
    const char* tag;    // the Tag, Language or Feature selector's name
};

// What an installation monitor reports. The offline shim has already
// installed everything it models, so a monitor created here is complete and
// launchable on its first read.
struct XPackageInstallationProgress {
    uint64_t totalBytes;
    uint64_t installedBytes;
    uint32_t totalChunks;
    uint32_t installedChunks;
    uint32_t launchable;  // bool: the installed set can be launched
    uint32_t reserved;
};

// Output write statistics of a mounted installation. The offline shim reads
// no guest-supplied output stream, so every field is zero and the call
// succeeds; a title that logs the figures sees "no writes yet".
struct XPackageWriteStats {
    uint64_t startTime;   // QPC of the first write
    uint64_t duration;    // QPC span of the write window
    uint64_t bytesWritten;
    uint32_t writeCount;
    uint32_t reserved;
};

// The package kind XPackageEnumeratePackages selects (public XPackageKind
// order).
enum XPackageKind : uint32_t {
    XPackageKind_Game = 0,
    XPackageKind_Content = 1,
    XPackageKind_PublisherContent = 2,
};

// How far XPackageEnumeratePackages reaches from the running process (public
// XPackageEnumerationScope order).
enum XPackageEnumerationScope : uint32_t {
    XPackageEnumerationScope_ThisOnly = 0,
    XPackageEnumerationScope_ThisAndRelated = 1,
    XPackageEnumerationScope_ThisPublisher = 2,
};

// One enumerated package. A callback sees this only for the duration of the
// callback, as on the console.
struct XPackageDetails {
    const char* packageIdentifier;
    XVersion version;
    uint32_t kind;  // XPackageKind
    const char* displayName;
    const char* description;
    const char* publisher;
    const char* storeId;
    bool installing;
    uint32_t index;
    uint32_t count;
    bool ageRestricted;
    const char* titleID;
};

// One feature declared in the package's layout.
struct XPackageFeature {
    const char* id;
    const char* displayName;
    const char* tags;
    bool hidden;
    uint32_t storeIdCount;
    const char** storeIds;
};

typedef bool(BLACKWALL_GDK_CALLBACK* XPackageEnumerationCallback)(
    void* context,
    const XPackageDetails* details);
typedef bool(BLACKWALL_GDK_CALLBACK* XPackageFeatureEnumerationCallback)(
    void* context,
    const XPackageFeature* feature);
typedef bool(BLACKWALL_GDK_CALLBACK* XPackageChunkAvailabilityCallback)(
    void* context,
    const XPackageChunkSelector* selector,
    XPackageChunkAvailability availability);

// ---------------------------------------------------------------------------
// XMem.h (GDK Memory & Unified Virtual Memory Hooks)
// ---------------------------------------------------------------------------
typedef void*(BLACKWALL_GDK_CALLBACK XMemAllocFunction)(
    size_t dwSize,
    uint64_t dwAttributes);
typedef void(BLACKWALL_GDK_CALLBACK XMemFreeFunction)(
    void* lpAddress,
    uint64_t dwAttributes);

BLACKWALL_XGR_API void* XMemAllocDefault(size_t dwSize, uint64_t dwAttributes);
BLACKWALL_XGR_API void XMemFreeDefault(void* lpAddress, uint64_t dwAttributes);
BLACKWALL_XGR_API void* XMemAlloc(size_t dwSize, uint64_t dwAttributes);
BLACKWALL_XGR_API void XMemFree(void* lpAddress, uint64_t dwAttributes);
BLACKWALL_XGR_API XGameResult XMemSetAllocationHooks(
    XMemAllocFunction* allocFunc,
    XMemFreeFunction* freeFunc);
BLACKWALL_XGR_API XGameResult XMemGetAllocationHooks(
    XMemAllocFunction** allocFunc,
    XMemFreeFunction** freeFunc);
// Parameter order checked against the console xmem.dll and a title's calls:
// VirtualAlloc with the XMem flags inserted before the protection.
BLACKWALL_XGR_API void* XMemVirtualAlloc(
    void* lpAddress,
    size_t dwSize,
    uint32_t flAllocationType,
    uint64_t dwXMemFlags,
    uint32_t flProtect);
BLACKWALL_XGR_API bool XMemVirtualFree(
    void* address,
    size_t size,
    uint32_t freeType);

// Guest XMemVirtualAlloc failure statistics (issue #843). A failed guest
// allocation is counted once here with the last host error it reported on
// stderr; the shim never writes the failure to a file.
typedef struct XMEM_VIRTUAL_ALLOC_STATS {
    uint64_t Failures;
    uint32_t LastHostError;
    uint32_t Reserved;
} XMEM_VIRTUAL_ALLOC_STATS;

BLACKWALL_XGR_API XGameResult BlackwallXMemVirtualAllocStats(
    XMEM_VIRTUAL_ALLOC_STATS* pOutStats);

// Guest XMem section watch and backing statistics (issue #942). The counters
// report the mapped section view protections and the guest physical-page
// section backing the shim applied on the routed guest allocation path. All
// fields are zero while the watch and file-backed switches are off.
typedef struct XMEM_GUEST_SECTION_STATS {
    uint64_t FileBackedSections;
    uint64_t FileBackedFallbacks;
    uint64_t ProtectedRanges;
    uint64_t WatchedBytes;
    uint64_t ProtectionFailures;
    uint64_t RegisteredRanges;
    uint64_t WatchedPages;
    uint64_t HandledFaults;
} XMEM_GUEST_SECTION_STATS;

BLACKWALL_XGR_API XGameResult BlackwallXMemGuestSectionStats(
    XMEM_GUEST_SECTION_STATS* pOutStats);

// Takes the dirty frame indices the guest watch recorded for `token` (one
// allocation's guest frame base), re-arming them. `outCount` is the number of
// indices copied, at most `capacity`.
BLACKWALL_XGR_API XGameResult BlackwallXMemGuestTakeDirty(
    uint64_t token,
    uint32_t* outIndices,
    uint32_t capacity,
    uint32_t* outCount);

typedef struct XMEM_PHYSICAL_MEMORY_STATS {
    uint64_t TotalPhysicalBytes;
    uint64_t ActivePhysicalCount;
    uint64_t TotalVirtualMappedBytes;
    uint64_t ActiveVirtualMappingCount;
} XMEM_PHYSICAL_MEMORY_STATS;

BLACKWALL_XGR_API XGameResult XMemAllocatePhysical(
    size_t dwSize,
    uint64_t ullPageSize,
    uint32_t bGpuVisible,
    uint64_t* pOutPhysId);
BLACKWALL_XGR_API XGameResult XMemFreePhysical(
    uint64_t ullPhysId);
BLACKWALL_XGR_API XGameResult XMemMapVirtual(
    uint64_t ullPhysId,
    size_t ullPhysOffset,
    size_t dwSize,
    uint32_t bWriteCombined,
    void** ppOutVirtual);
BLACKWALL_XGR_API XGameResult XMemUnmapVirtual(
    void* lpAddress);
BLACKWALL_XGR_API XGameResult XMemGetPhysicalMemoryStats(
    XMEM_PHYSICAL_MEMORY_STATS* pOutStats);

typedef struct XMEM_TITLE_MEMORY_INFO {
    uint64_t TotalTitleMemoryBytes;
    uint64_t AvailableMemoryBytes;
    uint64_t AllocatedPhysicalBytes;
    uint64_t AllocatedVirtualBytes;
} XMEM_TITLE_MEMORY_INFO;

BLACKWALL_XGR_API XGameResult XMemGetTitleMemoryInfo(
    XMEM_TITLE_MEMORY_INFO* pOutInfo);

// Console xmem.dll exact ABI (64 KiB physical page table, query, working set, transfer)
typedef struct XMEM_MEMORY_BASIC_INFORMATION {
    void* BaseAddress;
    void* AllocationBase;
    uint32_t AllocationProtect;
    uint16_t PartitionId;
    uint16_t Reserved0;
    size_t RegionSize;
    uint32_t State;
    uint32_t Protect;
    uint32_t Type;
    uint32_t Reserved1;
    uint64_t XMemFlags;
    uint32_t TagCode;
    uint8_t Tag[4];
} XMEM_MEMORY_BASIC_INFORMATION;

typedef struct XMEM_WORKING_SET_STATISTICS {
    size_t TitleLimit;
    size_t TitleUsed;
    size_t ToolsLimit;
    size_t ToolsUsed;
    uint32_t StackUsed;
    uint32_t PhysicalPages;
    size_t GpuOptimalLimit;
    size_t GpuOptimalUsed;
    size_t ToolsGpuOptimalLimit;
    size_t ToolsGpuOptimalUsed;
    uint32_t KernelPoolUsed;
    uint32_t KernelPoolLimit;
} XMEM_WORKING_SET_STATISTICS;

BLACKWALL_XGR_API int32_t XMemAllocatePhysicalPages(
    uint64_t dwXMemFlags,
    size_t* pNumberOfPages,
    size_t* pPageArray);
BLACKWALL_XGR_API int32_t XMemFreePhysicalPages(
    size_t numberOfPages,
    const size_t* pPageArray);
BLACKWALL_XGR_API void* XMemMapPhysicalPages(
    void* lpAddress,
    size_t numberOfPages,
    const size_t* pPageArray);
BLACKWALL_XGR_API int32_t XMemMapPhysicalPagesScatter(
    void* const* lpAddresses,
    size_t numberOfPages,
    const size_t* pPageArray);
BLACKWALL_XGR_API int32_t XMemVirtualQuery(
    void* hProcess,
    const void* lpAddress,
    XMEM_MEMORY_BASIC_INFORMATION* lpBuffer);
BLACKWALL_XGR_API int32_t XMemGetWorkingSetStatistics(
    uint32_t dwWhich,
    XMEM_WORKING_SET_STATISTICS* lpStats);
BLACKWALL_XGR_API int32_t XMemTransferMemory(
    uint32_t dwKind,
    size_t dwSize);
BLACKWALL_XGR_API int32_t XMemIsToolsMemAvailable(void);
BLACKWALL_XGR_API int32_t XMemUnmapPhysicalPages(void* lpVirtualAddress, size_t numberOfPages);
BLACKWALL_XGR_API size_t XMemGetPageSize(uint64_t dwXMemFlags);

BLACKWALL_XGR_API uint32_t XThreadGetCurrentThreadId(void);

// ---------------------------------------------------------------------------
// XThread.h & XGame.h
// ---------------------------------------------------------------------------
BLACKWALL_XGR_API bool XThreadIsTimeSensitive();
BLACKWALL_XGR_API XGameResult XThreadSetTimeSensitive(bool isTimeSensitive);
BLACKWALL_XGR_API void XThreadAssertNotTimeSensitive();
BLACKWALL_XGR_API XGameResult XGameGetXboxTitleId(uint32_t* titleId);

// ---------------------------------------------------------------------------
// Verified EmbeddedXvd xgameruntime.dll exports (XError + ApiImpl)
// ---------------------------------------------------------------------------
BLACKWALL_XGR_API void XErrorReport(XGameResult hr, const char* msg);
BLACKWALL_XGR_API XGameResult InitializeApiImpl(uint32_t build, uint32_t revision);
BLACKWALL_XGR_API XGameResult InitializeApiImplEx(uint32_t build, uint32_t revision, uint64_t flags);
BLACKWALL_XGR_API XGameResult InitializeApiImplEx2(
    uint32_t build,
    uint32_t revision,
    uint64_t flags,
    const void* options);

// App lifecycle notifications (api-ms-win-core-psm-appnotify)
typedef void(BLACKWALL_GDK_CALLBACK AppStateChangeRoutine)(uint8_t quiesced, void* context);
BLACKWALL_XGR_API uint32_t RegisterAppStateChangeNotification(
    AppStateChangeRoutine* routine,
    void* context,
    uintptr_t* registration);
BLACKWALL_XGR_API void UnregisterAppStateChangeNotification(uintptr_t registration);
BLACKWALL_XGR_API uint32_t RegisterAppConstrainedChangeNotification(
    AppStateChangeRoutine* routine,
    void* context,
    uintptr_t* registration);
BLACKWALL_XGR_API void UnregisterAppConstrainedChangeNotification(uintptr_t registration);

// ---------------------------------------------------------------------------
// XSAPI (Xbl*) & WinRT (XWinRT*) Offline HLE Services
// ---------------------------------------------------------------------------
typedef struct XblContextObject* XblContextHandle;
typedef struct XblAchievementsResultObject* XblAchievementsResultHandle;
typedef struct XblMultiplayerSessionObject* XblMultiplayerSessionHandle;
typedef struct XWinRTStringObject* XWinRTStringHandle;

typedef struct XblInitArgs {
    XTaskQueueHandle queue;
    const char* scid;
} XblInitArgs;

typedef struct XblUserProfile {
    uint64_t xboxUserId;
    char appDisplayName[128];
    char gamertag[64];
    uint32_t gamerscore;
} XblUserProfile;

typedef struct XblAchievement {
    char id[64];
    char name[128];
    uint32_t progressState;  // 0 = unknown, 1 = achieved, 2 = not started, 3 = in progress
    uint32_t percentComplete;
} XblAchievement;

BLACKWALL_XGR_API XGameResult XblInitialize(const XblInitArgs* args);
BLACKWALL_XGR_API void XblCleanup(void);
BLACKWALL_XGR_API XGameResult XblContextCreateHandle(XUserHandle user, XblContextHandle* context);
BLACKWALL_XGR_API void XblContextCloseHandle(XblContextHandle xboxLiveContextHandle);
BLACKWALL_XGR_API XGameResult XblContextDuplicateHandle(
    XblContextHandle xboxLiveContextHandle,
    XblContextHandle* duplicatedHandle);

BLACKWALL_XGR_API XGameResult XblProfileGetUserProfileAsync(
    XblContextHandle xboxLiveContext,
    uint64_t xboxUserId,
    XAsyncBlock* async);
BLACKWALL_XGR_API XGameResult XblProfileGetUserProfileResult(
    XAsyncBlock* async,
    XblUserProfile* profile);

BLACKWALL_XGR_API XGameResult XblAchievementsUpdateAchievementAsync(
    XblContextHandle xboxLiveContext,
    uint64_t xboxUserId,
    const char* achievementId,
    uint32_t percentComplete,
    XAsyncBlock* async);
BLACKWALL_XGR_API XGameResult XblAchievementsGetAchievementsForTitleIdAsync(
    XblContextHandle xboxLiveContext,
    uint64_t xboxUserId,
    uint32_t titleId,
    uint32_t type,
    bool unlockedOnly,
    uint32_t orderBy,
    uint32_t skipItems,
    uint32_t maxItems,
    XAsyncBlock* async);
BLACKWALL_XGR_API XGameResult XblAchievementsGetAchievementsForTitleIdResult(
    XAsyncBlock* async,
    XblAchievementsResultHandle* result);
BLACKWALL_XGR_API XGameResult XblAchievementsResultGetAchievements(
    XblAchievementsResultHandle resultHandle,
    const XblAchievement** achievements,
    size_t* achievementsCount);
BLACKWALL_XGR_API void XblAchievementsResultCloseHandle(
    XblAchievementsResultHandle resultHandle);

BLACKWALL_XGR_API XGameResult XblMultiplayerCreateSessionHandle(
    uint64_t xuid,
    const char* scid,
    const char* sessionTemplateName,
    const char* sessionName,
    XblMultiplayerSessionHandle* handle);
BLACKWALL_XGR_API XGameResult XblMultiplayerSessionJoin(
    XblMultiplayerSessionHandle handle,
    const char* memberCustomConstantsJson,
    bool initializeRequested,
    bool joinWithActiveStatus);
BLACKWALL_XGR_API void XblMultiplayerSessionCloseHandle(
    XblMultiplayerSessionHandle handle);

// Presence (offline). `presenceState` is one of XblPresenceState below and
// `presenceText` is the status a title set, or empty.
enum XblPresenceState : uint32_t {
    XblPresenceState_Unknown = 0,
    XblPresenceState_Online = 1,
    XblPresenceState_Away = 2,
    XblPresenceState_Offline = 3,
};

typedef struct XblPresenceRecord {
    uint64_t xboxUserId;
    uint32_t presenceState;  // XblPresenceState
    char presenceText[128];
} XblPresenceRecord;

BLACKWALL_XGR_API XGameResult XblPresenceSetPresenceAsync(
    XblContextHandle xboxLiveContext,
    bool isUserActive,
    const char* customStatus,
    XAsyncBlock* async);
BLACKWALL_XGR_API XGameResult XblPresenceGetPresenceAsync(
    XblContextHandle xboxLiveContext,
    uint64_t xboxUserId,
    XAsyncBlock* async);
BLACKWALL_XGR_API XGameResult XblPresenceGetPresenceResult(
    XAsyncBlock* async,
    XblPresenceRecord* record);

// Gamertag on its own, because titles query it without the profile record.
BLACKWALL_XGR_API XGameResult XblProfileGetGamertagAsync(
    XblContextHandle xboxLiveContext,
    uint64_t xboxUserId,
    XAsyncBlock* async);
BLACKWALL_XGR_API XGameResult XblProfileGetGamertagResult(
    XAsyncBlock* async,
    size_t bufferSize,
    char* buffer,
    size_t* bufferUsed);

// A single achievement fetch, and the reference-counted result handle.
BLACKWALL_XGR_API XGameResult XblAchievementsGetAchievementAsync(
    XblContextHandle xboxLiveContext,
    uint64_t xboxUserId,
    const char* achievementId,
    XAsyncBlock* async);
BLACKWALL_XGR_API XGameResult XblAchievementsGetAchievementResult(
    XAsyncBlock* async,
    XblAchievement* achievement);
BLACKWALL_XGR_API XGameResult XblAchievementsResultDuplicateHandle(
    XblAchievementsResultHandle resultHandle,
    XblAchievementsResultHandle* duplicatedHandle);

// User statistics (offline). Values are deterministic per statistic name and
// are never sent anywhere.
typedef struct XblStatistic {
    char name[64];
    char value[64];
} XblStatistic;

BLACKWALL_XGR_API XGameResult XblUserStatisticsTrackStatisticsAsync(
    XblContextHandle xboxLiveContext,
    uint64_t xboxUserId,
    const char* const* statisticNames,
    size_t statisticCount);
BLACKWALL_XGR_API XGameResult XblUserStatisticsGetSingleUserStatisticAsync(
    XblContextHandle xboxLiveContext,
    uint64_t xboxUserId,
    const char* statisticName,
    XAsyncBlock* async);
BLACKWALL_XGR_API XGameResult XblUserStatisticsGetSingleUserStatisticResult(
    XAsyncBlock* async,
    XblStatistic* statistic);

// Multiplayer session state (offline).
typedef struct XblMultiplayerSessionState {
    uint32_t visibility;
    uint32_t joinRestriction;
    uint32_t memberCount;
    bool closed;
    bool joined;
} XblMultiplayerSessionState;

BLACKWALL_XGR_API XGameResult XblMultiplayerSessionSetVisibility(
    XblMultiplayerSessionHandle handle,
    uint32_t visibility);
BLACKWALL_XGR_API XGameResult XblMultiplayerSessionSetJoinRestriction(
    XblMultiplayerSessionHandle handle,
    uint32_t joinRestriction);
BLACKWALL_XGR_API XGameResult XblMultiplayerSessionSetClosed(
    XblMultiplayerSessionHandle handle,
    bool closed);
BLACKWALL_XGR_API XGameResult XblMultiplayerSessionSetMemberCount(
    XblMultiplayerSessionHandle handle,
    uint32_t memberCount);
BLACKWALL_XGR_API XGameResult XblMultiplayerSessionLeave(
    XblMultiplayerSessionHandle handle);
BLACKWALL_XGR_API XGameResult XblMultiplayerSessionGetState(
    XblMultiplayerSessionHandle handle,
    XblMultiplayerSessionState* state);
BLACKWALL_XGR_API XGameResult XblGetScid(size_t bufferSize, char* buffer, size_t* bufferUsed);
BLACKWALL_XGR_API XGameResult XblIsInitialized(bool* isInitialized);

// ---------------------------------------------------------------------------
// Offline WinRT: HSTRING, IInspectable, IActivationFactory and the
// activation-factory registry
//
// The subset below is the ABI a title touches during boot: a class id turned
// into an IActivationFactory, that factory turned into an instance, and the
// IInspectable methods every WinRT object answers. Everything is offline and
// deterministic; nothing reaches the Windows Runtime or the network.
// ---------------------------------------------------------------------------

// An HSTRING is the shim's own string object. `XWinRTStringHandle` and
// `XWinRTHString` are the same handle, named for the ABI they stand in for.
typedef XWinRTStringHandle XWinRTHString;

// 16-byte GUID layout, as REFIID points at it.
typedef struct XWinRTGuid {
    uint32_t data1;
    uint16_t data2;
    uint16_t data3;
    uint8_t data4[8];
} XWinRTGuid;

// IInspectable and IActivationFactory: the two interfaces an offline factory
// and its instances answer. A title passes one of these by address.
constexpr XWinRTGuid XWinRTIid_IInspectable = {0xAF86E2E0u, 0xB12Du, 0x4C6Au,
                                               {0x9C, 0x5A, 0xD7, 0xAA, 0x65, 0x10, 0x1E, 0x90}};
constexpr XWinRTGuid XWinRTIid_IActivationFactory = {0x00000035u, 0x0000u, 0x0000u,
                                                     {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};

// WinRT trust level reported by every offline instance.
constexpr uint32_t XWinRTTrustLevel_Base = 2u;

struct XWinRTIInspectable;
struct XWinRTIActivationFactory;

typedef struct XWinRTIInspectableVtbl {
    XGameResult(BLACKWALL_GDK_CALLBACK* QueryInterface)(
        XWinRTIInspectable* self, const XWinRTGuid* iid, void** outObject);
    uint32_t(BLACKWALL_GDK_CALLBACK* AddRef)(XWinRTIInspectable* self);
    uint32_t(BLACKWALL_GDK_CALLBACK* Release)(XWinRTIInspectable* self);
    XGameResult(BLACKWALL_GDK_CALLBACK* GetIids)(
        XWinRTIInspectable* self, uint32_t* iidCount, XWinRTGuid** iids);
    XGameResult(BLACKWALL_GDK_CALLBACK* GetRuntimeClassName)(
        XWinRTIInspectable* self, XWinRTHString* className);
    XGameResult(BLACKWALL_GDK_CALLBACK* GetTrustLevel)(
        XWinRTIInspectable* self, uint32_t* trustLevel);
} XWinRTIInspectableVtbl;

typedef struct XWinRTIActivationFactoryVtbl {
    XWinRTIInspectableVtbl IInspectable;
    XGameResult(BLACKWALL_GDK_CALLBACK* ActivateInstance)(
        XWinRTIActivationFactory* self, XWinRTIInspectable** instance);
} XWinRTIActivationFactoryVtbl;

struct XWinRTIInspectable {
    const XWinRTIInspectableVtbl* lpVtbl;
};

struct XWinRTIActivationFactory {
    const XWinRTIActivationFactoryVtbl* lpVtbl;
};

// What an offline instance stands for. A title that asks for a class the shim
// models gets one of these, so a probe that reads a device count or a class
// kind sees a consistent offline answer instead of failing.
enum XWinRTOfflineClassKind : uint32_t {
    XWinRTOfflineClassKind_Unknown = 0,
    XWinRTOfflineClassKind_InputDevice = 1,  // Windows.Gaming.Input.*
    XWinRTOfflineClassKind_Package = 2,      // Windows.ApplicationModel.*
    XWinRTOfflineClassKind_Storage = 3,      // Windows.Storage.*
    XWinRTOfflineClassKind_System = 4,       // Windows.System.*
    XWinRTOfflineClassKind_Display = 5,      // Windows.Graphics.Display.*
    XWinRTOfflineClassKind_Ui = 6,           // Windows.UI.*
    XWinRTOfflineClassKind_Networking = 7,   // Windows.Networking.*
    XWinRTOfflineClassKind_Foundation = 8,   // Windows.Foundation.*
};

typedef struct XWinRTOfflineClassInfo {
    char activatableClassId[128];
    uint32_t kind;       // XWinRTOfflineClassKind
    uint32_t itemCount;  // devices attached, entries in a container, ...
    uint32_t isOffline;  // always 1: the offline shim answers this class
} XWinRTOfflineClassInfo;

// The typed projection every offline instance answers in addition to
// IInspectable. A class the shim models is not an empty shell: the instance
// can be projected onto an interface shaped like the class, read back through
// this vtable, and it reports the same offline snapshot
// XWinRTGetOfflineClassInfo returns for the object.
//
// Two interface ids answer here. `XWinRTIid_ITypedOfflineObject` is the shared
// projection every built-in class implements; XWinRTTypedInterfaceIid derives
// a class-specific id from the class id, so a title that asks for "the
// projection of Windows.Gaming.Input.Gamepad" gets an answer distinguishable
// from the projection of any other class. Both ids are the shim's own: they are
// derived here, not read from the Windows Runtime.
constexpr XWinRTGuid XWinRTIid_ITypedOfflineObject = {
    0x6B8F31A5u, 0x2C47u, 0x4E19u, {0x9D, 0x62, 0x1A, 0xF4, 0x08, 0xC3, 0x5B, 0x77}};

struct XWinRTTypedInterface;
typedef struct XWinRTTypedInterfaceVtbl {
    XWinRTIInspectableVtbl IInspectable;
    // The XWinRTOfflineClassKind the instance was activated as.
    XGameResult(BLACKWALL_GDK_CALLBACK* GetClassKind)(
        XWinRTTypedInterface* self, uint32_t* classKind);
    // Devices attached, records in a container, ...: the class's offline answer.
    XGameResult(BLACKWALL_GDK_CALLBACK* GetItemCount)(
        XWinRTTypedInterface* self, uint32_t* itemCount);
    // Always true for an object this shim handed out: nothing here is live.
    XGameResult(BLACKWALL_GDK_CALLBACK* GetIsOffline)(
        XWinRTTypedInterface* self, bool* isOffline);
} XWinRTTypedInterfaceVtbl;

struct XWinRTTypedInterface {
    const XWinRTTypedInterfaceVtbl* lpVtbl;
};

// The class-specific projection id of `activatableClassId`. The derivation is
// fixed (FNV-1a over the class id, laid out into the GUID fields with the RFC
// 4122 version/variant bits set), so the same class id always names the same
// interface, on every run and in every process.
BLACKWALL_XGR_API XGameResult XWinRTTypedInterfaceIid(
    const char* activatableClassId,
    XWinRTGuid* iid);

// Builds the instance a factory hands out. `info` describes it; a routine that
// leaves `info` alone gets the registration's kind and item count and the class
// id as the runtime class name.
typedef XGameResult(BLACKWALL_GDK_CALLBACK* XWinRTActivateInstanceRoutine)(
    const char* activatableClassId,
    void* context,
    XWinRTIInspectable** instance,
    XWinRTOfflineClassInfo* info);

// Registers an activation factory for a class id. A null `activate` makes
// ActivateInstance answer E_NOTIMPL while the factory itself still resolves.
// Registering a class id twice replaces the earlier entry. The registry is
// process-wide and independent of XWinRTInitialize.
typedef struct XWinRTActivationFactoryRegistration {
    const char* activatableClassId;
    XWinRTActivateInstanceRoutine activate;
    void* context;
    uint32_t kind;     // XWinRTOfflineClassKind
    uint32_t itemCount;
} XWinRTActivationFactoryRegistration;

BLACKWALL_XGR_API XGameResult XWinRTRegisterActivationFactory(
    const XWinRTActivationFactoryRegistration* registration);
BLACKWALL_XGR_API XGameResult XWinRTUnregisterActivationFactory(
    const char* activatableClassId);
BLACKWALL_XGR_API uint32_t XWinRTGetActivationFactoryCount(void);
BLACKWALL_XGR_API XGameResult XWinRTGetActivationFactoryClassId(
    uint32_t index,
    size_t bufferSize,
    char* buffer,
    size_t* bufferUsed);
BLACKWALL_XGR_API XGameResult XWinRTGetOfflineClassInfo(
    const XWinRTIInspectable* instance,
    XWinRTOfflineClassInfo* info);

BLACKWALL_XGR_API XGameResult XWinRTInitialize(uint32_t initType);
BLACKWALL_XGR_API void XWinRTUninitialize(void);
BLACKWALL_XGR_API XGameResult XWinRTCreateString(
    const char* sourceString,
    uint32_t length,
    XWinRTStringHandle* outString);
BLACKWALL_XGR_API void XWinRTDeleteString(XWinRTStringHandle str);
BLACKWALL_XGR_API const char* XWinRTGetStringRawBuffer(
    XWinRTStringHandle str,
    uint32_t* outLength);
BLACKWALL_XGR_API XGameResult XWinRTCreateStringReference(
    const char* sourceString,
    uint32_t length,
    XWinRTStringHandle* outString);
BLACKWALL_XGR_API XGameResult XWinRTDuplicateString(
    XWinRTStringHandle str,
    XWinRTStringHandle* outString);
BLACKWALL_XGR_API XGameResult XWinRTCompareStringOrdinal(
    XWinRTStringHandle left,
    XWinRTStringHandle right,
    bool ignoreCase,
    int32_t* result);
BLACKWALL_XGR_API bool XWinRTStringHasEmbeddedNull(XWinRTStringHandle str);
BLACKWALL_XGR_API XGameResult XWinRTRoGetActivationFactory(
    XWinRTHString activatableClassId,
    const XWinRTGuid* iid,
    void** outFactory);
BLACKWALL_XGR_API XGameResult XWinRTGetActivationFactory(
    const char* activatableClassId,
    const void* iid,
    void** outFactory);
BLACKWALL_XGR_API void UninitializeApiImpl();
// The export QueryApiImpl is the MASM entry shim (xgr_qapi_entry.asm): the
// title's start-up reuses rdx/r8 across this call, so the C++ body
// (QueryApiImplBody, xgameruntime_shim.cpp) sits behind a wrapper that
// preserves them. Do not move the export onto the C++ body.
BLACKWALL_XGR_API XGameResult QueryApiImpl(const void* api_id, const void* riid, void** out_impl);

}  // extern "C"

// ---------------------------------------------------------------------------
// Guest-call exception boundary and the non-throwing device-call trace line
// ---------------------------------------------------------------------------
//
// A callback declared BLACKWALL_GDK_CALLBACK is reached from guest code through
// a vtable slot or an export, so a host C++ exception raised inside it must not
// unwind across the guest-call boundary: the title expects an HRESULT answer,
// not a run ended at the throw site. RunGuestCallBoundary below runs one
// callback body, contains std::exception and every other host throw, counts it,
// logs one named line and answers E_FAIL.
//
// LogDeviceCallTraceNoThrow formats one trace line into a fixed stack buffer
// with snprintf and writes it with fputs. It never touches a C++ stream, never
// allocates and never throws, so a trace statement cannot end a run on a
// failing stream or an exhausted heap; it answers whether the whole line was
// written. The shim's device-call trace statements use it instead of building
// a std::cerr chain whose hex/dec manipulators are shared state.

namespace blackwall::gdk {

// The largest device-call trace line the fixed buffer holds, including the
// trailing null. A longer line is truncated, still null-terminated, and the
// helper answers false.
inline constexpr size_t kDeviceCallTraceLineMax = 512;

// E_FAIL (0x80004005) as the intptr_t an HRESULT-returning callback hands back.
inline constexpr intptr_t kGuestCallFailureHresult =
    static_cast<intptr_t>(static_cast<int32_t>(0x80004005u));

// Formats one line with snprintf into a fixed stack buffer and writes it with
// fputs. Never a C++ stream, never an allocation, never a throw. A null stream
// or format answers false and writes nothing. True only when the line fit the
// buffer and fputs reported success.
template <typename... Args>
inline bool LogDeviceCallTraceNoThrow(FILE* stream, const char* format, Args... args) noexcept {
    if (stream == nullptr || format == nullptr) return false;
    char line[kDeviceCallTraceLineMax];
    const int written = std::snprintf(line, sizeof(line), format, args...);
    if (written < 0) return false;
    if (std::fputs(line, stream) < 0) return false;
    return static_cast<size_t>(written) < sizeof(line);
}

// Copies `text` into `out` as one physical line: control characters become
// spaces and the text is bounded to capacity - 1 characters with a trailing
// null.
inline void CopySingleLineText(char* out, size_t capacity, const char* text) noexcept {
    if (out == nullptr || capacity == 0) return;
    size_t at = 0;
    if (text != nullptr) {
        for (; text[at] != '\0' && at + 1 < capacity; ++at) {
            const unsigned char c = static_cast<unsigned char>(text[at]);
            out[at] = c < 0x20u || c == 0x7Fu ? ' ' : static_cast<char>(c);
        }
    }
    out[at] = '\0';
}

// Runs one guest-call callback body inside the catch-all boundary. A
// std::exception or any other throw is contained here: the counter increments
// once, one named line goes to `stream` (stderr by default) and the answer is
// E_FAIL. A body that returns normally answers what it returned and writes
// nothing. Nothing the body threw escapes this function.
//
// Issue #936: `call_site`, when given, is the counter of this one helper call
// site and moves once beside the process-wide `contained` counter. It exists
// so every guest-facing proxy slot can carry its own contained-exception count
// without changing the total, and it is touched only on a contained throw, so
// a non-throwing call stays allocation free.
template <typename Body>
inline intptr_t RunGuestCallBoundary(const char* call_name, std::atomic<uint64_t>& contained,
                                     Body&& body, FILE* stream = stderr,
                                     std::atomic<uint64_t>* call_site = nullptr) noexcept {
    const char* name = call_name != nullptr ? call_name : "unknown call";
    try {
        return static_cast<intptr_t>(body());
    } catch (const std::exception& exception) {
        contained.fetch_add(1, std::memory_order_relaxed);
        if (call_site != nullptr) call_site->fetch_add(1, std::memory_order_relaxed);
        char detail[160];
        CopySingleLineText(detail, sizeof(detail), exception.what());
        LogDeviceCallTraceNoThrow(stream,
                                  "[Blackwall][d3d12_xs] host exception contained at %s: %s\n",
                                  name, detail[0] != '\0' ? detail : "std::exception");
        return kGuestCallFailureHresult;
    } catch (...) {
        contained.fetch_add(1, std::memory_order_relaxed);
        if (call_site != nullptr) call_site->fetch_add(1, std::memory_order_relaxed);
        LogDeviceCallTraceNoThrow(stream,
                                  "[Blackwall][d3d12_xs] host exception contained at %s: "
                                  "unknown host exception\n",
                                  name);
        return kGuestCallFailureHresult;
    }
}

// Formats the contained-host-exception field the shim [STATS] line carries
// ("hostexc=<count> "), so the stats line and the device-free test read the
// same text.
inline void FormatContainedHostExceptionStatsField(char* out, size_t capacity,
                                                   uint64_t contained) noexcept {
    if (out == nullptr || capacity == 0) return;
    const int written = std::snprintf(out, capacity, "hostexc=%llu ",
                                      static_cast<unsigned long long>(contained));
    if (written < 0) out[0] = '\0';
}

// Issue #936: one helper call site's contained-exception count, named for the
// [STATS] line ("<name>=<count> ").
struct ContainedHostExceptionSite {
    const char* name;
    uint64_t count;
};

// Formats every named call site field into `out`, in order, each as
// "<name>=<count> ". The text is truncated at the last whole field that fits
// and always null terminated; a null out, a zero capacity or a null entry name
// writes nothing for that entry.
inline void FormatContainedHostExceptionSiteFields(char* out, size_t capacity,
                                                   const ContainedHostExceptionSite* sites,
                                                   size_t site_count) noexcept {
    if (out == nullptr || capacity == 0) return;
    out[0] = '\0';
    if (sites == nullptr) return;
    size_t at = 0;
    for (size_t i = 0; i < site_count; ++i) {
        if (sites[i].name == nullptr) continue;
        const int written = std::snprintf(
            out + at, capacity - at, "%s=%llu ", sites[i].name,
            static_cast<unsigned long long>(sites[i].count));
        if (written < 0 || static_cast<size_t>(written) >= capacity - at) {
            out[at] = '\0';
            return;
        }
        at += static_cast<size_t>(written);
    }
}

}  // namespace blackwall::gdk
