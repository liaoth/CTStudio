# CTStudio 总体架构升级与整改实施总纲（P0–P2）

- **制定日期**：2026-12-03
- **持久化契约**：本文件作为本地持久化施工总纲，随 **Stage 0 → Stage 5** 推进持续更新勾选状态与验证证据，**直至全部阶段完成并通过最终审核**；未经完整验收不得标记为完成。
- **Git 基线核查（2026-12-03）**：
  - `main` / `origin/main`：`93cffa49`（PR #1 `完善工作台交互、图像 IO 与采集安全整改` 已由 `liaoagent123` 批准并 Squash 合并，包含原 `codex/review-remediation-20261203` 全部 4 个提交、124 个文件 `+14,793 / -3,193`）
  - **里程碑 1（Stage 0 + Stage 1）开发分支**：`feat/stage0-1-env-safety`（基于 `main@93cffa49` 切出）

---

## 一、基线增量审计（Baseline Delta Audit）

以下明确区分 `main@93cffa49` 已解决项与仍待推进项，避免重复建设并严格遵守契约边界：

### 1.1 `main@93cffa49`（PR #1）已完成项（不再重复改造）

- **P0/P1 安全与数据闭环（R01–R12 全量落地并附回归）**：
  - **R01**：混合实机模式下严格 Fail-Closed，`acquireLease(allowXRay=true)` 校验非模拟且已硬件确认的安全监测与身份，仅保留只读遥测/通信调试。
  - **R02**：`DeviceManager::requestSwitchPair()` 引入单调切换事务代号，提交与回退前持锁校验，严禁覆盖并发产生的 `FaultLocked`。
  - **R03**：`AcquisitionService` 统一收尾状态机，记录源/探测器/运动三类停止反馈，失败或未知即锁存 `FaultLocked`。
  - **R04**：DR 多帧平均逐帧将全部原始帧写入 `RunStore`，平均图作为派生 artifact 关联。
  - **R05 & R09**：`RunStore` 区分历史终态与当前校验完整性（坏 chunk、缺索引、配置快照异常明确报错），逐层传播落盘写错误。
  - **R06 & R10**：`.raw` 持久化 `RawImportOptions` 至 `sourceDescriptor`，`Ctrl+S` 保存布局跳过未保存 `Memory`/`LiveStream` 瞬态窗；`ProcessingPresetStore` 采用副本校验 + 原子交换。
  - **R07 / I01–I12**：图像管线多车道调度、取消令牌与版本校验完成。
  - **R08**：`StatusPanels` 硬件长任务（`runSourceMaintenance`、运动定位/回零、故障复位、光阑/滤片等）迁至受管后台队列，GUI 线程不再阻塞。
  - **R11 & R12**：`AcquisitionService::validateRecipe()` fail-fast 校验焦点/滤片/光阑一致性；`RunStore` 对 `ScanRecipe` 使用版本化全量序列化契约。
- **F01–F04 及四轮复审补强**：
  - `SafetyMonitor` 退休回调跟踪排空与线程局部防 AB-BA 死锁、`Logging::removeSink` 同类排空；
  - 暗场/平场/坏点图（BPM 导入及自动检测）独立分量合并与 `cancelJob(JobHandle)` 精确取消；
  - Windows 中文日志路径支持（`SPDLOG_WCHAR_FILENAMES`）。
- **编解码、桌面 UX 与构建合规**：
  - `CtImageCodec` 安全上限（单帧 256M 像素、`.nii.gz` 解压 1 GiB、`.mhd` 相对路径穿越/UNC 防护、TIFF 条带预检）；
  - 已全面移除 `.ctimg` 并将默认无损保存迁移至 16-bit 无压缩 Baseline TIFF，新增 RAW 尺寸智能推断与全窗拖拽导入；
  - 9 个处理/复原/测量工具面板已接入 ADS 默认悬浮且支持四向停靠，主状态栏已建立统一任务进度胶囊；
  - `CMakePresets.json` 已去除硬编码本机绝对路径，根工程开启 `/W4 /permissive-` 零告警，补齐 Debug/Release DLL 部署与第三方许可打包；
  - `design/design-tokens.json` 已提亮深色/浅色/冷风三套主题辅助与禁用文字对比度。

### 1.2 基于 `main@93cffa49` 仍存在的缺口与审核补充约束

- **本机依赖缺口（通过新增 Stage 0 解决）**：本机当前仅装有 `VS2022`、`Qt 6.10.2 MSVC`、`Ninja`、`CMake`，尚无 `OpenCV`、`wavelib`、`ZLIB`（及可选 `ITK`），且仓库缺少 `vcpkg.json` 与 `.github/workflows/ci.yml`。
- **God-Class 膨胀与遗留小项**：
  - `src/ui/windows/ImageWindow.cpp`（2,761 行）、`workbench/widgets/WorkbenchShell.cpp`（2,684 行，仍含 13 处内联 `setStyleSheet()`）、`src/CtModules.cpp`（2,085 行）、`src/ui/components/ImageCanvas.cpp`（2,012 行）、`src/acquisition/AcquisitionService.cpp`（1,575 行）、`src/ui/components/StatusPanels.cpp`（1,365 行）。
  - PR #1 审查记录的 3 处非阻塞细节将纳入对应 Stage 顺手收拢：`Logging::removeSink` 双 sink 跨线程自移除防死锁（Stage 2）、`RawImportDialog`/`SettingsDialog` 3 处内联 `setStyleSheet`（Stage 5）、`docs/BUILD_AND_RELEASE.md` 过时描述（Stage 0）。
- **结构性契约约束（2026-12-03 方案审核修订）**：
  1. **插件层边界**：Stage 4 动态插件加载器必须严格留在 CTStudio 应用侧（`src/plugins/`），**不得进入 `WorkbenchKit`**（同步更新 `docs/contracts/execution_contract.md` 与 `interface_registry.md`）。
  2. **角色衔接**：Stage 1 `SafetyStatusBanner` 先绑定现有 `DeviceManager::currentRole()`；Stage 2 引入 `UserAuthService` 时替换既有 `ct.acq.role` 手动切换入口。
  3. **i18n 前置重构**：Stage 5 先将 Ribbon 页/分组路由从中文显示标题切至**稳定不翻译 ID**，再推进全量 `tr()` 与 `zh_CN`/`en_US` `.ts/.qm`。

---

## 二、已锁定的架构决策与里程碑 PR 节奏

| 决策域 | 已锁定方案 |
| :--- | :--- |
| **大里程碑 PR 节奏** | **PR #2**：Stage 0 + Stage 1 → **PR #3**：Stage 2 → **PR #4**：Stage 3 → **PR #5**：Stage 4 → **PR #6**：Stage 5；每个里程碑经测试/视觉审阅与 `liaoagent123` 审批后 Squash 合并进 `main` |
| **混合模式安全策略** | 严格 Fail-Closed：任一安全联锁为模拟或未硬件确认时，严禁真实源申请出束与可能出束的维护，仅允许只读遥测与通信诊断 |
| **全局安全横幅** | `WorkbenchShell` 暴露通用顶部插槽（Ribbon 下方），CTStudio 注入常驻紧凑安全条（30–34px）；出束/联锁断开/`FaultLocked` 自动展开高危醒目态 + 大号等宽 `kV/µA` + 一键软件关束 |
| **Fluent 图标管理** | 脚本扫描源码引用与显式白名单，精简保留 ~150–300 个 SVG（含 `LICENSE` 与 `UPSTREAM.json`）编译入 Qt `.rcc`，从 Git 与部署目录移除剩余 2.1 万散文件 |
| **角色权限体系** | 完整三角色 RBAC（操作员 / 工程师 / 管理员）：强制启动登录、功能与服务层双层拦截、操作全量绑定当前账号写入审计日志（保留隔离测试夹具保障 CTest 确定性） |
| **GPU 渲染架构** | 抽象 `IImageViewportRenderer`（预留 `QRhiWidget`），首发 `QOpenGLWidget`（OpenGL 3.3 Core：`GL_R16`/`GL_R32F` + 双 PBO + GLSL 实时 W/L/Gamma/反相/伪彩 + `QPainter` 叠画 2D 亚像素矢量 + `Qt::AA_ShareOpenGLContexts`）+ 自动 CPU 回退；GPU 只负责显示，算法/测量/保存仍读 `ImageBuffer` |
| **动态插件体系** | 仅位于 CTStudio 业务侧（`src/plugins/`）：纯 C 稳定 ABI + Header-Only C++ SDK；启动扫描 `manifest.json`（ABI+SHA-256）+ 设置页插件管理器（启停重启生效）；首版覆盖算法与硬件设备（强制服从 `DeviceManager` 联锁与 `hardware.json` 管理员白名单） |
| **国际化（i18n）** | 先建立稳定不翻译 Ribbon/命令 ID，再统一使用英文规范文案作 `tr()` 源码键 + `zh_CN` / `en_US` `.ts/.qm` + CMake `Qt6::LinguistTools` + 切换后提示重启生效 |
| **UI/UX 动作级精修** | 工业克制 Fluent 精细态：扩展 `design-tokens.json` v2.0 全 8 态令牌矩阵，零几何抖动 + 关键自定义控件 80–120ms 轻动效（可关闭）+ 清零 `WorkbenchShell`（13 处）与对话框（3 处）内联样式 |

---

## 三、分阶段施工清单（Stage 0 → Stage 5）

### Stage 0（环境就绪、`vcpkg.json` 与 CI 门禁）— 归属 PR #2

- [x] **Step 0.1 · 依赖清单与仓库规范补齐**
  - 新增根目录 `vcpkg.json`（锁定 `baseline: aa51188912cc6622d21fef9663697914f94e2855`，依赖 `opencv4[calib3d,contrib,fs,intrinsics,nonfree,thread]`、`wavelib`、`zlib` 及可选 `itk` feature）。
  - 更新 `.gitignore`（补充 `vcpkg_installed/`）并新增 `CMakeUserPresets.json.example` 引导本机 `CMAKE_PREFIX_PATH` 与 `CMAKE_MAKE_PROGRAM`。
  - 同步更新 `docs/BUILD_AND_RELEASE.md`（修正 `CMakePresets.json` 仍含本机路径的过时描述）与 `docs/contracts/dependency_registry.md`。
- [x] **Step 0.2 · CI/CD 工作流门禁**
  - 新增 `.github/workflows/ci.yml`：覆盖仓库卫生校验（`tools/check-repository.py`）、独立设备库（`varex4343he` / `xrayworx`）离线回归以及 `CTStudio` Release 构建 + CTest 门禁。
- [x] **Step 0.3 · 本机 `D:\vcpkg-work` 依赖安装与基线 6/6 CTest 复验**
  - 在 `D:\vcpkg-work\vcpkg` 引导新版 `vcpkg`（`2026-11-30`），以 Manifest 模式将 `opencv4[calib3d,contrib,fs,intrinsics,nonfree,thread]`（4.14.0）、`wavelib`（2025-12-12）、`zlib`（1.4）安装至 `D:\vcpkg-work\installed`（下载/构建缓存全放 `D:`，未占用 `C:`）。
  - 生成 gitignored 本机 `CMakeUserPresets.json`（指向 `C:/Qt/6.10.2/msvc2022_64` 与 `D:/vcpkg-work/installed/x64-windows`），完成 `local-release` 全量构建、串行 `6/6` CTest 通过（178.66 秒：`WorkbenchKit` 1.55s、`CtMigration` 74.17s、`CtAcquisition` 14.17s、`CtImageProcessing` 10.25s、`CtImagePipeline` 21.79s、`CtVisual` 56.70s；可选 `CT_HAVE_ITK=0`，`ItkDeconvolutionAnd2DRegistration` 按预期跳过）、`python tools/check-repository.py`（22,095 文件、0 错误）及 `git diff --check`。

---

### Stage 1（P0）：全局工业安全横幅 — 归属 PR #2

- [x] **Step 1.1 · `WorkbenchShell` 通用顶部横幅插槽**
  - 在 `include/workbench/WorkbenchShell.h` 与 `workbench/widgets/WorkbenchShell.cpp` 新增通用 `setTopBannerWidget(QWidget *banner)`（零 CT 业务类型或文案）。
  - 确保顶部横幅与 Ribbon、两层 ADS、专注模式（Focus Mode）、布局保存/恢复及 100%/150% DPI 协调，不破坏 `WorkbenchKit` 独立模板 `templates/workbench-app`。
- [x] **Step 1.2 · `SafetyStatusBanner` 工业安全状态横幅**
  - 新增 `src/ui/components/SafetyStatusBanner.{h,cpp}`，通过 `CtModules` 注入 `WorkbenchShell` 顶部插槽：
    - **Idle / SIM 常态**：30–34px 紧凑中性表面，显示 `SIM` / `REAL` 独立徽标、当前源探组合、联锁状态灯、系统态与当前角色徽标（Stage 1 绑定 `DeviceManager::currentRole()`，Stage 2 升级绑定 `UserAuthService`）。
    - **X-RAY ON 出束态**：自动展开为高对比琥珀/红警示条 + 大号等宽实时 `kV / µA` 读数 + 醒目一键「软件关束」按钮（独立非阻塞直达 `DeviceManager::manualXRayOffAll()`，明确标注为软件命令而非硬件急停）。
    - **FaultLocked / 门禁断开态**：红边锁存横幅 + 明确故障码/原因 + 复位入口。
- [x] **Step 1.3 · Stage 1 + PR #2 验证与视觉验收**
  - 新增 `CtVisual` / `CtAcquisition` 联动测试，验证横幅在 `Idle` / `SIM` / `X-RAY ON` / `FaultLocked` 四态切换、关束按钮即时响应及不阻塞事件循环。
  - 输出 4 主题 × 100%/150% DPI 真机截图并完成人工视觉复查；经 `liaoagent123` 审批后合并 PR #2。

---

### Stage 2（P1）：图标精简、三角色 RBAC、大类拆解与崩溃诊断 — 归属 PR #3

- [ ] **Step 2.1 · Fluent SVG 精简入库与 `.rcc` 打包**
  - 新增 `tools/sync-fluent-icons.py`：自动扫描源码 `IconManager::bind`/`icon`、QSS 引用及显式白名单，提取实际使用到的 ~150–300 个 SVG（保留 `LICENSE` 与 `UPSTREAM.json`）至 `resources/icons/curated/`。
  - 通过 `qt_add_resources` 将精选图标编译进二进制 `.rcc` 资源；更新 `src/ui/theme/IconManager.cpp`、`CMakeLists.txt`、`tools/check-repository.py`、`docs/MAINTENANCE.md` 与 `docs/PROJECT_STATUS.md`。
  - 从 Git 源码树及部署目录移除剩余 2.1 万个未引用 SVG 散文件，确保 0 图标缺失回归。
- [ ] **Step 2.2 · 完整三角色 RBAC（操作员 / 工程师 / 管理员）**
  - 新增 Widget-Free 安全认证服务 `src/security/UserAuthService.{h,cpp}`：加盐 PBKDF2-SHA256 凭据库、防暴力锁定、闲置自动锁屏、默认管理员首次改密引导及测试隔离夹具。
  - 建立 UI + 服务层双层权限拦截：
    - **Operator（操作员）**：浏览图像、执行已批准配方扫描、基础测量；隐藏且在服务层硬拦截参数修改/标定/高级算法/插件与用户管理。
    - **Engineer（工程师）**：含 Operator 全部权限 + 源/运动/标定调参、配方编辑、全部图像处理与分析工具。
    - **Admin（管理员）**：含 Engineer 全部权限 + 插件启停管理、安全策略、用户账号/角色管理、审计日志导出。
  - 将 `AlarmAuditService` 所有操作日志全部绑定 `userId + role`；升级替换 `StatusPanels` 原有的 `ct.acq.role` 模拟切换下拉框；新增 `LoginDialog`、安全条账号切换/锁屏胶囊、设置页「用户与权限管理」面板。
- [ ] **Step 2.3 · God-Class 模块化拆解与历史细节加固（零行为退化）**
  - `src/CtModules.cpp` (2,085 行) → 拆分为 `ImageModule.cpp`、`DeviceModule.cpp`、`LogAndSettingsModules.cpp`、`RibbonBuilder.cpp`。
  - `src/ui/windows/ImageWindow.cpp` (2,761 行) → 抽离 `ImageWindowToolbarController` 与 `ImageWindowProcessingCoordinator`。
  - `src/ui/components/StatusPanels.cpp` (1,365 行) → 拆分为 `SourceControlPanel.cpp`、`DetectorAuxPanel.cpp`、`MotionControlPanel.cpp`、`AcquisitionControlPanel.cpp`。
  - `workbench/widgets/WorkbenchShell.cpp` (2,684 行) → 抽离 `TaskProgressController`、`DockKeyboardNavigator`、`LayoutPersistenceCoordinator`。
  - 顺带补强 `workbench/core/Logging.cpp` `removeSink` 线程局部活动栈（与 `SafetyMonitor.cpp` 对齐消除双 sink 跨线程自移除 AB-BA 理论边界）。
- [ ] **Step 2.4 · 崩溃捕获与离线诊断包**
  - 新增 `src/diagnostics/CrashHandler.{h,cpp}`（Windows `SetUnhandledExceptionFilter` + `MiniDumpWriteDump`）及设置/帮助入口「一键导出离线诊断包」。
- [ ] **Step 2.5 · Stage 2（PR #3）验收门槛**
  - 新增 RBAC 越权硬拒绝、审计绑定、命令图标完整性、双 sink 自移除并发与诊断包测试；全量 CTest、安装消费方与视觉检查全绿。

---

### Stage 3（P2-A）：GPU 渲染层重构（高帧率纹理直传与 Shader 映射）— 归属 PR #4

- [ ] **Step 3.1 · `ImageCanvas` 渲染解耦**
  - 拆解 `src/ui/components/ImageCanvas.cpp` (2,012 行) 为 `ImageViewportController` + `IImageViewportRenderer` 抽象后端接口（预留 `QRhiWidget` 扩展槽位）。
- [ ] **Step 3.2 · `OpenGLImageViewport`（OpenGL 3.3 Core）**
  - 初始化 `Qt::AA_ShareOpenGLContexts` 与 OpenGL 3.3 Core 默认格式；GPU 纹理仅作显示缓存，像素唯一真相保留在 `ImageDocument::ImageBuffer`（ADS 浮动/停靠上下文重建自动按 `bufferId` 重传）。
  - `GL_R16` / `GL_R32F` 原始像素直传 + 双 PBO 异步 DMA 上传 + GLSL 330 Shader 实时窗宽/窗位、Gamma、反相、1D LUT 伪彩与过/欠曝高亮。
  - `paintGL()` 后直接使用 `QPainter(this)` 叠画高 DPI 抗锯齿 2D 亚像素轮廓、测量标尺、ROI 与手柄；隐藏标签按显存 LRU 回收。
- [ ] **Step 3.3 · `SoftwareImageViewport` 自动回退**
  - OpenGL 3.3 Core 不可用或传入 `--software-render` 时无缝降级到 CPU `QPainter` 渲染。
- [ ] **Step 3.4 · Stage 3（PR #4）验证与性能基准**
  - GPU/CPU 渲染一致性回归（误差 $\le 1/255$）、ADS 反复浮动/停靠压力测试、`3072×3072` 连续 W/L 拖拽与实时预览 FPS 基准报告。

---

### Stage 4（P2-B）：动态插件与扩展体系（纯 C 稳定 ABI + SDK）— 归属 PR #5

- [ ] **Step 4.1 · 纯 C 稳定 ABI 契约定义（仅隶属 CTStudio）**
  - 同步更新 `docs/contracts/execution_contract.md` 与 `interface_registry.md`，明确动态插件体系仅限 CTStudio 业务层（`src/plugins/`），保持 `WorkbenchKit` 编译时注册纯洁性。
  - 新建 `include/ctstudio_plugin_abi/`（`ct_plugin_common.h`、`ct_algorithm_plugin.h`、`ct_device_plugin.h`）。
- [ ] **Step 4.2 · Header-Only C++ SDK 与独立示例工程**
  - 新建 `include/ctstudio_plugin_sdk/` 与 `examples/plugins/`（1 个算法插件 DLL + 1 个模拟探测器插件 DLL）。
- [ ] **Step 4.3 · 宿主 `PluginManager` 与安全隔离**
  - 新增 `src/plugins/PluginManager.{h,cpp}`：扫描 `manifest.json`（ABI 版本/x64 架构/可选 SHA-256），桥接至 `ImageFilterRegistry` 与 `DeviceManager`（强制服从联锁门禁与 `hardware.json` 管理员白名单）。
- [ ] **Step 4.4 · 插件管理器 UI 与集成验收（PR #5）**
  - 设置页新增「插件管理器」（仅 Admin 可启停，变更后重启生效）+ 全链路集成测试（ABI 失配、损坏 DLL、异常隔离、取消与越权拦截）。

---

### Stage 5（P2-C & P2-D）：`tr()` 国际化与 UI/UX 动作级精修 — 归属 PR #6

- [ ] **Step 5.1 · 稳定 Ribbon 路由 ID + `tr()` + Qt Linguist**
  - 先将 `WorkbenchShell` / `CtModules` 中以中文标题为键的 Ribbon 页切换与路由（如 `setCurrentPage`、`--ui-snapshot` 等）重构为稳定非翻译 ID，再全面迁移至英文规范 `tr()` / `QT_TRANSLATE_NOOP` 源码键。
  - `CMakeLists.txt` 接入 `Qt6::LinguistTools`（`qt_add_translations`），维护 `ctstudio_zh_CN.ts` / `ctstudio_en_US.ts` 与独立 `workbenchkit_*.ts/.qm`；设置页支持切换语言并提示重启生效；`tools/check-repository.py` 增设裸中文提示检查。
- [ ] **Step 5.2 · 扩展 `design/design-tokens.json` 至 v2.0 全 8 态矩阵**
  - 补齐 4 套主题全状态边框/表面/行/标签/分隔条/动效令牌，同步更新 `resources/themes/*.qss` 与 `docs/UI_DESIGN_SPEC.md`（修正“七页→八页 Ribbon”等过时表述）。
- [ ] **Step 5.3 · 落地全控件动作级视觉规格（零 1px 几何抖动）**
  - 严格落地 **Normal / Hover / Pressed / Focus / Checked-Active / Disabled / ReadOnly / Error** 8 态反馈，零几何跳动，为关键自定义控件增加 80–120ms 轻动效与「减少动效」开关。
- [ ] **Step 5.4 · 内联 QSS 清零与细节打磨**
  - 清零 `workbench/widgets/WorkbenchShell.cpp` 全部 13 处及 `RawImportDialog.cpp`/`SettingsDialog.cpp` 3 处内联 `setStyleSheet()`，统一收拢至令牌化模板 QSS，并解决 `UI_DESIGN_ACCEPTANCE.md` 遗留 P2 排版备注。
- [ ] **Step 5.5 · Stage 5（PR #6）视觉与双语终极验收**
  - 4 主题 × 8 态控件画廊自动截图与对比度/像素边界断言 + `zh_CN`/`en_US` 双语全页截图 + 100%/150% DPI 复核。

---

## 四、总纲进度与审核追踪看板

| 阶段 | 归属 PR | 核心范围 | 状态 | 分支 / 提交 | 自动化测试 | 视觉审阅 | 审核签字 |
| :--- | :---: | :--- | :---: | :---: | :---: | :---: | :---: |
| **Stage 0** | **PR #2** | `vcpkg.json` + CI + 本地 `D:\vcpkg-work` 就绪 + 基线 6/6 CTest | `[x] 已完成` | `feat/stage0-1-env-safety` | Release 6/6 (178.66s, `CT_HAVE_ITK=0`) + `check-repository.py` 0错 | — | 已通过（待随 PR #2 审核） |
| **Stage 1 (P0)** | **PR #2** | `WorkbenchShell::setTopBannerWidget` + `SafetyStatusBanner` | `[x] 已完成` | `feat/stage0-1-env-safety` | Release CTest 6/6 (199.57s, `CT_HAVE_ITK=0`) + `--ui-snapshot` 0错 + `WorkbenchNotes --smoke` 0错 + `check-repository.py` 0错 | `out/acceptance/stage1-safety-banner` | 已验证（待 PR #2 合并） |
| **Stage 2 (P1)** | **PR #3** | `.rcc` 精简图标 + 三角色 RBAC + 大类拆解 + `Logging` + Crash/诊断包 | `[ ] 进行中` | — | — | — | 待审核 |
| **Stage 3 (P2-A)** | **PR #4** | `QOpenGLWidget` (R16/R32F + PBO + GLSL) + `QPainter` 矢量 + CPU 回退 | `[ ] 未开始` | — | — | — | 待审核 |
| **Stage 4 (P2-B)** | **PR #5** | CTStudio 专属纯 C 稳定 ABI + SDK + 示例插件 + `PluginManager` | `[ ] 未开始` | — | — | — | 待审核 |
| **Stage 5 (P2-C/D)** | **PR #6** | 稳定页 ID + `tr()` + Linguist + 8 态 Token + 动作微规范 + 内联 QSS 清零 | `[ ] 未开始` | — | — | — | 待审核 |
