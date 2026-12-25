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

enum class LocationMode {
    Unset,         // Strict privacy default: zero geolocation or weather requests
    AutoConsented, // User explicitly consented to IP geolocation
    Custom,        // User manually selected a city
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
    LocationMode locationMode = LocationMode::Unset;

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
    void EnableAutoLocationWithConsent();
    void DisableLocation();
    void ClearCustomLocation();
    LocationMode GetLocationMode() const;
    bool HasCustomLocation() const;

    WeatherSnapshot GetCachedWeather() const;
    void RefreshWeatherAsync(HWND notifyHwnd, UINT notifyMsg, bool force = false);
    WeatherSnapshot FetchWeatherSync(bool allowPreviewFallback = false);

private:
    CalendarWeather() = default;
    void LoadSavedLocationLocked();
    void SaveLocationLocked() const;

    mutable std::mutex mu_;
    bool locLoaded_ = false;
    LocationMode locationMode_ = LocationMode::Unset;
    GeoLocationOption customLoc_{};
    WeatherSnapshot cache_{};
    ULONGLONG cacheAt_ = 0;
    std::atomic<bool> inFlight_{false};
};

} // namespace dg
