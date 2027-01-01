<div align="center">

<img src="assets/deskgrid.svg" width="88" height="88" alt="DeskGrid Logo" />

# DeskGrid

**纯原生 C++20 + Win32 + Direct2D 打造的 Windows 液态玻璃桌面增强套件**

零 Electron / WebView 运行时依赖，集成液态玻璃 Dock 栏、macOS 风格顶部状态栏、桌面小组件、Spotlight 全局检索与桌面智能收纳中心。

[![Website](https://img.shields.io/badge/官网直接下载-www.rainyfun.com-0A84FF?style=flat-square)](https://www.rainyfun.com)
[![Version](https://img.shields.io/badge/version-v1.0.1-0A84FF?style=flat-square)](CHANGELOG.md)
[![Platform](https://img.shields.io/badge/platform-Windows%2010%2F11%20x64-0078D4?style=flat-square)](#安装与使用)
[![Tech](https://img.shields.io/badge/C%2B%2B20-Win32%20%C2%B7%20Direct2D-5C2D91?style=flat-square)](#从源码构建与打包)
[![License](https://img.shields.io/badge/license-MIT-34C759?style=flat-square)](LICENSE)

[官网直接下载](https://www.rainyfun.com) · [核心特性](#核心特性) · [安装与使用](#安装与使用) · [默认快捷键](#默认快捷键) · [命令行参数](#命令行参数与故障恢复) · [源码构建](#从源码构建与打包) · [参与贡献](CONTRIBUTING.md)

</div>

---

## 项目简介

**DeskGrid** 是一款面向 Windows 10 / 11 (x64) 的轻量级原生桌面效率工具，使用 **C++20 + Win32 + Direct2D / DirectWrite** 直接绘制并结合 **DWM VSync** 帧同步，无需打包浏览器内核或托管运行时。

项目在单一原生进程中提供：

- 底部液态玻璃 **Dock 栏**（含鱼眼放大、多分区布局、多账号未读角标与分组抽屉）
- 可选的 macOS 风格 **顶部状态栏（MenuBar）**（含通知中心、勿扰模式与 Win11 原生托盘聚合）
- **自制毛玻璃通知接管**（右上角高刷动画卡片 + 全机器通用应用图标预索引库）
- 6 款可自由拖拽与调尺寸的 **桌面小组件（Desktop Widgets）**
- 基于实时文件索引的 **Spotlight 全局搜索**
- 面向桌面图标的 **收纳中心（Organizer）与 Folder Hub**（含系统虚拟图标可逆隐藏）
- 原生多标签 **设置中心** 与配置一键备份/还原

---

## 核心特性

### 液态玻璃 Dock 栏

- **原生渲染与高帧率同步**：基于 Direct2D 与 `LayeredSurface` 实现半透明磨砂与高光质感，支持 DWM VSync（`dwm-vsync`）与高精度定时器自动切换。
- **丝滑鱼眼放大动效**：采用独立悬停留白计算，在限制静态总宽度的同时保持完整的鱼眼缩放曲线。
- **四区清晰布局**：左侧工具区（Spotlight、收纳中心、设置，支持排序）、主应用区、右侧分组抽屉区与经典蓝 **Folder Hub**，均支持拖拽重排并持久化顺序。
- **文件与快捷方式交互**：支持图标拖拽重排、外部文件拖入归档、OLE 拖出至系统桌面或文件夹，以及文件夹快捷方式（`.lnk`）堆栈弹窗。
- **高度可定制**：可调节图标尺寸、放大倍率、最大宽度占比、玻璃透明度、底部边距、常驻/自动隐藏模式以及主题（浅色 / 深色 / 跟随系统）。
- **任务栏零闪烁隐藏保护**：通过 `TaskbarShield`（Windows 11 下同步使用 `DWMWA_CLOAK` 隐藏 `Shell_TrayWnd` 与 `DesktopWindowContentBridge` XAML 宿主，彻底消除底部 `1px` 残影）在隐藏系统任务栏时提供异常退出后的启动恢复机制，并在托盘菜单保留一键恢复入口。

### 顶部状态栏（MenuBar）

- 可选开启的 macOS 风格顶部状态栏（AppBar 模式）。
- 左上角内置 **电源菜单**：支持 **睡眠（立即执行）**、**注销**、**重新启动** 与 **关机**；其中关机、重启、注销均采用统一液态玻璃二次确认弹窗，明确提醒保存工作文档，确认后先关闭并强制结束所有前后台用户程序再执行系统电源操作。
- 内置 **天气、网络 / Wi-Fi、音量、电池、输入法、通知中心（含勿扰模式）、系统托盘图标聚合与时钟** 模块。
- **Windows 11 原生后台托盘 1:1 还原**：读取 `HKCU\Control Panel\NotifyIconSettings` 并与当前会话活跃进程匹配，通过 WIC 直解系统 `IconSnapshot` 原始 PNG（图标清晰度对齐原生，持续展开面板不退化），严格过滤任务栏固定应用按钮，并通过无闪烁 `DWMWA_CLOAK` 隐身唤醒 XAML 溢出岛与 `IUIAutomationElement3::ShowContextMenu()` 恢复第三方后台应用（如 Windows 安全中心、VMware Tools）原生右键菜单。
- 各状态模块均支持独立开关，时钟可选显示秒数。
- 支持 **全屏应用自动隐藏**，避免遮挡游戏或演示画面。

### 毛玻璃通知接管与通用应用图标库

- **原生 Toast 接管**：自动隐藏 Windows 10 / 11 系统原生弹窗（退出时自动恢复），改在屏幕**右上角**弹出液态玻璃自定义通知卡片，接入高刷 `DwmFlush` 同步动画、防点击卡死与文本省略截断。
- **多账号精准角标与去重**：支持解析 NTQQ、微信 3.x/4.x 与企业微信多开账号并绑定各自 PID；Dock 图标汇总显示未读角标，悬停窗口预览时按账号分别展示未读数与最新消息预览，点击单独清除对应账号未读；自动抑制同消息双弹窗。
- **顶部通知中心与勿扰模式**：点击顶部状态栏通知铃铛可展开抽屉，支持**勿扰开关**（持久化至配置）、一键清除以及滚轮浏览最近 30 条通知。
- **全机器通用应用图标预索引**：后台低优先级扫描 `shell:AppsFolder`、`AppUserModelId` 注册表与 WPN `HandlerAssets`，并监听开始菜单新装应用，将真实应用名与 `96×96` 图标缓存至 `%APPDATA%\deskgrid-dock-native\notif_app_cache\`（彻底卸载时一并清理）；优先使用发送者头像，冷门应用首次未命中自动补学并回填历史记录。

### 桌面小组件（Desktop Widgets）

内置 6 款液态玻璃桌面卡片，支持 **S（168×168 DIP）**、**M（350×168 DIP）**、**L（350×350 DIP）** 三档尺寸与自由拖拽定位：

| 小组件 | 说明 |
| :--- | :--- |
| **时钟（Clock）** | 桌面时钟卡片，随主题自适应呈现 |
| **天气（Weather）** | 实时天气卡片，支持点击跳转位置设置 |
| **系统监控（Monitor）** | 实时展示系统状态指标 |
| **待办清单（Todo）** | 轻量桌面待办事项勾选管理 |
| **快捷便签（Note）** | 支持文本输入与选区编辑的桌面便签 |
| **媒体控制（Media）** | 接入 Windows SMTC 时间轴同步、拖拽调节播放进度与音量、应用唤醒及 Core Audio 音频律动频谱 |

### Spotlight 全局检索

- 基于 `ReadDirectoryChangesW` 的后台实时文件索引，支持自定义索引磁盘与排除目录（在设置中心「搜索索引」标签页管理）。
- 按 **应用 → 文件夹 → 文档** 分层展示检索结果。
- 支持直接输入 **URL 直达访问** 以及 **浏览器网页搜索回退**。

### 桌面收纳中心与 Folder Hub

- **自动分类归档**：将桌面上的应用快捷方式、文件夹与文档自动归类收纳，释放桌面空间。
- **自定义分组与 Dock 抽屉**：支持新建、重命名、删除、拖拽排序自定义分组，并可将分组置顶为 Dock 右侧多堆叠抽屉，切换零延迟。
- **Folder Hub**：统一管理文件夹与文档，支持文件夹/文件图标角标区分、液态玻璃右键菜单（复制、粘贴、重命名、删除）、同名冲突行内提示与子文件夹拖入。
- **安全还原保障与零 UAC 体验**：程序退出、系统关机/重启（`WM_ENDSESSION`）或执行卸载时自动还原已收纳的桌面图标与系统任务栏状态，并同步清理 Dock 中对应的收纳应用；公共桌面快捷方式还原失败时自动无感回落至用户桌面并保留原位置，全程不弹出 UAC 提权框。
- **系统虚拟图标可逆隐藏**：一键收纳时按 CLSID 精准隐藏「回收站、此电脑、用户的文件、网络、控制面板」及 Windows 11「了解此图片」共 6 个系统图标（不影响新下载或拖回桌面的真实文件），原值持久化备份至 `organizer-manifest.json`，全部还原、退出、关机或卸载时均按原设置无损恢复，且不重启资源管理器。
- **便携版桌面自身收纳**：将便携版 `DeskGrid-v1.0.1.exe` 放在桌面运行并一键收纳时，支持同卷安全一并收入收纳箱，并自动同步开机自启路径与退出/关机还原。
- **收纳状态记忆**：还原时会记录每个文件所属的自定义分组与 Dock 固定状态；之后再次收纳同名文件，会自动回到原分组并重新固定到 Dock（若原分组已被删除则不恢复分组；重新固定的应用排在 Dock 末尾）。若退出程序前处于已收纳状态，下次启动会自动恢复退出前的收纳、分组与 Dock 固定状态；若主动点击「全部还原到桌面」或执行 `--restore-desktop`，下次启动则保持桌面原样。

### 原生设置中心与备份

- 多标签液态玻璃设置窗口，配合无原生弹窗干扰的液态玻璃 Toast 提示。
- 支持浅色 / 深色 / 跟随系统主题实时切换，全局快捷键自定义。
- 支持一键 **导出 / 导入** 配置文件备份。

---

## 安装与使用

### 系统要求

- **操作系统**：Windows 10（64 位 `x64`，已实测）；Windows 11（64 位 `x64`，已在 Build 26300 完成实机测试）
- **运行依赖**：无额外运行时依赖（静态链接 MSVC 运行库）

> [!NOTE]
> **测试状态与反馈邀请**：DeskGrid 已在 Windows 10 x64 与 Windows 11 x64 (Build 26300) 完成实机测试（涵盖任务栏无残留隐藏、XAML 托盘 `IconSnapshot` 与原生右键菜单、通知接管及桌面收纳/系统图标可逆隐藏）。诚挚欢迎更多朋友在更多 Windows 11 版本、多屏、高分屏与第三方软件环境下参与测试，并通过 [GitHub Issues](https://github.com/rainyfun/deskgrid-dock/issues) 提交问题反馈与改进建议！

> [!TIP]
> **不想自己编译打包？** 直接前往官方网站 **[www.rainyfun.com](https://www.rainyfun.com)** 即可下载开箱即用的便携版或安装包。

### 方式一：便携免安装

直接双击运行发布包中的 `DeskGrid-v1.0.1.exe` 即可启动。

> **便携版安全删除提示**：运行中的 `.exe` 受 Windows 保护无法直接删除；便携版默认将配置保存在 `%APPDATA%\deskgrid-dock-native`（而非 `.exe` 同目录）。推荐直接右键系统托盘图标选择**「彻底清理并卸载…」**（也可通过命令行运行 `--clean-uninstall --self-delete`），程序会自动恢复任务栏与顶部工作区、还原桌面收纳、清理开机自启项与配置数据（仅删除空的收纳目录，不会删除您原有的桌面文件），并在退出后删除自身 `.exe`。若只需手动删除，请先关闭「开机自启」（默认关闭）并**正常退出程序**后再删除可执行文件。

### 方式二：正式安装（推荐）

双击运行发布包中的 **`安装 DeskGrid v1.0.1.cmd`**（或运行 [`packaging/Install-DeskGrid.ps1`](packaging/Install-DeskGrid.ps1)）：

- 无需管理员权限，自动安装至 `%LOCALAPPDATA%\Programs\DeskGrid\DeskGrid.exe`。
- 自动创建开始菜单与桌面快捷方式（内嵌 DeskGrid 图标）。
- 自动在当前用户的「应用和功能」中注册卸载项。
- 若已有运行中的旧实例，安装脚本会先优雅退出并安全更新二进制文件。

### 安全卸载

可通过 Windows **设置 → 应用 → 已安装的应用** 找到 **DeskGrid** 执行卸载，或直接双击安装目录中的 **`卸载 DeskGrid.cmd`**（对应 [`packaging/Uninstall-DeskGrid.ps1`](packaging/Uninstall-DeskGrid.ps1)）。

卸载脚本会自动完成以下安全清理步骤：

1. 优雅退出正在运行的 DeskGrid 进程（`--quit`）。
2. 强制恢复被隐藏的 Windows 任务栏（`--restore-taskbar`）。
3. 还原所有已收纳的桌面图标（`--restore-desktop`）。
4. 清理开机启动项、快捷方式与卸载注册表项。

> 默认保留 `%APPDATA%\deskgrid-dock-native` 配置备份。如需一并彻底删除用户配置，可执行：
> ```powershell
> powershell -ExecutionPolicy Bypass -File packaging/Uninstall-DeskGrid.ps1 -PurgeData
> ```

---

## 默认快捷键

以下默认快捷键均可在 **设置中心** 中修改：

| 快捷键 | 功能 |
| :--- | :--- |
| `Alt + Space` | 呼出 / 关闭 Spotlight 全局搜索 |
| `Alt + D` | 呼出 / 显示 Dock 栏 |
| `Alt + ,` | 打开 / 关闭设置中心窗口 |
| `Ctrl + F` | 收纳中心 / Hub 快捷键 |

---

## 命令行参数与故障恢复

### 常用与恢复命令

| 参数 | 说明 |
| :--- | :--- |
| `--quit` | 优雅退出当前正在运行的 DeskGrid 实例 |
| `--restore-taskbar` | 强制恢复可能被隐藏或异常残留隐藏状态的 Windows 任务栏 |
| `--restore-desktop` | 一键还原清单中所有已收纳的桌面图标 |
| `--clean-uninstall` | 优雅退出运行实例、恢复任务栏与顶部工作区、还原桌面收纳，并清理开机自启项、快捷方式、卸载注册表项、空的收纳目录与 `%APPDATA%\deskgrid-dock-native` 配置数据 |
| `--self-delete` | 配合 `--clean-uninstall` 使用，退出后一并删除当前 `.exe`（若位于安装目录则清理安装脚本并移除空目录） |
| `--smoke` | 运行无头冒烟测试与 60 帧连续渲染吞吐基准，向 stdout 输出 JSON 诊断报告 |

示例：

```powershell
DeskGrid.exe --quit
DeskGrid.exe --restore-taskbar
DeskGrid.exe --restore-desktop
DeskGrid.exe --smoke
```

### 开发者离屏预览参数

开发调试时可配合 `--dark` 使用以下参数离屏渲染 UI 预览 PNG（不会改动真实桌面或任务栏状态）：

- `--render-preview <path>`（支持 `--hover <index>`）
- `--render-menubar-preview <path>`（支持 `--popup <name>`）
- `--render-wifi-dialog-preview <path>`（支持 `--error`）
- `--render-settings-preview <path>`（支持 `--tab <name>`）
- `--render-organizer-preview <path>`
- `--render-folder-stack-preview <path>`
- `--render-group-drawer-preview <path>`
- `--render-widgets-preview <path>`
- `--render-spotlight-preview <path>`（支持 `--folder` / `--empty`）

---

## 从源码构建与打包

> 若仅需使用软件而无需自行编译，可直接前往 **[www.rainyfun.com](https://www.rainyfun.com)** 下载成品。

### 前置依赖

- Windows 10 / 11 (x64)
- **Visual Studio 2022**（安装 `MSVC v143 x64` C++ 构建工具，含 `vswhere.exe`）
- **CMake ≥ 3.22**
- **Ninja**（Visual Studio Build Tools 自带）

### 一键构建与测试

仓库提供了自动化构建脚本 [`scripts/build.ps1`](scripts/build.ps1)，会自动定位 VS2022 工具链、使用 Ninja 配置与编译 `deskgrid_native` 与 `deskgrid_tests`，并执行 `ctest`：

```powershell
# Release 构建并运行测试（默认）
powershell -ExecutionPolicy Bypass -File scripts/build.ps1 -Config Release

# 修改头文件后推荐：清空 build\ 执行全量干净重建
powershell -ExecutionPolicy Bypass -File scripts/build.ps1 -Config Release -Clean

# Debug 构建并运行测试
powershell -ExecutionPolicy Bypass -File scripts/build.ps1 -Config Debug
```

### 手动 CMake + Ninja 构建

在 **x64 Native Tools Command Prompt for VS 2022** 中执行：

```bat
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

### 打包发布压缩包

将编译产物复制到 `release\DeskGrid-v1.0.1.exe` 后，运行 [`packaging/Build-ReleaseZip.ps1`](packaging/Build-ReleaseZip.ps1)：

```powershell
New-Item -ItemType Directory -Path release -Force | Out-Null
Copy-Item build\deskgrid_native.exe release\DeskGrid-v1.0.1.exe -Force
powershell -ExecutionPolicy Bypass -File packaging/Build-ReleaseZip.ps1
```

脚本会在 `packaging\dist\DeskGrid-v1.0.1-win64.zip` 生成包含主程序、安装脚本、卸载脚本与中文说明文档的完整发布包。

---

## 已知限制

- **Dock 右键「新建窗口」**：并非所有应用都支持多开。该功能依赖应用自身是否允许同时运行多个窗口或实例，不支持多开的应用无法通过它新建窗口。
- **首次使用状态**：全新环境下收纳分组为空，Dock 仅有默认的「此电脑」；若检测到旧版配置目录 `%APPDATA%\deskgrid-dock`，会沿用其中的 Dock 内容。

---

## 项目目录结构

```text
deskgrid-dock-native/
├── assets/                   # 应用图标资源（SVG 源图与多尺寸 ICO）
├── packaging/                # 安装、卸载、打包发布脚本及发行说明
├── scripts/                  # 本地构建与图标生成脚本
├── src/
│   ├── main.cpp              # 程序入口、命令行参数分发与全局生命周期协调
│   ├── app/                  # 配置读写、日志、单实例锁与 Windows 资源/版本信息
│   ├── gfx/                  # Direct2D / DirectWrite 上下文与 LayeredSurface 分层渲染
│   ├── sys/                  # 系统能力层（图标加载、应用启动、任务栏保护、状态监测、
│   │                         #   日历天气、桌面收纳、实时文件索引、SMTC 媒体控制、
│   │                         #   通知中心 notification_center 与通用图标库 notification_app_catalog）
│   └── ui/                   # 原生 UI 层（Dock、鱼眼放大、拖拽残影、Folder Hub、分组抽屉、
│                             #   收纳弹窗、顶部状态栏、通知卡片 notification_banner、
│                             #   设置中心、桌面小组件、Spotlight）
├── tests/                    # 核心模块单元测试（deskgrid_tests）
├── third_party/              # 第三方单头文件库（nlohmann/json）
├── .github/                  # Issue 与 Pull Request 规范模板
├── CMakeLists.txt            # CMake 构建工程定义（C++20 / MSVC 静态运行库）
├── CHANGELOG.md              # 版本变更日志
├── CONTRIBUTING.md           # 贡献指南与开发规范
└── LICENSE                   # MIT 开源许可证
```

---

## 配置与数据存储

- **默认配置文件**：`%APPDATA%\deskgrid-dock-native\deskgrid-data.json`
- **旧版配置兼容读取**：若默认路径不存在，会尝试回退读取 `%APPDATA%\deskgrid-dock\deskgrid-data.json`
- **配置内容**：包含 Dock 图标项、分组定义、全局设置（主题、快捷键、状态栏开关、索引盘符与排除目录、工具栏/右侧堆叠顺序等）以及小组件布局配置。

---

## 开源致谢与协议

- 感谢 [nlohmann/json](https://github.com/nlohmann/json) 提供高效的现代 C++ JSON 解析与序列化支持（MIT License）。
- 更多版本历史请参阅 [CHANGELOG.md](CHANGELOG.md)，参与开发请阅读 [CONTRIBUTING.md](CONTRIBUTING.md)。
- 本项目基于 [MIT License](LICENSE) 开源发布。
