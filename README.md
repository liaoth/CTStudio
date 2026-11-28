# CTStudio

CTStudio 是基于 Qt 6 Widgets、SARibbon 和 Qt Advanced Docking System 的多图像桌面工作台。通用窗口外壳由可安装的 [WorkbenchKit](docs/WORKBENCHKIT.md) 提供；CTStudio 在启动时编译注册图像、设备、日志和设置模块。示例图像与设备占位数据用于界面验收，设备后端尚未接入。

## 工业 DR／CT 开发规范

[工业 DR／CT 采集软件完整开发规范](docs/INDUSTRIAL_CT_DEVELOPMENT_SPEC.md)是设备接入、采集业务与验收的统一依据，覆盖双射线源与异厂商面阵／线阵探测器的四种组合、共享运动轴、安全切换、DR／CT 流程、数据追溯和分阶段交付。文档明确区分当前实现、待开发功能与待硬件确认能力；独立设备库及模拟测试不代表主程序已完成真机接入。

## 结构

| 组件 | 职责 |
| --- | --- |
| `WorkbenchKit::Core` | 应用标识、带命名空间的设置与日志接口 |
| `WorkbenchKit::Widgets` | 五页 Ribbon、命令搜索、双层 ADS、标签固定、分屏、专注模式、焦点与布局 |
| `ct_image_core` | 图像画布、文件读取、像素探针、保存、Fluent 图标和 CT 外观 |
| `ct_application_modules` | 图像、设备、日志与设置模块注册 |
| `ct_image_workspace` | 迁移前停靠管理器，仅用于兼容回归测试，产品不链接 |

外层 ADS 管理器承载右侧设备面板、底部日志/告警/任务面板和中央文档井。内层 ADS 管理器只承载图像文档，因此图像不能停进工具面板。图像、设备、告警和任务类型不进入 WorkbenchKit 的公开接口。

## 构建

需要 Windows x64、Qt 6.5+、CMake 3.25+、Ninja 和 MSVC。本机预设使用 `C:/Qt/6.11.0/msvc2022_64` 与 VS 18 的 MSVC 14.44。

```powershell
cmd /c '"C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" -vcvars_ver=14.44 >nul && cmake --preset windows-msvc-debug'
cmd /c '"C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" -vcvars_ver=14.44 >nul && cmake --build --preset windows-msvc-debug --parallel 6'
cmd /c '"C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" -vcvars_ver=14.44 >nul && ctest --test-dir out/build/windows-msvc-debug --output-on-failure'
```

Release 对应使用 `windows-msvc-release` 预设。构建会把 Qt 运行库和固定版本的 Fluent SVG 图标复制到可执行文件旁；安装包也包含这些资源，运行时无需联网。

| 依赖 | 固定版本 | 许可 |
| --- | --- | --- |
| Qt Advanced Docking System | 5.1.1 | LGPL-2.1，共享库 |
| SARibbon | 2.9.7 | MIT |
| QWindowKit | 1.5.1 | Apache-2.0 |
| spdlog | 1.17.0 | MIT |
| Fluent UI System Icons SVG | 1.1.347 | MIT |
| GoogleTest（仅测试） | 固定提交 | BSD-3-Clause |

## 使用

```powershell
.\out\build\windows-msvc-debug\CTStudio.exe
.\out\build\windows-msvc-debug\CTStudio.exe D:\images\a.png D:\images\b.tif
.\out\build\windows-msvc-debug\CTStudio.exe --no-restore
.\out\build\windows-msvc-debug\CTStudio.exe --ui-snapshot .\out\ui-snapshot
```

首次启动和 `--no-restore` 显示空文档井。可以用「新建」、空井的「＋」、`Ctrl+N` 创建窗口，用「打开」或 `Ctrl+O` 打开文件。标题栏的 `Ctrl+K` 可搜索并执行同一套 QAction。五页 Ribbon 为「文件、图像、工作区、设备、设置」。

每幅图像有独立的画布和视图状态。分屏初始等分，之后可拖动分隔条；固定标签留在组内未固定标签左侧。专注模式临时隐藏其他图像窗格，退出后恢复原比例。标签右键菜单提供保存图像、复制路径、打开文件夹和关闭操作。图像工具栏提供平移、缩放、适应窗口、1:1、窗宽窗位、反相、专注与关闭。右侧设备面板继续明确标示「演示·未接入」。

当前设置值沿用 CTStudio 的应用专属设置路径。WorkbenchKit 将新布局写入同目录的 `layout.json`；原 `workspace.json` 留存但不自动迁移。布局保存图像来源、视图状态、固定与活动标签、分屏及工具面板状态。图像文件丢失或布局损坏时会显示错误，不会删除旧文件。

`--ui-snapshot` 输出五页 Ribbon、四图分屏、专注、浮动、设置对话框及深浅主题截图和 `report.txt`。测试分为框架接口、迁移后的 CT 模块集成，以及迁移前工作区兼容回归。实际通过数量与环境跳过项见 [验收记录](docs/WORKBENCHKIT_ACCEPTANCE.md)。

## WorkbenchKit 模板

安装 `Workbench` 组件后，用 `find_package(WorkbenchKit 1.0 CONFIG REQUIRED)` 独立构建 [`templates/workbench-app/`](templates/workbench-app/)；模板不引用 CTStudio 的图像或设备源码。公开接口与模块写法见 [框架说明](docs/WORKBENCHKIT.md) 和 [模块指南](docs/MODULE_GUIDE.md)。
