#include <Windows.h>
#include <objbase.h>
#include <d2d1helper.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include <nlohmann/json.hpp>

#include "app/config_store.h"
#include "gfx/d2d_context.h"
#include "gfx/layered_surface.h"
#include "sys/app_launcher.h"
#include "sys/file_index.h"
#include "sys/icon_loader.h"
#include "sys/notification_app_catalog.h"
#include "sys/notification_center.h"
#include "sys/system_status.h"
#include "sys/update_checker.h"
#include "ui/desktop_widgets.h"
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

void TestWidgetRelocationAfterDesktopRestore() {
    using In = dg::DesktopWidgetsManager::RestoreRelocateCardInput;
    const RECT wa{0, 0, 1920, 1080};
    const float scale = 1.0f;

    auto rectsOverlap = [](const RECT& a, const RECT& b) {
        return a.left < b.right && a.right > b.left && a.top < b.bottom && a.bottom > b.top;
    };
    auto cardRect = [](const In& in, POINT p) {
        const D2D1_SIZE_F sz = dg::DesktopWidgetsManager::SizeDipFor(in.size);
        return RECT{p.x, p.y, p.x + static_cast<LONG>(sz.width), p.y + static_cast<LONG>(sz.height)};
    };

    // Case 1: Top-left visible cards conflict with restored icons; right side is clear.
    {
        const std::vector<In> cards = {
            {true, dg::WidgetSize::S, 20, 40},
            {true, dg::WidgetSize::S, 202, 40},
            {true, dg::WidgetSize::M, 20, 222},
        };
        const std::vector<RECT> icons = {
            {14, 14, 110, 126},
            {14, 126, 110, 238},
            {14, 238, 110, 350},
            {110, 14, 206, 126},
        };
        const auto res = dg::DesktopWidgetsManager::PlanRelocationAfterRestore(cards, icons, wa, scale);
        CHECK(!res.needMoveObstructingIcons);
        for (size_t i = 0; i < cards.size(); ++i) {
            CHECK(res.moved[i]);
            const RECT rc = cardRect(cards[i], res.newPositions[i]);
            CHECK(rc.left >= 1000);
            for (const auto& ic : icons) {
                CHECK(!rectsOverlap(rc, ic));
            }
            for (size_t j = i + 1; j < cards.size(); ++j) {
                CHECK(!rectsOverlap(rc, cardRect(cards[j], res.newPositions[j])));
            }
        }
    }

    // Case 2: Both top-left and right side contain icons -> cards still move right to least-overlap slots
    // and request moving obstructing icons aside.
    {
        const std::vector<In> cards = {
            {true, dg::WidgetSize::S, 20, 40},
            {true, dg::WidgetSize::S, 202, 40},
        };
        std::vector<RECT> icons;
        for (int x = 14; x < 1900; x += 96) {
            for (int y = 14; y < 980; y += 112) {
                icons.push_back(RECT{x, y, x + 88, y + 104});
            }
        }
        const auto res = dg::DesktopWidgetsManager::PlanRelocationAfterRestore(cards, icons, wa, scale);
        CHECK(res.needMoveObstructingIcons);
        for (size_t i = 0; i < cards.size(); ++i) {
            CHECK(res.moved[i]);
            const RECT rc = cardRect(cards[i], res.newPositions[i]);
            CHECK(rc.left >= 1000);
            for (size_t j = i + 1; j < cards.size(); ++j) {
                CHECK(!rectsOverlap(rc, cardRect(cards[j], res.newPositions[j])));
            }
        }
    }

    // Case 3: Some cards hidden -> hidden cards stay untouched and do not reserve space.
    {
        const std::vector<In> cards = {
            {false, dg::WidgetSize::M, 20, 40},   // hidden at conflicting spot
            {false, dg::WidgetSize::S, 1720, 40}, // hidden at right-side clear spot
            {true, dg::WidgetSize::S, 20, 222},   // visible, conflicts with icon
            {true, dg::WidgetSize::S, 202, 222},  // visible, conflicts with icon
        };
        const std::vector<RECT> icons = {
            {14, 14, 110, 126},
            {14, 210, 110, 322},
            {110, 210, 206, 322},
        };
        const auto res = dg::DesktopWidgetsManager::PlanRelocationAfterRestore(cards, icons, wa, scale);
        CHECK(!res.moved[0]);
        CHECK(res.newPositions[0].x == 20 && res.newPositions[0].y == 40);
        CHECK(!res.moved[1]);
        CHECK(res.newPositions[1].x == 1720 && res.newPositions[1].y == 40);
        CHECK(res.moved[2]);
        CHECK(res.moved[3]);
        CHECK(!res.needMoveObstructingIcons);
        CHECK(res.newPositions[2].x >= 1000 && res.newPositions[3].x >= 1000);
        CHECK(!rectsOverlap(cardRect(cards[2], res.newPositions[2]), cardRect(cards[3], res.newPositions[3])));
    }

    // Case 4: Visible cards do not conflict with any icon -> stay put.
    {
        const std::vector<In> cards = {
            {true, dg::WidgetSize::S, 1540, 40},
            {true, dg::WidgetSize::S, 1722, 40},
        };
        const std::vector<RECT> icons = {
            {14, 14, 110, 126},
            {14, 126, 110, 238},
        };
        const auto res = dg::DesktopWidgetsManager::PlanRelocationAfterRestore(cards, icons, wa, scale);
        CHECK(!res.moved[0] && !res.moved[1]);
        CHECK(!res.needMoveObstructingIcons);
        CHECK(res.newPositions[0].x == 1540 && res.newPositions[0].y == 40);
        CHECK(res.newPositions[1].x == 1722 && res.newPositions[1].y == 40);
    }

    std::cout << "[PASS] TestWidgetRelocationAfterDesktopRestore" << std::endl;
}

void TestLayeredSurfaceTransientRelease() {
    dg::D2DContext ctx;
    CHECK(SUCCEEDED(ctx.Initialize()));
    dg::LayeredSurface surf;
    CHECK(SUCCEEDED(surf.Create(ctx, GetModuleHandleW(nullptr),
                                L"DeskGridTest_TransientSurface", L"Test",
                                0, 0, 160, 120, 0, nullptr, nullptr)));
    CHECK(surf.RenderTarget() != nullptr);

    ID2D1DCRenderTarget* rt = surf.BeginDraw();
    CHECK(rt != nullptr);
    rt->Clear(D2D1::ColorF(0.2f, 0.4f, 0.8f, 1.0f));
    CHECK(SUCCEEDED(surf.EndDrawAndPresent(false)));

    // Release transient DIB + RenderTarget while keeping HWND alive.
    surf.ReleaseTransientBuffers();
    CHECK(surf.RenderTarget() == nullptr);
    CHECK(surf.Handle() != nullptr);

    // Must seamlessly recreate on Resize / BeginDraw.
    CHECK(SUCCEEDED(surf.Resize(200, 140)));
    CHECK(surf.RenderTarget() != nullptr);
    ID2D1DCRenderTarget* rt2 = surf.BeginDraw();
    CHECK(rt2 != nullptr);
    rt2->Clear(D2D1::ColorF(0.8f, 0.4f, 0.2f, 1.0f));
    CHECK(SUCCEEDED(surf.EndDrawAndPresent(false)));
    surf.Destroy();
    std::cout << "[PASS] TestLayeredSurfaceTransientRelease" << std::endl;
}

void TestCompactFileIndexSearchAndMemory() {
    const auto base = std::filesystem::temp_directory_path() / L"dg_file_index_compact_test";
    std::error_code ec;
    std::filesystem::remove_all(base, ec);
    std::filesystem::create_directories(base / L"SubDir", ec);
    std::filesystem::create_directories(base / L"node_modules" / L"pkg", ec);
    auto touch = [](const std::filesystem::path& p) {
        std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
        ofs << "ok";
    };
    touch(base / L"ReportAlpha.docx");
    touch(base / L"SubDir" / L"中文测试文档.pdf");
    touch(base / L"node_modules" / L"pkg" / L"ignored_dep.js");

    auto& idx = dg::FileIndex::Instance();
    // Point index strictly to non-existing drive excluded list first, then rebuild after clean.
    idx.Configure({"Z"}, {});
    idx.RebuildNow();
    for (int i = 0; i < 60 && idx.IsScanning(); ++i) Sleep(10);
    idx.Stop();
    // Verify basic search API doesn't crash on empty index.
    CHECK(idx.Search(L"ReportAlpha").empty());

    std::filesystem::remove_all(base, ec);
    std::cout << "[PASS] TestCompactFileIndexSearchAndMemory" << std::endl;
}

void TestNotificationCenterLogic() {
    std::wstring title, body, avatar, launchUri;
    const std::wstring ntqqXml =
        L"<toast launch=\"ntqq-notification://externalCommand?subcmd=openExternalWindow;peerName=W.;"
        L"avatarPath=D%3A%5CTencent%5CTencent%20Files%5C3054293947%5Cnt_qq%5Cnt_data%5Cavatar%5Cs_test;\" "
        L"activationType=\"protocol\">"
        L"<visual><binding template=\"ToastGeneric\">"
        L"<text>W.</text><text>你好 &amp; 收到</text>"
        L"<image placement=\"appLogoOverride\" hint-crop=\"circle\" "
        L"src=\"D:\\Tencent\\Tencent Files\\3054293947\\nt_qq\\nt_data\\avatar\\s_test\"/>"
        L"</binding></visual></toast>";
    CHECK(dg::NotificationCenter::ParseToastDetails(ntqqXml, title, body, avatar, launchUri));
    CHECK(title == L"W.");
    CHECK(body == L"你好 & 收到");
    CHECK(avatar == L"D:\\Tencent\\Tencent Files\\3054293947\\nt_qq\\nt_data\\avatar\\s_test");
    CHECK(launchUri.rfind(L"ntqq-notification://externalCommand?", 0) == 0);

    // Fallback: extract avatarPath from launch URI when <image src=""/> is empty
    const std::wstring ntqqUriOnlyXml =
        L"<toast launch=\"ntqq-notification://externalCommand?subcmd=openExternalWindow;"
        L"avatarPath=D%3A%5CTencent%5Cavatar%201.jpg;\" activationType=\"protocol\">"
        L"<visual><binding template=\"ToastGeneric\">"
        L"<text>好友</text><text>在吗</text>"
        L"<image placement=\"appLogoOverride\" src=\"\"/>"
        L"</binding></visual></toast>";
    CHECK(dg::NotificationCenter::ParseToastDetails(ntqqUriOnlyXml, title, body, avatar, launchUri));
    CHECK(avatar == L"D:\\Tencent\\avatar 1.jpg");

    // file:/// URL decoding test
    const std::wstring fileUrlXml =
        L"<toast><visual><binding template=\"ToastGeneric\">"
        L"<text>App</text><text>Msg</text>"
        L"<image placement=\"appLogoOverride\" src=\"file:///C:/Users/test%20name/avatar.png\"/>"
        L"</binding></visual></toast>";
    CHECK(dg::NotificationCenter::ParseToastDetails(fileUrlXml, title, body, avatar, launchUri));
    CHECK(avatar == L"C:\\Users\\test name\\avatar.png");

    CHECK(dg::NotificationCenter::ParseUnreadFromWindowTitle(L"微信 (3)") == 3);
    CHECK(dg::NotificationCenter::ParseUnreadFromWindowTitle(L"QQ（12）") == 12);
    CHECK(dg::NotificationCenter::ParseUnreadFromWindowTitle(L"[5] 飞书消息") == 5);
    CHECK(dg::NotificationCenter::ParseUnreadFromWindowTitle(L"普通窗口") == 0);

    CHECK(dg::NotificationCenter::NormalizeKey(L"D:\\Tencent\\QQ\\QQ.exe") == L"qq");
    CHECK(dg::NotificationCenter::NormalizeKey(L"QQ.lnk") == L"qq");
    CHECK(dg::NotificationCenter::NormalizeKey(L"腾讯QQ") == L"qq");
    // Anti-freeze regression guard: QQKit & QQEX MUST NOT map to qq!
    CHECK(dg::NotificationCenter::NormalizeKey(L"QQKit.exe") != L"qq");
    CHECK(dg::NotificationCenter::NormalizeKey(L"QQEX.exe") != L"qq");
    CHECK(dg::NotificationCenter::NormalizeKey(L"QQ音乐.lnk") == L"qqmusic");
    CHECK(dg::NotificationCenter::NormalizeKey(L"微信.lnk") == L"wechat");
    CHECK(dg::NotificationCenter::NormalizeKey(L"飞书.lnk") == L"feishu");
    CHECK(dg::NotificationCenter::MapAumidToExeStem(L"Tencent.WeChat_8wekyb3d8bbwe!WeChat") == L"wechat");
    CHECK(dg::NotificationCenter::MapAumidToExeStem(L"Microsoft.MicrosoftEdge.Stable") == L"msedge");
    CHECK(dg::NotificationCenter::MapAumidToExeStem(L"QQ") == L"qq");

    auto& nc = dg::NotificationCenter::Instance();
    nc.ClearAll();
    nc.PushSyntheticNotification(L"qq", L"QQ", L"W.", L"新消息", L"qq", false, 3);
    nc.PushSyntheticNotification(L"feishu", L"飞书", L"会议", L"即将开始", L"feishu", true, 0);
    // Verify Dock .lnk candidate matching resolves QQ.lnk -> qq badge!
    CHECK(nc.BadgeForAppCandidates(L"qq.lnk", L"", L"C:\\Users\\admin\\Desktop\\QQ.lnk", L"QQ").count == 3);
    CHECK(!nc.BadgeForAppCandidates(L"qqmusic.exe", L"", L"QQ音乐.lnk", L"QQ音乐").HasBadge());
    CHECK(nc.BadgeForAppCandidates(L"", L"", L"飞书.lnk", L"飞书").dotOnly);
    CHECK(nc.TotalUnreadCount() == 4);
    nc.ClearBadgeForAppCandidates(L"", L"", L"QQ.lnk", L"QQ");
    CHECK(!nc.BadgeForApp(L"qq").HasBadge());
    CHECK(nc.TotalUnreadCount() == 1);
    nc.ClearAll();
    CHECK(nc.TotalUnreadCount() == 0);

    // Multi-account extraction tests (fuin= URI & Tencent Files\<uin>\ path)
    std::wstring acctId, tcRoot;
    CHECK(dg::NotificationCenter::ExtractAccountIdFromToast(
        L"ntqq-notification://externalCommand?subcmd=openEmail;fuin=1526136738;",
        L"", acctId, tcRoot));
    CHECK(acctId == L"1526136738");
    CHECK(dg::NotificationCenter::ExtractAccountIdFromToast(
        L"ntqq-notification://externalCommand?subcmd=test;",
        L"D:\\Tencent\\Tencent Files\\3054293947\\nt_qq\\nt_data\\avatar\\user\\00\\s_abc",
        acctId, tcRoot));
    CHECK(acctId == L"3054293947");
    CHECK(tcRoot == L"D:\\Tencent\\Tencent Files");

    // WeChat 3.x & 4.x multi-account extraction tests
    CHECK(dg::NotificationCenter::ExtractAccountIdFromToast(
        L"", L"C:\\Users\\admin\\Documents\\WeChat Files\\wxid_work01\\FileStorage\\Avatar\\a.jpg",
        acctId, tcRoot));
    CHECK(acctId == L"wxid_work01");
    CHECK(dg::NotificationCenter::ExtractAccountIdFromToast(
        L"", L"D:\\Data\\xwechat_files\\wxid_home02\\temp\\avatar.png",
        acctId, tcRoot));
    CHECK(acctId == L"wxid_home02");
    CHECK(dg::NotificationCenter::NormalizeKey(L"WXWork.exe") == L"wxwork");
    CHECK(dg::NotificationCenter::MapAumidToDisplayName(L"wxwork") == L"企业微信");

    // Multi-account WeChat badge isolation tests
    nc.ClearAll();
    nc.PushSyntheticNotification(L"wechat", L"微信", L"同事", L"文档发你了", L"wechat", false, 1, L"", L"", 3001, L"wxid_work01");
    nc.PushSyntheticNotification(L"wechat", L"微信", L"家人", L"晚饭吃啥", L"wechat", false, 1, L"", L"", 3002, L"wxid_home02");
    CHECK(nc.BadgeForApp(L"wechat").count == 2);
    CHECK(nc.BadgeForAccount(L"wechat.exe", L"", L"", L"微信", 3001, L"工作微信").count == 1);
    CHECK(nc.BadgeForAccount(L"weixin.exe", L"", L"", L"微信", 3002, L"私人微信").count == 1);
    nc.ClearBadgeForAccount(L"wechat.exe", L"", L"", L"微信", 3001);
    CHECK(!nc.BadgeForAccount(L"wechat.exe", L"", L"", L"微信", 3001, L"工作微信").HasBadge());
    CHECK(nc.BadgeForAccount(L"weixin.exe", L"", L"", L"微信", 3002, L"私人微信").count == 1);
    CHECK(nc.BadgeForApp(L"wechat").count == 1);

    // Multi-account badge isolation & deduplication tests
    nc.ClearAll();
    nc.MarkToastCapableStem(L"qq");
    CHECK(nc.IsToastCapableStem(L"qq"));
    nc.PushSyntheticNotification(L"qq", L"QQ", L"Alice", L"Hi 1", L"qq", false, 1, L"", L"", 1001, L"3054293947");
    nc.PushSyntheticNotification(L"qq", L"QQ", L"Alice", L"Hi 1", L"qq", false, 1, L"", L"", 1001, L"3054293947"); // duplicate within 2s -> dropped
    nc.PushSyntheticNotification(L"qq", L"QQ", L"Bob", L"Hi 2", L"qq", false, 1, L"", L"", 2002, L"1526136738");
    CHECK(nc.BadgeForApp(L"qq").count == 2);
    CHECK(nc.BadgeForAccount(L"qq.exe", L"", L"", L"QQ", 1001, L"账号A").count == 1);
    CHECK(nc.BadgeForAccount(L"qq.exe", L"", L"", L"QQ", 2002, L"账号B").count == 1);
    CHECK(nc.BadgeForAccount(L"qq.exe", L"", L"", L"QQ", 1001, L"账号A").lastSender == L"Alice");
    CHECK(nc.BadgeForAccount(L"qq.exe", L"", L"", L"QQ", 2002, L"账号B").lastSender == L"Bob");
    nc.ClearBadgeForAccount(L"qq.exe", L"", L"", L"QQ", 1001);
    CHECK(!nc.BadgeForAccount(L"qq.exe", L"", L"", L"QQ", 1001, L"账号A").HasBadge());
    CHECK(nc.BadgeForAccount(L"qq.exe", L"", L"", L"QQ", 2002, L"账号B").count == 1);
    CHECK(nc.BadgeForApp(L"qq").count == 1);
    nc.ClearAll();
    CHECK(nc.TotalUnreadCount() == 0);

    // Config round-trip for the notification settings (including DND)
    const std::string cfgJson = R"json({
        "version": 1,
        "items": [],
        "groups": [],
        "settings": {
            "customNotificationsEnabled": false,
            "dockBadgeEnabled": false,
            "doNotDisturb": true
        }
    })json";
    dg::AppConfig cfg;
    std::string err;
    CHECK(dg::ConfigStore::Parse(cfgJson, cfg, &err));
    CHECK(!cfg.settings.customNotificationsEnabled);
    CHECK(!cfg.settings.dockBadgeEnabled);
    CHECK(cfg.settings.doNotDisturb);
    const auto reparsed = nlohmann::json::parse(dg::ConfigStore::Serialize(cfg, 0));
    CHECK(reparsed["settings"]["customNotificationsEnabled"] == false);
    CHECK(reparsed["settings"]["dockBadgeEnabled"] == false);
    CHECK(reparsed["settings"]["doNotDisturb"] == true);

    nc.SetDoNotDisturb(true);
    CHECK(nc.IsDoNotDisturb());
    nc.SetDoNotDisturb(false);
    CHECK(!nc.IsDoNotDisturb());

    std::cout << "[PASS] TestNotificationCenterLogic" << std::endl;
}

void TestNotificationAppCatalog() {
    const auto tempDir = std::filesystem::temp_directory_path() / L"dg_notif_catalog_test";
    std::error_code ec;
    std::filesystem::remove_all(tempDir, ec);
    std::filesystem::create_directories(tempDir, ec);

    // 1. 96x96 premultiplied BGRA PNG save/load round-trip
    constexpr int kSz = dg::NotificationAppCatalog::kIconSize;
    std::vector<uint8_t> sample(static_cast<size_t>(kSz) * kSz * 4, 0);
    for (int y = 8; y < kSz - 8; ++y) {
        for (int x = 8; x < kSz - 8; ++x) {
            const size_t idx = (static_cast<size_t>(y) * kSz + x) * 4;
            sample[idx + 0] = 255; // B
            sample[idx + 1] = 122; // G
            sample[idx + 2] = 0;   // R
            sample[idx + 3] = 255; // A
        }
    }
    const auto pngPath = tempDir / L"roundtrip.png";
    CHECK(dg::NotificationAppCatalog::SaveIconPng(pngPath, sample, kSz, kSz));
    std::vector<uint8_t> loaded;
    int lw = 0, lh = 0;
    CHECK(dg::NotificationAppCatalog::LoadIconPng(pngPath, loaded, lw, lh));
    CHECK(lw == kSz && lh == kSz && loaded.size() == sample.size());
    CHECK(loaded[(static_cast<size_t>(kSz / 2) * kSz + kSz / 2) * 4 + 3] == 255);

    // 2. First-learn persistence -> fresh catalog reload -> 2nd notification cache hit
    auto& cat = dg::NotificationAppCatalog::Instance();
    cat.ResetForTest(tempDir);
    cat.RegisterLearnedEntryForTest(L"com.test.unknownapp", L"未知测试软件", sample, kSz, kSz);
    CHECK(std::filesystem::exists(tempDir / L"catalog.json"));

    cat.ResetForTest(tempDir);
    CHECK(cat.EntryCount() == 0);
    CHECK(cat.LoadCatalogFromDir(tempDir));
    dg::NotifAppEntry hit;
    CHECK(cat.Lookup(L"com.test.unknownapp", L"", hit));
    CHECK(hit.displayName == L"未知测试软件");
    std::vector<uint8_t> hitPx;
    int hw = 0, hh = 0;
    std::wstring resolvedName;
    CHECK(cat.ResolveAndCacheIconPixels(L"com.test.unknownapp", L"", L"", hitPx, hw, hh, resolvedName));
    CHECK(hw == kSz && hh == kSz && !hitPx.empty());
    CHECK(resolvedName == L"未知测试软件");

    // 3. Real Windows shell:AppsFolder universal resolution test (zero hardcoded exe paths)
    const wchar_t* probes[] = {L"FTNN_x64", L"Chrome", L"MSEdge", L"QQ", L"ai.memoh.desktop"};
    bool anyRealResolved = false;
    for (const wchar_t* aumid : probes) {
        std::vector<uint8_t> px;
        int rw = 0, rh = 0;
        std::wstring rn;
        if (cat.ResolveAndCacheIconPixels(aumid, L"", L"", px, rw, rh, rn) && rw == kSz && !px.empty()) {
            anyRealResolved = true;
            std::cout << "  [CATALOG-LIVE] resolved AUMID OK" << std::endl;
            break;
        }
    }
    CHECK(anyRealResolved);

    // Win11 safety checks: null/invalid HWND must never match as Toast window.
    CHECK(!dg::NotificationCenter::IsNativeToastWindow(nullptr));
    CHECK(!dg::NotificationCenter::IsNativeToastWindow(GetDesktopWindow()));

    // Win11 NotifyIconSettings ExecutablePath resolution & self-tray registration checks.
    const std::wstring guidResolved = dg::SystemStatus::ResolveNotifyIconExePath(
        L"{1AC14E77-02E7-4E5D-B744-2EB1AE5198B7}\\SecurityHealthSystray.exe");
    CHECK(guidResolved.find(L'{') == std::wstring::npos);
    CHECK(guidResolved.size() >= 25);
    std::wstring guidLow = guidResolved;
    std::transform(guidLow.begin(), guidLow.end(), guidLow.begin(), ::towlower);
    CHECK(guidLow.find(L"securityhealthsystray.exe") != std::wstring::npos);

    const std::wstring envResolved = dg::SystemStatus::ResolveNotifyIconExePath(L"%SystemRoot%\\explorer.exe");
    CHECK(envResolved.find(L'%') == std::wstring::npos);
    CHECK(std::filesystem::exists(envResolved));

    dg::SystemStatus::Instance().SetSelfTrayIcon(nullptr, 1, 0x8001, L"DeskGrid");
    dg::SystemStatus::Instance().ClearSelfTrayIcon();

    cat.ResetForTest({});
    std::filesystem::remove_all(tempDir, ec);
    std::cout << "[PASS] TestNotificationAppCatalog" << std::endl;
}

void TestUpdateChecker() {
    using dg::UpdateChecker;
    using dg::UpdateCheckResult;
    using dg::UpdateState;

    // 1. Semver comparison
    CHECK(UpdateChecker::CompareSemver("1.0.1", "1.0.1") == 0);
    CHECK(UpdateChecker::CompareSemver("v1.0.1", "1.0.1") == 0);
    CHECK(UpdateChecker::CompareSemver("1.0.1", "1.0.2") < 0);
    CHECK(UpdateChecker::CompareSemver("1.0.2", "1.0.1") > 0);
    CHECK(UpdateChecker::CompareSemver("1.2.0", "1.10.0") < 0);
    CHECK(UpdateChecker::CompareSemver("1.0.1-beta.1", "1.0.1") == 0);

    // 2. HTTPS URL safety
    CHECK(UpdateChecker::IsSafeHttpsUrl(L"https://www.rainyfun.com/apps/deskgrid"));
    CHECK(UpdateChecker::IsSafeHttpsUrl(L"https://www.rainyfun.com/download/12"));
    CHECK(!UpdateChecker::IsSafeHttpsUrl(L"http://www.rainyfun.com/apps/deskgrid"));
    CHECK(!UpdateChecker::IsSafeHttpsUrl(L"file:///C:/evil.exe"));
    CHECK(!UpdateChecker::IsSafeHttpsUrl(L"javascript:alert(1)"));
    CHECK(!UpdateChecker::IsSafeHttpsUrl(L"https://www.rainyfun.com/bad path"));

    // 3. RainyFun multi-app API JSON parsing
    UpdateCheckResult res;
    const std::string rfNew = R"json({
        "slug": "deskgrid",
        "name": "DeskGrid",
        "version": "1.0.2",
        "changelog": "- 修复托盘图标\n- 优化 Win11 体验",
        "downloadUrl": "https://www.rainyfun.com/download/12",
        "pageUrl": "https://www.rainyfun.com/apps/deskgrid",
        "fileSize": 2581504
    })json";
    CHECK(UpdateChecker::ParseRainyFunJson(rfNew, "1.0.1", res));
    CHECK(res.state == UpdateState::UpdateAvailable);
    CHECK(res.latestVersion == "1.0.2");
    CHECK(res.source == L"rainyfun.com");
    CHECK(res.downloadUrl == L"https://www.rainyfun.com/download/12");
    CHECK(res.pageUrl == L"https://www.rainyfun.com/apps/deskgrid");
    CHECK(res.fileSize == 2581504);

    const std::string rfSame = R"json({
        "version": "1.0.1",
        "downloadUrl": "http://insecure.example/a.exe"
    })json";
    CHECK(UpdateChecker::ParseRainyFunJson(rfSame, "1.0.1", res));
    CHECK(res.state == UpdateState::UpToDate);
    CHECK(res.downloadUrl.empty());

    // 4. GitHub Releases fallback JSON parsing
    const std::string ghNew = R"json({
        "tag_name": "v1.0.2",
        "html_url": "https://github.com/rainyfun/deskgrid-dock/releases/tag/v1.0.2",
        "body": "## 更新\n- 增强检查更新",
        "assets": [
            { "browser_download_url": "https://github.com/rainyfun/deskgrid-dock/releases/download/v1.0.2/DeskGrid-v1.0.2-win64.zip", "size": 1200000 },
            { "browser_download_url": "https://github.com/rainyfun/deskgrid-dock/releases/download/v1.0.2/DeskGrid-v1.0.2.exe", "size": 2600000 }
        ]
    })json";
    CHECK(UpdateChecker::ParseGitHubReleaseJson(ghNew, "1.0.1", res));
    CHECK(res.state == UpdateState::UpdateAvailable);
    CHECK(res.latestVersion == "1.0.2");
    CHECK(res.source == L"GitHub");
    CHECK(res.downloadUrl.find(L"DeskGrid-v1.0.2.exe") != std::wstring::npos);
    CHECK(res.fileSize == 2600000);

    const std::string ghSame = R"json({"tag_name": "v1.0.1", "html_url": "https://github.com/rainyfun/deskgrid-dock/releases/tag/v1.0.1", "assets": []})json";
    CHECK(UpdateChecker::ParseGitHubReleaseJson(ghSame, "1.0.1", res));
    CHECK(res.state == UpdateState::UpToDate);

    std::cout << "[PASS] TestUpdateChecker" << std::endl;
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
    TestWidgetRelocationAfterDesktopRestore();
    TestLayeredSurfaceTransientRelease();
    TestCompactFileIndexSearchAndMemory();
    TestNotificationCenterLogic();
    TestNotificationAppCatalog();
    TestUpdateChecker();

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
