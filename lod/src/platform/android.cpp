#include "bedrock_lod/platform_android.hpp"

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <fstream>
#include <string>
#include <thread>

#if defined(__ANDROID__)
#include <android/log.h>
#include <dlfcn.h>
#include <link.h>
#include <sys/system_properties.h>
#elif defined(__linux__)
#include <dlfcn.h>
#endif

namespace bedrock_lod::platform {

void log(LogLevel level, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
#if defined(__ANDROID__)
    int prio = ANDROID_LOG_INFO;
    switch (level) {
        case LogLevel::Debug: prio = ANDROID_LOG_DEBUG; break;
        case LogLevel::Info:  prio = ANDROID_LOG_INFO;  break;
        case LogLevel::Warn:  prio = ANDROID_LOG_WARN;  break;
        case LogLevel::Error: prio = ANDROID_LOG_ERROR; break;
    }
    __android_log_vprint(prio, "BedrockLOD", fmt, args);
#else
    const char* tag = "INFO";
    switch (level) {
        case LogLevel::Debug: tag = "DEBUG"; break;
        case LogLevel::Info:  tag = "INFO";  break;
        case LogLevel::Warn:  tag = "WARN";  break;
        case LogLevel::Error: tag = "ERROR"; break;
    }
    std::fprintf(stderr, "[BedrockLOD][%s] ", tag);
    std::vfprintf(stderr, fmt, args);
    std::fputc('\n', stderr);
#endif
    va_end(args);
}

uint64_t totalSystemMemoryMB() {
    std::ifstream meminfo("/proc/meminfo");
    if (!meminfo.is_open()) {
        return 4096;
    }
    std::string key;
    uint64_t valueKb = 0;
    std::string unit;
    while (meminfo >> key >> valueKb >> unit) {
        if (key == "MemTotal:") {
            return valueKb / 1024ULL;
        }
    }
    return 4096;
}

uint64_t recommendedCacheBudgetMB() {
    const uint64_t ramMB = totalSystemMemoryMB();
    const uint64_t tenPercent = ramMB / 10ULL;
    return std::clamp<uint64_t>(tenPercent, 32ULL, 256ULL);
}

int recommendedWorkerThreads() {
    const unsigned int hw = std::thread::hardware_concurrency();
    if (hw <= 2) return 1;
    // Leave big cores free for RenderDragon & game tick on mobile SoCs (big.LITTLE).
    return static_cast<int>(std::clamp<unsigned int>(hw / 4U, 1U, 4U));
}

double nowMs() {
    using clock = std::chrono::steady_clock;
    const auto now = clock::now().time_since_epoch();
    return std::chrono::duration<double, std::milli>(now).count();
}

bool isLibraryLoaded(const char* soName) {
#if defined(__ANDROID__) || defined(__linux__)
    void* handle = dlopen(soName, RTLD_NOLOAD | RTLD_LAZY);
    if (handle) {
        dlclose(handle);
        return true;
    }
#else
    (void)soName;
#endif
    return false;
}

std::string detectMinecraftVersionHint() {
#if defined(__ANDROID__)
    struct SearchCtx {
        std::string path;
    } ctx;
    dl_iterate_phdr(
        [](struct dl_phdr_info* info, size_t, void* data) -> int {
            if (info->dlpi_name && std::string(info->dlpi_name).find("libminecraftpe.so") != std::string::npos) {
                static_cast<SearchCtx*>(data)->path = info->dlpi_name;
                return 1;
            }
            return 0;
        },
        &ctx);
    if (!ctx.path.empty()) {
        return ctx.path;
    }
#endif
    return "unknown";
}

} // namespace bedrock_lod::platform
