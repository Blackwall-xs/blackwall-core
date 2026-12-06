// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <memory>
#include <string>

#include "blackwall/core/config.h"
#include "blackwall/core/status.h"
#include "blackwall/kernel/xmem_mapping.h"
#include "blackwall/loader/game_config.h"
#include "blackwall/loader/package_vfs.h"
#include "blackwall/loader/pe_loader.h"

namespace blackwall {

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
    const XMemRuntime* XMem() const noexcept { return xmem_.get(); }

private:
    EmulatorConfig config_;
    DllRedirectionTable redirects_;
    std::unique_ptr<XMemRuntime> xmem_;
};

}  // namespace blackwall
