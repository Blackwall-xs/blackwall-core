#!/bin/bash
# F60 build: configure + build + ctest for the Vulkan 1.3 backend parity work.
# Release, warnings as errors. Tools come from PATH, with vswhere as the Visual
# Studio fallback for cmake, ctest and vcvars64.bat.
set -u
cd "$(dirname "$0")/.."

to_posix() {
  if command -v cygpath >/dev/null 2>&1; then
    cygpath -u "$1"
  else
    printf '%s' "$1"
  fi
}

to_win() {
  if command -v cygpath >/dev/null 2>&1; then
    cygpath -w "$1"
  else
    printf '%s' "$1"
  fi
}

find_vswhere() {
  if command -v vswhere.exe >/dev/null 2>&1; then
    command -v vswhere.exe
    return 0
  fi
  local pf86
  pf86="$(printenv 'ProgramFiles(x86)' 2>/dev/null || true)"
  if [ -z "$pf86" ] && command -v cmd.exe >/dev/null 2>&1; then
    pf86="$(cmd.exe //c 'echo %ProgramFiles(x86)%' 2>/dev/null | tr -d '\r')"
  fi
  if [ -n "$pf86" ] && [ -f "$pf86/Microsoft Visual Studio/Installer/vswhere.exe" ]; then
    printf '%s\n' "$pf86/Microsoft Visual Studio/Installer/vswhere.exe"
    return 0
  fi
  return 1
}

VSWHERE="$(find_vswhere 2>/dev/null || true)"
VSINSTALL=""
if [ -n "$VSWHERE" ]; then
  VSINSTALL="$(to_posix "$("$VSWHERE" -latest -products '*' \
    -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 \
    -property installationPath 2>/dev/null | tr -d '\r' | head -n 1)")"
fi

find_tool() {
  local command_name="$1"
  local relative="$2"
  local found=""
  if found="$(command -v "$command_name" 2>/dev/null)" && [ -n "$found" ]; then
    printf '%s\n' "$found"
    return 0
  fi
  if [ -n "$VSINSTALL" ] && [ -x "$VSINSTALL/$relative" ]; then
    printf '%s\n' "$VSINSTALL/$relative"
    return 0
  fi
  return 1
}

CMAKE="$(find_tool cmake "Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe" 2>/dev/null || true)"
CTEST="$(find_tool ctest "Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/ctest.exe" 2>/dev/null || true)"
VCVARS=""
if [ -n "$VSINSTALL" ] && [ -f "$VSINSTALL/VC/Auxiliary/Build/vcvars64.bat" ]; then
  VCVARS="$VSINSTALL/VC/Auxiliary/Build/vcvars64.bat"
fi

if [ -z "$CMAKE" ] || [ ! -x "$CMAKE" ]; then
  echo "f60_build: cmake was not found on PATH or through vswhere" >&2
  exit 1
fi
if [ -z "$CTEST" ] || [ ! -x "$CTEST" ]; then
  echo "f60_build: ctest was not found on PATH or through vswhere" >&2
  exit 1
fi

run_with_vcvars() {
  local body="$1"
  local bat
  bat="$(mktemp "${TMPDIR:-/tmp}/f60_build.XXXXXX.bat")"
  {
    printf '@echo off\r\n'
    printf 'call "%s"\r\n' "$(to_win "$VCVARS")"
    printf 'if errorlevel 1 exit /b 1\r\n'
    printf '%s\r\n' "$body"
  } > "$bat"
  local bat_win
  bat_win="$(to_win "$bat")"
  cmd //c "$bat_win"
  local rc=$?
  rm -f "$bat"
  return $rc
}

BUILD=build-f60
if [ -n "$VCVARS" ]; then
  CMAKE_WIN="$(to_win "$CMAKE")"
  if [ ! -f "$BUILD/CMakeCache.txt" ]; then
    run_with_vcvars "\"$CMAKE_WIN\" -S . -B $BUILD -G Ninja -DCMAKE_BUILD_TYPE=Release -DBLACKWALL_WARNINGS_AS_ERRORS=ON" || exit 1
  fi
  run_with_vcvars "\"$CMAKE_WIN\" --build $BUILD --parallel 14" || exit 2
else
  if [ ! -f "$BUILD/CMakeCache.txt" ]; then
    "$CMAKE" -S . -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Release -DBLACKWALL_WARNINGS_AS_ERRORS=ON || exit 1
  fi
  "$CMAKE" --build "$BUILD" --parallel 14 || exit 2
fi
"$CTEST" --test-dir "$BUILD" --output-on-failure
