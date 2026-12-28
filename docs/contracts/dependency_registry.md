# 依赖与许可登记

## Windows 运行库与许可来源

工作站部署使用已配置的 OpenSSL 前缀或 vcpkg 对应配置的 bin。可用 CT_OPENSSL_LICENSE_FILE 和 CT_OPEN62541_LICENSE_FILE 选择随包提供的许可文件，默认使用 vcpkg 的 copyright。当前本地验收组合为 OpenSSL 3.5.10 和 open62541 1.5.10。未增加第三方依赖。

## 工作站离线入口

共用现有 Qt Widgets、工作台命令和临时项目，未增加库依赖。工作站启动无需额外配置文件。自动接收仍需有效的本机接收配置。

## 工作站调度和输出复核

沿用 Qt Core 的 QLockFile 与 QProcess（测试）。长时锁使用 setStaleLockTime(0) 和非阻塞尝试。按 Qt 6.10.2 本机环境构建，参考 [QLockFile](https://doc.qt.io/qt-6/qlockfile.html)。接收器复用已有 ct_helical_recon 的 validateExistingSliceTiff。ct_recon 无工作站和 UI 反向依赖。

## 连续帧处理

连续执行器复用设备接口、已有采集线程和 QueuedStore。运动模拟器通过快照更新有限时长的运动。4343HE 模拟器用固定周期调度自由运行帧，不累计轮询抖动。限束器和滤片模拟实现迁至 devices/motion/AuxiliaryAdapters.cpp，仍由原目标编译。未引入新库或硬件 SDK。

沿用 C++20、Qt Core 与现有 ct_acquisition_core。轨迹计算只读配方与时间样本，图像适配只收帧和运动快照。无新线程、设备库、重建依赖或外部包。面阵帧裁剪实现在 DetectorImage.cpp，不再通过扫描执行器链接。

## 工作站模式和配方

复用 Qt 6.10.2 Core、Gui、Widgets、Sql 及 QSQLITE，沿用 v1 重建接口和当前 C++ 工具链。未增加外部包。进程内预览使用 QImage 和互斥保护的单帧缓存。双机需要受控的只读共享，见[双机部署说明](../CT_STATION_RECEIVER.md)。

## 双机接收

复用 Qt Core 文件锁、原子写入、现有 TIFF 保存器及 ct_recon。Windows 清单读取使用系统 CreateFileW 的共享删除标志，以支持采集端原子替换。双机部署依赖用户已配置的只读共享和本地归档卷，无新增第三方运行库。

## 面阵扫描联调

轨迹与 ROI 使用既有 Qt Widgets、ImageCanvas 和采集核心。投影位姿索引使用 Qt Core 的 QSaveFile 与 QCryptographicHash。未增加部署依赖。Windows CPU 联调使用 Qt 6.10.2、MSVC 19.43、open62541 1.5.10 与 PR #21 固定的 LEAP 版本。未在厂商硬件或 CUDA 环境验证。

## 2026-12-18 SZ/DZ 同步状态保持

SZ/DZ 同步确认沿用 OPC UA 现有节点与 Qt 对话框，无新增依赖及 PLC 程序变更。


## 2026-12-18 D4343 方向与选区

未引入新第三方库。D4343 适配、预览和采集的内部 C++ 数据类型变化，需配套重编。Qt Core 负责配置落盘，软件校正复用原有 OpenCV。厂商 SDK 和插件 ABI 不变。

## 2026-12-18 面阵接收与停止采集

未增加第三方依赖。varex4343he 的 AcquisitionOptions、Frame 和 Statistics 布局以及采集 C++ 虚接口变化，需配套重编库及调用方。厂商 SDK、PLC 和外部插件 C ABI 未改动。

## 2026-12-17 使用说明书

应用内使用说明书使用既有 Qt Widgets `QTextBrowser`/`QTextDocument` 与 Qt 资源系统，无新增第三方库、无运行时联网。手册正文与主题颜色分离，不需要新增配置格式。

## 2026-12-17 保存队列

使用已有 Qt Core、标准库线程及 Windows GlobalMemoryStatusEx 查询物理内存余量。保存服务不依赖 Widgets，应用层 SaveQueuePanel 消费增量记录。未新增第三方库。


2026-12-17 采集文件导出复用现有 ct_image_io 及 Qt Gui 的图像编解码能力，未引入 QWidget 或 VG 运行库。完整 TIFF 和 DICOM 支持使用现有 ITK 扩展配置。

2026-12-17：CtOpcMotionTest 附加链接现有 Qt6::Test，执行本地模拟 PLC 的按钮按下／掉线交互测试；生产设备后端仍不依赖 QWidget 或 QtTest。SDK 资料依据本机 open62541 1.5.10 头文件及源码、Beckhoff TwinCAT 2 MC_Jog Continuous 模式说明（Velocity 参数控制连续点动），Context7 工具本会话不可用。

2026-12-16：运动新增 open62541 1.5.10（同一 vcpkg baseline，discovery/subscriptions/openssl features）与 OpenSSL 3.5.10。真实设备后端不使用 Python 或 Qt OPC 模块；本地协议测试使用 open62541 server API。Windows 凭据存储链接 Advapi32。安装部署 open62541、匹配配置的 OpenSSL DLL 和 vcpkg copyright；open62541 MPL-2.0 及合并第三方许可、OpenSSL Apache-2.0 按上游完整文本保留。构建辅助 Perl 只位于外部开发工具目录，不随程序部署。

AEOS 核心/会话/档案工具沿用 Qt6::Core 与设备适配，未新增第三方依赖。对话框在应用层使用 Widgets/ImageCanvas，测试用 Qt6::Test/GoogleTest。采集核心不依赖 QWidget/OpenCV/ITK。厂商 SDK 缺失明确不可用，不自动下载或复制原件。

| 依赖 | 固定方式/许可来源 | 交付要求 |
| --- | --- | --- |
| Qt6 Widgets/Core/Gui/Svg/Sql（测试附加 Test） | 外部安装，支持范围由CMake声明；实际验收Qt6.11（`Qt6::Sql` 仅以 `PRIVATE` 链接于无 Widget 的 `ct_acquisition_core` 并部署 `Qt6Sql.dll` + `sqldrivers/qsqlite.dll`；`Qt6::Test` 仅在 `BUILD_TESTING=ON` 时用于测试目标，如 `CtMigrationTest`） | QWindowKit需要匹配private headers；使用者核对所用Qt许可和部署插件 |
| ADS 5.1.1 | 根CMake URL + SHA256；LGPL-2.1，上游LICENSE | 保持共享库及所用版本许可/重链接条件，`install()` 打包 `share/licenses/QtAdvancedDockingSystem/`（LICENSE + gnu-lgpl-v2.1.md） |
| SARibbon 2.9.7 | 固定Git提交；MIT | `install()` 打包 `share/licenses/SARibbon/LICENSE` |
| QWindowKit 1.5.1修复提交 | 固定Git提交；Apache-2.0 | 不回退已确认的Qt6.10+原生子窗口修复；`install()` 打包 `share/licenses/QWindowKit/LICENSE` |
| spdlog 1.17.0 | URL + SHA256；MIT | Windows 在 FetchContent 创建目标前强制 `SPDLOG_WCHAR_FILENAMES=ON`，库与消费者统一 filename_t，使用宽字符日志路径；非 Windows 仍用 UTF-8。`install()` 打包 `share/licenses/spdlog/LICENSE` |
| LLNL/LEAP (`63c95445`) | CMake `FetchContent` 固定 Git SHA（`https://github.com/LLNL/LEAP.git`，支持 `FETCHCONTENT_SOURCE_DIR_LEAP` 离线覆写）；MIT（`LLNL-CODE-848657`） | 仅编译纯 C++/CUDA 静态核心目标 `ct_leap_core`（零 Python/PyTorch 依赖）；有 CUDA+cuBLAS 时自动启用 `LEAP_GPU=NVIDIA`，无 CUDA 环境（含 CI）自动回退 `LEAP_GPU=None`（多核 CPU/OpenMP）。仅由无 Widget 目标 `ct_recon` `PRIVATE` 链接，`install()` 打包 `share/licenses/LEAP/{LICENSE,NOTICE}` 并随 CUDA 部署 `cublas64_*.dll`/`cublasLt64_*.dll` |
| OpenCV 4.12+（含contrib模块） | 根目录 `vcpkg.json`（`opencv4[calib3d,contrib,fs,intrinsics,nonfree,thread]`）或外部find_package；Apache-2.0（`nonfree` 用于 `cv::xphoto::bm3dDenoising`，商业分发需核对专利/许可合规；实际链接 9 个模块：core/imgproc/photo/ximgproc/xphoto/features2d/calib3d/video/stitching） | 记录安装版本与模块，部署匹配运行库 |
| ITK 5.4.4 | 根目录 `vcpkg.json` 可选 `itk` feature 或外部find_package（经环境变量或 gitignored `CMakeUserPresets.json` 指定）；Apache-2.0 | 可选后端：启用时提供反卷积与2D多尺度配准并按配置部署匹配 ITK 运行库 DLL；缺失时明确返回 Unavailable，不静默回落 |
| wavelib / ZLIB | 根目录 `vcpkg.json`（baseline `aa51188912cc6622d21fef9663697914f94e2855`）；上游BSD-3-Clause / Zlib | 构建与安装自动匹配配置对应的 `zlib1.dll`/`zlibd1.dll`/`z.dll`/`zd.dll` |
| EdgesSubPix | third_party/edges_subpix；BSD-3-Clause（`third_party/edges_subpix/LICENSE`） | 原始许可必须保留并由 `install()` 打包至 `share/licenses/EdgesSubPix/LICENSE`，项目清理不得删除归属文件 |
| Fluent SVG 1.1.347 | `resources/icons/curated` 精选 SVG（`tools/sync-fluent-icons.py`）与 `LICENSE`，经 `qt_add_resources` 编入 Qt `.rcc` | 由 21,847 个散落原件精简为精选集合并内嵌资源，不随构建目录散落部署 |
| GoogleTest | CMake固定提交；BSD-3-Clause | 仅测试，保留来源说明 |
| Varex SDK / X-COM TLB/COM Server | 用户本机提供，版本/hash见设备SDK_REVIEW | 不随Git上传厂商头文件、TLB、DLL、设备配置或校准模板；发布前取得合法部署许可 |

根项目没有新增开源授权声明；第三方各自许可不等于授权整个CTStudio。此表是依赖追踪说明，分发者仍需检查所用版本的完整许可文件。

## 批量 IO 与可选计算后端

本地验证版本为 Qt 6.11.0、OpenCV 4.12、ITK 5.4.4，使用已安装 ITK 包的 ITKIONIFTI、ITKIOMeta、ITKIOGDCM、ITKIOTIFF 组件。直接调用 GDCM 和 libtiff，使用原 ITK 运行库部署步骤。GDCM、libtiff 的版权声明和许可随分发保留。无 ITK 构建仅提供内置读写能力，能力表按构建动态生成。未重新验证无 ITK 构建。

可选 CMake 开关 `CTSTUDIO_BATCH_CUDA` 默认 OFF。开启后需要 NVIDIA CUDA Toolkit、兼容的主机编译器和支持 CUDA 的驱动，本机为 CUDA 12.5.40、MSVC 19.44。构建目标 `ct_batch_cuda` 链接 `CUDA::cudart` 与 `CUDA::cufft`，CUDA 编译参数限定 `$<$<COMPILE_LANGUAGE:CUDA>:--fmad=false>`，不依赖 OpenCV CUDA。安装脚本在开启 CUDA 时同步部署 `cudart64_*.dll` 与 `cufft64_*.dll`。分发按 NVIDIA CUDA Toolkit EULA 及可再分发清单执行，不随应用复制驱动或编译器。
