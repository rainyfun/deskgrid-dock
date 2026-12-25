#include "sys/calendar_weather.h"

#include <ShlObj.h>
#include <winhttp.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "sys/app_launcher.h"

namespace dg {

namespace {

constexpr ULONGLONG kWeatherCacheMs = 15ULL * 60ULL * 1000ULL;

// 21st-century C constants for the 24 Chinese solar terms (indexed Jan 小寒 .. Dec 冬至).
constexpr double kSolarTermC21[24] = {
    5.4055,  20.12,   3.87,  18.73,   5.63,  20.646, // Jan, Feb, Mar
    4.81,    20.1,    5.52,  21.04,   5.678, 21.37,  // Apr, May, Jun
    7.108,   22.83,   7.5,   23.13,   7.646, 23.042, // Jul, Aug, Sep
    8.318,   23.438,  7.438, 22.36,   7.18,  21.94   // Oct, Nov, Dec
};

constexpr const wchar_t* kSolarTermNames[24] = {
    L"小寒", L"大寒", L"立春", L"雨水", L"惊蛰", L"春分",
    L"清明", L"谷雨", L"立夏", L"小满", L"芒种", L"夏至",
    L"小暑", L"大暑", L"立秋", L"处暑", L"白露", L"秋分",
    L"寒露", L"霜降", L"立冬", L"小雪", L"大雪", L"冬至"
};

int ComputeSolarTermDay(int year, int termIdx) {
    const int y = year % 100;
    int day = static_cast<int>(y * 0.2422 + kSolarTermC21[termIdx]) - (y / 4);
    // Known 1-day astronomical offsets for 21st century (2000-2099).
    if (year == 2019 && termIdx == 0) day -= 1;  // 小寒
    if (year == 2082 && termIdx == 1) day += 1;  // 大寒
    if (year == 2026 && termIdx == 3) day -= 1;  // 雨水
    if (year == 2084 && termIdx == 5) day += 1;  // 春分
    if (year == 2008 && termIdx == 10) day += 1; // 芒种
    if (year == 2016 && termIdx == 12) day += 1; // 小暑
    if (year == 2002 && termIdx == 14) day += 1; // 立秋
    if (year == 2012 && termIdx == 20) day -= 1; // 立冬
    if (year == 2021 && termIdx == 23) day -= 1; // 冬至
    if (year == 2089 && termIdx == 19) day += 1; // 霜降
    return day;
}

bool IsGreaterChinaOrSg(const std::string& cc) {
    return cc == "CN" || cc == "HK" || cc == "TW" || cc == "MO" || cc == "SG";
}

struct LunarFestival {
    int year;
    int month;
    int day;
    const wchar_t* label;
};

// Exact major lunar festival dates for 2024-2030.
constexpr LunarFestival kLunarFestivals[] = {
    // 2024
    {2024, 2,  9, L"除夕"}, {2024, 2, 10, L"春节"}, {2024, 2, 24, L"元宵"},
    {2024, 6, 10, L"端午"}, {2024, 8, 10, L"七夕"}, {2024, 9, 17, L"中秋"}, {2024, 10, 11, L"重阳"},
    // 2025
    {2025, 1, 28, L"除夕"}, {2025, 1, 29, L"春节"}, {2025, 2, 12, L"元宵"},
    {2025, 5, 31, L"端午"}, {2025, 8, 29, L"七夕"}, {2025, 10, 6, L"中秋"}, {2025, 10, 29, L"重阳"},
    // 2026
    {2026, 2, 16, L"除夕"}, {2026, 2, 17, L"春节"}, {2026, 3,  3, L"元宵"},
    {2026, 6, 19, L"端午"}, {2026, 8, 19, L"七夕"}, {2026, 9, 25, L"中秋"}, {2026, 10, 18, L"重阳"},
    // 2027
    {2027, 2,  5, L"除夕"}, {2027, 2,  6, L"春节"}, {2027, 2, 20, L"元宵"},
    {2027, 6,  9, L"端午"}, {2027, 8,  8, L"七夕"}, {2027, 9, 15, L"中秋"}, {2027, 10,  8, L"重阳"},
    // 2028
    {2028, 1, 25, L"除夕"}, {2028, 1, 26, L"春节"}, {2028, 2,  9, L"元宵"},
    {2028, 5, 28, L"端午"}, {2028, 8, 26, L"七夕"}, {2028, 10, 3, L"中秋"}, {2028, 10, 26, L"重阳"},
    // 2029
    {2029, 2, 12, L"除夕"}, {2029, 2, 13, L"春节"}, {2029, 2, 27, L"元宵"},
    {2029, 6, 16, L"端午"}, {2029, 8, 16, L"七夕"}, {2029, 9, 22, L"中秋"}, {2029, 10, 16, L"重阳"},
    // 2030
    {2030, 2,  2, L"除夕"}, {2030, 2,  3, L"春节"}, {2030, 2, 17, L"元宵"},
    {2030, 6,  5, L"端午"}, {2030, 8,  5, L"七夕"}, {2030, 9, 12, L"中秋"}, {2030, 10,  5, L"重阳"},
};

std::string HttpGetUtf8(const wchar_t* host, const wchar_t* pathAndQuery, DWORD timeoutMs = 4500) {
    std::string body;
    HINTERNET hSession = WinHttpOpen(
        L"DeskGridDockNative/2.0",
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0);
    if (!hSession) return body;

    WinHttpSetTimeouts(hSession, timeoutMs, timeoutMs, timeoutMs, timeoutMs);

    HINTERNET hConnect = WinHttpConnect(hSession, host, INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (hConnect) {
        HINTERNET hReq = WinHttpOpenRequest(
            hConnect,
            L"GET",
            pathAndQuery,
            nullptr,
            WINHTTP_NO_REFERER,
            WINHTTP_DEFAULT_ACCEPT_TYPES,
            WINHTTP_FLAG_SECURE);
        if (hReq) {
            if (WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                WinHttpReceiveResponse(hReq, nullptr)) {
                DWORD status = 0;
                DWORD stLen = sizeof(status);
                WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                    WINHTTP_HEADER_NAME_BY_INDEX, &status, &stLen, WINHTTP_NO_HEADER_INDEX);
                if (status >= 200 && status < 300) {
                    DWORD avail = 0;
                    while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0) {
                        if (body.size() + avail > 1024 * 256) break;
                        const size_t cur = body.size();
                        body.resize(cur + avail);
                        DWORD read = 0;
                        if (!WinHttpReadData(hReq, body.data() + cur, avail, &read)) {
                            body.resize(cur);
                            break;
                        }
                        body.resize(cur + read);
                    }
                }
            }
            WinHttpCloseHandle(hReq);
        }
        WinHttpCloseHandle(hConnect);
    }
    WinHttpCloseHandle(hSession);
    return body;
}

double JsonToDouble(const nlohmann::json& obj, const char* key, double fallback = 0.0) {
    if (!obj.contains(key)) return fallback;
    const auto& v = obj[key];
    if (v.is_number()) return v.get<double>();
    if (v.is_string()) {
        try { return std::stod(v.get<std::string>()); } catch (...) {}
    }
    return fallback;
}

std::string UrlEncodeUtf8(const std::string& s) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 3);
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0x0F]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

std::string ToUpperAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    return s;
}

std::wstring CleanPlaceLabel(const std::wstring& raw) {
    std::wstring s = raw;
    auto trim = [](std::wstring& v) {
        while (!v.empty() && (v.front() == L' ' || v.front() == L'\t' || v.front() == L'\r' || v.front() == L'\n')) {
            v.erase(v.begin());
        }
        while (!v.empty() && (v.back() == L' ' || v.back() == L'\t' || v.back() == L'\r' || v.back() == L'\n')) {
            v.pop_back();
        }
    };
    trim(s);
    const size_t cut = s.find_first_of(L";/");
    if (cut != std::wstring::npos) {
        std::wstring first = s.substr(0, cut);
        trim(first);
        if (!first.empty()) return first;
        std::wstring rest = s.substr(cut + 1);
        trim(rest);
        return rest;
    }
    return s;
}

bool IsSettlementOrAdminPlace(const std::string& category, const std::string& addrType) {
    if (category == "boundary" || category == "place") return true;
    static const char* kTypes[] = {
        "city", "town", "village", "municipality", "county", "district",
        "suburb", "borough", "state", "province", "region", "country",
        "island", "archipelago"
    };
    for (const char* t : kTypes) {
        if (addrType == t) return true;
    }
    return false;
}

std::wstring BuildAdminLabel(const std::wstring& name, const std::wstring& state, const std::wstring& country) {
    std::wstring out;
    if (!state.empty() && state != name) {
        out = state;
    }
    if (!country.empty() && country != name && country != state) {
        if (!out.empty()) out += L" · ";
        out += country;
    }
    return out;
}

bool IsDuplicateGeoOption(const std::vector<GeoLocationOption>& kept, const GeoLocationOption& cand) {
    for (const auto& prev : kept) {
        if (prev.countryCode == cand.countryCode) {
            if (prev.name == cand.name) return true;
            if (std::abs(prev.lat - cand.lat) < 0.08 && std::abs(prev.lon - cand.lon) < 0.08) return true;
        }
    }
    return false;
}

std::wstring FormatIsoDayLabel(const std::string& iso, int idx) {
    if (idx == 0) return L"今天";
    int y = 0, m = 0, d = 0;
    if (sscanf_s(iso.c_str(), "%d-%d-%d", &y, &m, &d) == 3 && y >= 2000 && m >= 1 && m <= 12 && d >= 1 && d <= 31) {
        std::tm tmDay{};
        tmDay.tm_year = y - 1900;
        tmDay.tm_mon = m - 1;
        tmDay.tm_mday = d;
        tmDay.tm_hour = 12;
        std::mktime(&tmDay);
        static const wchar_t* kWk[] = {L"周日", L"周一", L"周二", L"周三", L"周四", L"周五", L"周六"};
        return kWk[tmDay.tm_wday % 7];
    }
    return AppLauncher::Utf8ToWide(iso);
}

} // namespace

CalendarWeather& CalendarWeather::Instance() {
    static CalendarWeather inst;
    return inst;
}

std::string CalendarWeather::DetectFallbackCountryCode() {
    wchar_t loc[LOCALE_NAME_MAX_LENGTH]{};
    if (GetUserDefaultLocaleName(loc, LOCALE_NAME_MAX_LENGTH) > 0) {
        const std::wstring s(loc);
        if (s.find(L"HK") != std::wstring::npos) return "HK";
        if (s.find(L"TW") != std::wstring::npos) return "TW";
        if (s.find(L"MO") != std::wstring::npos) return "MO";
        if (s.find(L"SG") != std::wstring::npos) return "SG";
        if (s.find(L"CN") != std::wstring::npos || s.rfind(L"zh", 0) == 0) return "CN";
        if (s.find(L"JP") != std::wstring::npos || s.rfind(L"ja", 0) == 0) return "JP";
        if (s.find(L"US") != std::wstring::npos) return "US";
        if (s.find(L"GB") != std::wstring::npos) return "GB";
    }
    return "CN";
}

std::wstring CalendarWeather::RegionDisplayName(const std::string& countryCode) {
    const std::string cc = countryCode.empty() ? DetectFallbackCountryCode() : countryCode;
    if (cc == "CN") return L"中国";
    if (cc == "HK") return L"香港";
    if (cc == "TW") return L"台湾";
    if (cc == "MO") return L"澳门";
    if (cc == "SG") return L"新加坡";
    if (cc == "JP") return L"日本";
    if (cc == "US") return L"美国";
    if (cc == "GB") return L"英国";
    if (cc == "FR") return L"法国";
    if (cc == "DE") return L"德国";
    if (cc == "AU") return L"澳大利亚";
    if (cc == "CA") return L"加拿大";
    if (cc == "KR") return L"韩国";
    if (cc == "AE") return L"阿联酋";
    if (cc == "RU") return L"俄罗斯";
    return AppLauncher::Utf8ToWide(cc);
}

DayTag CalendarWeather::GetDayTag(int year, int month, int day, const std::string& countryCode) {
    const std::string cc = countryCode.empty() ? DetectFallbackCountryCode() : countryCode;
    const bool gc = IsGreaterChinaOrSg(cc);

    // 1. Holidays (highest priority so e.g. 清明 shows as Holiday instead of plain solar term).
    if (gc) {
        // Major lunar festivals (exact table 2024-2030).
        for (const auto& f : kLunarFestivals) {
            if (f.year == year && f.month == month && f.day == day) {
                return {DayTagKind::Holiday, f.label};
            }
        }
        if (month == 1 && day == 1) return {DayTagKind::Holiday, L"元旦"};
        if (month == 2 && day == 14) return {DayTagKind::Holiday, L"情人节"};
        if (month == 3 && day == 8 && cc == "CN") return {DayTagKind::Holiday, L"妇女节"};
        if (month == 5 && day == 1) return {DayTagKind::Holiday, L"劳动节"};
        if (month == 5 && day == 4 && cc == "CN") return {DayTagKind::Holiday, L"青年节"};
        if (month == 6 && day == 1 && cc == "CN") return {DayTagKind::Holiday, L"儿童节"};
        if (month == 7 && day == 1) {
            if (cc == "HK") return {DayTagKind::Holiday, L"回归"};
            if (cc == "CN") return {DayTagKind::Holiday, L"建党节"};
        }
        if (month == 8 && day == 1 && cc == "CN") return {DayTagKind::Holiday, L"建军节"};
        if (month == 9 && day == 10 && cc == "CN") return {DayTagKind::Holiday, L"教师节"};
        if (month == 10 && day == 1 && (cc == "CN" || cc == "HK" || cc == "MO")) return {DayTagKind::Holiday, L"国庆"};
        if (month == 10 && day == 10 && cc == "TW") return {DayTagKind::Holiday, L"双十"};
        if (month == 12 && day == 20 && cc == "MO") return {DayTagKind::Holiday, L"回归"};
        if (month == 12 && day == 24) return {DayTagKind::Holiday, L"平安夜"};
        if (month == 12 && day == 25) return {DayTagKind::Holiday, L"圣诞节"};
        if (month == 12 && day == 26 && cc == "HK") return {DayTagKind::Holiday, L"节礼日"};
        // 清明 is also a major holiday!
        if (month == 4 && year >= 2000 && year <= 2099 && day == ComputeSolarTermDay(year, 6)) {
            return {DayTagKind::Holiday, L"清明"};
        }
    } else if (cc == "US") {
        if (month == 1 && day == 1) return {DayTagKind::Holiday, L"新年"};
        if (month == 2 && day == 14) return {DayTagKind::Holiday, L"情人节"};
        if (month == 7 && day == 4) return {DayTagKind::Holiday, L"独立日"};
        if (month == 10 && day == 31) return {DayTagKind::Holiday, L"万圣节"};
        if (month == 11 && day == 11) return {DayTagKind::Holiday, L"老兵节"};
        if (month == 12 && day == 24) return {DayTagKind::Holiday, L"平安夜"};
        if (month == 12 && day == 25) return {DayTagKind::Holiday, L"圣诞节"};
    } else if (cc == "JP") {
        if (month == 1 && day == 1) return {DayTagKind::Holiday, L"元旦"};
        if (month == 2 && day == 11) return {DayTagKind::Holiday, L"建国"};
        if (month == 2 && day == 23) return {DayTagKind::Holiday, L"天皇诞"};
        if (month == 4 && day == 29) return {DayTagKind::Holiday, L"昭和日"};
        if (month == 5 && day == 3) return {DayTagKind::Holiday, L"宪法日"};
        if (month == 5 && day == 5) return {DayTagKind::Holiday, L"儿童节"};
        if (month == 11 && day == 3) return {DayTagKind::Holiday, L"文化日"};
        if (month == 11 && day == 23) return {DayTagKind::Holiday, L"勤劳节"};
        if (month == 12 && day == 25) return {DayTagKind::Holiday, L"圣诞节"};
    } else {
        if (month == 1 && day == 1) return {DayTagKind::Holiday, L"元旦"};
        if (month == 2 && day == 14) return {DayTagKind::Holiday, L"情人节"};
        if (month == 5 && day == 1) return {DayTagKind::Holiday, L"劳动节"};
        if (month == 12 && day == 25) return {DayTagKind::Holiday, L"圣诞节"};
    }

    // 2. 24 Chinese solar terms (2000-2099 formula for Greater China / Singapore).
    if (gc && year >= 2000 && year <= 2099 && month >= 1 && month <= 12) {
        const int idxA = (month - 1) * 2;
        const int idxB = idxA + 1;
        if (day == ComputeSolarTermDay(year, idxA)) {
            return {DayTagKind::SolarTerm, kSolarTermNames[idxA]};
        }
        if (day == ComputeSolarTermDay(year, idxB)) {
            return {DayTagKind::SolarTerm, kSolarTermNames[idxB]};
        }
    }

    return {};
}

std::wstring CalendarWeather::WmoConditionText(int wmoCode) {
    if (wmoCode == 0) return L"晴朗";
    if (wmoCode == 1) return L"大部晴朗";
    if (wmoCode == 2) return L"晴间多云";
    if (wmoCode == 3) return L"阴天";
    if (wmoCode == 45 || wmoCode == 48) return L"有雾";
    if (wmoCode >= 51 && wmoCode <= 57) return L"毛毛雨";
    if (wmoCode == 61 || wmoCode == 66) return L"小雨";
    if (wmoCode == 63) return L"中雨";
    if (wmoCode == 65 || wmoCode == 67) return L"大雨";
    if (wmoCode == 71 || wmoCode == 77) return L"小雪";
    if (wmoCode == 73) return L"中雪";
    if (wmoCode == 75) return L"大雪";
    if (wmoCode >= 80 && wmoCode <= 82) return L"阵雨";
    if (wmoCode == 85 || wmoCode == 86) return L"阵雪";
    if (wmoCode >= 95) return L"雷阵雨";
    return L"多云";
}

std::wstring CalendarWeather::LocationConfigPath() {
    PWSTR appData = nullptr;
    std::filesystem::path dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appData)) && appData) {
        dir = std::filesystem::path(appData) / L"deskgrid-dock-native";
        CoTaskMemFree(appData);
    } else {
        dir = std::filesystem::temp_directory_path() / L"deskgrid-dock-native";
    }
    return (dir / L"weather-location.json").wstring();
}

void CalendarWeather::LoadSavedLocationLocked() {
    if (locLoaded_) return;
    locLoaded_ = true;
    locationMode_ = LocationMode::Unset;
    const std::filesystem::path fp(LocationConfigPath());
    std::error_code ec;
    if (!std::filesystem::exists(fp, ec)) return;
    try {
        std::ifstream in(fp, std::ios::binary);
        nlohmann::json j;
        in >> j;
        const std::string mode = j.value("mode", "unset");
        if (mode == "auto") {
            locationMode_ = LocationMode::AutoConsented;
        } else if (mode == "custom") {
            const double lat = JsonToDouble(j, "lat", 0.0);
            const double lon = JsonToDouble(j, "lon", 0.0);
            if (lat != 0.0 || lon != 0.0) {
                locationMode_ = LocationMode::Custom;
                customLoc_.name = AppLauncher::Utf8ToWide(j.value("name", ""));
                customLoc_.admin = AppLauncher::Utf8ToWide(j.value("admin", ""));
                customLoc_.countryCode = j.value("countryCode", "");
                customLoc_.lat = lat;
                customLoc_.lon = lon;
            }
        }
    } catch (...) {}
}

void CalendarWeather::SaveLocationLocked() const {
    const std::filesystem::path fp(LocationConfigPath());
    std::error_code ec;
    std::filesystem::create_directories(fp.parent_path(), ec);
    nlohmann::json j;
    if (locationMode_ == LocationMode::Custom) {
        j = {
            {"mode", "custom"},
            {"name", AppLauncher::WideToUtf8(customLoc_.name)},
            {"admin", AppLauncher::WideToUtf8(customLoc_.admin)},
            {"countryCode", customLoc_.countryCode},
            {"lat", customLoc_.lat},
            {"lon", customLoc_.lon},
        };
    } else if (locationMode_ == LocationMode::AutoConsented) {
        j = {{"mode", "auto"}};
    } else {
        j = {{"mode", "unset"}};
    }
    std::ofstream out(fp, std::ios::binary | std::ios::trunc);
    if (out.is_open()) {
        const std::string s = j.dump(2);
        out.write(s.data(), static_cast<std::streamsize>(s.size()));
    }
}

LocationMode CalendarWeather::GetLocationMode() const {
    std::lock_guard<std::mutex> lock(mu_);
    const_cast<CalendarWeather*>(this)->LoadSavedLocationLocked();
    return locationMode_;
}

bool CalendarWeather::HasCustomLocation() const {
    return GetLocationMode() == LocationMode::Custom;
}

void CalendarWeather::SetCustomLocation(const GeoLocationOption& loc) {
    std::lock_guard<std::mutex> lock(mu_);
    locLoaded_ = true;
    locationMode_ = LocationMode::Custom;
    customLoc_ = loc;
    SaveLocationLocked();
    cacheAt_ = 0;
    cache_.locationMode = LocationMode::Custom;
    cache_.city = loc.name;
    cache_.countryCode = loc.countryCode;
    cache_.isCustomLocation = true;
}

void CalendarWeather::EnableAutoLocationWithConsent() {
    std::lock_guard<std::mutex> lock(mu_);
    locLoaded_ = true;
    locationMode_ = LocationMode::AutoConsented;
    customLoc_ = {};
    SaveLocationLocked();
    cacheAt_ = 0;
    cache_.locationMode = LocationMode::AutoConsented;
    cache_.isCustomLocation = false;
}

void CalendarWeather::DisableLocation() {
    std::lock_guard<std::mutex> lock(mu_);
    locLoaded_ = true;
    locationMode_ = LocationMode::Unset;
    customLoc_ = {};
    SaveLocationLocked();
    cacheAt_ = 0;
    cache_ = {};
    cache_.locationMode = LocationMode::Unset;
}

void CalendarWeather::ClearCustomLocation() {
    DisableLocation();
}

std::vector<GeoLocationOption> CalendarWeather::SearchCities(const std::wstring& query) {
    std::vector<GeoLocationOption> results;
    std::wstring trimmed = query;
    while (!trimmed.empty() && (trimmed.front() == L' ' || trimmed.front() == L'\t')) trimmed.erase(trimmed.begin());
    while (!trimmed.empty() && (trimmed.back() == L' ' || trimmed.back() == L'\t')) trimmed.pop_back();
    if (trimmed.empty()) return results;

    const std::string utf8 = AppLauncher::WideToUtf8(trimmed);
    const std::string encoded = UrlEncodeUtf8(utf8);
    const std::wstring encodedW = AppLauncher::Utf8ToWide(encoded);

    // 1. Primary engine: OpenStreetMap Nominatim with Simplified Chinese preference.
    //    Handles global cities accurately (e.g. 东京 -> Tokyo, 纽约 -> New York, 伦敦 -> London).
    const std::wstring nomPath =
        L"/search?q=" + encodedW +
        L"&format=jsonv2&addressdetails=1&accept-language=zh-Hans,zh-CN,zh,en&limit=10";
    const std::string nomBody = HttpGetUtf8(L"nominatim.openstreetmap.org", nomPath.c_str(), 6000);
    if (!nomBody.empty()) {
        try {
            struct RankedCandidate {
                GeoLocationOption opt;
                double importance = 0.0;
                bool isAdminPlace = false;
            };
            const auto j = nlohmann::json::parse(nomBody);
            if (j.is_array()) {
                std::vector<RankedCandidate> cands;
                bool hasAdminPlace = false;
                for (const auto& item : j) {
                    if (!item.is_object()) continue;
                    const double lat = JsonToDouble(item, "lat", 0.0);
                    const double lon = JsonToDouble(item, "lon", 0.0);
                    if (lat == 0.0 && lon == 0.0) continue;

                    const std::string category = item.value("category", "");
                    const std::string addrType = item.value("addresstype", "");
                    const double importance = JsonToDouble(item, "importance", 0.0);

                    std::string cc;
                    std::wstring state;
                    std::wstring country;
                    std::wstring cityFallback;
                    if (item.contains("address") && item["address"].is_object()) {
                        const auto& addr = item["address"];
                        cc = ToUpperAscii(addr.value("country_code", ""));
                        if (addr.contains("state") && addr["state"].is_string()) {
                            state = CleanPlaceLabel(AppLauncher::Utf8ToWide(addr["state"].get<std::string>()));
                        } else if (addr.contains("province") && addr["province"].is_string()) {
                            state = CleanPlaceLabel(AppLauncher::Utf8ToWide(addr["province"].get<std::string>()));
                        } else if (addr.contains("region") && addr["region"].is_string()) {
                            state = CleanPlaceLabel(AppLauncher::Utf8ToWide(addr["region"].get<std::string>()));
                        }
                        if (addr.contains("country") && addr["country"].is_string()) {
                            country = CleanPlaceLabel(AppLauncher::Utf8ToWide(addr["country"].get<std::string>()));
                        }
                        static const char* kCityKeys[] = {"city", "town", "village", "municipality", "county"};
                        for (const char* k : kCityKeys) {
                            if (addr.contains(k) && addr[k].is_string()) {
                                cityFallback = CleanPlaceLabel(AppLauncher::Utf8ToWide(addr[k].get<std::string>()));
                                if (!cityFallback.empty()) break;
                            }
                        }
                    }

                    std::wstring name = CleanPlaceLabel(AppLauncher::Utf8ToWide(item.value("name", "")));
                    if (name.empty()) name = cityFallback;
                    if (name.empty()) name = state;
                    if (name.empty()) name = country;
                    if (name.empty()) continue;

                    const bool isAdmin = IsSettlementOrAdminPlace(category, addrType);
                    if (isAdmin) hasAdminPlace = true;

                    GeoLocationOption opt;
                    opt.name = std::move(name);
                    opt.admin = BuildAdminLabel(opt.name, state, country);
                    opt.countryCode = std::move(cc);
                    opt.lat = lat;
                    opt.lon = lon;
                    cands.push_back({std::move(opt), importance, isAdmin});
                }

                if (hasAdminPlace) {
                    cands.erase(std::remove_if(cands.begin(), cands.end(),
                                               [](const RankedCandidate& c) { return !c.isAdminPlace; }),
                                cands.end());
                }
                std::sort(cands.begin(), cands.end(),
                          [](const RankedCandidate& a, const RankedCandidate& b) {
                              return a.importance > b.importance;
                          });
                for (auto& c : cands) {
                    if (results.size() >= 5) break;
                    if (!IsDuplicateGeoOption(results, c.opt)) {
                        results.push_back(std::move(c.opt));
                    }
                }
            }
        } catch (...) {}
    }

    if (!results.empty()) return results;

    // 2. Fallback engine: Open-Meteo Geocoding API (sorted by population descending).
    const std::wstring path = L"/v1/search?name=" + encodedW + L"&count=8&language=zh&format=json";
    const std::string body = HttpGetUtf8(L"geocoding-api.open-meteo.com", path.c_str(), 5000);
    if (body.empty()) return results;

    try {
        struct PopCandidate {
            GeoLocationOption opt;
            double population = 0.0;
        };
        const auto j = nlohmann::json::parse(body);
        if (j.contains("results") && j["results"].is_array()) {
            std::vector<PopCandidate> cands;
            for (const auto& item : j["results"]) {
                if (!item.is_object()) continue;
                GeoLocationOption opt;
                opt.name = CleanPlaceLabel(AppLauncher::Utf8ToWide(item.value("name", "")));
                const std::wstring admin1 = CleanPlaceLabel(AppLauncher::Utf8ToWide(item.value("admin1", "")));
                const std::wstring country = CleanPlaceLabel(AppLauncher::Utf8ToWide(item.value("country", "")));
                opt.admin = BuildAdminLabel(opt.name, admin1, country);
                opt.countryCode = ToUpperAscii(item.value("country_code", ""));
                opt.lat = JsonToDouble(item, "latitude", 0.0);
                opt.lon = JsonToDouble(item, "longitude", 0.0);
                const double pop = JsonToDouble(item, "population", 0.0);
                if (!opt.name.empty() && (opt.lat != 0.0 || opt.lon != 0.0)) {
                    cands.push_back({std::move(opt), pop});
                }
            }
            std::sort(cands.begin(), cands.end(),
                      [](const PopCandidate& a, const PopCandidate& b) {
                          return a.population > b.population;
                      });
            for (auto& c : cands) {
                if (results.size() >= 5) break;
                if (!IsDuplicateGeoOption(results, c.opt)) {
                    results.push_back(std::move(c.opt));
                }
            }
        }
    } catch (...) {}
    return results;
}

WeatherSnapshot CalendarWeather::GetCachedWeather() const {
    std::lock_guard<std::mutex> lock(mu_);
    const_cast<CalendarWeather*>(this)->LoadSavedLocationLocked();
    WeatherSnapshot out = cache_;
    out.locationMode = locationMode_;
    return out;
}

WeatherSnapshot CalendarWeather::FetchWeatherSync(bool allowPreviewFallback) {
    WeatherSnapshot snap;
    snap.loading = false;
    snap.loaded = true;
    snap.countryCode = DetectFallbackCountryCode();

    LocationMode mode = LocationMode::Unset;
    GeoLocationOption custom{};
    {
        std::lock_guard<std::mutex> lock(mu_);
        LoadSavedLocationLocked();
        mode = locationMode_;
        custom = customLoc_;
    }
    snap.locationMode = mode;

    // Strict privacy: never contact geolocation or weather APIs until user chooses a city or grants consent.
    if (mode == LocationMode::Unset && !allowPreviewFallback) {
        return snap;
    }

    bool gotGeo = false;
    if (mode == LocationMode::Custom) {
        snap.isCustomLocation = true;
        snap.city = custom.name;
        snap.countryCode = custom.countryCode.empty() ? DetectFallbackCountryCode() : custom.countryCode;
        snap.lat = custom.lat;
        snap.lon = custom.lon;
        gotGeo = true;
    } else if (mode == LocationMode::AutoConsented || allowPreviewFallback) {
        // 1. Resolve location via open IP geolocation (GeoJS -> fallback ipwho.is).
        const std::string geo1 = HttpGetUtf8(L"get.geojs.io", L"/v1/ip/geo.json", 4000);
        if (!geo1.empty()) {
            try {
                const auto j = nlohmann::json::parse(geo1);
                const std::string city = j.value("city", "");
                const std::string cc = j.value("country_code", "");
                const double lat = JsonToDouble(j, "latitude", 0.0);
                const double lon = JsonToDouble(j, "longitude", 0.0);
                if (!cc.empty() && (lat != 0.0 || lon != 0.0)) {
                    snap.countryCode = cc;
                    snap.city = city.empty() ? RegionDisplayName(cc) : AppLauncher::Utf8ToWide(city);
                    snap.lat = lat;
                    snap.lon = lon;
                    gotGeo = true;
                }
            } catch (...) {}
        }

        if (!gotGeo) {
            const std::string geo2 = HttpGetUtf8(L"ipwho.is", L"/", 4000);
            if (!geo2.empty()) {
                try {
                    const auto j = nlohmann::json::parse(geo2);
                    const std::string city = j.value("city", "");
                    const std::string cc = j.value("country_code", "");
                    const double lat = JsonToDouble(j, "latitude", 0.0);
                    const double lon = JsonToDouble(j, "longitude", 0.0);
                    if (!cc.empty() && (lat != 0.0 || lon != 0.0)) {
                        snap.countryCode = cc;
                        snap.city = city.empty() ? RegionDisplayName(cc) : AppLauncher::Utf8ToWide(city);
                        snap.lat = lat;
                        snap.lon = lon;
                        gotGeo = true;
                    }
                } catch (...) {}
            }
        }
    }

    if (!gotGeo) {
        snap.errorText = L"定位失败";
        return snap;
    }

    // 2. Fetch live weather + 5-day forecast from open-source Open-Meteo API (zero API key required).
    wchar_t query[320]{};
    swprintf_s(query,
               L"/v1/forecast?latitude=%.4f&longitude=%.4f"
               L"&current=temperature_2m,relative_humidity_2m,apparent_temperature,weather_code,wind_speed_10m,is_day"
               L"&daily=weather_code,temperature_2m_max,temperature_2m_min&timezone=auto&forecast_days=5",
               snap.lat, snap.lon);
    const std::string meteo = HttpGetUtf8(L"api.open-meteo.com", query, 4500);
    if (meteo.empty()) {
        snap.errorText = L"天气暂不可用";
        return snap;
    }

    try {
        const auto j = nlohmann::json::parse(meteo);
        if (j.contains("current") && j["current"].is_object()) {
            const auto& cur = j["current"];
            snap.tempC = JsonToDouble(cur, "temperature_2m", 0.0);
            snap.feelsLikeC = JsonToDouble(cur, "apparent_temperature", snap.tempC);
            snap.humidity = static_cast<int>(std::lround(JsonToDouble(cur, "relative_humidity_2m", 0.0)));
            snap.windKmh = JsonToDouble(cur, "wind_speed_10m", 0.0);
            snap.wmoCode = static_cast<int>(JsonToDouble(cur, "weather_code", 2.0));
            snap.isDay = (static_cast<int>(JsonToDouble(cur, "is_day", 1.0)) != 0);
            snap.conditionText = WmoConditionText(snap.wmoCode);
            snap.ok = true;
        }
        if (j.contains("daily") && j["daily"].is_object()) {
            const auto& daily = j["daily"];
            const auto* times = (daily.contains("time") && daily["time"].is_array()) ? &daily["time"] : nullptr;
            const auto* codes = (daily.contains("weather_code") && daily["weather_code"].is_array()) ? &daily["weather_code"] : nullptr;
            const auto* maxs = (daily.contains("temperature_2m_max") && daily["temperature_2m_max"].is_array()) ? &daily["temperature_2m_max"] : nullptr;
            const auto* mins = (daily.contains("temperature_2m_min") && daily["temperature_2m_min"].is_array()) ? &daily["temperature_2m_min"] : nullptr;

            if (maxs && !maxs->empty()) snap.tempMaxC = (*maxs)[0].get<double>();
            if (mins && !mins->empty()) snap.tempMinC = (*mins)[0].get<double>();

            if (times && maxs && mins) {
                const size_t n = (std::min)({size_t{5}, times->size(), maxs->size(), mins->size()});
                snap.daily.reserve(n);
                for (size_t i = 0; i < n; ++i) {
                    DailyForecast df;
                    df.dayLabel = FormatIsoDayLabel((*times)[i].get<std::string>(), static_cast<int>(i));
                    df.wmoCode = (codes && i < codes->size()) ? (*codes)[i].get<int>() : snap.wmoCode;
                    df.tempMinC = (*mins)[i].get<double>();
                    df.tempMaxC = (*maxs)[i].get<double>();
                    snap.daily.push_back(std::move(df));
                }
            }
        }
    } catch (...) {
        snap.ok = false;
        snap.errorText = L"天气解析失败";
    }

    if (snap.ok) {
        std::lock_guard<std::mutex> lock(mu_);
        cache_ = snap;
        cacheAt_ = GetTickCount64();
    }
    return snap;
}

void CalendarWeather::RefreshWeatherAsync(HWND notifyHwnd, UINT notifyMsg, bool force) {
    const ULONGLONG now = GetTickCount64();
    {
        std::lock_guard<std::mutex> lock(mu_);
        LoadSavedLocationLocked();
        if (locationMode_ == LocationMode::Unset) {
            cache_.locationMode = LocationMode::Unset;
            cache_.loading = false;
            return;
        }
        if (!force && cache_.ok && cacheAt_ != 0 && (now - cacheAt_ < kWeatherCacheMs)) {
            return;
        }
        cache_.loading = true;
    }

    if (inFlight_.exchange(true)) return;

    std::thread([this, notifyHwnd, notifyMsg]() {
        WeatherSnapshot snap = FetchWeatherSync(false);
        {
            std::lock_guard<std::mutex> lock(mu_);
            cache_.loading = false;
            if (!snap.ok && !cache_.ok) {
                cache_ = snap;
            }
        }
        inFlight_.store(false);
        if (notifyHwnd && IsWindow(notifyHwnd)) {
            PostMessageW(notifyHwnd, notifyMsg, snap.ok ? 1 : 0, 0);
        }
    }).detach();
}

} // namespace dg
