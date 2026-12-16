#!/bin/bash
# F60 build: configure + build + ctest for the Vulkan 1.3 backend parity work.
# Release, warnings as errors. Toolchain: VS Build Tools at <tools folder>.
set -u
cd "$(dirname "$0")/.."
CMAKE='<tools folder>\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
CTEST='<tools folder>\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\ctest.exe'
VCVARS='<tools folder>\VC\Auxiliary\Build\vcvars64.bat'
BUILD=build-f60
if [ ! -f "$BUILD/CMakeCache.txt" ]; then
  cmd //c "$VCVARS >nul 2>&1 && $CMAKE -S . -B $BUILD -G Ninja -DCMAKE_BUILD_TYPE=Release -DBLACKWALL_WARNINGS_AS_ERRORS=ON" || exit 1
fi
cmd //c "$VCVARS >nul 2>&1 && $CMAKE --build $BUILD --parallel 14" || exit 2
"$CTEST" --test-dir "$BUILD" --output-on-failure
