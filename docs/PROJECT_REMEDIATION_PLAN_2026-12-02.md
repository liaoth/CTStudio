# CTStudio 全项目审查问题修复施工方案

- **制定日期**：2026-12-02
- **依据报告**：[全项目代码审查报告（2026-12-02）](PROJECT_CODE_REVIEW_2026-12-02.md)、[代码审查问题汇总（I01–I12）](CODE_REVIEW_CONSOLIDATED_2026-12-02.md)、[历史设备与采集审查（R01–R12）](PROJECT_CODE_REVIEW_2026-11-30.md)
- **状态**：设计边界已与用户完成 `/grill-me` 对齐，待用户确认开工后按序连续施工

---

## 一、已确认的关键设计与工程策略

| 决策项 | 已确认策略 |
| --- | --- |
| **修复范围** | 完整分阶段推进 **Phase A → Phase B → Phase C → Phase D**（覆盖全部 4 项 P0、26 项 P1、核心 P2 及测试/打包/许可/契约同步） |
| **Git 检查点** | 开工前先审阅当前工作区已复验通过的 `I01–I12` 修复、文档清理及本方案/审查报告归档，执行一次检查点 `git commit`；随后连续推进 Phase A–D，全部复验通过后再统一汇报待授权提交 |
| **混合实机模式（R01）** | 保留 `--s300-real` / `--varex-real` 作为**只读遥测与通信调试**模式；只要安全联锁（`SafetyMonitor`）为模拟或未硬件确认，严格拒绝任何出束及可能出束的维护租约（`acquireLease(allowXRay=true)`） |
| **配方参数不符（R11）** | 采用 **fail-fast 预检拒绝**：`AcquisitionService::validateRecipe()` 核对配方 `focalSpot`/`filterSlot`/`collimatorHorizMm`/`collimatorVertMm` 与当前硬件实际状态，不符则拒绝启动并逐项提示操作员切换及复核校准；首帧前再次核对 |
| **编解码安全边界（P0-03/04、P1-14）** | `.mhd` 的 `ElementDataFile` 严格限制同目录或子目录相对路径（禁止 `..` 逃逸、绝对路径、UNC `\\server\share`）；单帧上限 **256M 像素**；`.nii.gz` 解压上限 **1 GiB**；TIFF 先校验条带字节与像素覆盖再分配内存；所有 `QImage` 分配强制校验 `!img.isNull()` |
| **布局持久化（R06 / P1-23）** | `.raw` 图像窗口将 `RawImportOptions` 持久化至 `sourceDescriptor`（`layout.json`）实现无损恢复；手动 `Ctrl+S` 保存布局时自动跳过未保存的 `Memory` 与 `LiveStream` 瞬态窗口（不写入空白幽灵标签），并在状态栏提示跳过的临时窗口数量 |
| **构建、告警与许可（P1-26、P2）** | 根 CMake 开启 `/W4 /permissive-` 并清零新增告警；本机绝对路径迁入 gitignored `CMakeUserPresets.json` 使 `CMakePresets.json` 可移植；修复 Debug/Release ZLIB/ITK/`Qt6::Test` DLL 部署、`WorkbenchKitConfig.cmake.in` `COMPONENTS` + `Qt6::Svg` 与子工程 `install()` 隔离；完整打包 `ADS`（LGPL-2.1）、`EdgesSubPix`（BSD-3-Clause，同步修正契约/README 误标）、`SARibbon`（MIT）、`spdlog`（MIT）许可 |
| **执行与验收节奏** | 连续端到端推进 Phase A → B → C → D，全部完成并通过全量离线验收门禁后统一汇报 |

---

## 二、分阶段施工清单

### Step 0 · 检查点提交
1. 审阅当前 `git status` / `git diff --stat`（确认无生成物、无秘密、无误删）。
2. 将已复验的 `I01–I12` 修复、既有文档精简以及归档的 `docs/PROJECT_CODE_REVIEW_2026-12-02.md`、`docs/PROJECT_REMEDIATION_PLAN_2026-12-02.md`、`docs/README.md` 纳入一个清晰检查点提交。

---

### Phase A · 安全红线、崩溃与编解码安全（P0-01~04 + P1-01~09 + P1-14）

#### A1. X-COM 与设备库底层安全修复
- **[ComBackend.cpp](../devices/xrayworx/src/ComBackend.cpp)**：
  - **P0-02**：用局部 `_bstr_t` 持有 `ex.Description()` 生命周期再转 UTF-8；修复 `fromWide()` `WideCharToMultiByte` 缓冲区长度（传 `len` 或显式 `wcslen`，校验返回值）。
  - **P1-06**：将 `requestXRayOn`/`connect`/`setParameters` 中的长同步轮询改为短步进可中断等待，使 `Source` 的 STA 线程能优先响应紧急 `requestXRayOff()`；`cancelMaintenance()` 等待并核实 `XRayOff` 确认（权限不足时报错）；`Source::disconnect()` 传播关束失败。
  - **P1-07**：`startMaintenance()` 记录目标子对象与初始状态，区分独立子对象的事件标志（不共享全局 `markDirty`），要求先观测到离开旧 `Ok` 态或有效进度重置后再判定完成，避免旧 `MonitorValue >= 99.5` 误判。
  - **P1-05 / P2**：启用 `opts_.staleThreshold` 过期判定；`observeTelemetryTransitions()` 覆盖 `State::Maintenance`；校验 `Refresh` `limitedKv` 有限性与范围、`TargetPower` 写权限。
- **[SafetyMonitor.cpp](../devices/safety_io/SafetyMonitor.cpp)**、**[S300XComSource.cpp](../devices/s300_xcom/S300XComSource.cpp)**、**[VarexD4343Adapter.cpp](../src/acquisition/VarexD4343Adapter.cpp)**、**[S600Source.cpp](../devices/s600/S600Source.cpp)**、**[DLineDetector.cpp](../devices/dline/DLineDetector.cpp)**、**[MotionAndAuxAdapters.cpp](../devices/motion/MotionAndAuxAdapters.cpp)**：
  - **P1-04**：`SafetyMonitorAdapter` 拷贝快照与回调句柄后**先释放互斥锁再触发回调**；解除任一联锁时按全部活动联锁重新计算 `lastError` 不掩盖剩余故障。
  - **P1-05 / P1-09**：适配器不覆写设备真实 `updatedAt`；实机返回空序列号时**禁止**回填 `expectedSerial`；`CalibrationCatalog::verifyCompatibility()` 在实机序列号为空时显式拒绝。
  - **P2 适配器一致性**：未确认硬件在 `useRealHardware=true` 且未连接时，`DLineDetector::runInternalCalibration`、`MotionControllerAdapter::stopAll`/`resetFault`/`setAxisEnabled`/`homeAxis`、`S600Source::requestXRayOff`/`resetFault` 明确返回失败/不可用；修复 `MotionControllerAdapter` 反向轨迹软限位及 `LineDR` 节距校验一致性。

#### A2. DeviceManager 安全状态机与授权链
- **[DeviceManager.cpp](../src/acquisition/DeviceManager.cpp)**、**[AcquisitionRuntime.cpp](../src/acquisition/AcquisitionRuntime.cpp)**：
  - **P1-01（R01）**：`acquireLease(allowXRay=true)` 与 `evaluateRuntimeSafetyGate()` 在活动源 `!simulated` 时，强制要求 `!safeSnap.identity.simulated && safeSnap.identity.hardwareConfirmed` 及部署确认，否则拒绝出束/维护租约（只读连接与遥测保持允许）。
  - **P1-02（R02）**：`requestSwitchPair` 引入单调切换事务代号，提交与失败分支在持锁校验 `state == Switching && switchEpoch == myEpoch` 通过后才允许置 `Idle`，绝不覆盖并发 `FaultLocked`；`connectAll` 同理不覆盖 `FaultLocked`。
  - **P1-03（R03）**：`runSourceMaintenance` 收尾核实 `requestXRayOff` 确认结果，失败/未知即进入 `FaultLocked`。
  - **P1-04 / P1-05 / P1-06 / P1-08**：`~DeviceManager()` 先清除 `SafetyMonitor` 回调再 join 看门狗线程；看门狗对全部安全门禁失败（联锁/陈旧/飞弧/源探异常/非活动源未知或出束）均触发 `emergencyStopAll()`；`evaluateRuntimeSafetyGate` 真实校验 `maxStaleAge`；非活动源 `xrayActualOn` 未知（`!has_value()`）按不安全拒绝；`emergencyStopAll()` **先触发 `emergencyHook` 中止采集**再并行停止设备；`setSourceParameters()` 严格限定 `state == Idle`；`forceSystemStateForCoordinator()` 禁止覆盖 `Switching` 与 `FaultLocked`；`selectS600Focus()`/`runSourceMaintenance()` 补空指针检查。

#### A3. UI 层硬件长任务异步化（P0-01 / R08）
- **[StatusPanels.cpp](../src/ui/components/StatusPanels.cpp)**、**[CtModules.cpp](../src/CtModules.cpp)**、**[CtModules.h](../src/CtModules.h)**：
  - 将 `StatusPanels` 中 `runSourceMaintenance`、`moveAxisAbsolute`、`homeAxis`、`resetDeviceFaultsAndRecover`、`setCollimatorAperture`、`selectS300FilterSlot`、`setSourceParameters`/`selectS600Focus` 迁移到受管理的后台工作队列（带 `alive_` 安全令牌与禁用态反馈），GUI 线程永不阻塞；`F12` 紧急关束与“立即关束”/“停止全部轴”走独立不阻塞路径。
  - 修复 `MotionControlPanel` 非 `Idle` 禁用点动/定位/回零、`Hide`/`WindowDeactivate`/`EnabledChange` 停点动且按启动点动时的轴 ID 停止；`ct.acq.role` 权限切换真实写入 `AlarmAuditService` 审计日志；`SourceControlPanel`/`DetectorAuxPanel` 补 `safetyMonitor()`/`collimator()`/`filterChanger()` 空指针判断。

#### A4. 文件编解码器安全加固（P0-03 / P0-04 / P1-14）
- **[CtImageCodec.cpp](../src/io/CtImageCodec.cpp)**：
  - 抽出统一的 64 位无符号受检工具（`checkedMulU64`、`sliceFits`、单帧上限 `kMaxSingleFramePixels = 256'000'000`、`.nii.gz` 解压上限 `kMaxGzipBytes = 1 GiB`）。
  - **P0-03 / P1-14**：`loadNifti` 校验 `std::isfinite(voxOffset)`、非负且 `<= size`，使用受检 64 位偏移计算；`gunzipBytes` 施加 1 GiB 解压上限与输入大小校验；`mapDoublesToGray16` 防止 `Float64` `mx - mn == +Inf` 溢为全零。
  - **P0-04 / P1-14**：`loadRawBinaryImage` 全无符号受检乘法/偏移校验，限制 `width`/`height` 与总像素上限，并在 `loadDicom`/`loadNifti`/`loadRawBinaryImage` 统一校验 `!img.isNull()`；`loadMetaImage` 限制头部读取字节上限，且 `ElementDataFile` 禁止绝对路径、UNC `\\...`、盘符前缀及 `..` 越界（校验规范化路径位于 `.mhd` 父目录内）。
  - **P1-14**：`tryLoadBaselineOrFloatTiff` 在分配 `QImage` / `vals.reserve()` **之前**验证 `pixelCount <= kMaxSingleFramePixels` 且全部条带偏移与总有效字节数合法覆盖 `pixelCount`（拒绝 200 字节 32 GiB 预分配炸弹）。
  - **P2**：修复 `loadDicom` Explicit-VR 不定长 SQ 跳读、`bitsAllocated` 校验与非有限窗宽防护。

---

### Phase B · 数据完整性、并发内存安全、安全退出与框架生命周期（P1-10~13 + P1-15~22 + R04/05/09/10/11/12）

#### B1. 采集数据完整性与持久化（R03/R04/R05/R09/R11/R12/P1-12/P1-13）
- **[AcquisitionService.cpp](../src/acquisition/AcquisitionService.cpp)**：
  - **R03**：统一采集收尾状态机，记录三类停止结果（源关束确认 + 探测器停止 + 运动轴全停），任一失败/未知则锁存 `FaultLocked` 并上报，不标 `Completed` 不回 `Idle`。
  - **R04**：面阵 DR 多帧平均逐帧将全部 `plannedSamples * averageFrames` 原始帧写入 `RunStore`（保留真实硬件 `sequence` 与组/子帧元数据），同时将平均图作为派生结果关联保存；磁盘预检按全部原始帧计算。
  - **R11**：`validateRecipe()` 严格校验配方焦点/滤片/光阑与硬件实际状态一致，不符直接 fail-fast 拒绝；首帧前再次复核。
  - **P1-12**：连续 CT（`runAreaContinuousCt`）与线阵采集（`runLineDr`/`runLineCt`）改为在运动轨迹执行期间并发轮询抽帧写盘（不再等全轨迹结束才排空 256 MB 队列）；实机 4343HE 在 `supportsHardwareTriggerId == false` 时不打 `VerifiedEncoderSequence / trusted=true`（标为 `BestEffortOrder / trusted=false` 并加锁读 `activeCfg`）；`runLineCt` 校验 `ms.quality == Fresh`、`axis(...) != nullptr`、`acquisitionEpoch` 与线块尺寸；`runAreaStepCt`/`runLineCt` 补 `det->prepare()`；操作员中止不再被错标 `HardwareFault` 计数不符；`filesystem::space()` 失败不按 `UINT64_MAX` 放行。
  - **P1-13**：为 `impl_->worker` 与 `injectDiskFail` 补互斥/状态同步；`waitForCurrentRun(timeout)` 超时直接返回 `false` 而不阻塞无限 `join()`（析构阶段独立 join 收尾）。
- **[RunStore.cpp](../src/acquisition/RunStore.cpp)**、**[CalibrationCatalog.cpp](../src/acquisition/CalibrationCatalog.cpp)**、**[AlarmAuditService.cpp](../src/acquisition/AlarmAuditService.cpp)**：
  - **R05**：`inspectAndRecoverProject()` 区分“历史执行状态”与“当前数据完整性”：校验每个 chunk SHA-256、索引文件存在性与样本数匹配、配置快照 SHA，任一损坏/缺失明确标示损坏状态与错误，绝不返回健康 `Completed`；补齐恢复 `RunSummary` 元数据并校验 chunk 文件名防路径穿越。
  - **R09**：逐层检查并传播 `project.json`、参考帧/派生图元数据、`recordEvent`、`commitOpenChunkLocked` 与 `finalizeNonCompleted` 的写盘错误，禁止在落盘前预递增计数或忽略失败。
  - **R12**：`recipe.json` 升级为单一版本化全量序列化契约，覆盖全部活跃扫描字段（`trigger`、`lineTrajectory`、`framesPerProjection`、`explicitAnglesDeg`、`keepXRayOnBetweenSteps`、`continuousAngularVelDegPerSec`、`slicePositionsMm`、`linesPerAngle` 等）。
  - **P2**：`CalibrationCatalog::loadFromFile()` 先构造临时副本校验通过再原子交换（失败不污染内存，缺失键不清空既有配置）；`AlarmAuditService::redactSensitiveText()` 支持脱敏 JSON 引号键（`"token": "..."`）且保持合法 JSON。

#### B2. 图像管线并发安全与算法修复（P1-15~19 + R10 + P2 算法）
- **[LivePreviewPipeline.cpp](../src/imaging/LivePreviewPipeline.cpp)**：
  - **P1-15**：解除 `worker_ <-> self` 强引用环（工作线程在退出前将 `worker_` 移出/分离或由外部托管线程句柄，确保绝不在 `worker_` 自身上析构 joinable `std::thread`）；修复空校准深拷贝与 8-bit 实时流过滤结果丢失。
- **[ImageProcessingRuntime.cpp](../src/imaging/ImageProcessingRuntime.cpp)**：
  - **P1-16**：将进度节流状态（`lastEmit`/`lastPercent`）受互斥锁或原子变量保护，彻底消除多线程算子（如 `MedianFilterAlgo`）并发调用 `reportProgress` 的数据竞争。
  - **P1-17**：`QueuedConnection` 回调通过 `std::shared_ptr<std::atomic<bool>> alive_` 保护（绝不在析构后解引用 `this->mutex_`）；`unregisterDocument` 同步取消同文档在途 `InteractiveAnalysis`/`BackgroundBatch` 任务并仅在全部车道引用归零后回收墓碑；补齐 `cancelCoalescedKey`、`registerManagedStream` 与 `checkDrainNotificationLocked` 竞态。
- **[ImageBuffer.cpp](../src/imaging/ImageBuffer.cpp)**：
  - `fromCvMatMove` 校验 `mat.u->refcount == 1`；`ScratchBufferPool` 修正 `Lease::reset()`/`releaseToImageBuffer()`/`recycle()` 字节计数与容量上限。
- **[ItkAlgorithms.cpp](../src/processing/ItkAlgorithms.cpp)**、**[CalibrationAlgorithms.cpp](../src/processing/CalibrationAlgorithms.cpp)**、**[EnhancementAlgorithms.cpp](../src/processing/EnhancementAlgorithms.cpp)**、**[DenoisingAlgorithms.cpp](../src/processing/DenoisingAlgorithms.cpp)**、**[FrequencyAndMultiImage.cpp](../src/processing/FrequencyAndMultiImage.cpp)**、**[MetrologyFramework.cpp](../src/processing/MetrologyFramework.cpp)**、**[ProcessingPresetStore.cpp](../src/processing/ProcessingPresetStore.cpp)**：
  - **P1-18**：`registerImagesItk()` 接入 `ItkProgressCancelObserver`、周期性 `ctx.isCanceled()` 与 `itk::ProcessAborted` 捕获；入口强制单通道校验/转换防止多通道缓冲区错乱。
  - **P1-19**：统一 `Float32`（`CV_32FC1`）与 `NaN`/`Inf` 处理（`MetrologyFramework::computeMaskStats`、`CalibrationAlgorithms`、`EnhancementAlgorithms`、`DenoisingAlgorithms`、`ImageDocument::computeBufferStats`、`ImageCanvas::autoWindowLevelFromSelectedRoi`/`computeDetailedHistogram`）。
  - **R10**：`ProcessingPresetStore` 所有增删导入改用候选拷贝，磁盘原子写入成功后才交换 `userAlgoPresets_`/`userRecipes_`，并校验 `write() == bytes.size()`。
  - **P2 算法修复**：`CalibrationAlgorithms::rebuildGainMap` 改用 `cv::max(gain, 0.05)` 正确下限钳制，接通 `opts.trimRatio`；`WaveletDenoiseAlgo` 用 RAII 守卫 C 句柄并拦截极小图；`FrequencyAndMultiImage` 空帧/大画布溢出/Drago NaN 防护；`EnhancementAlgorithms` 样本不足与负值对数防护；`MetrologyFramework` 1D 卡尺采样数上限与 Steger 极性筛选；为主要重型算子补齐关键循环 `ctx.isCanceled()` 检查。

#### B3. 安全退出、UI 生命周期与 WorkbenchKit 框架修复（P1-20~22）
- **[main.cpp](../src/main.cpp)**：
  - **P1-20**：调用 `application.setQuitOnLastWindowClosed(false)`（在非 `--ui-snapshot` 模式由 `closeHandler` 统一收口退出）；`tryFinalizeShutdown` 引入 `std::atomic<bool>` 一次性保护；取消退出时复位 `explicitQuitRequested = false`；退出清理前恢复 `qInstallMessageHandler(nullptr)`，早退分支补 `logging::shutdown()`。
  - **P2 托盘去重**：复用主托盘图标或统一通知通道，避免错误通知弹出双托盘图标。
- **[CtModules.cpp](../src/CtModules.cpp)**、**[LogPanel.cpp](../src/ui/components/LogPanel.cpp)**、**[ImageToolDialogs.cpp](../src/ui/dialogs/ImageToolDialogs.cpp)**、**[ImageWindow.cpp](../src/ui/windows/ImageWindow.cpp)**：
  - **P1-21**：为 `DeviceModule` 增加 `alive_` 令牌且不在后台线程读写 `QPointer<QWidget>`；`LogPanel` 在 `Logging` sink 注销时等待在途日志回调结束（读写锁/同步注销）消除 `emit` UAF；跨模态对话框调用全部改用 `QPointer<ImageWindow>` 并在对话框返回后重验存活。
- **[WorkbenchShell.cpp](../workbench/widgets/WorkbenchShell.cpp)**、**[DockFocusFrame.cpp](../workbench/widgets/DockFocusFrame.cpp)**、**[DockLayout.cpp](../workbench/widgets/DockLayout.cpp)**、**[CommandSearch.cpp](../workbench/widgets/CommandSearch.cpp)**、**[Logging.cpp](../workbench/core/Logging.cpp)**、**[SettingsStore.cpp](../workbench/core/SettingsStore.cpp)**：
  - **P1-22**：`requestClosePrecheck` 拷贝 `d_->documentCloseGuard` 后调用，利用 `QScopeGuard`/析构守卫保证 `closeGuardInFlight` 永不死锁，`selfGuard` 为空时不触发内部 `done(proceed)`；`resetToDefaultLayout` 先验 `!d_->defaultOuterState.isEmpty()` 再预审；异步预审回调只关闭已通过预审的 `validIds`（或重验新增文档）；修复 `DockFocusFrame` 与 `~WorkbenchShell()` 析构顺序 UAF。
  - **P2 框架修复**：重构统一任务进度弹窗为**原地增量更新 + 滚动区 + 屏幕边界裁剪 + 单次取消保护 + `WA_NoMouseReplay`**；将 `isFloating()` 替换为 `isInFloatingContainer()`；浮窗启用 `setAcceptDrops(true)` 与 `eventFilter` 归属修复；`resetToDefaultLayout` 清理 `positionedFloatingPanels`；修复 `restoreLayout` 空 dock 保护、`QSignalBlocker` 作用域与 `qUncompress` 上限；`DockLayout` 修复 `equalizeSplitPair` 与浮窗 Z-order；`CommandSearch` 空查询隐藏弹窗并支持 Enter 直接执行；`Logging.cpp` 修复 `g_logFile` 锁、`addSink` 顺序回放、Windows 宽字符路径及残余 `"ct::logging"` 字符串；`SettingsStore` 加互斥锁并检查/报告 `QSettings::status()`。

---

### Phase C · UI 体验、持久化、无障碍对比度与构建/许可合规（P1-23~26 + P2）

#### C1. 内存泄漏、R06 布局持久化、UI 防阻塞与视觉对比度
- **[CtModules.cpp](../src/CtModules.cpp)**、**[ImageWindow.h/.cpp](../src/ui/windows/ImageWindow.cpp)**、**[ImageDocument.h/.cpp](../src/imaging/ImageDocument.cpp)**：
  - **P1-23**：`runDocumentCloseGuard` 退出路径清零 `*stepFn = nullptr` 破除 `shared_ptr` 环；`.raw` 在 `sourceDescriptor()` 持久化 `RawImportOptions` 并在 `restoreSource()` 还原；手动 `Ctrl+S` 跳过未保存 `Memory`/`LiveStream` 窗口并状态栏提示跳过数量；`openFile`/`openRawFile` 失败时不清空原已加载文档。
- **[RecipeAndMultiImageDialogs.cpp](../src/ui/dialogs/RecipeAndMultiImageDialogs.cpp)**、**[CalibrationAndFftDialogs.cpp](../src/ui/dialogs/CalibrationAndFftDialogs.cpp)**、**[DisplayAnalysisDialogs.cpp](../src/ui/dialogs/DisplayAnalysisDialogs.cpp)**、**[RawImportDialog.cpp](../src/ui/dialogs/RawImportDialog.cpp)**、**[ImageCanvas.cpp](../src/ui/components/ImageCanvas.cpp)**、**[LogPanel.cpp](../src/ui/components/LogPanel.cpp)**：
  - **P1-23 / P1-24 / P2**：`~MultiImageStudioDialog()` 收束 `activeTaskId_` 并校验 `handle.valid()`；`PresetRecipeDialog` 校验 `out.jobId == batchJobId_` 且防同名覆盖；校准面板主暗/平场/坏点/多帧平均、多图预解码与 RAW 预览改为异步/防抖不卡主线程；`WindowLevelHistogramDialog` 按 `bufferId`+ROI 缓存避免平移缩放重复全量直方图；`FftFilterDialog` 缓存键纳入 `contentVersion` 与 `applyOnRaw`；`CalibrationDialog` 切窗/关闭自动清旧窗口坏点叠加；`LogPanel` 接通 `AppSettings::minimumLogLevel()`；零位移点击测量手柄不写冗余撤销步，删除选中测量同步清空 `selectedMeasurementId_`。
- **[dock.qss](../resources/themes/dock.qss)**、**[main.qss](../resources/themes/main.qss)**、**[check.svg](../resources/icons/check.svg)**、**[RawImportDialog.cpp](../src/ui/dialogs/RawImportDialog.cpp)**、**[ThemeManager.cpp](../src/ui/theme/ThemeManager.cpp)**、**[WorkspaceLayout.cpp](../src/ui/layouts/WorkspaceLayout.cpp)**、**[IconManager.cpp](../src/ui/theme/IconManager.cpp)**：
  - **P1-25**：浅色主题 ADS 停靠箭头改用深色高对比颜色与主题化覆盖层；高对比度复选框勾选图标改用深色高对比 SVG/令牌；`RawImportDialog` 预览标签显式指定浅色文字。
  - **P2 主题与 DPI**：修复浅色+高对比度 Shell 主题同步；避免 `ThemeManager` 对隐藏控件/弹窗调用 `winId()`；消除切主题双次 `iconsChanged()` 重建并纳入 `activeThemeKey()`；放松 `main.qss` 胶囊与十字线输入框在 125%–150% 字号下的固定高度限制，`ImageWindow` 工具栏响应 `theme::Events::changed`。

#### C2. CMake 构建、打包、告警与第三方许可合规（P1-26 + P2/P3）
- **[CMakeLists.txt](../CMakeLists.txt)**、**[cmake/WorkbenchKitConfig.cmake.in](../cmake/WorkbenchKitConfig.cmake.in)**、**[CMakePresets.json](../CMakePresets.json)**、**[resources/CTStudio.manifest](../resources/CTStudio.manifest)**：
  - 根工程与测试目标开启 `/W4 /permissive-` 并清零新增编译告警；`WorkbenchKitTest` 补 `DEBUG_POSTFIX ""`。
  - 修复 Debug/Release 各自对应的 ZLIB（支持 `zlib1.dll`/`zlibd1.dll`/`z.dll`/`zd.dll` 自动匹配）、ITK 与测试目标 `Qt6::Test` DLL 部署，仅拷贝 `.dll` 不拷贝无关文件/PDB。
  - 修复 `WorkbenchKitConfig.cmake.in` 声明 `WorkbenchKit_Core_FOUND`/`WorkbenchKit_Widgets_FOUND` 并补充 `find_dependency(Qt6 6.5 COMPONENTS Core Gui Widgets Svg)`。
  - 为 `QWINDOWKIT_INSTALL` 与设备库子工程安装加顶层/组件保护，防止污染主产品安装目录；`install()` 完整打包 `qt_advanced_docking`（LGPL-2.1）、`third_party/edges_subpix/LICENSE`（BSD-3-Clause）、`SARibbon`（MIT）、`spdlog`（MIT）许可文件。
  - `CMakePresets.json` 移除本机硬编码路径改为通用环境变量/可移植写法，本机路径写入 gitignored 的 `CMakeUserPresets.json`。
  - `resources/CTStudio.manifest` 补充 `<longPathAware>true</longPathAware>`。

---

### Phase D · 回归测试加固、文档契约同步与全量验收

1. **新增与加固回归测试**：
   - `CtAcquisition`：覆盖 R01（混合实机源拒绝模拟联锁出束）、R02（切换中触发 `FaultLocked` 锁存）、R03（停机反馈未知不回 `Idle`）、R04（DR 多帧平均原始全留存）、R05（损坏 chunk/缺索引恢复报错）、R09（落盘失败传播）、R11（焦点/滤片/光阑不符配方拒绝）、R12（`recipe.json` 全量往返）、P1-04（安全锁回调不死锁）、P1-05（看门狗故障响应与过期检测）、P1-08（非 `Idle` 禁改源参）、P1-09（空序列号拒检）、P1-13（`waitForCurrentRun` 超时不卡死）。
   - 独立设备库测试（`varex.*`、`xrayworx.*`）：覆盖 P0-02（COM 异常描述无 UAF）、`fromWide`、P1-06（紧急关束不被长轮询饥饿）、P1-07（维护状态防旧值/无关事件误判）。
   - `CtImagePipeline` / `CtImageProcessing`：覆盖 P0-03（NIfTI 溢出）、P0-04（RAW/MetaImage 溢出）、P1-14（`.mhd` 路径穿越/UNC 拦截、`.nii.gz` 炸弹、TIFF 预分配炸弹）、P1-15（`LivePreviewPipeline` 析构安全）、P1-16/17（进度多线程并发与注销竞态）、P1-18（ITK 配准取消）、P1-19（`Float32` 算子与直方图）、R10（预设写盘失败内存回滚）、修复 `DisplayPreparationCoalescesAndInteractivePreemptsBatch` 真实顺序断言、清除条件跳过断言。
   - `WorkbenchKit` / `CtMigration` / `CtVisual`：覆盖 P1-20（关闭浮窗不绕过 `closeHandler`）、P1-22（`requestClosePrecheck` 守卫自毁/重入/死锁、`resetToDefaultLayout` 空状态保护与 `FloatingWindow` 真实关闭预审）、P1-23（`.raw` 布局恢复与 `Ctrl+S` 跳过瞬态窗）、P1-25（浅色与高对比度视觉截图校验）。
2. **文档与契约同步**：
   - 更新 [interface_registry.md](contracts/interface_registry.md)、[dependency_registry.md](contracts/dependency_registry.md)（修正 `EdgesSubPix` 为 BSD-3-Clause、对齐实际 9 个 OpenCV 模块）、[test_registry.md](contracts/test_registry.md)（修正 `varex.*` 名称）、[README.md](../README.md)、[UI_DESIGN_SPEC.md](UI_DESIGN_SPEC.md)、[INDUSTRIAL_CT_DEVELOPMENT_SPEC.md](INDUSTRIAL_CT_DEVELOPMENT_SPEC.md)、[PROJECT_STATUS.md](PROJECT_STATUS.md)、[devices/varex4343he/README.md](../devices/varex4343he/README.md)。
   - 修复 [CODE_REVIEW_CONSOLIDATED_2026-12-02.md](CODE_REVIEW_CONSOLIDATED_2026-12-02.md) 中 11 处指向 gitignored `../out/` 的断链，确保 `python tools/check-repository.py` 在干净克隆上 0 报错通过。
3. **端到端验收门禁（全部默认模拟，禁止真机出束）**：
   - Release 全量编译 + `ctest --preset windows-msvc-release -j 1 --output-on-failure`（6/6 全绿）
   - Debug 清理重编 + `ctest --preset windows-msvc-debug -j 1 -E CtVisual --output-on-failure`（5/5 全绿）
   - 独立设备库 `devices/varex4343he` 与 `devices/xrayworx` 独立构建及 CTest 全绿
   - `WorkbenchKit` 安装与独立模板 `templates/workbench-app`（`WorkbenchNotes`）构建冒烟通过
   - `CTStudio.exe --ui-snapshot` 真实界面截图（含浅色、深色、高对比度、RAW 预览、停靠指示与悬浮窗）视觉复检通过
   - `python tools/check-repository.py` 仓库规范检查通过

---

## 执行完成与验收记录（2026-12-03）

- **基线检查点**：Step 0 检查点提交 `fb9eff25`，随后完成 Phase A–D 全部改造并追加解决视觉首轮检视发现的 4 项 P1 排版缺陷（150% 字号 Ribbon 组标题高度、`采集配方` 嵌套滚动与固定主操作栏、`文件浏览` 弹性工具栏与底栏复选框、`任务队列`/`告警` 动态列宽）。
- **离线全量门禁实测结果（全部针对最终提交前代码通过）**：
  - Release 全量构建（`/W4 /permissive-` 零告警）+ CTest **6/6 通过**（含 `CtVisual` 8/8）。
  - Debug 全量构建 + CTest **5/5 通过**（`-E CtVisual`：`WorkbenchKit`、`CtMigration`、`CtAcquisition`、`CtImageProcessing`、`CtImagePipeline`）。
  - 独立设备库：`devices/xrayworx`（`XRAYWORX_SDK_ROOT`）**3/3 通过**、`devices/varex4343he`（`VAREX_SDK_ROOT`）**3/3 通过**。
  - 安装与消费者验证：`install-ctstudio`（CMake 仅导出 `WorkbenchKit`，完整打包 6 份第三方许可文件）与 `install-wb` + `templates/workbench-app`（`WorkbenchNotes.exe --smoke`）通过。
  - 真机视觉验收：`CTStudio.exe --ui-snapshot out/acceptance/remediation-20261202-v2 --no-restore`（20/20 pass）与 `CtVisualTest.exe`（109 张多主题/对话框/150%/960×600 截图）二轮复检 **PASS（0 P0 / 0 P1）**，详见 [UI_DESIGN_ACCEPTANCE.md](UI_DESIGN_ACCEPTANCE.md#2026-12-03-全项目审查整改与视觉复检验收)。
  - 仓库守卫：`python tools/check-repository.py` 0 报错通过（22,090 文件、21,847 Fluent SVG）。
- **未验证边界**：未连接真实硬件出束或修改 Windows COM 注册；未进行多显示器混合 DPI 真机实测；Debug 模式未跑 `CtVisual`；遗留非阻塞 P2 视觉备注见 [UI_DESIGN_ACCEPTANCE.md](UI_DESIGN_ACCEPTANCE.md)。

## 46fa92cc 后续独立复审与二次补强（2026-12-03）

首轮验收后，在提交 `46fa92cc` 中另确认两项 P1（联锁回调与析构并发、后台暗/平场合成覆盖）及两项 P2（MetaImage 相对路径、中文日志目录），并在二次复审中补强退休回调跨线程二次解除排空（含日志 `removeSink`）、坏点图（BPM 导入/自动检测）独立分量合并与后台导入/多任务进度跟踪。全部修复已在后续工作区落地并通过新增回归，最终复验 Release 6/6（99.81 秒）、Debug 核心 5/5 及 `WorkbenchKit` 安装 + `WorkbenchNotes.exe --smoke` 通过。原问题、修复策略与当前验证范围见[提交复审与四项修复](CODE_REVIEW_46FA92CC_2026-12-03.md)，不把新增发现并入首轮“全部通过”的历史结论。
