#include "app/config_store.h"

#include <Windows.h>
#include <ShlObj.h>

#include <algorithm>
#include <fstream>
#include <sstream>
#include <unordered_set>

namespace dg {

namespace {

using nlohmann::json;

template <typename T>
void ReadField(const json& obj, const char* key, T& target) {
    if (!obj.is_object()) return;
    auto it = obj.find(key);
    if (it == obj.end() || it->is_null()) return;
    try {
        target = it->get<T>();
    } catch (...) {
    }
}

json ExtractExtra(const json& obj, const std::unordered_set<std::string>& knownKeys) {
    json extra = json::object();
    if (!obj.is_object()) return extra;
    for (auto it = obj.begin(); it != obj.end(); ++it) {
        if (knownKeys.find(it.key()) == knownKeys.end()) {
            extra[it.key()] = it.value();
        }
    }
    return extra;
}

void MergeExtra(json& obj, const json& extra) {
    if (!extra.is_object()) return;
    for (auto it = extra.begin(); it != extra.end(); ++it) {
        if (!obj.contains(it.key())) {
            obj[it.key()] = it.value();
        }
    }
}

WidgetCardLayout ParseCard(const json& cardsObj, const char* name) {
    WidgetCardLayout card;
    if (!cardsObj.is_object() || !cardsObj.contains(name) || !cardsObj[name].is_object()) {
        return card;
    }
    const json& c = cardsObj[name];
    ReadField(c, "enabled", card.enabled);
    ReadField(c, "x", card.x);
    ReadField(c, "y", card.y);
    ReadField(c, "width", card.width);
    ReadField(c, "height", card.height);
    card.extra = ExtractExtra(c, {"enabled", "x", "y", "width", "height"});
    return card;
}

json SerializeCard(const WidgetCardLayout& card) {
    json c = {
        {"enabled", card.enabled},
        {"x", card.x},
        {"y", card.y},
        {"width", card.width},
        {"height", card.height},
    };
    MergeExtra(c, card.extra);
    return c;
}

} // namespace

std::filesystem::path ConfigStore::DefaultV1ConfigPath() {
    PWSTR appData = nullptr;
    std::filesystem::path dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appData)) && appData) {
        dir = std::filesystem::path(appData) / L"deskgrid-dock" / L"deskgrid-data.json";
        CoTaskMemFree(appData);
        return dir;
    }
    wchar_t buf[MAX_PATH]{};
    DWORD n = GetEnvironmentVariableW(L"APPDATA", buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        return std::filesystem::path(buf) / L"deskgrid-dock" / L"deskgrid-data.json";
    }
    return {};
}

std::filesystem::path ConfigStore::DefaultNativeBackupConfigPath() {
    PWSTR appData = nullptr;
    std::filesystem::path dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appData)) && appData) {
        dir = std::filesystem::path(appData) / L"deskgrid-dock-native" / L"deskgrid-data.json";
        CoTaskMemFree(appData);
        return dir;
    }
    wchar_t buf[MAX_PATH]{};
    DWORD n = GetEnvironmentVariableW(L"APPDATA", buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        return std::filesystem::path(buf) / L"deskgrid-dock-native" / L"deskgrid-data.json";
    }
    return {};
}

std::filesystem::path ConfigStore::ResolveReadableConfigPath() {
    std::error_code ec;
    const auto nativePath = DefaultNativeBackupConfigPath();
    if (!nativePath.empty() && std::filesystem::exists(nativePath, ec)) {
        return nativePath;
    }
    const auto v1Path = DefaultV1ConfigPath();
    if (!v1Path.empty() && std::filesystem::exists(v1Path, ec)) {
        return v1Path;
    }
    wchar_t exeBuf[MAX_PATH * 2]{};
    const DWORD n = GetModuleFileNameW(nullptr, exeBuf, static_cast<DWORD>(std::size(exeBuf)));
    if (n > 0 && n < std::size(exeBuf)) {
        const auto besideExe = std::filesystem::path(exeBuf).parent_path() / L"deskgrid-data.json";
        if (std::filesystem::exists(besideExe, ec)) {
            return besideExe;
        }
    }
    return nativePath.empty() ? v1Path : nativePath;
}

bool ConfigStore::Parse(const std::string& jsonText, AppConfig& out, std::string* errorOut) {
    try {
        json root = json::parse(jsonText);
        if (!root.is_object()) {
            if (errorOut) *errorOut = "Root JSON value is not an object";
            return false;
        }

        AppConfig cfg;
        cfg.rawRoot = root;
        ReadField(root, "version", cfg.version);

        if (root.contains("items") && root["items"].is_array()) {
            const std::unordered_set<std::string> known = {"id", "type", "name", "path"};
            for (const auto& entry : root["items"]) {
                if (!entry.is_object()) continue;
                DockItem item;
                ReadField(entry, "id", item.id);
                ReadField(entry, "type", item.type);
                ReadField(entry, "name", item.name);
                ReadField(entry, "path", item.path);
                item.extra = ExtractExtra(entry, known);
                cfg.items.push_back(std::move(item));
            }
        }

        if (root.contains("groups") && root["groups"].is_array()) {
            const std::unordered_set<std::string> known = {"id", "name", "children"};
            for (const auto& entry : root["groups"]) {
                if (!entry.is_object()) continue;
                DockGroup group;
                ReadField(entry, "id", group.id);
                ReadField(entry, "name", group.name);
                if (entry.contains("children") && entry["children"].is_array()) {
                    group.children = entry["children"];
                }
                group.extra = ExtractExtra(entry, known);
                cfg.groups.push_back(std::move(group));
            }
        }

        if (root.contains("settings") && root["settings"].is_object()) {
            const json& s = root["settings"];
            const std::unordered_set<std::string> known = {
                "iconSize", "magnifyScale", "position", "dockBottomOffset", "dockMaxSpanRatio", "dockGlassOpacity", "autoHide",
                "hideTaskbar", "topMenuBar", "topBarShowWeather", "topBarShowNetwork",
                "topBarShowVolume", "topBarShowBattery", "topBarShowIme",
                "topBarShowSeconds", "topBarHideOnFullscreen", "launchAtLogin", "theme", "organizeStorageDir",
                "uiScale", "genieEffect", "genieMinimizeEffect", "genieOpenEffect",
                "genieCloseEffect", "genieDurationMs", "hubShortcut", "dockRevealMode",
                "dockRevealShortcut", "settingsShortcut", "spotlightShortcut", "indexDrives", "indexExcludedDirs", "leftToolOrder", "rightStackOrder", "newWindowTrigger",
                "hoverSwitcherEnabled", "dragReorderEnabled", "desktopWidgetsEnabled",
                "customNotificationsEnabled", "dockBadgeEnabled", "doNotDisturb"
            };
            ReadField(s, "iconSize", cfg.settings.iconSize);
            ReadField(s, "magnifyScale", cfg.settings.magnifyScale);
            ReadField(s, "position", cfg.settings.position);
            ReadField(s, "dockBottomOffset", cfg.settings.dockBottomOffset);
            cfg.settings.dockBottomOffset = std::clamp(cfg.settings.dockBottomOffset, 0, 96);
            ReadField(s, "dockMaxSpanRatio", cfg.settings.dockMaxSpanRatio);
            cfg.settings.dockMaxSpanRatio = std::clamp(cfg.settings.dockMaxSpanRatio, 0.55, 0.94);
            ReadField(s, "dockGlassOpacity", cfg.settings.dockGlassOpacity);
            cfg.settings.dockGlassOpacity = std::clamp(cfg.settings.dockGlassOpacity, 0.55, 0.98);
            ReadField(s, "autoHide", cfg.settings.autoHide);
            ReadField(s, "hideTaskbar", cfg.settings.hideTaskbar);
            ReadField(s, "topMenuBar", cfg.settings.topMenuBar);
            ReadField(s, "topBarShowWeather", cfg.settings.topBarShowWeather);
            ReadField(s, "topBarShowNetwork", cfg.settings.topBarShowNetwork);
            ReadField(s, "topBarShowVolume", cfg.settings.topBarShowVolume);
            ReadField(s, "topBarShowBattery", cfg.settings.topBarShowBattery);
            ReadField(s, "topBarShowIme", cfg.settings.topBarShowIme);
            ReadField(s, "topBarShowSeconds", cfg.settings.topBarShowSeconds);
            ReadField(s, "topBarHideOnFullscreen", cfg.settings.topBarHideOnFullscreen);
            ReadField(s, "launchAtLogin", cfg.settings.launchAtLogin);
            ReadField(s, "theme", cfg.settings.theme);
            ReadField(s, "organizeStorageDir", cfg.settings.organizeStorageDir);
            ReadField(s, "uiScale", cfg.settings.uiScale);
            ReadField(s, "genieEffect", cfg.settings.genieEffect);
            ReadField(s, "genieMinimizeEffect", cfg.settings.genieMinimizeEffect);
            ReadField(s, "genieOpenEffect", cfg.settings.genieOpenEffect);
            ReadField(s, "genieCloseEffect", cfg.settings.genieCloseEffect);
            ReadField(s, "genieDurationMs", cfg.settings.genieDurationMs);
            ReadField(s, "hubShortcut", cfg.settings.hubShortcut);
            ReadField(s, "dockRevealMode", cfg.settings.dockRevealMode);
            ReadField(s, "dockRevealShortcut", cfg.settings.dockRevealShortcut);
            ReadField(s, "settingsShortcut", cfg.settings.settingsShortcut);
            ReadField(s, "spotlightShortcut", cfg.settings.spotlightShortcut);
            if (s.contains("indexDrives") && s["indexDrives"].is_array()) {
                std::vector<std::string> cleanDrives;
                for (const auto& el : s["indexDrives"]) {
                    if (!el.is_string()) continue;
                    std::string d = el.get<std::string>();
                    if (d.empty()) continue;
                    char ch = static_cast<char>(std::toupper(static_cast<unsigned char>(d[0])));
                    if (ch >= 'A' && ch <= 'Z') {
                        std::string norm(1, ch);
                        if (std::find(cleanDrives.begin(), cleanDrives.end(), norm) == cleanDrives.end()) {
                            cleanDrives.push_back(std::move(norm));
                        }
                    }
                }
                std::sort(cleanDrives.begin(), cleanDrives.end());
                cfg.settings.indexDrives = std::move(cleanDrives);
            }
            if (s.contains("indexExcludedDirs") && s["indexExcludedDirs"].is_array()) {
                std::vector<std::string> cleanDirs;
                for (const auto& el : s["indexExcludedDirs"]) {
                    if (!el.is_string()) continue;
                    std::string p = el.get<std::string>();
                    while (p.size() > 3 && (p.back() == '\\' || p.back() == '/')) p.pop_back();
                    if (!p.empty() && std::find(cleanDirs.begin(), cleanDirs.end(), p) == cleanDirs.end()) {
                        cleanDirs.push_back(std::move(p));
                    }
                }
                cfg.settings.indexExcludedDirs = std::move(cleanDirs);
            }
            if (s.contains("leftToolOrder") && s["leftToolOrder"].is_array()) {
                std::vector<std::string> clean;
                const std::string valid[3] = {"spotlight", "organizer", "settings"};
                for (const auto& el : s["leftToolOrder"]) {
                    if (!el.is_string()) continue;
                    const std::string v = el.get<std::string>();
                    const bool isOk = (v == valid[0] || v == valid[1] || v == valid[2]);
                    if (isOk && std::find(clean.begin(), clean.end(), v) == clean.end()) {
                        clean.push_back(v);
                    }
                }
                for (const auto& v : valid) {
                    if (std::find(clean.begin(), clean.end(), v) == clean.end()) {
                        clean.push_back(v);
                    }
                }
                cfg.settings.leftToolOrder = std::move(clean);
            }
            if (s.contains("rightStackOrder") && s["rightStackOrder"].is_array()) {
                std::vector<std::string> cleanRight;
                for (const auto& el : s["rightStackOrder"]) {
                    if (!el.is_string()) continue;
                    const std::string v = el.get<std::string>();
                    if (!v.empty() && std::find(cleanRight.begin(), cleanRight.end(), v) == cleanRight.end()) {
                        cleanRight.push_back(v);
                    }
                }
                cfg.settings.rightStackOrder = std::move(cleanRight);
            }
            ReadField(s, "newWindowTrigger", cfg.settings.newWindowTrigger);
            ReadField(s, "hoverSwitcherEnabled", cfg.settings.hoverSwitcherEnabled);
            ReadField(s, "dragReorderEnabled", cfg.settings.dragReorderEnabled);
            ReadField(s, "desktopWidgetsEnabled", cfg.settings.desktopWidgetsEnabled);
            ReadField(s, "customNotificationsEnabled", cfg.settings.customNotificationsEnabled);
            ReadField(s, "dockBadgeEnabled", cfg.settings.dockBadgeEnabled);
            ReadField(s, "doNotDisturb", cfg.settings.doNotDisturb);
            cfg.settings.extra = ExtractExtra(s, known);
        }

        if (root.contains("widgets") && root["widgets"].is_object()) {
            const json& w = root["widgets"];
            ReadField(w, "enabled", cfg.widgets.enabled);
            ReadField(w, "scale", cfg.widgets.scale);
            if (w.contains("cards") && w["cards"].is_object()) {
                const json& cards = w["cards"];
                cfg.widgets.cards.clock = ParseCard(cards, "clock");
                cfg.widgets.cards.calendar = ParseCard(cards, "calendar");
                cfg.widgets.cards.weather = ParseCard(cards, "weather");
                cfg.widgets.cards.system = ParseCard(cards, "system");
                cfg.widgets.cards.extra = ExtractExtra(cards, {"clock", "calendar", "weather", "system"});
            }
            cfg.widgets.extra = ExtractExtra(w, {"enabled", "scale", "cards"});
        }

        out = std::move(cfg);
        return true;
    } catch (const std::exception& ex) {
        if (errorOut) *errorOut = ex.what();
        return false;
    }
}

std::string ConfigStore::Serialize(const AppConfig& config, int indent) {
    json root = config.rawRoot.is_object() ? config.rawRoot : json::object();
    root["version"] = config.version;

    json itemsJson = json::array();
    for (const auto& item : config.items) {
        json entry = {
            {"id", item.id},
            {"type", item.type},
            {"name", item.name},
            {"path", item.path},
        };
        MergeExtra(entry, item.extra);
        itemsJson.push_back(std::move(entry));
    }
    root["items"] = std::move(itemsJson);

    json groupsJson = json::array();
    for (const auto& group : config.groups) {
        json entry = {
            {"id", group.id},
            {"name", group.name},
            {"children", group.children.is_array() ? group.children : json::array()},
        };
        MergeExtra(entry, group.extra);
        groupsJson.push_back(std::move(entry));
    }
    root["groups"] = std::move(groupsJson);

    json settingsJson = {
        {"iconSize", config.settings.iconSize},
        {"magnifyScale", config.settings.magnifyScale},
        {"position", config.settings.position},
        {"dockBottomOffset", std::clamp(config.settings.dockBottomOffset, 0, 96)},
        {"dockMaxSpanRatio", std::clamp(config.settings.dockMaxSpanRatio, 0.55, 0.94)},
        {"dockGlassOpacity", std::clamp(config.settings.dockGlassOpacity, 0.55, 0.98)},
        {"autoHide", config.settings.autoHide},
        {"hideTaskbar", config.settings.hideTaskbar},
        {"topMenuBar", config.settings.topMenuBar},
        {"topBarShowWeather", config.settings.topBarShowWeather},
        {"topBarShowNetwork", config.settings.topBarShowNetwork},
        {"topBarShowVolume", config.settings.topBarShowVolume},
        {"topBarShowBattery", config.settings.topBarShowBattery},
        {"topBarShowIme", config.settings.topBarShowIme},
        {"topBarShowSeconds", config.settings.topBarShowSeconds},
        {"topBarHideOnFullscreen", config.settings.topBarHideOnFullscreen},
        {"launchAtLogin", config.settings.launchAtLogin},
        {"theme", config.settings.theme},
        {"organizeStorageDir", config.settings.organizeStorageDir},
        {"uiScale", config.settings.uiScale},
        {"genieEffect", config.settings.genieEffect},
        {"genieMinimizeEffect", config.settings.genieMinimizeEffect},
        {"genieOpenEffect", config.settings.genieOpenEffect},
        {"genieCloseEffect", config.settings.genieCloseEffect},
        {"genieDurationMs", config.settings.genieDurationMs},
        {"hubShortcut", config.settings.hubShortcut},
        {"dockRevealMode", config.settings.dockRevealMode},
        {"dockRevealShortcut", config.settings.dockRevealShortcut},
        {"settingsShortcut", config.settings.settingsShortcut},
        {"spotlightShortcut", config.settings.spotlightShortcut},
        {"indexDrives", config.settings.indexDrives},
        {"indexExcludedDirs", config.settings.indexExcludedDirs},
        {"leftToolOrder", config.settings.leftToolOrder},
        {"rightStackOrder", config.settings.rightStackOrder},
        {"newWindowTrigger", config.settings.newWindowTrigger},
        {"hoverSwitcherEnabled", config.settings.hoverSwitcherEnabled},
        {"dragReorderEnabled", config.settings.dragReorderEnabled},
        {"desktopWidgetsEnabled", config.settings.desktopWidgetsEnabled},
        {"customNotificationsEnabled", config.settings.customNotificationsEnabled},
        {"dockBadgeEnabled", config.settings.dockBadgeEnabled},
        {"doNotDisturb", config.settings.doNotDisturb},
    };
    MergeExtra(settingsJson, config.settings.extra);
    root["settings"] = std::move(settingsJson);

    json cardsJson = {
        {"clock", SerializeCard(config.widgets.cards.clock)},
        {"calendar", SerializeCard(config.widgets.cards.calendar)},
        {"weather", SerializeCard(config.widgets.cards.weather)},
        {"system", SerializeCard(config.widgets.cards.system)},
    };
    MergeExtra(cardsJson, config.widgets.cards.extra);

    json widgetsJson = {
        {"enabled", config.widgets.enabled},
        {"scale", config.widgets.scale},
        {"cards", std::move(cardsJson)},
    };
    MergeExtra(widgetsJson, config.widgets.extra);
    root["widgets"] = std::move(widgetsJson);

    return root.dump(indent, ' ', false, nlohmann::json::error_handler_t::replace);
}

bool ConfigStore::LoadReadOnly(const std::filesystem::path& path, AppConfig& out, std::string* errorOut) {
    if (path.empty()) {
        if (errorOut) *errorOut = "Config path is empty";
        return false;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) {
        if (errorOut) *errorOut = "Failed to open config file";
        return false;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return Parse(ss.str(), out, errorOut);
}

bool ConfigStore::SaveToPath(const std::filesystem::path& path, const AppConfig& config, std::string* errorOut) {
    if (path.empty()) {
        if (errorOut) *errorOut = "Save path is empty";
        return false;
    }
    std::error_code ec;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        if (errorOut) *errorOut = "Failed to open config file for writing";
        return false;
    }
    const std::string text = Serialize(config, 2);
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    return out.good();
}

} // namespace dg
