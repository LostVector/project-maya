#pragma once

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>
#include <string>

namespace maya::ds4::expert_server {

// Reads MAYA_DS4_EXPERT_SERVER_<X>. The names from before the rename still work until configs move over:
// MAYA_DS4_USB4_<X> for the decode link (PEER, PORT, MAP, TIMEOUT_US), MAYA_DS4_USB4_WORKER_PINNED_IO
// for PINNED_IO, and MAYA_DS4_EVO_<X> for the rest. Each old name in use is reported once.
inline const char* env(const char* name) {
    if (const char* value = std::getenv(name)) return value;
    static constexpr char prefix[] = "MAYA_DS4_EXPERT_SERVER_";
    if (std::strncmp(name, prefix, sizeof(prefix) - 1) != 0) return nullptr;
    const std::string rest = name + sizeof(prefix) - 1;
    const bool decode_link = rest == "PEER" || rest == "PORT" || rest == "MAP" || rest == "TIMEOUT_US";
    const std::string legacy = rest == "PINNED_IO" ? "MAYA_DS4_USB4_WORKER_PINNED_IO" :
        (decode_link ? "MAYA_DS4_USB4_" : "MAYA_DS4_EVO_") + rest;
    const char* value = std::getenv(legacy.c_str());
    if (value) {
        static std::mutex mutex;
        static std::set<std::string> reported;
        const std::lock_guard lock(mutex);
        if (reported.insert(legacy).second)
            std::fprintf(stderr, "ds4: %s is deprecated; use %s\n", legacy.c_str(), name);
    }
    return value;
}

}  // namespace maya::ds4::expert_server
