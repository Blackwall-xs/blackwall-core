// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdio>
#include <cstdlib>

// Always-on test check. Unlike assert(), the condition is evaluated and
// enforced in Release (NDEBUG) builds as well.
#define SX_REQUIRE(cond)                                                          \
    do {                                                                          \
        if (!(cond)) {                                                            \
            std::fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, \
                         #cond);                                                  \
            std::fflush(stderr);                                                  \
            std::exit(1);                                                         \
        }                                                                         \
    } while (0)

// Non-fatal check: reports the failure and exits, like the one
// test_d3d12_pipeline_library defines locally. Safe to use in main().
#define SX_CHECK(cond)                                                            \
    do {                                                                          \
        if (!(cond)) {                                                            \
            std::fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, \
                         #cond);                                                  \
            std::fflush(stderr);                                                  \
            std::exit(1);                                                         \
        }                                                                         \
    } while (0)

#define SX_CHECK_EQ(a, b)                                                         \
    do {                                                                          \
        const auto _a = (a);                                                      \
        const auto _b = (b);                                                      \
        if (!(_a == _b)) {                                                        \
            std::fprintf(stderr, "%s:%d: check failed: %s == %s\n", __FILE__,   \
                         __LINE__, #a, #b);                                       \
            std::fflush(stderr);                                                  \
            std::exit(1);                                                         \
        }                                                                         \
    } while (0)
