#pragma once

#include <filesystem>
#include <string_view>

namespace p5s::core {

enum class LogLevel {
    Debug,
    Info,
    Warn,
    Error
};

class Logger {
public:
    static void Initialize(const std::filesystem::path& logFilePath, bool enabled);
    static void Shutdown();
    static void Log(LogLevel level, std::string_view message);
};

void LogDebug(const char* fmt, ...);
void LogInfo(const char* fmt, ...);
void LogWarn(const char* fmt, ...);
void LogError(const char* fmt, ...);

} // namespace p5s::core
