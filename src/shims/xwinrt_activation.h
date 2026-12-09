// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Internal half of the offline WinRT shim: the HSTRING the shim hands out, and
// the registry that turns a class id into an IActivationFactory. The exported
// XWinRT* entry points live in xgameruntime_shim.cpp and forward here.
#pragma once

#include "blackwall/gdk/xgameruntime_abi.h"

#include <cstddef>
#include <cstdint>
#include <string>

// The HSTRING object. Opaque in the public header, where it is only ever a
// handle; both the string entry points and the activation factories need the
// same layout, so it is defined here once.
struct XWinRTStringObject {
    std::string text;
};

namespace blackwall::xwinrt {

// Text behind an HSTRING handle. A null handle reads as the empty string, as
// WinRT defines it.
const std::string& TextOf(XWinRTStringHandle str);

// Allocates a string object. The caller owns it and releases it with
// DeleteString, exactly as an HSTRING created by the string entry points.
XGameResult CreateString(const std::string& text, XWinRTStringHandle* out_string);
void DeleteString(XWinRTStringHandle str);

// New reference to the class's IActivationFactory. Unknown class ids answer
// CLASS_E_CLASSNOTAVAILABLE, an interface the factory does not implement
// answers E_NOINTERFACE.
XGameResult GetActivationFactory(const std::string& class_id,
                                 const XWinRTGuid* iid,
                                 void** out_factory);

// Registry. Built-in offline classes are seeded on first use and stay for the
// life of the process; a title may register or drop classes on top of them.
XGameResult RegisterFactory(const XWinRTActivationFactoryRegistration& registration);
XGameResult UnregisterFactory(const std::string& class_id);
uint32_t FactoryCount();
bool FactoryClassId(uint32_t index, std::string* class_id);

// Snapshot of what an offline instance stands for; E_INVALIDARG for an object
// that is not one of ours.
XGameResult GetOfflineClassInfo(const XWinRTIInspectable* instance,
                               XWinRTOfflineClassInfo* info);

// The class-specific typed projection id of `class_id`, derived from the id
// alone (see the declaration in the public header for the derivation).
XGameResult TypedInterfaceIid(const std::string& class_id, XWinRTGuid* iid);

}  // namespace blackwall::xwinrt
