#pragma once

#include <Windows.h>

#include <atomic>
#include <mutex>
#include <string>
#include <vector>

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

struct DailyForecast {
    std::wstring dayLabel;
    int wmoCode = 0;
    double tempMinC = 0.0;
    double tempMaxC = 0.0;
};

struct GeoLocationOption {
    std::wstring name;
    std::wstring admin;
    std::string countryCode;
    double lat = 0.0;
    double lon = 0.0;
};

struct WeatherSnapshot {
    bool loaded = false;
    bool loading = false;
    bool ok = false;
    bool isCustomLocation = false;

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
    std::vector<DailyForecast> daily;
};

class CalendarWeather {
public:
    static CalendarWeather& Instance();

    static std::string DetectFallbackCountryCode();
    static DayTag GetDayTag(int year, int month, int day, const std::string& countryCode);
    static std::wstring RegionDisplayName(const std::string& countryCode);
    static std::wstring WmoConditionText(int wmoCode);
    static std::wstring LocationConfigPath();

    std::vector<GeoLocationOption> SearchCities(const std::wstring& query);
    void SetCustomLocation(const GeoLocationOption& loc);
    void ClearCustomLocation();
    bool HasCustomLocation() const;

    WeatherSnapshot GetCachedWeather() const;
    void RefreshWeatherAsync(HWND notifyHwnd, UINT notifyMsg, bool force = false);
    WeatherSnapshot FetchWeatherSync();

private:
    CalendarWeather() = default;
    void LoadSavedLocationLocked();
    void SaveLocationLocked() const;

    mutable std::mutex mu_;
    bool locLoaded_ = false;
    bool hasCustomLoc_ = false;
    GeoLocationOption customLoc_{};
    WeatherSnapshot cache_{};
    ULONGLONG cacheAt_ = 0;
    std::atomic<bool> inFlight_{false};
};

} // namespace dg
