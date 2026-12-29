#pragma once

#include <cstdio>
#include <ctime>
#include <string>

namespace mr {

inline void logLine(const std::string& message) {
    std::time_t now = std::time(nullptr);
    std::tm parts{};
    localtime_r(&now, &parts);
    char stamp[32];
    std::strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M:%S", &parts);
    std::fprintf(stderr, "%s  %s\n", stamp, message.c_str());
}

}  // namespace mr
