# CTStudio — 多图像停靠工作区

一个独立的 Qt 6 / C++20 桌面工程，用 **SARibbon** 提供顶部功能区、**Qt Advanced
Docking System (Qt ADS)** 提供中央多图像停靠工作区，并用 **spdlog** 作为日志系统。
通用外壳已拆为可安装的 [WorkbenchKit](docs/WORKBENCHKIT.md)；
独立应用模板位于 [`templates/workbench-app/`](templates/workbench-app/)。

中央区域是一个 VS 风格的**文档井**：外层 ADS manager 只承载右侧/底部工具面板和
中央文档井；文档井内再嵌入一个**只包含图像窗口的内层 ADS manager**。图像窗口因此
只能与图像窗口互相停靠、分屏、合并标签或浮动，物理上不可能停进右侧/底部的工具
面板。关闭全部图像后中央完全空白——没有强制的“工作区”标签；空文档井左上角有一个
小号“＋”按钮，图像标签栏右侧也有“＋”。每个图像文件对应一个独立的 `ImageWindow`
（独立 `ImageCanvas`、独立视图状态、独立 dock widget），窗口移动、浮动、重新停靠
不会重新加载图像；只有保存/恢复布局时才按记录的来源重新打开图像并恢复视图状态。

图像标签带固定（Pin Tab）按钮和右键菜单（保存图像/关闭/关闭所有/关闭其他/复制完整
路径/打开所在文件夹），图像窗口带 VS2022 风格的横向/纵向滚动条。Windows 11 下由
QWindowKit 提供 Snap Layouts 贴靠布局。深浅主题共用紫色强调色，默认跟随系统外观。
完整 Fluent UI System Icons SVG 目录位于 `resources/icons/fluent/`，由 `IconManager`
集中加载并按主题、悬停、选中和禁用状态着色；目录随构建产物和安装包离线部署。

## 构建

前置条件：

- Windows 10/11 x64
- Visual Studio 2022/2026 的 MSVC 工具链（本机为 VS 18 + MSVC 14.44）
- CMake ≥ 3.25、Ninja、Git（SARibbon/QWindowKit 通过 FetchContent 的 Git 克隆获取）
- Qt 6（本机为 `C:/Qt/6.11.0/msvc2022_64`）

依赖由 CMake FetchContent 固定版本获取：

| 依赖 | 版本 | 许可 |
|---|---|---|
| Qt Advanced Docking System | 5.1.1 | LGPL-2.1（共享库） |
| SARibbon | 2.9.7（提交 `959e2049`） | MIT（静态库） |
| QWindowKit | 1.5.1（提交 `99f08b1`，静态库） | Apache-2.0 |
| spdlog | 1.17.0 | MIT（静态库） |
| Fluent UI System Icons SVG | 1.1.347（随工程部署） | MIT |
| GoogleTest（仅测试） | v1.16.0 固定提交 | BSD-3-Clause |

```powershell
$env:PATH = [Environment]::GetEnvironmentVariable('Path','Machine') + ';' + [Environment]::GetEnvironmentVariable('Path','User')

cmd /c '"C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" -vcvars_ver=14.44 >nul && cmake --preset windows-msvc-debug'
cmd /c '"C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" -vcvars_ver=14.44 >nul && cmake --build --preset windows-msvc-debug --parallel 6'
cmd /c '"C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" -vcvars_ver=14.44 >nul && ctest --preset windows-msvc-debug'
```

构建后 `windeployqt` 会把 Qt 运行库和插件复制到构建目录，`CTStudio.exe` 可直接从
资源管理器或干净终端启动。若本机找不到 `windeployqt`（或使用其它 Qt 安装），运行前
先把 Qt `bin` 加入 PATH：

```powershell
$env:PATH = 'C:\Qt\6.11.0\msvc2022_64\bin;' + $env:PATH
```

如果 Qt 不在默认路径，修改 `CMakePresets.json` 中的 `CMAKE_PREFIX_PATH`，或配置时传入
`-DCMAKE_PREFIX_PATH=<Qt>/lib/cmake/Qt6`。

## 运行

```powershell
.\out\build\windows-msvc-debug\CTStudio.exe
```

首次启动（没有已保存布局）、`--no-restore` 和“恢复默认布局”都显示**空文档井**
（不会自动创建“图像 1”）。
使用 Ribbon「新建图像窗口」、空井左上角“＋”或「文件 → 打开图像」创建图像。也可以：

```powershell
# 打开一个或多个图像（每个文件一个独立窗口）
.\out\build\windows-msvc-debug\CTStudio.exe D:\images\a.png D:\images\b.tif

# 不恢复上次自动保存的布局
.\out\build\windows-msvc-debug\CTStudio.exe --no-restore

# 自动执行验收流程并输出 PNG 快照 + report.txt
.\out\build\windows-msvc-debug\CTStudio.exe --ui-snapshot .\out\ui-snapshot
```

`--ui-snapshot` 依次执行：默认空文档井与 VS2026 主题检查 → 打开 A/B/C/D 四幅示例图
（Pin Tab 与右键菜单）→ 左右分屏 → 上下分屏 → 四窗并行 → 浮动 D → 重新停靠 → 保存
布局（v2）→ 关闭 B → 关闭全部并恢复布局（含 pin 与工具尺寸持久化）→ 滚动条证据 →
五个紧凑 Ribbon 功能区截图 → 文档井/工具区结构隔离与 Compass 证据 → 两窗水平/垂直关闭
尺寸稳定性 → 通用设置/保存图像对话框 → 右侧面板自动隐藏/浮动。生成的 `report.txt`
记录窗口数、活动窗口、布局文件、外层/内层 ADS 布局树、主题令牌、Snap Layouts 命中
测试、pin/菜单、结构隔离、滚动条、工具尺寸对比与恢复后的工具尺寸，同时输出
`01-default.png`、`05-four-panes.png`、`06-float-window.png`、`08b-empty-workspace.png`、
`09-restored.png`、`13-image-compass.png`、`13-two-pane-close.png`、
`13-two-pane-close-v.png`、`14-settings.png`、`15-vs2026-style.png`、`16-pinned-tab.png`、
`17-tab-menu.png`、`18-scrollbars.png`、`19-image-save-dialog.png`、
`10-panel-autohide.png`、`11-panel-float-window.png`、浅色/深色主题、专注图像和面板折叠
快照等共 39 张截图，包括设置各分组、高对比度和窄窗口。

## 界面结构

- 顶部紧凑两行 SARibbon：文件、图像、工作区、设备、设置。
- 中央：外层 ADS 的 **central widget** 是一个不可关闭的“文档井” host dock，内部嵌入
  只包含图像窗口的内层 ADS manager。空文档井没有标签/标题栏，只显示一个小的“＋”
  按钮；有图像时每个 `CDockWidget` 是一个独立 `ImageWindow`，图像标签可互相合并、
  左右/上下分屏、拖出浮动、拖回停靠。内层 manager 的 drop 目标只有图像 area 和图像
  浮动窗口，因此 Docking Compass 不可能出现在右侧/底部工具区，也不会闪烁。
- 右侧：射线源、探测器、运动控制三个可拖动/浮动/自动隐藏的 ADS 面板（同一右侧
  停靠区的标签页，可拖出单独浮动或拆分）。
- 底部：采集日志（spdlog 实时管道）、设备告警、任务队列，三个标签式 ADS 面板。
- 工具面板只能停靠在文档井四周，不能被 tab 进文档井；图像窗口只能停靠在文档井内
  或作为独立浮动窗口。
- Windows 11：QWindowKit 1.5.1 提供 frameless、暗色系统边框与 Snap Layouts；
  最大化按钮命中返回 `HTMAXBUTTON`。

设备面板与任务队列没有设备后端，因此显示明确的“演示 / 未接入”占位，不伪造
设备状态，也不提供出束、点动、采集或作业控制。

## 窗口管理

`ImageWorkspaceManager` 是唯一的窗口操作入口，构造时接收**内层图像 manager**：

- 创建、注册、查询、激活、关闭图像窗口；唯一 ID 使用 UUID，dock objectName 稳定。
- 关闭当前 / 关闭其他 / 关闭全部。
- 左右分屏、上下分屏、浮动当前、重新停靠、合并到其他图像标签组。
- Pin Tab：固定标签移到标签组最左侧；不被“关闭其他/关闭全部”关闭；显式关闭仍可；
  pin 状态随布局保存/恢复。
- 图像拖动只会在文档井内出现 Docking Compass；释放到右侧/底部工具区（含浮动工具
  窗口）会取消拖拽并保持原 dock/原分屏。单标签图像 pane 拖回自身会取消，避免 ADS
  把单标签 pane 变成浮动窗口；拖到另一个图像 pane 的边缘/中心则正常分屏/合并。
- **工具面板尺寸不变**：外层 manager 把文档井注册为 ADS central widget，ADS 只把
  central 子树的 stretch factor 设为 1；关闭/分屏/浮动/重新停靠图像只改变内层布局，
  外层 splitter 完全不动。窗口 resize 也只由文档井吸收。只有用户手动拖动外层分隔条
  才会改变右侧/底部工具尺寸；保存/恢复布局会恢复这些尺寸。
- 保存/恢复布局（含 pin 状态与工具停靠布局）；恢复默认布局。
- 通过回调通知活动图像变化和窗口数量变化。

所有 Ribbon 命令只调用该管理器，不重复实现窗口逻辑。

## 图像标签与保存

- Pin 按钮位于每个图像标签、关闭按钮之前；固定后标签保持最左并显示 accent 色
  Pin 图标。`关闭其他`/`关闭全部` 跳过已固定标签；显式“关闭”仍可关闭。
- 右键图像标签菜单：`保存图像…`、`关闭`、`关闭所有图像窗口`、`关闭其他图像窗口`、
  `复制完整路径`、`打开所在文件夹`。
- `保存图像…` 使用自定义另存为对话框，可选择保存 `原始像素`（Mono8/Mono16 源数据）
  或 `当前显示效果`（窗宽窗位/伽马/反相后的 8 位缓存）。始终另存为新文件，禁止覆盖
  源文件；支持 PNG/TIFF/BMP/JPEG。
- 图像窗口右侧/底部为 VS2022 风格细滚动条：缩放/平移/窗宽窗位/适应窗口/1:1 双向同步，
  图像小于视口时归零，无图像时隐藏。
- 图像工具栏提供打开、平移、放大、缩小、适应窗口、1:1、重置窗宽窗位、反相、
  专注图像和关闭操作。双击图像标签或点击专注按钮可临时扩大当前窗格；再次操作恢复
  原分屏，图像实例和视图状态保持不变。

## 设置

`设置 → 应用设置`（快捷键 `Ctrl+,`）按用途分组：

- 启动时恢复上次工作区布局、退出时自动保存布局、启动时最大化（下次启动生效）。
- 关闭多个图像窗口时确认、退出应用时确认。
- 外观与无障碍：跟随系统／浅色／深色、100–150% 字号、界面密度、高对比度；即时预览，取消恢复。
- 文件与图像：打开和导出目录、PNG／TIFF／BMP／JPEG 默认格式、原始像素／当前显示效果、适应窗口或 1:1、像素探针。
- 通知：真实错误与警告的 Windows 系统通知、提示音及测试；关键错误仍在应用内显示。
- 诊断与关于：界面日志级别、7／30／90 天日志保留、诊断导出、版本和许可信息。
- 设备、告警和任务面板的分组折叠状态也保存到设置文件；未接入设备后端的控制参数不提供虚假配置。

设置保存到 `QStandardPaths::AppConfigLocation/settings.ini`，与工作区布局 JSON 和日志
文件分开。

## 布局持久化

保存的 JSON（`version: 2`）记录：

- 图像窗口唯一 ID、标题、pin 状态；
- 图像来源（文件路径；示例图还会记录示例索引，文件缺失时可重新生成）；
- 每窗口视图状态（缩放、平移、窗宽/窗位、伽马、反相）；
- 当前活动窗口；
- `imageDockState`：内层图像 manager 的 `saveState()`（标签组、分屏方向与比例、图像
  浮动窗口位置/尺寸）；
- `toolDockState`：外层工具 manager 的 `saveState()`（右侧/底部工具 area、文档井
  central host、工具浮动窗口与面板自动隐藏状态、工具面板尺寸）。

恢复时先校验 JSON，再关闭当前图像、恢复外层工具布局、按 ID 重建图像窗口、恢复图像
来源与视图状态、恢复内层图像布局，最后恢复活动窗口。文件不存在或读取失败会生成带
“（图像不可用）”的窗口并记录警告，不会让整个布局恢复失败。浮动窗口恢复后会检查其
中心是否落在可用屏幕上，超出显示器范围时移动回主屏。

**v1 兼容**：旧版 `workspace.json` 的单个 `dockState` 同时包含图像和工具 dock，无法
拆给两个 manager。v1 文件只恢复图像内容（工具布局回到默认），并在恢复消息/日志中
提示“旧版布局：仅恢复图像内容，工具停靠布局未恢复”。

启动时自动保存到 `QStandardPaths::AppLocalDataLocation/workspace.json`，退出时
自动覆盖；显式“保存布局…”可另存为任意文件。

## 验收与测试

- `ImageWorkspaceTest`：46 个 GTest 用例（含设置持久化、外观预览、日志保留、导出默认值与通知开关），
  覆盖多窗口创建/关闭、活动窗口、分屏、浮动、布局保存恢复、缺失图像、反复操作、
  浮动窗口持久化、空文档井无强制标签、图像-图像合并/分屏、工具区/图像区 manager
  隔离、浮动图像窗口叠在工具面板上时仍能接受图像停靠、区域标题栏拖动释放到工具区
  取消、关闭水平/垂直分屏图像时工具尺寸与 splitter sizes 严格不变、窗口 resize 只
  改变文档井、v2 工具布局恢复后的宿主不变量（中央 widget area、单 dock、无 Center、
  标题栏隐藏）、恢复时把误 tab 进文档井的工具移出的 sanitize、v1 兼容、工具区释放
  取消拖拽、Pin/多 Pin/布局持久化、保存图像、滚动条、复制路径、16 位图像视图状态和
  spdlog sink。
- `WorkbenchKitTest`：7 个独立用例，覆盖应用设置隔离、稳定命令 ID、模块注册、文档生命周期、固定标签、布局及设置预览回滚。
- Debug 与 Release 的构建和测试结果见[当前验收记录](docs/WORKBENCHKIT_ACCEPTANCE.md)。
- `--ui-snapshot` 输出 39 张 PNG 与
  `report.txt`（含主题令牌、窗口数、活动窗口、外层/内层 ADS 布局树、Snap Layouts
  命中、pin/菜单、结构隔离、Compass 证据、滚动条、两窗关闭尺寸、恢复后的工具尺寸、
  浮动/自动隐藏状态）。
- 历史 UI 验收记录见 [`docs/ACCEPTANCE.md`](docs/ACCEPTANCE.md)。

## 已知边界

- 这是独立的工程外壳/演示工程，没有接入真实射线源、探测器、运动控制器、采集流程
  或作业服务；相关面板是只读占位。
- 图像显示使用 `ImageCanvas`（QWidget + QPainter，支持灰度 8/16 位、窗宽窗位、
  缩放/平移、反相），不是医用级 DICOM 查看器；没有 ROI/测量/处理算法。
- ADS 对“源 area 只有 1 个打开图像”的单标签 pane 会置空 `ContentSourceArea`，因此
  单个图像 pane 拖回自身时会取消（保持原状），不支持“单图像对自身分屏”；两个不同
  图像 area 之间的停靠/分屏完全正常。需要单图像自身分屏时需自定义 drop 或 ADS 补丁。
- ADS 的 `finishDragging()` 只认 5 个 Compass 图标 widget 的 geometry；拖到目标
  pane 的罗盘箭头/中心释放才会停靠，落在 pane 中间空白处会变成浮动窗口。
- 浮动图像窗口的拖动是原生顶层窗口移动；释放到工具区不会“吸回”原位置，也不会停进
  工具区（窗口保持浮动）。tab 拖动释放到工具区仍会取消并保持原 dock。
- 工具面板自身的显示/隐藏/浮动由 ADS 处理；本工程保证的是图像窗口的创建/关闭/分屏/
  浮动/重新停靠不会改变工具尺寸，窗口 resize 只改变文档井。
- QWindowKit 以静态库链接，无需 QWK DLL；本机桌面已人工验证 Snap Layouts 悬停浮层
  出现，其他 DPI/多屏环境仍建议复核。自动化同时验证 `WM_NCHITTEST` 返回
  `HTMAXBUTTON`（9）。
- X 射线/探测器/运动控制/采集/任务队列为只读演示占位，无真实设备后端。
- 文件对话框使用 Qt 非原生深色对话框，以便与 VS2026 主题一致。
- TIFF 支持取决于 Qt 部署的 imageformats 插件。
- Qt ADS 以共享库链接（LGPL-2.1），发布时需随包提供许可证与可替换库文件；
  SARibbon/QWindowKit/spdlog 以静态库链接，许可证文本见各自上游仓库。
