// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/loader/pe_tls.h"

#include "pe_headers.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

#if defined(_WIN32)
#  include <windows.h>
#endif

namespace blackwall {

namespace {

// Makes [address, address + bytes) writable for a rewrite of a directory that
// already received its final protection. On a host without the exact-host-VA
// APIs the image is a plain allocation, which is writable anyway.
class ScopedWrite {
public:
    ScopedWrite(void* address, size_t bytes) : address_(address), bytes_(bytes) {
#if defined(_WIN32)
        DWORD old = 0;
        if (VirtualProtect(address, bytes, PAGE_READWRITE, &old)) {
            old_ = old;
            active_ = true;
        }
#endif
    }

    ~ScopedWrite() {
#if defined(_WIN32)
        if (active_) {
            DWORD ignored = 0;
            VirtualProtect(address_, bytes_, old_, &ignored);
        }
#endif
    }

    ScopedWrite(const ScopedWrite&) = delete;
    ScopedWrite& operator=(const ScopedWrite&) = delete;

private:
    void* address_ = nullptr;
    size_t bytes_ = 0;
#if defined(_WIN32)
    DWORD old_ = 0;
    bool active_ = false;
#endif
};

void* AllocateBlock(size_t bytes) {
#if defined(_WIN32)
    return VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
#else
    return std::aligned_alloc(4096, bytes);
#endif
}

void ReleaseBlock(void* block) {
#if defined(_WIN32)
    if (block != nullptr) {
        VirtualFree(block, 0, MEM_RELEASE);
    }
#else
    std::free(block);
#endif
}

uint32_t AlignUp16(uint32_t value) { return (value + 15u) & ~15u; }

}  // namespace

const void* FindImageTlsDirectory(const uint8_t* image_base, uint32_t image_size) {
    const pe::OptionalHeader64* optional = pe::OptionalHeaderOf(image_base, image_size);
    if (optional == nullptr || optional->magic != pe::kPe32PlusMagic ||
        optional->number_of_rva_and_sizes <= pe::kTlsDirectoryIndex) {
        return nullptr;
    }
    const pe::DataDirectory& entry = optional->data_directory[pe::kTlsDirectoryIndex];
    if (entry.virtual_address == 0) {
        return nullptr;
    }
    const uint64_t address = reinterpret_cast<uint64_t>(image_base) + entry.virtual_address;
    if (!pe::RangeInImage(address, sizeof(pe::TlsDirectory64), image_base, image_size)) {
        return nullptr;
    }
    return reinterpret_cast<const void*>(address);
}

Status RedirectStaticTls(uint8_t* image_base, uint32_t image_size,
                         const void* directory, PeTlsStaticBlock* out) {
    if (image_base == nullptr || directory == nullptr || out == nullptr) {
        return Status::Error(StatusCode::InvalidArgument,
                             "Static TLS redirection needs an image, a directory and a result");
    }
    *out = PeTlsStaticBlock{};

    const auto directory_address = reinterpret_cast<uint64_t>(directory);
    if (!pe::RangeInImage(directory_address, sizeof(pe::TlsDirectory64), image_base, image_size)) {
        return Status::Error(StatusCode::ParseError,
                             "TLS directory is not inside the mapped image");
    }
    pe::TlsDirectory64 tls{};
    std::memcpy(&tls, directory, sizeof(tls));

    const uint64_t start = tls.start_address_of_raw_data;
    const uint64_t end = tls.end_address_of_raw_data;
    if (end < start) {
        return Status::Error(StatusCode::ParseError,
                             "TLS block ends before it starts");
    }
    const uint64_t raw_size = end - start;
    const uint64_t zero_fill = tls.size_of_zero_fill;
    if (raw_size > kPeTlsMaxBlockBytes || zero_fill > kPeTlsMaxBlockBytes ||
        raw_size + zero_fill > kPeTlsMaxBlockBytes) {
        return Status::Error(StatusCode::ParseError,
                             "TLS block is larger than the loader accepts");
    }
    // An empty block still gets one pointer-sized slot of runner memory, so a
    // directory that only carries callbacks and an index has a legal address.
    const uint64_t block_size = AlignUp16(static_cast<uint32_t>(
        (raw_size == 0 && zero_fill == 0) ? sizeof(uint64_t) : raw_size + zero_fill));
    if (raw_size != 0 && !pe::RangeInImage(start, raw_size, image_base, image_size)) {
        return Status::Error(StatusCode::ParseError,
                             "TLS block is not inside the mapped image");
    }

    auto* copy = static_cast<uint8_t*>(AllocateBlock(static_cast<size_t>(block_size)));
    if (copy == nullptr) {
        return Status::Error(StatusCode::OutOfMemory,
                             "Cannot allocate the runner copy of the TLS block");
    }
    std::memset(copy, 0, static_cast<size_t>(block_size));
    if (raw_size != 0) {
        std::memcpy(copy, reinterpret_cast<const void*>(start), static_cast<size_t>(raw_size));
    }

    const uint64_t copy_address = reinterpret_cast<uint64_t>(copy);
    auto* mutable_directory = const_cast<void*>(directory);
    {
        ScopedWrite writable(mutable_directory, sizeof(pe::TlsDirectory64));
        pe::TlsDirectory64 redirected = tls;
        redirected.start_address_of_raw_data = copy_address;
        redirected.end_address_of_raw_data = copy_address + raw_size;
        std::memcpy(mutable_directory, &redirected, sizeof(redirected));
    }

    out->address = copy_address;
    out->raw_size = static_cast<uint32_t>(raw_size);
    out->block_size = static_cast<uint32_t>(block_size);
    out->characteristics = tls.characteristics;
    out->source_start = start;
    out->source_end = end;
    out->directory_address = directory_address;
    out->original_start = start;
    out->original_end = end;
    out->redirected = true;
    return Status::Ok();
}

void RestoreStaticTls(PeTlsStaticBlock* block) {
    if (block == nullptr || !block->redirected) {
        return;
    }
    auto* directory = reinterpret_cast<void*>(block->directory_address);
    {
        ScopedWrite writable(directory, sizeof(pe::TlsDirectory64));
        pe::TlsDirectory64 tls{};
        std::memcpy(&tls, directory, sizeof(tls));
        tls.start_address_of_raw_data = block->original_start;
        tls.end_address_of_raw_data = block->original_end;
        std::memcpy(directory, &tls, sizeof(tls));
    }
    ReleaseBlock(reinterpret_cast<void*>(block->address));
    *block = PeTlsStaticBlock{};
}

}  // namespace blackwall
