#include <blackwall/version.hpp>

#include <cstdio>
#include <cstring>

int main() {
    // Version constants are defined and consistent.
    if (blackwall::Version::major != 0) return 1;
    if (blackwall::Version::minor != 1) return 1;
    if (blackwall::Version::patch != 0) return 1;
    if (std::strcmp(blackwall::Version::string, "0.1.0") != 0) return 1;

    std::printf("version %d.%d.%d OK\n",
                blackwall::Version::major,
                blackwall::Version::minor,
                blackwall::Version::patch);
    return 0;
}
