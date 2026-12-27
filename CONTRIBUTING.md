# 贡献指南

感谢关注并参与 **DeskGrid** 的开发！为保证代码质量、构建稳定性与协作效率，请在提交 Issue 或 Pull Request 前阅读以下规范。

---

## 开发与构建环境

- **操作系统**：Windows 10 / 11（`x64`）
- **编译器与工具链**：Visual Studio 2022（含 `MSVC v143 x64` C++ 构建工具）
- **构建系统**：CMake ≥ 3.22 + Ninja
- **文本编码**：所有源码与文档统一使用 **UTF-8（无 BOM）**

---

## 本地克隆、构建与测试

```powershell
# 1. 克隆仓库
git clone https://github.com/lanwang02/deskgrid-dock.git
cd deskgrid-dock

# 2. 使用构建脚本编译并运行单元测试（支持 Release / Debug）
powershell -ExecutionPolicy Bypass -File scripts/build.ps1 -Config Release
```

你也可以手动运行测试或冒烟基准验证：

```powershell
# 运行 CTest 单元测试
ctest --test-dir build --output-on-failure

# 运行无头冒烟测试与 60 帧渲染吞吐基准
.\build\deskgrid_native.exe --smoke
```

> 提示：界面改动可通过离屏预览参数（如 `--render-preview`、`--render-widgets-preview`、`--render-spotlight-preview` 等，配合 `--dark`）导出 PNG 校验视觉效果，无需改动真实任务栏或桌面图标。

---

## 代码规范

- **语言标准**：严格遵循 **C++20**（`CMAKE_CXX_EXTENSIONS OFF`）。
- **警告级别**：保持 MSVC `/W4` 与 `/permissive-` 编译下**零新增警告**。
- **平台 API 与资源管理**：
  - 所有 Win32 句柄、COM/WRL 接口（`Microsoft::WRL::ComPtr`）、Direct2D/DirectWrite 资源需确保配对释放，避免泄漏与悬空引用。
  - 涉及字符串转换与路径操作时，注意 `UNICODE` / UTF-8 与宽字符边界，避免乱码或缓冲区截断。
  - 避免在 `BeginDraw` / `EndDraw` 绘制区间内执行耗时 I/O 或图标磁盘加载。
- **目录职责**：遵循现有分层结构——`src/app`（配置与生命周期）、`src/gfx`（渲染基础）、`src/sys`（系统能力）、`src/ui`（界面窗口）。

---

## 分支与 Commit Message 规范

建议从 `main` 创建功能或修复分支（如 `feat/xxx`、`fix/xxx`、`docs/xxx`）。

提交信息遵循 [Conventional Commits](https://www.conventionalcommits.org/zh-hans/v1.0.0/) 约定，与仓库历史保持一致：

```text
<type>(<scope>): <简明描述>
```

常用 `type`：

- `feat`：新增功能
- `fix`：缺陷修复
- `docs`：文档更新
- `refactor`：代码重构（不改变外部行为）
- `perf`：性能优化
- `test`：测试补充或修正
- `chore`：构建、打包、发布或辅助工具调整

示例：

- `feat(widgets): add Media tactile feedback, reliable app wake, and SMTC timeline sync`
- `fix(dock): preserve fisheye magnification using screen hover headroom`
- `docs: add README, CHANGELOG, CONTRIBUTING, LICENSE, and GitHub templates`

---

## Issue 与 Pull Request 流程

1. **提交 Issue**：请优先使用 `.github/ISSUE_TEMPLATE/` 下的 Bug 反馈或功能建议模板，尽量提供 Windows 版本、DPI 缩放、复现步骤与截图或日志。
2. **提交 PR**：
   - 每个 PR 尽量聚焦单一变更主题，避免混入无关格式化修改。
   - 在 PR 描述中说明改动背景、核心方案与验证方式（附截图或测试输出更佳）。
   - 确保本地 `scripts/build.ps1` 编译通过且 `ctest` 全部通过。

---

## 关键安全验证说明

DeskGrid 涉及 Windows 系统任务栏显示状态与真实桌面图标文件移动。提交任何涉及以下模块的改动时，**必须额外验证安全恢复路径**：

- **`TaskbarShield` / 任务栏隐藏逻辑**：验证异常中断或退出后任务栏能正常恢复，并确认 `--restore-taskbar` 有效。
- **`DesktopOrganizer` / Folder Hub / 退出与卸载流程**：验证归档、重命名、拖入/拖出及还原过程不会丢失文件，并确认退出程序与 `--restore-desktop` 能完整还原已收纳的桌面图标。
- **配置持久化（`ConfigStore`）**：确保新增字段具有向后兼容的默认值，且保留未知扩展字段不丢失。
