# CTStudio 项目现状与源码地图

## 2026-12-27 采集可靠性复核

步进逐次核对 TX、SZ、DZ。连续运动的模拟与 PLC 实现绑定同一预检位姿，回退、起扫及最终停稳均核对四轴。硬件配置按同一解析规则读写，保存失败回退设备选项。本地导出和恢复仅使用清单中可核验的快照与成对数据、索引。射线源维护故障先发布状态，再完成异步任务。详见[验收记录](CT_STATION_ACCEPTANCE.md)。连续扫描估算位姿仍限诊断项目，现场标定与实机验收未完成。

## 2026-12-27 面阵连续预转

圆周、TX 偏置和螺旋的自由运行模拟及 OPC UA 路径共用 `src/acquisition/ContinuousLeadIn.h`。从名义起点关束反向定位 10°，经运动反馈核实稳速、越过起点后取帧。预转和有效采集共用一条连续运动轨迹。未改变步进和离线回放。限程运动由 `devices/motion/OpcUaFlight.h` 在已有客户端线程执行。已做回环验证，现场加速、制动、跟随、联锁及曝光时序待验收。参见[连续运动与部署](OPCUA_MOTION.md)。

## 2026-12-27 采集与重建界面

工作站首页及重建工作台共用无设备依赖的 ProjectionDiagram。采集设备告警在“安全与状态”，重建投影目录位于工作台顶部。重建示意、正交总览与 COR 候选条按数据就绪状态切换。参见[设计规范](UI_DESIGN_SPEC.md)及[模拟验收](CT_STATION_ACCEPTANCE.md)。

## 2026-12-27 工作站入口

默认单机首页提供采集配方、CT 重建和工作站设置。采集和重建模式分别允许空共享路径、空接收文件。离线重建不启动接收器，模拟入口不加载现场部署。见 [双机部署和无配置查看](CT_STATION_RECEIVER.md)。界面验收范围见 [验收记录](CT_STATION_ACCEPTANCE.md)。

## 桌面账号

桌面启动启用双角色策略。保留旧凭据库的操作员记录及内部最低权限标识。旧操作员启动设置映射为锁定，工程师与管理员均可修改扫描参数。

## 面阵 CT 步进采集与重建接口联调（开发分支）

面阵步进、连续的公共收帧和存储位于 `src/acquisition/AreaCapture.cpp`，自由运行帧校验在 `AreaFrameStream.cpp`。步进用 `StepFramePump` 在阻塞运动期间持续排空，暂停恢复更换采集代次。仅把稳定后选中的帧编为连续的存储序号。新建圆周、TX 偏置和已确认同步的螺旋配方在纯模拟时保持出束。实机圆周继承已批准的组合默认策略，TX 偏置或轴联动保留关束门禁。实机曝光滞后与跨角度出束尚待验收。

2026-12-27 自由运行连续扫描已接入模拟及 OPC UA 运动后端。圆周、TX 偏置和螺旋共用 `ContinuousTrajectory` 的收帧校验。步进和连续共用角度、升程及面阵 ROI 裁剪。连续采集集中在 `src/acquisition/ContinuousAcquisition.cpp`，外触发和自由运行共用探测器准备、写入、预览、进度和计数核对。桌面选择面阵连续 CT 后默认自由运行，显示运行环境、推算转速及最低投影数提示。P300 实机路径需要厂商后端和匹配的设备时序记录。所有自由运行估算投影均禁止正式发布。现场边界见[连续帧校验](CT_STATION_RECEIVER.md#连续扫描离线回放)。

当前工作区以 2fa34c80 为基线，已同步 PR #21 至 21c3e192，复用其原子暂停状态及标定发布校验。已集成步进圆周、TX 偏置及 SZ/DZ 联动螺旋。入口为采集配方面板的面阵步进 CT。执行在 `src/acquisition/StepAcquisition.cpp`，轨迹约束在 `AreaTrajectory.cpp`，ROI 复核在 `src/ui/components/AreaCtFields.cpp`。螺旋采用先升降、后分度、稳定后采集，保留启动时的 SZ/DZ 高度差。TX 偏置只核对手动定位后的实测值。

保存的投影及位姿索引可供人工核验。[双机接收进程](CT_STATION_RECEIVER.md)可按配置从只读共享补收步进分块，写入独立 TIFF，并启动增量试算和封存复核。在线扫描优先，离线补收任务支持协作暂停和恢复。接收器、手动队列与重建工作台通过 `ReconComputeLease` 在共享本机临时目录的进程间协调，整卷可在层段之间让出计算资源。发布前和重启复用前统一检查切片序列、尺寸、16 位 TIFF 结构和会话绑定。桌面已接入管理员切换模式、重建托盘入口、进度、试算查看及受限参数的配方回传。尚未开放实机自由运行采集。交互式试算开始前排队。已完成任务可保留原结果另存重算，并从历史参数中选择待同步的版本。现有硬触发路径不用于替代现场自由运行。CPU 算法测试、模拟设备和回环 PLC 测试均不能替代实机验收。

### 当前验收记录与现场依赖

2026-12-27 工作区 Release 回归 12 组通过，435 项通过、8 项跳过。另测功能区矩阵，125% 通过，150% 的大窗口尺寸仍受屏幕限制。工作站包已在本机解压验证，实际依赖与跳过项见[验收明细](CT_STATION_ACCEPTANCE.md#联调回归与部署包)。以下保留此前阶段的历史结果。

见[工作站分阶段验收](CT_STATION_ACCEPTANCE.md)与[桌面部署、时序回放及配方同步](CT_STATION_RECEIVER.md)。2026-12-26 的界面证据位于 out/acceptance/station9-zh_CN 和 station9-en_US，采用 Qt 离屏渲染。部署文件和模拟样例不得作为现场设备参数。

- MSVC、Qt 6.10.2、CPU 模拟验收。CtOpcMotion 45、CtAcquisition 118、CtStation 8、CtHelicalRecon 8、CtRecon 30，Debug 和 Release 分组累计各 209 项通过、5 项跳过。跳过真实 4343HE、S300、螺旋和锥束数据集、CUDA 对照。
- Debug 首轮 TX 分块提交遇到访问被拒绝。为 Windows 清单原子替换的重命名和权限错误增加最多 4 次短暂重试。保留失败返回。模拟读取器临时占用后 Debug TX 单项连续 4 次通过，随后重跑 Release 采集和工作站、Debug 工作站通过。其余组使用本轮修复前的通过记录。详见 out/release-desktop8.log、out/debug-motion-ws.log、out/debug-desktop8.log、out/debug-tx9.log、out/release-desktop10.log、out/debug-desktop10.log。
- 中英文重建工作站在隔离目录启动接收、显式退出和离线回执通过。回放样例输出 350/440/530/620 度，重复帧在第 3 行报 SequenceGap。上述均为模拟记录。

### 先前步进接口联调记录及持续有效的现场依赖

- 使用 MSVC 19.43、Qt 6.10.2、LEAP CPU 构建，Debug 和 Release 分组回归 CtOpcMotion、CtAcquisition、CtStation、CtHelicalRecon 和 CtRecon，各 205 项通过、5 项跳过。运动组在更新旋转中心算法前完成，其余四组使用 2fa34c80。CtStation 从采集套件拆分单独计时。另针对模拟 F12 发令和反馈不同步的情况连续验证 12 次。跳过项涉及 4343HE、S300、真实螺旋和锥束数据集、CUDA 数值对照。
- 现场需要核对自由运行每个探测器模式的曝光时刻、主机收帧时延与抖动、PLC 反馈时间基准及回绕。当前收帧插值用于回放、模拟采集及已配置时序标定的实机诊断，均标记为估算。需通过[重建会话协议](contracts/recon_session_v1_protocol.md)的位姿及时间源门槛才能发布正式结果。
- 已校正的 UInt16 投影缺少定量空气尺度时应等待标定。采集侧尚未提供各模式的 `effectiveAirI0` 和可选零点，不得按位深推断、重复执行暗亮场校正或把模拟空气值用于实机。还需实测 TR 正向映射、SZ 到物体 Z 的方向与 TX 偏置符号在各翻转模式下的一致性。
- 双机尚需验证实体千兆网络断线恢复、磁盘压力与长时间运行。当前本地保存完成只代表本机导出完成，不能当作远端已收妥。

## 2026-12-26 统一 CT 重建架构一期 + 二期（LLNL/LEAP CBCT / Fan-Beam / Laminography CL、新版 BHC/iBHC、FS-MAR/NMAR 与全自动/混合批量队列，`feat/unified-leap-cbct-recon`）

- 引入开源 **LLNL/LEAP**（MIT `LLNL-CODE-848657`，`FetchContent` 锁定 `63c954454415f4e4d5f0a7b2fb8c63700c52f842`，支持 `FETCHCONTENT_SOURCE_DIR_LEAP` 与 `LEAP_GPU=NVIDIA|None` 自动/手动切换）纯 C++/CUDA 静态核心 `ct_leap_core`（零 Python/PyTorch 依赖）。
- 新增无 Widget 统一重建核心层 `src/processing/recon/`（`ct_recon`，`PRIVATE` 链接 `ct_leap_core`）：
  - **锥束 CBCT（LEAP GPU/CPU）**：360° 全扫 FDK、Parker 短扫加权、偏置探测器 Half-Fan 平滑加权、五种 FDK 滤波核、Separable Footprint / Voxel-Driven 投影器、暗场+空气场归一化、两阶段亚像素 COR 标定与正投影 `forwardProjectVolume`。
  - **扇束 CT（`FanBeam` · LEAP GPU/CPU）**：支持平面线阵与弧面（等角）探测器、360°/短扫/偏置扫描，自动识别多帧投影目录及单张 2D 正弦图文件（TIFF/RAW）。
  - **层析 CL（`Laminography` · LEAP Modular-Beam GPU/CPU）**：支持旋转倾角 CL、平面圆周 CL 与外部 12 列 `poses.csv`，内置 **FBP-CL**（含倾角雅可比补偿）与 **OS-SART + TV** 有序子集迭代重建。
  - **螺旋 Helical（原生 Katsevich GPU/CPU）**：零回归保留既有精确 Katsevich 引擎，新增投影条纹中值去环（RAR）与单材料射束硬化修正（BHC）；对未支持的螺旋 MAR/iBHC/LEAP Huber-TV 及 `VoMultiScaleReserved` 显式返回 `Unavailable`。
  - **伪影修正管线与零门槛 BHC/MAR**：提供投影去环（RAR）、材料预设 + 0–100% 强度滑块 + **一键自动评估 BHC** + 折叠式 `c0/c1/c2` 专家微调 + **双材料迭代 iBHC**，以及 **FS-MAR / NMAR** 金属伪影抑制（默认自动检测金属区域、条纹抑制强度与边缘保护）。
  - **RAW 通用加载与批量队列**：支持多数据类型/字节序/文件头偏移 RAW，批量队列支持每项独立「全自动 / 手动预配置（参数/COR/ROI）」切换、四角度外轮廓外扩 +5% 与 Z 方向底部防截断外扩、多 Z 探针与峰值防削顶、`batch_recon_summary.json` 原子汇总及 `ct-recon-unified.json` 离线诊断快照。
- 原地升级 `HelicalReconStudio` 为统一 CT 重建工作台（Ribbon 保留 `ct.recon.helical` / `Ctrl+Alt+H`，文案升级为「CT 重建」），新增 `ReconStudioArtifactsTab.cpp` 与 `ReconStudioBatchQueue.cpp`；同步更新中英文 `.ts`、使用说明书第 22 章、契约文档与 `CtReconTest`（16/16）、`CtHelicalReconTest`（10/10）、`CtVisual` 自动化验收。

## 2026-12-22 永久工程契约治理、可插拔诊断包与使用说明书同步

- 在根 [AGENTS.md](../AGENTS.md)、[docs/README.md](README.md)、[ARCHITECTURE_GUARDRAILS.md](ARCHITECTURE_GUARDRAILS.md) 与 `docs/contracts/` 固化 9 大永久工程契约（新增 UI/窗口、日志与诊断包、设置零膨胀、使用说明书同步、可靠性/安全/持久化/并发/插件与 DoD 5 份专项契约）。
- 落地无 Widget `DiagnosticRegistry` 与 6 项标准诊断提供者（`settings-snapshot.json`、`runtime-state.json`、`storage-health.json`、`plugins-inventory.json`、`gpu-cuda-info.json`、`batch-summary.json`），全面补齐 `batch.*`/`cuda.*`/`storage.*`/`acq.*`/`io.*`/`settings.*` 结构化运行日志。
- 清零全仓最后 2 处 UI 白名单（`BatchStudio*` 209 处 `t()` 迁移至 `ct::i18n::tr`、`DeviceManagementPage` 5 处单 `&` 修正），将画布/FFT 叠色收口至 `VisualPalette::overlay`，剩余 3 处导出升级为 `QSaveFile` 原子写，同步更新 `resources/manual/ctstudio_user_manual_zh_CN.html`。
- 升级 `tools/check-repository.py` 为全仓零白名单目录级零裸中文、零内联 `setStyleSheet()`、零按钮/页签单 `&`、说明书 `@TOKEN@` 零硬编码色值及生产代码 `≤800 LOC` 反膨胀棘轮门禁。

## 2026-12-22 五阶段架构优化收官（PR 1–PR 5 全量闭环）

- 按 [ARCHITECTURE_GUARDRAILS.md](ARCHITECTURE_GUARDRAILS.md) 连续完成 5 轮架构优化与功能夯实（PR #11 `21e2629f`、PR #12 `1d38269c`、PR #13 `53b4cd43`、PR #14 `2608606f` 及收官 PR 5 `codex/arch-p5-i18n-contracts-release`）：
  1. **永久架构护栏与构建解耦（PR 1）**：确立无 3D 重建非目标边界、无 Widget 分层门禁与 `WorkbenchKit` 零 `ct::` 泄漏门禁；`DomainTypes.h` 按 6 域拆分；收口跨文件硬重复与 CMake UI/基础库拆分；补齐 `CopyRuntimeDlls.cmake`（含 `open62541.dll` / OpenSSL / `Qt6Sql.dll`）。
  2. **IO 编解码按格式拆分与模块瘦身（PR 2）**：`CtImageCodec.cpp` 拆分为 6 个无 Widget 格式单元；`ImageHistoryStack.h` 归入 `ct_image_pipeline`；拆出 `EmptyWorkspaceGuideWidget` 与 `ImageModuleCloseGuard.cpp`。
  3. **全部面阵 ROI、前置定位与 SQLite WAL 配方/历史库（PR 3）**：全部面阵采集统一支持 `AreaScanRoi` 裁剪与 `DetectorImageMap` 几何修正，支持可选 `PreScanPositioning` 与未实现 `CtScanPattern` 拦截；新增 `<projectRoot>/ctstudio.db` SQLite WAL（`RecipeRepository` + `RunIndexStore`）同时保持每次扫描目录自包含；`DeviceManager` / `AcquisitionService` / `CtAcquisitionTest` 按职责拆分并完成多轮急停与安全竞态加固（含 `devices/xrayworx` `Source::query()` 过期校验）。
  4. **设置页模块化、非阻断目录保存与 Shell 瘦身（PR 4）**：`AppSettings` 按五大领域提供快照接口（100% 兼容旧外观）；`SettingsDialog` 拆分为 4 个实现单元并落地分级非阻断目录校验（未改动历史失效目录红框提示但不阻断保存，手动输入不存在路径支持「创建并保存 / 仍保存路径 / 取消」）；`LoginDialog` 激活与表单加固；`WorkbenchShellDocuments.cpp` 拆出并收口 Ribbon/Dock QSS 下发。
  5. **全界面 i18n 清零、文档同步与 Release 发布刷新（PR 5）**：在 `src/i18n/TranslatorLoader.h` 新增统一 `ct::i18n::tr()` 与 `ct::i18n::trDynamic()`，清除全部 6 组对话框（9 文件）784 处裸中文 `QStringLiteral` 与局部 `t()`/`trSync` 辅助函数，补齐 `ctstudio_zh_CN.ts`（2,607/2,607）与 `ctstudio_en_US.ts`（2,590/2,590，含全部 25 项算法 `CtDynamic` 描述/枚举项/单位/提示）并纳入 `tools/check-repository.py` 永久门禁；刷新 `out/CTStudio-Release-x64.zip` 发布包。
- 当前离线验证（2026-12-22，Windows x64 MSVC 14.44 + Qt 6.11.0 Release）：全量 **9/9 CTest 套件通过**（`CtAutoExposure`、`WorkbenchKit`、`CtMigration`、`CtOpcMotion`、`CtAcquisition` 109 通过 / 2 实机跳过、`CtImageProcessing`、`CtImagePipeline`、`CtVisual`、`CtPluginHost`）；`CTStudio.exe --ui-snapshot` `zh_CN`/`en_US` 各 26/26 实机截图视觉审查通过；`python tools/check-repository.py`（684 文件、261 SVG）与 `git diff --check` 零错误。真实硬件/PLC/COM/出束仍须现场验收。

## 2026-12-20 全量审计 25 项闭环与双配置验证

- 全部 25 项审计台账（`A1–A6`、`B1–B7`、`N1–N6`、`N8–N11`、`C1–C2`）已按用户确认方案完成闭环，明细见 [CODE_AUDIT_2026-12-20.md](CODE_AUDIT_2026-12-20.md)（原 8 份历史已闭环审查文档已归档于 Git 历史及 `out/acceptance/docs-cleanup-20261220/`）。
- 当前离线验证（2026-12-20）：Release 全量构建与 CTest 9/9 通过（`CtAutoExposure` 27/27、`CtOpcMotion` 43/43、`CtAcquisition` 71/71 离线通过 / 2 项实机跳过）；Debug 全量构建与核心 CTest 8/8（`-E CtVisual`）通过；独立设备库 `xrayworx` 3/3 与 `varex4343he` 3/3 契约测试通过；中英文 `--ui-snapshot`（各 26/26）与 34 张截图视觉复核通过；`tools/check-repository.py` 与 `git diff --check` 0 报错；统一安装至 `E:/CTStudio-Dev/apps/CTStudio`。真实硬件/PLC/COM/出束仍须现场验收。

## 2026-12-18 SZ/DZ 同步状态保持

通用停止及连接生命周期不再改写 MAIN.GearStart。重连后支持显式确认既有同步，CT 初始化仍在独立定位前解除本机已确认的同步。实机跟随与停轴效果待现场核验。


## 2026-12-18 D4343 方向与选区

在原有 main 工作区 9866c1fb 基础上接入面阵方向和选区。VarexD4343Adapter 负责冻结方向，DetectorImagePage 编辑设置。详见 [采集与保存](CAPTURE_OUTPUT.md)。未更改 SDK、PLC 或线阵模式。VG 实机导入待核验。

## 2026-12-18 面阵接收与停止采集

D4343 软件接收预算为 1 GiB，预览、连续录制、正式采集采用不同的接收策略。采集收尾并行等待设备停止，原始故障与停止确认分开记录。当前安装位置为 E:/CTStudio-Dev/apps/CTStudio。详见 [采集与保存](CAPTURE_OUTPUT.md)。真实设备的停止与重启采集仍需现场验证。

## 2026-12-17 使用说明书与代码审核

- 设置页新增“使用说明书”命令（`ct.help.manual`，F1）及设置对话框“诊断与关于”页入口，打开应用内 `UserManualDialog`；说明书正文嵌于 `:/ct/manual/ctstudio_user_manual_zh_CN.html`，含 22 章与 4 个附录，覆盖全部 Ribbon 页面、面板、设置、采集/保存/设备/运动/AEOS/批处理、快捷键与故障排除。实现与验证见[说明书记录](USER_MANUAL_2026-12-17.md)。
- Release（MSVC 2022 / Qt 6.11，`local-release`）构建通过；`CTStudio.exe --ui-snapshot` 28/28 通过（含说明书打开、设置页入口、章节导航、搜索、主题切换与紧凑窗口）；`CtMigration` CTest 通过；`tools/check-repository.py` 与 `git diff --check` 通过。证据位于忽略目录 `out/acceptance/user-manual-20261217-final2` 与 `out/local/user-manual-*.log`。
- 2026-12-17 初轮未提交代码审核内容已合并入现行 [CODE_AUDIT_2026-12-20.md](CODE_AUDIT_2026-12-20.md) 统一追踪（原 12-17 审核文档已于 2026-12-20 清理归档）。
- 审核期间工作区出现 `devices/s300_xcom/S300XComSource.cpp` 与 `devices/xrayworx/src/Source.cpp` 的额外未提交修改（非本次功能产生），已原样保留并参与构建；`DeviceModule.cpp` 中无效的 `recordActivity()` 调用修正为 `notifyActivity()` 以使构建恢复。

## 2026-12-17 异步图像保存

正式 DR、CT 输出及预览录制、单帧保存采用共享内存队列。运行边界、参数和重试流程见 [采集与重建文件](CAPTURE_OUTPUT.md)。


## 2026-12-17 采集存储与同步更新

见[使用与验证说明](CAPTURE_OUTPUT.md)。软件支持 DR 分组、CT 按角度输出、实时录制、VG 参数导出及校验恢复。用户指定本轮不使用本机 VG，未验证 VG 实际导入和重建。

## 2026-12-17 设备合并回归

基于本地 main 的 9866c1fb。校正异常退出后清理任务占用，允许故障锁定时仅恢复通信。预热共用现有维护流程。连续预览与配方分开，停止优先请求关束，检查出束、采集和运动停止反馈。SZ/DZ 的 V 组隔离检查已于 2026-12-18 移除，当前规则见 [运动接入说明](OPCUA_MOTION.md)。

- MSVC 2022、Qt 6.11，执行 `cmake --build --preset local-release` 与 `cmake --build --preset local-debug --target CTStudio CtAcquisitionTest CtOpcMotionTest`。Release 使用本机 Varex 与 XRayWorX SDK 配置，Debug 使用模拟后端。
- Release 测试程序串行运行，CtAcquisitionTest 51 通过、2 项实机跳过，CtOpcMotionTest 38 通过，CtAutoExposureTest 25 通过，CtMigrationTest 25 通过、RibbonMatrix 跳过，CtVisualTest 在 Windows 原生窗口 21 通过，WorkbenchKitTest 20 通过。早期离屏测试的焦点和窗口尺寸问题在原生窗口未复现，预热按钮缺失图标已修复。
- `cmake --install out/build/windows-msvc-release --config Release --prefix E:/CTStudio-Dev/apps/CTStudio-main` 后使用 `CTStudio.exe --ui-snapshot` 与独立目录复核，20 项通过。证据见本机 `out/local/review-Ct*.log`、`out/local/review-WorkbenchKitTest.log`、`E:/CTStudio-Dev/acceptance/main-review`，安装版报告目录由 `out/local/review-snap-path.txt` 记录。运行 `tools/check-repository.py` 和 `git diff --check`。
- 本轮未操作真实设备。校正断线通过模拟中断和断开验证，仍需硬件验收真实掉线、预热、持续出束及同步运动。PLC 工程未改动，未替现场确认 V 组隔离。

2026-12-17：TR 软件上限独立配置为 25 °/s，线速度 25 mm/s，手动最小速度 0.01；原生连续点动跟随按下前速度，相对输入无人工距离上限。运动 Dock 改为表格选轴和单一模式区，掉线时释放本地按钮，自动重连只恢复读取。修复约 450 秒安全通道续期时旧 300 ms 超时引发的断开。PLC 未修改，本轮无实际运动；当前规则与验证见 [运动说明](OPCUA_MOTION.md) 及 [本轮记录](OPCUA_MOTION_REWORK_2026-12-17.md)。下列 12-16 记录为历史。

2026-12-16 后续调整：按用户要求，本机直线轴软件速度上限改为 25 mm/s，TR/TG 仍不超过 0.5 °/s。用户确认 TR 可全圈旋转后，开启本机 `trFullRotationEnabled`；TR 主显示和手动目标为 0…360°，按最短角差定位，PLC 累计坐标保留。新速度及 TR 全圈未做实机运动，原 TX 低速测试结果不作高速验收结论。当前参数以 [接入说明](OPCUA_MOTION.md) 为准。

2026-12-16 运动接入更新：新增独立 OPC UA 加密后端、十轴手动控制及逐轴就绪／运动／故障／限位质量状态，并统一读取防护门、急停与联锁。PLC 工程保持不变。Debug、Release 专项各 22/22；TX 已以 0.5 mm/s 完成 +1 mm 后返回起点，误差约 0.0011 mm。SZ/DZ 同步因 V1/V2 隔离反馈未满足而保持阻止；其他轴实际运动及安全输入切换尚未验收。节点与运行边界见 [运动接入说明](OPCUA_MOTION.md)，本轮证据见 [验收记录](OPCUA_MOTION_ACCEPTANCE_2026-12-16.md)。

2026-12-08 AEOS 集成更新：基于已合并 Stage 2–5 的 `da371a8b` 整理自动/半自动曝光寻优，入口迁入 `DeviceModule`，支持未锁屏 Engineer/Admin 的准备/搜索/复核/应用并保留无权限停止。最新 Release 根 CTest 为 8/8（184.66 秒），AEOS 专项 22/22；主程序快照 20/20。交付范围、真实截图、历史记录及实机边界见 [AEOS 实现](AEOS_IMPLEMENTATION.md#2026-12-08-主线集成交付)，下文早期验收数量不替代本轮结果。

整理日期：2026-12-03；已提交检查点基线为 `fb9eff25`（历史全项目整改方案与 I01–I12 审查汇总已全部闭环并归档于 Git 历史）。面向Windows x64的工业DR/CT采集、图像处理与计量软件。这里描述实现与边界，不把模拟结果等同真机能力。

## 交付组成

| 目录 | 职责与边界 |
| --- | --- |
| `src/main.cpp`、`src/CtModules.*` | 应用启动、非阻塞退出收束（采集确认 → 未保存批量预审 → 硬件与管线并行异步关闭）、图像/设备/日志/设置模块组装；八页Ribbon |
| `workbench/core`、`include/workbench` | 通用应用身份、设置、日志、命令/模块/文档及异步关闭预审（`DocumentCloseGuard`）公开契约 |
| `workbench/widgets` | Shell、命令搜索、双层ADS、分屏、固定、专注、焦点轮廓、异步批量关闭/布局替换预审及布局；禁止CT业务类型 |
| `src/ui/theme`、`design`、`resources/themes` | 主题与图标管理、唯一设计令牌、QSS模板 |
| `src/ui/components`、`dialogs`、`layouts`、`windows` | 可复用控件、绑定 `ImageDocument` 的无冗余画布、文件浏览、设备表单、设置、`UnsavedDocumentsDialog` 批量保存确认框、9个默认悬浮且可停靠的处理/校准/分析工具面板、主窗口适配、图像窗及启动页 |
| `src/acquisition` | 设备身份/组合、租约、预检、采集执行、安全看门狗、校准目录、告警审计、项目及数据存储 |
| `src/imaging` | 无Widget的CPU图像处理管线静态库（`ct_image_pipeline`）：`ImageBuffer`/`ScratchBufferPool`、`ImageDocument`、`ImageProcessingRuntime` 多车道调度与异常/取消隔离、`LivePreviewPipeline` 有界单流实时处理、`DisplayPreparationService` 异步显示映射与交互分析合并 |
| `src/io`、`src/processing` | 无Widget的图像格式编解码（`ct_image_io`）、OpenCV 4.12 + ITK 5.4.4 16位校准（不可变快照+并行融合暗平场）/增强/降噪（受控并行大核中值）/频域/散射/复原/配准/拼接/HDR、版本化预设配方、亚像素测量/剖面/CNR及撤销状态 |
| `devices/varex4343he` | Varex独立C++20 Core/Qt库、动态SDK适配、模拟后端、示例和测试 |
| `devices/xrayworx` | X-COM独立Core/Qt库、STA COM适配、模拟后端、示例和测试 |
| `devices/s300_xcom`等其余设备目录 | 将厂商库或占位能力接入采集公共契约，尚待实机参数/协议确认 |
| `templates`、`cmake` | 可安装WorkbenchKit的find_package配置与独立应用模板 |
| `tests`、`tests/visual` | 框架、迁移、采集、处理、视觉/交互回归 |
| `third_party/edges_subpix` | 保留许可的第三方源码，禁止与本项目代码混淆归属 |
| `resources/icons/curated` | 由 `tools/sync-fluent-icons.py` 精选并经 Qt `.rcc` 编译入库的 Fluent 1.1.347 SVG 与许可；不得作为清理对象 |
| `out` | 被Git忽略的构建、测试和本机验收产物；不是源码输入 |

## 当前能力与边界

- 新增 [AEOS 自动/半自动曝光寻优](AEOS_IMPLEMENTATION.md)：共用质量约束与 kV/μA 搜索、最低功率/电压独立报告、人工 ROI、多角度预扫描复核、档案工具及原始证据。首版执行器限定 S300＋4343HE 面阵，默认模拟；实机档案和硬件条件未确认不作真机验收结论。
- AEOS 交付后根 CTest 增为 7 组；2026-12-03 AEOS 复审（已闭环归档）修正质量、搜索、证据与取消/应用收束缺陷，Release 7/7，专项 21/21；最新主线集成见 [AEOS 实现](AEOS_IMPLEMENTATION.md#2026-12-08-主线集成交付)。

- 主程序已使用WorkbenchShell；旧MainWindow、ImageWorkspaceManager与src/Theme实现已退役。公开框架不读取CT图像或设备协议。
- 八页为文件、图像、图像增强与校准、高级复原与融合、测量工具、工作区、设备、设置。已支持独立图像视图、固定顺序、初始均分、浮动/停靠、专注、布局保存恢复、搜索、通知与设置，以及 9 个与活动图像同步的可停靠处理/校准/分析工具面板。已加入拖拽导入、自定义 RAW 尺寸推断、默认无损 TIFF、统一任务进度和快捷键设置；实际缺陷及未生效设置见当前问题汇总，不能将界面入口存在视为验收通过。
- 四主题、正文11pt/辅助10pt/标题12pt、三档密度、字号预览及取消回滚；UI规则统一维护于设计规范。连体焦点框只沿当前标签和内容外围绘制，连接处不画紫线。
- 图像读写、16位工业 DR/CT 校准（暗场/平场/坏点图/多帧平均/实时预览软校准/散射校正）、对比与增强（窗宽窗位/百分位与ROI自动窗/Gamma/显示与像素反相/直方图均衡/CLAHE/USM/多频带/背景减除/同态/形态学）、降噪（均值/高斯/中值/双边/导向/各向异性/NLM/维纳/小波/BM3D/TV/实时递归）、频域 FFT 交互陷波、ITK 5.4.4 反卷积复原与 2D 多尺度配准、16位拼接与 OpenCV Stitcher、HDR 多曝光融合、双层版本化 JSON 预设配方，以及亚像素测量/1D 灰度剖面/ROI 统计与 CNR 均已实现并有离线测试；支持格式的具体限制以CtImageCodec及API实际返回为准，不承诺任意厂商DICOM/NIfTI变体均可读。
- CPU 图像处理管线重构（`ct_image_pipeline`）已完成五阶段落地：应用级 `ImageProcessingRuntime` 统一托管重型离线（并发1）、交互分析/后台批处理（并发1，交互优先并按目标合并）、串行无损文件 I/O（并发1）及按流独立线程的 `LivePreviewPipeline`（1在途+1最新待处理，不取消在途帧），启动时一次性设定 OpenCV/ITK 算子线程上限 `max(1, floor((H-2)/3))`；`ImageDocument` 独立持有原图/工作缓冲、25步去重计费历史与脏状态；实时流执行离线操作自动克隆冻结快照文档继续预览；关闭标签/浮动窗/批量关闭/布局替换/退出统一经 `WorkbenchShell` 异步 `DocumentCloseGuard` 预审，支持无损原子写盘+回读校验且永不覆盖原始源文件，非法示例索引恢复显示显式错误占位。
- 四种源探组合、单活动源/探测器仲裁、面阵/线阵DR与CT流程、运动与安全接口、数据完整性与模拟系统已存在。具体真机接入和系统级放行仍受硬件确认表及部署配置约束。
- S300适配已转接XRayWorX::Core；4343HE已有独立库并由采集适配层使用。厂商头文件/TLB存在只证明可编译，Fake SDK/COM测试只证明调用契约；真实出束、帧率、图像质量、轨迹和安全回路未在本次整理中验收。
- S600、异厂商线阵、其他辅助机构及未列明安全 IO 仍需现场资料。运动控制与门／急停／联锁已按本轮 OPC UA 点位接入，实机验收范围见上方记录；模拟成功不能打开真实能力，真实错误不得静默回落模拟。

## 持久化与输入边界

应用设置和layout.json位于按应用身份隔离的用户配置目录，见SettingsStore；历史workspace.json保留，不强制转换。hardware.json是部署输入，不能提交实际机器身份、网络地址或校准模板。扫描项目/原始帧/线块/任务清单与UI布局分离；改变当前源探组合必须收束旧任务，旧帧不得进入新任务。

## 已知环境限制

2026-12-03 已完成全项目审查 Phase A–D 全部修复与全量离线验收（含安全互锁/编解码防护/采集落盘/成像并发与算法/WorkbenchKit 退出与并发/UI 布局持久化与离主线程对话框/CMake `/W4` 与第三方许可打包，以及 150% 字号和 960×600 窄窗两轮视觉复检闭环），详细测试与视觉结论见[UI验收记录](UI_DESIGN_ACCEPTANCE.md)；原 2026-12-02/12-03 已闭环审查与施工文档已归档至 Git 历史，当前活跃未闭环项见[代码审核台账](CODE_AUDIT_2026-12-20.md)。

当前根 `CMakePresets.json` 已移除个人绝对路径，保持跨机器可移植；本机依赖路径写入 gitignored `CMakeUserPresets.json` 或由 `CMAKE_PREFIX_PATH` 环境变量提供。根工程与测试目标开启 `/W4 /permissive-`，构建与安装按配置匹配部署 Qt、OpenCV、ITK、ZLIB 与 `Qt6::Test` DLL 并完整打包第三方许可。根应用目前需要两类设备 Core 目标，独立设备库可不提供 SDK 构建模拟后端。

最新离线全量回归（2026-12-03，MSVC 14.44 + Qt 6.11.0 + OpenCV 4.12.0 + ITK 5.4.4，`/W4 /permissive-` 零告警，串行 `-j 1`）：Release CTest 6/6 全部通过（含 `CtVisual` 8/8）；Debug 核心 5/5（`WorkbenchKit`/`CtMigration`/`CtAcquisition`/`CtImageProcessing`/`CtImagePipeline`）全部通过；独立设备库 `devices/xrayworx`（3/3）与 `devices/varex4343he`（3/3）在对应厂商 SDK 头文件/TLB 契约下通过；`WorkbenchKit` 安装与独立模板 `templates/workbench-app`（`WorkbenchNotes.exe --smoke`）通过；`CTStudio.exe --ui-snapshot`（20/20）与 `CtVisualTest.exe`（109 张多主题/对话框/150%/960×600 截图）经两轮视觉审阅通过（0 P0 / 0 P1）；`python tools/check-repository.py` 0 报错。UI 跨显示器混合 DPI、屏幕阅读器、Debug `CtVisual` 和真实硬件（含 4343HE/S300/S600/DLine 实机标定、拼接、多 kV 采样与真实出束安全回路）仍待专项实机验收。

## 历史验证与文档精简

2026-12-03 后续独立复审在 `46fa92cc` 中发现并追加修复四项问题（联锁回调析构竞态、异步暗/平场互相覆盖、MetaImage 相对路径误拒绝、Windows 中文日志路径），随后在二次复审中补强退休回调跨线程二次解除排空（含 `Logging::removeSink` 同类排空）、坏点图（BPM 导入/自动检测）独立分量合并及后台导入/多任务胶囊跟踪。全部新增与补强回归通过；最终复验 Release CTest 6/6（99.81 秒，含 CtVisual 8/8）、Debug 核心 5/5（`-E CtVisual`）及 `WorkbenchKit` 安装 + `WorkbenchNotes.exe --smoke` 通过（原复审明细 `CODE_REVIEW_46FA92CC_2026-12-03.md` 已于 2026-12-20 归档至 Git 历史）。上文独立 SDK 及首轮视觉“0 P0 / 0 P1”等记录属于首轮整改验证，不替代本轮追加修改的验收。

下表保留被替代文档中的验证摘要；均为当时版本、环境和范围的结果，不是本次文档清理重新执行的测试。原始报告可从 `2a1d259e` 的 Git 历史查阅。

| 日期与范围 | 已记录结果与边界 |
| --- | --- |
| 2026-11-26 至 11-29 WorkbenchKit 迁移 | 旧 MainWindow/ImageWorkspaceManager 与旧测试入口已退役；通用框架、独立模板和安装消费者已建立。当前接口、源码地图和执行入口分别以 contracts、本页及 BUILD_AND_RELEASE 为准 |
| 2026-11-29 设备库与安装消费者 | Varex、XRayWorX 独立 Debug/Release 各记录 3/3 测试通过，含自制 SDK/COM 契约；两库及 WorkbenchKit 安装消费者模拟运行通过。不代表真实硬件能力；各库 VALIDATION 与 HARDWARE_ACCEPTANCE 仍保留 |
| 2026-12-01 图像管线 R1–R6、F1/F2 | 已对保存关闭并发修改、旧实时回调、跨文档 pending、旧显示映射、输出邮箱背压、UI 同步计算，以及实时刷新关闭和接收端重绑定补充回归；最终受控探针在已测场景符合预期。后续发现的新保存回调/显示导出/FFT 等问题仍按当前问题汇总处理 |
| 2026-12-01 较早一次 Debug 全量运行 | 前五组 104 个用例通过，CtVisual 完成六项后触及原 180 秒总预算；总计 263.86 秒。最后焦点用例独立复跑约 26.85 秒；完整视觉组在 300 秒预算下 7 项通过，212.16 秒。原始超时不改写为首次通过，后续完整复验结果另见上节 |
| 2026-12-01 源码整理与安装验证 | 当轮 Release 6/6、111 用例通过（71.20 秒）；WorkbenchKit 重新安装、独立模板构建及 `--smoke` 返回 0。后续 main 普通快进、推送及临时分支清理已完成，过程性的 403/分支记录不再作为开发入口 |

历史管线探针的关键结果：`pendingB=1 executedB=1`；换图后像素保持 9000 且非实时来源；并发保存关闭 `closed=0 exists=1`；旧 UI 回调未覆盖新像素；4K/8 ROI 提交低于当次毫秒计时分辨率；重绑定 `oldCount=0 newCount=1`；实时刷新关闭 `proceed=1 liveDirty=0`。这些是局部正确性证据，不是零成本、端到端帧率或真机安全保证。

2026-12-02 按用户清理授权删除 8 份已被现行规范、源码地图和审查结果覆盖的早期文档。清理前 25 个 docs 文件及根 README 已备份到 `out/acceptance/docs-cleanup-20261202/docs-before.zip`，逐文件 SHA-256 清单位于同目录 `manifest.json`；删除名单与替代关系见同目录 `cleanup-result.json`。未闭环的设备与采集历史审查、当前问题汇总、UI 验收及所有契约保留。历史失败原文仍可由备份或 Git 恢复。


## 功能区和设置更新（2026-12-12）

工作流程功能区由 src/modules 下的 RibbonBuilder、DeviceModule、LogAndSettingsModules 组合。功能区入口与常驻应用设置共用 SettingsDialog。应用标识在 resources/brand，彩色图标由 IconManager 和设计令牌提供。默认关闭到系统托盘，托盘不可用时最小化到任务栏。
