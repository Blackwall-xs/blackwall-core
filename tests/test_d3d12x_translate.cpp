// The translation layer's own evidence. No device is created: every rule of the
// E2, E3 and E4 findings and the V1 DXIL contract is a decision over plain
// values, so the acceptance criteria of N3 are checked here without a GPU.

#include "blackwall/gpu/d3d12x_translate.h"

#include "sx_check.h"

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace {

using namespace blackwall::gpu::d3d12x;

bool HasDiagnosticContaining(const std::vector<std::string>& diagnostics, const std::string& needle) {
    for (const std::string& line : diagnostics) {
        if (line.find(needle) != std::string::npos) return true;
    }
    return false;
}

// --- 1. Role maps ---------------------------------------------------------

void TestDeviceRoleMapFollowsAnchors() {
    // The four anchors of E2 section 3, measured three positions later than the
    // public declaration order. Nothing else says where a role sits.
    const std::vector<RoleAnchor<DeviceRole>> anchors = {
        {DeviceRole::GetNodeCount, 10},
        {DeviceRole::CheckFeatureSupport, 12},
        {DeviceRole::GetDescriptorHandleIncrementSize, 14},
        {DeviceRole::CreateCommandQueue, 19},
    };
    const RoleMap<DeviceRole> map = ResolveDeviceRoles(anchors);
    SX_REQUIRE(map.complete());
    SX_REQUIRE(map.findings.empty());
    SX_REQUIRE(map.trailing_segment_unconfirmed);
    SX_REQUIRE(map.SlotOf(DeviceRole::Release).value() == 5);
    SX_REQUIRE(map.SlotOf(DeviceRole::GetNodeCount).value() == 10);
    SX_REQUIRE(map.SlotOf(DeviceRole::CheckFeatureSupport).value() == 12);
    SX_REQUIRE(map.SlotOf(DeviceRole::CreateCommandQueue).value() == 19);
    // A trailing role is derived from the last confirmed offset, and the map
    // says so instead of pretending it was measured.
    SX_REQUIRE(map.SlotOf(DeviceRole::ConsoleWaitFrameEvent).has_value());
    SX_REQUIRE(map.MaxSlot() >= map.SlotOf(DeviceRole::ConsoleWaitFrameEvent).value());
}

void TestDeviceRoleMapReportsASegmentThatDisagrees() {
    // Two console methods sit between CheckFeatureSupport and
    // CreateCommandQueue. The anchors show it; the interior cannot be named.
    const std::vector<RoleAnchor<DeviceRole>> anchors = {
        {DeviceRole::GetNodeCount, 7},
        {DeviceRole::CheckFeatureSupport, 9},
        {DeviceRole::CreateCommandQueue, 18},
    };
    const RoleMap<DeviceRole> map = ResolveDeviceRoles(anchors);
    SX_REQUIRE(!map.complete());
    SX_REQUIRE(map.findings.size() == 1);
    SX_REQUIRE(map.findings[0].find("positions") != std::string::npos);
    // Six roles sit between the two anchors in the baseline: they stay open.
    SX_REQUIRE(map.unresolved.size() == 6);
    bool removed_left_unresolved = false;
    for (const DeviceRole role : map.unresolved) {
        if (role == DeviceRole::GetDeviceRemovedReason) removed_left_unresolved = true;
    }
    SX_REQUIRE(removed_left_unresolved);
    SX_REQUIRE(map.SlotOf(DeviceRole::GetAdapterLuid).value() == 8);
    SX_REQUIRE(map.SlotOf(DeviceRole::CreateCommandQueue).value() == 18);
    SX_REQUIRE(!map.SlotOf(DeviceRole::GetDeviceRemovedReason).has_value());
}

void TestDeviceRoleMapRejectsWeakAnchors() {
    // A role without an unambiguous call shape cannot place anything, and two
    // reports of the same anchor are a defect, not a second opinion.
    const std::vector<RoleAnchor<DeviceRole>> anchors = {
        {DeviceRole::AddRef, 1},
        {DeviceRole::GetNodeCount, 7},
        {DeviceRole::GetNodeCount, 70},
    };
    const RoleMap<DeviceRole> map = ResolveDeviceRoles(anchors);
    SX_REQUIRE(!map.complete());
    SX_REQUIRE(map.findings.size() == 2);
    SX_REQUIRE(map.SlotOf(DeviceRole::GetNodeCount).value() == 7);
}

void TestDeviceRoleMapWithoutAnchorsResolvesNothing() {
    const RoleMap<DeviceRole> map = ResolveDeviceRoles({});
    SX_REQUIRE(!map.complete());
    SX_REQUIRE(map.resolved.empty());
    SX_REQUIRE(map.unresolved.size() == DeviceRoleBaseline().size());
    SX_REQUIRE(map.findings.size() == 1);
}

void TestDeviceRoleMapReportsAnAnchorBelowTheBaseline() {
    // The table answers the first anchor before the baseline order leaves room
    // for it: the roles in front of it are unknown, and the ones behind it are
    // not derived from a negative offset.
    const std::vector<RoleAnchor<DeviceRole>> anchors = {{DeviceRole::GetNodeCount, 3}};
    const RoleMap<DeviceRole> map = ResolveDeviceRoles(anchors);
    SX_REQUIRE(!map.complete());
    SX_REQUIRE(map.SlotOf(DeviceRole::GetNodeCount).value() == 3);
    SX_REQUIRE(!map.SlotOf(DeviceRole::Release).has_value());
    SX_REQUIRE(map.unresolved.size() == DeviceRoleBaseline().size() - 1);
}

void TestQueueRoleMap() {
    const std::vector<RoleAnchor<QueueRole>> anchors = {
        {QueueRole::ExecuteCommandLists, 10},
        {QueueRole::Signal, 14},
        {QueueRole::GetTimestampFrequency, 16},
        {QueueRole::GetDesc, 18},
    };
    const RoleMap<QueueRole> map = ResolveQueueRoles(anchors);
    SX_REQUIRE(map.complete());
    SX_REQUIRE(map.SlotOf(QueueRole::PresentX).value() == 21);
    SX_REQUIRE(map.SlotOf(QueueRole::SignalX).value() == 20);
    // The console variants are past every anchor, so they are the roles the map
    // is least sure of, and it says so.
    SX_REQUIRE(map.trailing_segment_unconfirmed);
}

void TestEveryRoleHasAName() {
    for (const DeviceRole role : DeviceRoleBaseline()) {
        SX_REQUIRE(DeviceRoleName(role) != "UnknownDeviceRole");
    }
    for (const QueueRole role : QueueRoleBaseline()) {
        SX_REQUIRE(QueueRoleName(role) != "UnknownQueueRole");
    }
}

}  // namespace

int main() {
    TestDeviceRoleMapFollowsAnchors();
    TestDeviceRoleMapReportsASegmentThatDisagrees();
    TestDeviceRoleMapRejectsWeakAnchors();
    TestDeviceRoleMapWithoutAnchorsResolvesNothing();
    TestDeviceRoleMapReportsAnAnchorBelowTheBaseline();
    TestQueueRoleMap();
    TestEveryRoleHasAName();

    std::printf("test_d3d12x_translate: all checks passed\n");
    return 0;
}
