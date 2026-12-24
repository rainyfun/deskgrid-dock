#include "app/logger.h"

#include <Windows.h>
#include <ShlObj.h>

#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>

namespace dg {

namespace {

std::mutex g_logMutex;

const char* LevelTag(LogLevel level) {
    switch (level) {
        case LogLevel::Debug: return "DEBUG";
        case LogLevel::Info:  return "INFO";
        case LogLevel::Warn:  return "WARN";
        case LogLevel::Error: return "ERROR";
    }
    return "INFO";
}

} // namespace

Logger& Logger::Instance() {
    static Logger instance;
    return instance;
}

std::wstring Logger::ResolveLogFilePath() {
    PWSTR appData = nullptr;
    std::filesystem::path dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appData)) && appData) {
        dir = std::filesystem::path(appData) / L"deskgrid-dock-native";
        CoTaskMemFree(appData);
    } else {
        dir = std::filesystem::temp_directory_path() / L"deskgrid-dock-native";
    }
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return (dir / L"native.log").wstring();
}

std::wstring Logger::LogFilePath() const {
    return ResolveLogFilePath();
}

void Logger::Log(LogLevel level, std::string_view message) {
    std::lock_guard<std::mutex> lock(g_logMutex);

    const auto now = std::chrono::system_clock::now();
    const std::time_t tt = std::chrono::system_clock::to_time_t(now);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()) % 1000;
    std::tm tmLocal{};
    localtime_s(&tmLocal, &tt);

    std::ostringstream line;
    line << std::put_time(&tmLocal, "%Y-%m-%d %H:%M:%S")
         << '.' << std::setw(3) << std::setfill('0') << ms.count()
         << " [" << LevelTag(level) << "] "
         << message << "\n";

    std::ofstream out(std::filesystem::path(ResolveLogFilePath()), std::ios::app | std::ios::binary);
    if (out.is_open()) {
        const auto s = line.str();
        out.write(s.data(), static_cast<std::streamsize>(s.size()));
    }
}

} // namespace dg
