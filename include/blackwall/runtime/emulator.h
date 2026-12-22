// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <memory>
#include <string>

#include "blackwall/core/config.h"
#include "blackwall/core/status.h"
#include "blackwall/kernel/xmem_mapping.h"
#include "blackwall/loader/game_config.h"
#include "blackwall/loader/import_router.h"
#include "blackwall/loader/package_vfs.h"
#include "blackwall/loader/pe_loader.h"
#include "blackwall/runtime/boot_report.h"
#include "blackwall/runtime/readiness_gate.h"
#include "blackwall/runtime/virtual_drive.h"

namespace blackwall {

// Issue #621: what the last BootPackage call did with the package drive letter,
// so a test can assert the collision and the chosen letter and the future boot
// report (issue #569) can carry both fields.
struct PackageDriveBootRecord {
    char requested = 0;
    char chosen = 0;
    bool collision = false;
    bool mapped = false;
    vfs::PackageDriveStatus requested_status = vfs::PackageDriveStatus::InvalidLetter;
    vfs::PackageDriveStatus chosen_status = vfs::PackageDriveStatus::InvalidLetter;
    // The letter BLACKWALL_PACKAGE_DRIVE carried when the boot published it
    // (the chosen letter after a fallback), read back from the environment; 0
    // when no letter was mapped and nothing was published.
    char published = 0;
};

struct PackageInspectionReport {
    GameConfig config;
    PeImageInfo main_pe;
    std::string executable_path;
};

class Emulator {
public:
    explicit Emulator(EmulatorConfig config = {});

    Status InspectPackage(const std::string& package_dir, PackageInspectionReport& out_report) const;
    Status BootPackage(const std::string& package_dir);

    // The N4 mapping engine is only built when EmulatorConfig::enable_xmem_mapping
    // is set (--xmem-mapping). Without it this is null and nothing of the engine
    // exists in the process.
    const XMemRuntime* XMem() const noexcept { return xmem_; }

    // N6: the pipeline readiness gate, only built when
    // EmulatorConfig::enable_readiness_gate is set (--readiness-gate). V4 reads
    // the state and the counters from here; there is no second copy of either.
    // Null while the switch is off.
    const ReadinessGate* Readiness() const noexcept { return readiness_.get(); }

    // The same gate for the code that builds the pipeline (N3/V1): it drives
    // cold -> compiling -> ready, or faulted with the subsystem that failed.
    // Input is offered through this gate and nowhere else. Null while the
    // switch is off.
    ReadinessGate* Readiness() noexcept { return readiness_.get(); }

    // Issue #563: what the last BootPackage resolved and what the loader
    // reported for it, so a test can assert that the boot-mode switches took
    // effect instead of only that they were published. Reset at the start of
    // every BootPackage call.
    const BootModeSettings& LastBootMode() const noexcept { return last_boot_mode_; }
    size_t LastBootTlsSlot0SitesPatched() const noexcept { return last_boot_tls_slot0_sites_; }
    ImportRoutingSummary LastBootRoutingSummary() const noexcept { return last_boot_routing_; }
    const PackageDriveBootRecord& LastBootPackageDrive() const noexcept {
        return last_boot_package_drive_;
    }
    // Issue #588: whether the last BootPackage call resolved safe mode on.
    // Reset at the start of every BootPackage call.
    bool LastBootSafeMode() const noexcept { return last_boot_safe_mode_; }

    // Issue #569: the report of the last BootPackage call and whether writing
    // it succeeded. LastBootReportStatus() is not ok when a report path was
    // given and the document could not be written; the boot result itself is
    // carried by the BootPackage return value and is never replaced by it.
    const runtime::BootReport& LastBootReport() const noexcept { return last_boot_report_; }
    const Status& LastBootReportStatus() const noexcept { return last_boot_report_status_; }

private:
    EmulatorConfig config_;
    DllRedirectionTable redirects_;
    // Issue #1014: the N4 mapping engine is the process-wide SharedXMemRuntime,
    // so the runner and the shims that link the same static library observe one
    // mapping plan, router and metrics block. Null while the switch is off.
    XMemRuntime* xmem_ = nullptr;
    std::unique_ptr<ReadinessGate> readiness_;
    BootModeSettings last_boot_mode_{};
    size_t last_boot_tls_slot0_sites_ = 0;
    ImportRoutingSummary last_boot_routing_{};
    PackageDriveBootRecord last_boot_package_drive_{};
    bool last_boot_safe_mode_ = false;
    runtime::BootReport last_boot_report_{};
    Status last_boot_report_status_ = Status::Ok();
};

}  // namespace blackwall
