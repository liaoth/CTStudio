# 公共接口登记

- `FreeRunningMove::origin` 由 `FlightOrigin::capture` 从运动快照提取 TR、TX、SZ、DZ 原始累计坐标与同步状态。预定位使用初始值，扫描段使用计划回退终点。模拟及 OPC UA 都拒绝缺失、漂移、控制会话或联动不匹配的起点。停机复核使用各轴 `inPositionTolerance`。
- `save*HardwareConfigFile` 写前校验原始及修改后的 v1 文件，失败不覆盖。`exportCapture` 和 `recoverCapture` 按清单顺序校验快照、分块与索引，缺少索引摘要时拒绝正式导出。XRayWorX 的维护故障结果在故障状态发布后可读，独立关束成功需有新鲜的关闭反馈。

- 面阵 CT 共用 `AreaCapture.cpp` 的探测器准备、轮询和存储。每次启动创建一个 `AreaFrameStream` 校验完整物理帧序列，`areaMotionStatus` 核查运动会话和反馈。`StepFrameWindow` 在到位后计数，`ContinuousFrameStream` 使用前后反馈插值。`AcquisitionService::stepBeamHoldAvailable` 供新建步进配方读取步间出束策略，不能取代运行时安全检查。

## 工作站视图

应用层 `ct::ui::ProjectionDiagram` 使用 Acquisition 或 Reconstruction 视图，仅消费主题与语言，不绑定硬件或算法。工作站启动及快照共用 `applyDefaultStationPanels`。采集模式注册 `ct.station.alarms` 打开 `panel.alarms`，不改变设备状态。无新增外部依赖。

## 面阵连续配方

`AcquisitionService::configureFreeRunning` 根据模式帧率、角范围和投影数量设置速度，区分模拟默认时序和匹配设备的实机标定。自由运行启动调用 startRun，禁止通过 startSavedRun 正式输出。硬件编码器路径继续使用正式采集。PR #21 21c3e192 对恢复进度、分块和已消费投影前缀进行一致性检查。

## 工作站离线入口

`--station-view reconstruction|acquisition` 仅本次生效，分别直达离线 CT 重建或临时模拟面阵步进配方。`single` 仅用于带 `--ui-snapshot` 的首页验收。工作站文件继续用 schemaVersion 1。空路径合法，`WorkstationSettings::receives()` 只在当前模式提供接收文件时成立，`tracksProgress()` 另含配置了共享目录的采集端。未配置时不启动接收或轮询。

## 工作站重建与计算调度

- `readStationJson` 对工作站小型 JSON 统一限制 1 MiB。读取失败返回空对象。`verifiedVolume` 在 Staged 发布前及 Completed 复用前核对扫描编号、会话和索引摘要、切片编号、尺寸、UInt16 位深与 TIFF 条带。reconstruction.json 成功记录增加 width 和 height（像素），缺少尺寸的旧结果保留原目录，启用自动重建时重新计算。
- `ct::recon::ReconComputeLease` 在工作线程协调共享临时目录的进程。在线任务先登记请求，再获取计算锁。离线任务在安全边界重新 acquire，取消或目录错误返回 false。接收端仅在算法确认 Paused 后 release，恢复前重新获取。互斥仅覆盖使用此接口的工作线程。
- `offlineGate` 返回 `SlabGate`，仅供同步导出期间使用。可并发查询 pending。reacquire 只由协调线程在写盘完成且计算工作线程离开后调用。锁和取消标记须覆盖整个调用。回调不写入配方、元数据或恢复签名。
- `reconstructRevision` 复核原结果和绑定，写入独立的 Revision-*.json v1，含 volumeMm、源任务、原输出、配方标识、参数及状态。原 reconstruction.json v1 新增可选 volumeMm。旧记录仍可查看和同步。editableRecipe 仅读取匹配任务及原输出的已完成历史参数。

## 连续面阵帧与轴反馈

- `AcquisitionService::startRun` 在 AreaContinuousCT 显式设置 FreeRunning 和 `freeRunningTiming` 时启用连续自由运行执行器。全模拟与已标定的 P300 全实机路径互斥。`AcquisitionService::configureFreeRunning` 按当前探测器模式和启动时读取的 `FlightCalibration` 生成时序。预检和运行均复核部署配置，不接受配方替代现场标定。未设置扩展时沿用编码器路径。禁止借 `startSavedRun` 导出估算结果。
- 可选的 `freeRunningTiming` 对象包含 version=1、匹配 detectorModeId 的 modeId、latencyNs（0 至 10⁹，严格小于一帧周期）、maxGapNs（正值至 10⁹）、angleToleranceDeg（正值且小于半个投影间隔）、liftToleranceMm（正值至 1）。不提供默认标定。要求每投影一帧，已对准 TR 与 TX，螺旋须有 SZ/DZ 同步确认。角速度为扫描跨度乘每秒帧数再除投影数，升降总量为螺距乘圈数。
- `IMotionController::startFreeRunningMove` 非阻塞启动 `FreeRunningMove`，传入连接代次、带符号转角（度）、升程（毫米）和含加速的持续时间（秒）。可选 rampSec 为从静止线性加速的时长，默认 0，匀速段速度等于位移除以 durationSec − rampSec/2。通过 snapshot 读取进度，stopAll 取消。能力位 supportsFreeRunningMove 默认关闭，未支持的控制器返回 CapabilityUnsupported。运动模拟器与 OPC UA 适配器实现。后者在启动确认后返回，使用有界相对定位，限制 P300 扫描租约和已确认全圈行程。见[命令与反馈](../OPCUA_MOTION.md)。

- `ContinuousLeadIn` 为连续自由运行规划两次有界移动。第一次关束反向定位，第二次按原方向从起点前 10° 连续转至原终点。联动按有符号螺距回退。两段均校验软限位与速度，按各运动轴最严格的加速度上限计算共同加速时长。预留 2° 验速，`ContinuousSpeedGate` 依据带时间的 TR 累计角及速度检查越过起点前至少 1° 稳速，两种速度误差不超过 1%。模拟在起点后启动探测器。实机在预转中启动，`ContinuousSpeedGate::updatePlc` 使用至少三个反馈点和 150 ms 窗口，`ContinuousFrameStream` 的 preRoll 参数仅由实机执行器开启。Accepted 也可表示预转帧已检查并丢弃。实机首帧相位在第一个角间隔内确定，回放与模拟继续用原计划角。旧编码器模拟只修改计划前导角，触发回调仍按有效角生成。
- `ContinuousTrajectory` 按冻结配方、探测器代次、延迟与容差核对时序。回放只负责解析和报告。步进和连续统一使用 `projectionAngleDeg` 和 `projectionLiftMm`，索引从零开始，不重复终点。显式角度表仍只用于步进。
- `ContinuousFrameStream` 为采集工作线程中的被动对象，构造时绑定独立的探测器和运动连接代次。按接收次序串行调用 `feedback` 和 `submit`。Accepted 表示接受反馈，WaitingForFeedback 表示等待右端样本，Estimated 后立即用 `take()` 取走唯一一帧。队列已占用时再投帧会失败。调用方负责超时和停止，结束时调用 `finish()`，仅投影齐全且已取走时返回 Complete。失败和完成均为终态。重连须新建实例。
- `MotionSnapshot.updatedAt` 与四轴时间须一致，均来自进程单调时钟。只提交新的反馈快照。TR 为度，SZ、DZ、TX 为毫米。断线、非 Fresh、连接代次变化、任一轴无效、螺旋同步失效、反馈间距或偏差超限会中断关联。每帧使用 4343HE 适配器输出的紧凑 Mono16 小端数据，要求模式、方向和尺寸一致，检查帧号及可用的硬件序号。每个模式的延迟与反馈间隔单位为纳秒。首尾须有包围样本，禁止外推。
- 输出为 ROI 像素和 BestEffortOrder 估算位姿。hostReceiptNs 保留收帧时间，feedbackNs 为插值区间右端，不等于曝光时间。trustedAssociation 和 settledEncoder 均为 false。禁止将 Complete 当作正式发布许可。

## 桌面工作站与重建配方反馈

- `WorkstationSettings` v1 保存单机、采集和重建模式以及各自的接收文件或进度根。应用数据目录 workstation.json 原子替换，角色在保存时再次校验。WorkstationModule 注册工作站设置和进度面板。重建模式在构造 AcquisitionRuntime 之前分流。
- station.json v1 包含在线标志、心跳、源可用性、错误数和至多 32 项 jobs。切片预览仅保留在进程内的 PreviewBuffer，采集工作站不创建该视图。
- `station_run_v1` 在项目数据库绑定运行编号、扫描配方、组合、模式、轨迹和起始修订号。recipe.json 和 scan_session.json 冻结 stationRecipe。工作站以 `ctstudio-recon-recipe-patch/v1` 交换参数，使用 `station_recipe_v1` 记录各修订，按来源和版本去重。仅接受支持的滤波、条纹和束硬化参数，拒绝 ROI 或几何修改。部署和回执位置见[双机说明](../CT_STATION_RECEIVER.md)。
- `varex4343he::Frame::receivedMonotonic` 为后端生成帧的单调时间。RunStore 按可用性记录 hostReceiptNs、consumerNs、feedbackNs。同一进程的相对时刻仅供时延检查，绝不能将收帧时刻标成曝光时刻。新增字段后需配套重新编译使用 Frame 的适配器。
- `--ct-replay` 读取[离线回放 v1 样例](../examples/ct-replay.json)。报告仅供排查位置关联，publishable 固定为 false。

## 步进接收进程

`ct::station::receive` 读取 v1 配置，用 `ProjectionArchive::advance` 逐块校验 RunStore 的 indexSha256 和 sha256。仅处理已提交的 AreaStepCT，按投影分组写独立 TIFF 和会话日志。receiptSha256 覆盖去掉本字段后由 Qt Compact 序列化并附 LF 的单行记录。session_final.json 的 committedLogSha256 使用重建接口规范化摘要，另存原始日志摘要 logFileSha256。scan_session.json 可选 stationCalibrated 为 false 时完整性校验仍执行，禁止发布。`ComputeControl` 只从调度线程请求让出，算法工作线程确认暂停并执行恢复。两种增量会话使用原子状态更新，避免暂停请求覆盖已完成状态。接口定义见[双机接收说明](../CT_STATION_RECEIVER.md)。

## 桌面交互权限

`UserAuthService::requireEngineeringAccounts()` 由桌面入口启用，启用时退出原会话。禁止以操作员登录、自动登录、新建或设置角色，旧记录保留且不列入可登录列表。会话锁定时保留内部最低权限语义，不影响安全停止。

## 面阵步进轨迹与归档

- `ScanRecipe::trajectory` 通过 `areaTrajectory.version=1` 保存有符号的 `pitchMm`、`liftSpeedMmPerSec`、`txOffsetMm` 与标定零点 `txCenterMm`。TX 由整台平移产生，不写 DX 偏置。步进索引从 0 开始，第 i 个高度增量等于每圈升程乘以总圈数再乘以 i/N，终点不重复曝光。TR 正反向独立于升程正负。
- `MotionSnapshot::verifiedSzDzLink()` 要求同步已确认、控制权在本机、双轴反馈有效。允许 TR 动作，其他轴保持原有约束。采集中丢失确认、位置越界或轴漂移必须中断。仅主机收帧时间的 `FramePoseAssociator` 只提供估计，不能发布为已验证位姿。
- 面阵 CT 归档最后提交 `Acquisition.json`，其中 `projectionPoses` 指向 `ProjectionPoses.jsonl`，`projectionPosesSha256` 覆盖该文件原始字节。每行含版本 1、从 1 开始的投影号、相对文件名、字节数、文件 SHA-256 及同组各源帧的序号、采集代次、实际角度和可用的 TX/SZ/DZ 毫米坐标。TX 偏置要求实测 TX，螺旋要求三者齐全。该索引用于采集追溯，不作为重建会话的提交记录。

## 2026-12-20 全量审计闭环（安全门控 / 校准真源 / 几何冻结 / 配置单入口 / 滤波片与运动契约）

- **统一软急停与断线真值表（A2/A4/N4/N5）**：`F12`、顶部安全横幅与标题栏急停统一路由至 `DeviceManager::emergencyStopAll()`，并发停止双射线源、双探测器（含 `DLine`）与全部运动轴并汇总每路确认结果，任意未确认均锁存 `FaultLocked` 并返回失败。`DeviceManager` 区分未连接/确认关束后的正常断开与会话中意外掉线（意外掉线不视为安全关束）。`X-RAY WorX` 源库 `cancelMaintenance` 失败后仍独立发送 `requestXRayOff`，COM 宽限沿用不推进 `updatedAtMono`。
- **实机校准真源与滤片门控（A1/N3）**：`CalibrationCatalog` 新增 `setPersistencePath()` / `isCalibrationSynthetic()` / `recordDetectorCalibrationResult()`，`verifyCompatibility(..., requireRealCalibration)` 在实机模式下拒绝 `synthetic` 校准（仅不存盘的面阵预览允许带提示查看）；实机 `Offset` 仅记录当前活动组合暗场参考（不伪造平场有效、不覆盖其他组合），实机 `Gain` 完成后写入当前组合有效记录并持久化 `catalog.json`；实机滤波片/模式不匹配在正式 CT 强制阻断。
- **CT 几何单一真源与 P600 边界（N1/N2）**：`AcquisitionService` 在启动保存任务时仅冻结一次 `ScanGeometry::from(TY, DY)` 并同步写入 `RunStore` `geometry.json` 与导出文件；`P600_AREA` 面阵 CT 支持模拟运行，实机显式返回 `CapabilityUnsupported`（待专属 TY/DY 标定）。
- **权限与配置单入口（A5/N6/B2/B3/B6/C1/C2）**：`DeviceManager::saveDetectorImageProfile()` 与 `DetectorImagePage` 双向强制未锁屏 Engineer/Admin + Idle + 审计，并校验旋转/翻转后有效像素范围内的 ROI（`N8`）；`SettingsDialog` 仅未锁屏 Admin 可修改 `defaultStartupRole`，并先校验采集目录创建再提交 `DetectorImagePage`（`N9`）、使用显式页面索引及全量重置（`N10`）。`AcquisitionRuntime` 使用互斥锁保护的 `hardware.json` 读写助手；`DeviceManagementPage` 作为部署配置唯一编辑入口（含 R01 联锁确认弹窗与 `Disconnect All` 错误聚合），`XRayWorXDialog`/`Varex4343Dialog` 仅作只读展示与诊断。自动化一键暗场/增益校准状态机统一收口至 `DeviceManager::runAutoDetectorCalibration()`。`SaveQueuePanel` 复用 `LogModule::pollTimer_`（`makeSaveQueuePanel(bool ownTimer)` / `refreshSaveQueuePanel`）。
- **运动与 15 槽位滤波片契约（A3/A6/B7）**：OPC-UA 在线原生点动期间若 PLC 安全联锁跌落或当前点动轴故障则触发看门狗停轴；所有取消的点位运动均发 `stop()`。模拟运动 `moveAxesSimultaneous` 补齐软限位/速度/故障/DY 干涉检查并对齐 CT 初始化坐标。滤波片轮为 15 槽位（`2.0mmSn=300°` 按 `15°` 递减至 `0.5mmFe=120°`，`W=90°`，`Air=60°`），`TG` 默认 `15 °/s`（上限 `20 °/s`），`TR` 上限 `40 °/s`，直线轴上限 `25 mm/s`。
- **PR #10 审阅补充契约（急停并发/非阻塞、PLC 失联停轴、安全退出顺序、动态缓存预留与未知出束胶囊）**：
  - `DetectorDirectSession::requestStopAsync(reason, externalDetectorStop)` 提供非阻塞急停取消，避免 `F12` 阻塞在探测器工作线程 `join()` 或重复发送 `det->stop()`。
  - `DeviceManager::emergencyStopAll()` / `emergencyStopAllDetailed()` 以共享 `shared_future<EmergencyStopSummary>` 合并并发急停调用并保留逐子系统停机真值（`beamOffResult`、`motionStopResult`、`detectorStopResult`，默认未确认，仅正向确认或明确干净离线时置成功），杜绝多设备同时失败时将失联子系统误报为已确认停止；`emergencyStopAll()` 与 `stopAllMotion()` 区分未配置/干净离线与运行中失联 PLC，运行中失联或停轴后失联均报告停轴未确认并保持 `FaultLocked`。
  - 新增 `ct::AppShutdownCoordinator`（`src/modules/AppShutdownCoordinator.{h,cpp}`，含 `handleShellClose` / `beginExit`）与 `DeviceManager::setShutdownGate(bool)`：操作员确认退出后立即阻塞新任务并独立并行发起硬件安全停止（关束/停探/停轴），早于未保存文档预检（`shell.requestClosePrecheck`）与保存队列弹窗；区分 `HwStopPhase::Running`（未决停机，取消后重试复用且不在主线程 `join()`）与 `FailedWindingDown`（首次停机失败后直接基于 `emergencyStopAllDetailed()` 逐设备结果在后续重试 RPC 与线程等待前即刻投递早期告警，并允许立即发起全新独立 `stopGen` 重试而不被旧代结果污染或重复告警）；文档快照在文档预检成功后、`drainSaveQueue_()` 嵌套事件循环前立即捕获，保存队列仅在 `drainSaveQueue_()` 确认后记录单调提交序号 `SaveStats::submittedSeq` 与失败计数，最终提交不可逆 `discardOnExit()` / 临时文档清理 / 窗口关闭前（含新代先于旧代完成延后收尾路径）核对文档与提交序号漂移，任何新增未保存图像、编辑或新提交保存任务均自动重新预检并允许取消；在 `Prompting` 期间收到停机失败或采集线程超时（`ExitHardwareStopReport` 显式区分 `hardwareStoppedOk()`、`detectorStopResult` 与 `workersFinishedOk()` / `unfinishedTasksDetail`，`main.cpp` 告警同步展示关束/运动/探测器/采集线程四项状态）时立即失效旧预检回调并即时弹出告警；未保存文档退出提示文案同步说明取消仅中止退出且已发起停机继续完成、设备不自动恢复。
  - `ImageSaveService` 改为按物理内存 20%（区间 `1 GiB..16 GiB`）动态计算系统预留内存并提供 `setMemoryReader()` / `computeSystemReserveBytes()`；`DeviceModule` 底部射线源状态胶囊仅在 `Connected + Fresh + 明确 xrayActualOn==false + 联锁正常` 时显示 `Ready`，未知/过期分别明确提示 `Source: Unknown` / `Source: Stale`。

## 2026-12-18 SZ/DZ 同步状态保持

MotionSnapshot.szDzConfirmationRequired 表示 PLC 已同步且当前会话尚未确认。setManualSzDzCoupling 的 confirmExistingEpoch 默认为 0。非零值仅用于确认指定会话已存在的同步，条件变化时拒绝，绝不回退为写入。


## 2026-12-18 D4343 方向与选区

DetectorImageProfile 保存设备方向和按原始宽高索引的 ROI。DetectorImageMap 将校正画面映射回原始像素。VarexD4343Adapter::imageSource 提供最近全幅帧，saveImageProfile 原子写入本机版本 1 JSON。ImageFrame、PreviewImagePacket、LivePreviewInput 携带 imageMap 和预览校正用的 previewSource。入异步保存队列前移除全幅引用。Acquisition.json、Frames.jsonl、output-geometry.json 的 detectorImage 为可选扩展，旧记录继续支持。

## 2026-12-18 面阵接收与停止采集

IXRaySource::beginXRayOff 返回确认 future，S300 立即向 STA 提交请求。IDetector::setLiveRecording(epoch, enabled) 在当前预览代次切换接收策略，返回下一帧序号，0 表示拒绝。DetectorConfigureParams.areaReceiveQueue 在面阵采集和 D4343 独立直采中启用。DetectorSnapshot 提供 peakQueuedItems、lastFrameSequence 和 recordingFifo。PreviewWriter.bindRecording 绑定代次，feed 接收末帧溢出标记。文件结构不变，录制索引使用实际帧序号。

## 2026-12-17 使用说明书

- 新增 `ct.help.manual` 命令（设置页“诊断与关于”分组，F1，`CommandSize::Large`），触发 `ct::UserManualDialog::showManual(parent)`；同一主窗口只保留一个非模态实例，重复触发前置已有窗口（`WA_DeleteOnClose`）。
- 新增 `src/ui/dialogs/UserManualDialog.{h,cpp}`（`ct_application_modules`），使用既有 Qt Widgets / `QTextBrowser`，不新增第三方依赖。章节由 HTML 内的 `<h2><a name="...">` 解析，正文链接支持页内锚点与外部 http/https；UI 字符串使用 `CtStudio` 翻译上下文。
- 新增嵌入资源 `:/ct/manual/ctstudio_user_manual_zh_CN.html`，置于 `resources/resources.qrc`；颜色占位符在载入时由 `ThemeManager` 令牌替换。设置对话框“诊断与关于”页新增 `Open User Manual`（objectName `SettingsManualButton`），通过 `openForCommand("ct.help.manual")` 可定位。
- 说明书内容为简体中文，覆盖全部 Ribbon 页面、面板、对话框、设置页、采集/保存/设备/运动/AEOS/批量处理、快捷键与故障排除，并明确模拟与真机边界、校准限制与未验证范围。

## 2026-12-17 异步图像保存

ImageSaveService 为正式输出和 PreviewWriter 提供共享缓存、按任务串行的写入、失败保留及显式重试。SaveRow 以任务和输出序号标识，序号零用于归档错误。takeChanges 供单个面板增量消费。capture/cacheGiB 默认 64。startSavedRun 在安全收束后允许新任务，waitForCurrentRun 固定等待调用时任务的归档结果，超时可返回 Finalizing。内部 startRun 归档及 AEOS 接口保留原行为。


2026-12-17 正式采集

- UI 配方使用 `AcquisitionService::startSavedRun(recipe, options, id)`，工作线程冻结 `CaptureOptions`，用 RunStore 暂存并校验完整帧，再生成任务结果。旧的 `startRun` 仍保留内部归档。实时预览保存由 `previewWriter()` 单独控制。
- `ScanGeometry::from` 取实际 TY、DY 和面阵模式。此处的标定仅用于 S300 + 4343HE。模拟器的正向轴值代表已有的距离坐标。 `recoverCapture` 只接受完整提交并冻结几何信息的临时任务，写到新目录。

2026-12-17 采集与恢复

- `AcquisitionService::startLivePreview(const ScanRecipe &, std::string *)` 仅接受不存盘的面阵预览，独立启动连续任务。运行中计划帧数为零，进度使用已接收帧数。真实射线源要求工程师权限。普通 `startRun` 的历史零帧语义不变。
- `DeviceManager::connectDetector` 在重连前回收已终止的校正租约，并释放故障驱动会话。故障锁定允许重连源、探测器，仍需单独复位。重连不恢复出束或任务。
- `setManualSzDzCoupling` 在模拟和 OPC 后端均可使用。OPC 后端切换 MAIN.GearStart 并核验 Z 组耦合反馈，V 组仅供诊断，具体条件见 [OPC UA 运动说明](../OPCUA_MOTION.md)。

快速释放点动使用 `CommandRequest::isCanceled` 可选取消谓词；`DeviceManager::jogAxisStart` 将其传入后端。UI 为每次按下持有独立原子标记，松开、掉线或失焦时作废；后端在提交前及参数确认后重新核对，防止异步线程晚到后重新启动。该标记不增加 PLC 断线自动停机行为。

2026-12-17：`OpcUaMotionOptions::trSpeedLimitDegPerSecond` 独立于线速度（0.01…25，默认 0.5），配置格式仍为 1；新增无凭据诊断路径。MotionSnapshot 新增 connectionEpoch、reconnectPending、monitoringDegraded、commandStateUnknown、reconnectAttempts、readTimeoutCount、lastReadLatencyMs、connectionDetail。DeviceManager 增加 disconnectMotionOnly，手动等待预算按距离／速度计算并检查数值溢出。renewJogIntent 为兼容空操作，原生 JogSpeed/Jog_F/Jog_R 不再依赖 300 ms 意图；真正断线清除本地意图、自动只读重连，不重放写入。点位运动仍保留 25 ms 看门狗。具体边界以 [OPC 说明](../OPCUA_MOTION.md) 为准，替代下列历史点动／不重连／TR 0.5 限制。

2026-12-16 速度／角度调整：`commissioningSpeedLimit` 的直线速度合法范围扩至 (0,25] mm/s，角速度仍单独限制为不超过 0.5 °/s；新增严格布尔配置 `trFullRotationEnabled`，仅显式确认的 TR 可解除初次 ±10° 调试范围，TG 不受影响。`IMotionController`、适配器和 `DeviceManager::moveTrModulo` 新增手动 0…360° 最短路径定位；真实后端在同一工作线程读取当前位置、换算并执行相对通道。原绝对定位、累计坐标与扫描契约不变。

2026-12-16 OPC UA：新增 `OpcUaMotionOptions` 和独立无 QWidget 后端；`RuntimeOptions::motionOpcUa`、版本 1 hardware.json 的 `motion` 段按设备启用，不自动连接。`AxisId` 追加 SCX/SCZ/TG，原 `kAllAxes` 与七轴扫描快照保持不变，`kManualAxes` 和 `auxiliaryAxes` 承载手动辅助轴。`AxisState` 增加逐轴质量、时间、就绪、软／硬限位、方向许可及能力字段，`MotionSnapshot::plcSafety` 共享 PLC 状态。`DeviceManager` 新增独立运动连接、相对运动、公共复位、手动 SZ/DZ 耦合及 `renewJogIntent`；后者只有未锁屏工程师／管理员的空闲会话可续期。点动300 ms意图过期停止续发，保持独立25 ms看门狗。详见 [OPC UA](../OPCUA_MOTION.md)。

2026-12-08 AEOS 集成：`AcquisitionService::autoExposure()` 持有无 QWidget 的 `AutoExposureSession`；所有控制入口与在途步骤强制未锁屏 Engineer/Admin，停止/取消不要求权限。`CalibrationCatalog` 提供签发档案导入与语义摘要；`DetectorSnapshot::contextRevision` 跟踪连接/配置/启动上下文，正常停止不清零；`RunStore` 保存 AEOS 上下文、结果报告及摘要。UI 在 `DeviceModule`、`AcquisitionControlPanel` 及 `ImageCanvasOverlayPainter` 接线，配方应用不等于审批或启动。详见 [AEOS 实现](../AEOS_IMPLEMENTATION.md)。

AEOS 复审（2026-12-03，已闭环归档）追加 `DetectorSnapshot::contextRevision`（Varex 连接/配置/启动尝试递增，stop 不清零；不支持时为 0，AEOS 拒绝使用），Measurement 的 detectorContextRevision/purpose 与 Metrics 的 maxTransmission/validStatistics。完整搜索不得以电流外推失败当排除证明；ROI 通过记录按坐标/版本/参考帧及参数重新匹配。Profile 可选 minLowSignalAreaPixels 默认 4，须按工艺目标标定。详见 [AEOS 实现](../AEOS_IMPLEMENTATION.md)。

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
| CPU图像处理管线 | src/imaging（`ct_image_pipeline`：`ImageHistoryStack.h`、`ImageBuffer.h`、`ImageDocument.h`、`ImageProcessingRuntime.h`、`LivePreviewPipeline.h`、`DisplayPreparationService.h`） | 严格无QWidget/无ADS/无厂商SDK；引用计数不可变像素缓冲（`fromCvMatMove` 校验单引用）与256 MiB上限空闲Scratch池；`ImageDocument::sourceEpoch()` 区分换图与普通编辑并用于 `markSavedToFile` 拒绝过期保存回调，`rawImportOptions()`/`setRawImportOptions()` 持久化 `.raw` 导入参数；统一取消令牌/每文档唯一pending替换/版本校验/结构化异常屏障/线程安全≤10 Hz进度节流与 `alive_` 异步收束；有界单流实时预览（无强引用环、析构安全、支持 8/16/32F 过滤输出）；启动一次性设置OpenCV/ITK算子线程上限 `max(1, floor((H-2)/3))` |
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

## 原始像素与批量处理（2026-12-14 v2 升级）

- `ct::io::ImageDataDescriptor` 以不可变共享对象挂在 `LoadedCtImage` 和 `ImageBuffer` 上，新增 `isSigned()`、`isFloat()`、`hasCalibration()`、`calibrated()`、`rawFromCalibrated()`、`nativeDataPtr()`、`nativeRowStrideBytes()`、`typeMinimum()`、`typeMaximum()`。`ImageBuffer` 完整支持 9 种灰度格式（含 4 字节 `UInt32`、`fromNativePlane()`、`withNativeMetadata()`、`toRawPixelType()`、`fromRawPixelType()`），`withNativeMetadata()` 对大图保持 UI 线程 O(1) 非阻塞，精确双精度统计由 `ImageDocument::computeBufferStats()` 后台异步计算并按缓冲版本缓存。
- `OpenGLImageViewport` 扩展为 3 套 GLSL 330 Core 着色器（`sampler2D`、`isampler2D`、`usampler2D`）加整数偏移减法，原生渲染 9 种格式；`ImageWindow` 状态栏统一展示类型/有效位/类型范围/实际范围/W/L，悬停明确区分原始值、标定值与 `屏幕灰度 x/255`，工具栏新增范围预设菜单与 DICOM 标定单位切换。
- `ct::io::ImageCodecRegistry` 扩展 `readDicomCompressed()`（GDCM 压缩回退）、`readCompressedMetaImage()`（ITK 压缩回退）、统一选项重载 `readTiff(..., const ImageDecodeOptions &, bool *outRoiApplied)`（支持 `TIFFClientOpen` 内存流解码、局部 ROI 跳过无关条带与免 `display()` 批处理模式）与零像素解码快速头校验 `verifyHeader()`；Windows 下 GDCM 读写与校验统一改用宽字符流（`std::filesystem::path(path.toStdWString())` + `SetStream()`），配合 `resources/CTStudio.manifest` 声明 `<activeCodePage>UTF-8</activeCodePage>` 全面打通 GDCM/ITK/libtiff 跨代码页 Unicode 路径；`writeTiff()` 统一输出无压缩大条带 TIFF（`COMPRESSION_NONE` + `TIFFWriteEncodedStrip`），`writeVolume()` 对 `.mha`/`.mhd`/`.nii` 显式关闭压缩（仅 `.nii.gz` 启用 GZip）；`EncodedImage` 新增 `deidentify`、`hasWindowPreset`、`windowCenter`、`windowWidth`、`modality`，`writeDicom()` 显式写入 3D `Origin` 与去标识化标签；`CtImageCodec` 统一以 `ImageDecodeOptions`（含 `ImageDecodeOptions::forBatch()`）重载 `loadCtImageFile()` 与 `loadRawBinaryImage()`（支持预读内存流、DICOM/RAW 局部 ROI 行读取与免 `display()`），新增 NIfTI-1 `qform` 四元数几何回退与无压缩 TIFF 整行 `memcpy` 加速读取；`ImageDataDescriptor.h` 提供统一 `computeNativeRange()` 统计函数及小端满位宽 `unpack()` `memcpy` 快路径与 `unpackRoi()`。
- `ct::proc::BatchProcessingPlan`（JSON v2，向下兼容 v1）新增 `forceRawInput`、`createJobFolder`、`preserveDirectoryStructure`、`addSequenceNumber`、`commonInputRoot`、`outOfBounds`（`Reject`/`Clip`/`Skip`）、`deidentifyDicom`、`strictCudaVerify`、`verifyPixels`（默认 `false` 快速头校验，可选开启并行逐像素回读校验）、`memoryBudgetPercent`（`10%～90%`，默认 `75%`）与瞬态 `retryOnlyInputs`；批处理引擎按职责拆分为 5 个内部模块（`BatchExecutionInternal.h`、`BatchStorageScheduler.cpp`、`BatchFramePipeline.cpp`、`BatchCudaBridge.cpp`、`BatchProcessing.cpp`，零 `QWidget` 依赖），统一由 `computeIoSchedule()` 驱动免管理员权限 HDD/SSD 介质自适应调度（HDD 1 路顺序大内存预读流水线 `mem * 50%`、SSD 最高 64 路读/64 路写）、两阶段全内存驻留（`≤ mem * 75%`，含 CUDA 阶段 3 内存直推与 `Float32→UInt16/8` 向量化映射）、纯转格式/ROI 零拷贝直通（`CPU (zero-copy)`）、按 `std::max(1, threads / actualWorkers)` 动态分配 OpenCV 内部线程，`queryCudaDevice()`、`analyzeConversionPreview()`、`inspectOutOfBounds()`、`isCustomRawPath()`，支持 `display.map` 显示映射/伪彩导出、扁平时间戳目录输出，以及 `ct::proc::cuda::ResidentSession` / `FrameAccumulator` 多算子显存常驻 CUDA 加速。
- `BatchStudio` 按职责拆分为 `BatchPreviewWidgets.h`（`MiniHistogramWidget`、`ScaledRgbPreviewWidget`）、`BatchStudioInternal.h`、`BatchStudioTabs.cpp`（5 页签与方案同步）与 `BatchStudio.cpp`（主壳/列表/预览/执行），扩展可选 `BatchTaskHooks`（含 `openInMainWindow`）接入 `WorkbenchShell` 底部任务栏，内置原生 `ImageWindow`（`BatchPreviewImageWindow`，`setEmbeddedPreviewMode(true)`）与 ROI 双向同步，并新增 `showBatchStudioWithPlan()` 接收 `MultiImageStudioDialog::onSendToBatchRequested` 传递的配准/拼接/HDR 方案；`ImageWindow` 新增 `isFullStatusVisible()`/`setFullStatusVisible()` 与 `ImageCanvas::compactProbeReadout()`/`setCompactProbeReadout()`（持久化于 `AppSettings::showFullImageStatus()`）；`BatchProcessingPlan` 新增完整配准/拼接/HDR 选项及 `BatchProcessingEngine::previewBuffer()`/`previewGroupBuffer()`；`CtImageCodec` 新增 `isCustomRawCandidatePath()` 与 `detectCustomRawFormat()` 配合 `FileExplorerPanel`/`ImageModule::recentRawByDir_` 支持 `.raw`/`.rvct` 单双击零弹窗直开；`DirectoryModel::sort()` 改用后台线程池对已加载节点内存重排（不重扫磁盘）。`WorkbenchKit` 与设备/IO/处理层保持零 `QWidget` 违规依赖。

详见 [批量处理说明](../NATIVE_BATCH.md)。

## Varex 4343HE 完整集成（2026-12-16，`feat/varex4343he-integration`）

- `DomainTypes.h` 与 `DeviceInterfaces.h`：`DetectorModeCap` 补充 `analogGain`；`DetectorSnapshot` 补充 `description`、`selectedModeId`、`calibrationInfo`（`available`/`nativeCode`/`offsetMedian`/`gainMedian`/`vendorTimestamp`）、`calibrationProgress`（`DetectorCalibrationStage`、`completedFrames`、`totalFrames`、`isGainCalibration`）与 `supportsTemplateManagement`；`IDetector` 新增默认可回退虚接口 `query()`、`setCorrections()`、`cancelCalibration()`、`exportCalibrationTemplate()`、`importCalibrationTemplate()`。
- `VarexD4343Adapter`：`devices/varex4343he/CMakeLists.txt` 公开定义 `VAREX4343HE_HAS_VCP_BACKEND`（`1`/`0`）；`D4343AdapterOptions` 新增 `connectTimeoutMs`；新增 `options()`、`updateOptions()`（仅断连态可切换真机/模拟与目录）、只读本地路径/PE x64 依赖诊断 `diagnoseOptions()` 及按配置源隔离工作副本生成器 `suggestedWorkingDirectory()`；完整对接 `query`/`setCorrections`/`cancelCalibration`/`exportCalibrationTemplate`/`importCalibrationTemplate`，并修复实机待机状态新鲜度与先选模式再下发校正顺序。
- `DeviceManager`、`DetectorDirectSession` 与 `AcquisitionRuntime`（零 `QWidget` 依赖）：新增 `connectSimulatedDevices()`（混连模式下仅自动连接模拟子系统）、`connectDetector()`/`disconnectDetector()`/`queryDetector()`/`configureDetector()`/`setDetectorCorrections()`/`startDetectorCalibration()`/`confirmDetectorCalibrationXRay()`/`cancelDetectorCalibration()`（停止/取消无条件放行，不受角色与锁屏限制）/`syncDetectorCalibrationLease()`/`exportDetectorTemplate()`/`importDetectorTemplate()`；新增 `DetectorDirectSession` 通过 `DeviceManager` 独占探测器租约（`allowXRay=false, allowDetector=true, allowMotion=false`）实现无射线单帧/有限帧/RAD 软触发/连续实时预览并经 `AcquisitionService::submitExternalPreview()` 接入 `ImageWindow`；新增 `saveD4343HardwareConfigFile()` 原子持久化 `hardware.json` 与 `reconfigureD4343()`；`main.cpp` 在交互启动且已配置真实 4343HE 时经 `DeviceModule::triggerStartupD4343AutoConnect()` 异步尝试连接，失败回退未连接并明确提示。
- UI 与国际化：升级 `DetectorAuxPanel`（连接/断开、刷新、模式/帧率/触发/三项硬件校正开关、抓拍/实时预览/停止/RAD 软触发与 4343HE 管理中心入口），新增三页 `Varex4343Dialog`（连接与诊断 / 硬件校准 / 模板管理）及设备页 Ribbon 命令 `ct.device.varex4343`，并同步 `translations/ctstudio_{zh_CN,en_US}.ts` 与 `tools/check-repository.py`。

## X-RAY WorX S300 (X-COM) 完整集成（2026-12-16，`feat/varex4343he-integration`）

- `XRayWorX::Core`（`devices/xrayworx`）：`Backend.h` 新增 `isComBackendAvailable()` 以区分编译期启用 `ComBackend.cpp` 与占位 `ComUnavailable.cpp`。
- `DomainTypes.h` 与 `DeviceInterfaces.h`：`SourceMaintenanceKind` 扩展 `Refresh`/`CenterAll`；新增 `SourceOutControlMode`、`SourceTubeState`、`SourceActionInfo`、`SourceAccessState`；`SourceCapabilities` 与 `SourceSnapshot` 尾部追加完整 PLC 遥测/包络/维护/访问权及 `tubeHardwareInterlockReady()`；`IXRaySource` 新增默认可回退虚接口 `query()`、`configureAdvanced()`、`runMaintenanceWithOptions()`、`cancelMaintenance()`。
- `S300XComSource`（`devices/s300_xcom`）：线程安全托管 `xrayworx::Source`；新增只读本地 COM/ProgID/IP 诊断 `diagnoseOptions()` 与 `detectLocalXComDefaultIp()`（绝不修改 COM 注册表、绝不连机）；新增 `currentOptions()`/`updateOptions()`（仅断连态可重配）；新增默认关闭的 `allowTubeInterlockWithoutSafetyIo` 显式安全开关。
- `DeviceManager`、`AcquisitionService` 与 `AcquisitionRuntime`（零 `QWidget` 依赖）：新增 `connectSource()`/`disconnectSource()`/`querySource()`/`setSourceParametersAdvanced()`/`runSourceMaintenanceWithOptions()`/`cancelSourceMaintenance()`/`manualSourceXRayOn()`/`manualSourceXRayOff()`（紧急关束与取消维护无条件可达，不受角色与锁屏限制）；默认严格坚守 R01（未接实机 SafetyIO 时拒绝真实出束/维护），仅在工程师/管理员显式启用 `allowTubeInterlockWithoutSafetyIo` 且射线源本体 PLC 硬件联锁/真空/冷却/就绪全通过时放行；新增 `saveS300HardwareConfigFile()`、`reconfigureS300()` 与启动异步只读自动连接 `s300StartupAutoConnect()`。
- UI 与国际化：升级右侧 `SourceControlPanel`（连接/断开、刷新、S300 中心入口、权限/射线管健康遥测与实机预热二次确认），新增三页 `XRayWorXDialog`（连接与诊断 / 遥测与参数控制 / 维护与安全）及设备页 Ribbon 命令 `ct.device.s300`，同步 `translations/ctstudio_{zh_CN,en_US}.ts` 与 `tools/check-repository.py`。

## 代码审计加固与工作站 UI 商业级改版（2026-12-16，`feat/varex4343he-integration`）

- `CalibrationCatalog`（`src/acquisition/CalibrationCatalog.{h,cpp}`）：新增 `updateExpectedSourceSerial()` 与 `updateExpectedDetectorSerial()`，由 `AcquisitionRuntime::reconfigureS300()` / `reconfigureD4343()` 实时同步当前组合及默认校准记录的期望序列号（不覆盖人工导入的外部校准）。
- 核心与驱动安全加固：`xrayworx::Source::~Impl()` 锁内调用 `requestInterrupt()` 并在 STA 线程析构前清空回调以消除 UAF；`ComBackend::readTelemetry()` 在 `TargetPower` 模式下独立采集/换算微安电流；`VcpBackend` 支持超内存预算有限帧采集自动切换有界环形缓冲流式停止；`VarexD4343Adapter::query()` 保留已配置帧率/触发与硬件校正状态；`VarexD4343Adapter` 与 `S300XComSource` 新增 `connectInFlight` 锁保护防重配竞态；`DeviceManager` 实现按租约作用域分域评估安全门禁、`emergencyStopAll()` 同步取消进行中的 4343HE 校准、协作租约晋升/切换/断连完整清零状态，并容忍只读确认关束源的组合切换；`AcquisitionService` 在 `AreaStepCT`/`AreaContinuousCT` 统一复用模式帧率钳位、校正继承与慢帧超时计算，且 `prepare()` 失败后强制执行 R03 关束确认、`requestStopOrAbort()` 同步取消在途源预热。
- 共享设计系统与界面精简：`resources/themes/main.qss` 扩展全局令牌化原语（`DeviceHeroBar`、`MetricTile`、`StatusChip`、`DeviceCallout`、`StepPill`、`DeviceLogView`、`PanelMonoValue`）并修正 `#PanelNote[semanticRole]` 样式特异性；`UiPrimitives.{h,cpp}` 新增零抖动属性更新 `setPropertyIfChanged()`；`IconManager.{h,cpp}` 新增 `iconOnPrimary()` 与零轮询抖动 `bindDynamic()` 保障主色按钮图标对比度与主题自适应重着色；`DeviceModule` 新增 `prepareForShutdown()` 与 `forceDevicePanels` 强制刷新并在析构前安全 `detachRuntime()` 各面板；`SourceControlPanel` 补齐 S600 大/小焦点包络切换与切组合同步；`XRayWorXDialog` 与 `Varex4343Dialog` 完成析构安全中断、完整权限门禁、助记符转义与 `CtStudio`/`CtDynamic` 全量中英文翻译。
- OPC-UA PLC 安全联锁接入与单实例硬件启动保护（2026-12-17）：`SafetyMonitorAdapter` 新增 `attachMotionPlcMonitor()` / `onPlcMotionUpdate()`，`OpcUaMotionController` 新增 `setSafetySnapshotCallback()`（经 `MotionControllerAdapter::setPlcSafetyCallback()` 转发，独立于 `worker` 的 25 ms 看门狗线程触发，零死锁），将真实 PLC 的 `doorClosed` / `doorKeyPermit` / `emergencyStopReleased` / `interlockReady`（默认 2500 ms 新鲜度）映射进 `ISafetyMonitor` 参与出束门控，`DeviceManager::realSourceInterlockPermitted()` 同步叠加射线源本体冷却/真空/联锁校验；`DeviceModule` 新增基于 `QLockFile` 的进程单实例锁 `tryAcquireHardwareInstanceLock()` 与统一启动自连入口 `triggerStartupAutoConnectAll()`（含只读 `triggerStartupMotionAutoConnect()`），检测到已有 CTStudio 实例运行时跳过全部实机自动连接。
- 统一设备管理中心、工作台精简、14 槽位 TG 滤波片与 CT 初始化（2026-12-17）：`WorkbenchShell` 新增通用可点击左下状态栏胶囊 `setStatusPillClickHandler()`；`DeviceModule` 注册中心标签页 `ct.device_manager`（`DeviceManagementPage`，统一管理 PLC/S300/4343HE 连接与部署参数，不含运行参数）及左下角 3 枚设备状态胶囊体（`dev.plc`、`dev.source`、`dev.detector`）；标题栏右上 `SafetyStatusBanner` 精简为账号管理、锁屏、故障复位与全链路软件急停（F12，同时关束/停采/停轴）；`FilterChangerAdapter` 升级为 14 槽位 `[FilterTypes]` 并绑定 PLC `TG` 轴（行程 `-115°…305°`，默认速度 `5 °/s`、上限 `20 °/s`），控制界面移入 `SourceControlPanel`；`IMotionController` 新增 `moveAxesSimultaneous()` 与 `DeviceManager::initializeCtPosition()` 实现 `[FX300PositionInit]` 四轴并发 10 mm/s 归位；`DeviceManager::canManualMotionOperate()` 放开非运动占用采集期（实时预览/DR）手动操轴；`DetectorAuxPanel` 新增一键全校正及暗场/增益/坏点单独校正；`UserAuthService::applyStartupDefaultRole()` 与 `AppSettings::defaultStartupRole()` 支持设置启动默认登录权限。
- PR #10 十一轮审阅安全与退出契约加固（2026-12-20/21）：`DeviceLease` 新增 `switchGeneration`、`IXRaySource` 新增非阻塞入队同步准入钩子 `setBeamAdmissionExecutor()`（`S300XComSource`/`S600Source` 接入，提交入队与租约撤销共享 `DeviceManager::impl_->mutex` 同一同步边界，设备 I/O 等待位于锁外）；`xrayworx::Source` 与 `S600Source` 紧急关束/断开在队列同步边界内递增 `offGeneration`、作废并立即以 `Canceled` 完成全部已排队未执行的 `requestXRayOn` future 且保持 OFF 队首优先级；`DeviceManager` 新增 `switchGeneration()`、`verifyLeaseActive()`、`emergencyStopAllDetailed()`（`EmergencyStopSummary` 分项保留源/轴/探测器停止真相）与 `setShutdownGate()`，且 `forceSystemStateForCoordinator(state, leaseId)` 校验活动租约；将组合切换中活动源预期关束瞬态的防误锁容忍严格收窄至后台看门狗（`pollWatchdogSafetyGate()`），共享 `checkRuntimeSafetyGate()` / `checkRuntimeSafetyGateScoped()` 在 `Switching` 期间永不返回成功且真实联锁/非活动源异常/过期反馈优先于瞬态判定；`AcquisitionService::requestResume()` 及全部 7 处出束前校验租约与切换代次，收尾阶段在同一锁下原子快照 `abortRequested`/`abortReason`/`injectedAbortError` 保留并发急停真实故障；`AppShutdownCoordinator` 与 `ImageSaveService::SaveStats::submittedSeq` / `ImageModule::captureDocumentExitSnapshotTokens()` 保障安全退出先停机再排空并在延迟退出前重检新增脏文档/保存作业。

## 架构整理 PR 1：永久护栏、领域头拆分、跨文件去重与构建解耦（2026-12-21，`codex/arch-p1-guardrails-dedup-cmake`）

- **永久架构护栏与自动门禁**：新增 [ARCHITECTURE_GUARDRAILS.md](../ARCHITECTURE_GUARDRAILS.md)（接入根 `AGENTS.md`、`docs/README.md`、`docs/contracts/execution_contract.md`），明确产品边界与非目标（不做 3D CT 重建/体渲染）、未来 CT 采集配方 + 面阵 ROI + SQLite 演进路线及防膨胀红线；`tools/check-repository.py` 新增自动化架构边界检查（禁止无 Widget 层包含 `QWidget`/`QtWidgets`、禁止 `WorkbenchKit` 泄漏 `ct::`/业务头、强制检查 `ARCHITECTURE_GUARDRAILS.md` 存在与 `DeviceCenterHelpers.h` 零裸中文）。
- **领域头文件按职责拆分**：将 1,260 行 `src/acquisition/DomainTypes.h` 拆分为 6 个低耦合子头（`AcquisitionErrors.h`、`DeviceTypes.h`、`MotionTypes.h`、`SampleFrameTypes.h`、`ScanRecipeTypes.h`、`AuditTypes.h`），`DomainTypes.h` 保留为兼容聚合头，零破坏既有调用方。
- **跨文件重复收口**：新增 `src/processing/FilterAlgorithmHelpers.h`（收口 5 个算法文件重复的计时/结果/取消/错误/混合样板，取消文案统一走 `QCoreApplication::translate("CtStudio", "Operation canceled")`）、`BatchExecutionInternal.h` 共享 `prepareFrameGeometryAndRoi()`（收口 `BatchFramePipeline` 与 `BatchCudaBridge` 重复的几何/ROI 准备逻辑）、`src/ui/dialogs/DeviceCenterHelpers.h`（收口 `Varex4343Dialog`/`XRayWorXDialog` 指标卡片/步骤徽章/忙态关闭确认）与 `src/ui/components/AsyncPanelCommand.h`（RAII 析构自动 `join`、UI 线程安全回调的 `ct::detail::panels::AsyncPanelCommand`，消除 `components -> dialogs` 反向包含），并将 `ConnectionState`/`UserRole`/`PairId`/`SystemState` UI 显示文本统一收口至 `src/ui/components/StatusPanelsInternal.h`。
- **CMake 分层解耦与构建期 DLL 修复**：将 UI 装配层细分为 `ct_app_foundation`（设置/i18n/通知/主题/图标/基础原语与 Qt `.rcc` 资源，零 `ct_acquisition_core` 链接依赖）、`ct_image_core`（画布/视口/图像窗）、`ct_device_ui`（设备与采集面板/设备中心/AEOS）、`ct_image_dialogs`（纯图像工具/校准/批处理中心/文件浏览，真零采集链接依赖）与 `ct_application_modules`（顶层模块与设置/登录/手册）；`CtAutoExposureTest` 仅链接 `ct_device_ui`、`CtPluginHostTest` 解耦 `ct_image_core`；`cmake/CopyRuntimeDlls.cmake`（校验 `.dll` 后缀防止静态 triplet 误拷贝 `.lib`）与 `CMakeLists.txt`（manifest 追踪 `OPEN62541`、`$<$<CONFIG:Debug>>` 匹配多配置生成器、为 `CtOpcMotionTest`/`AeosProfileTool`/`MotionCommissioningTool` 挂接 `ct_opencv_dlls`）补齐构建期 `open62541.dll` 与 OpenSSL DLL 拷贝，无新增第三方依赖。

## 架构整理 PR 2：IO 编解码按格式拆分、ImageHistoryStack 归属规整与 ImageModule 瘦身去重（2026-12-21，`codex/arch-p2-io-modules`）

- **按格式拆分 `ct_image_io`（零 `QWidget` 依赖）**：将 2,201 行 `src/io/CtImageCodec.cpp` 拆分为内部共享头 `src/io/CtImageCodecInternal.h` 与 6 个独立实现单元：`src/io/DicomCodec.cpp`、`src/io/NiftiCodec.cpp`、`src/io/MetaImageCodec.cpp`、`src/io/TiffCodec.cpp`、`src/io/RawBinaryCodec.cpp` 及统一分发入口 `src/io/CtImageCodec.cpp`（227 LOC），保持 `CtImageCodec.h` 公开 API 与全部安全边界 100% 不变。
- **规整 `ImageHistoryStack` 归属**：将 `ImageHistoryStack.h` 由根 `src/` 移至 `src/imaging/ImageHistoryStack.h` 并由 `ct_image_core` 归入无 Widget 的 `ct_image_pipeline`，同步更新 `ImageDocument.h`、`ImageWindow.h` 与 `CMakeLists.txt`。
- **`ImageModule` / `RibbonBuilder` 去重与职责拆分**：将 331 行空工作区引导组件独立拆出为 `src/ui/components/EmptyWorkspaceGuideWidget.{h,cpp}`，将 405 行文档关闭预审与退出快照逻辑独立拆出为 `src/modules/ImageModuleCloseGuard.cpp`；在 `ImageModule` 内收口 3 处重复的 `BatchTaskHooks` 组装（`makeBatchTaskHooks()`）、2 处重复的序列灰度范围统计（`computeSequenceRange()`）及 2 处重复的无损保存状态回调（`saveWorkingImageWithStatus()`，补齐 `alive_` 生命周期守卫）；同步将 `ImageModuleCloseGuard.cpp` 与 `EmptyWorkspaceGuideWidget.cpp` 纳入 `tools/check-repository.py` 的零裸中文门禁。

## 架构整理 PR 3：面阵 ROI / 前置定位分层、SQLite 配方与历史库及采集核心拆分（2026-12-21，`codex/arch-p3-acquisition-sqlite`）

- **`ScanRecipeTypes` 分层与全部面阵 ROI / 可选前置定位**：在 `src/acquisition/ScanRecipeTypes.h` 中扩展 `CtScanPattern`、`AreaScanRoi`、`PreScanAxisTarget`/`PreScanPositioning`、`RecipeTemplateRecord`、`ScanQueueItemStatus`/`ScanQueueItem` 与 `RunIndexFilter`；在公共面阵帧链路 `applyAreaRecipeRoi()` 中统一对全部面阵扫描（`AreaPreview`、`AreaDR`、`AreaStepCT`、`AreaContinuousCT`）执行像素裁剪并同步修正 `DetectorImageMap`（确保 `ScanGeometry::vg()` 输出准确主点偏移与投影尺寸）；支持可选 `PreScanPositioning` 在冻结 `ScanGeometry` / `RunStore` 之前安全移轴就位（并在预检中校验轴状态与速度）。
- **SQLite WAL 持久化（零 `QWidget` 依赖，`Qt6::Sql`）**：新增 `src/acquisition/AcquisitionDatabase.{h,cpp}` 与 `src/acquisition/ScanRecipeJson.cpp`，以 `<projectRoot>/ctstudio.db`（WAL 模式 + 每次操作独立 RAII 连接）实现 `RecipeRepository`（配方模板 CRUD、不可变已批准配方版本历史、多工位扫描队列）与 `RunIndexStore`（可筛选扫描历史索引），同时保持 `approved_recipes.json` 的 Fail-Closed 兼容及每次扫描 `<projectRoot>/runs/<runId>/` 目录完全自包含；`RunStore` 统一复用规范序列化 `recipeToJson()`；`CMakeLists.txt` 与 `cmake/CopyRuntimeDlls.cmake` 同步链接 `Qt6::Sql` 并部署 `Qt6Sql.dll` 与 `sqldrivers/qsqlite.dll`。
- **核心巨石文件按职责拆分**：将 3,208 行 `DeviceManager.cpp` 拆分为 `DeviceManagerInternal.h`、`DeviceManager.cpp`、`DeviceManagerDevices.cpp`、`DeviceManagerMotion.cpp`、`DeviceManagerSafety.cpp`；将 3,323 行 `AcquisitionService.cpp` 拆分为 `AcquisitionServiceInternal.h`、`AcquisitionService.cpp`、`AcquisitionRecipeCatalog.cpp`、`AcquisitionWorkflows.cpp`；将 7,676 行 `tests/CtAcquisitionTest.cpp` 拆分为 `CtAcquisitionTestHarness.h`、`CtAcquisitionTest.cpp`、`CtAcquisitionDeviceAndRbacTest.cpp`、`CtAcquisitionSafetyAuditTest.cpp` 与 `CtRecipeRepositoryTest.cpp`。

## 架构整理 PR 4：设置页模块化与非阻断目录校验、AppSettings 按域整理、LoginDialog 焦点加固与 WorkbenchShell 瘦身（2026-12-22，`codex/arch-p4-ui-settings-shell`）

- **`AppSettings` 按域整理（100% 兼容外观）**：新增 `src/AppSettingsTypes.h` 定义 `AppearanceSettings`、`WorkspaceSettings`、`FileAndImageSettings`、`ProcessingSettings`、`MetrologySettings` 与统一 `ThemeMode` / `CloseAction` 枚举，并在 `AppSettings` 暴露对应按域读写快照接口，保留既有全部扁平接口零破坏兼容。
- **`SettingsDialog` 按 15 页模块化拆分 + 方案 1 分级非阻断目录校验**：将 2,466 行 `src/ui/dialogs/SettingsDialog.cpp` 拆分为共享内部头 `SettingsDialogInternal.h`、壳层与持久化主文件 `SettingsDialog.cpp`（~570 LOC）及 3 个按域页面实现单元（`SettingsGeneralPages.cpp`、`SettingsImagingPages.cpp`、`SettingsSystemPages.cpp`）。对「打开图像目录 / 导出图像目录 / 校准目录」采用实时非阻断红框提示（`validationState="error"` + tooltip），区分未改动历史失效目录（静默放行，绝不阻断保存其他设置）与本次主动输入的不存在路径（提供「创建并保存 / 仍保存路径 / 取消」，并在 `mkpath` 失败时仍提供降级保存或取消选项），同步补全中英文 `.ts` 词条。
- **`LoginDialog` 激活与布局加固**：`LoginDialog::showEvent()` 主动执行 `raise() + activateWindow()` 并异步聚焦当前活动输入控件；登录与改密两套 `QFormLayout` 显式启用 `AllNonFixedFieldsGrow`。
- **`WorkbenchShell` 瘦身与 QSS 统一下发**：将 630 余行文档生命周期、标签固定重排、关闭预审守卫与分屏浮动逻辑拆出至 `workbench/widgets/WorkbenchShellDocuments.cpp`（纳入 `tools/check-repository.py` 零裸中文门禁且零 `ct::` 泄漏）；收口 `WorkbenchShell.cpp` 内重复的 Ribbon / Dock `setStyleSheet()` 下发为 `applyRibbonStyleSheetTargets()` 与 `applyDockManagerStyleSheet()`。

## 架构整理 PR 5：全量 UI i18n 清零、翻译助手统一、门禁加固与文档/发布收官（2026-12-22，`codex/arch-p5-i18n-contracts-release`）

- **统一翻译入口**：在 `src/i18n/TranslatorLoader.h` 新增 `ct::i18n::tr(const char *, ...)` 与 `ct::i18n::trDynamic(const QString &)`，消除 `LogAndSettingsModules.cpp`、`MotionControlPanel.cpp`、`UserManualDialog.cpp`、`SettingsDialog.cpp`、`SettingsSystemPages.cpp` 中重复定义的局部 `t()`/`trSync` 辅助函数。
- **全量剩余 UI 对话框零裸中文迁移**：将 `SettingsDialog.cpp`、`SettingsGeneralPages.cpp`、`SettingsImagingPages.cpp`、`SettingsSystemPages.cpp`、`AutoExposureDialog.cpp`、`DisplayAnalysisDialogs.cpp`、`ImageToolDialogs.cpp`、`CalibrationAndFftDialogs.cpp`、`RecipeAndMultiImageDialogs.cpp` 共 **784 处**裸中文 `QStringLiteral` 迁移至 `ct::i18n::tr(...)`；同步将 `FilterParameterDialog`、`PresetRecipeDialog` 与 `SettingsImagingPages` 中的算法名称/描述/参数标签/单位/枚举项/提示统一接入 `ct::i18n::trDynamic()` 并修复英文预设栏、复选框与枚举下拉裁切；补齐 `translations/ctstudio_zh_CN.ts`（2,607/2,607）与 `translations/ctstudio_en_US.ts`（2,590/2,590，覆盖全部 25 项算法的 `CtDynamic` 词条）。
- **永久仓检门禁加固**：将上述 10 个文件（含 `SettingsDialogInternal.h`）全部纳入 `tools/check-repository.py` `migrated_i18n_files` 清单，后续任何提交引入裸中文 `QStringLiteral` 均由 CI 自动阻断。

## 永久工程契约治理、可插拔诊断包与说明书同步（2026-12-22，`codex/governance-contracts-diagnostics-manual`）

- **九大永久工程契约固化**：在根 `AGENTS.md`、`docs/README.md`、`docs/ARCHITECTURE_GUARDRAILS.md` 与 `docs/contracts/` 新增并锚定 5 份专项契约（`ui_window_contract.md`、`logging_diagnostics_contract.md`、`settings_extension_contract.md`、`user_manual_contract.md`、`reliability_concurrency_contract.md`），覆盖 UI/窗口统一、全链路日志与诊断包、设置零膨胀扩展、使用说明书强制同步、错误处理/安全/持久化/并发/插件与交付 DoD。
- **可插拔离线诊断包注册表（无 Widget）**：
  - 新增 `src/diagnostics/DiagnosticRegistry.{h,cpp}`（`ct::diag::DiagnosticRegistry`、`ScopedDiagnosticProvider`、`redactSensitiveText`、`sanitizeDiagnosticEntryName`），支持多模块线程安全注册脱敏诊断提供者、锁外异常隔离与路径穿越/禁用文件拦截。
  - 新增 `src/diagnostics/StandardDiagnosticProviders.{h,cpp}`（`registerStandardDiagnosticProviders`），随离线诊断包自动输出 `settings-snapshot.json`、`runtime-state.json`、`storage-health.json`、`plugins-inventory.json`；扩充 `system-info.json`（含逻辑核数、构建 ABI、内核版本），异常提供者或被拒条目写入 `diagnostics-warnings.json` 不阻断整包导出。
- **软件使用说明书同步**：同步更新 `resources/manual/ctstudio_user_manual_zh_CN.html`（12.10/12.12 面阵 ROI 与前置定位及 SQLite `ctstudio.db`、17.3/17.8 分级非阻断目录设置、20.2/20.3/20.4 扩展诊断包明细与双语状态、附录 C/D），全程保持 `@TOKEN@` 零硬编码色值。
- **CI 自动化棘轮门禁（`tools/check-repository.py`）**：升级为目录级自动零裸中文扫描（覆盖全部 `src/ui/`、`src/modules/`、`workbench/widgets/`，**历史白名单已全部清零**）、零内联 `setStyleSheet()` 门禁（仅放行 `ThemeManager.cpp`）、零按钮/复选框/页签单 `&` 助记符门禁（**历史白名单已全部清零**）、永久契约存在性与说明书零硬编码色值检查，以及 `src/` & `workbench/` 生产代码 `≤800 LOC` 反膨胀棘轮。

## 全仓 P1 + P2 合规整改闭环（2026-12-22，`codex/compliance-p1-p2-closure`）

- **全链路规范日志埋点与诊断包补全**：将 `ct_logging` 接入无 Widget 后端库（`ct_acquisition_core`、`ct_image_io`、`ct_image_processing`），在批处理启停/结果（`batch.engine`）、CUDA 显存/算子回退 CPU（`cuda.fallback`）、SQLite 打开/校验失败（`storage.sqlite`）、后台异步保存失败（`acq.save_queue`）、图像编解码写失败（`io.codec`）与设置保存（`settings.dialog`）补齐结构化日志；在 `StandardDiagnosticProviders` 新增 `gpu-cuda-info.json` 与 `batch-summary.json`（由 `BatchProcessingEngine::lastJobDiagnosticSummary()` 提供线程安全摘要），合计 6 大内置诊断提供者。
- **最后两处 UI 白名单归零与画布叠色统一**：
  - 将 `BatchStudio.cpp`（73 处）、`BatchStudioTabs.cpp`（135 处）与 `BatchPreviewWidgets.h`（1 处）共 **209 处**局部 `t(en, zh)` / `batchText` 双轨文案全部迁移至 `ct::i18n::tr(...)` / `ct::i18n::trDynamic(...)` 并同步补齐 194 条中英文 `.ts` 词条，删除全部局部翻译助手。
  - 修复 `DeviceManagementPage.cpp` 剩余 5 处按钮英文单 `&` 助记符（`Apply and Save`、`Diagnostics and Maintenance...`、`Diagnostics and Templates...`）并补齐中文译文；清空 `tools/check-repository.py` 的 `legacy_bare_cjk_allowlist` 与 `legacy_mnemonic_amp_caps`。
  - 在 `src/ui/theme/ThemeManager.h` 扩展 `CanvasOverlayPalette`（挂载于 `VisualPalette::overlay`），将 `ImageCanvasOverlayPainter.cpp`（33 处）与 `CalibrationAndFftDialogs.cpp`（5 处）的科学画布/FFT 叠色全部统一收口至 `theme::visualPalette().overlay`。
- **原子写入与说明书全同步**：将剩余 3 处裸文件写入（`ImageCodecRegistry.cpp` RAW 写入、`DisplayAnalysisDialogs.cpp` 灰度剖面 CSV、`ImageToolDialogs.cpp` 测量 CSV）升级为 `QSaveFile` 原子提交；同步补齐 `ctstudio_user_manual_zh_CN.html` 中未压缩 TIFF、强制自定义 RAW 批量导入、纯转换/ROI 零拷贝快路径及 `gpu-cuda-info.json`/`batch-summary.json` 明细。

## PR #11–#17 复审修复

- 采集层的 RunStore 使用进程内 detail::RunWriteLease。写入初始清单前登记运行目录，终态发布后或实例销毁时释放。恢复流程只检查已存在且没有活动写入者的清单，包括独立 AEOS pass。没有新增持久化标记，不影响崩溃后的启动恢复。
- io::detail::publishRawFile 在目标目录暂存 RAW，通过原生不覆盖重命名发布。已存在的目标和并发发布冲突均返回失败。没有新增第三方依赖。
- AsyncPanelCommand 捕获设备工作回调异常，以一次失败结果通知 UI，不转发异常原文，不改变设备联锁。设置窗口可注入仅接受路径的 DirectoryProbe，回调在后台执行，不得访问控件。
- DiagnosticAttachment、sanitizeDiagnosticEntryName 的输入边界见[日志与诊断契约](logging_diagnostics_contract.md)。二进制附件和关闭脱敏的附件会被拒绝。

### PR #18 复审补充

- RunStore::createRun 在初始清单和首对分块文件全部就绪后才接管目录租约。失败时关闭已打开的文件并清除实例路径，磁盘清单和临时文件留给恢复流程。已有活动运行时拒绝重复创建。injectCreateFailureForTest 仅供离线测试，在初始化阶段一次性模拟清单或首个索引打开失败。
- Varex 的故障状态变化、错误事件与快照在同一个锁范围内发布，维持原有事件顺序和队列容量。校准结束后应先确认设备结束校准，再同步维护租约并检查系统状态。

- **在线/离线统一重建会话协议与 TX `tau` 增量重建（`feat/online-streaming-recon-tx-offset`，依赖 PR #20）**：
  - 新增协议文档 [recon_session_v1_protocol.md](recon_session_v1_protocol.md) 及测试夹具 `tests/fixtures/recon_session_v1/{tx_offset_cbct_minimal,helical_minimal}`，固化 `ctstudio-recon-session/v1`（`scan_session.json` + 1-based 追加式 `projections.committed.jsonl` + `session_final.json`），支持 4343HE 多模式（`modeId`/`binX`/`binY`/`validBits`/`configuredFrameRateHz`/`appliedCorrections` 防重复暗平场）、TX 三元组与方向单次换算、螺旋双轴独立基准与同步校验。
  - 新增无 Widget 投影源 `ReconSessionTypes.h`、`ReconProjectionSource.{h,cpp}`、`ReconOfflineProjectionSource.cpp`：`IProjectionSource`（`CommittedStreamProjectionSource` + `OfflineDatasetProjectionSource`）严格只读 B 端本地会话文件、容错 JSONL 末行半写、全字段去重/冲突检测、独立验证 `session_final.json` 加密摘要（不盲信 `publishable`），且仅持有 `Committed` 水位与会话 `Processed` 进度完全解耦。
  - 新增 `TxOffsetConfig`（`effectiveTauMm()` 方向与水平翻转仅应用一次）、`LeapIncrementalSession.{h,cpp}`、`LeapIncrementalBatchKernel.cpp`、`LeapIncrementalStage2.cpp`、`HelicalIncrementalSession.{h,cpp}`、`HelicalIncrementalStage2.cpp` 与 `ReconSessionHelpers.cpp`：实现圆周/TX 偏置 FDK 1 帧前瞻分批增量累加（支持非均匀角度、360° 开/闭接缝、跨圈、显存受限 Slab 延后补算）、螺旋固定全程坐标系按层段（`kHi+1` 邻帧就绪即算）在线重建；支持 `RawCounts`/`CorrectedCounts`（显式 `calibrationScale.effectiveAirI0 > 0`，缺失入 `WaitingForCalibrationScale`）/`NormalizedTransmission`/`LineIntegral` 四类强度域；严格阻断未完成 Stage-2 全量 RAR/iBHC/MAR 时发布正式结果（`PendingRecompute` / `publishable=false`）并在 Stage-2 真实重算完成后放行；提供 `basePixelWidthMm*binX` 与 `declaredMagnification` 校验、`computeRoiValidReconCoverage()`（圆周/TX 重叠/螺旋首尾与 Tam-Danielsson 截断检测）、在线/离线统一的尺度不变 L2/L1 锐度自动 COR（`computeScaleInvariantCorSharpness`，覆盖圆周/TX/螺旋三模式并仅落重建任务态不改不可变 `scan_session.json`），以及纯重建参数回传载体 `ReconRecipePatch`（`ctstudio-recon-recipe-patch/v1`，严格排除采集几何/ROI/TX/历史快照）；全面保留旧离线目录兼容。

## 统一 CT 重建架构与 LLNL/LEAP 一期 + 二期闭环（2026-12-26，`feat/unified-leap-cbct-recon`）

- **CMake 与 LEAP 隔离集成**：新增 `cmake/LeapIntegration.cmake`（`FetchContent` 锁定 `63c954454415f4e4d5f0a7b2fb8c63700c52f842`，支持 `FETCHCONTENT_SOURCE_DIR_LEAP` 与 `LEAP_GPU=NVIDIA|None` 自动/手动选择），以静态库 `ct_leap_core` 封装纯 C++/CUDA 核心并仅向无 Widget 静态库 `ct_recon` `PRIVATE` 暴露，严禁业务层或 UI 直接 `#include` LEAP 头文件；同步在 `cmake/CopyRuntimeDlls.cmake` 与 `CMakeLists.txt` 补齐 `cublas64_*.dll` / `cublasLt64_*.dll` 及 LEAP `LICENSE`/`NOTICE` 打包。
- **统一无 Widget 领域与后端契约（`src/processing/recon/`）**：
  - `ReconTypes.h` & `ReconPhase2Helpers.{h,cpp}`：定义 `ReconModality`（`ConeBeam`/`Helical`/`FanBeam`/`Laminography`）、`ReconBackendKind`、`FanDetectorType`/`FanInputLayout`、`ClTrajectoryMode`/`ClReconAlgorithm`、`BhcMaterialPreset`、`ReconGeometry`（含自由角度表、偏置/短扫、螺旋参数与 `ModularViewPose` 逐帧矢量几何）、`DarkFlatConfig`、`ArtifactPipelineOptions`（RAR / BHC+iBHC / FS-MAR+NMAR）与 `IReconBackend`（含正投影 `forwardProjectVolume`）；提供 BHC 预设/强度↔多项式双向换算、杯状伪影度量、自动金属阈值估计、CL 轨迹生成、`poses.csv` 解析与单图 2D 正弦图读写。
  - `LeapReconBackend.{h,cpp}`、`LeapReconBatch.cpp`、`LeapPhase2Solvers.{h,cpp}` 与 `LeapCorCalibrator.cpp`：封装 `tomographicModels`，统一支撑 CBCT（360°/Parker 短扫/Half-Fan 偏置、5 种 FDK 滤波核、SF/VD 投影器）、Fan-Beam（平面/弧面、多帧目录与单张 2D 正弦图）与 Laminography CL（旋转倾角/平面圆周/`poses.csv`、FBP-CL 与 OS-SART+TV 迭代），以及双材料迭代 iBHC、FS-MAR/NMAR、Z-Slab 分块异步写盘、两阶段亚像素 COR 标定、一键自动 BHC 评估与正投影 `forwardProjectVolume`。
  - `ReconArtifactStages.{h,cpp}`：可插拔伪影管线，落地投影去环（`ProjectionStripeMedian`、`LeapFastRing`）、单材料/LEAP BHC、双材料迭代 iBHC（`DualMaterialIterative`）与金属伪影抑制（`FsMar`、`Nmar`）；提供 `validateArtifactPipelineOptionsForModality()`，对 `VoMultiScaleReserved` 及螺旋未支持的 MAR/iBHC/LEAP Huber-TV 显式返回 `Unavailable`。
  - `ReconDatasetIO.{h,cpp}`、`ReconResumeIO.cpp`、`ReconScheduler.{h,cpp}`：支持 CTStudio 采集目录（`output-geometry.json`/`geometry.json` + `angles.csv` + `Projections/`）、`.rvct` + `config.tsk`、`header.ini`、单图 2D 正弦图、`poses.csv`、TIFF 与多类型/字节序/文件头偏移 RAW 自动识别；完整继承 PR #19 六项工程底线（写前 SHA-256 全参数含二期配置任务签名校验、条带级 TIFF 完整性检验、暗/亮场缓存键失效与精确维度守卫、真实 `OutputBitDepth` + LEAP 工作区主存预算与 `memoryInsufficient` 保护、运行时预取窗口联动、异步写盘显式按值捕获）。
  - `ReconRouter.{h,cpp}`：统一路由 `ConeBeam`/`FanBeam`/`Laminography → LeapReconBackend`、`Helical → NativeHelicalBackend`（保留原生 C++/CUDA 精确 Katsevich 引擎并新增螺旋投影条纹中值去环 + GPU/CPU 单材料 BHC）；提供全模态 `estimateAutoBhcStrength()` 与 `registerReconDiagnosticProvider()` 离线诊断快照（`ct-recon-unified.json`）。
- **统一 CT 重建工作台 UI**：原地升级 `HelicalReconStudio*` + 新增 `ReconStudioCbctParams.cpp`、`ReconStudioArtifactsTab.cpp`、`ReconStudioBatchQueue.cpp`，保留 Ribbon ID `ct.recon.helical`（`Ctrl+Alt+H`）并升级显示名称为「CT 重建」（`CT Reconstruction`）；按模态动态呈现 CBCT/Fan/CL/Helical 几何面板、暗场与 RAW 参数、重设计的「伪影修正」页签（材料预设 + 0–100% BHC 强度滑块 + 一键自动 BHC + 折叠 `c0/c1/c2` + 双材料 iBHC + FS-MAR/NMAR 自动金属检测），以及支持单条全自动/手动预配置切换的「批量队列」页签；同步更新 `translations/ctstudio_{zh_CN,en_US}.ts` 与 `resources/manual/ctstudio_user_manual_zh_CN.html`。
- **多扫描批量重建队列与亚像素高精度 COR**：
  - 无 Widget 批量队列核心 `src/processing/recon/ReconBatchQueue.{h,cpp}`：`discoverScanDirectories()`、`resolveBatchItemOutputDir()`、`computeExpandedFourAngleRoi()`（四角度叠加包络外扩 +5% 与 Z 方向底部防截断外扩）、多 Z 探针 + 峰值防削顶显示范围估计、每项独立全自动/手动覆写（几何/COR/ROI）、`writeBatchQueueSummaryJson()`（`QSaveFile` 原子提交）与 `runReconBatchQueue()`。
  - `HelicalCorCalibrator.cpp` 与 `LeapCorCalibrator.cpp` 统一采用 `sharpness / tv` 抗噪归一化锐度与三点二次抛物线亚像素峰值插值，批量队列强制 `previewBinFactor=1` 与 `0.25 px` 精扫。
