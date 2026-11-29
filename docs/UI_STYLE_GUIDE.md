# 界面样式使用指南

完整规则见 [UI_DESIGN_SPEC.md](UI_DESIGN_SPEC.md)，数值只维护在 [design-tokens.json](../design/design-tokens.json)。

1. 选择语义角色，不在页面中硬编码颜色、字号或新建主题。
2. 表单/面板使用 `ui::bindStandardLayout`；嵌套布局传 `false`。标准表格使用 `ui::createStandardTable`。
3. 主执行按钮设置 `variant=primary`；软件停止使用 `ui::styleStopButton`；普通操作保留原生中性样式。状态属性变化后调用 `ui::repolishWidget`。
4. 自绘颜色取 `theme::tokens()` / `visualPalette()`，布局取 `theme::metrics()`；字体缩放与系统DPI不重复计算。
5. 图标通过 `IconManager::bind` 或 `icon` 获取，禁止用字符/Emoji替代功能图标。
6. 新页面先在代表工作区验证，再运行主题、密度、字号和DPI检查。记录截图及限制，不能仅以编译通过验收。

代码入口：[ThemeManager](../src/ui/theme/ThemeManager.h)、[UiPrimitives](../src/ui/components/UiPrimitives.h)、[WorkspaceLayout](../src/ui/layouts/WorkspaceLayout.cpp)。
