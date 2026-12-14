# 公共接口登记

2026-12-08 AEOS 集成：`AcquisitionService::autoExposure()` 持有无 QWidget 的 `AutoExposureSession`；所有控制入口与在途步骤强制未锁屏 Engineer/Admin，停止/取消不要求权限。`CalibrationCatalog` 提供签发档案导入与语义摘要；`DetectorSnapshot::contextRevision` 跟踪连接/配置/启动上下文，正常停止不清零；`RunStore` 保存 AEOS 上下文、结果报告及摘要。UI 在 `DeviceModule`、`AcquisitionControlPanel` 及 `ImageCanvasOverlayPainter` 接线，配方应用不等于审批或启动。详见 [AEOS 实现](../AEOS_IMPLEMENTATION.md)。

AEOS 复审追加 `DetectorSnapshot::contextRevision`（Varex 连接/配置/启动尝试递增，stop 不清零；不支持时为 0，AEOS 拒绝使用），Measurement 的 detectorContextRevision/purpose 与 Metrics 的 maxTransmission/validStatistics。完整搜索不得以电流外推失败当排除证明；ROI 通过记录按坐标/版本/参考帧及参数重新匹配。Profile 可选 minLowSignalAreaPixels 默认 4，须按工艺目标标定。详见 [复审](../AEOS_REVIEW_2026-12-03.md)。

AEOS 新增 `AutoExposure.*` profile/reference/result schemaVersion=1、`AutoExposureSession` 准备/ROI/移动/刷新/搜索/复核/应用/取消，以及 `AcquisitionService::autoExposure()`，共用租约/联锁且无 QWidget。CalibrationCatalog 新增档案导入/语义摘要；几何/标定内容变化使证据失效。RunStore 新增固定报告写入，manifest 附加 sessionType 及报告/上下文 SHA-256，恢复校验，旧格式兼容。详见 [AEOS](../AEOS_IMPLEMENTATION.md)。

ImageCanvas 可选 `onFormatMeasurementCallout` 仅替换 ROI 的呈现文字，不改原始数据、坐标或测量统计。AEOS 档案首版绑定步进 CT 的投影数/角度范围及固定探测器条件，应用前显示；配方修改清除绑定。

| 契约 | 真源 | 约束 |
| --- | --- | --- |
| 模块注册/文档工厂/命令放置 | include/workbench/WorkbenchContext.h、CommandRegistry.h | 稳定命令ID绑定同一个QAction；支持 `defaultShortcut`/`setShortcut`/`setShortcutLocked`/`isShortcutLocked`/`isShortcutReserved`/`shortcutsConflict`/`resetAllShortcuts`/`shortcutChanged` 自定义、保留键锁定与冲突/前缀检测；`PanelPlacement` 支持 `floatingByDefault`/`visibleByDefault`；`DocumentType` 支持可选 `canPersist` 谓词跳过瞬态文档并同步裁剪 ADS 内层 XML；`WorkbenchKitConfig.cmake` 显式声明 `WorkbenchKit_Core_FOUND`/`WorkbenchKit_Widgets_FOUND` 并携带 `Qt6::Svg` 依赖 |
| 应用身份/设置/通知/日志 | ApplicationInfo.h、SettingsStore.h、Services.h、Logging.h、src/AppSettings.h | 应用与模块命名空间隔离；`SettingsStore` 全接口互斥保护并提供 `hasError()`；`NotificationService::setExternalTrayIcon()` 支持与主窗共享单托盘图标；`workbench::logging::removeSink()` 同步等待跨线程在途回调完成且支持同线程可重入日志；涵盖托盘最小化、默认无损 TIFF 导出、图像处理/测量/十字线外观、日志面板默认级别及自定义 RAW/快捷键 JSON 持久化 |
| Shell/焦点/布局与关闭预审 | WorkbenchShell.h、DockFocusFrame.h | 双层ADS隔离；版本1 layout.json（`qUncompress` 上限 16 MiB，支持按 `DocumentType::canPersist` 裁剪瞬态文档）；恢复失败保留原状态；完整外框唯一绘制；将所有已登记命令（含内置 `workbench.command_search`）以 `Qt::WindowShortcut` 统一关联到主窗体与所有内外层 `CFloatingDockContainer`（经 `floatingWidgetCreated` 同步），保留对话框/搜索框/自动隐藏面板输入优先级；支持统一状态栏分段状态徽标（`addStatusPill`/`setStatusFieldRich`/`setStatusFieldVisible`）、统一后台任务进度胶囊与滚动裁剪弹窗（`beginTask`/`updateTask`/`finishTask`/`cancelTask`/`activeTaskCount`）、整窗文件拖拽（`setFileDropHandler`）及浮动默认可停靠面板（`showPanel`/`setPanelTitle`）；`closeDocument`、`closeDocuments`、`restoreLayout`、`resetToDefaultLayout` 采用异步回调签名，经 `setDocumentCloseGuard`/`requestClosePrecheck`（带 RAII 令牌防重入/自毁死锁）统一预审单标签、浮动容器、批量关闭、布局替换与退出（模板默认放行，框架不引入业务UI） |
| 设备与采集 | src/acquisition/DomainTypes.h、DeviceInterfaces.h及DeviceManager、AcquisitionService、AcquisitionRuntime、RunStore | 厂商类型不泄漏业务；组合授权/任务身份/安全状态完整；R01 混合实机源拒绝模拟联锁出束租约；R02 切换代次绝不覆盖并发 `FaultLocked`；R03 三路停机反馈未确认锁存 `FaultLocked`；R04 面阵 DR 多帧平均原始帧全留存；R05 `inspectAndRecoverProject` 严格校验 chunk SHA-256/索引完整性/快照摘要；R09 写盘失败逐层传播不预递增；R11 `validateRecipe` 对焦点/滤片/光阑不符 fail-fast 拒绝；R12 `recipe.json` 升级 `formatVersion=2` 全字段持久化；P1-04/05/08/09/12/13 覆盖无锁安全回调、过期看门狗、非 `Idle` 禁改源参、空实机序列号拒检、连续/线阵并发排空与 `waitForCurrentRun` 超时不阻塞 |
| 4343HE公开库 | devices/varex4343he/include | Core与Qt适配分离，帧独立所有权、工作线程串行SDK；`VAREX4343HE_INSTALL` 默认 `${PROJECT_IS_TOP_LEVEL}` 隔离主产品安装树 |
| X-RAY WorX公开库 | devices/xrayworx/include | Core与Qt适配分离，COM工作线程与权限/维护/关束确认；短步进可中断等待使紧急关束优先抢占、按独立子对象隔离维护状态事件、安全 `_bstr_t`/宽字符转换；`XRAYWORX_INSTALL` 默认 `${PROJECT_IS_TOP_LEVEL}` |
| CPU图像处理管线 | src/imaging（`ct_image_pipeline`：`ImageBuffer.h`、`ImageDocument.h`、`ImageProcessingRuntime.h`、`LivePreviewPipeline.h`、`DisplayPreparationService.h`） | 严格无QWidget/无ADS/无厂商SDK；引用计数不可变像素缓冲（`fromCvMatMove` 校验单引用）与256 MiB上限空闲Scratch池；`ImageDocument::sourceEpoch()` 区分换图与普通编辑并用于 `markSavedToFile` 拒绝过期保存回调，`rawImportOptions()`/`setRawImportOptions()` 持久化 `.raw` 导入参数；统一取消令牌/每文档唯一pending替换/版本校验/结构化异常屏障/线程安全≤10 Hz进度节流与 `alive_` 异步收束；有界单流实时预览（无强引用环、析构安全、支持 8/16/32F 过滤输出）；启动一次性设置OpenCV/ITK算子线程上限 `max(1, floor((H-2)/3))` |
| 图像与处理 | src/io（`ct_image_io`）、src/processing（`ct_image_processing`：ImageFilterFramework/CalibrationAlgorithms/FrequencyAndMultiImage/ItkAlgorithms/ProcessingPresetStore/MetrologyFramework） | 来源与显示像素区分，IO/处理/测量/预设均不依赖QWidget；已移除 `.ctimg` 专有格式，默认无损保存为 16-bit 无压缩 Baseline TIFF；编解码安全边界：单帧上限 256M 像素、`.nii.gz` 解压上限 1 GiB、`.mhd` `ElementDataFile` 严格同目录/子目录相对路径、TIFF 分配前校验条带覆盖、所有 `QImage` 校验非空与 64 位受检偏移；`guessRawImageDimensions()` 支持从跳过文件头字节智能推断长宽；`computeFftSpectrumPreview(..., logScale)` 支持奇偶全尺寸循环移位与对数/线性频谱切换；`buildMasterReference32F(..., trimRatio)` 与 `rebuildGainMap` 正确下限钳制，全算子及统计统一支持 `Float32` 与 `NaN`/`±Inf` 净化；`registerImagesItk()` 接入 ITK 进度/取消观察者并校验单通道输入；`ProcessingPresetStore` 先通过原子写盘再提交内存更新（R10）；预览软校准不篡改RunStore正式原始帧 |
| UI呈现 | ThemeManager、IconManager、UiPrimitives | 数值来自design-tokens.json；组件规则见UI_DESIGN_SPEC |
| 静态滤波实时预览 | `ImageWindow::requestFilterPreview/clearFilterPreview`、`ImageCanvas::setFilterPreviewBuffer/hasFilterPreview`、`FilterParameterDialog` | 预览使用独立显示缓冲与交互分析通道，不修改 `ImageDocument` 的 raw/working、脏状态、来源或撤销/重做历史；正式执行仅从文档输入提交一次。220 ms 防抖请求绑定目标窗口、contentVersion、sourceEpoch；隐藏/关闭/切换目标/换图/禁用预览/正式执行均取消并恢复显示，迟到结果按请求代次和文档版本拒绝；原实时采集流不执行此静态预览，不新增持久化键 |

具体签名以对应头文件为准。公共破坏性变更须同时更新模块指南、独立模板/consumer、持久化兼容说明与回归测试；不得只改主程序使安装包失效。

2026-12-03 / `46fa92cc` 后续修复：`ISafetyMonitor::setEventCallback` 在非回调线程替换/清空时必须通过条件变量等待所有仍未退出的旧回调（含已被前一次替换或自解除注册移出当前槽的退休回调）完全退出且不持有任何回调调用锁，在回调线程内调用则只更新槽位并退休旧槽而不交叉等待其他回调（杜绝新旧回调跨线程自解除注册 AB-BA 死锁），也不持有 snapshot 锁等待；`workbench::logging::removeSink` 同样跟踪 `g_drainingSinks` 等待在途回调退出。`DeviceManager` 与 `LogPanel` 析构依赖该契约收束回调。

`ImageProcessingRuntime::cancelJob(JobHandle)` 支持按单个任务句柄精确取消在途或排队任务（取消标志更新与队列移除在 `mutex_` 内原子同步，且调度器跳过已取消排队任务时仍补投递 canceled 完成回调，绝不丢失完成回调），不误伤同 `coalesceKey` 的较新任务；`CalibrationDialog` 各任务胶囊均绑定各自 `JobHandle` 取消。

`CalibrationWorkspace::beginReferenceUpdate/commitReferenceUpdate` 与 `beginDefectUpdate/commitDefectUpdate/setDefectMap` 以工作区 epoch 和各自独立分量序号分别跟踪暗场、平场与坏点图（BPM）更新；暗场/平场与坏点图均按最新不可变快照做分量级合并（不整体替换工作区、不递增 epoch），保证并发/排队的暗平场与坏点图互不覆盖或误取消。仅完整 `setMaps/clear` 递增 epoch 并使旧请求失效；同类请求只接受最新一次，取消后不提交。上述接口保持无 QWidget/ADS，未新增持久化格式或配置键。

2026-12-03 / Stage 1 安全状态横幅升级：`workbench::WorkbenchShell` 新增 `setTopBannerWidget(QWidget *)` 与 `topBannerWidget() const`（见 `include/workbench/WorkbenchShell.h`），在主窗口中心容器内、`ads::CDockManager` 上方提供通用顶部横幅插槽；替换自动 `deleteLater()` 旧横幅，传 `nullptr` 清空并隐藏插槽，不侵入 `WorkbenchKit`（无任何 CT 业务语义或枚举）。应用层新增 `ct::ui::SafetyStatusBanner`（`src/ui/components/SafetyStatusBanner.h`），由 `DeviceModule` 挂载并绑定 `DeviceManager` 安全/实时状态与异步 `triggerAsyncBeamOff()`、`triggerAsyncFaultReset()` 命令，禁止硬件阻塞。

2026-12-04 / Stage 2 安全权限、诊断与模块化拆解升级：
- `ct::acq::UserRole` 新增 `Admin` 角色，`toString(UserRole)` 输出 `"Operator"` / `"Engineer"` / `"Admin"`；`AuditRecord` 新增 `actorUserId`（见 `src/acquisition/DomainTypes.h`）。
- 新增无 QtWidgets 依赖的认证服务 `ct::security::UserAuthService`（`src/security/UserAuthService.h`，隶属 `ct_acquisition_core`）：提供 PBKDF2-HMAC-SHA256 凭据存储（默认 `100,000` 次迭代、16 字节随机盐、常量时间校验）、三角色 11 项细粒度权限映射、5 次失败防暴力锁定（300 s）、900 s 闲置自动锁屏、默认 `admin` 首次改密拦截及最后活跃 Admin 保护。`AcquisitionRuntime::auth()` 持有实例并自动向 `DeviceManager::setActiveUser` 与 `AlarmAuditService::setActiveActor` 同步。
- `DeviceManager` 对 `setSourceParameters`、`selectS600Focus`、`setCollimatorAperture`、`selectS300FilterSlot`、`runSourceMaintenance`、`moveAxisAbsolute`、`jogAxisStart`、`homeAxis`、`requestSwitchPair` 强制校验 Engineer/Admin 权限并在越权时写入 `category="RBAC"`、`succeeded=false` 审计记录与 `ErrorCategory::PermissionDenied`；`manualXRayOffAll`、`emergencyStopAll`、`stopAllMotion`、`jogAxisStop` 与 `resetDeviceFaultsAndRecover` 对全部角色保持无条件放行。
- 新增 `ct::ui::LoginDialog`（`src/ui/dialogs/LoginDialog.h`）；`SafetyStatusBanner` 新增 `#SafetyRoleButton` / `#SafetyLockBtn` 交互胶囊；`SettingsDialog` 新增「用户与权限」页签及静态共享入口 `exportDiagnosticBundleInteractive(...)`；`DeviceModule` 以 `ct.auth.login` / `ct.auth.lock` 替换旧模拟切换 `ct.acq.role`，`SettingsModule` 新增 `ct.diag.bundle`。
- 新增无 QtWidgets 依赖的崩溃与离线诊断模块 `ct::diag::installCrashHandler`、`crashDumpDirectory`、`recentCrashDumps`、`exportDiagnosticBundle`、`inspectZipArchive`（`src/diagnostics/CrashHandler.h`，隶属 `ct_acquisition_core`，链接 `ZLIB::ZLIB` 与 Windows `DbgHelp`）：在 `AppLocalDataLocation/crashes/` 写入最多保留 10 份的 Windows Minidump，并导出脱敏标准 `.zip` 离线诊断包（强制排除 CT 原始图像、`users.json` 及凭据）。
- 模块化拆解与框架加固：`workbench/widgets/WorkbenchShell.cpp` 拆出私有 `WorkbenchShellImpl.h`（不进入 `include/workbench/` 安装树）及 `TaskProgressController.cpp`、`DockKeyboardNavigator.cpp`、`LayoutPersistenceCoordinator.cpp`；`workbench/core/Logging.cpp` `removeSink` 引入线程局部活动栈 + 条件变量排空防止跨线程双 sink 自移除 AB-BA 死锁；`src/CtModules.cpp` 拆至 `src/modules/{ModuleHelpers.h,RibbonBuilder.cpp,ImageModule.cpp,DeviceModule.cpp,LogAndSettingsModules.cpp}`；`src/ui/components/StatusPanels.cpp` 拆至 `StatusPanelsInternal.h` + 4 独立面板文件；`src/ui/windows/ImageWindow.cpp` 拆出 `ImageWindowToolbarController.cpp` 与 `ImageWindowProcessingCoordinator.cpp`；Fluent SVG 图标由 21,847 个散文件精简为 261 个 `resources/icons/curated/*.svg` 并打包至 Qt `.rcc`（`:/icons/fluent`）。

2026-12-07 / Stage 3 GPU 视口渲染重构升级：
- `ct_image_core` 链接 `Qt6::OpenGLWidgets`（`PUBLIC`）与 `Qt6::OpenGL`（`PRIVATE`），`WorkbenchCore`/`WorkbenchWidgets` 保持零 OpenGL 依赖。
- 新增 `ct::ui::IImageViewportRenderer`、`ViewportBackendKind`（`Software`/`OpenGL33`/`RhiReserved`）、`PseudocolorLut`（`Grayscale`/`HotIron`/`Viridis`/`Rainbow`）、`ViewportRenderParams`（含 `overlayRevision`）与 `ViewportRenderSettings`（`src/ui/viewport/IImageViewportRenderer.h` + `ViewportRenderSettings.cpp`）：支持应用启动前调用 `configureApplicationOpenGL(argc, argv)` 设置 `Qt::AA_ShareOpenGLContexts` 与 OpenGL 3.3 Core 默认格式、识别 `--software-render` 与 `CTSTUDIO_SOFTWARE_RENDER=1`、以及默认 `512 MiB` 隐藏视口显存 LRU 回收。
- 新增 `ct::ui::OpenGLImageViewport`（`src/ui/viewport/OpenGLImageViewport.{h,cpp}`）：实现 `GL_R8`/`GL_R16`/`GL_R32F` 双 ping-pong PBO 纹理上传、GLSL 330 Core 单 Pass 窗宽窗位/Gamma/反相/1D 伪彩 LUT/过欠曝高亮、纯 GL 离屏 HiDPI `Format_RGBA8888_Premultiplied` 缓存叠加纹理合成（避免 `QOpenGL2PaintEngineEx` Core Profile 析构异常）、`aboutToBeDestroyed` 上下文重建自愈及 `backendUnavailable` 自动回退信号。
- 新增 `ct::ui::SoftwareImageViewport`（`src/ui/viewport/SoftwareImageViewport.{h,cpp}`）：提供一致 `Format_ARGB32` 伪彩/过欠曝高亮与 HiDPI `captureRenderedFrame()` CPU 回退实现。
- `ct::ImageCanvas` 拆分为 `ImageCanvas.cpp`、`ImageCanvasOverlayPainter.cpp`、`ImageViewportController.cpp` 及内部辅助头 `ImageCanvasInternal.h`，新增 `activeBackendKind()`、`isHardwareAccelerated()`、`viewportRenderer()`、`setPseudocolorLut()`、`setHighlightSaturation()`、`captureRenderedViewport()`、`forceSoftwareBackendForCurrentCanvas()`、`displayDirty_` 原地缓冲区复用；`WorkbenchShell` 构造时提前调用 `d_->window->winId()` 实化顶层句柄，保证 QWindowKit WndProc 在子 OpenGL 控件挂载前绑定至标准栅格窗口。

2026-12-07 / Stage 4 纯 C ABI 动态插件体系升级（仅限 CTStudio 业务层，`WorkbenchKit` 保持零插件耦合）：
- 新增纯 C 稳定 ABI 头（`include/ctstudio_plugin_abi/{ct_plugin_common.h,ct_algorithm_plugin.h,ct_device_plugin.h}`，ABI `v1.0`）：定义 `CtPluginDescriptor`、`ct_plugin_get_descriptor` 入口、`CtPluginHostApi`（日志/取消/进度回调）、`CtAlgorithmPluginV1`（参数 Schema + Gray8/16/Float32 视图执行）及 `CtDetectorPluginV1`（扩展模拟探测器生命周期与零拷贝释放钩子）。
- 新增 Header-Only C++17 SDK（`include/ctstudio_plugin_sdk/PluginSdk.hpp`，零 Qt/OpenCV/CTStudio 内部头文件依赖）及独立工程 `examples/plugins/`（`ct_plugin_algo_gain_offset.dll` 与 `ct_plugin_sim_detector.dll`）。
- 新增无 QWidget 宿主目标 `ct_plugin_host`（`src/plugins/PluginManager.{h,cpp}`）：扫描校验 `manifest.json`（`formatVersion==1`、`x64` 架构、ABI 主次版本、防路径穿越、可选 `hardware.json` `plugins` 白名单与 SHA-256），Windows SEH + C++ 异常双层隔离，提供 `Permission::ManagePlugins`（仅 Admin）启停开关（持久化至 `AppSettings::disabledPluginIds()`，变更标记 `restartRequired()`）。
- 宿主扩展：`ImageFilterRegistry::unregisterAlgorithm`（`src/processing/ImageFilterFramework.h`）、`AcquisitionRuntime` `PluginPolicyOptions` 与 `hardware.json` `plugins` 段原子解析/回滚、`DeviceManager::registerPluginDetector` / `unregisterPluginDetector` / `pluginDetector` / `acquirePluginDetectorFrame`（强制 `FaultLocked` 与 `evaluateRuntimeSafetyGate()` 安全门禁及审计记录），`src/main.cpp` 启动扫描与退出卸载、`SettingsDialog` 新增「插件管理」页签（`plug_connected` 图标）。

2026-12-07 / Stage 5 国际化（`tr()`/Linguist）与 Design System v2.0 八态动作精修：
- `WorkbenchKit` 扩展：`workbench::CommandPlacement` 新增 `pageId`（保持 CT 业务零耦合）；`WorkbenchShell` 新增 `pageIds()`、`setCurrentPageById(const QString &)` 及静态辅助 `workbench::installWorkbenchTranslator(QCoreApplication &, const QString &)`（从内嵌 `workbench_i18n_rcc` 加载 `workbenchkit_*.qm`），Ribbon 统一设置 `setButtonMaximumAspectRatio(2.2)`，默认主题 QSS 外迁至 `workbench/resources/{default_ribbon,default_sysbuttons}.qss`（`workbench_theme_rcc`），彻底清零 `workbench/` 内联 `setStyleSheet()`（状态栏错误改用 `statusState="error"` 动态属性）。
- CTStudio 国际化与稳定路由：新增 `src/i18n/TranslatorLoader.{h,cpp}`（`ct::i18n::normalizeLocale`、`installTranslators`、`activeLocale`，联合挂载 `ct_i18n_rcc` 与 `WorkbenchKit` 翻译器，覆盖 `CtStudio` 与 `CtDynamic` 上下文）、`src/modules/ModuleHelpers.h` 新增 `ct::pages::*` 稳定非翻译页 ID、`src/processing/ImageFilterFramework.h` 新增 `proc::isEnhanceRibbonPage` / `isAdvancedRibbonPage`、`src/main.cpp` 支持 CLI `--lang <locale>` 与稳定 `<pageId>.png` 快照输出、`src/AppSettings.{h,cpp}` 新增 `language` / `setLanguage` 与 `reducedMotion` / `setReducedMotion`。
- Design System v2.0 与动作组件：`design/design-tokens.json` 升级至 `ctstudio-design-tokens/v2`（`version: 2.0.0`，8 态矩阵 + `motion` 时序令牌），新增 `resources/icons/chevron-{up,down}-{light,dark}.svg`、`ThemeManager::motionDurationMs()`、`src/ui/components/UiPrimitives.{h,cpp}` 新增 `SmoothTransitionHelper`（80/120 ms `OutCubic`，`reducedMotion` 零耗时瞬时完成）与 `ColorSwatchButton`、`SafetyStatusBanner` 接入非侵入状态脉冲重绘、`src/` 全面迁移至英文规范 `QCoreApplication::translate` 源码键（零非 `ThemeManager` 内联 `setStyleSheet`）。

2026-12-08 / PR #3 审阅整改安全与稳定性加固（P1 #1–#4，P2 #5–#7 + 二/三轮复审）：
- `UserAuthService` & `OfflineAuthRecovery` / `LoginDialog`：新增 `cancelPendingPasswordChange()`、`pendingPasswordChangeUserId()`、`isStoreAvailable()`、`storeError()`、`provisionRecoveryKey()` 与带故障态+密钥双重校验的 `resetCorruptedStoreForRecovery(reason, recoveryKey)`，以及独立离线命令行入口 `CTStudio --recover-auth-store <path> --recovery-reason <reason>`（均严格拒绝重置健康凭据库、预先校验审计可写性并确保 `.recovery.audit.jsonl` 打开/写入/刷盘成功，若写盘提交后审计失败则明确返回含 `.corrupt.*.bak` 备份路径的部分恢复失败诊断并保持不可用）；首次强制改密仅进入待认证改密态而不提前授予高权限会话（取消/Esc/关闭清除待认证状态），已有但损坏的 `users.json` 保持磁盘原字节并 Fail-Closed；失败次数与锁定时间戳独立单调维护于运行时状态，写入失败或事务回滚不撤销账号锁定。
- `ScanRecipe` & `AcquisitionService` / `RunStore` / `DeviceManager`：`ScanRecipe` 新增 `recipeVersion` 与 `approvedBy`（同步写入冻结 `recipe.json`）；`DeviceManager::setActiveUser(..., bool sessionLocked)` 与 `isSessionLocked()` 同步锁定态；`AcquisitionService` 在 `<projectRoot>/approved_recipes.json` 原子持久化完整已批准配方目录（含完整 `SzDzLinkageTrajectory` 11 字段、审批人与单调版本号），提供 `approvedRecipes()`、`approvedRecipe()`、`defaultApprovedRecipe()`、`approveRecipe()`、`isApprovedRecipeExactMatch()`、`isApprovedCatalogAvailable()`、`approvedCatalogError()`；服务层强制校验已解锁与角色权限（Operator 仅可执行精确匹配的已批准配方，覆盖完整线阵运动/同步误差/轨迹版本字段，锁定会话或损坏配方目录均 Fail-Closed）。
- `PluginManager`：`PluginAlgorithmWrapper` 与 `PluginDetectorAdapter` 新增调用租约计数与 `invalidateAndDrain()` 排空门禁（`unloadAll`/`scanAndLoad` 须关闭新入口并等待所有在途 DLL 调用退出后再执行 `QLibrary::unload()`）。
- `ViewportRenderSettings` / `OpenGLImageViewport` & `DeviceModule`：LRU 显存回收保存并恢复调用方 `QOpenGLContext` 与 `QSurface`；`DeviceModule` 安装全局用户输入事件过滤器，仅真实键鼠/触控/快捷键事件调用 `UserAuthService::notifyActivity()` 续期闲置计时。


## 功能区和设置更新（2026-12-12）

WorkbenchShell::movePage(pageId, index) 按稳定 ID 移动已注册页面。setGroupOption(page, group, action) 绑定已存在分组，调用方维护 QAction 生命周期，失败返回 false。SettingsDialog::openForCommand 按命令定位，onApplied 在设置保存后刷新已打开文档。ct.image.rotate_copy 对静态图像后台创建顺时针 90° 副本，保留像素类型、有效位和像素间距，不复制原图标注。

AppSettings 使用 general/closeActionV1（taskbar、tray、exit）。保留已经保存的三种选择。无 V1 值时，旧值 false 保留退出，true 或未设置时默认关闭到系统托盘。filterDefaultsV1 按算法 ID 存储参数映射，读取以算法定义的键、范围和类型为准。processing/calibrationDirectory 和 frameAverageMode 分别设置校准文件起始目录与离线平均模式。

SettingsDialog::openForGroup(page, group) 按已注册分组打开对应设置页，纯操作组显示该组快捷键。acquisition/uiDefaultsV1 存储采集配方和 AEOS 的界面默认值、按设备组合选择的档案及空闲设备面板刷新偏好。新建面板时读取配方默认值，角色锁定和批准配方约束仍由原流程执行。该配置不参与设备联锁判定。

WorkbenchShell::orderGroups(pageId, titles) 以稳定页面 ID 和当前语言的分组标题调整已有分组，忽略不存在的标题。业务模块负责声明顺序；WorkbenchKit 不包含业务名称。setGroupOption 仍以原始 QAction 作为启动器的默认动作。

2026-12-08 / 第一批桌面交互与视觉精修（`feat/ux-polish-phase1`）：
- `WorkbenchShell`（`WorkbenchKit` 通用扩展）：新增 `setTitleBarRightWidget(QWidget *)` / `titleBarRightWidget()` 与 `installPrewarmWidget(QWidget *)`（支持传 `nullptr` 清除预热组件）；构造期调用 `(void)d_->window->winId()` 提前固化顶层 `RasterSurface` 供 QWindowKit `g_qtWindowProc` 挂载；顶部右侧组件支持通用动态属性 `"compactBanner"`（按滞后阈值切换紧凑态并节流 `LayoutRequest` 重排防抖/防振荡）；关闭 `DisableTabTextEliding` 恢复 Dock 标签右端规范省略号；扩展 `DockKeyboardNavigator` 事件过滤器，按 `:focus-visible` 语义全局维护 `uiKeyboardFocus`（仅 `Tab`/`Backtab`/`Shortcut` 触发键盘焦点框，`MouseButtonPress` 含 `QAbstractItemView::viewport()` 点击均清零）。
- `SafetyStatusBanner` / `DeviceModule` / `UserAuthService` / `Theme QSS`：`SafetyStatusBanner` 接入顶部标题栏右侧（响应 `compactBanner` 自动切换完整/紧凑态，空详情自动收缩，仅 `xray`/`fault` 展开），移除底部状态栏重复的 4 个硬件状态胶囊；`ImageModule::registerWith()` 在主窗体首次 `show()` 前挂载 `1×1` `QOpenGLWidget`（`OpenGLSurfacePrewarm`）避免首图闪现重建；`UserAuthService::checkIdleTimeout()` 改为边沿触发且豁免基础 `Operator` 角色；`styleStopButton()` 改用高辨识度 `error_circle` 图标；`{ribbon,dock,main}.qss` 移除 `SARibbonTabBar:focus` 通栏虚线并将按钮/标签焦点框统一约束于 `[uiKeyboardFocus="true"]`。

2026-12-08 / 第二批界面打磨与 i18n 收口（`feat/ux-polish-phase1`）：
- `DocumentHost` / `WorkbenchShell`（`WorkbenchKit` 通用扩展）：新增 `DocumentHost::setEmptyPlaceholderWidget(QWidget *)` / `emptyPlaceholderWidget()` 与 `WorkbenchShell::setEmptyWorkspaceWidget(QWidget *)` / `emptyWorkspaceWidget()`，监听 `dockAreasAdded`、`dockAreasRemoved`、`stateRestored` 与 `dockAreaViewToggled` 并在 `!manager_->hasOpenDockAreas()` 时展示居中占位引导并隐藏角落 `+` 按钮，拖放及开闭文档/恢复布局生命周期自动切换显隐。
- `ImageModule` / `RibbonBuilder` / `ImageWindowToolbarController`：新增响应式空工作区引导页（#6，`EmptyWorkspaceGuideWidget` 内置无框垂直 `QScrollArea`，依据实际 `DocumentHost` 视口宽度动态收紧边距、隐去次要装饰、自动切换横向/纵向按钮排布并结合 `compactGuide` QSS 与安全省略号兜底，确保窄屏保留左右停靠栏时全部入口按钮无祖先裁切且可直接点击，并在 `~ImageModule()` 清理）；将常用 `ct.display.{wl_hist,auto_wl,invert}` 迁入默认 `page.image` 页签并新增 `ct.display.reset_wl`（#7）；`syncCrosshairControls()` 委托 `updateStatusPresentation()` 按十字焦点栏占用自适应避让防裁切，完成工作区/窗体/面板剩余硬编码中文 i18n 迁移（#8）。
- 2026-12-09 / 测量零闪烁、PBO 流畅渲染、150% HiDPI 图标字体与自审加固：
  - `MetrologyFramework`：`detectEdgesCaliper1D` 改用零拷贝 `sampleBilinear`（含 `std::isfinite` 保护）；`LineToolDescriptor::computeMetrics` 在 `src.empty()` 且自动寻边开启时保留既有 `edgeDetected` / `edgePoint*`。
  - `ImageViewportController` / `OpenGLImageViewport`：`Caliper1D` 直线新建/端点拖拽直接实时亚像素计算，`Steger`/重型统计通过 `interactiveMetrologyTimer_`（45ms）节流；`OpenGLImageViewport` 新增双缓冲流式 `overlayPbos_`（`GL_PIXEL_UNPACK_BUFFER`）上传叠加层并开启全抗锯齿与圆角线帽。
  - `IconManager` / `ThemeManager` / `CTStudio.manifest`：`IconManager` 改用支持 Qt 6.8+ `scaledPixmap` 逻辑尺寸契约与任意 DPR 的 `SvgTintedIconEngine`（`qAddPostRoutine` 清理缓存），`WorkbenchKit::IconProvider` 启用 SVG 抗锯齿；清单声明 `PerMonitorV2` DPI 感知，全局与叠加层字体启用 `PreferNoHinting` + `PreferAntialias | PreferQuality` DirectWrite 平滑渲染。
- 2026-12-09 / PR #5 P1 窄窗安全栏宽度预算与优先级收缩加固：
  - `WorkbenchShell`（`WorkbenchKit`）：`layoutTitleSearch()` 扣除左侧导航/搜索按钮与右侧窗口控制栏后计算严格可用上限并写入通用动态属性 `"titleBarMaxWidth"`，同时将 `bannerW` 硬钳位在 `hardMaxBannerW` 内，防止右端控件溢出主窗体。
  - `SafetyStatusBanner`：新增 `detachRuntime()`（`DeviceModule::~DeviceModule()` 析构安全解绑），响应 `titleBarMaxWidth` / `FontChange` / `LanguageChange`，超出可用宽度时按优先级渐进隐去次要徽标、说明与按钮文字，始终保留 `软件关束 (F12)` 与 `故障复位` 处于可点击区域内。
- 2026-12-08 / 测量叠加层即时刷新修复：`ImageCanvas` 新增 `invalidateOverlay()`（封装 `requestViewportRepaint(false, true)`），`ImageWindow` 测量变更与异步计量完成回调、`ImageCanvas::recomputeAllMeasurements()`、交互手柄/草稿几何更新及主题切换回调统一触发 `invalidateOverlay()` 递增 `overlayRevision_` 并刷新 GPU/软件渲染器，避免仅调用 `QWidget::update()` 导致 OpenGL 叠加纹理不重传。

### PR #4 复核（2026-12-14）

AEOS 启动与取消按代次串行校验，Ready 参数在会话锁内检查。Snapshot.parametersApplied 仅表示当前推荐参数已应用。工艺档案 digest 使用 profileDigest 的规范 JSON 摘要，独立参考文件仍校验原始字节。

### PR #7 复核（2026-12-14）

SettingsStore::remove(moduleId, key) 按原有键段校验删除单项。filterDefaultsV1 只保存偏离内置参数的字段，恢复默认后移除空键。AppSettings::autoRefreshDevicePanels() 返回启动、保存或重置时同步的轻量偏好。

## 原始像素与批量处理

- `ct::io::ImageDataDescriptor` 以不可变共享对象挂在 LoadedCtImage 和 ImageBuffer 上。value(x,y) 读取未标定值，标定值为 value × slope + intercept。坐标从零开始。counts 与 storage 互斥，24 位扩展至四字节。QImage 是兼容视图。ImageBuffer::sourceFormat、sampleOriginal、analysisMat 提供原始类型、读数与分析矩阵。旧 format、readOnlyMatView 仍描述渲染缓冲区。
- `ct::io::ImageCodecRegistry` 提供 extensions、supports、write、readTiff。EncodedImage 的 bytes 按层连续紧排，内部小端。由调用者负责目标文件隔离、提交和验证。
- `ct::proc::BatchProcessingPlan` 版本 1 嵌套原有 recipe JSON。BatchProcessingEngine::run 在非界面线程调用，BatchControl 提供原子暂停、取消与阶段进度。BatchJobReport 区分取消、失败和成功。中断恢复位置只接受用户选取的本地任务目录，不能通过保存的 JSON 注入。
- FileExplorerPanel 的 fileModel 返回 QAbstractItemModel，onBatchRequested 回调传递文件或目录列表。DirectoryModel 仅驻留应用层。ct.batch.convert、crop、process、series、tasks 均打开同一模型无关窗口。WorkbenchKit 与设备层不依赖批量窗口。

详见 [批量处理说明](../NATIVE_BATCH.md)。
