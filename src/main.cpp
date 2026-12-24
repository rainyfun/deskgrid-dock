#include <Windows.h>
#include <Psapi.h>
#include <dwmapi.h>
#include <shellapi.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <iostream>
#include <string>

#include <nlohmann/json.hpp>

#include "app/config_store.h"
#include "app/logger.h"
#include "app/single_instance.h"
#include "gfx/d2d_context.h"
#include "ui/dock_window.h"

namespace {

double BytesToMB(SIZE_T bytes) {
    return std::round((static_cast<double>(bytes) / (1024.0 * 1024.0)) * 100.0) / 100.0;
}

void WriteStdoutLine(const std::string& line) {
    DWORD written = 0;
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    if (hOut && hOut != INVALID_HANDLE_VALUE) {
        WriteFile(hOut, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
        return;
    }
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        FILE* dummy = nullptr;
        freopen_s(&dummy, "CONOUT$", "w", stdout);
        std::cout << line << std::flush;
    }
}

int RunSmoke(HINSTANCE hInstance) {
    const auto t0 = std::chrono::steady_clock::now();

    dg::D2DContext ctx;
    HRESULT hr = ctx.Initialize();
    if (FAILED(hr)) {
        WriteStdoutLine(nlohmann::json{{"ok", false}, {"stage", "d2d_init"}, {"hr", static_cast<unsigned long>(hr)}}.dump() + "\n");
        return 2;
    }

    dg::AppConfig cfg;
    std::string cfgErr;
    const bool cfgOk = dg::ConfigStore::LoadReadOnly(dg::ConfigStore::ResolveReadableConfigPath(), cfg, &cfgErr);
    if (!cfgOk) {
        WriteStdoutLine(nlohmann::json{{"ok", false}, {"stage", "config_load"}, {"error", cfgErr}}.dump() + "\n");
        return 3;
    }

    const auto tCore = std::chrono::steady_clock::now();
    dg::DockWindow dock(ctx);
    const bool initOk = dock.Initialize(hInstance, cfg, /*showWindow=*/false, /*addTrayIcon=*/false);
    const auto t1 = std::chrono::steady_clock::now();

    if (!initOk) {
        WriteStdoutLine(nlohmann::json{{"ok", false}, {"stage", "dock_init"}}.dump() + "\n");
        return 4;
    }

    // Measure memory after full dock + 26 icons loaded and 1st frame rendered.
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc));

    const double coreMs = std::round(std::chrono::duration<double, std::milli>(tCore - t0).count() * 100.0) / 100.0;
    const double iconsAndDockMs = std::round(std::chrono::duration<double, std::milli>(t1 - tCore).count() * 100.0) / 100.0;
    const double totalMs = std::round(std::chrono::duration<double, std::milli>(t1 - t0).count() * 100.0) / 100.0;

    // 60-frame continuous Draw + UpdateLayeredWindow throughput benchmark.
    const auto bf0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 60; ++i) {
        dock.RenderWithHoverIndex(i % static_cast<int>((std::max)(size_t{1}, cfg.items.size())), true);
    }
    const auto bf1 = std::chrono::steady_clock::now();
    const double avgFrameMs = std::round((std::chrono::duration<double, std::milli>(bf1 - bf0).count() / 60.0) * 100.0) / 100.0;
    const double maxFps = avgFrameMs > 0.001 ? std::round((1000.0 / avgFrameMs) * 10.0) / 10.0 : 0.0;

    nlohmann::json out = {
        {"ok", true},
        {"renderer", ctx.RendererNameUtf8()},
        {"displayHz", std::round(dock.DisplayRefreshHz() * 10.0) / 10.0},
        {"targetHz", std::round(dock.TargetRefreshHz() * 10.0) / 10.0},
        {"effectiveDivisor", dock.EffectiveDivisor()},
        {"syncMode", dock.ShouldUseDwmFlush() ? "dwm-vsync" : "high-res-timer"},
        {"coreInitMs", coreMs},
        {"iconsAndDockMs", iconsAndDockMs},
        {"startupMs", totalMs},
        {"avgFrameMs", avgFrameMs},
        {"maxFpsCapacity", maxFps},
        {"privateMB", BytesToMB(pmc.PrivateUsage)},
        {"workingSetMB", BytesToMB(pmc.WorkingSetSize)},
        {"itemsCount", cfg.items.size()},
        {"loadedIcons", dock.LoadedIconCount()},
        {"fittedBaseSize", dock.LastBaseSize()},
        {"fittedMaxScale", dock.LastMaxScale()},
        {"winW", dock.Surface().Width()},
        {"winH", dock.Surface().Height()},
        {"isDark", dock.IsDarkTheme()},
        {"dockBottomOffset", cfg.settings.dockBottomOffset},
    };
    dock.Destroy();
    WriteStdoutLine(out.dump() + "\n");
    return 0;
}

int RunRenderPreview(HINSTANCE hInstance, const std::wstring& outPath, bool forceDark, int hoverIndex) {
    dg::D2DContext ctx;
    if (FAILED(ctx.Initialize())) return 2;

    dg::AppConfig cfg;
    if (!dg::ConfigStore::LoadReadOnly(dg::ConfigStore::ResolveReadableConfigPath(), cfg)) return 3;
    cfg.settings.theme = forceDark ? "dark" : "light";

    dg::DockWindow dock(ctx);
    if (!dock.Initialize(hInstance, cfg, /*showWindow=*/false, /*addTrayIcon=*/false)) return 4;

    dock.SetPreviewRunningStatesForRender(/*activeIndex=*/1, /*minimizedIndex=*/3);
    dock.RenderWithHoverIndex(hoverIndex, /*updateWindow=*/false);

    const bool saved = dock.SavePreviewPng(outPath);
    dock.Destroy();
    WriteStdoutLine(nlohmann::json{{"ok", saved}, {"saved", saved}}.dump() + "\n");
    return saved ? 0 : 5;
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool comOwned = SUCCEEDED(comHr);

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);

    bool smoke = false;
    bool renderPreview = false;
    bool forceDark = false;
    int hoverIndex = 11; // AutoCAD / middle icon showcase
    std::wstring previewPath;

    if (argv) {
        for (int i = 1; i < argc; ++i) {
            const std::wstring arg(argv[i]);
            if (arg == L"--smoke") {
                smoke = true;
            } else if (arg == L"--render-preview" && i + 1 < argc) {
                renderPreview = true;
                previewPath = argv[++i];
            } else if (arg == L"--dark") {
                forceDark = true;
            } else if (arg == L"--hover" && i + 1 < argc) {
                hoverIndex = _wtoi(argv[++i]);
            }
        }
        LocalFree(argv);
    }

    if (smoke) {
        const int rc = RunSmoke(hInstance);
        if (comOwned) CoUninitialize();
        return rc;
    }

    if (renderPreview) {
        const int rc = RunRenderPreview(hInstance, previewPath, forceDark, hoverIndex);
        if (comOwned) CoUninitialize();
        return rc;
    }

    dg::SingleInstance single;
    if (!single.IsPrimary()) {
        if (comOwned) CoUninitialize();
        return 0;
    }

    dg::Logger::Instance().Info("DeskGrid Native Dock v2 starting");

    dg::D2DContext ctx;
    if (FAILED(ctx.Initialize())) {
        dg::Logger::Instance().Error("Failed to initialize D2DContext");
        if (comOwned) CoUninitialize();
        return 1;
    }

    dg::AppConfig cfg;
    if (!dg::ConfigStore::LoadReadOnly(dg::ConfigStore::ResolveReadableConfigPath(), cfg)) {
        dg::Logger::Instance().Warn("Failed to load v1 config, using empty default Dock");
    }

    dg::DockWindow dock(ctx);
    if (!dock.Initialize(hInstance, cfg, /*showWindow=*/true, /*addTrayIcon=*/true)) {
        dg::Logger::Instance().Error("Failed to initialize DockWindow");
        if (comOwned) CoUninitialize();
        return 2;
    }

    // Optional high-resolution waitable timer for mixed-Hz monitors or DwmFlush fallback.
    HANDLE waitTimer = CreateWaitableTimerExW(
        nullptr,
        nullptr,
        CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
        TIMER_ALL_ACCESS);
    auto sleepRemainingSec = [&](double sec) {
        if (sec <= 0.0002) return;
        if (waitTimer) {
            LARGE_INTEGER due{};
            due.QuadPart = -static_cast<LONGLONG>(sec * 10000000.0);
            if (SetWaitableTimer(waitTimer, &due, 0, nullptr, nullptr, FALSE)) {
                WaitForSingleObject(waitTimer, 50);
                return;
            }
        }
        if (sec >= 0.001) {
            Sleep(static_cast<DWORD>(sec * 1000.0));
        }
    };

    MSG msg{};
    bool running = true;
    auto lastTick = std::chrono::steady_clock::now();

    while (running) {
        if (!dock.IsAnimating()) {
            // Idle: block inside OS scheduler -> 0.00% CPU usage.
            const BOOL gm = GetMessageW(&msg, nullptr, 0, 0);
            if (gm <= 0) break;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            lastTick = std::chrono::steady_clock::now();
            continue;
        }

        // Active hover / animation: coalesce all queued input messages before rendering.
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                running = false;
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (!running) break;

        const auto frameStart = std::chrono::steady_clock::now();
        const double dt = std::chrono::duration<double>(frameStart - lastTick).count();
        lastTick = frameStart;

        dock.StepFrame(dt);

        if (dock.IsAnimating()) {
            const int divisor = (std::max)(1, dock.EffectiveDivisor());
            bool synced = false;
            if (dock.ShouldUseDwmFlush()) {
                synced = true;
                for (int k = 0; k < divisor && running && dock.IsAnimating(); ++k) {
                    if (FAILED(DwmFlush())) {
                        synced = false;
                        break;
                    }
                    if (k + 1 < divisor) {
                        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                            if (msg.message == WM_QUIT) {
                                running = false;
                                break;
                            }
                            TranslateMessage(&msg);
                            DispatchMessageW(&msg);
                        }
                    }
                }
            }
            if (!synced && running && dock.IsAnimating()) {
                const double workSec = std::chrono::duration<double>(
                    std::chrono::steady_clock::now() - frameStart).count();
                const double budgetSec = 1.0 / (std::max)(1.0, dock.TargetRefreshHz());
                sleepRemainingSec(budgetSec - workSec);
            }
        }
    }

    if (waitTimer) {
        CloseHandle(waitTimer);
    }

    dock.Destroy();
    if (comOwned) CoUninitialize();
    return 0;
}
