DeskGrid v1.0.1 (Windows x64 原生桌面 Dock 与状态栏)
======================================================

包含内容：
- DeskGrid-v1.0.1.exe        主程序（单文件纯原生 C++20 + Win32 + Direct2D，可直接运行）
- 安装 DeskGrid v1.0.1.cmd    一键安装到当前用户目录，创建开始菜单与桌面快捷方式，注册卸载项
- 卸载 DeskGrid.cmd           安全卸载（自动退出程序、恢复 Windows 任务栏、还原桌面收纳）
- Install-DeskGrid.ps1       安装脚本
- Uninstall-DeskGrid.ps1     卸载脚本

使用方式：
1. 便携免安装：直接双击运行 DeskGrid-v1.0.1.exe。
   （如需彻底移除便携版，可右键系统托盘图标选择「彻底清理并卸载…」）
2. 正式安装：双击「安装 DeskGrid v1.0.1.cmd」，无需管理员权限。
3. 安全卸载：在 Windows「设置 -> 应用 -> 已安装的应用」中找到 DeskGrid 卸载，
   或双击安装目录中的「卸载 DeskGrid.cmd」。

常见问题恢复命令（在命令行中执行）：
- 优雅退出：      DeskGrid.exe --quit
- 恢复系统任务栏：DeskGrid.exe --restore-taskbar
- 还原桌面收纳：  DeskGrid.exe --restore-desktop
- 彻底清理并卸载：DeskGrid.exe --clean-uninstall
  （附带 --self-delete 可同时删除自身可执行文件；仅删除空的收纳目录）

默认配置目录：%APPDATA%\deskgrid-dock-native
（卸载默认保留配置备份，如需一并删除可运行：Uninstall-DeskGrid.ps1 -PurgeData）

测试状态说明：
- 当前版本已在 Windows 10 x64 与 Windows 11 x64 (Build 26300) 完成实机测试。
- 官方网站与成品下载：https://www.rainyfun.com
- 欢迎更多朋友在更多 Win11 版本、多屏或高分屏环境下参与测试，并前往 https://github.com/rainyfun/deskgrid-dock/issues 反馈问题与建议。
