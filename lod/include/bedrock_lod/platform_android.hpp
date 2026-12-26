#pragma once

#include <cstdint>
#include <string>

namespace bedrock_lod::platform {

enum class LogLevel {
    Debug = 0,
    Info  = 1,
    Warn  = 2,
    Error = 3
};

void log(LogLevel level, const char* fmt, ...);

/// Detects total device RAM in megabytes via /proc/meminfo on Android/Linux.
uint64_t totalSystemMemoryMB();

/// Recommends a safe LOD cache memory budget (10% of RAM, clamped to 32..256 MB).
uint64_t recommendedCacheBudgetMB();

/// Detects online CPU core count and returns a mobile-safe background worker count (1..4).
int recommendedWorkerThreads();

/// Reads current monotonic timestamp in milliseconds.
double nowMs();

/// Attempts to locate a loaded shared library base path or symbol (dlopen/dlsym).
bool isLibraryLoaded(const char* soName);

/// Resolves a readable identifier string for the running Minecraft APK/libminecraftpe.so if available.
std::string detectMinecraftVersionHint();

} // namespace bedrock_lod::platform
