# CTStudio 统一桌面设计规范

AEOS 工具窗口沿用 ThemeManager/UiPrimitives 的间距、字体、表格和停止状态。采用可滚动设置栏、冻结 ImageCanvas 与准备/结果/报告页签，底部开始/停止始终可达。ROI 使用原始像素坐标，修改后必须重新确认；CT 模型指标标注预测界。入口 `ct.acq.aeos`，不向 WorkbenchKit 加 CT 业务。运行截图与范围见 [AEOS](AEOS_IMPLEMENTATION.md)。

## 1. 唯一来源与边界

设计数值唯一来源为 [`design/design-tokens.json`](../design/design-tokens.json)（v2.0.0，`ctstudio-design-tokens/v2`）。本文规定组件如何使用这些值，不复制四套调色板。Qt 逻辑像素由 Qt 处理系统 DPI；用户字号缩放只在 ThemeManager 中应用一次。正文不随密度降低。

保留 Qt Widgets、SARibbon、ADS、WorkbenchKit、八页 Ribbon（固定 ID：`page.file`、`page.image`、`page.enhance`、`page.restore`、`page.measure`、`page.workspace`、`page.device`、`page.settings`，支持 `zh_CN` / `en_US` 双语本地化）、快捷键和业务流程。主题适配在 CTStudio 完成；WorkbenchKit 接受通用样式、图标、比例配置，不包含 CT 品牌色或设备文案。原生文件对话框遵循 Windows 外观。

## 2. 设计令牌与表面

| 角色 | 令牌 | 使用规则 |
| --- | --- | --- |
| 窗口和标题栏 | shellBg | 提供工作台底色，不用强调色铺满 |
| 命令区 | commandBg | Ribbon 命令、按组分隔，保持紧凑 |
| 面板 | panelBg | 设备、文件浏览、设置、任务和日志 |
| 图像画布 | canvasBg | 浅色主题仍使用暗色，不改变图像像素 |
| 输入控件 | controlBg | 可编辑区域具有单一细边界 |
| 浮层 | floatingBg | 菜单和提示，与窗口内容明确区分 |
| 次级表面 | surfaceSubtle | 表头、图像工具栏等；不制造层层卡片 |

`accent` 是品牌/选中标识；`actionBg/actionHover/actionPressed/actionText` 专用于主按钮；`selectionBg` 是选中浅底；`focus` 是键盘焦点边界。不得互相代用。暗色主按钮为 #6750B8，悬停 #745DC6，按下 #58429E，白字。正常、悬停、按下文字对比度目标均至少 4.5:1。

深色、浅色、Cool Breeze、高对比度通过同一令牌结构映射。禁止局部组件按 dark 布尔值另选一套常量；`IconManager` 缓存键纳入 `activeThemeKey()`，在同属深色的主题之间切换时图标缓存准确区分且单次触发 `iconsChanged()`。ADS 停靠指示箭头（`@DOCK_ARROW`/`@DOCK_OVERLAY`）在浅色主题下使用高对比深色，高对比度模式下复选框依据强调色亮度切换为深色勾选图标（`check_dark.svg`），RAW 预览容器显式指定浅色前景文字，状态栏徽标与十字线坐标微调框在 125%–150% 字号下采用可伸缩 `min-height` 而非硬编码截断上限。

## 3. 文字、尺寸、形状

- 正文与读数 11pt、辅助说明 10pt、面板标题 12pt、设置页标题 16pt。中文使用 Segoe UI / Microsoft YaHei UI 回退。等宽字体用于适合对齐的数字、标识和日志，不强制覆盖中文读数描述。
- 间距刻度 2/4/8/12/16/24；面板边距 12、表单行距 8、分组间距 16、图文间距 6。
- 表单与表格默认高度 28/32/36，对应紧凑/均衡/舒适；最终高度取令牌与字体度量所需空间的较大者。
- Dock 标签均衡约 30；文字及右侧固定/关闭按钮不得重叠。固定为实心 Fluent 图钉，未固定为同款轮廓图钉。
- 图像工具栏默认按钮命中区 28，上下各 3，另计唯一分隔线；按钮图形与命中区分离。不得用通用控件高度覆盖图像工具栏。
- 控件、标签顶部及窗格外轮廓使用 4px 小圆角，菜单 6px，徽标 3px；分屏接缝紧密，无阴影、渐变或参数卡片外框。
- 系统按钮等宽，保留现有缩小比例。悬停、按下与焦点变化不改变控件几何。

## 4. 组件契约

| 组件 | 普通/悬停/按下 | 选中/键盘焦点 | 禁用/错误 |
| --- | --- | --- | --- |
| 主按钮 `variant=primary` | action 三态+actionText | 独立焦点轮廓 | 中性禁用底与禁用字，不保留紫色填充 |
| 次按钮 `variant=secondary` | 中性底/hover/pressed | 同一焦点规则 | 禁用优先于变体 |
| 停止 `variant=stop` | 红边+浅底，明确停止图标和文字 | 保持键盘可达 | 是否可执行由业务决定，不用颜色替代禁用 |
| 工具按钮 | 轮廓 Fluent 图标，稳定命中区 | 选中浅底、焦点另画 | 禁用着色，工具提示保留 |
| 输入/下拉/数值框 | 默认细边，悬停加深 | focus 轮廓 | validationState=error 配合可读错误文字 |
| 复选/单选 | 原生命中、可辨 hover | 勾选与焦点分别表达 | 禁用文字与符号同步 |
| 菜单/列表/表格 | hover 与普通行有明度差 | 选中与当前键盘行可辨 | 禁用条目不执行，完整标题保留 tooltip |
| Dock 标签 | 紧凑间距，hover 不移动 | 当前标签与整个聚焦窗格分层表达 | 不通过重插入标签绘制状态 |

焦点外轮廓沿当前标签与内容的联合外边界，标签和内容连接处不得增加紫色横线。不得使用不透明覆盖层遮挡画布或截获拖拽。

停止/关束是软件命令，不称为硬件急停。故障复位采用中性按钮。普通状态中性、就绪绿色、警告琥珀、故障红色；均必须有文字。模拟身份是独立标识，不能当作设备就绪证明。

## 5. 组件复用与布局约束

使用 `UiPrimitives::bindStandardLayout` 绑定面板和表单布局；嵌套分组传 `false`，避免重复增加边距。表单启用 WrapLongRows，在窄区域换行。标准表格使用 `createStandardTable`，主题/字号变化后同步行高与表头。

使用 `buildPanelHeader`、只读条目和状态属性；停止按钮使用 `styleStopButton`。更新状态属性后重抛光，文字/启用状态只在变化时更新。参数范围、单位和采集语义仍由业务层负责。

可滚动表单允许必要的水平滚动，禁止通过压窄输入框或隐藏关键文字维持布局。设置页面和操作按钮区分离；表单说明自动换行。宽度按字体度量和可用屏幕计算，禁止把初始面板高度误作永久最小高度。

ADS 以内容最小宽度保护可用性；重新显示与恢复布局均遵守该约束，不重新应用默认分屏比例。用户调整的合法比例应保留。窄窗口的次要命令通过已有滚动/溢出到达。

## 6. 主题和图标传播

ThemeManager -> QPalette/QSS -> Shell 与两层 ADS -> 菜单、自动隐藏与浮动窗 -> 原生窗口边框；IconManager 在颜色变化时清缓存并刷新绑定。

所有操作使用 Fluent SVG；普通操作轮廓，固定标签实心，同一语义不得混用字符图标。图形 16/20px，Ribbon 主要命令 24px；高 DPI 使用 SVG 渲染与设备像素比缓存。只更改显示外观，不重采样原图像数据。

## 7. 验证与维护

代表性工作区：中央图像+标签+工具栏+信息栏，设备/采集表单、运动、任务/日志和设置对话框。仅使用隔离设置及模拟设备。

必须验证：主按钮对比度、全部主题映射、禁用变体、字体与密度组合、图标缓存、重新显示面板、七页 Ribbon、浮动窗、键盘操作；正常/hover/pressed/checked/focus/disabled/error 都应有实际截图。

以最大化实际窗口为主，补充1280×720、1600×1000、100%/150% DPI和150%用户字号。截图保存在 out/design-language，生成图片不纳入源码提交。不得更新截图基线掩盖失败；无法验证项目应明确记录。

本轮结果见 [UI_DESIGN_ACCEPTANCE.md](UI_DESIGN_ACCEPTANCE.md)。运动单位、DR/CT参数含义另列业务UI待办，本规范不改变它们。


## 8. 窗口、标签与键盘导航补充

- 窗格普通外框使用中性边界；活动窗格以联合外轮廓标识，标签与内容接合处不画额外焦点线。悬停/按下只影响可操作标签和按钮，不使整个画布变色。
- 标签普通文字使用辅助色，选中使用面板底色/主文字；选中标签仍保留hover/pressed反馈。键盘焦点用预留边界中的虚线，不改变高度、内外边距。固定表示关闭保护，不替代当前标签或键盘焦点。
- 自动隐藏侧栏标签使用同一状态语义，浮出标题保持中性表面与高对比文字；不沿用ADS默认整块紫色标题。标题操作、固定和关闭均有独立命中区、提示与焦点反馈。
- F6/Shift+F6按文档区、工具面板切换窗格；标签方向键、Home/End切换组内位置。Enter/Space激活标签并进入内容，图钉Space切换固定。
- 自动隐藏侧栏标签可通过Tab到达，Enter/Space展开后进入第一个可用控件，Esc收起并返回侧栏标签。关闭或恢复停靠后避免留下不可用焦点。
- Shift+F10/菜单键打开当前标签菜单；菜单使用Qt标准方向键、Enter与Esc，禁用项不可执行。搜索命令执行后关闭候选浮层，避免悬留遮挡工作区。
- 停靠菜单中文由CTStudio呈现层适配，WorkbenchKit不注入应用语言。新增键盘逻辑限定所属Shell及两层ADS，独立Shell与无关窗口不受影响。

子对话框与弹出菜单拥有独立的键盘作用域：Esc先关闭当前浮层；F6与标签导航不得抢占对话框、组合框和菜单的原生处理。


## 完整外围焦点框（统一修订）

DockFocusFrame是文档/工具窗格外围强调色的唯一绘制者；ADS标签focused属性不再自行绘制紫色顶部边线。外围路径沿当前标签顶部与两侧转折到内容外沿，标签下方和内容接合处留空。非活动标签保持中性边界；键盘焦点虚线限定在标签文字内侧。

相同窗格再次聚焦也必须刷新可见性与叠放顺序。标签切换、内容显示、尺寸/层级/父容器变化后，在ADS本轮布局结束时合并刷新，并跟随聚焦Dock的新区域。绘制层不接受鼠标，不改变分屏几何。WindowActivate仅由顶层窗口处理，禁止以广播给子控件的激活事件重新选择窗格。

## 9. 状态栏、统一进度、辅助文字对比度与可停靠工具面板

- 辅助与禁用文字令牌提亮以提升可读性：深色主题 `textSecondary` 使用 `#D0D0D0`、`textDisabled` 使用 `#8E8E8E`；Cool Breeze 使用 `#C6D2E0` / `#8291A3`；浅色主题使用 `#4A4A4A` / `#848280`。
- 主状态栏采用分段紧凑状态徽标（`#WorkbenchStatusPill` + `#WorkbenchStatusDot` 状态色点）与统一任务进度胶囊（`#WorkbenchProgressCapsule`，空闲隐藏，运行中显示标题、进度条、百分比、多任务计数与终止 `×` 按钮，点击弹出任务清单）；禁止在状态栏与设备面板中使用长段说明文字或裸英文枚举，完整技术细节放入悬停 tooltip。
- 图像窗口顶部工具栏集成窗宽映射、可配置十字焦点（含下拉菜单）与全部 7 项几何测量按钮；窄视口下 `QToolBar` 自动折叠溢出按钮并通过 Fluent `chevron_double_right` 图标提供展开菜单。开启十字焦点时，图像底栏就地显示紧凑 `X`/`Y` 数值框与 `居中` 按钮；测量标注气泡自动钳位在画布可视区域内。
- 9 个图像增强、复原与测量辅助工具窗口统一通过外层 ADS 注册为默认悬浮、可自由停靠至主窗体上下左右及分组标签页的延迟实例化面板，并随 `layout.json` 保存/恢复停靠位置。
- 静态滤波参数的实时预览只改变独立显示缓冲，状态文字明确提示“预览”与“点击执行应用”。取消、关闭/隐藏或切换目标后恢复工作图显示；正式执行才提交一次可撤销的像素修改。防抖和异步回调必须绑定目标及内容版本，不得在切换后沿用当前活动窗口作为旧请求的目标。

## 10. 全局顶部安全状态横幅（Stage 1）

- 新增状态告警表面令牌 `bannerWarnBg`（QSS 占位符 `@BANNER_WARN_BG`），在 `dark`、`light`、`cool_breeze`、`high_contrast` 四套主题中统一定义，专用于出束/告警状态的横幅底色，不复用普通 `panelBg`。
- `#SafetyStatusBanner` 挂载于 `WorkbenchShell::setTopBannerWidget()` 提供的顶部插槽（主窗口中心容器顶端、`ads::CDockManager` 上方），跨全窗口宽度常驻可见，不遮挡中心文档区，支持 `state=idle|xray|fault` 动态属性切换与 `repolishWidget` 刷新：
  - 状态徽标（`#SafetyEmissionBadge`）使用 `panelBg` + 2px `ready`/`warn`/`danger` 边框，与内部可读文字构成高对比（`>12:1`），搭配状态色点（`#SafetyStatusDot`）。
  - 独立显示模式标识（`SIM 模拟` / `REAL 实机`、`#SafetyModeBadge`）、设备组合、`#SafetyInterlockBadge`、等宽 `kV / µA` 实时读数与引导摘要，以及当前登录角色徽标（`#SafetyRoleBadge`）。
  - `故障复位` 按钮仅在 `fault` 锁定态显示，采用中性按钮异步复位联锁状态；右侧常驻 `软件关束 (F12)` 按钮采用 `variant=stop` 红框停止样式，显式标注软件关束命令而非硬件急停，点击与 `F12` 快捷键均通过异步管线执行。

## 11. 设计令牌 v2.0 完整 8 态矩阵、零抖动与微动效契约（Stage 5）

- **`design-tokens.json` v2.0.0**：新增顶层 `"motion": { "fastMs": 80, "normalMs": 120, "reducedMs": 0 }` 与四套主题全量 8 态令牌（`Normal`、`Hover`、`Pressed`、`Focus`、`Checked/Active`、`Disabled`、`ReadOnly`、`Error`），涵盖 `controlReadOnly*`、`controlError*`、`border{Hover,Pressed,Focus,Checked,Disabled}`、`row{Hover,Selected,SelectedHover}Bg`、`tab{Hover,Active,Pressed}Bg`、`splitter{Idle,Hover,Pressed}`、`stop{Hover,Pressed}Bg`、`icon*`，并提高深色模式滚动条手柄不透明度（`0.30` / `0.52`）。
- **零 1px 几何抖动**：所有交互控件及 `QTabBar::tab` / `SARibbonTabBar::tab` 在全部 8 个状态下保持恒定边框宽度（如输入框/按钮恒定 `1px`、标签页底边恒定 `2px`），禁止在 `:selected` / `:hover` / `:focus` 间切换不同线宽导致布局重排。
- **主题感知箭头与颜色控件**：SpinBox/ComboBox 箭头通过 `@CHEVRON_UP_ICON` / `@CHEVRON_DOWN_ICON` 自动随深浅主题切换高对比 SVG；颜色选择器复用 `ct::ui::ColorSwatchButton`（替代内联 QSS），业务页面零散内联 `setStyleSheet()` 全部收敛到全局 QSS 与动态属性。
- **微动效与 Reduced Motion**：`ct::ui::SmoothTransitionHelper` 通过 `ThemeManager::motionDurationMs()` 统一驱动 `80 ms`（悬停）与 `120 ms`（状态横幅脉冲）`OutCubic` 过渡；当开启「减少动效 (Reduced Motion)」后持续时间为 `0 ms`，同步瞬时完成状态切换，不触发计时器轮询。
