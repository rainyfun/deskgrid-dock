#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace dg {

struct DockItem {
    std::string id;
    std::string type;
    std::string name;
    std::string path;
    nlohmann::json extra = nlohmann::json::object();
};

struct DockGroup {
    std::string id;
    std::string name;
    nlohmann::json children = nlohmann::json::array();
    nlohmann::json extra = nlohmann::json::object();
};

struct AppSettings {
    int iconSize = 50;
    double magnifyScale = 1.75;
    std::string position = "bottom";
    int dockBottomOffset = 32;
    double dockMaxSpanRatio = 0.68;
    double dockGlassOpacity = 0.86;
    bool autoHide = false;
    bool hideTaskbar = false;
    bool topMenuBar = false;
    bool topBarShowWeather = true;
    bool topBarShowNetwork = true;
    bool topBarShowVolume = true;
    bool topBarShowBattery = true;
    bool topBarShowIme = true;
    bool topBarShowSeconds = false;
    bool topBarHideOnFullscreen = true;
    bool launchAtLogin = false;
    std::string theme = "system";
    std::string organizeStorageDir;
    std::string uiScale = "auto";
    bool genieEffect = true;
    bool genieMinimizeEffect = true;
    bool genieOpenEffect = true;
    bool genieCloseEffect = true;
    int genieDurationMs = 950;
    std::string hubShortcut = "Ctrl+F";
    std::string dockRevealMode = "center-dwell";
    std::string dockRevealShortcut = "Alt+D";
    std::string settingsShortcut = "Alt+,";
    std::string spotlightShortcut = "Alt+Space";
    std::vector<std::string> indexDrives;
    std::vector<std::string> indexExcludedDirs;
    std::vector<std::string> leftToolOrder = {"spotlight", "organizer", "settings"};
    std::vector<std::string> rightStackOrder;
    std::string newWindowTrigger = "middle-or-shift";
    bool hoverSwitcherEnabled = true;
    bool dragReorderEnabled = true;
    bool desktopWidgetsEnabled = true;
    bool customNotificationsEnabled = true;
    bool dockBadgeEnabled = true;
    bool doNotDisturb = false;
    nlohmann::json extra = nlohmann::json::object();
};

struct WidgetCardLayout {
    bool enabled = true;
    double x = 0.0;
    double y = 0.0;
    double width = 208.0;
    double height = 208.0;
    nlohmann::json extra = nlohmann::json::object();
};

struct WidgetCards {
    WidgetCardLayout clock;
    WidgetCardLayout calendar;
    WidgetCardLayout weather;
    WidgetCardLayout system;
    nlohmann::json extra = nlohmann::json::object();
};

struct WidgetsConfig {
    bool enabled = true;
    double scale = 1.0;
    WidgetCards cards;
    nlohmann::json extra = nlohmann::json::object();
};

struct AppConfig {
    int version = 1;
    std::vector<DockItem> items;
    std::vector<DockGroup> groups;
    AppSettings settings;
    WidgetsConfig widgets;
    nlohmann::json rawRoot = nlohmann::json::object();
};

class ConfigStore {
public:
    static std::filesystem::path DefaultV1ConfigPath();
    static std::filesystem::path DefaultNativeBackupConfigPath();
    static std::filesystem::path ResolveReadableConfigPath();

    static bool Parse(const std::string& jsonText, AppConfig& out, std::string* errorOut = nullptr);
    static std::string Serialize(const AppConfig& config, int indent = 2);

    static bool LoadReadOnly(const std::filesystem::path& path, AppConfig& out, std::string* errorOut = nullptr);
    static bool SaveToPath(const std::filesystem::path& path, const AppConfig& config, std::string* errorOut = nullptr);
};

} // namespace dg
