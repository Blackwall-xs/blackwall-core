// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "blackwall/gpu/udmabuf.h"

#include <cstring>
#include <utility>

#if defined(__linux__)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

// The uapi header arrived in kernel 4.19; a userspace without it still
// builds, because the contract is one struct and one ioctl number.
#if __has_include(<linux/udmabuf.h>)
#include <linux/udmabuf.h>
#else
struct udmabuf_create {
    uint32_t memfd;
    uint32_t flags;
    uint64_t offset;
    uint64_t size;
};
#define UDMABUF_FLAGS_CLOEXEC 0x01
#define UDMABUF_CREATE _IOW('u', 0x42, struct udmabuf_create)
#endif

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif
#ifndef MFD_ALLOW_SEALING
#define MFD_ALLOW_SEALING 0x0002U
#endif
#endif  // defined(__linux__)

namespace blackwall::gpu::udmabuf {

bool PlanRegion(uint64_t guest_offset, uint64_t size_bytes, RegionPlan* plan) {
    if (size_bytes == 0 || size_bytes > kMaxRegionBytes) {
        return false;
    }
    // The whole plan has to fit the ioctl's fields: the offset and the size
    // travel in pages, and the size field of the struct is 32 bits wide.
    const uint64_t offset_pages = guest_offset / kPageSize;
    const uint64_t offset_rem = guest_offset % kPageSize;
    const uint64_t size_pages = (size_bytes + kPageSize - 1) / kPageSize;
    if (offset_pages + offset_rem > UINT64_MAX / kPageSize) {
        return false;
    }
    if (size_pages > UINT32_MAX) {
        return false;
    }
    const uint64_t rounded = size_pages * kPageSize;
    if (rounded > kMaxRegionBytes) {
        return false;
    }
    if (plan != nullptr) {
        plan->offset_bytes = offset_pages * kPageSize;
        plan->offset_pages = offset_pages;
        plan->size_bytes = rounded;
        plan->size_pages = static_cast<uint32_t>(size_pages);
    }
    return true;
}

bool WithinBudget(const Limits& limits, uint64_t current_total, uint64_t requested_bytes) {
    if (current_total + requested_bytes > limits.max_total_bytes) {
        return false;
    }
    return true;
}

bool HostSupported() {
#if defined(__linux__)
    return true;
#else
    return false;
#endif
}

Region::Region(Region&& other) noexcept {
    fd_ = other.fd_;
    memfd_ = other.memfd_;
    size_bytes_ = other.size_bytes_;
    mapping_ = other.mapping_;
    mapped_bytes_ = other.mapped_bytes_;
    other.fd_ = -1;
    other.memfd_ = -1;
    other.size_bytes_ = 0;
    other.mapping_ = nullptr;
    other.mapped_bytes_ = 0;
}

Region& Region::operator=(Region&& other) noexcept {
    if (this != &other) {
        Reset();
        fd_ = other.fd_;
        memfd_ = other.memfd_;
        size_bytes_ = other.size_bytes_;
        mapping_ = other.mapping_;
        mapped_bytes_ = other.mapped_bytes_;
        other.fd_ = -1;
        other.memfd_ = -1;
        other.size_bytes_ = 0;
        other.mapping_ = nullptr;
        other.mapped_bytes_ = 0;
    }
    return *this;
}

Region::~Region() {
    Reset();
}

int Region::ReleaseFd() noexcept {
    const int fd = fd_;
    fd_ = -1;
    // The mapping came from the fd, so it goes with it.
    Unmap();
    return fd;
}

void Region::Reset() {
#if defined(__linux__)
    if (mapping_ != nullptr) {
        ::munmap(mapping_, mapped_bytes_);
        mapping_ = nullptr;
        mapped_bytes_ = 0;
    }
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
    if (memfd_ >= 0) {
        ::close(memfd_);
        memfd_ = -1;
    }
#endif
    size_bytes_ = 0;
}

void* Region::Map() {
#if defined(__linux__)
    if (fd_ < 0 || mapping_ != nullptr) {
        return mapping_;
    }
    void* mapping = ::mmap(nullptr, size_bytes_, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, 0);
    if (mapping == MAP_FAILED) {
        return nullptr;
    }
    mapping_ = mapping;
    mapped_bytes_ = size_bytes_;
    return mapping_;
#else
    return nullptr;
#endif
}

void Region::Unmap() {
#if defined(__linux__)
    if (mapping_ != nullptr) {
        ::munmap(mapping_, mapped_bytes_);
        mapping_ = nullptr;
        mapped_bytes_ = 0;
    }
#endif
}

bool Region::Create(uint64_t guest_offset, uint64_t size_bytes, const void* initial,
                    const Limits& limits, const char** error) {
    if (error != nullptr) {
        *error = nullptr;
    }
#if !defined(__linux__)
    (void)guest_offset;
    (void)size_bytes;
    (void)initial;
    (void)limits;
    if (error != nullptr) {
        *error = "the udmabuf path is a Linux one";
    }
    return false;
#else
    RegionPlan plan;
    if (!PlanRegion(guest_offset, size_bytes, &plan)) {
        if (error != nullptr) {
            *error = "the region does not plan to a udmabuf ioctl";
        }
        return false;
    }

    // The dma-buf pins its pages until the region is released, so the size a
    // single region may ask for is the budget's own ceiling as well as the
    // kernel's.
    if (!WithinBudget(limits, 0, plan.size_bytes)) {
        if (error != nullptr) {
            *error = "the region is past the importer's budget";
        }
        return false;
    }

    memfd_ = ::memfd_create("blackwall-guest", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (memfd_ < 0) {
        if (error != nullptr) {
            *error = "memfd_create failed";
        }
        return false;
    }
    if (::ftruncate(memfd_, static_cast<off_t>(plan.size_bytes)) != 0) {
        const char* message = "ftruncate failed";
        Reset();
        if (error != nullptr) {
            *error = message;
        }
        return false;
    }
    if (initial != nullptr) {
        void* fill = ::mmap(nullptr, plan.size_bytes, PROT_READ | PROT_WRITE, MAP_SHARED,
                            memfd_, 0);
        if (fill == MAP_FAILED) {
            Reset();
            if (error != nullptr) {
                *error = "the memfd could not be mapped to fill it";
            }
            return false;
        }
        std::memcpy(fill, initial, size_bytes);
        ::munmap(fill, plan.size_bytes);
    }

    udmabuf_create request{};
    request.memfd = static_cast<uint32_t>(memfd_);
    request.flags = UDMABUF_FLAGS_CLOEXEC;
    request.offset = plan.offset_pages;
    request.size = plan.size_pages;

    // The device is opened per creation: the ioctl carries the memfd of this
    // region, so no state outlives the call.
    int dev = ::open("/dev/udmabuf", O_RDWR | O_CLOEXEC);
    if (dev < 0) {
        Reset();
        if (error != nullptr) {
            *error = "/dev/udmabuf is not available";
        }
        return false;
    }
    const int created = static_cast<int>(::ioctl(dev, UDMABUF_CREATE, &request));
    ::close(dev);
    if (created < 0) {
        Reset();
        if (error != nullptr) {
            *error = "UDMABUF_CREATE failed";
        }
        return false;
    }
    fd_ = created;
    size_bytes_ = plan.size_bytes;
    return true;
#endif
}

bool Importer::Create(uint64_t guest_offset, uint64_t size_bytes, const void* initial,
                      Region* out, const char** error) {
    if (error != nullptr) {
        *error = nullptr;
    }
    if (out == nullptr) {
        if (error != nullptr) {
            *error = "no region was handed to create into";
        }
        return false;
    }
    if (!HostSupported()) {
        if (error != nullptr) {
            *error = "the udmabuf path is a Linux one";
        }
        return false;
    }
    if (region_count_ >= limits_.max_regions) {
        if (error != nullptr) {
            *error = "the importer is at its region limit";
        }
        return false;
    }
    Region region;
    if (!region.Create(guest_offset, size_bytes, initial, limits_, error)) {
        return false;
    }
    // The plan is the byte accounting: a rounded size is what the pages hold,
    // so the budget counts the pages and not the request.
    RegionPlan plan;
    if (!PlanRegion(guest_offset, size_bytes, &plan)) {
        region.Reset();
        if (error != nullptr) {
            *error = "the region does not plan to a udmabuf ioctl";
        }
        return false;
    }
    if (!WithinBudget(limits_, total_bytes_, plan.size_bytes)) {
        region.Reset();
        if (error != nullptr) {
            *error = "the importer is at its byte budget";
        }
        return false;
    }
    total_bytes_ += plan.size_bytes;
    ++region_count_;
    *out = std::move(region);
    return true;
}

}  // namespace blackwall::gpu::udmabuf
