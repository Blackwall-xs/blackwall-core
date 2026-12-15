// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "blackwall/core/status.h"

namespace blackwall {

struct StubCallRecord {
    uint32_t stub_id = 0;
    std::string dll_name;
    std::string symbol_name;
    uint16_t ordinal = 0;
    bool by_ordinal = false;
    uint64_t return_value = 0;
    uint64_t hit_count = 0;
    uint64_t last_args[4] = {0, 0, 0, 0};
};

// Allocates executable x86-64 Windows-ABI trampolines for unresolved guest
// imports so Scarlett binaries can continue executing while recording exact
// missing-import telemetry.
class StubThunkTable {
public:
    explicit StubThunkTable(size_t max_stubs = 2048);
    ~StubThunkTable();

    StubThunkTable(const StubThunkTable&) = delete;
    StubThunkTable& operator=(const StubThunkTable&) = delete;

    Status Initialize();
    void SetVerboseLogging(bool verbose) noexcept { verbose_logging_ = verbose; }

    // Allocates a new x86-64 trampoline for an unresolved import and returns
    // its executable function pointer address in out_thunk_address.
    Status AllocateStub(const std::string& dll_name,
                        const std::string& symbol_name,
                        bool by_ordinal,
                        uint16_t ordinal,
                        uint64_t return_value,
                        void*& out_thunk_address,
                        uint32_t* out_stub_id = nullptr);

    std::vector<StubCallRecord> SnapshotRecords() const;
    size_t StubCount() const;
    uint64_t TotalHitCount() const;

    // Gives back every generated trampoline and the records that name them.
    // Called when the image that owned them is unmapped: a stub page that is
    // still executable keeps the departed image reachable through a pointer a
    // guest cached before the map was given back, and a record that survives
    // makes that call look like a hit of the image that is gone.
    void Reset();

    // Called from generated x86-64 trampolines. `caller_address` is the guest
    // return address the trampoline read off its own frame; zero when unknown.
    uint64_t Dispatch(uint32_t stub_id, const uint64_t* args4, uintptr_t caller_address = 0);

private:
    static constexpr size_t kSlotSize = 64;

    size_t max_stubs_ = 2048;
    uint8_t* code_buffer_ = nullptr;
    size_t code_buffer_size_ = 0;
    bool verbose_logging_ = false;

    mutable std::mutex mutex_;
    std::vector<StubCallRecord> records_;
};

}  // namespace blackwall
