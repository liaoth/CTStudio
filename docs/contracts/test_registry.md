# 测试登记

## 2026-12-26 在线增量重建会话、TX `tau` 偏置与螺旋按层段调度（`feat/online-streaming-recon-tx-offset`）

- 在 `CtReconTest` 中新增 `tests/CtReconStreamingTest.cpp`（6 项端到端与容错测试，`CtRecon` 总计 22 项，离线 21/21 通过 + 1 项可选实机数据跳过），覆盖：
  - `SessionV1FixturesAndStrictIntegrityVerification`：加载两套仓库夹具，验证 4343HE 多模式、防重复暗平场、光学主点/裁剪/COR 残差不重复计入（失配硬拒绝）、TX `flipX` 方向单次应用与独立加密摘要核验；
  - `PartialJsonlOutOfOrderDedupConflictAndIndependentSessions`：验证乱序缺号补齐、重传幂等去重、JSONL 末行半写容错、同投影源上双独立会话 `Processed` 进度隔离、以及同号改 `poseTrusted` 触发 `Conflict`；
  - `OnlineVsOfflineCbctNonUniformSeamMultiTurnBatchSizesAndLowMemory`：验证非均匀实测角度、360° 闭合接缝、540° 跨圈、不同分批大小（11/13/17）与显存受限 Slab 延后补算下，扫描未结束前已有可复用正式累加计算量，且在线 vs 离线相对 L2 `< 1e-4`、相关系数 `> 0.999999`；
  - `TxOffsetPositiveNegativeZeroWithFlipCropAndDriftGuard`：验证 TX 零偏/正偏/负偏 + `flipX` + 裁剪 + COR 残差下 LEAP `tau` 重建精度与在线/离线一致；
  - `HelicalIncrementalSlabSchedulingAdjacentFramesAndDualAxisSync`：验证螺旋固定全程 Z 坐标、`dz - sz` 初始差保留、`kHi + 1` 邻帧就绪按层段在线重建（在线 vs 离线相对 L2 `< 1e-6`）及双轴超差阻断发布；
  - `RestartReplayNoDoubleAccumulationCalibChangeAndAbort`：验证崩溃重启后安全重放零重复累加、`geomCalibVersion` 变更硬拒绝与 `Aborted` 禁止发布正式结果。
- `CtHelicalReconTest` 10 项（9 通过 + 1 实机跳过）零回归；`tools/check-repository.py`（779 文件 / 261 SVG）与 `git diff --check` 0 报错。

## 2026-12-26 统一 CT 重建架构（一期 CBCT + 批量队列 + 二期 Fan-Beam / CL / BHC+iBHC / FS-MAR+NMAR）

- Release 全量构建（MSVC 14.44 + Qt 6.10.2 + ITK 5.4.4 + CUDA 12.4.1 + LLNL/LEAP CUDA，零报错）通过。
- 新增 CTest `CtRecon`（目标 `CtReconTest`，`tests/CtReconTest.cpp`）：**16/16 通过**（含 `CT_CBCT_REAL_DIR` 可选真实锥束数据端到端验证，未设置时自动 `GTEST_SKIP`），完整覆盖：
  - CBCT 360° 全扫 FDK、Parker 短扫、偏置探测器 Half-Fan、CUDA vs CPU 数值一致性与 LEAP `forwardProjectVolume` 正投影闭环；
  - 扇束 `FanBeamFlatCurvedAndSingleSinogram2DClosedLoop`（平面/弧面线阵 + 单张 2D 正弦图读写与重建闭环）；
  - 层析 `LaminographyRotaryPlanarPosesCsvFbpAndOsSartTv`（旋转倾角/平面圆周/`poses.csv` 的 FBP-CL 与 OS-SART+TV 迭代闭环）；
  - 伪影修正 `IntuitiveBhcAutoEstimateDualMaterialAndMetalArtifactReduction`（BHC 预设/强度换算、一键自动评估 BHC、双材料迭代 iBHC、FS-MAR/NMAR 金属条纹抑制与金属芯保真、螺旋 RAR/BHC 与未支持项 `Unavailable` 边界）；
  - 安全与工程底线：参数/伪影变更续传拒绝、1 字节 TIFF 截断检测、暗/亮场缓存失效与维度守卫、Float32/低内存调度与预取窗口联动、多类型/字节序/文件头偏移 RAW、Z-ROI 底部防截断外扩、每项全自动/手动混合批量队列。
- 原有 `CtHelicalRecon`（`tests/CtHelicalReconTest.cpp`，含可选 `CT_HELICAL_REAL_RVCT_DIR` 真实 5 圈螺旋数据）：**10/10 零回归通过**。
- `CtVisual.HelicalReconStudioRendersCleanlyInDarkAndLight`：新增暗/亮伪影页签、扇束暗色与层析 CL 暗色截图并完成视觉核验（0 项 P0 缺陷）。
- `python tools/check-repository.py`（750 文件 / 261 SVG）与 `git diff --check` 均 0 错误通过。

## 2026-12-21 架构整理 PR 2（CtImageCodec 按格式拆分、ImageHistoryStack 归属规整与 ImageModule 瘦身去重）

- Release 全量构建（`out/build/windows-msvc-release`，MSVC 14.44 + Qt 6.11.0，零报错）通过。
- Release 全量 CTest **9/9 通过**：`CtAutoExposure`（49.45 s）、`WorkbenchKit`（1.20 s）、`CtMigration`（19.72 s）、`CtOpcMotion`（113.32 s）、`CtAcquisition`（66.47 s）、`CtImageProcessing`（7.73 s）、`CtImagePipeline`（Windows 原生窗口，28.35 s）、`CtVisual`（Windows 原生窗口，72.49 s）、`CtPluginHost`（2.66 s）。
- `python tools/check-repository.py`（已将 `ImageModuleCloseGuard.cpp` 与 `EmptyWorkspaceGuideWidget.cpp` 纳入零裸中文门禁，664 文件 / 261 SVG）与 `git diff --check` 0 报错。

## 2026-12-21 架构整理 PR 1（永久护栏、DomainTypes 拆分、跨文件去重与 CMake/DLL 解耦）

- Release 全量构建（`out/build/windows-msvc-release`，MSVC 14.44 + Qt 6.11.0，150/150 目标零报错）通过，`CopyRuntimeDlls.cmake` 在构建目录自动补齐 `open62541.dll`、`libcrypto-3-x64.dll`、`libssl-3-x64.dll`。
- Release 全量 CTest **9/9 通过**（无需手动把 `vcpkg/bin` 加入 `PATH`）：`CtAutoExposure`（仅链接 `ct_device_ui`，49.48 s）、`WorkbenchKit`（1.55 s）、`CtMigration`（含新增 `AsyncPanelCommandRejectsStaleQueuedCallbackAcrossRestartAndShutdown` 跨重启/关闭代次隔离回归）、`CtOpcMotion`（113.23 s）、`CtAcquisition`（67.36 s）、`CtImageProcessing`（8.32 s）、`CtImagePipeline`（Windows 原生窗口 52/52，20.11 s）、`CtVisual`（Windows 原生窗口 21/21，72.50 s）、`CtPluginHost`（解耦 `ct_image_core`，2.84 s）。
- `python tools/check-repository.py`（含新增无 Widget 边界与 `WorkbenchKit` 零 `ct::` 泄漏自动门禁，654 文件 / 261 SVG）与 `git diff --check` 0 报错。

## 2026-12-20 全量审计 25 项闭环与双配置离线验收

- Release 全量构建（`out/build/windows-msvc-release`）与 CTest **9/9 通过**：`CtAutoExposure`（27/27，新增 `AuditRegressionDetectorImageRoiValidationRoleGuardAndInvalidLabel`）、`WorkbenchKit`、`CtMigration`、`CtOpcMotion`（44/44，新增 `AuditRegressionJogInterlockDropAndCancelledMoveStop` 与 `DisconnectDiagnosticsCapturePreCloseStateAndMarkUnavailableWithoutClient`；PR #10 R15/R16 已为 `OpcMotionTls.SecureChannelRenewalSurvivesDelayWithoutReplacingSession` 补齐 `open62541` 服务端通道/会话通知与错误诊断记录，改为以首个可观测 `SecureChannel` 续期事件同步注入 `650 ms` 延迟并保留原 `2000 ms` 令牌寿命、持续 `Connected`、代次不变与零读超时断言，同时在 `connectionFailed()` 销毁 `client` 前捕获通道/会话/连接状态并在无客户端时显式记录 `unavailable`）、`CtAcquisition`（97/97 离线通过 / 2 项实机跳过，新增 `AuditRegressionRealCalibrationGateDisconnectTruthEStopAndSimMotion`、`T07` Offset/Gain 分离断言，以及 PR #10 一至十四轮审阅回归 `Pr10Review_P0_1_F12EmergencyStopDoesNotBlockOnDetectorStopAndAvoidsDuplicateStop`、`Pr10Review_P0_2_ConcurrentEmergencyStopCoalescesResultForFailureAndSuccess`、`Pr10Review_P0_3_MotionPlcDisconnectNeverConfirmsAxesStopped`、`Pr10Review_P0_4_AndLegacyMainExit_HardwareStopsBeforeSaveQueueAndBlocksUnsafeExit`、`Pr10Review_P1_1_ImageSaveServiceDynamicMemoryReserve`、`Pr10Review_P1_2_SourceStatusPillRejectsUnknownAndStaleTelemetry`、`Pr10ReviewR2_P0_1_UnsavedDocumentDialogHungDoesNotDelaySafetyStop`、`Pr10ReviewR2_P0_2_ImmediateCancelKeepsGateAndResponsiveRetryHandlesSuccessAndFailure`、`Pr10ReviewR2_P1_1_DiscardOnExitCommittedOnceOnlyAfterConfirmedStop`、`Pr10ReviewR3_P0_FailureAlertFiresImmediatelyDuringOpenPromptAndInvalidatesStaleCallback`、`Pr10ReviewR3_P1_ActiveCaptureWorkerTimeoutBlocksExitUntilReleasedAndCleansOnce`、`Pr10ReviewR3_P1_UnsavedExitPromptTextMatchesSafeStopPolicyInZhAndEn`、`Pr10ReviewR4_BeamOffFailureWithStuckAcquisitionWorkerAlertsImmediatelyWithoutDuplicate`、`Pr10ReviewR5_P1_FirstStopFailureAlertsBeforeHungSecondXRayOffRetry`、`Pr10ReviewR5_P1_ImmediateRetryAfterEarlyAlertIsolatesGenerationAndIgnoresStaleFailure`、`Pr10ReviewR6_P0_MultiDeviceFailureReportsBothBeamOffAndPlcDisconnectWithoutFalseConfirmed`、`Pr10ReviewR6_P1_NewGenerationFinishingBeforeOldWorkerDefersExitUntilDrain`、`Pr10ReviewR7_P1_DeferredExitRePrechecksNewUnsavedDocumentAndAllowsCancel`、`Pr10ReviewR8_P1_AsyncImageDuringSaveDrainAndNewSaveSubmissionTriggerRePrecheck`、`Pr10ReviewR9_P0_SwitchBarrierRejectsResumeAndBlocksOldTaskBeamOn`、`Pr10ReviewR9_P0_NormalSwitchNoFalseFaultLockAndRealHazardsDetectedDuringSwitch`、`Pr10ReviewR10_P0_RevocationAfterPrecheckBlocksBeamOnAndAllowsIndependentStop`、`Pr10ReviewR10_P1_ConcurrentSwitchAbortAndEmergencyStopPreservesFaultReasonAndLock`、`Pr10ReviewR11_P0_EmergencyOffCancelsQueuedS300XRayOnBeforeBackendExecution`、`Pr10ReviewR12_S600_UrgentOffCancelsQueuedAndInFlightXRayOnSingleSettlement`、`Pr10ReviewR13_P2_S600DisconnectOrderAndDelayedAsyncScopeSafety`）、`CtImageProcessing`、`CtImagePipeline`、`CtVisual`、`CtPluginHost`。
- Debug 全量构建（`out/build/windows-msvc-debug`）与核心 CTest **8/8 通过**（`-E CtVisual`，984.07 s）。
- 独立设备库契约测试：`xrayworx` **3/3 通过**（`xrayworx.core` 含 N4/N5 `testCancelMaintenanceFallbackAndStaleCarryover` — 已让 `Source::query()` 与 `tick()` 共用 `normalizeTelemetryFreshness()` 并用屏障确定性验证过期清除 `fresh`/`xrayActualOn` 及恢复 — 与 R11 `testUrgentOffCancelsQueuedXRayOnBeforeBackendExecution`、`xrayworx.qt`、`xrayworx.com_contract`）；`varex4343he` **3/3 通过**（`varex.core`、`varex.qt`、`varex.sdk_contract`）。
- 视觉与多语言验收：`CTStudio.exe --ui-snapshot` `zh_CN` 26/26、`en_US` 26/26 退出 0，34 张关键截图（含深/浅色只读 S300/4343HE Tab 0 与 `@R_PILL` 状态胶囊）通过视觉审查。
- 统一安装部署（`E:\CTStudio-Dev\apps\CTStudio`）：`CTStudio.exe` SHA256 与构建产物一致，安装版离线冒烟通过。
- 未覆盖范围：跨屏混合 DPI、Debug `CtVisual`、历史未迁移的 `FilterParameterDialog` / `SettingsDialog` 诊断卡片英文翻译及全部真实硬件/PLC/COM/出束现场验收。完整闭环台账见 [CODE_AUDIT_2026-12-20.md](../CODE_AUDIT_2026-12-20.md)。

## 2026-12-18 SZ/DZ 同步状态保持

CtOpcMotionTest 的 PreservesGearOnStopDisconnectAndExitAndConfirmsWithoutWriting 统计 GearStart 写入并验证重连确认。ExistingGearButtonAndFeedbackDiagnostics 覆盖权限、已有同步与反馈错误显示。均使用回环模拟 PLC。


## 2026-12-18 D4343 方向与选区

CtAcquisitionTest 的 DetectorImage* 校验 16 组变换、非方形、行跨度、配置隔离、单帧、录制、DR 像素及 CT 几何。CtAutoExposureTest 的 DetectorImagePageRoiAndExposureReference 覆盖鼠标与数值框选、应用和重置、参考帧及测光。CtImagePipelineTest 的 DetectorImageCalibratesFullFrameBeforeCropping 覆盖全幅暗场校正和像素位置。--ui-snapshot 增加 detector-image.png。

## 2026-12-18 面阵接收与停止采集

CtAcquisitionTest 覆盖 D4343QueueUsesNative16BitFrameSize、LiveStopDoesNotWaitForSlowSourceBeforeStoppingDetector、LiveRecordingOverflowAndGapPreserveContiguousFiles、LiveRecordingTransitionsPreserveFrameSequence、LivePreview100StartStopCycles。T17 继续验证显式两帧无损队列的第三帧失败。独立 varex.core 测试溢出恢复、录制边界与断线后首错。varex.sdk_contract 使用 FakeVcp 验证独立 SDK 预算与原始错误码。模拟延迟只作用于模拟源确认 future。

## 2026-12-18 SZ/DZ 同步

CtOpcMotionTest 中 SynchronizationUsesGearStartWithoutVIsolation 模拟 V1/V2 的 IO 无效且 V2 已耦合，检查同步建立、DZ 跟随、DZ 单动阻止、解除及 V 组开关和抱闸零写入。SyncRequiresHealthyZGearAndRejectsExternalOwnership 覆盖 Z 组故障与外部接管拒绝。FilterWheel14SlotsCtInitAndLiveAcquisitionManualMotion 验证同样反馈下 CT 初始化先解同步。

StatusStripShowsUnknownInsteadOfCachedGreen 与 DelayedReadDoesNotDisconnectSessionAndStaleFeedbackIsUnknown 验证 2500 ms 窗口内和过期后的质量。PlcSafetyBridgesIntoISafetyMonitorAndTripsXRayGate 验证空闲开门禁止同步、关门免复位、开门中急停锁存和关门后独立联锁异常。


## 2026-12-17 使用说明书

- `CTStudio.exe --ui-snapshot out/acceptance/user-manual-20261217-final2 --software-render --lang zh_CN --no-restore` 退出 0，报告 28 项全部通过（原 21 项 + 使用说明书 7 项：`settings-user-manual-entry`、`settings-manual-button`、`user-manual`、`user-manual-navigation`、`user-manual-search`、`user-manual-dark-theme`、`user-manual-compact`）。覆盖设置对话框按钮实际打开说明书、Ribbon 命令打开、章节数 ≥20、锚点导航、搜索选择“校准”、打开期间切换深色主题、900×600 紧凑截图。
- `CtMigration` CTest 1/1 通过（59.81 秒）。本轮未重跑完整 CTest 矩阵、Debug 构建与真实设备测试；说明书功能只使用模拟环境与软件渲染，未连接真实设备。
- 视觉审阅截图位于 `out/acceptance/user-manual-20261217-final2/`（`user-manual.png`、`user-manual-dark.png`、`user-manual-compact.png`、`settings-user-manual-entry.png`、`page.settings.png`）；生成物不进入 Git。紧凑窗口正文允许水平滚动；浅色/深色/紧凑实际查看，Cool Breeze 与高对比度未单独截图。

## 2026-12-17 异步保存验收

CtAcquisitionTest 使用 --gtest_filter=CtAcquisition.SaveQueue*。覆盖容量与明确放弃、录制冲突重定向、步进 CT 缓存暂停与手动继续、失败保留、双写入线程阻塞时连续采集和十万条虚拟列表。CTSTUDIO_VISUAL_OUT 指向已存在的验收目录以保留列表截图。CTStudio --ui-snapshot 增加保存队列。


2026-12-17 采集存储与标定

- CtAcquisitionTest 新增 CaptureFormatsGeometryAndRecording、ExportGroupedDrAndVgAcrossZero、RecoverCompletedExportChecksIndependentGroupMeans。覆盖六种编码、非对称合并、限长队列、独立组平均、文件冲突后恢复、损坏分块拒绝及跨零投影序列。
- CtOpcMotionTest 的 TrAndLinearSpeedLimitsHaveIndependentUnitsAndMinimum 验证 TR 上限 40，FilterWheel14SlotsCtInitAndLiveAcquisitionManualMotion 增加 SZ/DZ 同步后拒绝 TX 和先解除再初始化验证。

2026-12-17 合并后设备恢复与预览

- `CtAcquisitionTest` 新增 `RecoverCalibrationDisconnectWithoutClearingFaultLatch`、`LivePreviewIgnoresFiniteCountAndStopsCleanly`、`LivePreviewStopsDuringPreparationAndCanRestart` 和 `ManualSzDzFollowsOffsetUntilReleased`。模拟设备验证校正中断、锁定重连、重复启动与停止、连续帧计数和同步偏移。
- `CtOpcMotionTest` 用本地服务验证解除同步后立即清除控制权和耦合反馈。界面使用 Windows 原生平台串行运行 `CtVisualTest`。

快速松开补测：`ReleasedJogIntentCannotStartLateOrAfterParameterWrite` 验证提交前取消时零写入，以及速度参数已写入后取消时无方向启动边沿。

2026-12-17：CtOpcMotion 增加原生点动所选速度、无 GUI 心跳、相对 12 单位、延迟／同会话超时恢复、断线按钮释放与重连零写入、离线 Stop 不重放、独立 TR 速度上下限，以及短生命周期加密通道续期测试。Dock 覆盖四主题和窄尺寸固定停止按钮。Qt6::Test 仅用于此测试目标的鼠标交互；全部使用本地模拟 PLC，不执行现场运动。验证数量见 [本轮记录](../OPCUA_MOTION_REWORK_2026-12-17.md)。本轮新增 28 条中英文翻译，既有登记保留。

2026-12-16 速度／角度调整：`CtOpcMotion` 新增 `LinearSpeedCeiling25PreservesRotarySpeedAndRejectsExcess`、`TrModuloPreservesAccumulatedTurnsAndTakesShortestPathAcrossZero`、`TrFullRotationIsExplicitAndInvalidModuloTargetsNeverWrite`、`ManualTrModuloBudgetAllowsMovesLongerThanTenSeconds`，覆盖 25 mm/s 边界、角速度隔离、多圈及负累计角度的跨零最短路径、360=0、未确认范围保护、非法输入零写入及超过原 10 秒默认值的定位完成。现有面板用例检查 296.39° 单圈显示、0…360° 目标范围、直线／角轴速度上限切换及 DeviceManager 工程师权限；配置用例检查新布尔字段与超过 25 的原子拒绝。

2026-12-16：新增 CTest `CtOpcMotion`，目标 `CtOpcMotionTest`（CtOpcMotionTest.cpp / CtOpcMotionTlsTest.cpp，串行 Qt，180秒）。本地回环 PLC 契约服务覆盖十轴读写映射、启动参数回读、限位与就绪、故障、过期、部分写失败、停止抢占、门变化、点动有界段与意图过期、SZ/DZ与V组隔离；独立TLS服务验证加密匿名／Windows凭据登录、错误证书和错误账户拒绝。UI浅／深主题截图位于外部验收目录，不进入Git；这些不等于真机全轴验收。

新增运动、PLC 顶部状态与状态条文字使用 CtStudio 翻译上下文，中英文目录各登记 64 条；仓库检查继续禁止已迁移界面的裸中文 QStringLiteral。现场只读观察工具可用 `--read-only --observe-seconds 60` 检查所有手动轴与关键 PLC 信号质量，失败记录原生 OPC 状态码；不会因此开启控制。

2026-12-16 本机高 DPI 适配：`CrossCodePageUnicodePathsAndLiveRgbPreviewResize` 的预览尺寸断言使用 `QImage::deviceIndependentSize()` 比较逻辑像素，避免 Windows 150% 等缩放下把 `grab()` 的物理像素误判为控件尺寸错误；测试入口与用例数量不变。

2026-12-08 AEOS 主线集成：新增 `Aeos.RequiresUnlockedEngineerAndKeepsStopAvailable`，验证操作员/锁屏控制拒绝、UI 权限状态、取消不受权限限制、准备中失权后的关束与租约释放。`CtAutoExposureTest` 链接现行应用模块并使用内嵌 SVG；正式测试程序和用例数以本次实际输出为准，不能沿用 2026-12-03 的数量。

AEOS 复审（2026-12-03，已闭环归档）增加 AeosReview 测试组：非单调局部质量/小暗块/非有限帧/位深、外推误排除、Ready 两侧取消竞态、写盘恢复、非标准异常、组合切回、模式改回、复核预算耗尽后的旧标记。原闭环补充应用后真正 Completed、标定范围拒绝外推与自动 pilot/verification 证据检查。实际数量以当前测试输出为准。

AEOS UI 闭环补充“源应用结束后档案被替换”的配方交接检查。CtAcquisition.T21 保留 FaultLocked 先锁止的断言，随后有界等待两源实际 OFF，不把状态锁当成异步停机回执。

新增 `CtAutoExposureTest` / CTest `CtAutoExposure`（串行 Qt，240 秒），覆盖联合搜索对穷举、ROI/原始帧、档案标定/输入边界、双模式模拟闭环、追加位置、配置失效、安全停止及运行截图。证据与限制见 [AEOS](../AEOS_IMPLEMENTATION.md)，不代表真机质量验收。

| 入口 | 位置 | 范围 |
| --- | --- | --- |
| WorkbenchKit | tests/WorkbenchKitTest.cpp | 通用注册、设置并发与隔离、文档/布局、异步关闭与布局替换预审（含守卫自毁/丢弃回调不死锁、空默认布局保护与真实浮动窗关闭预审）、同步 `Logging::removeSink` 并发压力、命令注册表保留键锁定/冲突/前缀检测及跨页与浮窗快捷键作用域、安装契约相关行为 |
| CtMigration | tests/CtMigrationTest.cpp | 应用组装、图像状态、导出、主题、设置取消及缓存、`.raw` 参数布局恢复与 `Ctrl+S` 跳过未保存瞬态窗及打开失败保留原图（P1-23）、跨 8 页 Ribbon 与 ADS 浮动工具/浮动图像窗口的真实 Qt 快捷键触发矩阵（含禁用态/模态框/`QLineEdit` 保护）与 `SettingsDialog` 冲突阻断/保留 `Ctrl+S` 契约/配置加载清洗 |
| CtAcquisition | tests/CtAcquisitionTest.cpp | 模拟采集/安全/组合/写盘/部署配置，及全项目审查修复回归 `T27`（R01/R02/R03/R04/R05/R09/R11/R12 与 P1-04/05/08/09/13），T编号以源码为准 |
| CtImageProcessing | tests/CtImageProcessingTest.cpp + tests/CtBatchAndCodecTest.cpp | 16位校准/坏点/多帧平均、增强/形态学/散射/FFT陷波（含奇数及奇偶混合尺寸完整循环移位）、窗宽直方图/剖面/CNR、双层预设配方（含 R10 写盘失败内存保持）、HDR/拼接、ITK反卷积与2D配准（含 P1-18 取消令牌）、`Float32` + `NaN`/`±Inf` 安全（P1-19）、9个可停靠工作台工具面板、无损 Baseline TIFF 编解码与自定义 RAW 文件头智能尺寸猜测、统一进度取消/十字焦点/自定义快捷键回归、亚像素测量（含未标定禁止虚构 µm 回归）、5 项图像处理设置消费路径与取消回滚验证；原生 9 类型/编解码/批处理/CUDA/高吞吐与 Unicode 专项测试独立拆分至 `tests/CtBatchAndCodecTest.cpp`（共用同一 CTest 入口，51 项完整保留） |
| CtImagePipeline | tests/CtImagePipelineTest.cpp | 任务取消/换图/撤销/关闭/ID重用/多文档每文档唯一pending/异常隔离/异步退出、`ImageBuffer` 外部owner零拷贝与Scratch池生产复用、`ImageDocument` 脏状态与去重历史、实时流冻结快照（含取消指向快照实际 JobHandle 及不可中断算子拒绝提交）、无损 `.tif` 保存+原图对比防覆盖与换图来源代次校验（I01）、损坏 TIFF 32位偏移回绕/截断/边界及隔离子进程无崩溃回归（I02）、TIFF 灰度极性（WhiteIsZero/BlackIsZero）与方向 1–8 大小端对齐 Qt 回归（I05）、显示图导出缓存显示映射版本校验含反相/Gamma（I03）、文档关闭中途滤波/排队任务全局进度即时清零（I07）、关闭预审并发修改/批量重验/提示框嵌套循环竞态与干净实时流持续刷新放行（F1）、延迟实时回调防覆盖、有界输入与1槽输出邮箱背压及接收端重绑定跨epoch隔离（F2）、独立显示映射与自动窗版本防回写、4K×8ROI非阻塞提交/撤销/边缘参数与迟到分析拒绝、线程上限与并行参考误差、以及 `P0_P1_CodecSecurityLivePipelineAndRuntimeConcurrencyRegressions`（NIfTI/RAW 溢出、`.mhd` 路径穿越/UNC、TIFF 预分配炸弹、`LivePreviewPipeline` 析构安全与 8-bit 过滤、多线程 `reportProgress` 与注销竞态）及修复后的交互抢占顺序断言 |
| CtVisual | tests/visual/VisualRegressionTest.cpp | 实际Qt渲染、八页Ribbon、主题与令牌、浅色停靠箭头与高对比度深色勾选图标/Shell 同步（P1-25）、尺寸、6个处理/分析浮窗（明/暗主题）、`UnsavedDocumentsDialog` 与脏状态 `*`/冻结快照标签页（100%/150% DPI）、键盘/菜单/自动隐藏、统一外围焦点 |
| varex.* | devices/varex4343he/tests | 独立 `varex.core`、`varex.qt` 及有 SDK 时 `varex.sdk_contract` FakeVcp 调用契约 |
| xrayworx.* | devices/xrayworx/tests | 独立 `xrayworx.core`、`xrayworx.qt` 及有 TLB 时 `xrayworx.com_contract` FakeComServer 契约（含 P1-06 紧急关束抢占与 P1-07 维护态回归） |

根CTest不自动运行被根工程禁用的设备库测试。设备库必须另行configure/build/ctest；SDK缺失导致未生成契约测试要记为未覆盖，不能称SDK测试全通过。Qt桌面测试串行；隔离QStandardPaths和项目目录，预览可降帧，正式数据错误必须可见。

CtVisual 完整主题/窗口矩阵超时预算为 300 秒：2026-12-01 Debug 实测在完成六项后触及原 180 秒总时限，故保留原断言、用例与截图检查，仅调整整组执行预算；原始超时和复验结果见[项目现状中的历史验证](../PROJECT_STATUS.md#历史验证与文档精简)，不把超时改写成首次通过。

最新数量和时长看实际CTest/GoogleTest输出；不得把69等历史数量写成固定验收门槛。UI专项证据见UI_DESIGN_ACCEPTANCE与本机out/acceptance；主程序验收不等于硬件验收。

2026-12-02 补充 `CtImagePipeline.FilterPreviewPreservesDocumentAndApplyCommitsExactlyOnce`、`FilterPreviewDebounceIsInvalidatedByTargetHideCloseAndReplacement`、`FilterPreviewRejectsLateUninterruptibleResultsAndRestoresDisplay`：验证预览像素/历史/脏状态/来源隔离、固定输入、多次调参和正式执行一次、撤销/重做、未超时即执行、防抖期间切换目标/隐藏/关闭/换图/禁用，以及忽略取消的迟到结果和原显示恢复。`CTSTUDIO_PREVIEW_CAPTURE_DIR` 可指定该用例的真实 Qt 运行截图输出目录（不提交生成物）。

2026-12-03 / `46fa92cc` 后续四项修复新增六项回归：

- `CtAcquisition.SafetyCallbackTeardownWaitsForInflightAndAllowsSelfUnsubscribe`：受控在途联锁事件期间析构 DeviceManager，验证解除注册等待且 snapshot/自行解除注册可重入；不连接硬件。
- `CtAcquisition.SafetyCallbackDrainsRetiredSlotsAcrossRepeatedAndSelfUnsubscribe`：验证旧回调自解除注册或被前一次替换移出当前槽后，后续第二次解除注册/析构仍同步等待该在途回调退出而不提前返回。
- `CtAcquisition.SafetyCallbackCrossThreadSelfUnsubscribeDoesNotDeadlock`：验证旧回调安装新回调后两者在各自线程同时自解除注册绝不 AB-BA 死锁，且外部第三线程析构仍同步等待双回调退出。
- `CtImageProcessing.CalibrationReferencesMergeBothOrdersWithoutMutatingOldSnapshots`：暗/平场两种提交顺序、真实并发合并、增益数值和旧快照不变性。
- `CtImageProcessing.CalibrationReferenceRejectsSupersededCancelledClearAndImport`：同类请求被更新、取消、清空、导入以及旧版本坏点结果拒绝。
- `CtImageProcessing.CalibrationDialogQueuedReferencesPreserveEachOtherAndRespectReplacement`：真实面板按钮排队合成两类参考、清空/导入后不回写旧值；`CTSTUDIO_CALIB_CAPTURE_DIR` 可指定测试截图目录。
- `CtImageProcessing.CalibrationDefectUpdatesPreserveReferencesAndQueuedDarkSynthesis`：验证 BPM 导入与自动检测按坏点分量独立合并，不丢弃新暗/平场且不递增 epoch 取消较晚发起的暗场合成（覆盖工作区 API 与真实面板排队组合）。
- `CtImageProcessing.CalibrationCancelOldTaskHandlePreservesQueuedNewDarkTask`：验证 `ImageProcessingRuntime::cancelJob(JobHandle)` 与真实 `CalibrationDialog` 取消旧胶囊时仅取消对应句柄，不误伤同 `coalesceKey` 的较新排队暗场任务。
- `CtImageProcessing.CancelJobNeverDropsCompletionUnderDispatchRace`：验证 `cancelJob(JobHandle)` 在 80 轮调度临界竞态与直接 `handle.cancel()` 绕过路径下均严格投递 1 次 canceled 完成回调，绝不漏发或卡住进度胶囊。
- `CtImagePipeline.MetaImageRelativeAndAbsolutePathsMatchWithoutAllowingTraversal`：合法相对/绝对路径一致，继续拒绝 `..`、盘符、UNC 与 ADS 数据路径。
- `WorkbenchKitTest.UnicodeLogDirectoryWritesAndRotatesAtTheExpectedPath`：独立子进程在多级中文目录写入与轮转，避免日志 singleton 的初始化顺序影响结果（并在 `RemediationCloseGuardLoggingAndSettingsConcurrency` 中覆盖 `removeSink` 自移除后的二次解除等待）。

2026-12-03 / Stage 1 新增三项回归：

- `WorkbenchKitTest.TopBannerSlotMountsReplacesAndClearsWithoutBreakingLayout`：验证 `WorkbenchShell::setTopBannerWidget` 挂载、替换（旧部件清理）、清空、以及配合文档水平分屏与 `toggleDocumentFocus()` 时顶部横幅与多区域布局均保持完整。
- `CtAcquisitionTest.SafetyStatusBannerReflectsIdleXRayFaultAndAsyncRecovery`：验证 `SafetyStatusBanner` 在模拟采集下准确反映 `idle` / `xray` / `fault` 状态转换、高对比身份/联锁/千伏微安/操作员徽标、`故障复位` 按故障显隐以及异步 `软件关束 (F12)` 与异步故障复位恢复路径（不连真机、不出束）。
- `VisualRegressionTest.SafetyStatusBannerStatesAndThemes`（含 `bannerWarnBg` 令牌校验）：校验 `design/design-tokens.json` 四套主题均定义 `bannerWarnBg`，并渲染深色出束、浅色出束与深色故障锁定的独立像素截图以供人工与视觉审查。
- Stage 2 新增自动化验证：
  - `WorkbenchKitTest.LoggingCrossThreadDualSinkSelfAndCrossRemovalDoesNotDeadlock`：验证双 sink 并发日志期间互相移除/自移除与外部线程注销不发生 AB-BA 死锁或 UAF。
  - `CtAcquisitionTest.RbacAuthLockoutAuditBindingAndPrivilegeEnforcement`：验证 PBKDF2 散列与默认账户懒种子、`admin` 首次改密、900 s 闲置锁屏、5 次失败防暴力锁定（300 s 恢复）、最后活跃 Admin 保护、`DeviceManager` 对 Operator 越权调参/运动/切换的硬拒绝与 `actorUserId` 审计绑定，以及软件关束/停轴无条件放行。
  - `CtAcquisitionTest.DiagnosticBundleExportsRedactedArchiveWithoutCredentialsOrRawImages`：验证 `exportDiagnosticBundle` + `inspectZipArchive` 导出标准 ZLIB `.zip` 离线诊断包，对口令/Token/`<USER_HOME>` 脱敏且强制排除 `users.json`、`.raw` 与 `.tif`。
  - `CtVisual.CuratedFluentIconsAndRbacDialogsRenderCleanly`：验证全部已注册 `ct.*` 命令均从 `:/icons/fluent` `.rcc` 解析非空 Fluent 图标，并渲染 `LoginDialog`（`login-dialog-dark.png`）与 `SettingsDialog` RBAC 管理页（`settings-rbac-dark.png`）。
- Stage 3 新增自动化验证（`tests/CtImagePipelineTest.cpp`）：
  - `CtImagePipeline.ViewportGpuAndSoftwareRenderParityWithinOneLevel`：验证 `Gray8` / `Gray16` / `Float32` 与 default / narrow-gamma-invert / `HotIron` LUT 组合下 OpenGL 3.3 Core 与 `SoftwareImageViewport` 像素一致（最大差异 $\le 1/255$），且连续调节 W/L/LUT 时源纹理不发生额外重传。遍历中心行有效区域的每个像素，在原始比例和额外 125% 图像缩放下检查非线性映射与伪彩色。GoogleTest XML 记录渲染器及各组合的最大通道差。单独以 QT_SCALE_FACTOR=1、1.25、1.5、1.75、2 运行可复核不同设备缩放。
  - `CtImagePipeline.ViewportAdsFloatDockStressPreservesPixelsAndRecoversContext`：验证 `WorkbenchShell` + ADS 对浮动/停靠反复切换 5 轮时保留源图像与测量状态、重建 GL 上下文后渲染一致，并可手动无缝降级至 CPU 软件后端。
  - `CtImagePipeline.ViewportHighRes3072WindowLevelAndLivePreviewBenchmark`：对 `3072×3072 Mono16` 执行 60 帧连续 W/L 拖拽与 30 帧实时帧上传渲染，输出性能报告 `benchmark_report.md`。
- Stage 4 新增自动化验证（`tests/CtPluginHostTest.cpp` + `CtVisual` 扩展）：
  - `CtPluginHost.AlgorithmPluginLoadsExecutesCancelsAndIsolatesFaults`：验证外部纯 C ABI 算法 DLL 加载至 `ImageFilterRegistry`、16-bit 线性增益计算精度、协同取消中断，以及 `simulate_fault` 触发 Windows SEH 异常被隔离标记为 `Faulted` 而不崩溃宿主。
  - `CtPluginHost.DetectorPluginBridgesToDeviceManagerAndObeysInterlockGate`：验证外部探测器 DLL 挂载至 `DeviceManager`、安全联锁正常时采集 256×192 `Mono16` 体模帧，门锁打开触发联锁后硬拒绝采帧。
  - `CtPluginHost.SecurityRejectsAbiMismatchCorruptDllBadSha256AndUnlistedPlugin`：验证真实不兼容主 ABI DLL（`RejectedAbiMismatch`）、损坏非 PE DLL（`LoadFailed`）、路径穿越（`RejectedSignature`）、SHA-256 失配及白名单外插件（`BlockedByAllowlist`）全部安全拦截。
  - `CtPluginHost.RbacGatesPluginEnableDisableToAdminOnlyAndPersistsRestartFlag`：验证 Operator/Engineer 越权启停被拒绝并记入 RBAC 审计，Admin 禁用后持久化 `disabledPluginIds()`、标记 `restartRequired()` 且重扫不加载。
  - `CtPluginHost.HardwareConfigParsesPluginsBlockAndRollsBackOnError`：验证 `hardware.json` `plugins` 白名单/SHA-256/目录字段严格校验与异常输入原子回滚。
  - `CtVisual.CuratedFluentIconsAndRbacDialogsRenderCleanly`（扩展）：加载示例算法/探测器插件并输出 `settings-plugins-admin-dark.png` 与 `settings-plugins-operator-dark.png`。
- Stage 5 新增自动化验证（`WorkbenchKitTest` + `CtVisual` + `CtMigration` 适配 + `tools/check-repository.py`）：
  - `WorkbenchKitTest.StablePageIdsAndTranslatorSwitch`：验证独立应用安装 `WorkbenchKit` `zh_CN`/`en_US` 翻译器与稳定 `pageId` 切换（`pageIds()` / `setCurrentPageById()`），不受本地化展示标题变化影响。
  - `CtVisual.TokensV2SchemaAndZeroUnsubstitutedPlaceholders`：校验 `design/design-tokens.json` `ctstudio-design-tokens/v2`（`2.0.0`）`motion` 与 8 态完整键集合，并断言 4 套主题编译后的 `main` / `dock` / `ribbon` QSS 不含任何未替换 `@TOKEN` 占位符。
  - `CtVisual.EightStateWidgetGalleryZeroJitterAllFourThemes`：在 Light / Dark / Cool Breeze / High Contrast 4 套主题渲染 Normal / Hover / Pressed / Focus / Checked / ReadOnly / Error（`validationState="error"`） / Disabled 全 8 态控件画廊（`gallery-8state-*.png`），断言切换状态期间按钮、输入框与标签栏几何尺寸严格零跳动。
  - `CtVisual.BilingualRibbonAndStablePageIds`：分别以 `zh_CN` 与 `en_US` 加载双翻译器，验证 8 页 Ribbon 稳定 `pageId` 一致性及中英文双语界面输出（`ribbon-{zh_CN,en_US}-device.png`、`login-en.png`、`settings-en-appearance.png`）。
  - `CtVisual.ReducedMotionSnapsImmediately`：验证开启 `AppSettings::reducedMotion(true)` 后 `ThemeManager::motionDurationMs()` 归零且 `SmoothTransitionHelper` 同步瞬时到位。
  - `CtMigration` 状态栏错误契约更新与 `tools/check-repository.py`（566 文件 / 15 个已迁移 UI 文件裸中文检查 + 4 套 `.ts` XML 解析 + `lrelease` 540/540 完成验证）。
- PR #3 审阅整改新增专项回归测试（`CtAcquisitionTest` + `CtPluginHostTest` + `CtImagePipelineTest`）：
  - `CtAcquisitionTest.AdminFirstLoginCancelMustNotGrantPrivilege`：验证默认 `admin/admin` 触发强制改密时未提前授予高权限、取消/拒绝后清零待认证状态且 `ManagePlugins`/`setSourceParameters` 均被拒绝，完成改密后正常授权。
  - `CtAcquisitionTest.OperatorRecipeRbacAndLockedSessionEnforcement`：验证操作员提交篡改管电压/电流或伪造 `approvedBy` 配方被服务层 `PermissionDenied` 拒绝、可执行精确匹配已批准 v1/v2 配方、工程师批准新版本配方，以及锁定会话禁止启动任务且保留关束例外。
  - `CtAcquisitionTest.CorruptedCredentialStoreFailsClosedWithoutOverwritingDisk`：验证已有损坏 `users.json` 保持磁盘原字节不被覆盖并拒绝认证，健康库及错误/空密钥恢复请求均被拒绝，仅 Admin 预置恢复密钥验证或独立离线维护恢复流程（均拒绝健康库）生成 `.corrupt.*.bak` 与 `.recovery.audit.jsonl` 后恢复。
  - `CtAcquisitionTest.PersistenceFailureRollsBackCredentialsPolicyAndSessionState`：注入目录冲突导致 `QSaveFile` 保存失败时，验证旧密码/原角色/原策略与运行时会话保持完全一致。
  - `CtAcquisitionTest.UserInputEventsRenewIdleTimeoutWhileBackgroundPollingDoesNot`：集成验证真实按键事件续期闲置计时（901s 未锁），仅后台遥测轮询无用户输入至超时后锁定降权至 `Operator`。
  - `CtAcquisitionTest.OperatorMustNotChangeApprovedLineMotion`：验证 Operator 复制已批准 `P300_LINE/LineDR` 配方并独立修改 `velocityMmPerSec`、`accelerationMmPerSec2`、`maxSyncErrorMm` 与 `trajectoryVersion` 后均被 `isApprovedRecipeExactMatch` 与 `startRun` 拒绝（`PermissionDenied`）。
  - `CtAcquisitionTest.CredentialWriteFailureMustNotDisableLockout`：将 `users.json` 设为不可写目录后验证 `maxFailedAttempts=2` 仍在连续错误尝试与事务回滚后保持单调锁定，并拒绝正确密码登录。
  - `CtAcquisitionTest.RecipeApprovalRevisionMustSurviveRestart`：验证工程师批准 `v2` 配方（`125kV`）与自定义配方、持久化故障回滚、重建 `AcquisitionRuntime` 跨重启持久生效（旧 `v1` 仍被 Operator 拒绝），以及损坏 `approved_recipes.json` 保留原字节且 Fail-Closed。
  - `CtAcquisitionTest.RecoveryAuditFailureMustNotSilentlyResetCredentials`：将 `users.json.recovery.audit.jsonl` 设为目录及注入提交后审计失败，验证恢复密钥、离线 API 与 `CTStudio --recover-auth-store` CLI 均传播失败、拒绝静默重置或明确诊断含备份路径的部分恢复，并在审计恢复可写后正常生成含 `backupPath` 的审计条目。
  - `CtPluginHost.UnloadAndRescanWaitForInFlightAlgorithmExecutionWithoutCrash`：在示例插件进度回调阻塞在途调用期间并发执行 `unloadAll()` 与 `scanAndLoad()`，验证卸载严格阻塞等待在途调用退出且无 0xC0000005 崩溃。
  - `CtImagePipeline.ViewportVramLruEvictionPreservesActiveContextAndFirstFramePixels`：在 16 MiB 预算下从隐藏 `3072×3072 Mono16` 触发首帧 LRU 显存回收，验证当前 OpenGL 上下文保留且首帧渲染像素正确。


## 功能区和设置更新（2026-12-12）

CtMigration.GroupLaunchersAndApplyBoundaries 覆盖分组入口数量、图标、焦点、关闭策略、局部重置和应用后取消。CtMigration.RotateCopyPreservesSource 校验 16 位像素、旋转方向和原图保留。CtVisual.BilingualRibbonAndStablePageIds 检查中英文标题与 ID 顺序。

本次验证使用 Windows x64、MSVC 14.44、Qt 6.11.0、Ninja Release，执行 `cmake --build out/ui`、`ctest --test-dir out/ui -j 1 --output-on-failure` 和 `python tools/check-repository.py`。8 个测试程序中 7 个通过，CtImagePipeline 的 48 个用例中 47 个通过。GPU 与软件渲染一致性用例 ViewportGpuAndSoftwareRenderParityWithinOneLevel 最大色阶差 3，阈值为 1，在原 AEOS 工作树 a20ecbda 使用相同筛选条件复现。保留原阈值，详见 out/final-test.log 和 out/baseline-parity.log。

模拟运行使用 `CTStudio.exe --ui-snapshot <dir> --software-render --lang <locale>`，设置 QT_SCALE_FACTOR 为 1、1.5、2，中英文截图在 out/acceptance 下。CtVisual 覆盖四套主题。截图成功不代表所有组合均已逐项人工验收。没有连接实际设备、注册 COM 或出束。

CtMigration.EveryRibbonLauncherOpensItsGroupSettings 遍历已注册角标，在模拟运行时切换至所属页签并使用鼠标事件打开设置窗口，核对组名与采集相关字段。GroupLaunchersAndApplyBoundaries 增补采集和 AEOS 默认值持久化及分组重置的隔离检查。三档缩放的运行截图与日志保存在 out/acceptance/group-final。

CtMigration.RibbonMatrix 仅在设置 CTSTUDIO_RIBBON_OUT 后运行。每个 QT_SCALE_FACTOR（1、1.25、1.5、1.75、2）用不同输出目录。测试实际创建模拟主窗口，切换中英文、四套主题、四种窗口状态和八个页签，记录 matrix.csv、截图以及启动器常态和悬停样本。CTSTUDIO_RIBBON_QUICK 只用于开发时预览。EveryRibbonLauncherOpensItsGroupSettings 覆盖 35 个角标和 3 个合并后的辅助定位按钮。进程级缩放测试无法替代在不同 DPI 物理显示器间拖动窗口。

本轮 Release 截图位于 out/acceptance/ribbon-final。index.html 对照中英文发布包整窗和矩阵截图。matrix-all.csv 包含 1280 行数据，合计 13988 次可见命令按钮与 5600 次分组角标检查。CTSTUDIO_LAUNCHER_LOCALE 决定独立点击测试使用的语言，本次 125% 与 200% 使用 en_US，另三档使用 zh_CN。测试还验证了原命令经嵌套菜单的可达性、1280 宽度悬停反馈，以及 200% 下启动器笔画与主题强调色的一致性。标题栏命令搜索检查主窗口的动作绑定。发布包在解压目录中用 --ui-snapshot 和 --software-render 复验。

2026-12-12 · Windows x64 Release · Qt 6.11.0。CtMigration.GroupLaunchersAndApplyBoundaries 检查关闭到托盘的默认值、显式任务栏偏好和恢复默认值。模拟运行 CTStudio.exe --no-restore --software-render，发送关闭请求后检查窗口隐藏且进程存活，Windows UI Automation 验证 SystemTray.NormalButton 可见并触发恢复，Ctrl+Q 正常退出。本机已为该路径开启托盘图标常显。截图见 out/acceptance/tray-check/closed.png，系统常显偏好不随部署包迁移。

- 第一批桌面交互与视觉精修新增自动化验证（`WorkbenchKitTest` + `CtVisual` + `CtAcquisition`）：
  - `WorkbenchKitTest.TitleBarRightWidgetAndPrewarmNonOverlap`：验证标题栏右侧通用插槽、`compactBanner` 在 1280px 宽度超出 `maxBannerW` 时单次切换零振荡、`1×1` 透明预热组件挂载与 `nullptr` 清除、`QAbstractItemView::viewport()` 点击清零 `uiKeyboardFocus`，以及 `1280px`/`960px` 下搜索框与右侧栏严格无重叠。
  - `CtVisual.OpenGLPrewarmPreventsFirstImageWindowRecreation`：验证 `ImageModule::registerWith()` 自身挂载 `OpenGLSurfacePrewarm` 后打开首张图像主窗体 `winId()` 保持不变（零顶层 HWND 销毁重建闪烁）。
  - `CtVisual.MouseClickDoesNotLeavePurpleFocusBorder`：验证鼠标点击 `SARibbonTabBar` 与按钮不激活 `uiKeyboardFocus`，仅 `Qt::TabFocusReason` 触发并在失焦后清零。
  - `CtVisual.SafetyTitlebarFitsAt960Px150PercentAcrossLanguagesAndStates`：在中英文（`zh_CN`/`en_US`）、150% 字号、`960×650` 窄窗与工程师登录下依次遍历 `Idle` / `X-RAY ON` / `FaultLocked`，校验安全栏不越界、与窗口按钮/搜索区零重叠，且 `软件关束`/`故障复位` 在主窗体边界内并通过 `childAt` 真实命中。
  - `CtVisual.EmptyWorkspaceGuideActionsReachableAt960Px150Percent`：在默认左右停靠栏可见、零文档、`960×650` 窄窗与 `150%` 字号（`en_US` 与 `zh_CN`）下校验空工作区引导三按钮均完整可见、逐级祖先无裁切、互相零重叠且 `childAt` 命中按钮本身，在 1280×720、100% 字号下按启动流程分配停靠区，再次校验可达性。最后在单独的宽文档区场景通过工作台收起两侧面板，确认实际文档区至少 800 个逻辑像素，校验三项恢复单行横排、文本与完整无障碍名称一致且未被裁切。
  - `CtAcquisitionTest.RbacAuthLockoutAuditBindingAndPrivilegeEnforcement`（扩展）：验证 `checkIdleTimeout()` 边沿触发（锁定后重复调用返回 `false`）及基础 `Operator` 角色不误触发闲置锁屏。
- 第二批界面打磨与 i18n 收口新增验证（`WorkbenchKitTest` + `tools/check-repository.py`）：
  - `WorkbenchKitTest.EmptyWorkspacePlaceholderFollowsDocumentLifecycle`：验证空工作区引导占位控件在 0 文档显示、打开文档隐藏、关至 0 文档恢复及同步隐藏 `+` 按钮。
  - `tools/check-repository.py`：`migrated_i18n_files` 扩展覆盖工作区/窗体/画布/`ImageModule`/`DeviceModule`/设备控制面板（CMake `qt_add_lrelease` 负责 `.qm` 目录编译，脚本校验 XML 良构性与零裸中文）。
- 2026-12-08 / 测量叠加层即时刷新回归（`CtImagePipelineTest`）：
  - CtImagePipeline.SoftwareCaptureUsesCanvasSizeBeforeFirstLayout 验证软件渲染器在布局完成前按画布尺寸捕获首帧，叠加层与图像尺寸一致。
  - `CtImagePipeline.MeasurementCommitUndoRedoAndAsyncMetrologyRefreshOverlay`：在真实渲染的 `ImageWindow`（启用 `autoEdge`）上模拟鼠标按压/拖拽/释放提交直线测量、等待异步亚像素寻边完成、修改像素间距并执行 Undo/Redo，逐帧校验无需缩放/平移等手动刷新即可实时更新 OpenGL/视口叠加层像素。使用加宽的探针字体，断言拖动前后视口帧非空且同尺寸，保留所有像素差异阈值。
- 2026-12-09 / 测量零闪烁寻边、流畅交互与 150% HiDPI 图标字体平滑回归（`CtImagePipelineTest` + `CtMigrationTest`）：
  - `CtImagePipeline.LineHandleDragAutoEdgeZeroFlicker`：校验 `src.empty()` 纯几何更新不清除 `edgeDetected` 标记，并在 16-bit 边缘体模的连续 5 次端点拖拽 `MouseMove` 过程中逐帧断言 `edgeDetected == true` 零闪烁且亚像素测距精度保持稳定。
  - `CtMigration.IconManagerHiDpiVectorRenderingAndDirectWriteFonts`：校验 `IconManager` 在 `1.5×` DPR 下按物理像素按需栅格化（`20→30px`、`32→48px`）并产出抗锯齿平滑边缘像素，以及 `ThemeManager::apply()` 启用 `QFont::PreferNoHinting` + `PreferAntialias` DirectWrite 渲染。

### PR #4 复核（2026-12-14）

CtAutoExposure 的 AeosReview 用例覆盖取消与刷新竞争、取消后新准备、缺失运行环境及复用窗口切换设备。档案往返测试检查规范摘要。仅使用模拟设备。

### PR #7 复核（2026-12-14）

CtMigration.LiveRibbonFontAndLocalizedSettings 切换中英文及 100% → 125% → 100% 字号，检查文字区域与关闭、RAW 和算法页翻译。设置 CTSTUDIO_REVIEW_OUT 可保存截图。GroupLaunchersAndApplyBoundaries 检查仅写入修改值、重置清理和重复打开分组。WorkbenchKitTest.ShellShortcutsWorkAcrossRibbonPagesAndFloatingWindows 验证菜单图标跟随动作更新。

## 原始数据及批量处理（2026-12-14 v2 升级）

在 Release 的 `CtImageProcessingTest`（由 `tests/CtImageProcessingTest.cpp` 与独立拆分的 `tests/CtBatchAndCodecTest.cpp` 共同构成，共用同一 CTest 入口与 `--gtest_filter`）中除原有 36 项外新增 15 项专项验证（全套 51 项）：

- `NativeRawNineFormatsAndOrders` / `NativeLosslessFormats` / `NativeNineFormatsPipelineAndDisplay`：验证全部 9 种像素类型、大小端、有效位数、负值与 NaN/±Inf 贯穿 `ImageBuffer`、`ImageDocument::computeBufferStats` 与 `DisplayPreparationService` 显示映射（`NativeLosslessFormats` 按 `ImageCodecRegistry::supports("tif", Float32)` 动态区分多页扩展 TIFF 与单页无 ITK 构建）。
- `ExtendedCodecsDicomDeidNiftiQformAnd24Bit`：验证 DICOM 去标识化标签与 3D 空间原点往返（按 `supports("dcm", Int16)` 门控）、24 位大小端三字节 RAW 往返与 NIfTI-1 `qform` 四元数回退读取。
- `BatchLayoutFastPathOobDisplayMapAndSignedPolicy`：验证扁平输出（无 `000001/` 子目录）、保留源目录结构、`OutOfBoundsMode::Skip` + `inspectOutOfBounds()`、`display.map` 伪彩 RGB24 导出、有符号 `Int16` 滤镜无损浮点提升（无 libtiff 时回退 RAW 输出）与无符号专用算法拒绝、以及 `analyzeConversionPreview()` 直方图与量化误差统计。
- `CustomRawRvctBatchProcessing`：验证自定义 `.rvct`（256 字节头 + Float32 LE）尺寸自动推断与整批共享范围 Float32→UInt16 转换精度。
- `CudaResidentMultiOpParityAndBenchmark`：在 RTX 4060 Ti 上逐一验证 `denoise.mean`、`denoise.gaussian`、`denoise.bilateral`、`morph.ops`、`enhance.invert`、`enhance.usm`、`freq.fft`、`restore.deconv` 的 CUDA 显存常驻结果与 CPU 精度对比及耗时基准。
- `DirectoryModelInMemoryResort`：验证文件树列头排序在后台内存重排且不重扫磁盘。
- `ImageWindowStatusBarCompactToggle`、`AutoRawDetectAndCustomFileCandidates`、`BatchRegistrationStitchAndHdrFullOptions`（ITK 配准按 `isItkBackendAvailable()` 门控，拼接/HDR 全环境必跑）、`BatchStudioEmbeddedImageWindowAndPlanTransfer`、`Pr8ReviewP0P1Regressions`（覆盖 Float32 `unpack` 位宽与无掩码、大图 `withNativeMetadata` 越界与显示、`computeDetailedHistogramSync` 9 类型回退与 `rangeMin`、`DirectoryModel::sort` 析构零 UAF、重名 `while` 去重、未知二进制低置信度拦截及二轮复审项）、`UncompressedOutputFastVerifyAndHighMemoryBudget`（验证 TIFF `COMPRESSION_NONE == 1`、`.mha`/`.nii` 无压缩、空间元信息与 12-bit 有效位往返、快速头校验拦截截断文件、可选 `verifyPixels` 并行逐像素回读，以及最高 90% 内存预算序列化与越界拒绝）、`HighThroughputPrefetchInMemoryTwoStageAndPartialRoiParity`（验证 RAW/TIFF/DICOM 局部 ROI 解码与预读内存流解码与全图裁剪逐像素及空间原点一致、免 `display()` 批处理解码、同类型 `UInt16→UInt16` 零拷贝直通不误入两阶段，以及两阶段全内存驻留 `Float32→UInt16` CPU/CUDA 逐字节一致与零 `.cache` 目录）、`CrossCodePageUnicodePathsAndLiveRgbPreviewResize`（验证 `<activeCodePage>UTF-8</activeCodePage>` 生效 `GetACP()==65001`、中/日/韩/希腊/西里尔跨代码页 Unicode 路径下 TIFF/DICOM/MHA/NIfTI 读写校验往返、`ScaledRgbPreviewWidget` 独立缩放重绘及 `BatchStudio` 清空列表重置预览），以及 `Pr8Round4ReviewRegressions`（验证原图 `previewBuffer`/`preview` 非黑且保留范围统计、`buildDisplayImage=true, computeStats=false` 非空显示、压缩多行条带 TIFF 奇数偏移局部 ROI 解码、暂停态 `BoundedFilePrefetcher::stop()` 零死锁，以及 `verifyHeader()` 拒绝损坏 PNG 与截断 `.mhd` 伴生 `.raw`）。
- `RealDatasetsReadOnlyBenchmarks`（受环境变量 `CT_BATCH_RESULTS`、`CT_BATCH_ELCB_SOURCE`、`CT_BATCH_RVCT_SOURCE` 控制）与 `BatchStudioDirectory`（`CT_BATCH_SOURCE`）、`BrowseLargeDirectory`（`CT_BROWSE_TEST`）、`BatchStudioUi`（`CT_BATCH_CAPTURES`）：对三套只读真实工业 CT 目录完成全量验收与多主题/双语截图检查。

## Varex 4343HE 完整集成（2026-12-16，`feat/varex4343he-integration`）

- `CtAcquisition.Varex4343FullIntegrationAndDiagnostics`（`tests/CtAcquisitionTest.cpp`）：覆盖只读本地路径/PE x64 依赖/来源标记诊断与自动隔离工作副本、`hardware.json` 原子保存与往返加载、RBAC 权限拒绝与锁屏下无条件停止/取消、模式/帧率/校正切换、`DetectorDirectSession` 有限帧/连续预览/RAD 软触发与租约互斥、暗场 Offset 与交互式 Gain 完整阶段状态机校准、Offset/Gain/Defect 模板包导出导入及错配拒绝、重配置断连保护及混连启动边界（全离线模拟，不连真机不出束）。
- `CtAcquisition.Varex4343RealHardwareNoXRayCommissioning`（`tests/CtAcquisitionTest.cpp`，默认离线跳过；仅在显式设置 `CT_RUN_REAL_VAREX_NO_XRAY=1` 与 `CT_VAREX_{SDK,CONFIG,WORK}_DIR` 时执行）：在无射线条件下经真实 `VirtCp64.dll` 端到端验证连接/查询/配参/3 帧暗场直采/8 帧暗场 Offset 校准/暗场校正开关/Offset 模板导出与断开。2026-12-16 实机网口无射线联调已通过（MAC `00:11:1c:05:71:3a`，5 模式，6.89 s，退出码 0；同时修正实机 `VcpBackend.cpp` `LibPath` 末尾分隔符、`vip_open_receptor_link` 未校准容错及 `disconnect()` 避免进程内卸载 `VirtCp64.dll` 引发 `0xC0000005`）；增益平场与含射线成像质量仍待现场射线源联锁条件具备后独立验收。
- `CtVisual.Varex4343DetectorPanelAndCenterDialogRenderCleanly`（`tests/visual/VisualRegressionTest.cpp`）：在暗色与浅色主题下渲染 `Varex4343Dialog` 三页与设备页升级版 `DetectorAuxPanel` 并输出真实 Qt 运行截图供视觉审阅（四轮复审最终 0 P0 / 0 P1）。

## X-RAY WorX S300 (X-COM) 完整集成（2026-12-16，`feat/varex4343he-integration`）

- `CtAcquisition.S300XComFullIntegrationDiagnosticsAndR01OptIn`（`tests/CtAcquisitionTest.cpp`）：覆盖只读本地 COM/ProgID/IP 诊断、`hardware.json` 原子保存与保留 `d4343` 往返、RBAC 权限与锁屏下无条件关束/取消维护、`TargetCurrent`/`TargetPower`/`EmissionCurrent` 控制模式、全部维护例程（`StartUp`/`Refresh`/`CenterAll`）、手动出束租约互斥、R01 默认严格拦截与显式本体 PLC 硬件联锁开关（含联锁断开/真空故障仍阻断）及混连启动边界（全离线模拟）。
- `CtAcquisition.S300RealHardwareNoXRayCommissioning`（`tests/CtAcquisitionTest.cpp`，默认离线跳过；仅显式设置 `CT_RUN_REAL_S300_NO_XRAY=1` 时执行）：严格不出束、不预热、不改注册表的实机只读连接、遥测/权限/联锁/确认关束核验、R01 阻断验证与安全断开。2026-12-16 实机无射线联调已通过（SN `P26-1761`，IP `192.168.26.250`，Base `1.9.3.4` / PLC `1.18.3.0`，`LimitedOpFilAdj`，`Read/Write`，联锁闭合，真空 `1.77e-06` OK，冷却 1/2 OK，确认关束 `XRayOn=0`，958 ms；同步补齐 `S300XComSource::connect()` 自动发现 `C:\Program Files\X-COM` `ErrorCodes.csv` 并隔离 `appDataPath`/`userDataPath`）；含射线预热/出束/维护验收待现场辐射防护与安全联锁确认后独立进行。
- `CtVisual.S300SourcePanelAndCenterDialogRenderCleanly`（`tests/visual/VisualRegressionTest.cpp`）：在暗色与浅色主题下渲染 `XRayWorXDialog` 三页与设备页升级版 `SourceControlPanel` 及 Ribbon `X-RAY WorX S300` 入口并输出真实运行截图供视觉审阅（含暗/浅色双主题 14 张截图复审，最终 0 P0 / 0 P1）。
- `CtAcquisition.AuditRegressionFixesVerified`（`tests/CtAcquisitionTest.cpp`）：覆盖 `VarexD4343Adapter::query()` 保留校正/帧率/触发、`reconfigureS300`/`reconfigureD4343` 同步 `CalibrationCatalog` 序列号、看门狗激活下独立 `detector_direct` 与独立 `S300` 预热/手动出束互不误锁、`emergencyStopAll()` 取消 4343HE 校准，以及 `AreaStepCT` 校正继承与超限帧率安全钳位。
- `CtAcquisition.FrameworkAuditRound2RegressionFixes`（`tests/CtAcquisitionTest.cpp`）：覆盖无出束授权下活动源异常出束看门狗拦截、`manualXRayOffAll()` R03 关束确认门禁、`CalibrationCatalog` 合成 AEOS 档案同步与真实校准记录 T01/T20 保护、`VarexD4343Adapter::setCorrections` 递增 `contextRevision`、`S300` `TargetPower` 超包络拒收、`DetectorDirectSession` 响应 `FaultLocked` 立即停机及 `S600` 大焦点 >2000 µA 参数下发。
- `OpcMotion.PlcSafetyBridgesIntoISafetyMonitorAndTripsXRayGate` 与 `OpcMotion.SingleInstanceLockSkipsStartupAutoConnectWhenAnotherInstanceHoldsLock`（`tests/CtOpcMotionTest.cpp`）：覆盖真实 OPC-UA PLC 门/门钥匙/急停/总联锁接入 `ISafetyMonitor` 阻断与触发 `FaultLocked` 及恢复、保存 S300/4343HE 配置保留 `motion` 段，以及 `QLockFile` 检测到已有 CTStudio 实例时跳过全部实机自动连接（零 PLC 写入）与唯一实例只读自连。
- `OpcMotion.FilterWheel14SlotsCtInitAndLiveAcquisitionManualMotion`（`tests/CtOpcMotionTest.cpp`）与 `CtAcquisition.UnifiedDeviceManagementStartupRoleAnd14SlotFilter`（`tests/CtAcquisitionTest.cpp`）：覆盖 14 槽位 `[FilterTypes]` 经 PLC `TG` 轴定位、`[FX300PositionInit]` 四轴 10 mm/s 并发初始化、实时预览/DR 采集期间手动操轴放开与自动 CT 扫描锁定、新版运动面板单状态/单限位显示、统一 `DeviceManagementPage` + 左下状态栏胶囊体、射线源 Dock 14 位滤波片、探测器 Dock 校正控件以及启动默认权限设置。

## 架构整理 PR 3 回归与专项验证（2026-12-21，`codex/arch-p3-acquisition-sqlite`）

- 新增 `tests/CtRecipeRepositoryTest.cpp`（与按域拆分后的 `CtAcquisitionTest.cpp`、`CtAcquisitionDeviceAndRbacTest.cpp`、`CtAcquisitionSafetyAuditTest.cpp` 共用 `CtAcquisitionTest` 目标，共 111 项用例：109 通过，2 项实机 opt-in 默认跳过）：
  - `CtAcquisition.Pr3_AreaScanRoiAppliedAcrossAllAreaWorkflowsAndUpdatesGeometry`：验证 `AreaScanRoi` 预检越界阻断与有效字节估算、以及对 `AreaPreview`、`AreaDR`、`AreaStepCT`、`AreaContinuousCT` 四种面阵工作流统一执行像素裁剪并更新 `VG_Reconstruction.json` 几何尺寸与主点偏移。
  - `CtAcquisition.Pr3_PreScanPositioningMovesAxesBeforeGeometryFreezeAndRejectsInvalid`：验证非法前置定位速度被预检拦截，有效多轴前置定位（`TX`/`TY`）在采集冻结 `geometry.json` 前安全移轴就位并准确记录新 SOD。
  - `CtAcquisition.Pr3_SqliteRecipeRepositoryAndRunIndexStorePersistence`：验证 `<projectRoot>/ctstudio.db`（SQLite WAL）下配方模板 CRUD、不可变已批准配方多版本保留及拒绝原地篡改、多工位扫描队列持久化、执行后自动写入 `run_index` 索引与条件筛选，以及 `<projectRoot>/runs/<runId>/` 自包含不变。
  - `CtAcquisition.Pr3Review_PreScanPositioningAbortStopsMotionAndPreservesEmergencyFault`、`CtAcquisition.Pr3Review_CorruptSqliteApprovedCatalogFailsClosedAndRootSwitchBackfillsIndex`、`CtAcquisition.Pr3Review2_UnsupportedScanPatternsSchemaVersionGuardAndCorruptQueueStatus`、`CtAcquisition.Pr3Review3_CatalogConflictsUnreadableDbMidRunRootSwitchAndBackfillMetadata`、`CtAcquisition.Pr3Review4_AdmissionSwitchIndexToctouWaitAfterFinishAndActiveManifestProtection`、`CtAcquisition.Pr3Review5_EmptyRootCloseAeosPendingRootAndRecoveryOverlapMerge`、`CtAcquisition.Pr3Review6_EStopResetOverlapSavedRunArchiveAndOverlappingAeosSwitch`、`CtAcquisition.Pr3Review7_EStopWaitCoalescedEpochAndResetAlarmSeqProtection` 与 `CtAcquisition.Pr3Review8_EmergencyStopIsolatesAlarmCallbackExceptionsWithoutBrokenPromise`：覆盖 PR #13 全部审阅加固项（前置定位安全停轴、ROI `strideBytes` 与方向预检、SQLite 损坏/高版本/冲突 Fail-Closed、启动审批与项目目录代次绑定、零 TOCTOU 冻结根目录独立索引写入、按 `runId` 精确等待与跨切 `lastFinishedRun`、`A→B→A` 活动清单防误标 `Interrupted`、清空目录关闭存储不回写旧项目、AEOS 运行中切项 `pendingRoot` 延期生效与并发切项线性化提交、恢复与任务完成重叠归并去重、`startSavedRun` 归档终态防回退 `Finalizing`、`DeviceManager` 急停与复位入口/提交双代次同步、外部告警/回调异常隔离零 `broken_promise` 与按告警发生序号后置清除防误清并发新增/重复告警、恢复回填保留 `recipeId`/`recipeVersion`、`LIKE` 转义、历史审批单调最新、未实现工艺拦截及队列状态 Fail-Closed）。
- 本机 Windows x64 MSVC 14.44 + Qt 6.11.0 Release 全量回归 9/9 CTest 套件全部通过（`CtAcquisition`、`CtAutoExposure`、`WorkbenchKit`、`CtMigration`、`CtOpcMotion`、`CtImageProcessing`、`CtImagePipeline`、`CtVisual`、`CtPluginHost`），`python tools/check-repository.py` 与 `git diff --check` 零错误。

## 架构整理 PR 4 回归与专项验证（2026-12-22，`codex/arch-p4-ui-settings-shell`）

- 新增 `CtMigration.Pr4_SettingsTieredDirectoryPolicyDomainSnapshotsAndLoginFocus`（`tests/CtMigrationTest.cpp`）：覆盖 `AppSettings` 五大领域快照往返与扁平接口同步、未改动历史失效目录显示非阻断红框且不阻断保存其他设置、主动修改为可创建不存在目录时「创建并保存」自动 `mkpath` 并清除红框、修改为离线盘路径时「仍保存路径」正常落盘且再次保存不重复弹窗，以及 `LoginDialog` `AllNonFixedFieldsGrow` 与焦点激活验证。
- 同步更新 `CtMigration.IconManagerAppSettingsSettingsDialogAndExportDefaults` 对取消路径的显式按钮点击断言。
- 本机 Windows x64 MSVC 14.44 + Qt 6.11.0 Release 全量回归 **9/9 CTest 套件全部通过**（`CtAutoExposure` 54.05 s、`WorkbenchKit` 4.22 s、`CtMigration` 41.26 s、`CtOpcMotion` 116.32 s、`CtAcquisition` 82.84 s、`CtImageProcessing` 12.83 s、`CtImagePipeline` 19.66 s、`CtVisual` 70.01 s、`CtPluginHost` 2.84 s）；`CTStudio.exe --ui-snapshot` `zh_CN` 26/26 与 `en_US` 26/26 退出码 `0` 并完成实机截图视觉审查（同步修复英文侧栏 `"Device management settings"` 截断与页内按钮抢占主按钮高亮）；`python tools/check-repository.py`（684 文件 / 261 SVG）与 `git diff --check` 零错误。

## 架构整理 PR 5 回归与专项验证（2026-12-22，`codex/arch-p5-i18n-contracts-release`）

- Release 全量构建（MSVC 14.44 + Qt 6.11.0，零报错）：`ctstudio_zh_CN.qm` 生成 2,607/2,607（0 未完成），`ctstudio_en_US.qm` 生成 2,590/2,590（0 未完成）。
- Release 全量 **9/9 CTest 套件全部通过**（`CtAutoExposure` 53.79 s、`WorkbenchKit` 3.29 s、`CtMigration` 41.12 s、`CtOpcMotion` 116.10 s、`CtAcquisition` 82.94 s、`CtImageProcessing` 12.88 s、`CtImagePipeline` 19.74 s、`CtVisual` 70.34 s、`CtPluginHost` 2.82 s，总计 403.31 s；增量二次复验 `CtMigration` / `CtImageProcessing` / `CtImagePipeline` / `CtVisual` 全部通过）。
- 实机双语截图视觉验收：`CTStudio.exe --ui-snapshot` `zh_CN` 26/26 与 `en_US` 26/26 退出码 `0`，复核 `en_US/settings-user-manual-entry.png`（诊断与关于页 100% 英文渲染）与 `en_US_v4/filter-floating.png`（`FilterParameterDialog` 全部算法标题/描述/参数/枚举选项 100% 英文且 0 裁切），`zh_CN` 界面零回归；刷新发布包 `out/CTStudio-Release-x64.zip`；`python tools/check-repository.py`（684 文件、261 SVG、全部 53 个已迁移 UI 文件零裸中文）与 `git diff --check` 零错误。

## 永久工程契约、可插拔诊断包与 CI 棘轮验证（2026-12-22，`codex/governance-contracts-diagnostics-manual`）

- 新增 `CtMigration.Governance_DiagnosticRegistryStandardProvidersAndRedaction`（`tests/CtMigrationTest.cpp`）：覆盖 `sanitizeDiagnosticEntryName` 路径穿越与禁用文件名（`users.json` / 原始图像）拦截、RAII `ScopedDiagnosticProvider` 自动注销、异常提供者隔离与 `diagnostics-warnings.json` 记录、六大标准快照（`settings-snapshot.json`、`runtime-state.json`、`storage-health.json`、`plugins-inventory.json`、`gpu-cuda-info.json`、`batch-summary.json`）ZIP 导出完整性校验，以及 `<USER_HOME>` 与 Bearer Token 脱敏验证。
- 升级 `tools/check-repository.py` 自动化门禁（裸中文与单 `&` 历史白名单均已归零）并通过全仓静态核验 + Release 全量构建 + 适用 CTest + 实机双语快照复验。

## PR #11–#17 复审永久用例

下列用例随 Release 默认 CTest 运行，无需设置外部目录或硬件开关。

| 测试程序 | GoogleTest 用例 | 断言 |
|---|---|---|
| CtAutoExposureTest | Aeos.ActivePassSurvivesProjectSwitchWithoutInterruptedIndex | 准备时 A→B→A 不触发中断恢复，取消后重载得到 Aborted，清单、历史和 SQLite 无虚假记录 |
| CtImageProcessingTest | CtBatch.ConcurrentRawPublishNeverReplacesWinner | 两个同步写入者重复竞争 10 轮，每轮只有一个成功，文件内容精确匹配成功者且无临时文件残留 |
| CtMigrationTest | CtMigration.DeviceCommandExceptionsReturnOneFailureAndAllowRetry | 标准和非标准异常都在 UI 线程收到一次失败通知，清除忙状态并能再次执行 |
| CtMigrationTest | CtMigration.DiagnosticBundleRedactsNestedSecretsAndAuthorization | ZIP 解包验证嵌套敏感键、数值 PIN、授权头和纯文本 |
| CtMigrationTest | CtMigration.DiagnosticBundleRejectsImagesAndBinaryAttachments | 验证图像扩展名、无效 JSON、二进制及关闭脱敏的附件被拒，合法 JSON 和警告记录保留 |
| CtMigrationTest | CtMigration.DirectoryProbeDoesNotBlockOrCommitStaleResults | 模拟慢目录，检查未编辑路径跳过、后台执行、过期结果和取消。原分级校验用例继续检查三种选择 |

### PR #18 复审补充

- varex.core 的 event stream reports acquisition errors 保留零等待消费，要求先收到 Faulted 状态，再收到且仅收到一次 FrameLost。
- CtAcquisition.Varex4343FullIntegrationAndDiagnostics 保持原轮询上限，偏置及增益校准均在观察到结束后同步维护租约，继续严格检查 Completed 和 Idle。
- CtAcquisition.RunCreationFailureReleasesLeaseBeforeStoreDestruction 模拟清单和首个索引初始化失败。检查对象存活期间的租约释放、临时文件保留、中断恢复与同一实例重试。
- CtMigration.Pr4_SettingsTieredDirectoryPolicyDomainSnapshotsAndLoginFocus 核对中文提示、实际路径和默认“取消”按钮。CtMigration.DiagnosticBundleRedactsNestedSecretsAndAuthorization 检查保留普通 spin 参数并遮盖 PIN 和 userPin。
- varex.core 模拟 Windows 对暂存目录的短暂占用，以及导出期间其他进程创建目标目录。检查只调用一次后端、发布文件完整、同名目标不被覆盖。
- CtAcquisition.Pr10ReviewR13_P2_S600DisconnectOrderAndDelayedAsyncScopeSafety 在模拟活动源断开后等待安全监控锁存 FaultLocked，验证重连无法清除锁存，显式复位成功后再测试紧急命令优先级。

## 统一 CT 重建架构与 LLNL/LEAP CBCT 回归测试（2026-12-25，`feat/unified-leap-cbct-recon`）

- 新增测试目标 **`CtReconTest`**（`tests/CtReconTest.cpp`，同步随默认 CTest 运行，零硬编码本地路径）：
  - `CtReconTest.FullScan360FdkClosedLoopQuantAccuracy`：以 LEAP `forwardProjectVolume` 生成偏心球+圆柱 3D 数值体模投影，量化验证 360° FDK 重建几何位置、对比度与衰减精度。
  - `CtReconTest.ParkerShortScanParity`：验证 ~210° Parker 短扫与 360° 全扫重建一致性。
  - `CtReconTest.OffsetDetectorHalfFanNoCenterSeam`：验证偏置探测器（Half-Fan）平滑加权无中心接缝伪影。
  - `CtReconTest.RingArtifactRemovalReducesRingVariance`：注入固定探测器条纹坏道，验证 `ProjectionStripeMedian` 与 `LeapFastRing` 显著降低环状方差。
  - `CtReconTest.BeamHardeningCorrectionReducesCupping`：注入非线性射束硬化，验证单材料多项式 BHC 显著降低杯状伪影。
  - `CtReconTest.TwoStageCorCalibrationConverges`：人为偏移 COR 后验证两阶段 COR 标定准确收敛。
  - `CtReconTest.CudaVsCpuForwardAndFdkParity`（无 GPU 时跳过）：验证 CUDA 与 CPU 后端正投影与 FDK 数值一致性。
  - `CtReconTest.SafetyRegressionsResumeCacheMemoryStreamAndUnavailable`：验证 CBCT 续传签名校验（不改写原元数据）、1 字节截断 TIFF 条带检测与重算、暗/亮场缓存失效与长度守卫、低内存/Float32 调度 `memoryInsufficient` 保护、运行时预取窗口约束，以及 `FanBeam`/`Laminography`/MAR/Vo/iBHC 显式返回 `Unavailable`。
  - `CtReconTest.RealCbctDatasetEndToEndOptionalEnv`（仅当设置环境变量 `CT_CBCT_REAL_DIR` 时运行，否则 `GTEST_SKIP()`）：对真实工业锥束目录执行自动识别、暗/亮场估计、四角度正交 Scout 与单层 FDK 闭环验证。
  - `CtReconTest.BatchQueueDiscoveryFourAngleRoiExpansionAndEndToEndWithFailureIsolation`：验证四角度叠加包络（`0°+180°` / `90°+270°`）自动外轮廓提取与 X/Y/Z 各外扩 +5% 无裁剪、高细节 COR Z 层自动选取、父目录自动发现与输出目录冲突去重，以及含损坏目录的多扫描批量队列端到端执行（最高精度 1× 亚像素 COR、实时中心切片预览回调、失败隔离、`batch_recon_summary.json` 原子写出与诊断快照）。
- 扩展 **`CtVisual.HelicalReconStudioRendersCleanlyInDarkAndLight`**（`tests/visual/VisualRegressionTest.cpp`）：覆盖统一 CT 重建工作台在暗/浅双主题下切换 **锥束 CBCT**（含全部 5 个参数页签）、**螺旋 Helical** 模式与 **批量队列** 页签的真实渲染截图验收。
- 保留 **`CtHelicalReconTest`**（10 项原生 Katsevich 螺旋重建与安全回归测试）10/10 零回归，并额外验证 Windows MSVC `LEAP_GPU=None`（CPU-only CI 配置）下 `CtReconTest` 全量编译通过。

## 在线/离线统一重建会话与 TX `tau` 增量重建回归（2026-12-26，`feat/online-streaming-recon-tx-offset`，PR #21）

- 在 `CtReconTest` 中新增 `tests/CtReconStreamingTest.cpp`（9 项 `CtReconStreaming.*` 用例，随默认 CTest 自动运行，零硬编码路径）：
  - `SessionV1FixturesAndStrictIntegrityVerification`：校验 `tests/fixtures/recon_session_v1/{tx_offset_cbct_minimal,helical_minimal}` 协议解析、非法路径/越界/伪造 `publishable=true` 拦截与端到端哈希核验。
  - `PartialJsonlOutOfOrderDedupConflictAndIndependentSessions`：验证 JSONL 末行半写安全忽略、乱序/补齐/重发去重、位姿/数据解释冲突拒绝，以及同目录双独立重建会话解耦进度。
  - `OnlineVsOfflineCbctNonUniformSeamMultiTurnBatchSizesAndLowMemory`：验证非均匀角度、360° 闭合接缝、跨圈 540°、多种分批尺寸与显存受限多 Slab 延后补算的在线/离线数值等价。
  - `TxOffsetPositiveNegativeZeroWithFlipCropAndDriftGuard`：覆盖 `tau = 0 / +10 / -10 mm`、水平翻转与 ROI 裁剪下主点/COR/TX 零重复计入及超差阻断。
  - `HelicalIncrementalSlabSchedulingAdjacentFramesAndDualAxisSync`：验证螺旋固定全程坐标系按层段提前产出可复用正式切片、`kHi+1` 邻帧就绪约束及 `SZ/DZ` 双轴同步保护。
  - `RestartReplayNoDoubleAccumulationCalibChangeAndAbort`：验证崩溃重启幂等重放不重复累加、标定版本变更冲突拒绝与扫描中止终态保护。
  - `CorrectedCountsU16MatchesNormalizedFloatAndMissingScaleWaits`：验证 `CorrectedCounts` UInt16 显式 `effectiveAirI0` 与浮点 `NormalizedTransmission` 逐像素等价（禁止对校正计数直接 `-log` 或猜测 `I0`），缺失尺度进入 `WaitingForCalibrationScale` 可诊断等待态。
  - `DeferredFullScanRarAndMarBlockPublishUntilStage2Completes`：验证启用全量 RAR / FS-MAR 等需全扫伪影时未跑 Stage-2 强制 `PendingRecompute` 且 `publishable=false`（零产出正式切片），执行真实 Stage-2 全量重算后产出可发布 `UInt16` 结果及量化映射，螺旋未支持 MAR 显式返回 `Unavailable`。
  - `RoiCoveragePixelMagChecksBAutoCorWithTxCropAndRecipePatch`：验证 `basePixelWidthMm*binX` / `declaredMagnification` 失配拦截、ROI 有效覆盖与 TX 重叠/截断预警、B 端 `PendingAuto` 自动 COR 在非零 TX `tau=+10 mm` + ROI 裁剪 `(8,4)` 下精准收敛至植入残差且绝不修改 `scan_session.json`，以及 `ctstudio-recon-recipe-patch/v1` 序列化与非法篡改几何字段拒绝校验。
  - `AutoCorRejectsUnderRotatedGapDuplicateAndRecoversFromLowConfidence`：验证实测展开角/方向/采样间隔覆盖门禁（拒绝 TX 帧数齐但仅转 270°、中间大缺角与异常重复角），以及圆周 CBCT 首轮低置信度 `FailedLowConfidence` 在后续有效投影补齐后自动重新求解并恢复锁定发布。
  - `AutoCorAndStage2MemoryPrecheckProbeRowAndSlabBounds`：验证自动 COR 探针行裁剪与 Stage-2 RAR 按 Z-Slab 局部行读取在小于全幅投影栈内存预算下正常运行，以及受限内存下自动 COR / Stage-2 RAR / 体数据 FS-MAR 均进入可诊断 `MemoryInsufficient` 态、保留已归档投影且禁止发布正式结果。
  - `ProvisionalPreviewHistoricalMatchRoiChangeMismatchReplayAndLowConfidence`：验证“立即增量试算预览 → 本次自动复核 → 按需重算”完整闭环（首扫无历史名义几何预览、匹配历史残差直接复用、ROI 变化按全幅物理残差重算裁剪坐标、历史失配废弃重放零混用并与同参数离线一致、低置信度绝不把历史值认作正式结果且禁止发布/更新历史标定）。
  - `OnlinePriorityPreemptionMultiPauseCrashRecoveryAndNonInterruptible`：验证“离线 A 执行中 → 在线 B 到达 → A 按安全边界暂停让出 GPU → B 隔离运行发布 → A 多次暂停恢复 / 异常退出检查点恢复 / 参数变更拒绝 / 不可中断体数据阶段明确上报 `StageRestart`”，最终切片与不中断基线一致（`relL2 < 1e-4`）。
  - `SamePixelsPoseTrustMatrixPreviewAllowedButNonMeasuredNeverPublishes`：验证同像素输入分别带实测可信（`HardwareExposureSync`）、插值（`Interpolated`）、时间源缺失/`HostReceipt` 与螺旋 `SZ/DZ` 双轴同步超差时，后三类均允许独立临时预览/回放但无论帧数是否齐全均严禁发布正式切片（`publishable=false, exportedSlices=0`）。
  - `CpuOnlyRegressionOffsetHalfFanOnlineOfflineAndTxParity`：显式在 `HardwareProfile::CpuOnly` 路径验证 TX 偏置/Half-Fan 正投影、离线 FDK 与在线分批增量重建一致性（`relL2 < 0.02, pearson > 0.999`）及偏心针体模重建对比度，并额外在独立 `LEAP_GPU=None` 无 CUDA 构建树上全量验证 `CtReconTest` 与 `CtHelicalReconTest`。
  - **全格式与全模态纵向主点（`vCenterPx`）及宽范围水平 COR 回归（2026-12-29，新增于 `tests/CtReconTest.cpp`）**：
    - `RvctAsymmetricVerticalCropParsesVCenterAndReconstructsAccurately`：验证非对称上下裁剪 `.rvct` 解析真实纵向主点 `vCenterPx`、四角度 Scout/ROI Z 锚定及 CBCT 离轴切片无重影精确重建。
    - `HeaderlessCroppedTiffCalibratesVCenterAndWideCor`：验证无元数据非对称裁剪 TIFF 投影在未知 `vCenterPx` 与大偏移水平 COR 下通过联合高精度标定自动收敛并恢复真实重建锐度。
    - `HelicalKatsevichHonorsAsymmetricVCenterAndAllFormats`：验证螺旋 Katsevich CPU/CUDA、四角度 Scout、`header.ini`/`geometry.json`/Phoenix `.pca`（含 `verticalFlip` 镜像）及续传签名对非对称 `vCenterPx` 的全链路一致性。
    - `BatchQueueManualRoiImmutableAcrossRepeatedRunsCancelAndFailureRetry`：验证 3 次串联重跑批处理（每次将 `summary.items` 直接回写下一次输入）、标定后取消再试与失败重试下 `manualRoi` 绝不漂移，有效 `usedRoi`/COR/`vCenterPx` 与导出切片完全一致。
    - `ZeroBasedVerticalCenterParsingStrictAndFlipAware`：验证 `geometry.json`（`vCenterPx=0 / 0.125 / 19`、`principalPointPx=[11.5,19] / [0,0]`）与 `header.ini`（`fCenterY=0 / 6 / 0.125 / 19`）严格支持零基首末行与亚像素，拒绝非数字/布尔/null/越界并正确联动 `verticalFlip`。
    - `BatchQueueAcquisitionGeometryDirectZeroSearchAndFailClosed`：验证批量队列「使用采集几何（免标定）」零图像搜索计数（`vCenterSearchCalls==0, corSearchCalls==0`）精确锁定映射中心，无采集几何目录显式报错不回退裁剪中点。
  - **严格主点存在性与「使用采集几何（原图尺寸 + ROI，免图像标定）」全链路回归（`tests/CtReconStreamingTest.cpp`）**：
    - `StrictPrincipalPointPresenceAndAcquisitionGeometryDirectAllModes`：验证默认 `RequireExplicit` 严格拒绝缺失主点数组（严禁当 `(0,0)`）同时接受合法显式 `[0,0]`；验证 `AllowRawSizeMidpointFallback` 覆盖 `3032×3032 ROI=[100,299,2700,2120] -> (1415.5,1216.5)`、奇偶尺寸、旋转/翻转、`bin=2×2`（零重复 bin）、已标定原图主点优先与冲突拒绝；验证圆周 CBCT / TX 偏置（`tau=+10 mm`）/ 螺旋在线+离线+暂停恢复+策略切换冲突拒绝与零搜索调用计数（`autoCorSearchInvocationCount==0`）。
    - `SessionV1BatchAndOfficialExportGateRejectsAll17AnomaliesAndPreservesMixedTx`：验证工作台与批量队列对 `ctstudio-recon-session/v1` 归档正式导出的全量终审门禁——覆盖圆周与 TX 全部 17 项异常（缺 `session_final.json`、`Aborted`、第 6 帧被替换、30/60 未结束、位姿不可信、TX 第 20 帧漂移 1 mm、`stationCalibrated=false`、缺 `effectiveAirI0` 即使批模板填 40000、TX 25 mm 轴外 ROI）及 `AutoCalibrate`/`ManualFixed` 均不可绕过且零切片/零 `recon_metadata.json` 落盘；同时验证混合 TX+圆周队列在「应用到全部」与默认模板下各自保持 `(10, true)` 与 `(0, false)`。
    - `SessionV1ManualVCenterVoxelAndRecipeParityWithDigestConflict`：验证 `ManualFixed` 仅修改 `v`（`15.5 → 20.25`）贯穿 CBCT/TX 与螺旋正式导出、元数据与 `v8` 断点冲突拒绝（直用模式继续锁定归档主点），以及体素 `0.5 → 1.0 mm`（`80×80×12 → 40×40×6`）、投影器模型与短扫模式在正式导出与摘要中的端到端一致性。
    - `SessionV1ArchiveIdentitySwapAndBoundaryVZeroRaySliceGate`：验证三态数据集身份（`Unconfirmed`/`ConfirmedNonV1`/`ConfirmedSessionV1`）与 `(runId, scanSessionSha256)` 校验（同一在线会话追加帧放行、单任务与已入队批量行在同路径换不同 `runId` / 同 `runId` 改头 / v1→普通 TIFF / 普通 TIFF→完整或损坏 v1（含 `Projections/` 父目录共享 `resolveProjectionDir` 探测）均拒且零文件落盘、清单消失置 `archiveIdentityMismatch=true`、批处理中段 TOCTOU 3×3 确定性注入矩阵〔预览完成回调 / 首次 `Reconstructing` 状态回调 / 多块中途 `slab 1/2` 进度回调 × 完整 TX v1 / Aborted TX v1 / 损坏 `scan_session.json`〕与独占暂存可逆事务发布/同目录 `QLockFile` 互斥/账本 SHA-256 精确回滚全场景〔空目录并发 DR / 启动前 DR / 纯空目录 / 既有可续算部分输出 + 同名 `slice_00005.tiff` 及异名 `unrelated-DR.tiff` 保护与空目录同名冲突拦截 / Win32 句柄占用首张・中间・末张及 `recon_metadata.json` 覆盖发布失败逐字节恢复旧 6 张与元数据 / `skipExistingSlabs=true + writeMetadataJson=false` 锥束与螺旋首次取消跳 2 补 4 及完成后跳满〕、已完成行换归档重跑 `batch_recon_summary.json` 与 `BatchQueueItem::clearRunOutputs()` 严格清零 `slicesWritten`/`slicesSkipped`/`totalSlices`/`backendUsed`/`coverageSummary`），以及边界手动 `v=47 / v=0` 几何整层无射线切片（第 8–12 层 / 第 1–5 层）默认阻止静默正式发布并在在线/批量 JSON/元数据完整准确区分 `publish rejected` 与 `explicitly allowed`。
    - 独立事务发布故障注入回归（`tests/CtReconStreamingTest.cpp`）：
      - `NonV1NormalResumeRefusesOverwritingUncommittedSameNameFile`：验证正常续算（不换件）在启动前及第 2 块回调中放入外部同名 `slice_00005.tiff`（80×48）均拒绝覆盖并逐字节保留原文件与既往 `[0..1]` 成果，同行兄弟任务正常完成 6/6；
      - `NonV1OverwriteRefusesDirectoryTargetsPreservingTree`：验证覆盖导出在 `slice_00003.tiff` 或 `recon_metadata.json` 为非空目录（启动前及中途新建）时拒绝迁出/删除，完整保留目录树与内部 `independent-DR.tiff`；
      - `NonV1StagedMissingOrTamperedSliceBlockedAndPreservesPriorVolume`：验证发布前强校验期望索引齐全、尺寸/位深/条带与账本 SHA-256，拦截暂存缺片与 80×48 外部替换片，且保持原 40 宽 6 层完整体逐字节无损；
      - `NonV1OverwriteShrinkZEvictsOwnedTailsReversiblyAndRejectsUnownedTail`：验证缩小 Z（6→4 层）覆盖时将旧账本确认归属的多余尾片纳入同一可逆事务（成功仅留 4 层、锁定旧尾片失败恢复旧 6 层与元数据），遇到未入账尾片拒绝覆盖并保留原文件；
      - `NonV1ShrinkZMidRunTailSwapAndNewTailPreservedAndBackupVerified`：验证缩 Z（6→4）覆盖在首块回调替换旧尾片 `slice_00005.tiff` 为 80×48 外部 DR 或新增未入账 `slice_00006.tiff` 时提交前复核拦截并逐字节保留外部文件与旧体，并直测 Phase 1 迁出 `_prev_backup/` 后的 TOCTOU 备份复核失败回滚恢复外部文件；
      - `NonV1ResumeDistinguishesPreStartDamageFromMidRunExternalSwap`：验证正常续算基于启动快照区分启动前缺片/损坏（可正常修复完成 6/6）与运行中外部替换/新放入（原本完好/已坏/已缺的 `slice_00000.tiff` 在第 2 块回调被外部 80×48 DR 替换或填入均拦截发布、逐字节保留 DR 且不泄露 2..5 层）；
      - `NonV1SameSpecPixelTamperBlockedRegardlessOfMetadataOption`：验证暂存阶段始终开启账本 SHA-256 校验，无论关闭或开启 `writeMetadataJson`（`skipExistingSlabs=false`）均能拦截暂存 `slice_00001.tiff` 同尺寸 40×40 U16 像素区 32 字节（16 像素）篡改并无损保留旧体，且正常无篡改运行时按用户选项决定正式目录是否保留 `recon_metadata.json`；
      - `NonV1PostValidateBeforePhase1TamperAndTailDropRolledBack`：直测 `publishStagedResultSetTransactionally` 的 Phase 3 删备份前终验——在 `beforePhase1Hook` 中篡改暂存 `slice_00001.tiff` 32 字节或新增未授权 `slice_00006.tiff`，无论元数据开关开/关均触发完整回滚（`residual=0`），逐字节恢复旧 6 层与元数据并保留外部尾片；
      - `NonV1DefaultResumeAndFreshRejectOutOfRangeTailSlicesPreservingExternal`：验证默认续算与新建模式（`skipExistingSlabs=true`）在续算启动前、续算进度回调及新建任务进度回调中遇到越界同前缀尾片 `slice_00006.tiff` 均拒绝发布且不删除外部文件；
      - `NonV1ResumeZeroByteSliceRecoveryAndMidRunSwapMatrix`：验证已登记 `slice_00000.tiff` 在启动前截断为 0 字节、1 字节或删除均能续算修复（写 2 跳 4），而 0 字节片在运行中被外部 80×48 DR 替换则拒绝覆盖并保留 DR，同时确认正式账本 `computeSliceFileRecord` 仍严格拒绝空文件；
      - `NonV1ForeignValidMetadataSwapRejectedBeforePublishAndBeforePhase1`：验证将暂存 `recon_metadata.json` 替换为另一份合法任务元数据（4 层 B1 或 6 层 34 宽 B2），无论发生在调用 `publishStagedResultSetTransactionally` 之前还是 `beforePhase1Hook` 之内、也无论是否显式传递 `metaAnchor`，均因任务签名/`runGeneration`/维度/逐片记录与本任务不符被拒绝并完整保留原 6 层体与元数据（`residual=0`）；
      - `NonV1NonCanonicalZeroPaddedSliceNamesRejectedAndUnregisteredCopyPreserved`：验证同前缀非规范补零文件名（`slice_000001.tiff`）在续算前、续算中、新建中、覆盖前均拒绝发布并保留外部文件，缩 Z（6→4）遇到与 `slice_00005.tiff` 内容逐字节相同的未登记副本 `slice_000005.tiff` 拒绝覆盖且保留双份文件，同时确认 `slice_100000.tiff` 仍识别为合法规范名；
      - `NonV1ResumeFullSkipStageSwapAndSamePixelForeignMetadataBlocked`：验证后端内存 `ReconBatchExecutionProof` 作为唯一可信基线——在完整 A 续算最后跳过块回调（`completedSlabs=3`）中将暂存目录全套替换为异 ROI 的合法 B（6 张 TIFF + JSON），或仅替换同 ROI 同像素异源目录的 B 元数据，均拦截发布、逐字节保留 A 且下次续算仍正常跳 6，同时验证真实损坏片仍可正常修复（写 2 跳 4）；
      - `NonV1MidSlabCancelPreservesFirstSlabAndResumesCleanlyForBothMetadataOptions`：通过第 2 块读投影循环同步点（零延时，覆盖循环检测点与 `stream.next` 取消出口）确定性触发块内取消，验证 `writeMetadataJson=false/true` 均在刷新异步写盘与提交台账后生成内存证明并保留首块 `[0..1]` 与 `recon_metadata.json`，续算均写 4 跳 2 且 6 层终稿与一次完整重建逐字节一致，同时验证真实投影 I/O 缺损仍报失败且不误判取消；
      - `NonV1HelicalMidSlabStreamInitAndReadCancelPreservesFirstSlab`：验证螺旋路径通过 `ParallelProjectionStream::next(..., &outCanceled)` 区分取消与读失败，在第 2 块流创建前与读等待前确定性取消均保留首块 `[0..1]` 与执行证明、续算写 4 跳 2 且 6 层逐字节一致，同时验证并发写元数据失败优先于取消且零文件泄露；
      - `NonV1BatchQueuePreservesWriteFailureEvenWhenCancelRequested`：验证批量队列在首块异步提交台账失败（暂存 `recon_metadata.json` 被目录占位）且并发触发取消时，仍保持该行 `Failed`、`failedItems=1` 与真实元数据报错而不掩盖为 `Canceled`，并停止后续任务、零不完整文件落盘；
      - `ParallelProjectionStreamCancelWhileConsumerWaitingNeverDeadlocksAndPreservesIoError`：通过 `ParallelProjectionStreamTestHooks` 确定性让消费者先进入 `cvCons.wait` 再触发取消并允许读取线程检查标志，验证直测（1/2 线程首帧 `next(0)`、`window=1` 耗尽后 `next(1)`、`window=2` 耗尽后 `next(2)` 各 8 轮限时返回且工作线程收束）、已就绪坏帧在并发取消时保留真实 I/O 报错，以及螺旋非 v1 第 2 块在 `next(0)` / `next(1)` 消费者等待中取消均限时返回、无暂存残留、保留首块 `[0..1]` 并可按写 4 跳 2 逐字节恢复；
      - `NonV1HelicalVerifiedCacheIsolationPreventsPreviewPoisoningAndReusesAcrossSlabs`：验证按任务隔离的 `VerifiedProjectionCache` 与预览缓存完全分离——在 `s=0, seq=-1` 替换同字节数 `proj_0028.raw` 时无论是否交错调用 `helical::reconstructSingleSlice` 均严格拒发并报 `Input projection changed`、恢复后可续算 6/6 逐字节一致；不改盘而交错预览同目录异套 `framePaths` 时仍 100% 发布纯正 A 且跨块安全命中（`F32 RAM > 0%`）、随后续算写 0 跳 6 逐字节一致；直测验证内容摘要、`framePath`、线性映射与 `exactFloat32` 精度键防误命中；
      - `SessionV1HelicalPreviewParityAcrossZConventionsDirectionsAndArchiveSwap`：验证 `reconstructSessionV1PreviewSlice` 对 Session V1 HelicalCBCT（`LineIntegral` Float32、实测 `SZ`/`DZ`、直映 `u/v=25.25/12`）在 `FirstFrame`/`Midpoint` × `Upward`/`Downward` 四象限均与 `exportSessionV1OfficialVolume` 同一物理层 Float32 严格一致（`maxAbsDiff < 1e-4`、`r > 0.99999`、无二次 `-log` 与零图），且同路径热切换 A→B 不串旧缓存、与全新 B 逐像素一致、同 B 连续预览命中隔离预览缓存；
      - `SessionV1HelicalPreviewBhcZeroPercentCustomAndRarParityWithPartialScanNotice`：验证统一 `resolveEffectiveBhcPolyCoeffs` 保留显式 0%（含保留 `SteelCopper` 预设时不再回退 80%）、80% 预设与 `Custom` 多项式在预览与正式导出间完全一致；验证齐帧（72/72）螺旋预览应用与正式阶段二一致的投影条纹中值去环（与关闭态明显区分且与正式导出逐像素一致），未齐帧（52/72）显式在 `deferredArtifacts` 标注暂未应用的去环项；
      - `LegacyBhcCheckpointFixturesRejectMixedResumeWhilePreservingOffBhcAndSameVersionParity`：构建真实旧版 `v8` 断点夹具（72 帧 `48×32` 螺旋 2/12 部分块与 `TX +10 mm` 暂停断点，覆盖 `SingleMaterialPoly` 仅设 `strengthPct=80` / `PlasticComposite 25%` 两种旧语义），验证新版对旧 BHC 断点显式 `Conflict` 拒收且 `publishable=false`（杜绝 0%/80% 混合体数据），同时验证同版本 BHC 暂停恢复与从零重算逐像素一致、关闭 BHC 的旧 `v8` 断点保持兼容正常恢复，以及离线 LEAP 统一续算摘要对 BHC 语义变更与关闭 BHC 兼容的门禁行为；
      - `NonV1NativeHelicalLegacyDisabledBhcResumeCompatMatrix`：验证非 Session V1 原生螺旋（`NativeKatsevichCpu`、64 帧 `32×24`、2 圈、体素 `0.5 mm`、`8×8×6` Float32、每块 2 层）五组旧版 `bdda95ea` V4 续算对照（关闭 BHC 保留 `SteelCopper 80%` 全跳过+部分续算、关闭 BHC 保留 `PlasticComposite 25%`、关闭 BHC 无材质、启用 `SteelCopper 80%` 均复用 6 层且逐像素一致；启用 `SteelCopper` 手动 `0%` 以及旧启用/新关闭跨状态均严格拒绝并保留原元数据）。
  - **Qt 工作台策略同步与终审 UI 回归（`tests/visual/VisualRegressionTest.cpp`）**：覆盖先选直用再加载目录保持直用且锁定 `u/v` 与微调按钮、v1 硬件字段锁定、`1300×800` 下 `centerSourceLabel_` / `corResultLabel_` 可见且实际绘制宽≥160 px 及手动 `u/v` 实时联动文案更新、A 成功→B 加载失败禁用导出且清空双定位像与单层画布（附实机失败页截图）→修好 B 重载后仅导出 B、双向跨格式替换（v1 TX↔普通圆周 TIFF+`geometry.json`、普通 TIFF→Aborted v1 / 损坏 `scan_session.json` / 完整 TX v1）重载前工作台与批处理均 0 正式文件且在导出/预览/COR 任意首次操作均彻底清空旧画布与导出/主窗打开资格、重新确认保存后工作台与批量队列输出均与独立基准逐字节一致（Aborted 仍不可发布）、批量行切换 `A → B → A → 不改参数直接保存` 在 `ManualFixed`（`u=40.25, v=20.25, voxel=1.0`）与 `Direct`（`voxel=1.0`）下完整保真（输出与首跑逐字节一致）、重跑已完成队列在第二份 `batch_recon_summary.json` 清零 `slicesWritten`/`totalSlices`、体素 `0.5 → 1.0 mm` 预览与导出尺寸一致、手动 V `15.5 → 20.25` 正式导出差异、Aborted TX 归档导出失败零切片、混合队列应用到全部与 `Direct ↔ Auto ↔ Manual` 单行往返同步；另增独立用例 `SessionV1HelicalStudioPreviewHotSwapAndFirstFrameParity` 与 `SessionV1HelicalStudioBhcZeroReloadAndRarPreviewParity`，验证真实 Qt 工作台同路径热切换 V1 螺旋 A→B、同 B 缓存复用、`FirstFrame` `Z=10.75/11.25` 对齐、真实 BHC 控件 `Off → 80% → 0% → 重载/批处理行回载 → Custom` 预览与正式导出一致，以及齐帧 RAR 开关两态对齐与未齐帧（52/72）延后提示。
