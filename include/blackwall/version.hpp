#pragma once

#include <cstdint>

namespace blackwall {

// Version of the Blackwall core runner. Kept in one place so the CLI,
// the version test, and any status reporting all read the same numbers.
struct Version {
    static constexpr int major = 0;
    static constexpr int minor = 1;
    static constexpr int patch = 0;
    static constexpr const char* string = "0.1.0";
};

}  // namespace blackwall
