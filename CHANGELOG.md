# 变更记录

## 2026-11-29：工程整理与当前交付

- WorkbenchShell模块化应用及src/ui分层进入统一版本管理；旧Theme路径由ThemeManager替代。
- 固定Fluent SVG与JSON设计令牌，完善四主题、字号/密度、键盘菜单/自动隐藏及连体外围焦点框。
- 图像编解码、16位处理与测量、采集模拟/安全/部署配置测试纳入当前源码快照。
- XRayWorX独立Core/Qt库及S300适配接入；Varex独立库/采集适配保留。真实设备能力仍以现场验收为准。
- 新增目录规则、源码地图、构建发布/维护指南、接口/依赖/测试登记；修复文档旧路径并标注历史记录。
- 生成物归档到out，保留标准Debug/Release两组构建；源码仓库不包含截图、SDK、运行数据或凭据。

实际验收见docs/PROJECT_STATUS.md、docs/UI_DESIGN_ACCEPTANCE.md及各设备VALIDATION.md；历史提交保留原记录，不以本条覆盖历史结果。
