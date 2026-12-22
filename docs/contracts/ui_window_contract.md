# UI、窗口与交互开发契约（永久必读）

> 适用范围：所有新增或修改的桌面窗口、对话框、停靠面板（Dock）、Ribbon 分组、工具栏与自定义控件（`src/ui/`、`src/modules/`、`workbench/widgets/`）。  
> 配合文档：[UI_DESIGN_SPEC.md](../UI_DESIGN_SPEC.md)、[UI_STYLE_GUIDE.md](../UI_STYLE_GUIDE.md)、[design-tokens.json](../../design/design-tokens.json)、[ARCHITECTURE_GUARDRAILS.md](../ARCHITECTURE_GUARDRAILS.md)。

---

## 1. 视觉与样式单轨制（CI 自动拦截）

1. **禁止内联 `setStyleSheet(...)`**：
   - 业务 UI 源文件（`src/ui/`、`src/modules/`）严禁调用 `setStyleSheet(...)`；全局样式仅由 `src/ui/theme/ThemeManager.cpp` 统一注入 `resources/themes/main.qss`（由 `tools/check-repository.py` 强制拦截）。
   - 禁止硬编码十六进制色值、像素字号、阴影或渐变；自绘控件必须从 `theme::tokens()` / `theme::visualPalette()` / `theme::metrics()` 取值。
2. **语义角色与动态属性**：
   - 主操作按钮：`setProperty("variant", QStringLiteral("primary"))`；次要操作：`secondary`；危险/软件停止按钮：统一调用 `ui::styleStopButton(btn)`。
   - 校验态与状态芯片：使用统一动态属性（如 `validationState="error"`、`state="ok|warn|fault"`），属性变更后**必须**调用 `ui::repolishWidget(widget)` 或使用 `ui::setPropertyIfChanged(...)`。
3. **统一矢量图标**：
   - 所有功能图标必须通过 `IconManager::bind(...)` 或 `IconManager::icon(...)` 从 `resources/icons/curated/`（Fluent SVG）获取；禁止混用外部图标集或用 Emoji/字符替代功能图标。

---

## 2. 控件与窗口基建强制复用

新增窗口/对话框/面板时，必须复用以下既定原语，禁止另起炉灶：

| 场景 | 必须复用的公共基建 | 禁止做法 |
|---|---|---|
| 布局边距与表单间距 | `ct::ui::bindStandardLayout(layout, inset)` | 硬编码 `setContentsMargins` / `setSpacing` / 绝对坐标 `setGeometry` |
| 高密度侧栏滚动容器 | `ct::ui::wrapScrollableBody(content, parent)` | 裸塞超长内容导致 1080p/高 DPI 裁切 |
| 面板标题栏与状态灯 | `ct::ui::buildPanelHeader(...)`、`ct::ui::createDividerLine(...)` | 各面板重复拼装标题样式 |
| 只读数据表 | `ct::ui::createStandardTable(headers, parent)`、`ct::ui::makeReadOnlyItem(...)` | 各自配置行高/网格线/选中态 |
| 高频刷新零抖动更新 | `ct::ui::setTextIfChanged` / `setEnabledIfChanged` / `setToolTipIfChanged` / `setCellTextIfChanged` | 定时轮询直接无条件 `setText` 引发重排闪烁 |
| 设备管理中心弹窗（如 S600 / DLine） | `src/ui/dialogs/DeviceCenterHelpers.h`（`makeMetricTile` / `makeStepPill` / `confirmCloseWhileBusy`） | 整文件复制 `Varex4343Dialog` / `XRayWorXDialog` |
| 面板异步防重入操作 | `src/ui/components/AsyncPanelCommand.h`（`AsyncPanelCommand`） | 手写裸 `std::thread` 或 `QFutureWatcher` 忘记析构守卫 |
| 硬件枚举显示文案 | `src/ui/components/StatusPanelsInternal.h`（`ct::detail::panels`） | 在弹窗/面板中重复 `switch` 枚举文案 |
| 图像预览窗 | 复用 `ImageWindow` / `ImageCanvas` | 自造简化 `QLabel::setPixmap` 替代工业图像视图 |

---

## 3. 国际化（i18n）与助记符规范（CI 自动拦截）

1. **零裸中文**：`src/ui/`、`src/modules/`、`workbench/widgets/` 中全部用户可见文案必须使用 `ct::i18n::tr("...")`（`CtStudio` 上下文）或 `ct::i18n::trDynamic(...)`（`CtDynamic` 运行期算法/参数上下文），并同步补齐 `translations/ctstudio_zh_CN.ts` 与 `translations/ctstudio_en_US.ts`（0 未完成、0 重复键、0 `%1..%9` 占位符错配）。
2. **禁止自造局部翻译助手**：严禁在文件内再定义 `t(en, zh)` / `trUi(...)` / `trSync(...)` 双轨辅助函数。
3. **禁止未转义单 `&` 助记符**：在 `QPushButton`、`QCheckBox`、`QRadioButton`、`QTabWidget::addTab` 的英文文本中，禁止使用单个 `&` 表示“与”（Qt 会将其解析为 Alt 助记符并吞掉 `&`），应改写为 `and` 或显式双写 `&&`（由 `tools/check-repository.py` 自动拦截）。
4. **英文文案与长文本防截断**：所有 `QFormLayout` 设置合理字段伸展策略（如 `AllNonFixedFieldsGrow` / `WrapLongRows`），下拉框设置 `Expanding` 宽度策略，确保英文版与 150%/200% 缩放下零截断、零重叠。

---

## 4. 窗口交互、焦点与生命周期契约

1. **焦点与键盘交互**：
   - 登录、鉴权及关键输入对话框在 `showEvent()` 中必须确保激活与初始输入聚焦（参照 `LoginDialog::showEvent()`）。
   - 页内普通按钮（如“浏览…”、“打开使用说明书”、“重置”）必须显式 `setAutoDefault(false)`，防止在输入框按回车误触发或抢占底部主按钮高亮。
   - 非模态窗口（如说明书、滤波面板、批量处理中心）同一主窗口只保留单实例，重复触发时 `show() + raise() + activateWindow()`。
2. **主线程不阻塞与关闭守卫**：
   - 任何可能耗时 `>50 ms` 的文件 I/O、解码、计算或硬件请求必须移至后台线程；点击操作反馈 `≤100 ms`。
   - 带有后台活动任务的窗口关闭前必须通过 `confirmCloseWhileBusy` 或取消令牌安全收束，严禁对象已销毁后回调悬空指针（统一使用 `QPointer` + 析构清理）。
3. **业务与硬件解耦**：
   - 窗口只消费服务接口（`AcquisitionRuntime`、`DeviceManager`、`AcquisitionService`、`ImageProcessingRuntime`），严禁绕过安全联锁、RBAC 权限或设备仲裁。

---

## 5. UI 变更验收门禁（Definition of Done）

新增或修改 UI **不得仅以编译通过验收**，交付前必须满足：
- [ ] `python tools/check-repository.py` 与 `git diff --check` 零错误。
- [ ] `lrelease` 双语词典 0 未完成。
- [ ] 启动真实构建的 `CTStudio.exe --ui-snapshot <dir> --software-render --lang zh_CN/en_US --no-restore` 生成实机截图，并逐张核查布局、对比度、对齐、无截断/重叠、四主题（浅色/深色/Cool Breeze/高对比度）与高 DPI 表现。
- [ ] 若环境受限无法截图，必须在交付说明中明确列出未验证边界，不得声称已完成视觉验收。
- [ ] 已同步更新使用说明书（见 [user_manual_contract.md](user_manual_contract.md)）。
