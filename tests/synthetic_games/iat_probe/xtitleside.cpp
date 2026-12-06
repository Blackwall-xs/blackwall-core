// Side-by-side module shipped in the title package. It exports no console API:
// SPDX-License-Identifier: GPL-3.0-or-later
// the loader must load it from the package directory (E1 rule 2), not from the
// host search path.
#include <cstdint>

extern "C" __declspec(dllexport) uint64_t XTitleSideValue() {
    return 0xB1AC0DEull;
}
