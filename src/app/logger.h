#pragma once

#include <string>
#include <string_view>

namespace dg {

enum class LogLevel {
    Debug,
    Info,
    Warn,
    Error,
};

class Logger {
public:
    static Logger& Instance();

    void Log(LogLevel level, std::string_view message);
    void Info(std::string_view message) { Log(LogLevel::Info, message); }
    void Warn(std::string_view message) { Log(LogLevel::Warn, message); }
    void Error(std::string_view message) { Log(LogLevel::Error, message); }

    std::wstring LogFilePath() const;

private:
    Logger() = default;
    static std::wstring ResolveLogFilePath();
};

} // namespace dg
