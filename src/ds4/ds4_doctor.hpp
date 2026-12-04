#pragma once

#include <cerrno>
#include <cstdio>
#include <string>
#include <vector>

#if defined(MAYA_DS4_DOCTOR_AVAILABLE)
#include "ds4_doctor_script.hpp"
#include <spawn.h>
#include <sys/wait.h>
extern char** environ;
#endif

namespace maya::ds4 {

// The launcher and native CLI use one policy. The Linux binary carries the Python source so it
// can report without a working source checkout, a model, or a GPU context.
inline int host_doctor(std::vector<std::string> options, bool startup = false) {
#if defined(MAYA_DS4_DOCTOR_AVAILABLE)
    std::vector<std::string> command{"python3", "-I", "-c", doctor_script, "--backend",
#ifdef MAYA_USE_HIP
                                     "hip"
#else
                                     "cuda"
#endif
    };
    if (startup) command.emplace_back("--startup");
    else {
        command.emplace_back("--repository");
        command.emplace_back(doctor_repository);
    }
    command.insert(command.end(), options.begin(), options.end());
    std::vector<char*> argv;
    for (auto& part : command) argv.push_back(part.data());
    argv.push_back(nullptr);

    pid_t pid;
    const int error = posix_spawnp(&pid, argv.front(), nullptr, nullptr, argv.data(), environ);
    if (error != 0) {
        std::fprintf(stderr, "ds4 doctor WARN [runtime] Python 3 is unavailable (spawn error %d)\n", error);
        return startup ? 0 : 2;
    }
    int status = 0;
    pid_t waited;
    do {
        waited = waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    return waited == pid && WIFEXITED(status) ? WEXITSTATUS(status) : 2;
#else
    (void) options;
    if (!startup) std::puts("ds4 doctor: host-memory and KFD checks apply to Linux HIP");
    return 0;
#endif
}

} // namespace maya::ds4
