#include "core/logger.hpp"

#include <windows.h>
#include <cstdarg>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <vector>

namespace p5s::core {

namespace {

std::mutex g_logMutex;
std::ofstream g_logFile;
bool g_logEnabled = false;

const char* LevelToString(LogLevel level) {
    switch (level) {
        case LogLevel::Debug: return "DEBUG";
        case LogLevel::Info:  return "INFO ";
        case LogLevel::Warn:  return "WARN ";
        case LogLevel::Error: return "ERROR";
    }
    return "INFO ";
}

void LogV(LogLevel level, const char* fmt, va_list args) {
    if (!g_logEnabled) {
        return;
    }

    va_list argsCopy;
    va_copy(argsCopy, args);
    const int required = std::vsnprintf(nullptr, 0, fmt, argsCopy);
    va_end(argsCopy);
    if (required <= 0) {
        return;
    }

    std::vector<char> buffer(static_cast<size_t>(required) + 1);
    std::vsnprintf(buffer.data(), buffer.size(), fmt, args);

    Logger::Log(level, std::string_view(buffer.data(), static_cast<size_t>(required)));
}

} // namespace

void Logger::Initialize(const std::filesystem::path& logFilePath, bool enabled) {
    std::lock_guard<std::mutex> lock(g_logMutex);
    g_logEnabled = enabled;
    if (!enabled) {
        return;
    }

    g_logFile.open(logFilePath, std::ios::out | std::ios::trunc);
}

void Logger::Shutdown() {
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_logFile.is_open()) {
        g_logFile.flush();
        g_logFile.close();
    }
    g_logEnabled = false;
}

void Logger::Log(LogLevel level, std::string_view message) {
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (!g_logEnabled) {
        return;
    }

    SYSTEMTIME st = {};
    GetLocalTime(&st);

    char prefix[64];
    std::snprintf(
        prefix,
        sizeof(prefix),
        "[%02u:%02u:%02u.%03u] [%s] ",
        st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
        LevelToString(level)
    );

    if (g_logFile.is_open()) {
        g_logFile << prefix << message << '\n';
        g_logFile.flush();
    }

    OutputDebugStringA(prefix);
    OutputDebugStringA(std::string(message).c_str());
    OutputDebugStringA("\n");
}

void LogDebug(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    LogV(LogLevel::Debug, fmt, args);
    va_end(args);
}

void LogInfo(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    LogV(LogLevel::Info, fmt, args);
    va_end(args);
}

void LogWarn(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    LogV(LogLevel::Warn, fmt, args);
    va_end(args);
}

void LogError(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    LogV(LogLevel::Error, fmt, args);
    va_end(args);
}

} // namespace p5s::core
