# CTStudio 全项目代码审查报告

- **审查日期**：2026-12-02
- **代码基线**：`main` @ `2a1d259e` + 当前工作区未提交改动（含 [CODE_REVIEW_CONSOLIDATED_2026-12-02.md](CODE_REVIEW_CONSOLIDATED_2026-12-02.md) 中 `I01–I12` 已复验修复与文档清理）
- **审查性质**：纯只读审查，未连接真实硬件
- **覆盖范围**：全仓库 5 大子系统——采集与设备（`src/acquisition/`、`devices/`）、图像管线与算法（`src/imaging/`、`src/io/`、`src/processing/`）、主程序与 UI（`src/main.cpp`、`src/CtModules.*`、`src/ui/`）、通用框架与模板（`include/workbench/`、`workbench/`、`templates/`、`cmake/`）、构建/测试/许可与契约（`CMakeLists.txt`、`tests/`、`docs/contracts/`、`third_party/`）

> **总体结论**：项目分层架构清晰（`WorkbenchKit` 通用化与非 UI 层零 `QWidget` 边界保持良好），`I01–I12` 已在工作区修复并复验通过；但全项目仍存在 **4 项 P0 级严重缺陷** 与 **26 项 P1 级高危缺陷**（含 2026-11-30 历史审查遗留的 `R01–R05`、`R08–R12` 未闭环项），需按配套 [全项目修复施工方案](PROJECT_REMEDIATION_PLAN_2026-12-02.md) 分阶段清零。

---

## 一、架构边界与历史追踪总览

### 1. 长期契约与架构边界检查

| 契约检查项 | 结论 | 说明 |
| --- | --- | --- |
| 采集 / 设备 / 管线 / IO / 处理层零 `QWidget` 依赖 | **PASS** | `src/acquisition`、`devices`、`src/imaging`、`src/io`、`src/processing` 无任何 `QWidget`/`QtWidgets` 引用或链接；ITK 头文件严格隔离在 [ItkAlgorithms.cpp](../src/processing/ItkAlgorithms.cpp) 内 |
| `WorkbenchKit` 通用框架无 CT 业务泄漏 | **PASS（2 处残余字符串）** | 零 CT 类型/业务依赖；仅 [Logging.cpp](../workbench/core/Logging.cpp#L169) 打印 `"ct::logging:"` 及 [WorkbenchShell.cpp](../workbench/widgets/WorkbenchShell.cpp#L115) 注释提及 `ImageWindow` |
| 真实硬件不得静默回落模拟 / 未知状态须明确失败 | **PARTIAL FAIL** | 未确认硬件 `connect()` 正确拒连，但混合模式允许模拟联锁签发真实源出束租约（R01）、空序列号回填 `expectedSerial`（P1-09）、部分未确认设备 `stopAll`/`requestXRayOff`/`runInternalCalibration` 在实机未连接时仍返回 `success()` |
| 秘密凭据 / 厂商原件仓库卫生 | **PASS** | `git ls-files` 未发现泄露令牌、密码、`hardware.json` 或厂商 DLL/TLB/SDK 原件 |

### 2. 历史审查项状态核对

- **2026-12-02 图像/任务/快捷键审查（`I01–I12`）**：12 项已在当前工作区完成修复与 Release 6/6 + Debug 5/5 复验（见 [CODE_REVIEW_CONSOLIDATED_2026-12-02.md](CODE_REVIEW_CONSOLIDATED_2026-12-02.md)）。
- **2026-11-30 历史审查（`R01–R12`，见 [PROJECT_CODE_REVIEW_2026-11-30.md](PROJECT_CODE_REVIEW_2026-11-30.md)）现状**：
  - **已基本闭环（1 项）**：`R07`（离线处理取消/换图/实时历史隔离已在 `ct_image_pipeline` 落地）。
  - **部分闭环（1 项）**：`R06`（已保存内存图恢复已修复，但 `.raw` 布局恢复缺失 `RawImportOptions`，手动 `Ctrl+S` 保存布局仍持久化 `Memory`/`LiveStream` 空白幽灵标签页）。
  - **仍完全未修复（10 项）**：`R01`、`R02`、`R03`、`R04`、`R05`、`R08`、`R09`、`R10`、`R11`、`R12`。

---

## 二、P0 级严重问题（安全控制冻结 / 确定性内存破坏）

### P0-01 · 同步射线源维护与电机运动阻塞 Qt 主线程，冻结“紧急关束”与“停止全部轴”（延续 R08 并扩大）
- **位置**：[StatusPanels.cpp](../src/ui/components/StatusPanels.cpp#L264-L307)、[StatusPanels.cpp](../src/ui/components/StatusPanels.cpp#L489-L503)、[StatusPanels.cpp](../src/ui/components/StatusPanels.cpp#L674-L689)、[DeviceManager.cpp](../src/acquisition/DeviceManager.cpp#L466)、[S300XComSource.cpp](../devices/s300_xcom/S300XComSource.cpp#L293)、[S600Source.cpp](../devices/s600/S600Source.cpp#L246-L285)、[MotionAndAuxAdapters.cpp](../devices/motion/MotionAndAuxAdapters.cpp#L280)
- **问题与影响**：`DeviceModule` 仅将组合切换移至工作线程，点击“预热/准备”、“定位”、“回零”等仍直接在 GUI 线程阻塞等待 `runMaintenance(mo).get()`（默认 300s）或 `sleep_for` 运动循环。射线预热/运动期间 GUI 完全冻结，操作员无法点击“立即关束”或触发 `F12`，联锁与遥测刷新停止。

### P0-02 · 真实 X-COM `connect()` 异常处理中 `_com_error::Description()` 临时 `_bstr_t` 悬垂指针（UAF）
- **位置**：[ComBackend.cpp](../devices/xrayworx/src/ComBackend.cpp#L385-L387)
- **问题与影响**：`if (const wchar_t *desc = ex.Description()) { const auto d = fromWide(desc); ... }` 将按值返回的临时 `_bstr_t` 转为裸 `const wchar_t*`，临时对象在 `if` 条件末尾析构释放（`SysFreeString`），`fromWide(desc)` 确定性解引用已释放内存。

### P0-03 · `loadNifti` 64 位无符号回绕与浮点转 `size_t` 未定义行为导致堆越界读
- **位置**：[CtImageCodec.cpp](../src/io/CtImageCodec.cpp#L462-L495)
- **问题与影响**：`dataOffset = static_cast<std::size_t>(std::max(348.0f, voxOffset))` 未检 `std::isfinite(voxOffset)` 与上界；`sliceStart + sliceBytes > rawBytes.size()` 未防 64 位无符号加法回绕，构造 348 字节 `.nii` 即可绕过长度检查并对堆缓冲区前偏移执行越界读。

### P0-04 · `loadRawBinaryImage`（经 `.mhd`/`.mha` 可触发）有符号 64 位乘法溢出绕过 EOF 检查
- **位置**：[CtImageCodec.cpp](../src/io/CtImageCodec.cpp#L1042-L1064)、[CtImageCodec.cpp](../src/io/CtImageCodec.cpp#L561-L621)
- **问题与影响**：构造极小 `.mha` 使 `qint64 sliceBytes = width * height * 4` 溢出为负数，绕过 `offset + sliceBytes > f.size()` 与 `buf.size() < sliceBytes` 后进入巨额分配崩溃或越界；`loadDicom`/`loadNifti`/`loadRawBinaryImage` 分配 `QImage` 后亦未检查 `img.isNull()` 即调用 `scanLine(y)`。

---

## 三、P1 级高危问题（按子系统去重汇总）

### A. 工业安全、采集控制与设备库（13 项，含 5 项 2026-11-30 遗留）

| 编号 | 来源 | 位置 | 缺陷与影响 |
| --- | --- | --- | --- |
| **P1-01** | 遗留 R01 | [AcquisitionRuntime.cpp](../src/acquisition/AcquisitionRuntime.cpp#L215)、[DeviceManager.cpp](../src/acquisition/DeviceManager.cpp#L261-L317) | `--s300-real` 等混合模式下真实射线源与模拟 `SafetyMonitor` 组链；`acquireLease(allowXRay=true)` 未校验安全联锁非模拟及硬件确认条件，允许模拟联锁放行真实出束/维护。 |
| **P1-02** | 遗留 R02 | [DeviceManager.cpp](../src/acquisition/DeviceManager.cpp#L736-L761) | 组合切换释放锁期间触发 `FaultLocked`，切换失败或成功分支仍无条件将 `state` 覆写为 `Idle`，静默清除故障锁存。 |
| **P1-03** | 遗留 R03 | [AcquisitionService.cpp](../src/acquisition/AcquisitionService.cpp#L253-L270)、[AcquisitionService.cpp](../src/acquisition/AcquisitionService.cpp#L985)、[DeviceManager.cpp](../src/acquisition/DeviceManager.cpp#L467-L468) | 扫描与维护收尾丢弃探测器/运动停止结果、不核实 `confirmedXRayOff()`/`allAxesStopped()`，停机反馈未知仍标 `Completed` 并回 `Idle`。 |
| **P1-04** | 新发现 | [SafetyMonitor.cpp](../devices/safety_io/SafetyMonitor.cpp#L78-L126)、[DeviceManager.cpp](../src/acquisition/DeviceManager.cpp#L67-L76)、[DeviceManager.cpp](../src/acquisition/DeviceManager.cpp#L101-L116) | `SafetyMonitorAdapter` 持有非递归锁期间同步回调 `emergencyStopAll()`（含告警回调与阻塞关束/停探 RPC），任意监听方读 `safetyMonitor()->snapshot()` 直接自死锁；`~DeviceManager()` 先 join 看门狗再清回调存在析构竞态。 |
| **P1-05** | 新发现 | [DeviceManager.cpp](../src/acquisition/DeviceManager.cpp#L79-L98)、[DeviceManager.cpp](../src/acquisition/DeviceManager.cpp#L829-L911)、[ComBackend.cpp](../devices/xrayworx/src/ComBackend.cpp#L1258) | 看门狗 `checkRuntimeSafetyGate()` 仅对 `RogueEmissionGuard` 调 `emergencyStopAll()`，忽略联锁/陈旧/飞弧/源探故障；`maxStaleAge`/`staleThreshold` 实际未生效；非活动源未知态按 `false`（已关束）放行。 |
| **P1-06** | 新发现 | [ComBackend.cpp](../devices/xrayworx/src/ComBackend.cpp#L356-L373)、[ComBackend.cpp](../devices/xrayworx/src/ComBackend.cpp#L619-L639)、[ComBackend.cpp](../devices/xrayworx/src/ComBackend.cpp#L674-L702)、[DeviceManager.cpp](../src/acquisition/DeviceManager.cpp#L512-L517) | `XRayWorX` 单 STA 线程上 `requestXRayOn`/`connect`/`setParameters` 最长同步轮询 10–30s，阻塞排队的紧急 `requestXRayOff()`；`cancelMaintenance()` 不确认关束；`emergencyStopAll()` 在阻塞停设备完成后才通知采集线程中止。 |
| **P1-07** | 新发现 | [ComBackend.cpp](../devices/xrayworx/src/ComBackend.cpp#L602-L609)、[ComBackend.cpp](../devices/xrayworx/src/ComBackend.cpp#L947-L993)、[ComBackend.cpp](../devices/xrayworx/src/ComBackend.cpp#L1274-L1304) | `startMaintenance()` 立即轮询未重置旧 `MonitorValue >= 99.5` 或任一无关子对象事件即置 `sawEvent = true`，导致 PLC 自动维护刚启动即误判完成。 |
| **P1-08** | 新发现 | [DeviceManager.cpp](../src/acquisition/DeviceManager.cpp#L337-L368)、[DeviceManager.cpp](../src/acquisition/DeviceManager.cpp#L591-L642)、[DeviceManager.cpp](../src/acquisition/DeviceManager.cpp#L929-L934) | `setSourceParameters()` 允许在 `FaultLocked`/`Switching`/`Maintenance` 下改写 kV/µA；`forceSystemStateForCoordinator()` 覆写 `Switching` 破坏切换互斥锁。 |
| **P1-09** | 新发现 | [S300XComSource.cpp](../devices/s300_xcom/S300XComSource.cpp#L134-L137)、[VarexD4343Adapter.cpp](../src/acquisition/VarexD4343Adapter.cpp#L167-L170)、[CalibrationCatalog.cpp](../src/acquisition/CalibrationCatalog.cpp#L168-L205) | 实机返回空序列号时适配器回填 `expectedSerial` 伪造身份，且 `CalibrationCatalog::verifyCompatibility()` 跳过空序列号校验。 |
| **P1-10** | 遗留 R04 | [AcquisitionService.cpp](../src/acquisition/AcquisitionService.cpp#L344-L385)、[AcquisitionService.cpp](../src/acquisition/AcquisitionService.cpp#L1097-L1099) | 面阵 DR 多帧平均静默丢弃每组前 `avgN - 1` 帧原始帧，磁盘预检亦未乘 `averageFrames`。 |
| **P1-11** | 遗留 R05 | [RunStore.cpp](../src/acquisition/RunStore.cpp#L735-L775) | `inspectAndRecoverProject()` 对 SHA 损坏块、缺失索引与损坏配置快照未报错，已损坏终态项目仍恢复为 `Completed`。 |
| **P1-12** | 新发现 | [AcquisitionService.cpp](../src/acquisition/AcquisitionService.cpp#L729-L798)、[VcpBackend.cpp](../devices/varex4343he/src/VcpBackend.cpp#L201-L212)、[VarexD4343Adapter.cpp](../src/acquisition/VarexD4343Adapter.cpp#L463-L472)、[AcquisitionService.cpp](../src/acquisition/AcquisitionService.cpp#L885-L920) | 连续 CT/线阵等轨迹结束才抽帧，实机 4343HE 超过 13 帧即溢出 256 MB 预算；实机无序号硬触发 FIFO 盲配却打 `trusted=true`；`runLineCt` 解引用 `ms.axis(SZ)->position` 未判空且缺 epoch/尺寸校验。 |
| **P1-13** | 新发现 | [AcquisitionService.cpp](../src/acquisition/AcquisitionService.cpp#L162)、[AcquisitionService.cpp](../src/acquisition/AcquisitionService.cpp#L1216-L1279)、[AcquisitionRuntime.cpp](../src/acquisition/AcquisitionRuntime.cpp#L260) | `waitForCurrentRun(timeout)` 超时后仍无条件 `worker.join()` 可能永久卡死；`impl_->worker` 与 `injectDiskFail` 无锁访问存在并发风险。 |

### B. 文件编解码安全、图像管线并发与数值正确性（6 项）

| 编号 | 位置 | 缺陷与影响 |
| --- | --- | --- |
| **P1-14** | [CtImageCodec.cpp](../src/io/CtImageCodec.cpp#L578-L621)、[CtImageCodec.cpp](../src/io/CtImageCodec.cpp#L119-L146)、[CtImageCodec.cpp](../src/io/CtImageCodec.cpp#L857-L938) | `.mhd` 的 `ElementDataFile` 任意路径/UNC 读取（Windows NTLM 泄露）；`.nii.gz` `gunzipBytes()` 无解压上限（zip bomb OOM）；TIFF 在校验条带字节前按宽高预分配最高 32 GiB 内存。 |
| **P1-15** | [LivePreviewPipeline.cpp](../src/imaging/LivePreviewPipeline.cpp#L47-L50)、[LivePreviewPipeline.cpp](../src/imaging/LivePreviewPipeline.cpp#L167-L168)、[LivePreviewPipeline.cpp](../src/imaging/LivePreviewPipeline.cpp#L222) | `LivePreviewPipeline::create(nullptr)` 后 `worker_` 成为最后持有者在自身线程析构触发 `std::terminate()`；未 stop 则因 `worker_ <-> self` 环永久泄漏线程。 |
| **P1-16** | [ImageProcessingRuntime.cpp](../src/imaging/ImageProcessingRuntime.cpp#L532-L558)、[DenoisingAlgorithms.cpp](../src/processing/DenoisingAlgorithms.cpp#L190-L215) | `deliverProgressThrottled()` 无锁读写栈变量 `lastEmit`/`lastPercent`，被 `MedianFilterAlgo` 在 `cv::parallel_for_` 中多线程并发调用（真实数据竞争 UB）。 |
| **P1-17** | [ImageProcessingRuntime.cpp](../src/imaging/ImageProcessingRuntime.cpp#L568-L609)、[ImageProcessingRuntime.cpp](../src/imaging/ImageProcessingRuntime.cpp#L713-L730) | 非单例运行时析构后队列回调捕获裸 `this`（UAF）；`HeavyOffline` 结束时 `docs_.erase(it)` 抹除 `unregistered` 墓碑使并发 `InteractiveAnalysis` 绕过拦截；无重任务注销文档墓碑不回收。 |
| **P1-18** | [ItkAlgorithms.cpp](../src/processing/ItkAlgorithms.cpp#L144-L158)、[ItkAlgorithms.cpp](../src/processing/ItkAlgorithms.cpp#L338-L621) | `registerImagesItk()` 未接入取消观察器与 `ctx.isCanceled()`；多通道 `cv::Mat` 经 `convertTo(..., CV_32F)` 后被按单通道拷贝 1/3 字节导致错乱。 |
| **P1-19** | [MetrologyFramework.cpp](../src/processing/MetrologyFramework.cpp#L36-L58)、[CalibrationAlgorithms.cpp](../src/processing/CalibrationAlgorithms.cpp#L265-L273)、[CalibrationAlgorithms.cpp](../src/processing/CalibrationAlgorithms.cpp#L581-L594)、[EnhancementAlgorithms.cpp](../src/processing/EnhancementAlgorithms.cpp#L94-L129)、[EnhancementAlgorithms.cpp](../src/processing/EnhancementAlgorithms.cpp#L203-L207)、[ImageCanvas.cpp](../src/ui/components/ImageCanvas.cpp#L710-L835) | `Float32`（`CV_32FC1`）在坏点修复、直方图均衡、反相、大核中值、NLM/BM3D、测量分位数及画布直方图/ROI 自动窗中被误按 8U/16U 解释导致数据损坏或异常。 |

### C. 主程序退出、UI 生命周期、通用框架与发布合规（7 项）

| 编号 | 位置 | 缺陷与影响 |
| --- | --- | --- |
| **P1-20** | [main.cpp](../src/main.cpp#L231)、[main.cpp](../src/main.cpp#L458-L561) | 默认 `quitOnLastWindowClosed(true)` 导致缩托盘后关闭任意浮窗绕过 `closeHandler` 丢失未保存图像与关束告警；`tryFinalizeShutdown()` 缺原子一次性护栏可弹出双份安全告警并重入 `close()`。 |
| **P1-21** | [CtModules.cpp](../src/CtModules.cpp#L1834-L1855)、[CtModules.cpp](../src/CtModules.cpp#L1966-L1976)、[LogPanel.cpp](../src/ui/components/LogPanel.cpp#L54-L73)、[ImageToolDialogs.cpp](../src/ui/dialogs/ImageToolDialogs.cpp#L629-L667)、[ImageWindow.cpp](../src/ui/windows/ImageWindow.cpp#L2237-L2259) | `DeviceModule` 跨线程读 `QPointer` 且队列回调捕获裸 `this`（析构早于 `shell_`）；`LogPanel` 移除 sink 不等待日志线程结束存在 `emit` UAF；多处跨模态文件对话框持有裸 `ImageWindow*`。 |
| **P1-22** | [WorkbenchShell.cpp](../workbench/widgets/WorkbenchShell.cpp#L983-L1001)、[WorkbenchShell.cpp](../workbench/widgets/WorkbenchShell.cpp#L2052-L2067)、[WorkbenchShell.cpp](../workbench/widgets/WorkbenchShell.cpp#L2333-L2377)、[DockFocusFrame.cpp](../workbench/widgets/DockFocusFrame.cpp#L128-L200) | `requestClosePrecheck` 在 `selfGuard` 为空时仍调用 `done(proceed)` 且未拷贝守卫就调用（自毁活跃 `std::function`）；异常/丢回调将永久锁死 `closeGuardInFlight`；`resetToDefaultLayout` 先清文档再检 `defaultOuterState`，异步预审期间新开文档绕过预审；`DockFocusFrame`/`~WorkbenchShell` 析构顺序 UAF。 |
| **P1-23** | [CtModules.cpp](../src/CtModules.cpp#L899-L977)、[RecipeAndMultiImageDialogs.cpp](../src/ui/dialogs/RecipeAndMultiImageDialogs.cpp#L528-L607)、[RecipeAndMultiImageDialogs.cpp](../src/ui/dialogs/RecipeAndMultiImageDialogs.cpp#L964-L980)、[ImageWindow.cpp](../src/ui/windows/ImageWindow.cpp#L1826-L1868)、[CtModules.cpp](../src/CtModules.cpp#L1640-L1648) | `runDocumentCloseGuard` `stepFn` 强引用环泄漏；`~MultiImageStudioDialog()` 泄漏 `activeTaskId_`、未检 `handle.valid()` 卡死按钮；`PresetRecipeDialog` 迟到取消覆写新批 `batchJobId_`；`.raw` 缺 `RawImportOptions` 恢复失败，手动 `Ctrl+S` 持久化空白幽灵标签（R06 残留）。 |
| **P1-24** | [CalibrationAndFftDialogs.cpp](../src/ui/dialogs/CalibrationAndFftDialogs.cpp#L450-L703)、[RecipeAndMultiImageDialogs.cpp](../src/ui/dialogs/RecipeAndMultiImageDialogs.cpp#L1008-L1257)、[RawImportDialog.cpp](../src/ui/dialogs/RawImportDialog.cpp#L449-L479)、[ImageWindow.cpp](../src/ui/windows/ImageWindow.cpp#L1787-L1836)、[ImageCanvas.cpp](../src/ui/components/ImageCanvas.cpp#L632-L857) | 多帧校准/坏点、多图工作台预解码与配准对比、RAW 64 MB 预览、大图像加载与测量提交同步阻塞 GUI 线程。 |
| **P1-25** | [dock.qss](../resources/themes/dock.qss#L141)、[main.qss](../resources/themes/main.qss#L376-L380)、[RawImportDialog.cpp](../src/ui/dialogs/RawImportDialog.cpp#L194) | 浅色 ADS 停靠方向箭头白叠白（1.0:1）；高对比度复选框白勾叠亮青（1.35:1）；RAW 预览框浅色主题暗底暗字（1.1:1）。 |
| **P1-26** | [CMakeLists.txt](../CMakeLists.txt#L355-L394)、[CMakeLists.txt](../CMakeLists.txt#L605-L627)、[LICENSE](../third_party/edges_subpix/LICENSE#L1-L27)、[dependency_registry.md](contracts/dependency_registry.md#L6-L13)、[CtImagePipelineTest.cpp](../tests/CtImagePipelineTest.cpp#L961-L967) | Debug `install()` 仅部署 Release ZLIB/ITK DLL 且硬编码 `z.dll`/`zd.dll`；安装遗漏 **LGPL-2.1** `qt_advanced_docking`、**BSD-3-Clause** `EdgesSubPix`（契约/README 误标 MIT）及 `SARibbon`/`spdlog` 许可；`DisplayPreparationCoalescesAndInteractivePreemptsBatch` 未断言抢占顺序。 |

---

## 四、P2 / P3 级问题摘要

- **历史 P2 遗留**：`R09`（`RunStore` 忽略元数据与 `finalizeNonCompleted` 写盘失败）、`R10`（`ProcessingPresetStore` 写盘失败未回滚内存）、`R11`（`AcquisitionService` 未拒绝焦点/滤片/光阑不符配方）、`R12`（`RunStore` `recipe.json` 缺执行字段）。
- **算法与协议 P2**：`ComBackend::fromWide()` `ERROR_INSUFFICIENT_BUFFER`；`CalibrationCatalog::loadFromFile()` 失败部分覆写内存；`AlarmAuditService::redactSensitiveText()` 漏脱敏 JSON 引号键；`MotionControllerAdapter` 反向轨迹绕过软限位；`CalibrationAlgorithms::rebuildGainMap()` `THRESH_TOZERO` 把 `<=0.05` 清零；`WaveletDenoiseAlgo` 缺 RAII 泄漏与极小图异常；`ImageBuffer::fromCvMatMove` 未检 `refcount==1` 与 `ScratchBufferPool` 计账泄漏；DICOM Explicit-VR 不定长 SQ 错位与 Float64 `mx-mn==+Inf`；`MetrologyFramework` 1D 卡尺无上限与 Steger 忽略极性。
- **框架与 UI P2**：统一进度弹窗 10Hz 销毁重建/无裁剪/重入；`WorkbenchShell` 误用 `isFloating()` 替代 `isInFloatingContainer()` 及浮窗未启拖放；`Logging.cpp` `g_logFile` 竞态/`addSink` 乱序/非 ANSI 路径异常；`SettingsStore` 无锁与静默吞错；`explicitQuitRequested` 取消退出未复位；双 `QSystemTrayIcon`；`LogPanel` 未接 `minimumLogLevel`；`WindowLevelHistogramDialog` 平移缩放反复重算无缓存直方图；`MotionControlPanel` 非 `Idle` 点动未禁用与失活未停点动；`ThemeManager` 强建原生 `winId()`、浅色+高对比度错配及 150% 字号固定高度裁剪。
- **构建、测试与契约 P2/P3**：`WorkbenchKitConfig.cmake.in` `COMPONENTS` 必败且缺 `Qt6::Svg`；子工程 `install()` 污染主安装树；`CMakeLists.txt` 缺 `/W4 /permissive-` 及测试目标 `Qt6::Test` DLL 部署；`CMakePresets.json` 含本机绝对路径；文档 11 处链接指向 gitignored `out/`；`AsyncCloseGuard` 未测 `FloatingWindow` 且缺超时；多处条件跳过断言；`README.md`/`UI_DESIGN_SPEC.md`/设备文档残留 `.ctimg`/七页描述；重型算子补 `ctx.isCanceled()`；`CTStudio.manifest` 补 `<longPathAware>true</longPathAware>`。
