// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Guest-visible console CPU topology and reserved host cores.
//
// The first half is device-free policy: the default console shape (seven Zen 2
// cores, fourteen logical processors with SMT), the BLACKWALL_GUEST_CPU_TOPOLOGY
// switch override, the reserved-core split and the placement classes (render
// and system on the reserved host cores, workers on the guest-visible ones).
// The second half drives the kernel32 topology hook bodies on this host and
// checks the masks and record layouts a title reads.

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <set>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <cstddef>
#include <windows.h>
#endif

#include "blackwall/core/thread_placement.h"
#include "blackwall/runtime/hle_api.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::cerr << "[test_guest_cpu_topology] FAILED: " #cond " at line "  \
                      << __LINE__ << "\n";                                       \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

#define CHECK_EQ(a, b)                                                           \
    do {                                                                         \
        const auto _a = (a);                                                     \
        const auto _b = (b);                                                     \
        if (!(_a == _b)) {                                                       \
            std::cerr << "[test_guest_cpu_topology] FAILED: " #a " == " #b       \
                      << " (" << _a << " != " << _b << ") at line " << __LINE__  \
                      << "\n";                                                   \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

using blackwall::CoreClass;
using blackwall::CoreDescriptor;
using blackwall::CpuTopology;
using blackwall::GuestCpuTopology;
using blackwall::GuestTopologySetting;
using blackwall::PlacementPolicy;
using blackwall::ThreadPlacement;
using blackwall::ThreadRole;
using blackwall::ThreadRoleClass;

uint32_t PopCount(uint64_t bits) {
    uint32_t count = 0;
    while (bits != 0) {
        count += static_cast<uint32_t>(bits & 1ull);
        bits >>= 1;
    }
    return count;
}

// Eight performance cores with SMT 2 in one cache complex: sixteen logical
// processors numbered 0..15, core i holding bits 2i and 2i+1.
CpuTopology Host16() {
    std::vector<CoreDescriptor> cores;
    for (uint32_t i = 0; i < 8; ++i) {
        CoreDescriptor core;
        core.core_id = i;
        core.core_class = CoreClass::Performance;
        core.efficiency_class = 200;
        core.smt_width = 2;
        core.ccd = 0;
        cores.push_back(core);
    }
    return CpuTopology::FromCores(cores);
}

// Sixteen cores with SMT 2 split over two cache complexes of eight: the shape
// the home-CCD preference is tested against.
CpuTopology HostDualCcd() {
    std::vector<CoreDescriptor> cores;
    uint32_t id = 0;
    for (uint32_t ccd = 0; ccd < 2; ++ccd) {
        for (uint32_t i = 0; i < 8; ++i) {
            CoreDescriptor core;
            core.core_id = id++;
            core.core_class = CoreClass::Performance;
            core.efficiency_class = 200;
            core.smt_width = 2;
            core.ccd = ccd;
            cores.push_back(core);
        }
    }
    return CpuTopology::FromCores(cores);
}

void TestConsoleShape() {
    const GuestTopologySetting setting = blackwall::ParseGuestCpuTopologySetting("");
    CHECK(setting.enabled);
    CHECK(setting.valid);
    const GuestCpuTopology& topology = setting.topology;
    static_assert(blackwall::kConsoleHardwareCores == 8u);
    static_assert(blackwall::kConsoleSystemReservedCores == 1u);
    CHECK_EQ(topology.physical_cores, 7u);
    CHECK_EQ(topology.threads_per_core, 2u);
    CHECK_EQ(topology.cache_complexes, 1u);
    CHECK_EQ(topology.logical_processor_count(), 14u);
    CHECK_EQ(topology.active_mask(), 0x3FFFull);
    CHECK_EQ(topology.core_mask(0), 0x3ull);
    CHECK_EQ(topology.core_mask(6), 0x3000ull);
    CHECK_EQ(topology.core_mask(7), 0ull);
    const std::string description = topology.Describe();
    CHECK(description.find("7 cores") != std::string::npos);
    CHECK(description.find("14 logical") != std::string::npos);
    // The packed core masks cover the active mask exactly once.
    uint64_t covered = 0;
    for (uint32_t core = 0; core < topology.physical_cores; ++core) {
        CHECK_EQ(PopCount(topology.core_mask(core)), 2u);
        CHECK((covered & topology.core_mask(core)) == 0);
        covered |= topology.core_mask(core);
    }
    CHECK_EQ(covered, topology.active_mask());
}

void TestSwitchOverride() {
    for (const char* word : {"", "auto", "Automatic", " console ", "default"}) {
        const GuestTopologySetting setting = blackwall::ParseGuestCpuTopologySetting(word);
        CHECK(setting.enabled);
        CHECK(setting.valid);
        CHECK_EQ(setting.topology.logical_processor_count(), 14u);
    }
    for (const char* word : {"off", "host", "NONE", "disable", "disabled"}) {
        const GuestTopologySetting setting = blackwall::ParseGuestCpuTopologySetting(word);
        CHECK(!setting.enabled);
        CHECK(setting.valid);
    }
    for (const char* word : {"smt-off", "nosmt", "no-smt"}) {
        const GuestTopologySetting setting = blackwall::ParseGuestCpuTopologySetting(word);
        CHECK(setting.enabled);
        CHECK(setting.valid);
        CHECK_EQ(setting.topology.physical_cores, 7u);
        CHECK_EQ(setting.topology.threads_per_core, 1u);
        CHECK_EQ(setting.topology.logical_processor_count(), 7u);
        CHECK_EQ(setting.topology.active_mask(), 0x7Full);
    }
    const GuestTopologySetting full = blackwall::ParseGuestCpuTopologySetting("8c16t");
    CHECK(full.enabled && full.valid);
    CHECK_EQ(full.topology.physical_cores, 8u);
    CHECK_EQ(full.topology.threads_per_core, 2u);
    CHECK_EQ(full.topology.logical_processor_count(), 16u);
    CHECK_EQ(full.topology.active_mask(), 0xFFFFull);

    const GuestTopologySetting no_smt = blackwall::ParseGuestCpuTopologySetting("7c7t");
    CHECK(no_smt.enabled && no_smt.valid);
    CHECK_EQ(no_smt.topology.physical_cores, 7u);
    CHECK_EQ(no_smt.topology.threads_per_core, 1u);

    const GuestTopologySetting wide = blackwall::ParseGuestCpuTopologySetting("64c64t");
    CHECK(wide.enabled && wide.valid);
    CHECK_EQ(wide.topology.logical_processor_count(), 64u);
    CHECK_EQ(wide.topology.active_mask(), ~0ull);

    for (const char* text : {"many", "0c0t", "8c3t", "8c99t", "4c2", "c14t", "7c", "7c14tx",
                             "65c65t", "7c0t", "8c0t"}) {
        const GuestTopologySetting setting = blackwall::ParseGuestCpuTopologySetting(text);
        CHECK(!setting.valid);
        CHECK(setting.enabled);
        // Unreadable text never guesses: it keeps the default console shape.
        CHECK_EQ(setting.topology.physical_cores, 7u);
        CHECK_EQ(setting.topology.threads_per_core, 2u);
    }
}

void TestReservedCoreParsing() {
    bool valid = false;
    for (const char* word : {"", "auto", "off", "none", "disable", "0", " 0 "}) {
        valid = false;
        CHECK_EQ(blackwall::ParseReservedCoreCount(word, &valid), 0u);
        CHECK(valid);
    }
    valid = false;
    CHECK_EQ(blackwall::ParseReservedCoreCount(" 2 ", &valid), 2u);
    CHECK(valid);
    valid = false;
    CHECK_EQ(blackwall::ParseReservedCoreCount("6", &valid), 6u);
    CHECK(valid);
    for (const char* text : {"many", "-1", "2x", "1.5"}) {
        valid = true;
        CHECK_EQ(blackwall::ParseReservedCoreCount(text, &valid), 0u);
        CHECK(!valid);
    }
}

void TestReservedSplit() {
    const CpuTopology host = Host16();

    const blackwall::ReservedCoreSplit none = blackwall::ReserveHostCores(host, 0);
    CHECK_EQ(none.guest.processors().size(), 16u);
    CHECK(none.reserved.empty());

    const blackwall::ReservedCoreSplit two = blackwall::ReserveHostCores(host, 2);
    CHECK_EQ(two.reserved.physical_core_count(), 2u);
    CHECK_EQ(two.reserved.processors().size(), 4u);
    CHECK_EQ(two.guest.physical_core_count(), 6u);
    CHECK_EQ(two.guest.processors().size(), 12u);
    // The reserved cores are the highest-ranked whole physical cores: cores 0
    // and 1, holding logical processors 0..3.
    std::set<uint32_t> reserved_indices;
    for (const auto& processor : two.reserved.processors()) {
        reserved_indices.insert(processor.index);
    }
    CHECK(reserved_indices == (std::set<uint32_t>{0, 1, 2, 3}));
    // The guest view never names a reserved processor.
    for (const auto& processor : two.guest.processors()) {
        CHECK(reserved_indices.count(processor.index) == 0u);
    }
    CHECK_EQ(two.guest.processors().size() + two.reserved.processors().size(), 16u);

    // More reserved cores than the host has takes the whole host.
    const blackwall::ReservedCoreSplit all = blackwall::ReserveHostCores(host, 99);
    CHECK(all.guest.empty());
    CHECK_EQ(all.reserved.processors().size(), 16u);
    CHECK_EQ(all.reserved.physical_core_count(), 8u);

    // Two cache complexes: the home CCD is reserved first.
    const CpuTopology dual = HostDualCcd();
    const blackwall::ReservedCoreSplit dual_split = blackwall::ReserveHostCores(dual, 2);
    CHECK_EQ(dual_split.reserved.physical_core_count(), 2u);
    for (const auto& processor : dual_split.reserved.processors()) CHECK_EQ(processor.ccd, 0u);
    CHECK_EQ(dual_split.guest.physical_core_count(), 14u);
}

void TestRoleClasses() {
    CHECK(blackwall::ClassifyThreadRole(ThreadRole::Render) == ThreadRoleClass::Render);
    CHECK(blackwall::ClassifyThreadRole(ThreadRole::Rhi) == ThreadRoleClass::Render);
    CHECK(blackwall::ClassifyThreadRole(ThreadRole::JobWorker) == ThreadRoleClass::Worker);
    CHECK(blackwall::ClassifyThreadRole(ThreadRole::AsyncIo) == ThreadRoleClass::System);
    CHECK(blackwall::ClassifyThreadRole(ThreadRole::Audio) == ThreadRoleClass::System);
    CHECK(blackwall::ClassifyThreadRole(ThreadRole::Background) == ThreadRoleClass::System);
    CHECK(std::string(blackwall::ThreadRoleClassName(ThreadRoleClass::Render)) == "render");
    CHECK(std::string(blackwall::ThreadRoleClassName(ThreadRoleClass::Worker)) == "worker");
    CHECK(std::string(blackwall::ThreadRoleClassName(ThreadRoleClass::System)) == "system");
}

void TestPlacementSets() {
    const CpuTopology host = Host16();
    const blackwall::ReservedCoreSplit split = blackwall::ReserveHostCores(host, 3);
    std::set<uint32_t> reserved;
    for (const auto& processor : split.reserved.processors()) reserved.insert(processor.index);
    CHECK_EQ(reserved.size(), 6u);

    PlacementPolicy policy;
    for (const uint32_t index : reserved) policy.reserved_processors.push_back(index);

    // Render (2), workers (4) and system (3): render and system fit in the six
    // reserved processors, so the workers take the ten guest-visible ones.
    const blackwall::PlacementPlan plan = blackwall::PlanThreadPlacement(
        host,
        {{ThreadRole::Render, 1},
         {ThreadRole::Rhi, 1},
         {ThreadRole::JobWorker, 4},
         {ThreadRole::AsyncIo, 1},
         {ThreadRole::Audio, 1},
         {ThreadRole::Background, 1}},
        policy);
    CHECK(plan.complete());
    CHECK_EQ(plan.placed, 9u);
    uint32_t render_on_reserved = 0;
    uint32_t system_on_reserved = 0;
    uint32_t workers_on_guest = 0;
    for (const ThreadPlacement& placement : plan.placements) {
        if (!placement.placed) continue;
        const bool on_reserved = reserved.count(placement.logical_processor) != 0u;
        switch (blackwall::ClassifyThreadRole(placement.role)) {
            case ThreadRoleClass::Render:
                CHECK(on_reserved);
                if (on_reserved) ++render_on_reserved;
                break;
            case ThreadRoleClass::Worker:
                // Workers stay off the reserved cores while guest cores are free.
                CHECK(!on_reserved);
                if (!on_reserved) ++workers_on_guest;
                break;
            case ThreadRoleClass::System:
                CHECK(on_reserved);
                if (on_reserved) ++system_on_reserved;
                break;
        }
    }
    CHECK_EQ(render_on_reserved, 2u);
    CHECK_EQ(system_on_reserved, 3u);
    CHECK_EQ(workers_on_guest, 4u);

    // One reserved core: render takes its primary thread, the system threads
    // use the sibling and then spill to the guest-visible processors, and the
    // workers never touch the reserved core.
    const blackwall::ReservedCoreSplit one = blackwall::ReserveHostCores(host, 1);
    std::set<uint32_t> one_reserved;
    for (const auto& processor : one.reserved.processors()) one_reserved.insert(processor.index);
    CHECK_EQ(one_reserved.size(), 2u);
    PlacementPolicy one_policy;
    for (const uint32_t index : one_reserved) one_policy.reserved_processors.push_back(index);
    const blackwall::PlacementPlan tight = blackwall::PlanThreadPlacement(
        host,
        {{ThreadRole::Render, 1},
         {ThreadRole::JobWorker, 3},
         {ThreadRole::AsyncIo, 1},
         {ThreadRole::Audio, 1}},
        one_policy);
    CHECK(tight.complete());
    bool tight_render_on_reserved = false;
    bool async_on_reserved = false;
    bool audio_on_reserved = true;
    for (const ThreadPlacement& placement : tight.placements) {
        if (!placement.placed) continue;
        const bool on_reserved = one_reserved.count(placement.logical_processor) != 0u;
        if (placement.role == ThreadRole::Render) tight_render_on_reserved = on_reserved;
        if (placement.role == ThreadRole::JobWorker) CHECK(!on_reserved);
        if (placement.role == ThreadRole::AsyncIo) async_on_reserved = on_reserved;
        if (placement.role == ThreadRole::Audio) audio_on_reserved = on_reserved;
    }
    CHECK(tight_render_on_reserved);
    CHECK(async_on_reserved);   // the reserved sibling
    CHECK(!audio_on_reserved);  // reserved set exhausted, spill to the guest set

    // With nothing reserved the policy field is inert.
    const blackwall::PlacementPlan plain = blackwall::PlanThreadPlacement(
        host, {{ThreadRole::Render, 1}, {ThreadRole::JobWorker, 2}});
    CHECK(plain.complete());
    CHECK_EQ(plain.placed, 3u);
}

void TestRemapWithReserved() {
    const CpuTopology host = Host16();
    const blackwall::ReservedCoreSplit two = blackwall::ReserveHostCores(host, 2);
    uint64_t reserved_mask = 0;
    for (const auto& processor : two.reserved.processors()) {
        reserved_mask |= 1ull << (processor.index & 63u);
    }
    uint64_t guest_mask = 0;
    for (const auto& processor : two.guest.processors()) {
        guest_mask |= 1ull << (processor.index & 63u);
    }
    CHECK_EQ(PopCount(reserved_mask), 4u);
    CHECK_EQ(PopCount(guest_mask), 12u);
    CHECK((reserved_mask & guest_mask) == 0);

    // A console mask of fourteen threads remaps onto the twelve guest-visible
    // host processors, never onto a reserved one, and says two were not placed.
    const blackwall::AffinityRemap wide = blackwall::RemapConsoleAffinity(two.guest, 0x3FFFull);
    CHECK_EQ(wide.requested, 14u);
    CHECK_EQ(wide.remapped, 12u);
    CHECK_EQ(PopCount(wide.mask), 12u);
    CHECK((wide.mask & reserved_mask) == 0);
    CHECK_EQ(wide.mask, guest_mask);
    CHECK(wide.note.find("not placed") != std::string::npos);

    // Six console threads fit on the six guest primary threads.
    const blackwall::AffinityRemap six = blackwall::RemapConsoleAffinity(two.guest, 0x3Full);
    CHECK_EQ(six.requested, 6u);
    CHECK_EQ(six.remapped, 6u);
    CHECK((six.mask & reserved_mask) == 0);

    // With no reservation the whole host membership is available.
    const blackwall::AffinityRemap whole = blackwall::RemapConsoleAffinity(host, 0x3FFFull);
    CHECK_EQ(whole.requested, 14u);
    CHECK_EQ(whole.remapped, 14u);

    // The service wires the reservation into both the remap and the placement.
    auto& service = blackwall::ThreadPlacementService::Instance();
    service.Configure(true, "", "2");
    service.SetTopologyForTest(host);
    CHECK_EQ(service.GuestTopology().processors().size(), 12u);
    const blackwall::AffinityRemap remap = service.Remap(0x3FFFull);
    CHECK_EQ(remap.requested, 14u);
    CHECK_EQ(remap.remapped, 12u);
    CHECK((remap.mask & reserved_mask) == 0);
    const blackwall::PlacementPlan plan =
        service.Plan({{ThreadRole::Render, 1}, {ThreadRole::JobWorker, 2}});
    CHECK(plan.complete());
    for (const ThreadPlacement& placement : plan.placements) {
        const bool on_reserved = (reserved_mask >> (placement.logical_processor & 63u)) & 1ull;
        if (placement.role == ThreadRole::Render) CHECK(on_reserved != 0);
        if (placement.role == ThreadRole::JobWorker) CHECK(on_reserved == 0);
    }
    CHECK(service.Summary().find("2 host core(s) reserved") != std::string::npos);

    // An unreadable reserved setting reserves nothing and says so.
    service.Configure(true, "", "many");
    service.SetTopologyForTest(host);
    CHECK_EQ(service.GuestTopology().processors().size(), 16u);
    CHECK(service.Summary().find("reserved-core setting could not be read") != std::string::npos);

    // Summary() loads the topology itself: the first call after Configure
    // reports the reserved count instead of zero.
    service.Configure(true, "", "1");
    CHECK(service.Summary().find("1 host core(s) reserved") != std::string::npos);

    service.Configure(false, "", "");
}

#if defined(_WIN32)

constexpr DWORD kProcessorRecordSize = static_cast<DWORD>(
    offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, Processor) + sizeof(PROCESSOR_RELATIONSHIP));

std::vector<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX> WalkExRecords(
    const std::vector<uint8_t>& bytes) {
    std::vector<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX> records;
    size_t offset = 0;
    while (offset + 8 <= bytes.size()) {
        DWORD record_size = 0;
        std::memcpy(&record_size, bytes.data() + offset + 4, sizeof(DWORD));
        CHECK(record_size >= 8u);
        CHECK(record_size % 8u == 0u);
        if (record_size < 8u || offset + record_size > bytes.size()) break;
        SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX record{};
        std::memcpy(&record, bytes.data() + offset,
                    std::min<size_t>(sizeof(record), record_size));
        CHECK(record.Size == record_size);
        records.push_back(record);
        offset += record_size;
    }
    CHECK_EQ(offset, bytes.size());
    return records;
}

std::vector<uint8_t> QueryEx(int32_t relationship, uint32_t* query_length) {
    uint32_t length = 0;
    CHECK_EQ(static_cast<int>(blackwall::hle::TestGetLogicalProcessorInformationEx(
                  relationship, nullptr, &length)),
             0);
    CHECK_EQ(GetLastError(), static_cast<DWORD>(ERROR_INSUFFICIENT_BUFFER));
    CHECK(length > 0u);
    std::vector<uint8_t> bytes(length);
    uint32_t filled = length;
    CHECK_EQ(static_cast<int>(blackwall::hle::TestGetLogicalProcessorInformationEx(
                  relationship, bytes.data(), &filled)),
             1);
    CHECK_EQ(filled, length);
    bytes.resize(filled);
    *query_length = length;
    return bytes;
}

void TestLegacyLpi() {
    uint32_t length = 0;
    CHECK_EQ(static_cast<int>(blackwall::hle::TestGetLogicalProcessorInformation(nullptr, &length)), 0);
    CHECK_EQ(GetLastError(), static_cast<DWORD>(ERROR_INSUFFICIENT_BUFFER));
    const uint32_t expected_records = 7u + 1u + 7u + 7u + 1u + 1u;
    CHECK_EQ(length, expected_records * sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION));
    std::vector<uint8_t> bytes(length);
    uint32_t filled = length;
    CHECK_EQ(static_cast<int>(blackwall::hle::TestGetLogicalProcessorInformation(bytes.data(), &filled)),
             1);
    CHECK_EQ(filled, length);
    std::vector<SYSTEM_LOGICAL_PROCESSOR_INFORMATION> records(expected_records);
    std::memcpy(records.data(), bytes.data(), bytes.size());
    uint32_t cores = 0;
    uint32_t numa = 0;
    uint32_t l1 = 0;
    uint32_t l2 = 0;
    uint32_t l3 = 0;
    uint32_t packages = 0;
    uint64_t covered = 0;
    for (const SYSTEM_LOGICAL_PROCESSOR_INFORMATION& record : records) {
        const uint64_t mask = static_cast<uint64_t>(record.ProcessorMask);
        switch (record.Relationship) {
            case RelationProcessorCore:
                ++cores;
                CHECK_EQ(PopCount(mask), 2u);
                CHECK(record.ProcessorCore.Flags == 1);
                CHECK((covered & mask) == 0);
                covered |= mask;
                break;
            case RelationNumaNode:
                ++numa;
                CHECK_EQ(mask, 0x3FFFull);
                CHECK_EQ(record.NumaNode.NodeNumber, 0u);
                break;
            case RelationCache:
                if (record.Cache.Level == 1) {
                    ++l1;
                    CHECK_EQ(record.Cache.Size, 32u * 1024u);
                    CHECK_EQ(PopCount(mask), 2u);
                } else if (record.Cache.Level == 2) {
                    ++l2;
                    CHECK_EQ(record.Cache.Size, 512u * 1024u);
                    CHECK_EQ(PopCount(mask), 2u);
                } else if (record.Cache.Level == 3) {
                    ++l3;
                    CHECK_EQ(record.Cache.Size, 8u * 1024u * 1024u);
                    CHECK_EQ(mask, 0x3FFFull);
                }
                break;
            case RelationProcessorPackage:
                ++packages;
                CHECK_EQ(mask, 0x3FFFull);
                break;
            default:
                CHECK(false);
                break;
        }
    }
    CHECK_EQ(cores, 7u);
    CHECK_EQ(numa, 1u);
    CHECK_EQ(l1, 7u);
    CHECK_EQ(l2, 7u);
    CHECK_EQ(l3, 1u);
    CHECK_EQ(packages, 1u);
    CHECK_EQ(covered, 0x3FFFull);
}

void TestExCoreRecords() {
    uint32_t length = 0;
    const std::vector<uint8_t> bytes =
        QueryEx(static_cast<int32_t>(RelationProcessorCore), &length);
    CHECK_EQ(length, 7u * kProcessorRecordSize);
    const auto records = WalkExRecords(bytes);
    CHECK_EQ(records.size(), 7u);
    uint64_t covered = 0;
    for (const auto& record : records) {
        CHECK_EQ(static_cast<int>(record.Relationship), static_cast<int>(RelationProcessorCore));
        CHECK_EQ(record.Size, kProcessorRecordSize);
        CHECK(record.Processor.Flags == LTP_PC_SMT);
        CHECK_EQ(record.Processor.GroupCount, 1u);
        CHECK_EQ(record.Processor.GroupMask[0].Group, 0u);
        const uint64_t mask = static_cast<uint64_t>(record.Processor.GroupMask[0].Mask);
        CHECK_EQ(PopCount(mask), 2u);
        CHECK((covered & mask) == 0);
        covered |= mask;
    }
    CHECK_EQ(covered, 0x3FFFull);
}

void TestExCacheRecords() {
    uint32_t length = 0;
    const std::vector<uint8_t> bytes = QueryEx(static_cast<int32_t>(RelationCache), &length);
    const auto records = WalkExRecords(bytes);
    CHECK_EQ(records.size(), 15u);
    uint32_t l1 = 0;
    uint32_t l2 = 0;
    uint32_t l3 = 0;
    for (const auto& record : records) {
        CHECK_EQ(static_cast<int>(record.Relationship), static_cast<int>(RelationCache));
        CHECK_EQ(record.Cache.GroupCount, 1u);
        const uint64_t mask = static_cast<uint64_t>(record.Cache.GroupMask.Mask);
        if (record.Cache.Level == 1) {
            ++l1;
            CHECK_EQ(record.Cache.CacheSize, 32u * 1024u);
            CHECK_EQ(PopCount(mask), 2u);
        } else if (record.Cache.Level == 2) {
            ++l2;
            CHECK_EQ(record.Cache.CacheSize, 512u * 1024u);
            CHECK_EQ(PopCount(mask), 2u);
        } else if (record.Cache.Level == 3) {
            ++l3;
            CHECK_EQ(record.Cache.CacheSize, 8u * 1024u * 1024u);
            CHECK_EQ(mask, 0x3FFFull);
        }
    }
    CHECK_EQ(l1, 7u);
    CHECK_EQ(l2, 7u);
    CHECK_EQ(l3, 1u);
}

void TestExGroupNumaPackageAll() {
    {
        uint32_t length = 0;
        const auto bytes = QueryEx(static_cast<int32_t>(RelationGroup), &length);
        const auto records = WalkExRecords(bytes);
        CHECK_EQ(records.size(), 1u);
        if (!records.empty()) {
            const auto& record = records.front();
            CHECK_EQ(static_cast<int>(record.Relationship), static_cast<int>(RelationGroup));
            CHECK_EQ(record.Group.MaximumGroupCount, 1u);
            CHECK_EQ(record.Group.ActiveGroupCount, 1u);
            CHECK(record.Group.GroupInfo[0].ActiveProcessorCount == 14);
            CHECK(record.Group.GroupInfo[0].MaximumProcessorCount == 14);
            CHECK_EQ(static_cast<uint64_t>(record.Group.GroupInfo[0].ActiveProcessorMask), 0x3FFFull);
        }
    }
    {
        uint32_t length = 0;
        const auto bytes = QueryEx(static_cast<int32_t>(RelationNumaNode), &length);
        const auto records = WalkExRecords(bytes);
        CHECK_EQ(records.size(), 1u);
        if (!records.empty()) {
            const auto& record = records.front();
            CHECK_EQ(static_cast<int>(record.Relationship), static_cast<int>(RelationNumaNode));
            CHECK_EQ(record.NumaNode.NodeNumber, 0u);
            CHECK_EQ(record.NumaNode.GroupCount, 1u);
            CHECK_EQ(static_cast<uint64_t>(record.NumaNode.GroupMask.Mask), 0x3FFFull);
        }
    }
    {
        uint32_t length = 0;
        const auto bytes = QueryEx(static_cast<int32_t>(RelationProcessorPackage), &length);
        const auto records = WalkExRecords(bytes);
        CHECK_EQ(records.size(), 1u);
        if (!records.empty()) {
            const auto& record = records.front();
            CHECK_EQ(static_cast<int>(record.Relationship),
                     static_cast<int>(RelationProcessorPackage));
            CHECK_EQ(record.Size, kProcessorRecordSize);
            CHECK_EQ(static_cast<uint64_t>(record.Processor.GroupMask[0].Mask), 0x3FFFull);
        }
    }
    {
        uint32_t length = 0;
        const auto bytes = QueryEx(static_cast<int32_t>(RelationAll), &length);
        const auto records = WalkExRecords(bytes);
        uint32_t cores = 0;
        uint32_t caches = 0;
        uint32_t groups = 0;
        uint32_t numa = 0;
        uint32_t packages = 0;
        uint32_t dies = 0;
        uint32_t modules = 0;
        for (const auto& record : records) {
            switch (record.Relationship) {
                case RelationProcessorCore: ++cores; break;
                case RelationCache: ++caches; break;
                case RelationGroup: ++groups; break;
                case RelationNumaNode: ++numa; break;
                case RelationProcessorPackage: ++packages; break;
                case RelationProcessorDie: ++dies; break;
                case RelationProcessorModule: ++modules; break;
                default: CHECK(false); break;
            }
        }
        CHECK_EQ(cores, 7u);
        CHECK_EQ(caches, 15u);
        CHECK_EQ(groups, 1u);
        CHECK_EQ(numa, 1u);
        CHECK_EQ(packages, 1u);
        CHECK_EQ(dies, 1u);
        CHECK_EQ(modules, 1u);
    }
    {
        uint8_t dummy[64] = {};
        uint32_t length = sizeof(dummy);
        CHECK_EQ(static_cast<int>(blackwall::hle::TestGetLogicalProcessorInformationEx(
                      99, dummy, &length)),
                 0);
        CHECK_EQ(GetLastError(), static_cast<DWORD>(ERROR_INVALID_PARAMETER));
    }
}

void TestHleCountsAndAffinity() {
    CHECK_EQ(blackwall::hle::TestGetActiveProcessorCount(0xFFFFu), 14u);
    CHECK_EQ(blackwall::hle::TestGetActiveProcessorCount(0u), 14u);
    CHECK_EQ(blackwall::hle::TestGetActiveProcessorCount(1u), 0u);
    CHECK_EQ(blackwall::hle::TestGetMaximumProcessorCount(0xFFFFu), 14u);
    CHECK_EQ(blackwall::hle::TestGetMaximumProcessorCount(0u), 14u);
    CHECK_EQ(blackwall::hle::TestGetMaximumProcessorCount(1u), 0u);
    CHECK_EQ(blackwall::hle::TestGetActiveProcessorGroupCount(), 1u);
    CHECK_EQ(blackwall::hle::TestGetMaximumProcessorGroupCount(), 1u);

    uint64_t process_mask = 0;
    uint64_t system_mask = 0;
    CHECK_EQ(static_cast<int>(blackwall::hle::TestGetProcessAffinityMask(&process_mask, &system_mask)),
             1);
    CHECK_EQ(process_mask, 0x3FFFull);
    CHECK_EQ(system_mask, 0x3FFFull);

    CHECK(blackwall::hle::TestGetCurrentProcessorNumber() < 14u);
    PROCESSOR_NUMBER number{};
    CHECK_EQ(static_cast<int>(blackwall::hle::TestGetCurrentProcessorNumberEx(&number)), 1);
    CHECK_EQ(number.Group, 0u);
    CHECK(number.Number < 14);
    CHECK_EQ(number.Reserved, 0u);
}

void TestHleSmtOffAndOverride() {
    blackwall::hle::SetGuestCpuTopologyForTest(7, 1, true);
    SYSTEM_INFO info{};
    blackwall::hle::TestGetSystemInfo(&info);
    CHECK_EQ(info.dwNumberOfProcessors, 7u);
    CHECK_EQ(static_cast<uint64_t>(info.dwActiveProcessorMask), 0x7Full);
    uint32_t length = 0;
    const auto bytes = QueryEx(static_cast<int32_t>(RelationProcessorCore), &length);
    CHECK_EQ(length, 7u * kProcessorRecordSize);
    const auto records = WalkExRecords(bytes);
    CHECK_EQ(records.size(), 7u);
    uint64_t covered = 0;
    for (const auto& record : records) {
        CHECK(record.Processor.Flags == 0);
        const uint64_t mask = static_cast<uint64_t>(record.Processor.GroupMask[0].Mask);
        CHECK_EQ(PopCount(mask), 1u);
        covered |= mask;
    }
    CHECK_EQ(covered, 0x7Full);
    CHECK_EQ(blackwall::hle::TestGetActiveProcessorCount(0xFFFFu), 7u);

    blackwall::hle::SetGuestCpuTopologyForTest(8, 2, true);
    SYSTEM_INFO full{};
    blackwall::hle::TestGetSystemInfo(&full);
    CHECK_EQ(full.dwNumberOfProcessors, 16u);
    CHECK_EQ(static_cast<uint64_t>(full.dwActiveProcessorMask), 0xFFFFull);
}

void TestHleDisabledPassesThrough() {
    blackwall::hle::SetGuestCpuTopologyForTest(7, 2, false);
    SYSTEM_INFO hooked{};
    blackwall::hle::TestGetSystemInfo(&hooked);
    SYSTEM_INFO host{};
    ::GetSystemInfo(&host);
    CHECK_EQ(hooked.dwNumberOfProcessors, host.dwNumberOfProcessors);
    CHECK_EQ(static_cast<uint64_t>(hooked.dwActiveProcessorMask),
             static_cast<uint64_t>(host.dwActiveProcessorMask));

    uint64_t process_mask = 0;
    uint64_t system_mask = 0;
    CHECK_EQ(static_cast<int>(blackwall::hle::TestGetProcessAffinityMask(&process_mask, &system_mask)),
             1);
    DWORD_PTR host_process = 0;
    DWORD_PTR host_system = 0;
    CHECK(::GetProcessAffinityMask(::GetCurrentProcess(), &host_process, &host_system) != FALSE);
    CHECK_EQ(process_mask, static_cast<uint64_t>(host_process));
    CHECK_EQ(system_mask, static_cast<uint64_t>(host_system));
    CHECK_EQ(blackwall::hle::TestGetActiveProcessorGroupCount(),
             static_cast<uint32_t>(::GetActiveProcessorGroupCount()));
}

void TestHleHooks() {
    for (const char* symbol : {"GetSystemInfo", "GetNativeSystemInfo",
                               "GetLogicalProcessorInformation",
                               "GetLogicalProcessorInformationEx", "GetActiveProcessorCount",
                               "GetMaximumProcessorCount", "GetActiveProcessorGroupCount",
                               "GetMaximumProcessorGroupCount", "GetProcessAffinityMask",
                               "GetCurrentProcessorNumber", "GetCurrentProcessorNumberEx"}) {
        CHECK(blackwall::hle::LookupOverride("kernel32.dll", symbol, false, 0) != nullptr);
    }

    blackwall::hle::SetGuestCpuTopologyForTest(7, 2, true);
    SYSTEM_INFO info{};
    blackwall::hle::TestGetSystemInfo(&info);
    CHECK_EQ(info.dwNumberOfProcessors, 14u);
    CHECK_EQ(static_cast<uint64_t>(info.dwActiveProcessorMask), 0x3FFFull);
    CHECK(info.dwPageSize > 0u);
    SYSTEM_INFO native{};
    blackwall::hle::TestGetNativeSystemInfo(&native);
    CHECK_EQ(native.dwNumberOfProcessors, 14u);
    CHECK_EQ(static_cast<uint64_t>(native.dwActiveProcessorMask), 0x3FFFull);

    TestLegacyLpi();
    TestExCoreRecords();
    TestExCacheRecords();
    TestExGroupNumaPackageAll();
    TestHleCountsAndAffinity();
    TestHleSmtOffAndOverride();
    // The pass-through checks run last, with the hooks disabled.
    TestHleDisabledPassesThrough();
}

void TestI1014AffinityPreviousMaskAcrossThreads() {
    using blackwall::ThreadPlacementService;
    using blackwall::hle::TestSetThreadAffinityMask;
    blackwall::hle::SetGuestCpuTopologyForTest(7, 2, true);
    blackwall::hle::SetThreadPlacementEnabled(true, "");
    ThreadPlacementService::Instance().Configure(true, "");

    std::atomic<bool> done{false};
    std::thread worker([&done] {
        while (!done.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
    });
    void* worker_handle = worker.native_handle();
    // The guest topology is 7 cores with 2 threads, so the default console
    // mask is 0x3FFF. Both 0x1 and 0x3 map onto at least the first host
    // processor, so the remap applies even on a one-processor runner.
    const uint64_t default_mask = 0x3FFFull;
    CHECK_EQ(TestSetThreadAffinityMask(worker_handle, 0x1ull), default_mask);

    // A different calling thread sets the same target thread. The prior mask
    // returned has to be the target thread's 0x1, not the caller's own state.
    uint64_t caller_previous = 0;
    std::thread caller([&] {
        caller_previous = TestSetThreadAffinityMask(worker_handle, 0x3ull);
    });
    caller.join();
    CHECK_EQ(caller_previous, 0x1ull);

    // Back on the first calling thread, the target's prior mask is now 0x3.
    CHECK_EQ(TestSetThreadAffinityMask(worker_handle, 0x1ull), 0x3ull);

    done.store(true, std::memory_order_release);
    worker.join();
    blackwall::hle::SetThreadPlacementEnabled(false, "");
    CHECK(!ThreadPlacementService::Instance().enabled());
}

#endif  // _WIN32

}  // namespace

int main() {
    TestConsoleShape();
    TestSwitchOverride();
    TestReservedCoreParsing();
    TestReservedSplit();
    TestRoleClasses();
    TestPlacementSets();
    TestRemapWithReserved();
#if defined(_WIN32)
    TestHleHooks();
    TestI1014AffinityPreviousMaskAcrossThreads();
#endif

    if (g_failures == 0) {
        std::cout << "[test_guest_cpu_topology] all checks passed\n";
        return 0;
    }
    std::cerr << "[test_guest_cpu_topology] " << g_failures << " check(s) failed\n";
    return 1;
}
