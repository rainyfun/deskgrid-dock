#pragma once

#include <Windows.h>

#include <atomic>
#include <mutex>
#include <string>

namespace dg {

enum class DayTagKind {
    None,
    SolarTerm,
    Holiday,
};

struct DayTag {
    DayTagKind kind = DayTagKind::None;
    std::wstring label;
};

struct WeatherSnapshot {
    bool loaded = false;
    bool loading = false;
    bool ok = false;

    std::wstring city;
    std::string countryCode;
    double lat = 0.0;
    double lon = 0.0;

    double tempC = 0.0;
    double feelsLikeC = 0.0;
    double tempMaxC = 0.0;
    double tempMinC = 0.0;
    int humidity = 0;
    double windKmh = 0.0;
    int wmoCode = 0;
    bool isDay = true;
    std::wstring conditionText;
    std::wstring errorText;
};

class CalendarWeather {
public:
    static CalendarWeather& Instance();

    static std::string DetectFallbackCountryCode();
    static DayTag GetDayTag(int year, int month, int day, const std::string& countryCode);
    static std::wstring RegionDisplayName(const std::string& countryCode);
    static std::wstring WmoConditionText(int wmoCode);

    WeatherSnapshot GetCachedWeather() const;
    void RefreshWeatherAsync(HWND notifyHwnd, UINT notifyMsg, bool force = false);
    WeatherSnapshot FetchWeatherSync();

private:
    CalendarWeather() = default;

    mutable std::mutex mu_;
    WeatherSnapshot cache_{};
    ULONGLONG cacheAt_ = 0;
    std::atomic<bool> inFlight_{false};
};

} // namespace dg
