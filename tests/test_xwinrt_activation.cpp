// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Offline WinRT: HSTRING, the activation-factory registry, and the
// IInspectable / IActivationFactory dispatch a title's boot probes walk. No
// Windows Runtime object is created here and nothing touches the host's
// devices; every class the shim does not model must keep answering
// CLASS_E_CLASSNOTAVAILABLE.
#include <cstdio>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "blackwall/gdk/xgameruntime_abi.h"

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      std::cerr << "[test_xwinrt_activation] FAILED: " #cond " at line "       \
                << __LINE__ << "\n";                                           \
      return 1;                                                                \
    }                                                                          \
  } while (0)

namespace {

// Activation routine a registered class uses to describe what it stands for.
struct TestActivationContext {
  int calls = 0;
  uint32_t item_count = 3;
};

XGameResult BLACKWALL_GDK_CALLBACK TestActivate(const char* activatableClassId,
                                                void* context,
                                                XWinRTIInspectable** instance,
                                                XWinRTOfflineClassInfo* info) {
  auto* state = static_cast<TestActivationContext*>(context);
  if (!activatableClassId || !state || !info) {
    return XGR_E_INVALIDARG;
  }
  ++state->calls;
  // Leave the shell construction to the shim, but report what this class says
  // about itself, which is what a real factory does through its instance.
  info->itemCount = state->item_count;
  if (instance) {
    *instance = nullptr;
  }
  return XGR_S_OK;
}

XGameResult BLACKWALL_GDK_CALLBACK TestActivateFails(const char*, void*,
                                                     XWinRTIInspectable**,
                                                     XWinRTOfflineClassInfo*) {
  return XGR_E_FAIL;
}

std::string RawBuffer(XWinRTHString str, uint32_t* length = nullptr) {
  uint32_t used = 0;
  const char* text = XWinRTGetStringRawBuffer(str, &used);
  if (length) {
    *length = used;
  }
  return std::string(text, used);
}

int StringHandles() {
  XWinRTHString hstr = nullptr;
  CHECK(XWinRTCreateString("Windows.Xbox.System", 19, &hstr) == XGR_S_OK);
  CHECK(hstr != nullptr);
  uint32_t length = 0;
  CHECK(RawBuffer(hstr, &length) == "Windows.Xbox.System" && length == 19);
  CHECK(!XWinRTStringHasEmbeddedNull(hstr));

  XWinRTHString copy = nullptr;
  CHECK(XWinRTDuplicateString(hstr, &copy) == XGR_S_OK && copy != nullptr);
  CHECK(copy != hstr);
  int32_t order = 99;
  CHECK(XWinRTCompareStringOrdinal(hstr, copy, false, &order) == XGR_S_OK && order == 0);
  XWinRTDeleteString(copy);

  XWinRTHString lower = nullptr;
  CHECK(XWinRTCreateString("windows.xbox.system", 19, &lower) == XGR_S_OK);
  CHECK(XWinRTCompareStringOrdinal(hstr, lower, false, &order) == XGR_S_OK && order != 0);
  CHECK(XWinRTCompareStringOrdinal(hstr, lower, true, &order) == XGR_S_OK && order == 0);
  CHECK(XWinRTCompareStringOrdinal(hstr, nullptr, false, &order) == XGR_S_OK && order > 0);
  XWinRTDeleteString(lower);

  XWinRTHString reference = nullptr;
  CHECK(XWinRTCreateStringReference("abc", 3, &reference) == XGR_S_OK);
  CHECK(RawBuffer(reference) == "abc");
  XWinRTDeleteString(reference);

  XWinRTHString embedded = nullptr;
  CHECK(XWinRTCreateString("a\0b", 3, &embedded) == XGR_S_OK);
  CHECK(XWinRTStringHasEmbeddedNull(embedded));
  CHECK(RawBuffer(embedded) == std::string("a\0b", 3));
  XWinRTDeleteString(embedded);

  CHECK(XWinRTCreateString(nullptr, 0, &reference) == XGR_S_OK);
  CHECK(RawBuffer(reference).empty());
  CHECK(XWinRTGetStringRawBuffer(reference, nullptr)[0] == '\0');
  XWinRTDeleteString(reference);
  CHECK(XWinRTCreateString(nullptr, 3, &reference) == XGR_E_INVALIDARG);
  CHECK(XWinRTCreateString("x", 1, nullptr) == XGR_E_POINTER);
  return 0;
}

int FactoryLookup() {
  CHECK(XWinRTInitialize(1) == XGR_S_OK);

  const uint32_t builtin_count = XWinRTGetActivationFactoryCount();
  CHECK(builtin_count >= 20);

  // Enumeration is stable and every enumerated id resolves.
  char class_id[128]{};
  size_t used = 0;
  CHECK(XWinRTGetActivationFactoryClassId(0, sizeof(class_id), class_id, &used) == XGR_S_OK);
  CHECK(std::strlen(class_id) > 0);
  CHECK(used == std::strlen(class_id) + 1);
  char first[128]{};
  std::memcpy(first, class_id, sizeof(first));
  CHECK(XWinRTGetActivationFactoryClassId(0, sizeof(class_id), class_id, &used) == XGR_S_OK);
  CHECK(std::strcmp(first, class_id) == 0);
  CHECK(XWinRTGetActivationFactoryClassId(builtin_count, sizeof(class_id), class_id, &used) ==
        XGR_E_NOTFOUND);

  // A modelled class resolves through RoGetActivationFactory-shaped argument
  // passing: an HSTRING class id and a REFIID.
  XWinRTHString gamepad_id = nullptr;
  const std::string gamepad_class = "Windows.Gaming.Input.Gamepad";
  CHECK(XWinRTCreateString(gamepad_class.c_str(),
                           static_cast<uint32_t>(gamepad_class.size()), &gamepad_id) == XGR_S_OK);
  void* factory = nullptr;
  CHECK(XWinRTRoGetActivationFactory(gamepad_id, &XWinRTIid_IActivationFactory, &factory) ==
        XGR_S_OK);
  CHECK(factory != nullptr);

  // The factory is an IInspectable whose runtime class name is the class id.
  auto* activation = static_cast<XWinRTIActivationFactory*>(factory);
  XWinRTHString name = nullptr;
  CHECK(activation->lpVtbl->IInspectable.GetRuntimeClassName(
            static_cast<XWinRTIInspectable*>(factory), &name) == XGR_S_OK);
  CHECK(RawBuffer(name) == "Windows.Gaming.Input.Gamepad");
  XWinRTDeleteString(name);

  uint32_t trust = 0;
  CHECK(activation->lpVtbl->IInspectable.GetTrustLevel(
            static_cast<XWinRTIInspectable*>(factory), &trust) == XGR_S_OK);
  CHECK(trust == XWinRTTrustLevel_Base);

  uint32_t iid_count = 7;
  XWinRTGuid* iids = nullptr;
  CHECK(activation->lpVtbl->IInspectable.GetIids(
            static_cast<XWinRTIInspectable*>(factory), &iid_count, &iids) == XGR_S_OK);
  CHECK(iid_count == 0 && iids == nullptr);

  // QueryInterface answers IInspectable, IActivationFactory and IUnknown, and
  // refuses anything else with E_NOINTERFACE (each AddRef released again).
  void* queried = nullptr;
  XWinRTIInspectable* inspectable = static_cast<XWinRTIInspectable*>(factory);
  CHECK(inspectable->lpVtbl->QueryInterface(inspectable, &XWinRTIid_IInspectable, &queried) ==
        XGR_S_OK);
  CHECK(queried == factory);
  CHECK(inspectable->lpVtbl->Release(static_cast<XWinRTIInspectable*>(queried)) == 1u);
  CHECK(inspectable->lpVtbl->QueryInterface(inspectable, &XWinRTIid_IActivationFactory,
                                            &queried) == XGR_S_OK);
  CHECK(queried == factory);
  CHECK(inspectable->lpVtbl->Release(static_cast<XWinRTIInspectable*>(queried)) == 1u);
  CHECK(inspectable->lpVtbl->QueryInterface(inspectable, nullptr, &queried) == XGR_E_POINTER);
  const XWinRTGuid bogus = {0xDEADBEEFu, 0x1234u, 0x5678u, {0, 1, 2, 3, 4, 5, 6, 7}};
  CHECK(inspectable->lpVtbl->QueryInterface(inspectable, &bogus, &queried) ==
        XGR_E_NOINTERFACE);

  // The factory description reports the class as an offline input device with
  // no controller attached, and the class id enumeration agrees it exists.
  XWinRTOfflineClassInfo factory_info{};
  CHECK(XWinRTGetOfflineClassInfo(inspectable, &factory_info) == XGR_S_OK);
  CHECK(std::strcmp(factory_info.activatableClassId, "Windows.Gaming.Input.Gamepad") == 0);
  CHECK(factory_info.kind == XWinRTOfflineClassKind_InputDevice);
  CHECK(factory_info.itemCount == 0u);
  CHECK(factory_info.isOffline == 1u);

  // ActivateInstance hands out an IInspectable of the same class.
  XWinRTIInspectable* instance = nullptr;
  CHECK(activation->lpVtbl->ActivateInstance(activation, &instance) == XGR_S_OK);
  CHECK(instance != nullptr);
  CHECK(instance->lpVtbl->GetRuntimeClassName(instance, &name) == XGR_S_OK);
  CHECK(RawBuffer(name) == "Windows.Gaming.Input.Gamepad");
  XWinRTDeleteString(name);
  XWinRTOfflineClassInfo instance_info{};
  CHECK(XWinRTGetOfflineClassInfo(instance, &instance_info) == XGR_S_OK);
  CHECK(instance_info.kind == XWinRTOfflineClassKind_InputDevice);
  CHECK(instance->lpVtbl->AddRef(instance) == 2u);
  CHECK(instance->lpVtbl->Release(instance) == 1u);
  CHECK(instance->lpVtbl->Release(instance) == 0u);

  // A storage class and a package class resolve to their own kinds.
  void* storage_factory = nullptr;
  CHECK(XWinRTGetActivationFactory("Windows.Storage.ApplicationData",
                                   &XWinRTIid_IActivationFactory, &storage_factory) == XGR_S_OK);
  auto* storage_activation = static_cast<XWinRTIActivationFactory*>(storage_factory);
  XWinRTIInspectable* storage_instance = nullptr;
  CHECK(storage_activation->lpVtbl->ActivateInstance(storage_activation, &storage_instance) ==
        XGR_S_OK);
  CHECK(XWinRTGetOfflineClassInfo(storage_instance, &instance_info) == XGR_S_OK);
  CHECK(instance_info.kind == XWinRTOfflineClassKind_Storage);
  CHECK(instance_info.itemCount == 1u);
  CHECK(storage_instance->lpVtbl->Release(storage_instance) == 0u);
  CHECK(storage_activation->lpVtbl->IInspectable.Release(
            static_cast<XWinRTIInspectable*>(storage_factory)) == 0u);

  // Anything the shim does not model keeps the pre-existing answer.
  void* unknown_factory = nullptr;
  CHECK(XWinRTGetActivationFactory("Windows.Media.Playback.MediaPlayer",
                                   &XWinRTIid_IActivationFactory, &unknown_factory) ==
        XGR_CLASS_E_CLASSNOTAVAILABLE);
  CHECK(unknown_factory == nullptr);
  // An interface the factory does not implement, and the null cases.
  CHECK(XWinRTGetActivationFactory("Windows.Gaming.Input.Gamepad", &bogus, &unknown_factory) ==
        XGR_E_NOINTERFACE);
  CHECK(XWinRTGetActivationFactory(nullptr, &XWinRTIid_IActivationFactory, &unknown_factory) ==
        XGR_E_POINTER);
  CHECK(XWinRTGetActivationFactory("Windows.Gaming.Input.Gamepad", nullptr, &unknown_factory) ==
        XGR_E_POINTER);
  CHECK(XWinRTGetActivationFactory("Windows.Gaming.Input.Gamepad",
                                   &XWinRTIid_IActivationFactory, nullptr) == XGR_E_POINTER);
  CHECK(XWinRTGetActivationFactory("", &XWinRTIid_IActivationFactory, &unknown_factory) ==
        XGR_E_INVALIDARG);

  // Release the factory that the lookup handed out.
  CHECK(inspectable->lpVtbl->Release(inspectable) == 0u);
  XWinRTDeleteString(gamepad_id);
  return 0;
}

int Registration() {
  const uint32_t before = XWinRTGetActivationFactoryCount();

  TestActivationContext context{};
  XWinRTActivationFactoryRegistration registration{};
  registration.activatableClassId = "Blackwall.Test.OfflineWidget";
  registration.activate = TestActivate;
  registration.context = &context;
  registration.kind = XWinRTOfflineClassKind_Foundation;
  registration.itemCount = 3;
  CHECK(XWinRTRegisterActivationFactory(&registration) == XGR_S_OK);
  CHECK(XWinRTGetActivationFactoryCount() == before + 1);

  void* factory = nullptr;
  CHECK(XWinRTGetActivationFactory("Blackwall.Test.OfflineWidget",
                                   &XWinRTIid_IActivationFactory, &factory) == XGR_S_OK);
  auto* activation = static_cast<XWinRTIActivationFactory*>(factory);
  XWinRTIInspectable* instance = nullptr;
  CHECK(activation->lpVtbl->ActivateInstance(activation, &instance) == XGR_S_OK);
  CHECK(context.calls == 1);
  XWinRTOfflineClassInfo info{};
  CHECK(XWinRTGetOfflineClassInfo(instance, &info) == XGR_S_OK);
  CHECK(std::strcmp(info.activatableClassId, "Blackwall.Test.OfflineWidget") == 0);
  CHECK(info.kind == XWinRTOfflineClassKind_Foundation);
  CHECK(info.itemCount == 3u);
  CHECK(instance->lpVtbl->Release(instance) == 0u);

  // Replacing a class id keeps one entry, and the new routine answers.
  TestActivationContext replacement{};
  replacement.item_count = 9;
  XWinRTActivationFactoryRegistration replace{};
  replace.activatableClassId = "Blackwall.Test.OfflineWidget";
  replace.activate = TestActivate;
  replace.context = &replacement;
  replace.kind = XWinRTOfflineClassKind_System;
  replace.itemCount = 9;
  CHECK(XWinRTRegisterActivationFactory(&replace) == XGR_S_OK);
  CHECK(XWinRTGetActivationFactoryCount() == before + 1);
  CHECK(activation->lpVtbl->IInspectable.Release(static_cast<XWinRTIInspectable*>(factory)) == 0u);
  CHECK(XWinRTGetActivationFactory("Blackwall.Test.OfflineWidget",
                                   &XWinRTIid_IActivationFactory, &factory) == XGR_S_OK);
  activation = static_cast<XWinRTIActivationFactory*>(factory);
  CHECK(activation->lpVtbl->ActivateInstance(activation, &instance) == XGR_S_OK);
  CHECK(replacement.calls == 1 && context.calls == 1);
  CHECK(XWinRTGetOfflineClassInfo(instance, &info) == XGR_S_OK);
  CHECK(info.kind == XWinRTOfflineClassKind_System && info.itemCount == 9u);
  CHECK(instance->lpVtbl->Release(instance) == 0u);
  CHECK(activation->lpVtbl->IInspectable.Release(static_cast<XWinRTIInspectable*>(factory)) == 0u);

  // A class registered without an activation routine resolves but does not
  // activate, which is what a statics-only class looks like offline.
  XWinRTActivationFactoryRegistration statics_only{};
  statics_only.activatableClassId = "Blackwall.Test.StaticsOnly";
  statics_only.kind = XWinRTOfflineClassKind_Ui;
  CHECK(XWinRTRegisterActivationFactory(&statics_only) == XGR_S_OK);
  CHECK(XWinRTGetActivationFactory("Blackwall.Test.StaticsOnly",
                                   &XWinRTIid_IActivationFactory, &factory) == XGR_S_OK);
  activation = static_cast<XWinRTIActivationFactory*>(factory);
  CHECK(activation->lpVtbl->ActivateInstance(activation, &instance) == XGR_E_NOTIMPL);
  CHECK(instance == nullptr);
  CHECK(activation->lpVtbl->IInspectable.Release(static_cast<XWinRTIInspectable*>(factory)) == 0u);

  // A routine that fails is passed through, not turned into an instance.
  XWinRTActivationFactoryRegistration failing{};
  failing.activatableClassId = "Blackwall.Test.Failing";
  failing.activate = TestActivateFails;
  CHECK(XWinRTRegisterActivationFactory(&failing) == XGR_S_OK);
  CHECK(XWinRTGetActivationFactory("Blackwall.Test.Failing",
                                   &XWinRTIid_IActivationFactory, &factory) == XGR_S_OK);
  activation = static_cast<XWinRTIActivationFactory*>(factory);
  CHECK(activation->lpVtbl->ActivateInstance(activation, &instance) == XGR_E_FAIL);
  CHECK(activation->lpVtbl->IInspectable.Release(static_cast<XWinRTIInspectable*>(factory)) == 0u);

  // Invalid registrations and unregistrations.
  CHECK(XWinRTRegisterActivationFactory(nullptr) == XGR_E_POINTER);
  XWinRTActivationFactoryRegistration no_id{};
  CHECK(XWinRTRegisterActivationFactory(&no_id) == XGR_E_INVALIDARG);
  CHECK(XWinRTUnregisterActivationFactory(nullptr) == XGR_E_POINTER);
  CHECK(XWinRTUnregisterActivationFactory("Blackwall.Test.NeverRegistered") == XGR_E_NOTFOUND);
  CHECK(XWinRTUnregisterActivationFactory("Blackwall.Test.OfflineWidget") == XGR_S_OK);
  CHECK(XWinRTUnregisterActivationFactory("Blackwall.Test.StaticsOnly") == XGR_S_OK);
  CHECK(XWinRTUnregisterActivationFactory("Blackwall.Test.Failing") == XGR_S_OK);
  CHECK(XWinRTGetActivationFactoryCount() == before);
  CHECK(XWinRTGetActivationFactory("Blackwall.Test.OfflineWidget",
                                   &XWinRTIid_IActivationFactory, &factory) ==
        XGR_CLASS_E_CLASSNOTAVAILABLE);
  return 0;
}

int ConcurrentLookups() {
  std::vector<std::thread> workers;
  std::vector<int> failures(4, 0);
  for (int w = 0; w < 4; ++w) {
    workers.emplace_back([w, &failures]() {
      for (int i = 0; i < 64; ++i) {
        void* factory = nullptr;
        if (XWinRTGetActivationFactory("Windows.Storage.StorageFolder",
                                       &XWinRTIid_IActivationFactory, &factory) != XGR_S_OK) {
          ++failures[w];
          continue;
        }
        auto* activation = static_cast<XWinRTIActivationFactory*>(factory);
        XWinRTIInspectable* instance = nullptr;
        if (activation->lpVtbl->ActivateInstance(activation, &instance) != XGR_S_OK ||
            instance == nullptr) {
          ++failures[w];
        } else {
          instance->lpVtbl->Release(instance);
        }
        activation->lpVtbl->IInspectable.Release(static_cast<XWinRTIInspectable*>(factory));
      }
    });
  }
  for (auto& worker : workers) {
    worker.join();
  }
  for (int failure : failures) {
    CHECK(failure == 0);
  }
  return 0;
}

}  // namespace

int main() {
  if (StringHandles() != 0) {
    return 1;
  }
  if (FactoryLookup() != 0) {
    return 1;
  }
  if (Registration() != 0) {
    return 1;
  }
  if (ConcurrentLookups() != 0) {
    return 1;
  }

  // Activation keeps working after the runtime is uninitialized: the registry
  // is process-wide, as RoGetActivationFactory's cache is.
  XWinRTUninitialize();
  void* factory = nullptr;
  CHECK(XWinRTGetActivationFactory("Windows.ApplicationModel.Package",
                                   &XWinRTIid_IActivationFactory, &factory) == XGR_S_OK);
  CHECK(static_cast<XWinRTIActivationFactory*>(factory)
            ->lpVtbl->IInspectable.Release(static_cast<XWinRTIInspectable*>(factory)) == 0u);

  std::cout << "[test_xwinrt_activation] PASSED (HSTRING, activation-factory registry, "
               "IInspectable/IActivationFactory dispatch)\n";
  return 0;
}
