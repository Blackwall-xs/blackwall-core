// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The Agility SDK's two exports, which the D3D12 loader reads from the
// *application's* image when it is about to load D3D12Core.dll:
//
//   extern "C" const UINT D3D12SDKVersion;
//   extern "C" const char* D3D12SDKPath;
//
// They are compiled in only when the build was pointed at a local Agility SDK
// runtime directory (`-DBLACKWALL_AGILITY_SDK_DIR=...`), so a tree that ships
// without one builds the inbox-runtime path and exports nothing - which is what
// the probe in `d3d12_core_probe.cpp` reports as "not announced".

#if defined(BLACKWALL_AGILITY_SDK)

#  ifndef _WIN32
#    error "The Agility SDK exports exist only on Windows"
#  endif

#  include <windows.h>

#  ifndef BLACKWALL_AGILITY_SDK_VERSION
#    error "BLACKWALL_AGILITY_SDK_VERSION must be defined with BLACKWALL_AGILITY_SDK"
#  endif
// Where the runtime lives, relative to the executable, with the trailing
// separator the loader joins the module name onto. The build copies D3D12Core.dll
// into exactly this directory beside the runner; a build that wants it elsewhere
// defines BLACKWALL_AGILITY_SDK_PATH.
#  ifndef BLACKWALL_AGILITY_SDK_PATH
#    define BLACKWALL_AGILITY_SDK_PATH ".\\D3D12\\"
#  endif

extern "C" {

// The SDK version this runtime directory holds. Microsoft numbers these: 4 is
// the first Agility SDK release, and a later number names a later runtime.
__declspec(dllexport) extern const UINT D3D12SDKVersion = BLACKWALL_AGILITY_SDK_VERSION;

// Where the runtime lives, relative to the executable (or absolute). The
// trailing separator matters: the loader joins this with the module name.
__declspec(dllexport) extern const char* D3D12SDKPath = BLACKWALL_AGILITY_SDK_PATH;

}  // extern "C"

#endif  // BLACKWALL_AGILITY_SDK
