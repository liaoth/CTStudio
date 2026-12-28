# CTStudio

CTStudio 是基于 Qt 6 Widgets、SARibbon、Qt Advanced Docking System 与 OpenCV 4.12 的工业 DR／CT 图像采集、处理与计量桌面工作台。通用窗口外壳由可安装的 [WorkbenchKit](docs/WORKBENCHKIT.md) 提供；CTStudio 在启动时编译注册图像、设备、日志和设置模块，默认最大化启动，支持全停靠窗口自动隐藏（Auto-Hide）与 Visual Studio 2026 Fluent UI 深色／浅色／Cool Breeze／高对比度主题。

## 查看采集与重建界面

默认单机首页可点“采集配方”或“CT 重建”。Windows 部署目录下，双击 `bin/CTStudio-Reconstruction-Offline.cmd` 可直接打开重建工作台，不用配置 JSON。双击 `bin/CTStudio-Acquisition-Simulation.cmd` 查看临时模拟面阵步进配方，数据随临时项目清理。两种入口不修改已保存的启动模式。启用自动接收前请先阅读[部署说明](docs/CT_STATION_RECEIVER.md)。

## 当前状态与工程入口

主程序、WorkbenchKit及两类独立设备库均已存在；采集流程可在模拟系统运行。SDK契约测试和模拟成功不等于真实硬件放行，真机能力仍须按硬件确认表验收。当前实现、目录地图和限制见[PROJECT_STATUS](docs/PROJECT_STATUS.md)，当前未闭环代码审核台账见[代码审核与未闭环台账（2026-12-20）](docs/CODE_AUDIT_2026-12-20.md)。

- [全部文档入口](docs/README.md)
- [构建、测试、安装与发布](docs/BUILD_AND_RELEASE.md)
- [清理与长期维护](docs/MAINTENANCE.md)、[工程契约](docs/contracts/execution_contract.md)
- [代码审核与未闭环台账（2026-12-20）](docs/CODE_AUDIT_2026-12-20.md)
- [第三方依赖与许可](docs/contracts/dependency_registry.md)

## 工业 DR／CT 开发规范

[工业 DR／CT 采集软件完整开发规范](docs/INDUSTRIAL_CT_DEVELOPMENT_SPEC.md)是设备接入、采集业务与验收的统一依据，覆盖双射线源（S300／S600）与异厂商面阵（Varex 4343HE）／线阵（DLINE）探测器的四种组合、七轴共享运动控制、安全联锁与看门狗、四类 DR／CT 采集流程及版本化存储。文档区分目标要求、模拟实现和待硬件确认能力（`H01..H16`）。当前待闭环的安全、权限、标定与一致性问题见[代码审核台账](docs/CODE_AUDIT_2026-12-20.md)，不能仅凭模拟测试通过宣称达到真实设备放行条件。

## 模块与架构分层

| 组件 | 职责 |
| --- | --- |
| `WorkbenchKit::Core` | 应用标识、带模块命名空间的持久化设置与 spdlog 日志接口 |
| `WorkbenchKit::Widgets` | 应用配置的 Ribbon、命令搜索（`Ctrl+K`）、双层 ADS（含自动隐藏）、标签固定、分屏、专注模式、连体焦点轮廓、布局及异步关闭预审 |
| `ct_acquisition_core` | 四组合仲裁、设备租约、25 ms 独立安全看门狗、四类 DR／CT 采集执行引擎、`.part` 分块 `CRC32+SHA-256` 崩溃安全存储、告警审计与校准目录 |
| `ct_adapter_*` + `Varex4343HE::Core` | 六类硬件契约适配库（S300 X-COM STA、S600、4343HE、DLINE、七轴运动与辅助机构、安全联锁） |
| `ct_image_processing` | OpenCV 4.12 + `wavelib` + `EdgesSubPix` 16-bit 图像降噪框架（12 种算法，注册表可扩展）与亚像素自动寻边工业计量框架 |
| `ct_image_pipeline` | 独立图像文档、原始/工作缓冲及历史、任务取消与版本校验、有界实时预览、异步统计/测量/显示准备和串行无损保存 |
| `src/ui/`（嵌入 `ct_image_core` / `ct_application_modules`） | 规范化 UI 分层：`ui/theme/`（`ThemeManager` 读取 `design/design-tokens.json` + `resources/themes/*.qss`、`IconManager`）、`ui/components/`（`UiPrimitives`、`ImageCanvas`、`FileExplorerPanel`、`LogPanel`、`StatusPanels`）、`ui/layouts/`（`WorkspaceLayout`）、`ui/dialogs/`、`ui/windows/` |
| `tests/visual/` | `CtVisualTest` 真实截图与视觉回归测试套件（输出至 `out/acceptance/latest/`） |

外层 ADS 管理器承载左侧系统文件浏览器、右侧设备控制面板（射线源／探测器／运动控制／采集配方）、底部日志／告警／任务面板和中央文档井；内层 ADS 管理器仅承载图像文档，彻底隔离文档与工具停靠。

## 核心功能一览

- **八页 Ribbon 顶层导航**：`文件`、`图像`、`图像增强与校准`、`高级复原与融合`、`测量工具`、`工作区`、`设备`、`设置`，命令搜索（`Ctrl+K`）共享同一套 `QAction`。
- **16-bit 图像降噪系统（12 种算法，后台线程执行 + 进度与取消 + 原图/结果一键对比）**：
  - 均值滤波、高斯滤波、中值滤波、双边滤波、导向滤波（`ximgproc`）、非局部均值（`photo`）、各向异性扩散（`ximgproc`）、维纳滤波（频域 DFT）、小波降噪（`wavelib` 2D DWT 软/硬阈值）、BM3D（`xphoto`）、总变分降噪（Chambolle-ROF TV）、多帧递归滤波（支持批量文件堆叠与实时采集流在线降噪）。
  - 通过 `IImageFilterAlgorithm` + `ImageFilterRegistry` 注册表扩展，参数修改仅在调用时弹出悬浮窗口。
- **工业亚像素测量系统**：
  - 直线测量（支持自动识别边界：`EdgesSubPix` Steger 亚像素寻边 + 梯度卡尺模式）、角度测量、圆/椭圆面积测量（合二为一，按住 `Shift` 锁定正圆）、矩形面积测量、多边形面积测量。
  - 每个图像窗口独立维护撤销／重做栈（`Ctrl+Z` / `Ctrl+Y`），像素物理尺寸（`mm/px`）支持全局与单窗持久化。
- **扩展 CT 图像格式与系统文件浏览**：
  - 原生 Windows 多选文件对话框，支持 PNG / JPG / BMP / 8-16-32bit Float TIFF、DICOM（`.dcm`/`.dicom`）、NIfTI-1（`.nii`/`.nii.gz`）、MetaImage（`.mhd`/`.mha`）及原始二进制 `.raw`/`.bin`（交互式导入向导与 `.raw` 布局参数持久化）；默认无损保存为 16-bit 无压缩 Baseline TIFF（`.tif`）。
  - 左侧可停靠/自动隐藏的系统文件浏览器（`FileExplorerPanel`），支持浏览本机全部磁盘与目录，单击或双击直接打开图像。
- **低延迟 UI 与实时采集性能保障**：
  - 采集运行态与空闲态采用自适应轮询与帧流/遥测解耦（实时预览 20 Hz、遥测面板 5 Hz、空闲 2.5 Hz），预检磁盘空间校验短期缓存，所有状态标签与任务/告警表格采用脏检查原位差量更新；实时帧零 CoW 深拷贝、LUT 缓存、整数直方图与缓存焦点轮廓，确保空闲与采集运行期间均流畅不卡顿。

## 构建与测试

需要 Windows x64、Qt 6.5+、CMake 3.25+、Ninja、MSVC 与 vcpkg（提供 OpenCV 4.12、wavelib、ZLIB，及可选 ITK 5.4）。`CMakePresets.json` 不含个人硬编码路径，新机器通过 `CMAKE_PREFIX_PATH` 环境变量或 gitignored `CMakeUserPresets.json` 指向本机 Qt 与依赖前缀。

```powershell
cmd /c '"C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" -vcvars_ver=14.44 >nul && cmake --preset windows-msvc-release'
cmd /c '"C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" -vcvars_ver=14.44 >nul && cmake --build --preset windows-msvc-release --parallel 4'
cmd /c '"C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" -vcvars_ver=14.44 >nul && ctest --preset windows-msvc-release -j 1 --output-on-failure'
```

Debug 对应使用 `windows-msvc-debug` 预设（日常体验与高帧率实时成像强烈推荐使用 **Release** 版本）。根目标开启 `/W4 /permissive-`；构建按配置仅部署匹配的 Qt、OpenCV、ITK、ZLIB 与 `Qt6::Test` 运行库 DLL 及固定版本的 Fluent SVG 图标目录，运行时无需联网。

| 依赖 | 版本来源 | 许可 |
| --- | --- | --- |
| Qt Advanced Docking System | 5.1.1 | LGPL-2.1（共享库） |
| SARibbon | 2.9.7 | MIT |
| QWindowKit | 1.5.1 | Apache-2.0 |
| OpenCV（`core/imgproc/photo/ximgproc/xphoto/features2d/calib3d/video/stitching`） | 4.12 | Apache-2.0 |
| ITK（可选复原/配准后端） | 5.4.4 验收 | Apache-2.0 |
| wavelib (`rafat/wavelib`) | 外部包，发布时记录实际版本 | BSD-3-Clause |
| EdgesSubPix | 内置源码（`third_party/edges_subpix`） | BSD-3-Clause |
| ZLIB | 外部包，发布时记录实际版本 | Zlib |
| spdlog | 1.17.0 | MIT |
| Fluent UI System Icons SVG | 1.1.347 | MIT |
| GoogleTest（仅测试） | 固定提交 | BSD-3-Clause |

## 运行与命令行选项

```powershell
.\out\build\windows-msvc-release\CTStudio.exe
.\out\build\windows-msvc-release\CTStudio.exe D:\ct\slice01.dcm D:\ct\volume.nii.gz
.\out\build\windows-msvc-release\CTStudio.exe --no-restore
.\out\build\windows-msvc-release\CTStudio.exe --ui-snapshot .\out\ui-snapshot
```

## 文档索引

- [UI 开发长期规则（AGENTS.md）](AGENTS.md)
- [UI 设计规范（UI_DESIGN_SPEC.md）](docs/UI_DESIGN_SPEC.md) 与 [设计令牌（design-tokens.json）](design/design-tokens.json)
- [工业 DR／CT 采集开发规范](docs/INDUSTRIAL_CT_DEVELOPMENT_SPEC.md)
- [VS 2026 Fluent UI 样式速查](docs/UI_STYLE_GUIDE.md)
- [WorkbenchKit 框架说明](docs/WORKBENCHKIT.md) 与 [模块开发指南](docs/MODULE_GUIDE.md)
- [软件使用说明书（应用内）](resources/manual/ctstudio_user_manual_zh_CN.html)：在“设置”页点击“使用说明书”或按 F1 打开；实现与验证记录见 [说明书记录](docs/USER_MANUAL_2026-12-17.md)
- [代码审核与未闭环台账（2026-12-20）](docs/CODE_AUDIT_2026-12-20.md)
- [UI专项验收](docs/UI_DESIGN_ACCEPTANCE.md) 与 [历史验证摘要](docs/PROJECT_STATUS.md#历史验证与文档精简)
- [WorkbenchKit 独立模板工程](templates/workbench-app/README.md)
