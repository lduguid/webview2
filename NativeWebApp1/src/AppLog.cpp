#include "AppLog.h"

#include <Windows.h>

#include <chrono>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>

namespace {

std::mutex g_mutex;
std::wstring g_logPath;
bool g_initialized = false;

std::string CurrentTimestamp() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    const auto ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;

    std::tm localTime{};
    localtime_s(&localTime, &t);

    std::ostringstream ss;
    ss << std::put_time(&localTime, "%Y-%m-%d %H:%M:%S") << '.' << std::setfill('0') << std::setw(3) << ms;
    return ss.str();
}

std::string SanitizeForSingleLine(std::string text) {
    for (char& c : text) {
        if (c == '\r' || c == '\n' || c == '\t') {
            c = ' ';
        }
    }
    return text;
}

void WriteLine(const char* level, const char* category, const std::string& message) {
    const std::string line =
        "[" + CurrentTimestamp() + "] [" + level + "] [" + category + "] " + SanitizeForSingleLine(message);

    OutputDebugStringA((line + "\n").c_str());

    if (!g_initialized || g_logPath.empty()) {
        return;
    }

    std::ofstream out(g_logPath, std::ios::out | std::ios::app);
    if (!out) {
        return;
    }
    out << line << '\n';
}

std::string WideToUtf8(const std::wstring& text) {
    if (text.empty()) {
        return {};
    }
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), out.data(), size, nullptr, nullptr);
    return out;
}

} // namespace

namespace AppLog {

void Initialize() {
    std::lock_guard lock(g_mutex);
    if (g_initialized) {
        return;
    }

    wchar_t modulePath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, modulePath, MAX_PATH);
    std::wstring path = modulePath;
    const size_t slash = path.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        path.resize(slash + 1);
    }
    path += L"NativeWebApp1.log";
    g_logPath = path;
    g_initialized = true;

    WriteLine("INFO", "AppLog", "Logging initialized");
    WriteLine("INFO", "AppLog", "Log file: " + WideToUtf8(g_logPath));
}

void Shutdown() {
    std::lock_guard lock(g_mutex);
    if (!g_initialized) {
        return;
    }
    WriteLine("INFO", "AppLog", "Logging shutdown");
    g_initialized = false;
}

void Info(const char* category, const std::string& message) {
    std::lock_guard lock(g_mutex);
    WriteLine("INFO", category, message);
}

void Warn(const char* category, const std::string& message) {
    std::lock_guard lock(g_mutex);
    WriteLine("WARN", category, message);
}

void Error(const char* category, const std::string& message) {
    std::lock_guard lock(g_mutex);
    WriteLine("ERROR", category, message);
}

std::wstring FilePath() {
    std::lock_guard lock(g_mutex);
    return g_logPath;
}

} // namespace AppLog
