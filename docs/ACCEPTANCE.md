# CTStudio 多图像停靠工作区 — 验收记录

> 历史记录：旧模块路径与当时测试数量不代表当前结构。当前依据见[文档入口](README.md)与[项目现状](PROJECT_STATUS.md)。

> 本文保存早期 UI 验收过程和当时的测试数量。WorkbenchKit 拆分后的
> 最新构建与测试结果见 [WORKBENCHKIT_ACCEPTANCE.md](WORKBENCHKIT_ACCEPTANCE.md)。

记录日期：2026-11-22  
工程：`G:\Codex\CTStudio`（独立工程，不依赖其他目录的源码或构建产物）

## 1. 环境

| 项目 | 值 |
|---|---|
| OS | Windows 11 Pro 10.0.26300 x64 |
| 编译器 | MSVC 19.44.35229.0（VS 18，工具集 14.44） |
| Qt | 6.11.0 `msvc2022_64` |
| CMake / Ninja | CMake 4.0.1 / Ninja 1.13.2 |
| 第三方 | Qt ADS 5.1.1、SARibbon 2.9.7、QWindowKit 1.5.1（提交 `99f08b1`）、spdlog 1.17.0、GoogleTest（固定提交） |

## 2. 架构

- 外层 ADS manager：文档井 central host + 右侧/底部工具 dock。
- 中央文档井 `ImageDocumentHost`：内嵌只包含图像窗口的内层 ADS manager；空时无 tab、
  无标题栏，只显示一个小号“＋”。
- 图像窗口只能与图像窗口停靠/分屏/合并/浮动；工具窗口只能停靠在文档井四周。
- 外层 manager 使用 ADS 的 central widget stretch 保护；图像布局变化不触达外层
  splitter，工具面板尺寸只由用户手动拖动外层分隔条改变。

## 3. 构建与测试结果

```text
Debug   configure/build: 成功（QWK 1.5.1 静态构建）
Debug   CTest:           1/1 通过（ImageWorkspace，28 个 GTest 用例，约 52 s）
Release configure/build: 成功（主 out/build/windows-msvc-release）
Release CTest:           1/1 通过（ImageWorkspaceTest，28 个用例，约 21 s）
Release 应用:            29 张 PNG，failures=0（out/ui-snapshot-release-nested）
安装验证:                cmake --install 成功；out/install-nested-abs/bin/CTStudio.exe
                         独立运行，29 张 PNG，failures=0
                         （out/ui-snapshot-install-nested）
```

`ImageWorkspaceTest` 覆盖：

1. 打开四个独立窗口、唯一 ID、独立画布实例、标题。
2. 活动窗口切换、关闭当前、关闭其他、关闭全部。
3. 左右/上下分屏、浮动、重新停靠；操作前后保持同一图像窗口与图像内容。
4. 保存/恢复布局：唯一 ID、活动窗口、缩放/平移/窗宽窗位/伽马/反相状态。
5. 两个浮动窗口同时存在并保存/恢复为浮动窗口。
6. 图像资源缺失恢复为“图像不可用”窗口，不导致布局恢复失败。
7. 20 轮“打开→激活→分屏→浮动→重新停靠→关闭”循环，无崩溃、无残留窗口。
8. 关闭全部重复调用幂等。
9. 空文档井：无图像时内层 manager 无 area、host 标题栏隐藏、空井“＋”可见、
   `CDockManager::centralWidget()` 为文档 host。
10. 图像-图像合并/分屏：两张图在同一 area 起步，水平分屏拆成两个 area，
    `mergeCurrentToCentralTabs()` 合并回同一标签组；所有图像 dock 的容器都是内层
    manager。
11. 工具区/图像区 manager 隔离：工具 dock 容器是外层，图像 dock 容器是内层；
    内层 `dockAreaAt(工具中心)` 为 `nullptr`。
12. 关闭水平分屏中的一个图像：右侧工具宽度、底部工具高度、文档 host 宽/高严格不变。
13. 关闭垂直分屏中的一个图像：底部高度、右侧宽度、文档 host 高度严格不变。
14. 窗口 resize：右侧宽度/底部高度不变，只有文档 host 宽度变化。
15. 保存 v2 布局：图像布局、pin、活动窗口、`imageDockState`、`toolDockState` 均保存；
    关闭全部后恢复，图像分屏、pin 与工具宽/高全部恢复。
16. v1 兼容：旧版 JSON 只恢复图像内容，message 含“旧版”，不崩溃。
17. 恢复默认布局：关闭全部图像、内层无 area、host 标题栏隐藏、空井“＋”可见、
    工具宽度回到默认。
18. 工具区释放取消真实标签拖拽，图像保持原 dock/原分屏。
19. Pin Tab 移到最左、关闭全部/其他跳过 pinned。
20. 多个 pinned 标签顺序稳定且不跨 area；单标签 area 不崩溃。
21. Pin 状态随布局保存/恢复。
22. 保存图像：原始像素/当前显示两种内容写入 PNG 并可读回；拒绝覆盖源文件。
23. 图像滚动条：1:1 时 range>0，滚动条改变 pan，适应窗口后归零。
24. 复制图像完整路径。
25. 灰度 8/16 位图像加载与视图状态范围；spdlog 回调 sink 接收格式化日志。

补充覆盖（同一套件内）：

- 浮动图像窗口叠在工具面板上时，把另一图像拖到该浮动窗口仍能成功停靠（图像 manager
  的命中优先于几何上重叠的工具区）。
- 从图像区域标题栏发起真实拖动并释放到工具区：取消并保持原 area（tab 拖动之外的
  第二条真实拖拽路径）。
- v2 布局恢复后宿主不变量：`dockWidgetsCount()==1`、`isCentralWidgetArea()==true`、
  `allowedAreas()` 不含 Center、标题栏仍隐藏；水平/垂直关闭前后
  `outer->splitterSizes(hostArea)` 精确相等。
- 恢复 sanitize：构造一个把工具 tab 进文档井的外层状态，恢复后
  `sanitizeDocumentHostArea()` 把工具移出，宿主恢复单 dock/central-widget-area
  不变量。

## 4. UI 验收快照（Debug，2026-11-22）

命令：

```powershell
.\out\build\windows-msvc-debug\CTStudio.exe --ui-snapshot .\out\ui-snapshot-nested
```

退出码 0，`report.txt` 中 `failures=0`，生成 29 个 PNG。关键证据：

| 验收项 | 证据 |
|---|---|
| 空文档井、无“工作区”标签 | `01-default.png`、`08b-empty-workspace.png`；report `empty-workspace: noImages=1 noInnerAreas=1 hostVisible=1 titleBarHidden=1 emptyPlus=1`（1 表示检查通过），`layout-01 images: <empty>` |
| 关闭全部图像后中央仍为空且工具尺寸不变 | report `empty-workspace-close-all: noInnerAreas=1 titleBarHidden=1 emptyPlus=1 right=340->340`；`08b-empty-workspace.png` |
| VS2026 Dark 主题令牌 | report `theme: window=#1c1c1c accent=#9184ee ribbon=1`；`15-vs2026-style.png` |
| 打开 A/B/C/D 四个独立窗口并标签切换 | `02-four-tabs.png`；layout-02 的 images 树为 `V(1) -> AREA[图像 A|图像 B|图像 C|图像 D]` |
| B 水平分屏 | `03-split-h.png`；images 树出现 `H(2)`，两个图像 area |
| C 垂直分屏/嵌套 | `04-split-v.png`；images 树出现嵌套 `V(2)`/`H(2)` |
| D 四窗并行 | `05-four-panes.png`；images 树为多层 H/V |
| D 拖出为浮动窗口 | `06-float-window.png`；report `floating=1 top=ads::CFloatingDockContainer` |
| D 重新停靠 | `07-redock.png` |
| 关闭 B 不影响其他窗口 | `08-closed-b.png`；report `after-close-B images=3` |
| 保存/恢复布局（v2） | `layout.json` 含 `version=2`、`images=4`、`imageDockState`、`toolDockState`；report `restore-layout ...`、`09-restored.png` |
| 恢复工具尺寸 | report `restored-tool-extents: right=340 bottom=231 (saved 340/231)` |
| 文档井/工具区结构隔离 | report `dock-isolation: imageContainer=inner toolContainer=outer toolAreaInInner=0` |
| 图像 area Compass | report `image-compass: visible=1`；`13-image-compass.png` |
| 两窗水平关闭尺寸不变 | report `two-pane-close: right 340->340 host 1252->1252`；`13-two-pane-close.png` |
| 两窗垂直关闭尺寸不变 | report `two-pane-close-v: bottom 231->231 host 591->591`；`13-two-pane-close-v.png` |
| Pin 标签 | report `pin: ... leftmost=1`；`16-pinned-tab.png`；`restored-pin: 1` |
| 标签右键菜单 | report `tab-menu: 保存图像… | 关闭 | 关闭所有图像窗口 | 关闭其他图像窗口 | 复制完整路径 | 打开所在文件夹`；`17-tab-menu.png` |
| 图像滚动条 | report `scrollbars: vertical=768 horizontal=668`；`18-scrollbars.png` |
| 保存图像对话框 | `19-image-save-dialog.png`；内容可选原始像素/当前显示效果 |
| Windows 11 Snap Layouts 命中区 | report `snap-layout-hit=9 (expected 9)`（`HTMAXBUTTON`）；`window-style: maximizebox=1 thickframe=1` |
| Windows 11 Snap Layouts 悬停浮层 | 桌面实际悬停最大化按钮出现 8 种布局浮层（`out/snap-max-hover.png`） |
| 中央“＋”新建入口 | 空井左上角“＋”见 `01-default.png`/`08b-empty-workspace.png`；图像标签栏“＋”见 `02-four-tabs.png`；report `titlebar-plus-actions=1` |
| 通用设置对话框 | `14-settings.png`；启动/确认/默认目录/日志级别/关于 |
| 右侧面板自动隐藏 | `10-panel-autohide.png`；report `isAutoHide=1` |
| 右侧面板浮动 | `11-panel-float-window.png`/`11-panel-float-main.png`；report `isFloating=1` |
| 六个 Ribbon 功能区 | `12-ribbon-1-文件.png` … `12-ribbon-6-系统设置.png` |

说明：真实鼠标拖拽手势由 Qt ADS 内置 drag/drop 实现（标签拖动、边缘停靠指示、中央
合并、拖出浮动、自动隐藏侧栏）。快照通过 ADS 公开 API 和 `ImageWorkspaceManager` 的
等价分屏/浮动操作驱动同一套布局，并截取结果；真实鼠标拖拽和 Windows 11 Snap Layouts
悬停浮层需在桌面环境中人工确认。自动化验证 `WM_NCHITTEST` 返回 `HTMAXBUTTON`（9），
这是系统显示贴靠浮层的原生契约。

## 5. 已知边界

- 本工程是独立演示工程：无真实射线源、探测器、运动控制器、采集流程或作业服务后端；
  右侧/底部设备面板明确标注“演示 · 未接入”，不提供出束、点动、采集控制。
- 图像显示为 QWidget/QPainter 灰度查看器（Mono8/Mono16、窗宽窗位、缩放/平移、反相、
  滚动条），不含 ROI/测量/图像处理算法；TIFF 读取依赖 Qt imageformats 插件。
- 单个图像 pane 拖回自身会取消（ADS 对单标签源 area 置空 `ContentSourceArea`）；
  两个不同图像 area 之间的停靠/分屏正常。需要单图像自身分屏时需自定义 drop 或 ADS
  补丁。
- Compass 释放命中 ADS 的 5 个图标 geometry；落在 pane 中间空白处会变成浮动窗口。
- 浮动图像窗口拖动是原生窗口移动，释放到工具区不会吸回，也不会停进工具区。
- 工具面板自身的显示/隐藏/浮动由 ADS 处理；图像操作与窗口 resize 不会改变工具尺寸。
- QWindowKit 1.5.1 以静态库链接，不需要 QWK DLL；本机桌面已人工确认 Snap Layouts
  悬停浮层出现，其他 DPI/多屏环境仍建议复核。
- 文件对话框使用 Qt 非原生深色对话框，以保持 VS2026 主题一致。
- 安装目录当前为 Release 构建；对外分发需复核 CRT 与第三方许可证（Qt ADS LGPL-2.1、
  SARibbon MIT、QWindowKit Apache-2.0、spdlog MIT、Qt 许可选项）。

## 6. Fluent 图标与界面统一改造复验

- `resources/icons/fluent/` 收录 `@fluentui/svg-icons` 1.1.347 的全部 21,847 个 SVG；
  `UPSTREAM.json` 记录来源、版本、上游 tarball 的 SHA-512 完整性值及数量，同目录保留
  MIT `LICENSE`。`IconManager` 统一处理状态着色、DPR、缓存和主题切换；彩色图标保留原色。
- 设置中的主题模式为跟随系统、浅色、深色；旧配置缺少主题项时默认跟随系统。
  深浅主题均保留紫色强调色，并同步更新 Qt、SARibbon、内外两层 ADS、图标及原生边框。
  正文为 11pt、辅助文字至少 10pt、面板标题 12pt。
- 文档井“专注当前图像”可由工具栏和双击标签进入，退出后恢复原分屏与活动窗口；
  新建、关闭和拖动前退出专注，布局 JSON 继续使用版本 2，保存的是原分屏状态。
  设备、告警和任务分组支持折叠并持久化；日志面板保持连续展示。
- Debug/Release `ImageWorkspaceTest` 各 30/30 通过（Release 使用独立
  `out/build/windows-msvc-release-fluent`），涵盖图标状态与缓存、主题切换、
  专注模式恢复和既有停靠工作区行为。面板折叠及图像标签焦点下划线均使用
  140ms 过渡；分隔条和窗格几何变化保持即时。
- Debug 100% 与 150% 缩放各生成 33 张 `--ui-snapshot` PNG，两个报告均为
  `failures=0`；人工检查浅色截图时发现右侧三个工具标签被截断，现将默认面板宽度
  调整到 420px 后复验，两个缩放比例下“射线源／探测器／运动控制”均完整显示。
  浅色、深色、四图分屏、专注模式、面板折叠和停靠罗盘均在快照中。
- 独立 `out/build/windows-msvc-release-fluent` 中 Release 主程序构建成功；运行
  `--ui-snapshot` 生成 33 张 PNG，`failures=0`。
- `cmake --install` 到 `out/install-fluent-release` 成功，安装目录中核得 21,847 个
  SVG、`LICENSE`、`UPSTREAM.json`。从该目录的 `bin/CTStudio.exe` 启动并运行
  `--ui-snapshot`，33 张 PNG、`failures=0`，确认运行时从本地资源读取图标。

## 7. 设置体系与响应式界面复验

- Ribbon 改为“文件／图像／工作区／设备／设置”五页紧凑两行布局；示例图像汇入菜单，
  主操作保留可见入口和原快捷键。主窗口最低尺寸改为 1000×620，图像标签不省略标题，
  设备参数在高度不足时可滚动。日志工具栏显示短文件名，完整路径保留在提示中。
- 设置窗口新增外观与无障碍、工作区、文件与图像、通知、诊断与关于五页；主题、字号、
  密度及高对比度即时预览，取消恢复。旧 INI 键保留，新键按默认值读取。
- 新增导出目录／格式／内容、像素探针、Windows 系统通知和声音开关、日志保留期限、
  诊断导出。诊断报告不包含图像像素，日志中的当前用户目录替换为占位文本。
- Debug 和独立 Release 各 34/34 个 GTest 用例通过；新增测试覆盖设置默认值、预览
  取消、无效目录、导出默认值、通知关闭及日志过期清理。
- Debug 在 100% 和 150% 缩放下各生成 39 张快照，均为 `failures=0`；新增五个
  设置页、五个 Ribbon 页、高对比度和 1080×680 窄窗口截图。人工查看文件页、
  图像标签和设置表单，中文操作名称完整显示；狭窄图像窗格通过工具栏溢出入口访问
  次要操作。
- Release 安装目录 `out/install-fluent-release` 中核得 21,847 个 SVG 和 MIT 许可，
  可执行文件与最新 Release 构建校验值相同。从安装目录运行 100% 和 150% 快照，
  两组各 39 张 PNG、`failures=0`。

## 8. 清空 out 后的干净构建（2026-11-22）

- 使用 `windows-msvc-debug` 和 `windows-msvc-release` 预设从空目录重新配置、编译。
  `out` 仅含 `build`，其下仅有这两组构建，没有生成界面截图。
- 两组均包含 `CTStudio.exe` 和 21,847 个 Fluent SVG；Debug 与 Release 工作区
  测试各 34/34 通过。
- GitHub 归档入口在当前网络环境连接失败，Qt ADS 与 spdlog 的下载地址改为同一
  官方仓库的 `codeload.github.com` 地址，原 SHA-256 校验保持不变。

## 9. Word 风格顶部区域

- 标题栏、功能页签、分组命令改为三层；顶部左侧提供新建、打开、保存布局快捷按钮，
  显示当前图像名称，中央提供命令搜索；五页 Ribbon 及原快捷键保留。
- 命令搜索可按名称、页面、提示和快捷键查找已有 QAction，禁用操作不执行；
  `Ctrl+K` 聚焦搜索，窄窗口显示搜索按钮。标题栏交互控件已登记为无边框
  窗口的可点击区域，其余空白保留窗口拖动功能。
- 文件与工作区的次要操作归入命名菜单，设备页采用大小按钮组合，分组标题可见。
- Debug 和 Release 构建成功；两套工作区测试各 35/35 通过。Debug 的 150%
  和 Release 的 100% UI 快照各 39 张、`failures=0`，人工检查深色、浅色、
  高对比度和窄窗口的顶部布局。

## 10. 工作区密度与焦点视觉优化

- ADS 标签及标题按钮缩小；均衡密度下标签最小高度为 22px、标题按钮为 26px，
  图像工具栏固定为 34px，图像按钮保持 28px 命中区。紧凑／舒适密度和字号缩放
  同步调整尺寸。五个 Ribbon 页签的文字在 40px 页签栏中垂直居中。
- 新增 `DockFocusFrame`，在内层图像窗格与外层工具面板间只保留一个透明鼠标事件的
  紫色 1px 完整边框；切换标签、点击、浮动和布局恢复时同步焦点。边框作为绘制层，
  不占用 ADS 布局尺寸。
- 深浅主题对顶部、图像画布、工具面板、日志和边界使用不同明度，保留紫色作为焦点
  与主要交互色；高对比度快照也已人工查看。
- Debug 和 Release 构建成功，两套工作区测试各 38/38 通过。新增测试覆盖内外 ADS
  焦点互斥、浮动、布局恢复和关闭窗格后的边框，以及工具栏密度和字号。Debug 的 100% 与 150%
  UI 快照各 39 张，两个报告均为 `failures=0`；人工检查菜单页签、图像工具栏、
  深浅主题、高对比度和窄窗口。

## 11. 连体焦点轮廓与全局细节规范

- 菜单页签由 40px 缩至约 27px，并随字体比例增大；三枚系统窗口按钮通过
  SARibbon 等宽接口统一为 46×48px（默认字号），保留最大化按钮的 Windows
  Snap Layouts 命中。100% 和 150% 快照报告均显示 `equal=1`、命中值为 9。
- 焦点轮廓沿选中标签外侧及窗格外围绘制，标签与内容交界处留空；移除 ADS
  内部重复的紫色底边。像素级测试核对了接缝留空、外围有线。
- 图像窗口保留滚动条与信息栏两行。信息栏左侧为缩放、宽×高、类型，右侧为
  像素坐标、原值、显示值；窄分屏自动收为尺寸和坐标，完整数据在提示中。
  图像工具栏 28px 按钮在 34px 工具栏内垂直居中。
- `docs/UI_STYLE_GUIDE.md` 记录语义表面色、尺寸、间距、圆角和状态规则，
  `theme::visualPalette()` 与 `theme::metrics()` 为后续界面提供统一入口。
- Debug 与 Release 工作区测试各 40/40 通过。Debug 在 100% 与 150% 下
  各生成 39 张快照，报告均为 `failures=0`；检查深浅主题、高对比度及窄窗口。
  关闭占用旧可执行文件的进程后，Release 主程序完成链接；其 100% 快照亦为
  39 张、`failures=0`，三枚窗口按钮等大且 Snap Layouts 命中正常。

## 12. 标题栏缩小与圆角统一

- 改动前初始化本地 Git 仓库，提交 `94ac3a48` 作为当前工程基线；`out/`
  继续由 `.gitignore` 排除。改造作为后续独立提交，未配置远程仓库。
- 标题栏由 48px 调至 36px；最小化、最大化、关闭按钮由 46×48px
  同步调至 35×36px，等宽等高。快捷栏、当前图像名称和命令搜索在新高度内居中。
- 控件／页签圆角统一为 6px，菜单／分组／停靠窗格为 8px；紫色连体焦点
  轮廓的标签与窗格外侧改为圆角，连接处依旧留空，绘制层不参与拖放命中。
  原生窗口使用 Windows DWM 圆角偏好，不使用窗口遮罩。
- Debug 和 Release 工作区测试各 40/40 通过；Release 经 CTest 完成，Debug
  的 CTest 达到 120 秒上限后改为直接运行同一测试程序，40 项全部通过。
  Debug 在 100%／150% 缩放下各生成 39 张快照、`failures=0`；报告确认
  标题栏和按钮栏均为 36px、三个按钮均为 35×36px、Snap Layouts 命中为 9。
  人工检查了深浅色、四图分屏、窄窗口中的标题栏、圆角和布局。
