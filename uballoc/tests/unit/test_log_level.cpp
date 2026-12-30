// SPDX-License-Identifier: Apache-2.0

#include <uballoc/log.hpp>

int main() {
    using uballoc::LogLevel;
    const struct {
        const char* value;
        LogLevel expected;
    } cases[] = {
        {"0", LogLevel::Off},
        {"003", LogLevel::Info},
        {"6", LogLevel::Ubse},
        {"WaRn", LogLevel::Warn},
        {"7", LogLevel::Error},
        {"3x", LogLevel::Error},
        {"-0", LogLevel::Error},
        {"4294967296", LogLevel::Error},
        {"4294967302", LogLevel::Error},
    };

    for (const auto& test : cases) {
        if (setenv("UBALLOC_LOG_LEVEL", test.value, 1) != 0 ||
            uballoc::log::parse_env_level() != test.expected) {
            std::fprintf(stderr, "Unexpected log level for '%s'\n", test.value);
            return 1;
        }
    }
    return 0;
}
