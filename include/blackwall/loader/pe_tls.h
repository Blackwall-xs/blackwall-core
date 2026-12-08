// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Static TLS redirection for a mapped guest image.
//
// A PE image's TLS directory names one block of initialisation data that lives
// inside the image itself (`StartAddressOfRawData`..`EndAddressOfRawData`) plus
// a zero-fill tail. The host loader seeds every thread's block from that range,
// so the range is read once per thread and must stay put for the whole life of
// the image.
//
// For a manually mapped title that is the wrong home for it: the range sits in
// the image's own section, which the mapper made read-only as the section
// characteristics asked, and which is unmapped on the image's release. This
// module moves the block into runner-owned memory (`PeTlsStaticBlock::address`),
// copies the initialisation data into it and zeroes the fill tail, then rewrites
// the image's directory to point at the copy. Guest code, the host loader and
// the crash symbolizer then all see the same block in the runner's memory
// instead of one inside a section the title cannot legally write.

#include <cstdint>
#include <string>
#include <vector>

#include "blackwall/core/status.h"

namespace blackwall {

// Upper bound for either half of a TLS block. A title's static TLS block is
// kilobytes; the cap is what keeps a crafted directory from asking for a
// gigabyte of runner memory.
inline constexpr uint32_t kPeTlsMaxBlockBytes = 64u * 1024u * 1024u;

// The redirection of one image's static TLS block.
struct PeTlsStaticBlock {
    // Runner-owned copy of the block: raw data followed by the zero fill.
    uint64_t address = 0;
    uint32_t raw_size = 0;    // bytes copied out of the image
    uint32_t block_size = 0;  // raw_size plus the zero-fill tail, rounded up
    uint32_t characteristics = 0;

    // The range the directory named before the redirect, kept so the rewrite
    // can be undone and so a report can say where the block came from.
    uint64_t source_start = 0;
    uint64_t source_end = 0;

    // Where the directory itself lives (a VA inside the mapped image) and the
    // two fields as they were before the redirect.
    uint64_t directory_address = 0;
    uint64_t original_start = 0;
    uint64_t original_end = 0;
    bool redirected = false;
};

// Reads the TLS directory of the image mapped at [image_base, image_base +
// image_size), copies its static block into runner-owned memory and points the
// directory at that copy. `directory` must be a VA inside the image.
//
// Fails with ParseError when the directory or the range it names is not inside
// the image, ends before it starts, or is larger than kPeTlsMaxBlockBytes, and
// with OutOfMemory when the copy cannot be made. On failure nothing was
// rewritten and `out` is left empty.
Status RedirectStaticTls(uint8_t* image_base, uint32_t image_size,
                         const void* directory, PeTlsStaticBlock* out);

// Puts the directory's two fields back and releases the runner copy. Safe to
// call twice and safe on a block that was never redirected.
void RestoreStaticTls(PeTlsStaticBlock* block);

// The TLS directory of the image mapped at `image_base`, or null when the image
// has no TLS directory or the directory is not inside the image.
const void* FindImageTlsDirectory(const uint8_t* image_base, uint32_t image_size);

}  // namespace blackwall
