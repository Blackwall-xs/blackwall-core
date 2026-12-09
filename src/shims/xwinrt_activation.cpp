// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Offline WinRT activation factories.
//
// A title that probes the Windows Runtime during boot asks a class id for an
// IActivationFactory, asks that factory for an instance, and then reads the
// instance's runtime class name and trust level. None of that needs the Windows
// Runtime or a live service: the classes the shim models below answer from a
// table, and every class it does not model answers CLASS_E_CLASSNOTAVAILABLE,
// which is exactly what the shim answered before for all of them.
//
// Everything here is deterministic: the same class id always yields the same
// instance description, the registry is process-wide, and nothing enumerates
// the host's devices.
#include "xwinrt_activation.h"

#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <map>
#include <mutex>
#include <new>
#include <string>

namespace blackwall::xwinrt {
namespace {

constexpr XWinRTGuid kIidUnknown = {0x00000000u, 0x0000u, 0x0000u,
                                    {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};

bool GuidEquals(const XWinRTGuid& left, const XWinRTGuid& right) {
    return std::memcmp(&left, &right, sizeof(left)) == 0;
}

// 64-bit FNV-1a over a class id, then a final avalanche. The salt makes two
// words of the derived GUID independent of each other, which is what keeps
// "two class ids that share a prefix" from sharing a projection id.
uint64_t DeriveWord(const std::string& class_id, uint8_t salt) {
    uint64_t hash = 0xCBF29CE484222325ull;
    for (const char raw : class_id) {
        hash ^= static_cast<uint8_t>(raw);
        hash *= 0x100000001B3ull;
    }
    hash ^= salt;
    hash *= 0x100000001B3ull;
    hash ^= hash >> 33;
    hash *= 0xFF51AFD7ED558CCDull;
    hash ^= hash >> 33;
    return hash;
}

struct FactoryEntry {
    std::string class_id;
    XWinRTActivateInstanceRoutine activate = nullptr;
    void* context = nullptr;
    uint32_t kind = XWinRTOfflineClassKind_Unknown;
    uint32_t item_count = 0;
    // Built-in classes hand out the shim's own instance; a title-registered
    // class with no activation routine resolves but does not activate.
    bool hands_out_default_instance = false;
};

// The registry is small and read on the boot path, so a map (ordered, which
// makes enumeration by index stable across runs) behind one mutex is enough.
std::mutex g_registry_mutex;
std::map<std::string, FactoryEntry> g_registry;
bool g_builtins_seeded = false;

// The object a lookup hands out. One per lookup, released by the title, the way
// a factory obtained from RoGetActivationFactory is.
struct FactoryObject {
    XWinRTIActivationFactory iface{};
    std::atomic<uint32_t> ref_count{1};
    FactoryEntry entry;
};

// The object ActivateInstance hands out.
struct InstanceObject {
    XWinRTIInspectable iface{};
    std::atomic<uint32_t> ref_count{1};
    XWinRTOfflineClassInfo info{};
    // The class-specific projection id of this instance, derived once when the
    // object is built so QueryInterface compares against a stable value.
    XWinRTGuid typed_iid{};
};

static_assert(offsetof(FactoryObject, iface) == 0, "the factory interface comes first");
static_assert(offsetof(InstanceObject, iface) == 0, "the instance interface comes first");

// The classes a Gen9 title probes while it boots. Item counts describe the
// offline answer, not the host: no gamepad is attached, the package and the
// user exist as one record each.
struct BuiltinClass {
    const char* class_id;
    XWinRTOfflineClassKind kind;
    uint32_t item_count;
};

constexpr BuiltinClass kBuiltinClasses[] = {
    {"Windows.Gaming.Input.ArcadeStick", XWinRTOfflineClassKind_InputDevice, 0},
    {"Windows.Gaming.Input.FlightStick", XWinRTOfflineClassKind_InputDevice, 0},
    {"Windows.Gaming.Input.Gamepad", XWinRTOfflineClassKind_InputDevice, 0},
    {"Windows.Gaming.Input.RacingWheel", XWinRTOfflineClassKind_InputDevice, 0},
    {"Windows.ApplicationModel.Core.CoreApplication", XWinRTOfflineClassKind_Package, 1},
    {"Windows.ApplicationModel.Package", XWinRTOfflineClassKind_Package, 1},
    {"Windows.ApplicationModel.PackageId", XWinRTOfflineClassKind_Package, 1},
    {"Windows.Storage.ApplicationData", XWinRTOfflineClassKind_Storage, 1},
    {"Windows.Storage.StorageFile", XWinRTOfflineClassKind_Storage, 0},
    {"Windows.Storage.StorageFolder", XWinRTOfflineClassKind_Storage, 0},
    {"Windows.Storage.StorageLibrary", XWinRTOfflineClassKind_Storage, 0},
    {"Windows.System.Launcher", XWinRTOfflineClassKind_System, 1},
    {"Windows.System.User", XWinRTOfflineClassKind_System, 1},
    {"Windows.Graphics.Display.DisplayInformation", XWinRTOfflineClassKind_Display, 1},
    {"Windows.UI.Core.CoreWindow", XWinRTOfflineClassKind_Ui, 1},
    {"Windows.UI.ViewManagement.ApplicationView", XWinRTOfflineClassKind_Ui, 1},
    {"Windows.Networking.Connectivity.NetworkInformation", XWinRTOfflineClassKind_Networking, 1},
    {"Windows.Foundation.Uri", XWinRTOfflineClassKind_Foundation, 0},
    {"Windows.Foundation.Collections.PropertySet", XWinRTOfflineClassKind_Foundation, 0},
    {"Windows.Foundation.Collections.StringMap", XWinRTOfflineClassKind_Foundation, 0},
};

void EnsureBuiltinsLocked() {
    if (g_builtins_seeded) {
        return;
    }
    g_builtins_seeded = true;
    for (const BuiltinClass& builtin : kBuiltinClasses) {
        FactoryEntry entry;
        entry.class_id = builtin.class_id;
        entry.kind = builtin.kind;
        entry.item_count = builtin.item_count;
        entry.hands_out_default_instance = true;
        g_registry[entry.class_id] = entry;
    }
}

XGameResult CopyClassId(const std::string& class_id, XWinRTOfflineClassInfo* info) {
    if (class_id.size() >= sizeof(info->activatableClassId)) {
        return XGR_E_INVALIDARG;
    }
    std::memset(info, 0, sizeof(*info));
    std::snprintf(info->activatableClassId, sizeof(info->activatableClassId), "%s", class_id.c_str());
    return XGR_S_OK;
}

// Declared here so the activation path can stamp an instance with its vtable
// before the tables themselves are defined at the end of the file.
extern const XWinRTIActivationFactoryVtbl kFactoryVtbl;
extern const XWinRTTypedInterfaceVtbl kInstanceVtbl;

// -- IInspectable, shared by factories and instances ------------------------

XGameResult QueryInterfaceCommon(const XWinRTGuid* iid,
                                 void** out_object,
                                 void* object,
                                 std::atomic<uint32_t>* ref_count,
                                 const XWinRTGuid* const* supported,
                                 size_t supported_count) {
    if (!out_object) {
        return XGR_E_POINTER;
    }
    *out_object = nullptr;
    if (!iid) {
        return XGR_E_POINTER;
    }
    for (size_t i = 0; i < supported_count; ++i) {
        if (supported[i] && GuidEquals(*iid, *supported[i])) {
            ref_count->fetch_add(1, std::memory_order_relaxed);
            *out_object = object;
            return XGR_S_OK;
        }
    }
    return XGR_E_NOINTERFACE;
}

XGameResult GetIidsCommon(uint32_t* iid_count, XWinRTGuid** iids) {
    if (!iid_count || !iids) {
        return XGR_E_POINTER;
    }
    // An offline object advertises no interface set of its own: a title that
    // walks GetIids gets an empty, owned by nobody answer instead of a list it
    // would have to free with CoTaskMemFree.
    *iid_count = 0;
    *iids = nullptr;
    return XGR_S_OK;
}

XGameResult GetRuntimeClassNameCommon(const std::string& class_id, XWinRTHString* class_name) {
    if (!class_name) {
        return XGR_E_POINTER;
    }
    *class_name = nullptr;
    return CreateString(class_id, class_name);
}

XGameResult GetTrustLevelCommon(uint32_t* trust_level) {
    if (!trust_level) {
        return XGR_E_POINTER;
    }
    *trust_level = XWinRTTrustLevel_Base;
    return XGR_S_OK;
}

// -- factory object ---------------------------------------------------------

FactoryObject* FactoryOf(XWinRTIInspectable* self) {
    return reinterpret_cast<FactoryObject*>(self);
}

const XWinRTGuid* const kFactoryInterfaces[] = {&XWinRTIid_IActivationFactory,
                                               &XWinRTIid_IInspectable, &kIidUnknown};

XGameResult BLACKWALL_GDK_CALLBACK FactoryQueryInterface(XWinRTIInspectable* self,
                                                        const XWinRTGuid* iid,
                                                        void** out_object) {
    if (!self) {
        return XGR_E_POINTER;
    }
    FactoryObject* factory = FactoryOf(self);
    return QueryInterfaceCommon(iid, out_object, self, &factory->ref_count, kFactoryInterfaces,
                                std::size(kFactoryInterfaces));
}

uint32_t BLACKWALL_GDK_CALLBACK FactoryAddRef(XWinRTIInspectable* self) {
    if (!self) {
        return 0;
    }
    return FactoryOf(self)->ref_count.fetch_add(1, std::memory_order_relaxed) + 1;
}

uint32_t BLACKWALL_GDK_CALLBACK FactoryRelease(XWinRTIInspectable* self) {
    if (!self) {
        return 0;
    }
    FactoryObject* factory = FactoryOf(self);
    const uint32_t remaining = factory->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (remaining == 0) {
        delete factory;
    }
    return remaining;
}

XGameResult BLACKWALL_GDK_CALLBACK FactoryGetIids(XWinRTIInspectable* self,
                                                  uint32_t* iid_count,
                                                  XWinRTGuid** iids) {
    if (!self) {
        return XGR_E_POINTER;
    }
    return GetIidsCommon(iid_count, iids);
}

XGameResult BLACKWALL_GDK_CALLBACK FactoryGetRuntimeClassName(XWinRTIInspectable* self,
                                                             XWinRTHString* class_name) {
    if (!self) {
        return XGR_E_POINTER;
    }
    return GetRuntimeClassNameCommon(FactoryOf(self)->entry.class_id, class_name);
}

XGameResult BLACKWALL_GDK_CALLBACK FactoryGetTrustLevel(XWinRTIInspectable* self,
                                                        uint32_t* trust_level) {
    if (!self) {
        return XGR_E_POINTER;
    }
    return GetTrustLevelCommon(trust_level);
}

InstanceObject* NewInstance(const XWinRTOfflineClassInfo& info) {
    auto* object = new (std::nothrow) InstanceObject();
    if (!object) {
        return nullptr;
    }
    object->iface.lpVtbl = &kInstanceVtbl.IInspectable;
    object->info = info;
    // A class id too long for the info record cannot have been activated, so a
    // failed derivation leaves the shared projection as the only typed answer.
    const std::string class_id(info.activatableClassId);
    if (TypedInterfaceIid(class_id, &object->typed_iid) != XGR_S_OK) {
        object->typed_iid = XWinRTIid_ITypedOfflineObject;
    }
    return object;
}

XGameResult BLACKWALL_GDK_CALLBACK FactoryActivateInstance(XWinRTIActivationFactory* self,
                                                           XWinRTIInspectable** instance) {
    if (!self || !instance) {
        return XGR_E_POINTER;
    }
    *instance = nullptr;
    const FactoryEntry entry = reinterpret_cast<FactoryObject*>(self)->entry;
    if (!entry.activate && !entry.hands_out_default_instance) {
        // A class whose factory exists but whose instances the shim does not
        // model: the lookup succeeds and activation says so, which is what a
        // title's probe is asking.
        return XGR_E_NOTIMPL;
    }
    XWinRTOfflineClassInfo info{};
    if (CopyClassId(entry.class_id, &info) != XGR_S_OK) {
        return XGR_E_INVALIDARG;
    }
    info.kind = entry.kind;
    info.itemCount = entry.item_count;
    info.isOffline = 1;
    XWinRTIInspectable* activated = nullptr;
    if (entry.activate) {
        const XGameResult hr =
            entry.activate(entry.class_id.c_str(), entry.context, &activated, &info);
        if (hr != XGR_S_OK) {
            return hr;
        }
    }
    if (!activated) {
        InstanceObject* object = NewInstance(info);
        if (!object) {
            return XGR_E_OUTOFMEMORY;
        }
        activated = &object->iface;
    }
    *instance = activated;
    return XGR_S_OK;
}

// -- instance object --------------------------------------------------------

InstanceObject* InstanceOf(XWinRTIInspectable* self) {
    return reinterpret_cast<InstanceObject*>(self);
}

const XWinRTGuid* const kInstanceInterfaces[] = {&XWinRTIid_IInspectable, &kIidUnknown};

XGameResult BLACKWALL_GDK_CALLBACK InstanceQueryInterface(XWinRTIInspectable* self,
                                                          const XWinRTGuid* iid,
                                                          void** out_object) {
    if (!self) {
        return XGR_E_POINTER;
    }
    if (out_object) {
        *out_object = nullptr;
    }
    if (!iid) {
        return XGR_E_POINTER;
    }
    InstanceObject* object = InstanceOf(self);
    // The typed projections the instance answers on top of IInspectable: the
    // shared one every modelled class carries, and the one derived from this
    // instance's own class id. Both project the same object, so a title that
    // queries either one gets a pointer it can read the snapshot through.
    const XWinRTGuid* const typed[] = {&XWinRTIid_ITypedOfflineObject, &object->typed_iid};
    for (const XWinRTGuid* candidate : typed) {
        if (GuidEquals(*iid, *candidate)) {
            object->ref_count.fetch_add(1, std::memory_order_relaxed);
            *out_object = self;
            return XGR_S_OK;
        }
    }
    return QueryInterfaceCommon(iid, out_object, self, &object->ref_count, kInstanceInterfaces,
                                std::size(kInstanceInterfaces));
}

// -- typed projection (the class-shaped half of an offline instance) ---------

InstanceObject* TypedOf(XWinRTTypedInterface* self) {
    return reinterpret_cast<InstanceObject*>(self);
}

XGameResult BLACKWALL_GDK_CALLBACK TypedGetClassKind(XWinRTTypedInterface* self,
                                                     uint32_t* class_kind) {
    if (!self || !class_kind) {
        return XGR_E_POINTER;
    }
    *class_kind = TypedOf(self)->info.kind;
    return XGR_S_OK;
}

XGameResult BLACKWALL_GDK_CALLBACK TypedGetItemCount(XWinRTTypedInterface* self,
                                                     uint32_t* item_count) {
    if (!self || !item_count) {
        return XGR_E_POINTER;
    }
    *item_count = TypedOf(self)->info.itemCount;
    return XGR_S_OK;
}

XGameResult BLACKWALL_GDK_CALLBACK TypedGetIsOffline(XWinRTTypedInterface* self,
                                                     bool* is_offline) {
    if (!self || !is_offline) {
        return XGR_E_POINTER;
    }
    *is_offline = TypedOf(self)->info.isOffline != 0;
    return XGR_S_OK;
}

uint32_t BLACKWALL_GDK_CALLBACK InstanceAddRef(XWinRTIInspectable* self) {
    if (!self) {
        return 0;
    }
    return InstanceOf(self)->ref_count.fetch_add(1, std::memory_order_relaxed) + 1;
}

uint32_t BLACKWALL_GDK_CALLBACK InstanceRelease(XWinRTIInspectable* self) {
    if (!self) {
        return 0;
    }
    InstanceObject* object = InstanceOf(self);
    const uint32_t remaining = object->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (remaining == 0) {
        delete object;
    }
    return remaining;
}

XGameResult BLACKWALL_GDK_CALLBACK InstanceGetIids(XWinRTIInspectable* self,
                                                   uint32_t* iid_count,
                                                   XWinRTGuid** iids) {
    if (!self) {
        return XGR_E_POINTER;
    }
    return GetIidsCommon(iid_count, iids);
}

XGameResult BLACKWALL_GDK_CALLBACK InstanceGetRuntimeClassName(XWinRTIInspectable* self,
                                                               XWinRTHString* class_name) {
    if (!self) {
        return XGR_E_POINTER;
    }
    return GetRuntimeClassNameCommon(InstanceOf(self)->info.activatableClassId, class_name);
}

XGameResult BLACKWALL_GDK_CALLBACK InstanceGetTrustLevel(XWinRTIInspectable* self,
                                                         uint32_t* trust_level) {
    if (!self) {
        return XGR_E_POINTER;
    }
    return GetTrustLevelCommon(trust_level);
}

const XWinRTIActivationFactoryVtbl kFactoryVtbl = {
    {FactoryQueryInterface, FactoryAddRef, FactoryRelease, FactoryGetIids,
     FactoryGetRuntimeClassName, FactoryGetTrustLevel},
    FactoryActivateInstance};

const XWinRTTypedInterfaceVtbl kInstanceVtbl = {{InstanceQueryInterface, InstanceAddRef,
                                                 InstanceRelease, InstanceGetIids,
                                                 InstanceGetRuntimeClassName, InstanceGetTrustLevel},
                                                TypedGetClassKind, TypedGetItemCount,
                                                TypedGetIsOffline};

}  // namespace

XGameResult TypedInterfaceIid(const std::string& class_id, XWinRTGuid* iid) {
    if (!iid) {
        return XGR_E_POINTER;
    }
    std::memset(iid, 0, sizeof(*iid));
    if (class_id.empty()) {
        return XGR_E_INVALIDARG;
    }
    const uint64_t high = DeriveWord(class_id, 0x01);
    const uint64_t low = DeriveWord(class_id, 0x02);
    iid->data1 = static_cast<uint32_t>(high >> 32);
    iid->data2 = static_cast<uint16_t>(high & 0xFFFFu);
    // Version 5 (name-based) and the RFC 4122 variant, so the derived id never
    // collides with a nil or host-assigned GUID by construction.
    iid->data3 = static_cast<uint16_t>(((high >> 16) & 0x0FFFu) | 0x5000u);
    iid->data4[0] = static_cast<uint8_t>(((high >> 48) & 0x3Fu) | 0x80u);
    for (size_t i = 1; i < sizeof(iid->data4); ++i) {
        iid->data4[i] = static_cast<uint8_t>((low >> (8 * (i - 1))) & 0xFFu);
    }
    return XGR_S_OK;
}

const std::string& TextOf(XWinRTStringHandle str) {
    static const std::string kEmpty;
    return str ? str->text : kEmpty;
}

XGameResult CreateString(const std::string& text, XWinRTStringHandle* out_string) {
    if (!out_string) {
        return XGR_E_POINTER;
    }
    *out_string = nullptr;
    auto* object = new (std::nothrow) XWinRTStringObject();
    if (!object) {
        return XGR_E_OUTOFMEMORY;
    }
    object->text = text;
    *out_string = object;
    return XGR_S_OK;
}

void DeleteString(XWinRTStringHandle str) {
    delete str;
}

XGameResult RegisterFactory(const XWinRTActivationFactoryRegistration& registration) {
    if (!registration.activatableClassId || registration.activatableClassId[0] == '\0') {
        return XGR_E_INVALIDARG;
    }
    FactoryEntry entry;
    entry.class_id = registration.activatableClassId;
    if (entry.class_id.size() >= sizeof(XWinRTOfflineClassInfo::activatableClassId)) {
        return XGR_E_INVALIDARG;
    }
    entry.activate = registration.activate;
    entry.context = registration.context;
    entry.kind = registration.kind;
    entry.item_count = registration.itemCount;
    std::lock_guard<std::mutex> lock(g_registry_mutex);
    EnsureBuiltinsLocked();
    g_registry[entry.class_id] = entry;
    return XGR_S_OK;
}

XGameResult UnregisterFactory(const std::string& class_id) {
    if (class_id.empty()) {
        return XGR_E_INVALIDARG;
    }
    std::lock_guard<std::mutex> lock(g_registry_mutex);
    EnsureBuiltinsLocked();
    const auto erased = g_registry.erase(class_id);
    return erased == 0 ? XGR_E_NOTFOUND : XGR_S_OK;
}

uint32_t FactoryCount() {
    std::lock_guard<std::mutex> lock(g_registry_mutex);
    EnsureBuiltinsLocked();
    return static_cast<uint32_t>(g_registry.size());
}

bool FactoryClassId(uint32_t index, std::string* class_id) {
    if (!class_id) {
        return false;
    }
    std::lock_guard<std::mutex> lock(g_registry_mutex);
    EnsureBuiltinsLocked();
    if (index >= g_registry.size()) {
        return false;
    }
    auto it = g_registry.begin();
    std::advance(it, static_cast<std::ptrdiff_t>(index));
    *class_id = it->first;
    return true;
}

XGameResult GetActivationFactory(const std::string& class_id,
                                 const XWinRTGuid* iid,
                                 void** out_factory) {
    if (!out_factory) {
        return XGR_E_POINTER;
    }
    *out_factory = nullptr;
    if (class_id.empty()) {
        return XGR_E_INVALIDARG;
    }
    if (!iid) {
        return XGR_E_POINTER;
    }
    const bool wants_factory = GuidEquals(*iid, XWinRTIid_IActivationFactory);
    const bool wants_inspectable =
        GuidEquals(*iid, XWinRTIid_IInspectable) || GuidEquals(*iid, kIidUnknown);
    if (!wants_factory && !wants_inspectable) {
        return XGR_E_NOINTERFACE;
    }
    FactoryEntry entry;
    {
        std::lock_guard<std::mutex> lock(g_registry_mutex);
        EnsureBuiltinsLocked();
        const auto it = g_registry.find(class_id);
        if (it == g_registry.end()) {
            return XGR_CLASS_E_CLASSNOTAVAILABLE;
        }
        entry = it->second;
    }
    auto* factory = new (std::nothrow) FactoryObject();
    if (!factory) {
        return XGR_E_OUTOFMEMORY;
    }
    factory->iface.lpVtbl = &kFactoryVtbl;
    factory->entry = std::move(entry);
    *out_factory = &factory->iface;
    return XGR_S_OK;
}

XGameResult GetOfflineClassInfo(const XWinRTIInspectable* instance,
                                XWinRTOfflineClassInfo* info) {
    if (!instance || !info) {
        return XGR_E_POINTER;
    }
    if (instance->lpVtbl == &kInstanceVtbl.IInspectable) {
        *info = reinterpret_cast<const InstanceObject*>(instance)->info;
        return XGR_S_OK;
    }
    if (instance->lpVtbl == &kFactoryVtbl.IInspectable) {
        const FactoryObject* factory = reinterpret_cast<const FactoryObject*>(instance);
        const XGameResult hr = CopyClassId(factory->entry.class_id, info);
        if (hr != XGR_S_OK) {
            return hr;
        }
        info->kind = factory->entry.kind;
        info->itemCount = factory->entry.item_count;
        info->isOffline = 1;
        return XGR_S_OK;
    }
    return XGR_E_INVALIDARG;
}

}  // namespace blackwall::xwinrt
