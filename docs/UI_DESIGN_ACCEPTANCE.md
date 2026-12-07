# 统一设计语言验收记录

日期：2026-11-29。基于当前工作区，不覆盖既有未提交迁移和图像处理改动。设备运行使用模拟配置，未调用真实硬件。

## 改动范围

- JSON 令牌集中控制正文/辅助/标题字号、三档密度、圆角、表面与语义颜色。保留四主题映射，清除主题覆盖文件中的重复调色规则。
- 主按钮与品牌强调色分离；停止按钮采用明确文字、Fluent 图标、红色边界；禁用、键盘焦点及输入错误有独立样式。
- 标准布局、表格行高、面板标题、对话框和日志应用统一规则；滚动内容保留完整值可达性。
- 工具栏由 Qt 样式度量控制垂直留白，底部分隔线独立绘制一次；不通过移动按钮伪造居中。
- ADS 尊重内容最小宽度；初始面板尺寸按同一分隔器统一计算，修复文件浏览区占据半屏、图像区被压缩的问题。恢复/重新显示不重置合法分屏比例。
- Shell 系统按钮复用应用样式；同属深色的主题切换更新图标缓存。默认 SVG 渲染使用当前设备像素比。
- 日志语义色跟随主题；切换时保持阅读位置。无硬件命令、处理算法或采集状态机变更。

## 自动化检查

`CtVisualTest` 从2项扩展至5项。新增/扩展覆盖：

1. JSON必需颜色角色与四主题映射、QSS令牌替换。
2. 主按钮正常/悬停/按下文字对比度 ≥4.5；禁用主/次/停止按钮；焦点、按下、选中与错误控件实渲染。
3. 紧凑/均衡/舒适 ×100%/150%用户字号的控件高度、字体度量、表格行高和面板边距。
4. Dark→Cool Breeze图标刷新；既有迁移测试继续检查直接深浅切换缓存复用。
5. 实际 Shell 布局保存恢复后隐藏/重开面板的可用宽度；1280/1600窗口图像区宽度；工具栏上下留白误差≤1逻辑像素。

最终构建：Debug / Release均成功。Release完整CTest 5/5通过，共66个GoogleTest用例（10+17+25+9+5），总耗时52.84秒。

日志：`out/design-language/debug-build.log`、`release-build.log`、`ctest-debug.log`、`ctest-release.log`。Debug完整CTest同样5/5通过、66用例通过，总耗时173.62秒。

主按钮对比度复核（正常/悬停/按下）：深色 6.15/5.09/7.81，浅色 7.06/5.59/8.92，Cool Breeze 6.17/5.29/7.96，高对比度 14.37/15.83/10.28，均高于4.5。Markdown相对链接与代码围栏检查通过，`git diff --check`通过。

## 视觉证据

图片只保留在 `out/design-language/`，不提交生成图片。程序真实运行、抓取实际 Qt Widgets，未用设计稿代替。

| 场景 | 证据 |
| --- | --- |
| 最大化深色/浅色/Cool Breeze | `release-100/01-dark-workspace.png`、`02-light-workspace.png`、`03-coolbreeze-workspace.png` |
| 七页Ribbon | `release-100/page-*.png` |
| 1280×720、1600×1000逻辑区域 | `release-100/workspace-*.png` |
| 高对比度、150%用户字号 | `release-100/high-contrast.png`、`font-150.png`、`settings-font-150.png` |
| 射线源/探测器/运动/配方 | `release-100/panel.*.png` |
| 设置各页、RAW导入、保存、滤波 | `settings-*.png`、`raw-import.png`、`image-save.png`、`04-filter-dialog.png` |
| 四图与浮动 | `four-images.png`、`floating.png` |
| 控件状态 | `states-1.png`至`states-4.png` |
| 150% DPI | `release-150/`同名图片；通过`QT_SCALE_FACTOR=1.5`运行 |

已复查最大化、窄窗口、设置及局部面板：图像可见，设置底部操作可达；设备表单可滚动，运动实测角度完整显示；主按钮、停止、禁用和错误有明确差异。浅色画布仍为暗色。

## 边界与未验证项

- 150% DPI为同一显示器的Qt缩放测试；未改变用户Windows显示设置，未验收多显示器跨DPI拖动和实际系统DPI热切换。
- 程序截图不包含Windows原生标题栏非客户区；原生浮动窗框、系统菜单和文件选择对话框保留系统行为，未声称像素级验收。
- 已验证自动聚焦及现有命令快捷键回归；尚未逐一人工遍历所有菜单/自动隐藏浮层的完整Tab顺序和屏幕阅读器流程。
- 窄区内容使用滚动、菜单溢出和完整值提示；文件树长路径仍遵循原生省略规则。未改变运动单位或DR/CT参数含义。
- 混合未提交基线下不做整体提交，保持原有Git暂存区。仅本轮相对开工备份的差异位于`out/design-language/implementation.patch`与`changed-files.json`，后续可独立审查。

## 最终收尾

Debug：5/5 CTest、66用例通过（173.62秒）；Release：5/5 CTest、66用例通过（52.84秒）。最终Release的150% Qt DPI专项5/5通过。无测试跳过，环境与人工检查边界如上。


## 后续交互验收：键盘、菜单、自动隐藏（2026-11-29）

本次继续使用隔离设置、示例图像及无硬件命令的验收面板。新增`CtVisual.KeyboardMenusAndAutoHide`，通过真实Qt键盘/鼠标事件验证交互，而非只调用业务方法。

### 已修复

- ADS标签与侧栏标签可聚焦；图钉可用Space操作，并提供可访问名称。
- 普通、悬停、按下、选中、键盘焦点使用独立状态；选中/固定不覆盖悬停及按下。预留焦点边界，切换状态不改变标签尺寸。鼠标释放、隐藏和失去抓取清除按下状态。
- F6/Shift+F6切换文档与工具窗格；跨浮动窗口时先激活目标窗口、再排队聚焦，修复焦点留在浮动窗的问题。
- 方向键/Home/End切换组内标签，Enter/Space进入内容；Shift+F10及菜单键打开标签菜单。
- 自动隐藏标签可通过Tab到达；Enter/Space展开进入内容，Esc收起返回侧栏；恢复停靠保持控件可用。
- 自动隐藏标题栏覆盖ADS高优先级紫底规则，使用中性表面与主文字；标题按钮补齐焦点、悬停、按下反馈。
- 默认ADS菜单在CTStudio呈现层翻译为“浮动窗口/自动隐藏/恢复停靠/关闭”等，子菜单方位也本地化；框架不注入CT语言。
- 搜索执行同一个QAction后收起候选浮层。

### 验收证据

`out/interaction-acceptance/release-100/`：`keyboard-tabs-1..4.png`、`tab-normal-*`、`tab-hover-*`、`tab-pressed-*`、`keyboard-menu-*`、`autohide-open-*`、`autohide-menu-*`；1/2/3/4分别为浅色、深色、Cool Breeze、高对比度。150%Qt DPI对应`release-150/`。

自动检查覆盖：F6正反向、浮动窗返回、组内切换、图钉Space、标签按下清理与尺寸不变；自动隐藏Tab可达、Enter进入、内容Tab顺序、Esc返回、恢复停靠；键盘菜单Down/Right/Enter/Esc、禁用项跳过、子菜单执行一次、命令搜索候选关闭。

另使用Windows真实键盘输入，在最大化隔离窗口检查F6和Shift+F10；观察到标签焦点与默认停靠菜单。桌面截图用于观察，生成物不提交。自动事件截图复查确认浮出标题已去除紫底、中文菜单完整。

结果以本节最终测试记录为准。仍未覆盖：屏幕阅读器逐项朗读、多显示器跨DPI切换、Windows原生文件对话框所有键盘路径。此前关于停靠键盘/菜单/自动隐藏的未验证项由本节验收替代；不将这三项以外的环境验收宣称完成。


浅色150%截图追加修复：ADS基础QSS给自动隐藏标题按钮强制指定白色图标，导致浅色背景上的关闭/收起/恢复停靠不可辨。保留ADS基础几何，移除其硬编码icon属性，通过现有IconManager绑定Fluent SVG并响应主题刷新。复查`release-150/autohide-open-1.png`确认三个图标恢复深色线条，命中区与键盘焦点不变。

补充回归：自动隐藏面板中的子对话框按Esc仅关闭对话框、面板保持展开；全局导航过滤器绕过QDialog和Qt Popup，避免抢占菜单/下拉框键盘操作。


最终结果（当前工作区）：Debug完整CTest 5/5通过（163.77秒），Release完整CTest 5/5通过（50.89秒）。实际GoogleTest用例68项：框架10、迁移17、采集26、图像处理9、视觉/交互6；采集项包括并行开发已加入的测试，非沿用旧计数。150%Qt DPI交互专项通过，覆盖四主题及子对话框隔离。`git diff --check`通过。

最终日志：`out/interaction-acceptance/ctest-debug.log`、`ctest-release.log`、`keyboard-150.log`。原有暂存与其他设备改动保留；本轮8个文件的审查差异保存在`out/interaction-acceptance/implementation.patch`，未混合提交其他改动。


## 完整外围紫色边框专项（2026-11-29）

修复两类根因：一是相同窗格重复聚焦直接返回、切换内容后绘制层可能被遮住；二是Qt会向子控件广播WindowActivate，旧逻辑在每个子Dock上重新选区，最后可错误落到文件浏览面板。现在统一绘制层、补齐同区刷新、合并布局后更新并重置层级，仅处理顶层窗口激活。

去掉ADS标签focused独立紫色顶部线；键盘焦点虚线移至文字内侧，标签与内容连接处没有紫色线。绘制层透明穿透鼠标，分屏尺寸不变。浮动命令同时明确激活目标文档。

新增`CtVisual.UnifiedJointOutlineAcrossWorkspaceTransitions`：浅/深主题分别覆盖反复点击标签、画布、工具栏、浮动、重新停靠、直接ADS重排（拖放的布局路径）、分屏后点击、保存恢复后切换。主动降低并隐藏绘制层后点击画布，确认可恢复；对子Dock发送WindowActivate，确认不会抢占图像高亮。自动检查单一可见绘制层、正确区域、置顶叠放、左右外沿及接合处无描边。

图片在`out/focus-outline/release-100/`与`release-150/`，文件名`joint-1-*`（浅色）、`joint-2-*`（深色）；后缀包括tab-a/tab-b、canvas、toolbar、floating、redocked、ads-drop、child-window-activation、split、restored、restored-tab。本轮为真实Qt窗口及事件验收，未连接真实设备；未声称人工拖动所有罗盘位置或跨显示器DPI已验收。


本专项最终结果：Debug完整CTest 5/5通过（190.20秒），Release完整CTest 5/5通过（62.97秒），各69项GoogleTest通过（10+17+26+9+7）。150%Qt缩放专项通过（9.00秒），深浅主题重新停靠与恢复截图已复查。`git diff --check`通过。

日志：`out/focus-outline/ctest-debug.log`、`ctest-release.log`、`focus-150.log`。本轮相对实施前的7文件差异保存在`out/focus-outline/implementation.patch`，保留原有Git暂存及其他设备改动。


## 工业 DR/CT 图像处理 34 项能力查缺补漏与浮窗 UI 验收（2026-11-29）

本次将原「图像处理」单页拆分为「图像增强与校准」与「高级复原与融合」两页（顶层 Ribbon 共 8 页），并在不挤占左右停靠面板的前提下新增 6 个与当前活动 `ImageWindow` 实时同步的非模态工作台浮窗：交互式窗宽窗位/Gamma/256-bin 直方图、1D 灰度剖面曲线、平暗场/坏点图/多帧平均/实时预览软校准、2D FFT 频谱与共轭对称陷波编辑器、版本化 JSON 多步处理配方管理器、多图几何与融合工作台（ITK 5.4.4 2D 配准 / 16-bit 拼接 / HDR 融合），同时在 `FilterParameterDialog` 增加单算法预设栏与文件路径选择器，在 `MeasurementListDialog` 增加 CNR 参考背景设置。

### 截图检视发现与修复

首轮 `CtVisual` 实窗截图检视发现 5 项细节缺陷并全部修复后二次截图复查确认：
- Ribbon 大按钮截断：将「窗宽/直方图」「形态学处理」「FFT 频域滤波」「反卷积复原」精简为「窗宽映射」「形态学」「FFT 滤波」「反卷积」（完整说明保留在 tooltip），消除 100% 与窄窗下的省略号裁切。
- 直方图与 1D 灰度剖面 X 轴末位刻度裁切：修正首尾刻度文字绘制矩形严格落在 `plotRect` 内（左端 `AlignLeft`、右端 `AlignRight`），完整显示 `0..255` 及 `0 px..640 px`，并微调对话框最小宽度使统计摘要单行对齐。
- 校准对话框：平场目标均值 `0.0` 增加 `自动 (平场中值)` 特殊文本，优化暗场/平场内部卡片边距。
- 预设配方对话框：加宽左侧配方列表（264–290 px）消除内置长名称横向滚动条，并在加载配方后将文本输入框光标复位至 0。
- 多图工作台：补齐统一的 `PanelTitle` + 后端徽章（`ITK 5.4 + OpenCV 4.12`）顶栏，并将状态提示与取消按钮收束为单行底栏。

### 验收证据与边界

- 截图产物：`out/acceptance/imgproc-34-release/` 与 `out/acceptance/imgproc-34-debug/`，包含 `07-dark-imgproc-maximized.png`、`07b-dark-advanced-maximized.png`、`page-测量工具.png`、`04-filter-dialog.png`、`dialog-wl-histogram.png`、`dialog-wl-histogram-light.png`、`dialog-line-profile.png`、`dialog-calibration.png`、`dialog-fft-spectrum.png`、`dialog-fft-spectrum-light.png`、`dialog-preset-recipes.png`、`dialog-multi-image.png`。
- 完整回归（MSVC 14.44 + Qt 6.11.0 + OpenCV 4.12.0 + ITK 5.4.4，串行 `-j 1`）：
  - Release CTest 5/5 通过（66.53 秒），Debug CTest 5/5 通过（219.70 秒）。
  - 实际 GoogleTest 用例 77 项零跳过通过：WorkbenchKit 10、CtMigration 17、CtAcquisition 26、CtImageProcessing 17（含 ITK Wiener/RL/Tikhonov 反卷积与 Translation/RigidEuler2D 配准 80 ms 通过）、CtVisual 7。
- 未验证边界：真实平板探测器暗场/平场/坏点实机标定、真实机械位移大视场拼接与真机多 kV HDR 采样受现场硬件约束未在本次离线验收中执行；跨显示器多 DPI 实时迁移与屏幕阅读器朗读仍待专项验收。


## CPU 图像处理管线重构与未保存保护验收（2026-12-01）

本次完成五阶段 CPU 图像处理管线重构（`ct_image_pipeline` 独立无 Widget 静态库、`ImageDocument` 与 `ImageCanvas` 职责分离、有界单流 `LivePreviewPipeline`、`DisplayPreparationService` 异步显示与分析合并、统一多车道线程调度与一次性 OpenCV/ITK 算子线程上限、以及基于 `WorkbenchShell` 异步 `DocumentCloseGuard` 的统一未保存保护与无损原子写盘校验）。

### 新增 UI 与截图检视修复

本次新增统一批量未保存确认框 `UnsavedDocumentsDialog`（支持单/多文档勾选、全选/全不选、保存所选并关闭/全部放弃/取消）、脏状态标签/标题/状态栏 `*` 标记、实时流离线操作自动克隆冻结快照（`实时采集 · 快照 #N *`）及 `文件` 页 `保存图像 (Ctrl+Shift+S)` 与 `另存为` 命令。

首轮 100%/150% DPI 真机截图及 `CTStudio.exe --ui-snapshot` 检视发现 3 项细节问题并全部修复后二次截图复查确认：
- `UnsavedDocumentsDialog` 第三列「规格与状态」在默认宽度 620 px 下出现较早省略号截断：将对话框默认宽增至 760 px（最小 680 px），列 0 设交互宽度 210 px、列 1 按内容自适应、列 2 `Stretch`，100%/150% DPI 与深/浅主题均清晰完整。
- `WindowLevelHistogramDialog` 底部统计摘要在窄宽下右侧轻度裁切：为 `statsSummaryLabel_` 启用 `setWordWrap(true)`，完整折行显示过饱和百分比。
- `文件` Ribbon 页 `另存为` 命令图标名 `save_as` 未命中 Fluent SVG 资源导致图标空白：改为已内置的 `save_copy`（命中 `save_copy_20/24_regular.svg`），与 `保存图像` 视觉线宽和对齐完全一致；并更新 `main.cpp` 快照模式至完整 8 页 Ribbon 及异步实时预览帧等待。

### 验收证据与性能基准

- 真机视觉产物：`out/acceptance/pipeline-refactor-visual-20261130/`，含 `dpi100/`、`dpi150/`（`unsaved-dialog-dark.png`、`unsaved-dialog-light.png`、`workspace-dirty-snapshot-dark.png`、`workspace-dirty-snapshot-light.png`、`01-dark-workspace.png`、`02-light-workspace.png`、`dialog-wl-histogram.png`、`dialog-fft-spectrum.png` 等）及 `app-snapshot/`（`CTStudio.exe --ui-snapshot` 20/20 全部 pass，含全部 8 页 Ribbon、`文件.png` 与 `实时采集预览.png`）。
- Release 性能基准（`out/acceptance/pipeline-refactor-bench-20261130/benchmark_report.md`，MSVC 14.44 `/O2`，硬件线程 `H=12`，一次性算子上限 `cap=3`，20 帧预热 + 200 帧实测）：
  - 全部分辨率与并发场景下主线程 UI 回调耗时 p95 为 `0.006–0.010 ms`，10 ms UI 心跳抖动 p95 为 `0.57–0.73 ms`。
  - 基础实时预览（S1）：`1024×1024` p50 `1.89 ms`（`474.8 FPS`）、`1536×1536` p50 `5.61 ms`（`168.4 FPS`）、`3072×3072` p50 `21.29 ms`（`45.9 FPS`，20 Hz 实拍节拍 `P1` 0/60 丢帧、端到端 p95 `28.03 ms`）。
  - 实时融合暗/平场校准 + 并发重型离线 11×11 中值滤波（S5）：`1024×1024` `224.9 FPS`、`1536×1536` `108.5 FPS`、`3072×3072` `28.5 FPS`（UI 心跳抖动 p95 `0.73 ms`）。
  - 过载边界验证（`P2`，`3072×3072` 20 Hz 同时开启暗平场+坏点+4帧平均+递归+测量）：单帧处理 p50 `363.56 ms`，有界单待处理槽稳定丢弃 51/60（85.0%），无饥饿、无内存失控（峰值工作集平稳保持 `808.2 MiB`），UI 抖动 p95 `0.68 ms`。
- 最终完整回归（2026-12-01 二次复核 F1/F2 修复后，串行 `-j 1`）：
  - Release CTest 6/6 通过（61.63 秒），Debug CTest 6/6 通过（242.76 秒）。
  - 实际 GoogleTest 用例 **111 项**零跳过通过：WorkbenchKit 11、CtMigration 17、CtAcquisition 26、CtImageProcessing 17、CtImagePipeline 33（含 R1–R6 及 F1/F2 全部 8 组新增确定性回归与 `ScratchBufferPool` 生产命中校验）、CtVisual 7。
  - 二次复核探针逐项复核（独立副本）：`QUEUE pendingB=1 / executedB=1`、`LIVE/STOPPED_LIVE=9000,false`、`SAVE_RACE closed=0 exists=1`、`UI_BACKLOG afterDetachEvents=0`、`UI_SYNC_COMMIT elapsedMs=0`（4096×4096、8 个全图 ROI，由 411 ms 降至 0 ms）、`UI_MAPPING afterEvents=0`、`REBIND oldCount=0 newCount=1 pending=0`、`LIVE_CLOSE done=1 proceed=1 liveDirty=0`。
  - 接入 `ScratchBufferPool` 后更新 Release 性能基准（`out/acceptance/pipeline-refactor-bench-20261130/benchmark_report.md`）：`1536×1536` 基础实时预览 `205.5 FPS`（p50 `4.67 ms`），`3072×3072` 基础实时预览 `51.6 FPS`（p50 `18.62 ms`），`3072×3072` 融合暗平场 + 并发 11×11 中值 `33.3 FPS`（UI 抖动 p95 `0.76 ms`）。
  - `WorkbenchKit` Release 安装包与独立模板 `templates/workbench-app`（`WorkbenchNotes.exe`）构建通过，未引入任何 CT 业务依赖。
- 未验证边界：真实硬件联机采集（Varex 4343HE、X-RAY WorX S300、S600、DLine、真实运动与安全 IO）、真实硬件帧率与出束安全回路未在本次模拟环境中验收；多显示器跨 DPI 拖动与屏幕阅读器完整遍历仍待专项验收。


## 交互体验与工作台专项升级验收（2026-12-02）

本次围绕 12 项桌面工作台与影像交互升级完成实现与三轮实窗截图验收：整窗拖拽打开多文件（未知扩展名自动唤起自定义格式导入）、全面移除 `.ctimg` 并将默认无损保存迁移至 16-bit 无压缩 Baseline TIFF（`.tif`，兼容第三方看图与元数据回读）、客户自定义二进制格式导入（支持跳过文件头字节智能推断二进制/ASCII 长宽、候选列表、预设管理与实时缩略图预览）、主状态栏统一任务进度胶囊（支持取消与多任务弹窗，移除各面板分散 `QProgressBar`）、应用设置新增「图像处理」「测量与十字线」「快捷键」页面与「关闭按钮最小化到系统托盘」选项、全量 `Ctrl`/`Alt` 组合快捷键及冲突检测、可配置图像十字焦点与底栏就地 `X`/`Y` 调整、图像窗左上角工具栏全量补齐并支持窄窗自动折叠、9 个处理/复原/测量工具窗接入 ADS 默认悬浮可四向停靠与延迟实例化、暗色/浅色/冷风三套主题辅助文字提亮、以及状态栏分段状态徽标与设备面板去枚举化精简。

### 三轮截图检视发现与修复

- **首轮检视（`grill_me_visual` / `grill_me_snap`）发现并修复**：
  - `SettingsDialog` 快捷键页「操作」列过窄导致「清空」按钮文字裁切，且空快捷键显示英文 `Press shortcut`：固定「操作」列宽 76 px、压缩表内按钮内边距，并将内置 `QLineEdit` 占位文案中文化为「按下组合键…」。
  - `CalibrationDialog` 默认宽下「合成方式」下拉、「平场目标均值」数值框与「一键联合校准」主按钮出现边缘裁切：将默认浮窗宽增至 640 px、精简标签与 `自动(中值)` 特殊文本，完整说明保留 tooltip。
  - `WindowLevelHistogramDialog` / `LineProfileDialog` 浅色主题下绘图画布仍为深底导致坐标轴刻度对比度偏低：浅色主题改为 `tok.surface` 浅底渲染，深浅主题刻度与曲线均高对比清晰。
  - `FilterParameterDialog` 参数预设行下拉框与「保存」按钮重叠、底部按钮裁切：压缩预设行按钮并赋予下拉框 `Expanding` 策略、将默认尺寸调至 `460×540` 并精简项为「自定义」。
  - `ImageCanvas` 测量标注气泡在靠近画布右缘时溢出裁切：在 `drawCalloutPill` 中对气泡矩形按 `painter.viewport()` 边界钳位。
  - `RawImportDialog` 在 0 字节无效载荷下「导入图像」主按钮仍可点击：接入载荷校验实时控制确认按钮启用状态。
- **二轮与三轮复核（`grill_me_visual_v2` -> `grill_me_visual_v3` / `grill_me_snap_v3`）发现并修复**：
  - 窄视口下 `ImageToolbar` 隐藏溢出工具后未显示可见 `>>` 按钮：为 `toolbar_` 设置 `Ignored` 水平策略与 `minWidth(0)`，在 `ImageToolbarStyle` 扩展 `PM_ToolBarExtensionExtent` 至 22 px，并在 `main.qss` 与 `ImageWindow` 中为 `qt_toolbar_ext_button` 绑定 Fluent `chevron_double_right` 主题自适应图标；三轮复查确认 `09-narrow-960x600.png` 与 `测量与降噪演示.png` 均清晰显示 `>>`。
  - `MotionControlPanel` 目标位置与速度数值框缺单位且偏窄：拆分为独立行并按所选轴动态切换 `°`/`°/s`（转台）与 `mm`/`mm/s`（直线轴）；三轮复查确认 `panel.motion.png` 清晰显示 `0.00 °` 与 `20.0 °/s`。

### 验收证据与边界

- 最终视觉产物：`out/acceptance/grill_me_visual_v3/`（100+ 项多主题/对话框/面板/响应式截图）与 `out/acceptance/grill_me_snap_v3/`（`CTStudio.exe --ui-snapshot` 20/20 全部 pass）。
- 自动化回归（MSVC 14.44 + Qt 6.11.0 + OpenCV 4.12.0 + ITK 5.4.4，串行 `-j 1`）：
  - Release 构建 0 错误；Release CTest **6/6 全部通过**（`WorkbenchKit` 3.05s、`CtMigration` 11.38s、`CtAcquisition` 7.42s、`CtImageProcessing` 4.88s、`CtImagePipeline` 7.25s、`CtVisual` 49.63s）。
  - Debug 构建 0 错误；Debug 核心 5 套 CTest（`WorkbenchKit`、`CtMigration`、`CtAcquisition`、`CtImageProcessing`、`CtImagePipeline`）全部 100% 通过。
- 未验证边界：Windows 资源管理器真实外部文件拖拽投放事件、Windows 系统托盘气球通知/任务栏交互与真实硬件联机采集受自动化测试环境限制未进行实机人工点击验收；已通过单元测试验证对应逻辑路径。

## 2026-12-02 静态滤波实时预览补充验收

- 版本：`2a1d259e` 加工作区首轮修复与 I09a/I09b 追加修改；MSVC 14.44、Qt 6.11.0、OpenCV 4.12.0、ITK 5.4.4，隔离 Release 完整构建。
- 交互：预览仅使用独立显示缓冲，参数调整不提交像素和历史；状态文字提示“预览”“点击执行应用”。确认执行只提交一次；取消、关闭/隐藏、切换目标和换图均恢复工作图显示，并拒绝迟到结果。
- 回归：新增三项 `CtImagePipeline.FilterPreview*` 3/3 通过；全量 CTest 6/6 通过（124.03 秒），含 `CtVisual` 67.91 秒。具体测试与命令见[审查文档追加记录](CODE_REVIEW_CONSOLIDATED_2026-12-02.md#实时预览补充复审与修复2026-12-02)。
- 实际截图：`out/acceptance/filter-preview-fix-20261202/targeted-captures/` 与 `full-captures/` 分别保存专项及全量运行的 `preview-panel.png`、`preview-window.png`；已目视检查两次面板，提示完整、控件对齐、按钮可读，无截断或重叠。主程序 `CTStudio.exe --ui-snapshot .../app-snapshots --no-restore` 退出码 0、20/20 场景通过；已查看深色滤波浮窗及浅色工作区，布局/工具栏/面板/状态栏保持协调。
- 范围：未增加主题令牌或控件样式；本轮未运行 Debug 或跨屏混合 DPI；采用隔离模拟项目，不连接真实设备。

## 2026-12-03 全项目审查整改与视觉复检验收

- **验收基线**：在检查点 `fb9eff25` 基础上完成 [PROJECT_REMEDIATION_PLAN_2026-12-02.md](PROJECT_REMEDIATION_PLAN_2026-12-02.md) 全部 Phase A–D 改造，MSVC 14.44 + Qt 6.11.0 + OpenCV 4.12.0 + ITK 5.4.4（`/W4 /permissive-` 零告警）。
- **两轮真机截图视觉审阅闭环**：
  - 采集命令：`CTStudio.exe --ui-snapshot out/acceptance/remediation-20261202-v2 --no-restore`（20/20 pass）及 `CTSTUDIO_VISUAL_OUT=.../visual-tests CtVisualTest.exe`（8/8 pass，生成 109 张多主题/高对比度/150% 字号/960×600 窄窗/对话框/分屏截图）。
  - **首轮检视验证通过项**：高对比度深色壳同步与深色勾选 SVG（`check_dark.svg`）、浅色主题对比度及停靠箭头令牌、150% 字号下状态栏胶囊与设置对话框缩放、RAW 导入深底预览文字 `#E6EAF0` 对比度、离主线程异步校准/多图融合对话框，以及深/浅/冷风/浮动/实时预览/启动页整体质感。
  - **首轮发现并完成修复的 4 项 P1 排版/截断缺陷**：
    1. 150% 字号下 Ribbon 底部组标题（`停靠面板`/`采集与安全`/`日志`）垂直裁切：在 `WorkbenchShell::setInterfaceScale` 联动缩放 `SARibbonBar::setPanelTitleHeight` 并触发 `updateRibbonGeometry()`。
    2. 960×600 窄窗与 150% 字号下右侧 `采集配方` 面板截断底部表单与 `启动采集` 主按钮且无可见滚动条：在 `WorkbenchShell::addPanel` 对自滚动面板使用 `ForceNoScrollArea` 消除双重嵌套 `QScrollArea`，将侧栏下拉框设为弹性收缩，并将 `启动采集`/`停止/中止`/`边界暂停`/`复核继续` 固定于滚动视口底部。
    3. 150% 字号下左侧 `文件浏览` 顶部刷新/过滤按钮被下拉框挤出右缘，且 960×600 下底部 `单击直接打开图像` 复选框被截断：为 `quickRootCombo_` 启用 `AdjustToMinimumContentsLengthWithIcon` + `Ignored` 策略、收敛最小宽度并设定 `QTreeView` 最小高度，消除外层冗余滚动包装。
    4. 150% 字号下底部 `任务队列` 表头 `已保存 / 计划` 两端裁切：为 `TaskQueuePanel` 与 `AlarmPanel` 按表头 `fontMetrics` 与字号缩放动态计算列宽。
  - **二轮复检结论（`remediation-20261202-v2`）**：**PASS（0 P0 / 0 P1）**，上述 4 项 P1 全部闭环解决，深/浅/高对比度/独立设备面板无回归。遗留非阻塞 P2 备注：① `四图分屏.png` 窄分屏激活标签 `图像 A` 在带钉选/关闭图标时仍有轻微截断；② 右侧设备面板 4 标签页在显示关闭按钮或 150% 字号下存在横向溢出滚动（既有现象）；③ 默认左栏宽下 `文件浏览` 下拉框文字按弹性宽度省略以保障右侧工具按钮可见。
- **全量自动化门禁**：
  - Release CTest **6/6 通过**（`WorkbenchKit`、`CtMigration`、`CtAcquisition`、`CtImageProcessing`、`CtImagePipeline`、`CtVisual` 8/8）；
  - Debug 核心 **5/5 通过**（`-E CtVisual`）；
  - 独立设备库 `devices/xrayworx` **3/3 通过**（`XRAYWORX_SDK_ROOT`）、`devices/varex4343he` **3/3 通过**（`VAREX_SDK_ROOT`）；
  - `WorkbenchKit` 安装树隔离校验通过（CMake 仅导出 `WorkbenchKit`，6 份第三方许可齐全）+ `templates/workbench-app`（`WorkbenchNotes.exe --smoke`）通过；
  - `python tools/check-repository.py` 通过（22,090 文件、21,847 Fluent SVG，0 报错）。
- **未验证边界**：未连接真实 X-RAY WorX / Varex 硬件出束或修改 Windows COM 注册；未进行多显示器混合 DPI 真机实测；Debug 模式未执行 `CtVisual`。


## 2026-12-03 最近提交四项问题及二次复审补强验收

- 基线为 `46fa92cc` 后工作区四项修复及二次复审两项 P1 补强，具体问题与新增回归见[提交复审记录](CODE_REVIEW_46FA92CC_2026-12-03.md)。暗场、平场与坏点图（BPM 导入及自动检测）均按各自独立序号合并到最新不可变快照且不递增 `epoch_`，既互不覆盖也不误取消较晚排队的暗平场合成；BPM 导入已迁至后台 `BackgroundBatch`，多任务进度胶囊按 `activeCalibTaskIds_` 独立跟踪；清空/整套导入仍递增 `epoch_` 使旧请求失效，取消或被新操作覆盖时在状态栏明确提示。
- 首轮六项专项回归（Release 6/6 110.24 秒 / Debug 核心 5/5 145.35 秒）后，二次复审再补齐退休回调跨线程二次解除排空、日志 `removeSink` 同类排空与坏点独立合并回归；最终复验 Release 全量 CTest **6/6 通过（99.81 秒，含 CtVisual 8/8 45.74 秒）**、Debug 核心 **5/5 通过（`-E CtVisual`）**、`WorkbenchKit` 安装与 `WorkbenchNotes.exe --smoke` 通过、`python tools/check-repository.py` 0 报错。本轮没有运行 Debug CtVisual。
- 真实 Qt 运行截图位于 `out/acceptance/commit-review-46fa92cc-20261203/`：`fix-targeted-captures/merged-calibration.png` 与 `fix-full-captures/merged-calibration.png` 展示两类参考同时保留；已查看专项图，均值 1000 / 扣暗平场目标均值 49000 可读，标签、按钮、状态提示未截断或重叠。
- 主程序 `--ui-snapshot .../fix-app-snapshots-verified --no-restore` 观察到退出码 0，20/20 场景通过；已查看主程序深色滤波浮窗及浅色工作区，没有发现此次修改引入的布局或对比度问题。二次补强未修改控件布局、主题或样式。截图日志中的 Windows 窗口几何 1 像素调整提示保留。
- 未新增颜色、图标或控件样式；使用隔离模拟项目，不连接硬件、不出束、不修改 COM 注册，未验证跨屏混合 DPI。

## 2026-12-03 Stage 0+1 依赖基线与全局安全状态横幅（SafetyStatusBanner）验收

- **基线与分支**：在 `main@93cffa49`（PR #1 合并基线）上新建 `feat/stage0-1-env-safety`，完成 `vcpkg.json` + `.github/workflows/ci.yml` + 本机 `D:\vcpkg-work`（`opencv4 4.14.0` 含 `nonfree`、`wavelib`、`zlib`）基线搭建，并实现 `WorkbenchShell::setTopBannerWidget` 通用顶部横幅槽、`bannerWarnBg` 四主题令牌、`#SafetyStatusBanner` 组件及 `DeviceModule` 异步安全控制绑定。编译环境为 MSVC 14.43 + Qt 6.10.2 + `CT_HAVE_ITK=0`（ITK 可选，相关反卷积/2D 配准测试按设计跳过）。
- **自动化验证**：
  - Release 构建：`cmake --build --preset local-release --parallel 4` 通过（`/W4 /permissive-` 零告警）。
  - 串行 CTest 门禁：`CTSTUDIO_VISUAL_OUT=D:\Agent\CTStudio\out\acceptance\stage1-safety-banner ctest --preset local-release -j 1 --output-on-failure` **6/6 全部通过**（`WorkbenchKit` 1.80s、`CtMigration` 83.14s、`CtAcquisition` 10.65s、`CtImageProcessing` 11.72s、`CtImagePipeline` 20.80s、`CtVisual` 71.43s；合计 199.57s；其中 `ItkDeconvolutionAnd2DRegistration` 因 `CT_HAVE_ITK=0` 按预期跳过）。
  - 整包快照：`out\build\windows-msvc-release\CTStudio.exe --ui-snapshot out\acceptance\stage1-safety-banner\app-snapshot --no-restore` 退出码 0，生成 20 张全页截图（含 `设备.png` 等）。
  - 独立 SDK 消费验证：`cmake --install out/build/windows-msvc-release --component Workbench --prefix .../install-workbench`、`templates/workbench-app` 独立配置编译与 `WorkbenchNotes.exe --smoke` 退出码 0。
  - 仓库巡检：`python3 tools/check-repository.py`（22,097 文件、21,847 个 Fluent SVG、链接/密钥/边界 0 报错）与 `git diff --check` 0 报错。
- **视觉截图审查**：已检视 `out/acceptance/stage1-safety-banner/` 下 `safety-banner-dark-xray.png`、`safety-banner-light-xray.png`、`safety-banner-dark-fault.png` 与 `app-snapshot/设备.png`：明暗主题出束/故障色条、状态徽标、等宽 `kV/µA` 读数、`SIM 模拟`、`联锁正常/阻断`、角色徽标、`故障复位` 条件显隐及 `软件关束 (F12)` 均清晰可读、垂直居中对齐、无截断或遮挡。
- **边界说明**：全部设备与联锁验证均基于隔离模拟环境，未连接真实硬件、未出束、未修改 COM 注册，未实测跨屏混合 DPI；后续 Stage 2 将对 21,847 个散落 Fluent SVG 进行 `.rcc` 精简打包并补齐完整三角色 RBAC。

## 2026-12-07 Stage 2 图标精简、三角色 RBAC、大类拆解与崩溃诊断验收

- **基线与分支**：在 `feat/stage2-5-full-upgrade` 完成 Stage 2 全部工程项（Fluent 261 枚精选 `.rcc` 图标、`UserAuthService` 三角色 RBAC 与审计绑定、`Logging::removeSink` 双 sink 排空加固、四大文件模块化拆解及 `CrashHandler` Windows Minidump + ZLIB 脱敏诊断包 `.zip`）；编译环境为 MSVC 14.43 + Qt 6.10.2 + `CT_HAVE_ITK=0`（相关 ITK 反卷积/2D 配准按设计跳过）。
- **自动化验证**：
  - Release 构建：`cmake --build --preset local-release --parallel 4` 通过（`/W4 /permissive-` 零新增告警）。
  - 串行 CTest 门禁：`CTSTUDIO_VISUAL_OUT=D:\Agent\CTStudio\out\acceptance\stage2-rbac-icons ctest --preset local-release -j 1 --output-on-failure` **6/6 全部通过**（`WorkbenchKit` 2.27 s、`CtMigration` 79.06 s、`CtAcquisition` 10.88 s、`CtImageProcessing` 11.01 s、`CtImagePipeline` 18.92 s、`CtVisual` 71.21 s；合计 193.37 s；包含新增 `LoggingCrossThreadDualSinkSelfAndCrossRemovalDoesNotDeadlock`、`RbacAuthLockoutAuditBindingAndPrivilegeEnforcement`、`DiagnosticBundleExportsRedactedArchiveWithoutCredentialsOrRawImages` 与 `CuratedFluentIconsAndRbacDialogsRenderCleanly`）。
  - 整包快照：`CTStudio.exe --ui-snapshot out/acceptance/stage2-rbac-icons/app-snapshot --no-restore` 退出码 0。
  - 独立 SDK 消费验证：`cmake --install ... --component Workbench`、`templates/workbench-app` 独立编译与 `WorkbenchNotes.exe --smoke` 退出码 0（私有的 `WorkbenchShellImpl.h` 未泄露进 `include/workbench/`）。
  - 仓库巡检：`tools/check-repository.py`（532 文件、261 精选 Fluent SVG、链接/凭据/产物边界 0 报错）与 `git diff --check` 0 报错。
- **视觉截图审查（`out/acceptance/stage2-rbac-icons/`）**：
  - 首轮巡检定位并修复：`LoginDialog` 盾牌图标改与标题行垂直居中对齐；`SettingsDialog` RBAC「安全策略」改紧凑横向行、「当前会话」合并排版及调整列表高度使 3 名用户与 6 枚操作按钮处于首屏可视区域；`AcquisitionControlPanel` 紧缩内边距使「多帧平均」与 4 个采集按钮完整可见；`FileExplorerPanel` 根选择器缩为「全部磁盘」避免窄栏截断；`DeviceModule` 紧急关束改用高辨识 `flash` 图标。
  - 复检确认 `login-dialog-dark.png` 与 `app-snapshot/设备.png` 全项通过；`settings-rbac-dark.png` 全 6 枚管理按钮已处于首屏无裁切（第三行 `admin` 底缘留有约 2–3 px 滚条余量，深色 spinbox 箭头/滚动条对比度留待 Stage 5 统一升级至 v2.0 8 态设计令牌）。
- **边界说明**：全部设备与联锁验证基于隔离模拟环境，未连接真实硬件或触发真实崩溃进程采样（诊断包以受控测试 `.dmp` + 脱敏日志验证）；按用户指令后续将随 Stage 3–5 联合压平为单一提交与 PR #3。

## 2026-12-07 Stage 3 GPU 视口渲染重构（OpenGL 3.3 Core + 双 PBO + 缓存叠加 + CPU 回退）验收

- **基线与分支**：在 `feat/stage2-5-full-upgrade`（Stage 2 检查点 `695882f2` 之上）完成 Stage 3 全部工程项；本机硬件 OpenGL 上下文实测为 `OpenGL 3.3 (Intel(R) Iris(R) Xe Graphics)`，`CT_HAVE_ITK=0`（ITK 相关测试按设计跳过）。
- **自动化验证与性能基准**：
  - Release 构建：`cmake --build --preset local-release --parallel 4` 通过（`/W4 /permissive-` 零新增告警，`windeployqt` 自动部署 `Qt6OpenGL.dll` 与 `Qt6OpenGLWidgets.dll`）。
  - 串行 CTest 门禁：`CTSTUDIO_VISUAL_OUT=D:\Agent\CTStudio\out\acceptance\stage3-gpu-viewport` `CTSTUDIO_BENCH_OUT=D:\Agent\CTStudio\out\acceptance\stage3-gpu-viewport` `ctest --preset local-release -j 1 --output-on-failure` **6/6 全部通过（220.91 s）**：`WorkbenchKit` `1.86 s`、`CtMigration` `85.56 s`、`CtAcquisition` `17.47 s`、`CtImageProcessing` `11.58 s`、`CtImagePipeline` `28.53 s`（47/47，含 3 项新增 `Viewport*` 用例）、`CtVisual` `75.87 s`。
  - `3072×3072 Mono16` 基准（`out/acceptance/stage3-gpu-viewport/benchmark_report.md`）：连续 W/L 拖拽（60 帧）`p50=5.19 ms`、`p95=6.90 ms`、`mean=4.79 ms`（`~208.6 FPS`）；实时帧上传+渲染（30 帧）`p50=29.27 ms`、`p95=43.58 ms`、`mean=29.28 ms`（`~34.2 FPS`）。
  - 双渲染后端全页快照：`CTStudio.exe --ui-snapshot out/acceptance/stage3-gpu-viewport/app-snapshot --no-restore` 与 `CTStudio.exe --software-render --ui-snapshot out/acceptance/stage3-gpu-viewport/app-snapshot-sw --no-restore` 均退出码 `0`（20/20 pass）。
  - 独立 SDK 消费验证：`cmake --install ... --component Workbench`、`templates/workbench-app` 独立编译与 `WorkbenchNotes.exe --smoke` 退出码 `0`（`WorkbenchKit` 保持零 OpenGL 依赖）。
- **视觉截图审查与闭环修复**：
  - 首轮视觉核查发现 GPU `app-snapshot/测量与降噪演示.png` 右缘两枚长测量气泡被视口右边界截断（原因：`ImageCanvasOverlayPainter::drawCalloutPill` 读取了离屏 HiDPI `overlayImage_` 上返回物理像素宽度的 `painter.viewport()`，而 CPU 软件视口返回逻辑像素宽度）。
  - 已改为向 `drawCalloutPill` 显式传入逻辑视口 `size()` 并重跑全套构建、CTest 6/6 与双快照；二轮复检确认 GPU 与 CPU 版 `测量与降噪演示.png`、`实时采集预览.png` 亮度、对比度、锐度、朝向与右边界夹紧完全一致，PASS（仅保留既有 demo 预设中圆与角读数局部重叠的原有非回归现象）。
- **边界说明**：ITK 后端未在本机构建启用；全部验证使用模拟采集流；按用户指令 Stage 2–5 最终将压平合并为单一提交与 PR #3。

## 2026-12-07 Stage 4 纯 C ABI 动态插件体系（SDK + 示例 DLL + PluginManager）验收

- **基线与分支**：在 `feat/stage2-5-full-upgrade`（Stage 3 检查点 `a8afcb01` 之上）完成 Stage 4 全部工程项；`WorkbenchKit` 保持 100% 零动态插件与零 CT 耦合，`CT_HAVE_ITK=0`。
- **自动化验证**：
  - Release 全量构建：`cmake --build --preset local-release --parallel 4` 通过（`/W4 /permissive-` 零新增告警）。
  - 独立第三方 SDK 编译验证：`cmake -S examples/plugins -B out/example-plugins-standalone -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build out/example-plugins-standalone`（零 Qt/OpenCV/CTStudio 内部源码依赖）编译通过，产物为 `ct_plugin_algo_gain_offset.dll` 与 `ct_plugin_sim_detector.dll`。
  - 串行 CTest 门禁：`CTSTUDIO_VISUAL_OUT=D:\Agent\CTStudio\out\acceptance\stage4-plugins ctest --preset local-release -j 1 --output-on-failure` **7/7 全部通过（205.57 s）**：`WorkbenchKit` `1.56 s`、`CtMigration` `83.11 s`、`CtAcquisition` `10.61 s`、`CtImageProcessing` `10.91 s`、`CtImagePipeline` `23.70 s`、`CtVisual` `73.84 s`、`CtPluginHost` `1.82 s`。
  - 整包快照：`CTStudio.exe --ui-snapshot out/acceptance/stage4-plugins/app-snapshot --no-restore` 退出码 `0`。
  - 独立 SDK 消费验证：`cmake --install ... --component Workbench`、`templates/workbench-app` 独立编译与 `WorkbenchNotes.exe --smoke` 退出码 `0`。
- **视觉截图审查（`out/acceptance/stage4-plugins/`）**：
  - 首轮审查发现 `settings-plugins-admin-dark.png` 第二行 `说明` 存在微弱省略号截断，且左导航图标与「通知」接近；随后将左栏图标改为高辨识 `plug_connected` 并精简两行 `说明` 文案（`已挂载至滤波注册表` / `已受控挂载至设备管理器`）。
  - 二轮重跑 7/7 CTest 后复检 `settings-plugins-admin-dark.png` 与 `settings-plugins-operator-dark.png` 确认：**PASS**——`plug_connected` 图标清晰独立、5 列表格无任何文字截断/重叠、Admin 按钮高亮可点击、Operator 呈只读提示且操作按钮灰显禁用。
- **边界说明**：外部探测器插件以模拟体模帧及软件门锁触发验证；按用户指令 Stage 2–5 将于 Stage 5 完成后统一压平为单一提交与 PR #3。

## 2026-12-07 Stage 5 国际化（`tr`/Linguist）与 Design System v2.0 八态动作精修验收

- **基线与分支**：在 `feat/stage2-5-full-upgrade` 上完成 Stage 5（P2-C 与 P2-D）全部改造；`WorkbenchKit` 保持 100% 通用（无 CT 业务、OpenGL 或动态插件耦合），`CT_HAVE_ITK=0`。
- **自动化验证**：
  - Release 全量与增量构建：`cmake --build --preset local-release --parallel 4` 通过（`/W4 /permissive-` 零新增告警，`lrelease` 生成 `workbenchkit_{zh_CN,en_US}.qm` 与 `ctstudio_{zh_CN,en_US}.qm` 540/540 完成）。
  - 串行 CTest 门禁：`ctest --preset local-release -j 1 --output-on-failure` **7/7 全部通过（234.22 s）**：`WorkbenchKit` `1.83 s`、`CtMigration` `84.36 s`、`CtAcquisition` `18.07 s`、`CtImageProcessing` `11.01 s`、`CtImagePipeline` `27.83 s`、`CtVisual` `89.09 s`（含新增 Tokens v2 / 4 主题×8 态零抖动画廊 / 双语 Ribbon / 减少动效断言）、`CtPluginHost` `1.99 s`。
  - 真实应用多环境快照：`CTStudio.exe --ui-snapshot` 覆盖默认 `zh_CN`、`--lang en_US` 与 `QT_SCALE_FACTOR=1.5`（150% DPI），三次均输出完整 20 张 PNG 且退出码 `0`。
  - 下游集成冒烟与仓库审计：独立 `examples/plugins` 编译通过；`cmake --install ... --component Workbench`、`templates/workbench-app` 独立编译与 `WorkbenchNotes.exe --smoke` 退出码 `0`；`tools/check-repository.py`（566 文件、261 SVG、15 个已迁移 UI 文件裸中文校验与 4 套 `.ts` XML 检验）退出码 `0`。
- **多轮视觉截图审查**：
  - 首轮审计发现四类体验瑕疵：`&` 助记符在标签/按钮渲染为 `_`（`Enhancement & Calibration`、`Restoration & Fusion`、`Spin & Combo`、`Check & Radio`、`Verify & Resume`）、英文 Ribbon 大按钮（`File Explorer`、`X-Ray Source`、`Motion Control`、`Scan Recipe`）出现省略号截断、`FileExplorer` / `ScanRecipe` / `TaskQueue` 与状态栏文档计数未完整英文译制，以及 `150% DPI` 下右侧「采集配方」表单滚动条不够醒目。
  - 修复方案：统一将易触发助记符下划线的标题/按钮文案规范为斜杠分隔（`Enhancement / Calibration`、`Restoration / Fusion`、`Spin / Combo`、`Check / Radio`、`Verify / Resume`），设置 `SARibbonBar::setButtonMaximumAspectRatio(2.2)`，补全状态栏与面板 `QCoreApplication::translate("CtStudio", ...)` 翻译，并强化 `@SUBTLE_BG` 滚动条轨道对比度与 `ScanRecipePanel` 紧凑边距。
  - 终轮视觉与双语复检确认：**PASS**——4 套主题 8 态画廊对比度/状态区分清晰且无几何抖动，`en_US` 全页 Ribbon、停靠面板与状态栏无任何中文残留与按钮截断，且 `150% DPI` 下「采集配方」滚动条清晰可见、排版整齐。
- **边界说明**：按用户指令 Stage 2–5 合并为单一提交并发起单一 PR #3 合入 `main`。
