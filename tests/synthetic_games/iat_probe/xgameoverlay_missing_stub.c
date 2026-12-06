// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include <stdint.h>

uint64_t XOverlayShowNotice(uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    return a ^ b ^ c ^ d;
}
