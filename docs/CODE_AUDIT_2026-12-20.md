# CTStudio 代码审核与闭环总台账（2026-12-20）

## 1. 范围与清理口径

- **基线**：本地 `main`（基于 `9866c1fb` 及其后本地提交），本次按用户确认的 6 项 `/grill-me` 决策一次性完成原台账 **25 项问题（A1–A6、B1–B7、N1–N6、N8–N11、C1–C2）** 的全部代码闭环、回归测试、全量离线验证、本地分批提交与唯一安装目录部署。
- **本文件定位**：全仓库**唯一活跃**的代码审核与闭环台账。
- **总体结论**：全部 25 项离线软件与安全门控缺陷均已闭环并通过 Release CTest 9/9、Debug 核心 CTest 8/8、独立设备库 `xrayworx` 3/3 与 `varex4343he` 3/3、中英文 `--ui-snapshot`（各 26/26）与 34 张截图视觉复核；**真实硬件/PLC/COM/出束/安全回路仍须在现场逐项执行实机验收**（离线测试不替代实机放行）。

## 2. 已清理的 8 份历史已闭环审核与计划文档

2026-12-20 按用户确认清理 8 份已全部闭环或被本台账完整接管的历史文档，原文可在 Git 历史（`git show 9866c1fb:docs/<文件名>`）或本机 gitignored 备份目录 `out/acceptance/docs-cleanup-20261220/` 查阅：

| 原文档 | 涵盖范围 | 闭环状态 |
| --- | --- | --- |
| `PROJECT_CODE_REVIEW_2026-11-30.md` | R01–R12 设备授权、故障锁存、原始帧留存、恢复与阻塞 UI | 已于 2026-12-03 Phase A–D 全部闭环并合入 `main` |
| `CODE_REVIEW_CONSOLIDATED_2026-12-02.md` | I01–I12 + I09a/I09b 图像管线、TIFF 编解码、实时预览与快捷键 | 全部已修复并合入 `main` |
| `PROJECT_CODE_REVIEW_2026-12-02.md` | 全仓库 4 P0 / 26 P1 深度审查 | 全部已于 2026-12-03 Phase A–D 闭环并合入 `main` |
| `PROJECT_REMEDIATION_PLAN_2026-12-02.md` | Phase A–D 整改施工方案 | 全部阶段已完工 |
| `CODE_REVIEW_46FA92CC_2026-12-03.md` | F01–F04 及四轮复审补强（联锁回调排空、暗平场/坏点独立合并、MHD 路径、中文日志） | 全部已修复并合入 `main` |
| `AEOS_REVIEW_2026-12-03.md` | AEOS 搜索/局部质量/ROI 证据/取消租约复审缺陷 | 全部已修复并合入 `main` |
| `UPGRADE_MASTER_PLAN_2026-12-03.md` | Stage 0–5 架构升级总纲（vcpkg/CI、安全横幅、RBAC、GPU、插件、i18n/Token） | Stage 0–5 全部 `[x]` 完工 |
| `CODE_AUDIT_2026-12-17.md` | 12-17 初轮未推送代码审核（A1–A6、B1–B7、C1–C3） | 已由本台账完整接管并逐项更新核对状态 |

> 保留的 4 份独立交付/实机验收记录（非缺陷审核清单）：[OPCUA_MOTION_ACCEPTANCE_2026-12-16.md](OPCUA_MOTION_ACCEPTANCE_2026-12-16.md)、[OPCUA_MOTION_REWORK_2026-12-17.md](OPCUA_MOTION_REWORK_2026-12-17.md)、[UI_DESIGN_ACCEPTANCE.md](UI_DESIGN_ACCEPTANCE.md)、[USER_MANUAL_2026-12-17.md](USER_MANUAL_2026-12-17.md)。

---

## 3. P0 清单闭环状态（6/6 已闭环）

| 编号 | 状态 | 类别 | 闭环落点与验证证据 |
| --- | --- | --- | --- |
| **A1** | **已闭环** | 安全/标定 | `CalibrationCatalog` 增加 `setPersistencePath()` / `isCalibrationSynthetic()` / `verifyCompatibility(..., requireRealCalibration)`，实机模式严格拒绝 `synthetic` 校准（仅不存盘 `AreaPreview` 允许带提示查看）；`AcquisitionRuntime` 启动自动加载并持久化 `projectRoot/catalog.json`。回归：`CtAcquisition.AuditRegressionRealCalibrationGateDisconnectTruthEStopAndSimMotion`。 |
| **A2** | **已闭环** | 安全/关束 | `DeviceManager` 区分未连接 / 确认关束后正常断开（`isSourceCleanlyOffline`）与会话中意外失联；意外断线在 `manualSourceXRayOff`/`manualXRayOffAll`/`evaluateRuntimeSafetyGateScoped` 中永不判为 `safeOff` 并锁存 `FaultLocked`。回归：`CtAcquisition.AuditRegressionRealCalibrationGateDisconnectTruthEStopAndSimMotion`。 |
| **A3** | **已闭环** | 安全/运动 | `OpcUaMotionController` 在线原生点动期间若 PLC 安全联锁跌落或当前点动轴出现故障则看门狗自动停轴（保持无人为点动心跳，断线重连零写入）；`move()` / `moveSimultaneous()` 所有取消与异常退出路径均发送 `stop()` 清零命令位。回归：`OpcMotion.AuditRegressionJogInterlockDropAndCancelledMoveStop`。 |
| **A4** | **已闭环** | 安全/急停 | `F12`、`SafetyStatusBanner` 与标题栏急停统一收口至 `DeviceManager::emergencyStopAll()`，并发停止双源、双探测器（含 `DLine`）与运动轴，汇总全部停止结果，任一未确认锁存 `FaultLocked` 并返回失败。回归：`CtAcquisition.SafetyStatusBannerReflectsIdleXRayFaultAndAsyncRecovery`、`CtAcquisition.AuditRegressionRealCalibrationGateDisconnectTruthEStopAndSimMotion`。 |
| **A5** | **已按用户策略闭环** | 权限安全 | 依据用户 `/grill-me` 明确产品需求（单机专用工作站“目前全部默认 admin”），保留无阻塞默认 `Admin` 启动体验；同步收紧 `SettingsDialog` 修改 `defaultStartupRole` 仅限未锁屏 `Admin` 权限。若未来迁移至多用户审计环境，可改为默认 `Operator` + 登录弹窗。 |
| **A6** | **已闭环** | 模拟保真 | `MotionAndAuxAdapters` 对齐模拟默认软限位至合法包络（支持 CT 初始化目标 `DZ -863.31 / SZ -862.01 / TX -201.53 / DX -341.04`），并为模拟 `moveAxesSimultaneous()` 补齐逐轴配置/使能/故障/速度/软限位与 DY 干涉检查。回归：`CtAcquisition.AuditRegressionRealCalibrationGateDisconnectTruthEStopAndSimMotion`。 |

---

## 4. P1 清单闭环状态（13/13 已闭环）

| 编号 | 状态 | 类别 | 闭环落点与验证证据 |
| --- | --- | --- | --- |
| **B1**（含原 N7） | **已闭环** | 完备性/版本控制 | 全部修改与原 15 项未跟踪源码/资源/文档文件按模块整理并提交至本地 `main`（无未跟踪源码，不执行 `git push`），`python tools/check-repository.py` 与 `git diff --check` 均通过。 |
| **B2** | **已闭环** | 安全/并发配置 | `AcquisitionRuntime` 抽出全局互斥锁保护的 `updateHardwareConfigFileLocked()` 序列化 `hardware.json` 读-改-写；`DeviceManagementPage` 作为部署配置唯一可编辑入口并补齐 R01 硬联锁二次确认弹窗，`XRayWorXDialog`/`Varex4343Dialog` Tab 0 收敛为只读展示 + 跳转按钮。回归：`CtAcquisition.AuditRegressionRealCalibrationGateDisconnectTruthEStopAndSimMotion`（3 线程并发写 `hardware.json`）及 `CtVisual` 深浅色截图。 |
| **B3** | **已闭环** | 冗余/状态机 | 自动校准编排状态机统一下沉至 `DeviceManager::runAutoDetectorCalibration()`（取消与急停共用原子取消标志）；`DetectorAuxPanel` 改为薄调用（减少约 117 行重复状态机），`Varex4343Dialog` 保留分步人工确认入口。回归：`CtAcquisition.AuditRegressionRealCalibrationGateDisconnectTruthEStopAndSimMotion`。 |
| **B4** | **已闭环** | 生命周期/响应性 | `SettingsDialog` 采集目录磁盘空间检查改为 200 ms 防抖异步线程 + `QPointer`/代次校验；`XRayWorXDialog`/`Varex4343Dialog` 增补 `closeEvent` 活动任务确认，并移除 `~XRayWorXDialog()` 中的 GUI 线程同步关束阻塞等待。 |
| **B5** | **已闭环** | 国际化（i18n） | `SaveQueuePanel.cpp`、`LogAndSettingsModules.cpp` 与 `SettingsDialog.cpp` 采集缓存/目录/快捷键冲突文案全部迁至 `QCoreApplication::translate("CtStudio", ...)` 并补全 `ctstudio_{zh_CN,en_US}.ts`（`lrelease` 零告警）；`tools/check-repository.py` 新增 4 文件并扩展裸中文 `setText/setPlaceholderText/addItem/addItems/addAction` 扫描。注：历史未迁移的 `FilterParameterDialog` 与 `SettingsDialog`「诊断与关于」卡片保留后续单独 i18n 清理记录。 |
| **B6** | **已闭环** | 错误处理 | `DeviceManagementPage`「断开全部」聚合 `D4343` / `S300` / `PLC` 三路断开返回值，任一失败明确汇总设备名与错误消息返回失败。 |
| **B7**（含原 N12） | **已闭环** | 文档一致性 | 统一更新 `docs/OPCUA_MOTION.md`、`docs/contracts/interface_registry.md`、`docs/UI_DESIGN_SPEC.md`、`resources/manual/ctstudio_user_manual_zh_CN.html` 与 `OpcUaMotionController.cpp`：确认直线轴 `≤25 mm/s`、`TR ≤40 °/s`、`TG` 默认 `15 °/s` / 上限 `20 °/s`、**15 槽位**滤波片轮（`2.0mmSn=300°` 至 `0.5mmFe=120°` 步进 `15°`，`W=90°`，`Air=60°`）。 |
| **N1** | **已闭环** | 功能缺口/回归 | `AcquisitionService` 支持模拟 `P600_AREA` 面阵 CT 几何计算；实机 `P600_AREA` 面阵 CT 显式返回 `CapabilityUnsupported`（待专属 TY/DY 零点标定）。回归：`CtAcquisition.AuditRegressionRealCalibrationGateDisconnectTruthEStopAndSimMotion`。 |
| **N2** | **已闭环** | 数据一致性 | `AcquisitionService` 仅计算并冻结一份 `ScanGeometry::from(TY, DY)`（含 `0.139 × bin` 像元尺寸），同步写入 `RunStore` `geometry.json` 与全部导出文件。 |
| **N3** | **已闭环** | 安全/标定 | `CalibrationCatalog::recordDetectorCalibrationResult()` 严格仅更新当前活动组合/模式/滤片槽：`Offset` 仅记录 `hasDarkReference=true`（不伪造 `hasFlatReference`/`valid`、不波及其他组合），`Gain` 完成后置 `valid=true` 并落盘 `catalog.json`；实机正式 CT 滤片不匹配强制阻断。回归：`CtAcquisition.T07`、`AuditRegressionRealCalibrationGateDisconnectTruthEStopAndSimMotion`。 |
| **N4** | **已闭环** | 安全/关束 | `devices/xrayworx/src/Source.cpp` 在 `disconnect()` 与 `requestXRayOff()` 中无论 `cancelMaintenance()` 成败均独立下发 `backend->requestXRayOff()`，并 fail-closed 透传取消错误。回归：`xrayworx.core`（`testCancelMaintenanceFallbackAndStaleCarryover`）。 |
| **N5** | **已闭环** | 安全/新鲜度 | `ComBackend` 宽限沿用保持原 `updatedAtMono = lastFreshAt_`；`Source::tick()` 遵循 `updatedAtMono` 并在超出 `staleThreshold` 后立即降级 `fresh=false`/`xrayActualOn=nullopt`。回归：`xrayworx.core`（`testCancelMaintenanceFallbackAndStaleCarryover`）。 |
| **N6** | **已闭环** | 权限/数据完整性 | 新增 `DeviceManager::saveDetectorImageProfile()` 强制校验未锁屏 Engineer/Admin + Idle 并写入审计日志；`DetectorImagePage::apply()` 统一经此入口保存。回归：`CtAcquisition.AuditRegressionRealCalibrationGateDisconnectTruthEStopAndSimMotion`、`AeosReview.AuditRegressionDetectorImageRoiValidationRoleGuardAndInvalidLabel`。 |

---

## 5. P2/P3 清单闭环状态（6/6 已闭环）

| 编号 | 状态 | 类别 | 闭环落点与验证证据 |
| --- | --- | --- | --- |
| **N8** | **已闭环** | 校验/持久化 | `DetectorImageProfile::load()` 与 `save()` 按旋转/翻转后真实 `fullW()/fullH()` 严格校验 ROI 边界；`DetectorImagePage` 旋转变更时夹紧已有 ROI，并通过 `refreshFromRuntime()` 响应探测器身份键变化。回归：`AeosReview.AuditRegressionDetectorImageRoiValidationRoleGuardAndInvalidLabel`。 |
| **N9** | **已闭环** | 事务/交互 | `SettingsDialog::saveToSettings()` 先完成 `capture.prepare()` 校验再调用 `imagePage_->apply()`，杜绝半提交；`DetectorImagePage` 持有 `invalidLabel` 并在成功保存后隐藏。回归：`AeosReview.AuditRegressionDetectorImageRoiValidationRoleGuardAndInvalidLabel`。 |
| **N10** | **已闭环** | 完整性/脆性 | `SettingsDialog` 使用显式 `detectorImagePageIndex_` / `algorithmsPageIndex_` 替代 `nav_->count()-2/-1` 魔法索引；「文件与图像」页整页重置同步恢复 `captureDirectory`/`captureDr`/`captureCt`/`captureCache`。 |
| **N11** | **已闭环** | 测试覆盖 | 补齐 `DetectorImage` 运行中 apply 拒绝、Operator 越权拒绝、四旋转×双翻转组合全幅提取、旋转越界 JSON 读/写拒绝及无效提示复位隐藏专项回归。 |
| **C1** | **已闭环** | 冗余/设计令牌 | `SaveQueuePanel` 改为 `makeSaveQueuePanel(bool ownTimer)` + `refreshSaveQueuePanel()` 复用 `LogModule::pollTimer_` 单一定时器；`ThemeManager` 新增 `@R_PILL` 设计令牌替换 `resources/themes/main.qss` 中 3 处硬编码 `border-radius: 10px`。 |
| **C2** | **已按定向策略闭环** | 可维护性 | 完成高风险核心职责抽离：`AcquisitionRuntime` 互斥配置写入助手、`DeviceManager::runAutoDetectorCalibration()` 与统一 `emergencyStopAll()`；避免高风险机械式拆文件。 |

---

## 6. 本轮已确认落地的改善项

- **PLC / 安全 / 日志可靠性加固（2026-12-20）**：PLC 新鲜度窗口提升至 `2500 ms`（读完成打戳 + 连续 2 次瞬时读错容忍 + 安全回调释放锁后触发 + 批量停止 RPC）；`AlarmAuditService::setLogSink` 将全部告警与离散审计镜像写入 `CTStudio.log`；真实 PLC 空闲开门不误锁 `FaultLocked`（急停与出束/维护期开门仍 0 延迟急停锁存）；活动任务期间抑制 15 分钟自动锁屏。
- **S300 / Varex 4343HE 稳定性加固（2026-12-20）**：S300 后台轮询降频至 `80 ms`、可重试 COM 忙错容错、维护期非锁束微打火不中断预热、全部自动维护取消固定超时限制；4343HE `LatestPreview` 忽略 SDK 瞬时丢帧、`start()` 跳过未变更重复 `configure()`、软件触发未触发前不超时、校准阶段随帧进度及等待确认自动续期、步进 CT 单次 `configure()`、面板去除 300 s 硬编码等待上限。
- **既有 12-18 改善项（已核实保留）**：正常采集收尾并行停源/停探/停轴并三方确认；`DetectorDirectSession::stopCapture` 传播停止失败；SZ/DZ 停止/断连/重连不写 `MAIN.GearStart` 且支持显式确认；D4343 方向与 ROI 选区及独立 SDK 接收缓冲策略落地。

---

## 7. 最新离线验证结果（2026-12-20）

环境：Windows 11 x64、VS 2022 MSVC 14.44、CMake、Ninja、Qt 6.11.0，Release 与 Debug 双配置构建（Release 含 `open62541`、Varex VCP、X-RAY WorX 真实 SDK 头文件/TLB 编译），默认离线模拟与软件渲染。**未连接真实设备/PLC/COM，未出束，未执行现场运动。**

| 检查项 | 实际结果 | 说明 |
| --- | --- | --- |
| Release 全量构建（`out/build/windows-msvc-release`） | **通过（退出码 0）** | 主程序、工具与全部 9 个测试目标零报错，`lrelease` 零重复警告 |
| 主仓库 Release 全量 CTest（9/9） | **9/9 通过** | `CtAutoExposure`（27/27）、`WorkbenchKit`、`CtMigration`、`CtOpcMotion`（43/43）、`CtAcquisition`（71/71 离线通过，2 项实机跳过）、`CtImageProcessing`、`CtImagePipeline`、`CtVisual`、`CtPluginHost` |
| 主仓库 Debug 构建与核心 CTest（8/8，`-E CtVisual`） | **8/8 通过** | 106/106 目标编译通过；8 组核心测试全绿（984.07 s） |
| `devices/xrayworx` 独立契约测试 | **3/3 通过** | `xrayworx.core`（含 N4/N5 回归）+ `xrayworx.qt` + `xrayworx.com_contract` |
| `devices/varex4343he` 独立契约测试 | **3/3 通过** | `varex.core` + `varex.qt` + `varex.sdk_contract` |
| 中英文 UI 快照与 34 张视觉 QA 复核 | **通过（退出码 0）** | `zh_CN` 26/26、`en_US` 26/26、`CtVisual` S300/4343HE 只读 Tab 0 深浅色与 `@R_PILL` 状态胶囊均通过视觉审查 |
| 统一安装部署与离线冒烟（`E:\CTStudio-Dev\apps\CTStudio`） | **通过（退出码 0）** | 安装版 `CTStudio.exe` SHA256 与最新 Release 构建一致；离线冒烟通过 |
| 仓库一致性检查（`python tools/check-repository.py` & `git diff --check`） | **通过（退出码 0）** | 覆盖新增 4 个 UI 文件与裸中文检查规则，0 报错 |

**仍未覆盖范围（不得宣称已验收）**：跨屏混合 DPI、Debug `CtVisual`、历史未迁移的 `FilterParameterDialog` / `SettingsDialog`「诊断与关于」卡片英文翻译，以及全部真实硬件/PLC/COM/出束/安全回路现场验收。

---

## 8. 后续现场实机验收建议

1. 在现场物理联锁与监护条件下逐项复核真实 S300 预热/急停、4343HE 真实暗场/增益校准持久化 `catalog.json` 及滤片档位门控。
2. 复核 OPC-UA 真实 PLC 在线点动安全联锁中断停轴、CT 初始化四轴并发定位与 SZ/DZ 同步确认。
3. 待现场完成 `P600_AREA` 专属 TY/DY 零点偏移标定后，再解除 `AcquisitionService` 中实机 `P600_AREA` 面阵 CT 的 `CapabilityUnsupported` 门控。
