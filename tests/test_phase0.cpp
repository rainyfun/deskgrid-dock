#include <Windows.h>
#include <objbase.h>
#include <d2d1helper.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <iostream>
#include <string>

#include <nlohmann/json.hpp>

#include "app/config_store.h"
#include "gfx/d2d_context.h"
#include "gfx/layered_surface.h"
#include "sys/app_launcher.h"
#include "sys/icon_loader.h"
#include "sys/system_status.h"
#include "ui/dock_magnify.h"
#include "ui/dock_window.h"
#include "ui/menubar_window.h"

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "[FAIL] line " << line << ": " << expr << std::endl;
        ++g_failures;
    }
}

#define CHECK(expr) Check((expr), #expr, __LINE__)

void TestConfigRoundTrip() {
    const std::string sample = R"json({
        "version": 1,
        "items": [
            {"id": "i1", "type": "app", "name": "Notepad++", "path": "C:\\Program Files\\Notepad++\\notepad++.exe", "customBadge": "beta"}
        ],
        "groups": [
            {"id": "g1", "name": "Tools", "children": ["i1"], "pinned": true}
        ],
        "library": {"extra": [1, 2, 3]},
        "settings": {
            "iconSize": 52,
            "magnifyScale": 1.65,
            "position": "bottom",
            "dockBottomOffset": 40,
            "autoHide": true,
            "hideTaskbar": true,
            "topMenuBar": true,
            "launchAtLogin": false,
            "theme": "dark",
            "organizeStorageDir": "D:\\Organized",
            "uiScale": "125%",
            "genieEffect": true,
            "genieMinimizeEffect": false,
            "genieOpenEffect": true,
            "genieCloseEffect": true,
            "genieDurationMs": 800,
            "hubShortcut": "Ctrl+Space",
            "dockRevealMode": "edge-hover",
            "dockRevealShortcut": "Alt+D",
            "futureFlag": "keep-me"
        },
        "widgets": {
            "enabled": true,
            "scale": 1.1,
            "weather": {"city": "Shanghai"},
            "cards": {
                "clock": {"enabled": true, "x": 22, "y": 51, "width": 208, "height": 208, "style": "analog"},
                "calendar": {"enabled": true, "x": 242, "y": 51, "width": 208, "height": 208},
                "weather": {"enabled": false, "x": 22, "y": 271, "width": 208, "height": 208},
                "system": {"enabled": true, "x": 242, "y": 271, "width": 208, "height": 208}
            }
        },
        "unknownTopLevel": {"hello": "world"}
    })json";

    dg::AppConfig cfg;
    std::string err;
    CHECK(dg::ConfigStore::Parse(sample, cfg, &err));
    CHECK(cfg.version == 1);
    CHECK(cfg.items.size() == 1);
    CHECK(cfg.items[0].name == "Notepad++");
    CHECK(cfg.settings.dockBottomOffset == 40);
    CHECK(cfg.widgets.cards.clock.x == 22.0);

    cfg.settings.dockBottomOffset = 48;
    const auto reparsed = nlohmann::json::parse(dg::ConfigStore::Serialize(cfg, 0));
    CHECK(reparsed["settings"]["dockBottomOffset"] == 48);
    CHECK(reparsed["settings"]["futureFlag"] == "keep-me");
    CHECK(reparsed["items"][0]["customBadge"] == "beta");
    CHECK(reparsed["library"]["extra"].size() == 3);
    CHECK(reparsed["unknownTopLevel"]["hello"] == "world");
    std::cout << "[PASS] TestConfigRoundTrip" << std::endl;
}

void TestLoadRealV1ConfigReadOnly() {
    dg::AppConfig cfg;
    std::string err;
    const bool ok = dg::ConfigStore::LoadReadOnly(dg::ConfigStore::DefaultV1ConfigPath(), cfg, &err);
    CHECK(ok);
    if (ok) {
        CHECK(cfg.items.size() == 26);
        CHECK(cfg.groups.size() == 2);
        CHECK(cfg.settings.dockBottomOffset == 32);
        std::cout << "[PASS] TestLoadRealV1ConfigReadOnly (items=" << cfg.items.size() << ")" << std::endl;
    }
}

void TestDockMagnifyInvariants() {
    const double maxSpan = 1792.0; // 70% of 2560
    const int n = 27;              // 26 apps + trash
    const std::vector<int> divs = {26};

    const auto fitted = dg::magnify::FitDockMetrics(n, 50.0, 1.75, maxSpan, divs);
    CHECK(fitted.baseSize >= dg::magnify::MIN_ICON_SIZE && fitted.baseSize <= 50.0);
    CHECK(fitted.maxScale >= 1.0 && fitted.maxScale <= 1.75);

    const auto peakSizes = dg::magnify::LayoutSizes(n, 0.0, 0.0, divs, fitted.baseSize, fitted.maxScale, maxSpan);
    const double peakSpan = dg::magnify::DockOuterSpan(peakSizes, divs);
    CHECK(peakSpan <= maxSpan + 0.05);

    // Center symmetry check on 5 items.
    const auto sym = dg::magnify::LayoutSizes(5, 500.0, 500.0, {}, 48.0, 1.75, 0.0);
    CHECK(std::abs(sym[0] - sym[4]) < 1e-6);
    CHECK(std::abs(sym[1] - sym[3]) < 1e-6);
    CHECK(sym[2] > sym[1] && sym[1] > sym[0]);

    const int hit = dg::magnify::NearestIndex(sym, 500.0, 500.0, {});
    CHECK(hit == 2);

    std::cout << "[PASS] TestDockMagnifyInvariants (fitted=" << fitted.baseSize
              << "px, maxScale=" << fitted.maxScale << ", peakSpan=" << peakSpan << ")" << std::endl;
}

void TestIconLoaderRealItems() {
    auto pc = dg::IconLoader::LoadMyComputer(96);
    CHECK(pc.HasVisiblePixels());

    auto trash = dg::IconLoader::LoadRecycleBin(true, 64);
    CHECK(trash.HasVisiblePixels());

    dg::AppConfig cfg;
    if (dg::ConfigStore::LoadReadOnly(dg::ConfigStore::ResolveReadableConfigPath(), cfg)) {
        size_t okCount = 0;
        size_t existingCount = 0;
        for (const auto& it : cfg.items) {
            const std::wstring path = dg::AppLauncher::Utf8ToWide(it.path);
            std::error_code ec;
            const bool isVirtual = (it.id == "my-computer" || it.id == "recycle-bin");
            if (isVirtual || (!path.empty() && std::filesystem::exists(path, ec))) {
                ++existingCount;
            }
            auto px = dg::IconLoader::LoadForDockItem(it.id, path, 96);
            if (px.HasVisiblePixels()) {
                ++okCount;
            }
        }
        CHECK(okCount >= existingCount);
        std::cout << "[PASS] TestIconLoaderRealItems (ok=" << okCount
                  << "/" << cfg.items.size() << ", existing=" << existingCount << ")" << std::endl;
    }
}

void TestSoftwareLayeredSurface() {
    dg::D2DContext ctx;
    HRESULT hr = ctx.Initialize();
    CHECK(SUCCEEDED(hr));
    CHECK(ctx.IsInitialized());

    dg::LayeredSurface surface;
    hr = surface.Create(
        ctx,
        GetModuleHandleW(nullptr),
        L"DeskGridNativeV2_SwTest",
        L"SW Test",
        -32000,
        -32000,
        240,
        80,
        WS_EX_NOACTIVATE);
    CHECK(SUCCEEDED(hr));

    ID2D1DCRenderTarget* rt = surface.BeginDraw();
    CHECK(rt != nullptr);
    if (rt) {
        rt->Clear(D2D1::ColorF(0, 0, 0, 0));
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br;
        rt->CreateSolidColorBrush(D2D1::ColorF(0.2f, 0.5f, 0.95f, 0.85f), &br);
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(10, 10, 230, 70), 16, 16), br.Get());
        hr = surface.EndDrawAndPresent(false);
        CHECK(SUCCEEDED(hr));
    }

    const auto tmpPng = std::filesystem::temp_directory_path() / L"dg_sw_test_surface.png";
    hr = surface.SavePng(tmpPng.wstring());
    CHECK(SUCCEEDED(hr));
    CHECK(std::filesystem::exists(tmpPng) && std::filesystem::file_size(tmpPng) > 100);
    std::error_code ec;
    std::filesystem::remove(tmpPng, ec);

    surface.Destroy();
    std::cout << "[PASS] TestSoftwareLayeredSurface (renderer=" << ctx.RendererNameUtf8() << ")" << std::endl;
}

void TestFallbackPathResolution() {
    // Existing file must return unchanged.
    const std::wstring selfPath = L"C:\\Windows\\explorer.exe";
    CHECK(dg::IconLoader::ResolveExistingOrFallbackPath(selfPath) == selfPath);

    // Non-existent path pointing to a known file on Desktop/Programs should resolve or gracefully stay original.
    const std::wstring fakeArchived = L"C:\\NonExistent_DeskGridArchive\\Google Chrome.lnk";
    const std::wstring resolved = dg::IconLoader::ResolveExistingOrFallbackPath(fakeArchived);
    CHECK(!resolved.empty());

    std::cout << "[PASS] TestFallbackPathResolution (resolved="
              << (resolved != fakeArchived ? "fallback-hit" : "graceful-original") << ")" << std::endl;
}

void TestRefreshRateGovernor() {
    CHECK(dg::DockWindow::ComputeBaseRefreshDivisor(60.0) == 1);
    CHECK(dg::DockWindow::ComputeBaseRefreshDivisor(120.0) == 1);
    CHECK(dg::DockWindow::ComputeBaseRefreshDivisor(144.0) == 1);
    CHECK(dg::DockWindow::ComputeBaseRefreshDivisor(200.0) == 1);
    CHECK(dg::DockWindow::ComputeBaseRefreshDivisor(240.0) == 2);
    CHECK(std::abs(dg::DockWindow::ComputeEffectiveHz(240.0, 2) - 120.0) < 0.01);
    CHECK(dg::DockWindow::ComputeBaseRefreshDivisor(360.0) == 2);
    CHECK(std::abs(dg::DockWindow::ComputeEffectiveHz(360.0, 2) - 180.0) < 0.01);
    CHECK(dg::DockWindow::ComputeBaseRefreshDivisor(480.0) == 3);
    CHECK(std::abs(dg::DockWindow::ComputeEffectiveHz(480.0, 3) - 160.0) < 0.01);
    std::cout << "[PASS] TestRefreshRateGovernor" << std::endl;
}

void TestSystemStatusAndTray() {
    auto& ss = dg::SystemStatus::Instance();
    const auto vol = ss.GetVolumeState(true);
    CHECK(vol.volume >= 0 && vol.volume <= 100);
    const auto bat = ss.GetBatteryState();
    CHECK(bat.percent >= 0 && bat.percent <= 100);
    const auto net = ss.GetNetworkState(true);
    CHECK(!net.type.empty());
    CHECK(net.hasWifiHardware == true);
    const auto wifiNets = ss.ListWifiNetworks(false);
    const auto ime = ss.GetImeState(nullptr);
    CHECK(!ime.label.empty());
    const auto trays = ss.ListTrayIcons(true, false);
    std::cout << "[PASS] TestSystemStatusAndTray (vol=" << vol.volume
              << "%, bat=" << bat.percent << "%, net=" << net.type
              << ", wifiHw=" << (net.hasWifiHardware ? "true" : "false")
              << ", wifiRadio=" << (net.wifiRadioOn ? "on" : "off")
              << ", wifiCount=" << wifiNets.size()
              << ", trays=" << trays.size() << ")" << std::endl;
    for (size_t i = 0; i < wifiNets.size() && i < 3; ++i) {
        std::cout << "  - Wi-Fi[" << i << "]: " << wifiNets[i].ssidUtf8
                  << " (" << wifiNets[i].signalQuality << "%"
                  << (wifiNets[i].secured ? ", secured" : ", open")
                  << (wifiNets[i].hasProfile ? ", saved" : "") << ")" << std::endl;
    }
}

void TestMenuBarSurface() {
    dg::D2DContext ctx;
    CHECK(SUCCEEDED(ctx.Initialize()));
    dg::MenuBarWindow mb(ctx);
    CHECK(mb.Initialize(GetModuleHandleW(nullptr), false, false, false));
    const auto tmpPng = std::filesystem::temp_directory_path() / L"dg_mb_test.png";
    CHECK(mb.RenderPreview(dg::MenuBarPopup::ControlCenter, false, tmpPng.wstring()));
    CHECK(std::filesystem::exists(tmpPng) && std::filesystem::file_size(tmpPng) > 500);
    std::error_code ec;
    std::filesystem::remove(tmpPng, ec);
    mb.Destroy();
    std::cout << "[PASS] TestMenuBarSurface" << std::endl;
}

} // namespace

int main() {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    TestConfigRoundTrip();
    TestLoadRealV1ConfigReadOnly();
    TestDockMagnifyInvariants();
    TestIconLoaderRealItems();
    TestSoftwareLayeredSurface();
    TestFallbackPathResolution();
    TestRefreshRateGovernor();
    TestSystemStatusAndTray();
    TestMenuBarSurface();

    if (SUCCEEDED(comHr)) {
        CoUninitialize();
    }

    if (g_failures > 0) {
        std::cerr << "TESTS FAILED: " << g_failures << std::endl;
        return 1;
    }
    std::cout << "ALL_DOCK_M1_TESTS_PASSED" << std::endl;
    return 0;
}
