# CTStudio 架构护栏与演进契约（永久必读）

> **致所有开发者与 AI Agent**：在新增功能、修复缺陷或重构代码前，**必须先阅读本文件**。本文件定义 CTStudio 的长期产品边界、分层铁律、标准扩展落点与防膨胀红线，防止多人/多 Agent 协作将项目改散、改重或偏离产品方向。

---

## 1. 产品定位与明确非目标（Scope & Non-Goals）

### 1.1 核心定位
CTStudio 是面向 Windows x64 的**工业 X 射线 DR / CT 采集、设备控制与二维图像分析工作站**：
- **设备与安全控制**：双源（`S300` X-RAY WorX、`S600` 600kV）、双探测器（`D4343` Varex 4343HE 面阵、`DLINE` 线阵）、OPC-UA 多轴运动与安全联锁（门禁/急停/故障锁存 `FaultLocked`）。
- **工业扫描与采集配方**：支持面阵 DR、步进 CT、连续 CT、线阵 DR、线阵 CT 及后续扩展的复杂 CT 扫描工艺（偏置/多段/螺旋/多曝光/自由角度表/暗平场穿插/多工位采集队列），输出无损原始数据与精确几何元数据（供上游如 Volume Graphics 消费）。
- **高精度图像管线、统一 CT 切片重建与批处理**：完整保留 9 种工业灰度像素类型（UInt8/Int8/UInt16/Int16/UInt24/Int24/UInt32/Int32/Float32）、2D 校准/降噪/增强/频域/复原/配准/拼接/HDR、亚像素计量、统一 CT 二维切片重建架构（LLNL/LEAP 锥束 CBCT FDK + 原生 C++/CUDA 螺旋 Katsevich 双引擎，配 VG 风格正交投影 ROI 框选、两阶段 COR 标定、基础去环/多项式射束硬化、单层预览与 16/32 位 TIFF 全量导出），以及 CPU/CUDA 高吞吐批处理与序列/体数据格式互转。
- **可复用通用桌面底座**：`WorkbenchKit`（`workbench/` + `include/workbench/`）保持独立通用，不耦合 CTStudio 业务。

### 1.2 明确非目标（禁止擅自引入）
- **不做 3D 体渲染（Volume Rendering / VTK 3D 视口）**：CTStudio 的重建能力限定为面向二维工业切片的统一 CT 重建（LLNL/LEAP 锥束 CBCT FDK 与原生螺旋 Katsevich，导出 16/32 位 TIFF 序列及几何元数据），3D 体渲染与复杂三维后处理仍由上游软件（如 VGSTUDIO MAX）完成。禁止引入 VTK 或过度抽象的 3D 渲染层。
- **不把 WorkbenchKit 变成 CT 专用框架**：禁止在 `workbench/` 或 `include/workbench/` 中出现 `ct::` 符号或业务头文件引用。
- **不引入模拟伪装真机**：缺少 SDK、协议或硬件确认时必须显式返回 `Unavailable` / `CapabilityUnsupported`，严禁静默回退到模拟成功。

---

## 2. 后续核心演进方向（所有架构决策必须服务以下主线）

1. **硬件矩阵横向补齐**：在已落地的 `S300 + D4343 + OPC-UA PLC` 之外，后续会接入真实 `S600`（含 `COL600` 准直钨门）、真实 `DLINE` 线阵探测器及 `P600_AREA` 专属标定。任何设备 UI、适配器和仲裁逻辑都必须可横向新增设备，**禁止复制粘贴整套弹窗或硬编码单设备假设**。
2. **CT 采集与采集配方体系深度扩展（重点演进区）**：
   - 现有 `ScanRecipe` / `ScanRecipePanel` 只是最小雏形；后续将演进为完整工业 CT 配方体系（多模式扫描、完整配方模板库/审批版本、多工位/多步骤采集队列）。
   - **全部面阵扫描统一支持配方级 ROI 扫描**（去掉多余空气空白区，只保存感兴趣区域；ROI 裁剪统一收口在公共面阵帧管线，并同步修正 `ScanGeometry` 探测器中心偏移写入 `geometry.json` / VG 导出，确保重建几何准确）。
   - **配方支持可选前置定位与设备准备**：既支持“当前位置直扫”（单件调试），也支持“自动安全移轴就位 + 切参后再扫”（多工位批扫）。
   - **持久化双层契约**：采用项目自带的 **`Qt6::Sql`（SQLite WAL 模式）** 作为 `<projectRoot>/ctstudio.db` 存放配方模板、不可变审批版本、扫描队列与扫描历史索引；同时保持每次扫描的 `<projectRoot>/runs/<runId>/` 目录完全自包含（保留冻结 `recipe.json`/`geometry.json`/`manifest.json` 与分块原始流，单目录可独立拷贝到外部工作站）。
3. **高吞吐处理、CUDA 加速与纯 C ABI 插件**：继续沿用无 Widget 的 `ct_image_io` / `ct_image_processing` / `ct_batch_cuda` / `ct_image_pipeline` / `ct_plugin_host` 管线，保持精度优先、CPU 参考验证与显存不足安全回退。
4. **商业级可维护交付**：完整中英文双语（零裸中文）、统一设计令牌/QSS、模块化设置页与高隔离自动化回归测试。

---

## 3. 分层与依赖铁律

```text
WorkbenchCore / WorkbenchWidgets        (通用桌面框架：零 ct:: 依赖)
        ↑
ct_app_foundation                       (轻量应用基建：AppSettings / i18n / Notification / Theme / Icon / UiPrimitives)
        ↑
  ┌─────┴──────────────────────────┐
  │ 无 Widget 业务核心层（严禁 QWidget）│
  │  ct_image_io                   │  格式编解码（按格式分文件）
  │  ct_image_processing (+cuda)   │  2D 算法 / 计量 / 批处理引擎
  │  ct_helical_recon (+cuda)      │  原生螺旋 Katsevich CT 重建引擎 / 硬件动态调度 / VG 正交 Scout 与导出
  │  ct_recon (+ct_leap_core)      │  统一 CT 重建抽象层（CBCT LEAP 适配 / 螺旋路由 / 伪影管线 / 续传与调度，LEAP 头文件严禁外泄）
  │  ct_image_pipeline             │  ImageBuffer / Document / Runtime / DisplayPrep
  │  ct_acquisition_core (+Sql)    │  DomainTypes 子头 / 配方库 / 设备仲裁 / 采集执行 / 安全 / RBAC
  │  ct_plugin_host                │  纯 C ABI 插件宿主
  │  devices/*                     │  独立硬件库与适配器（独立库不反向依赖 src/）
  └─────┬──────────────────────────┘
        ↑
  UI 与模块装配层（按域拆库，避免单一巨石）
   ct_image_core      (ImageCanvas / OpenGL & Software Viewport / ImageWindow / Save & Raw 对话框)
   ct_device_ui       (SafetyStatusBanner / DeviceStatusPanels / Varex & XRayWorX 中心 / AEOS / DeviceMgmt)
   ct_image_dialogs   (图像工具/校准/FFT/配方/多图/批处理中心/文件浏览)
   ct_application_modules (Modules / Ribbon / SettingsDialog / Login / Manual / Splash)
```

### 硬边界规则
1. **无 Widget 铁律**：`src/imaging/`、`src/io/`、`src/processing/`、`src/acquisition/`、`src/security/`、`src/plugins/`、`src/diagnostics/`、`devices/`、`workbench/core/` 绝对禁止包含任何 `QWidget` / `QtWidgets` 头文件。
2. **独立设备库隔离**：`devices/xrayworx` 与 `devices/varex4343he` 必须保持可独立 `cmake` 配置编译测试，禁止反向依赖 `src/`；适配层（如 `devices/s300_xcom/`、`src/acquisition/VarexD4343Adapter.*`）负责将厂商类型映射到 `ct::acq`。
3. **UI 不直连硬件**：UI/模块只能经 `AcquisitionRuntime` / `DeviceManager` / `AcquisitionService` 操作硬件，严禁绕过组合授权、联锁、RBAC 和安全门控。
4. **测试最小依赖**：新增纯后端测试（IO/算法/采集/安全/运动）应尽量只链接所需的底层静态库，不无故依赖完整 UI 装配层。

---

## 4. 标准扩展落点（禁止继续向巨石文件堆代码）

| 后续需求 | 唯一推荐落点 | 严禁做法 |
|---|---|---|
| 新增领域类型/枚举 | 放入 `src/acquisition/` 对应子头（`AcquisitionErrors.h` / `DeviceTypes.h` / `MotionTypes.h` / `SampleFrameTypes.h` / `ScanRecipeTypes.h` / `AuditTypes.h`），由 `DomainTypes.h` 聚合导出 | 禁止把所有新结构体继续无脑堆进单一巨型头文件 |
| 新增硬件枚举 UI 显示文本 | 统一注册到 [StatusPanelsInternal.h](../src/ui/components/StatusPanelsInternal.h)（`ct::detail::panels`） | 禁止在每个弹窗/面板的匿名命名空间里再抄写一遍 `switch` |
| 新增设备管理中心弹窗（如 S600 / DLine） | 复用 `src/ui/dialogs/DeviceCenterHelpers.h`（指标卡片 `makeMetricTile`、步骤徽章 `makeStepPill`、活动任务关闭保护 `confirmCloseWhileBusy`）与 `src/ui/components/AsyncPanelCommand.h`（`ct::detail::panels::AsyncPanelCommand` RAII 单飞异步执行器） | 禁止整文件复制 `Varex4343Dialog` / `XRayWorXDialog` |
| 新增 CT 扫描模式 / 采集配方能力 | 扩展 `ScanRecipeTypes.h` 分层结构 + SQLite `RecipeRepository` + 独立扫描执行器（Runner），面阵模式统一复用公共 ROI 裁剪与几何偏移链路 | 禁止继续在 `AcquisitionService.cpp` 增加新的巨大 `switch (recipe.kind)` 分支 |
| 新增图像处理算法 | 复用 `src/processing/FilterAlgorithmHelpers.h`（计时、`finalizeResult`/`canceledResult`/`errorResult`/`blendWithOriginal`）并注册到算法表 | 禁止在每个 `*Algorithms.cpp` 复制 `elapsedMsSince` / `finalizeResult` |
| 新增批处理 CPU/CUDA 步骤 | 共用 `BatchExecutionInternal.h` 中的几何覆盖与有效 ROI 准备函数 `prepareFrameGeometryAndRoi` | 禁止在 `BatchFramePipeline.cpp` 与 `BatchCudaBridge.cpp` 维护两份准备逻辑 |
| 新增图像格式编解码 | 在 `src/io/` 新增按格式命名的独立 `.cpp` 单元并注册至 `ImageCodecRegistry` | 禁止继续往 `CtImageCodec.cpp` 堆砌新格式解析器 |
| 新增设置页 | 参照 `DetectorImagePage` 在 `src/ui/dialogs/` 新建独立 `*SettingsPage` 类并注册到 `SettingsDialog` | 禁止继续把新页面控件直接内联进 `SettingsDialog.cpp` |
| 新增模块/设备诊断信息 | 通过 `src/diagnostics/DiagnosticRegistry.h` 注册脱敏 `DiagnosticProvider`（随诊断包自动导出） | 禁止在 `SettingsDialog.cpp` 中硬编码拼接模块诊断字段 |
| 新增用户可见功能/参数/控件 | 同步更新 `resources/manual/ctstudio_user_manual_zh_CN.html`（逐控件/逐参数说明，仅用 `@TOKEN@`） | 禁止交付新功能/新设置却遗漏说明书或写入硬编码色值 |

---

## 5. 防膨胀与代码质量红线

1. **文件体量红线**：
   - 新增生产源码文件建议控制在 **`≤600 LOC`**，单文件超过 **`800 LOC`** 必须先考虑按职责拆分；禁止给已超过 `1,000 LOC` 的历史大文件继续堆砌新职责。
2. **零跨文件重复样板**：
   - 相同的枚举映射、指标卡片/状态芯片构建、异步防重入线程封装、算法结果封装必须收口到共享内部头/工具单元。
3. **i18n 单轨制**：
   - 所有面向用户的 UI 文本必须使用 `QCoreApplication::translate("CtStudio", "...")`（或 `WorkbenchKit` 内使用 `tr(...)`）并同步更新 `translations/ctstudio_{zh_CN,en_US}.ts`。
   - **禁止新增裸中文 `QStringLiteral("...")`** 作为用户可见界面文案；**禁止新增局部 `t(en, zh)` / `trUi(...)` 双轨辅助函数**。
4. **样式与主题单轨制**：
   - 所有颜色、字号、圆角、间距走 `design/design-tokens.json` + `resources/themes/main.qss`；**禁止在业务 UI C++ 中新增内联 `setStyleSheet(...)`**。
5. **安全门控零退化**：
   - 任何架构重构都必须完整保持 `FaultLocked`、`emergencyStopAll()`、`AppShutdownCoordinator` 安全退出序列、真机校准门控与离线断线判定语义，并以全量 CTest 回归证明。

---

## 6. 五阶段架构优化路线图（追踪基准）

| 阶段 | 分支 / 目标 | 核心范围 | 状态 |
|---|---|---|---|
| **PR 1** | `codex/arch-p1-guardrails-dedup-cmake` | 永久架构护栏文档、`DomainTypes.h` 按域拆分、消除跨文件硬重复（设备弹窗/枚举文案/算法基建/批处理准备段/面板异步执行器）、细化 CMake 目标与修复 `CopyRuntimeDlls.cmake`（含 `open62541.dll`） | 已合入（`21e2629f`） |
| **PR 2** | `codex/arch-p2-io-modules` | 按格式拆分 `CtImageCodec.cpp`、规整 `ImageHistoryStack` 归属、`ImageModule`/`RibbonBuilder` 批处理钩子去重与 `ImageModule` 瘦身 | 已合入（`1d38269c`） |
| **PR 3** | `codex/arch-p3-acquisition-sqlite` | `ScanRecipeTypes` 分层与面阵 ROI/前置定位扩展点、SQLite (`Qt6::Sql`) `RecipeRepository` & `RunIndexStore`、`AcquisitionService` 与 `DeviceManager` 按职责拆文件、`CtAcquisitionTest` 按域拆分 | 已合入（`53b4cd43`） |
| **PR 4** | `codex/arch-p4-ui-settings-shell` | `SettingsDialog` 按 15 页模块化拆分（同步按方案 1 修复失效目录阻断保存）、`LoginDialog` 激活加固、`AppSettings` 按域整理、`WorkbenchShell` 瘦身与 QSS 统一下发 | 已合入（`2608606f`） |
| **PR 5** | `codex/arch-p5-i18n-contracts-release` | 6 个对话框 784 处裸中文与局部 `t()`/`trSync` 清零、`.ts` 与仓检脚本加固、契约与现状文档同步、全量 Release 视觉验收与安装包刷新 | 已合入（`87af3d83`） |

---

## 7. 永久专项工程契约索引（强制遵守）

本文件为架构总纲，以下专项契约分册对各子领域的细则与自动化门禁作出约束，所有开发者与 AI Agent 均须共同遵守：

| 专项契约 | 核心强制要求 | 自动化/验证方式 |
|---|---|---|
| [UI、窗口与交互契约](contracts/ui_window_contract.md) | 零内联 `setStyleSheet`、复用 `UiPrimitives`/`DeviceCenterHelpers`/`AsyncPanelCommand`、零裸中文、零按钮/页签单 `&`、焦点/关闭守卫 | `check-repository.py` + 双语 `--ui-snapshot` |
| [全链路日志与诊断包契约](contracts/logging_diagnostics_contract.md) | 规范 `category`/级别/强制埋点、敏感脱敏红线、可插拔 `DiagnosticRegistry`、标准离线诊断 ZIP | 诊断包自动化回归测试 |
| [设置零膨胀扩展契约](contracts/settings_extension_contract.md) | 领域 struct / `SettingsStore` / SQLite / `hardware.json` 分流、独立 `*SettingsPage`、路径分级非阻断校验 | `CtMigration` 回归 + LOC 棘轮 |
| [使用说明书同步契约](contracts/user_manual_contract.md) | 功能/参数/按钮变更同 PR 同步说明书、逐控件/逐参数模板、仅用 `@TOKEN@` | `check-repository.py` + `UserManual` 快照 |
| [可靠性、安全、持久化与并发契约](contracts/reliability_concurrency_contract.md) | Fail-Closed 与急停安全、Schema 版本化与原子写入、UI ≤100ms 并发取消、GPU 精度优先、纯 C ABI 插件隔离与 DoD | 全量 9/9 CTest + 独立设备库测试 |
