# UI维护规则

遵循根AGENTS与docs/UI_DESIGN_SPEC。数值只来自design/design-tokens.json，不新增独立主题。通用组件扩展UiPrimitives，CT外壳通过WorkspaceLayout适配WorkbenchKit。

完整外围焦点轮廓只由DockFocusFrame绘制，标签/内容连接处不能画紫线；禁止恢复标签独立focused紫边。键盘、菜单、自动隐藏、浮动/停靠/恢复均需回归，不能只测首次打开。

普通/悬停/按下/选中/键盘焦点/禁用/错误必须明确、稳定、不改变几何。原图与显示状态分离；UI命令调用现有业务服务，不直接调用厂商SDK。截图输出至out/acceptance或临时验收目录，不能提交生成图片。
