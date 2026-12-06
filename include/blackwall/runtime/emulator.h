// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <string>

#include "blackwall/core/config.h"
#include "blackwall/core/status.h"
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

private:
    EmulatorConfig config_;
    DllRedirectionTable redirects_;
};

}  // namespace blackwall
