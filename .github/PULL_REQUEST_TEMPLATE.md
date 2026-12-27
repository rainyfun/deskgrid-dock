## 变更摘要

请简要说明本次 Pull Request 解决的问题或新增的功能。

- 关联 Issue（如有）：`#`

## 变更类型

- [ ] 新功能（`feat`）
- [ ] 缺陷修复（`fix`）
- [ ] 文档更新（`docs`）
- [ ] 重构或性能优化（`refactor` / `perf`）
- [ ] 构建 / 测试 / 打包（`chore` / `test`）

## 验证方式

请说明你已执行的本地验证步骤，并勾选已完成项：

- [ ] 已使用 `scripts/build.ps1` 完成编译且无新增 `/W4` 警告
- [ ] 已通过 `ctest --test-dir build --output-on-failure`
- [ ] 已通过 `deskgrid_native.exe --smoke` 冒烟测试（如涉及运行时逻辑）
- [ ] 如涉及 UI 改动，已通过离屏预览或实际运行核验浅色/深色主题效果
- [ ] 如涉及任务栏隐藏或桌面收纳，已验证 `--restore-taskbar` / `--restore-desktop` 安全恢复路径

## 截图或测试输出（可选）

<!-- 若涉及界面变更或性能优化，请附上对比截图或诊断输出 -->
