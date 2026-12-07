// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The package of the F21 bring-up title: one bundle streamed out of an XVD with
// DirectStorage, holding everything the title's frame loop runs - the shaders it
// hands the shim (an RDNA2 program the lifter turns into DXIL, and the DXBC the
// runner compiles directly), the console-layout texel block for the tiled-texture
// leg and the triangle geometry of the frame.
//
// The header says where each part is, so the title reads its package by role and
// never by a guessed offset. The harness test writes it (tests/test_gen9_bringup_e2e.cpp)
// and the title reads it (tests/synthetic_games/gen9_bringup/main.cpp), which is
// what keeps the two sides of the stream in one place.

namespace gen9_bringup {

constexpr uint32_t kBundleMagic = 0x39504247u;  // 'GBP9'
constexpr uint32_t kSaveMagic = 0x39534147u;    // 'GAS9'
// The bundle's layout version. A title that finds another one refuses the bundle
// rather than reading the wrong bytes as a shader.
constexpr uint32_t kBundleVersion = 1;

// One payload of the bundle: where it begins and how long it is.
struct BundlePart {
    uint32_t offset;
    uint32_t size;
};

struct BundleHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t part_count;
    uint32_t flags;
    // The parts, in the order the title asks for them.
    BundlePart rdna2_compute;   // an FSPX container: the shim lifts it to DXIL
    BundlePart dxbc_compute;    // cs_5_0: writes 3 * tid + bias, reads back below
    BundlePart dxbc_vertex;     // the frame's vertex stage
    BundlePart dxbc_pixel;      // the frame's pixel stage
    BundlePart texture_blocks;  // BC1 blocks in the console's tiled layout
    BundlePart geometry;        // the frame's triangles
};

// What the title's frame loop writes back: the hashes a run is judged by.
struct SaveState {
    uint32_t magic;
    uint32_t version;
    uint32_t frames_rendered;
    uint32_t frames_pulsed;
    uint32_t tls_counter;
    uint32_t streamed_bytes;
    uint32_t aliased_pages;
    uint32_t texture_blocks;
    uint64_t first_frame_hash;
    uint64_t last_frame_hash;
    uint64_t frame_hash_chain;
    uint64_t compute_hash;
    uint64_t rdna2_compute_hash;
    uint64_t audio_frames_mixed;
};

}  // namespace gen9_bringup
