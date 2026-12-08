# CTStudio 总体架构升级与整改实施总纲（P0–P2）

- **制定日期**：2026-12-03
- **持久化契约**：本文件作为本地持久化施工总纲，随 **Stage 0 → Stage 5** 推进持续更新勾选状态与验证证据，**直至全部阶段完成并通过最终审核**；未经完整验收不得标记为完成。
- **Git 基线核查（2026-12-07 更新）**：
  - `main` / `origin/main`：`ff47976e`（PR #1 `93cffa49` + PR #2 Stage 0/1 由 `liaoagent123` 批准并 Squash 合并）
  - **里程碑 2（Stage 2 + Stage 3 + Stage 4 + Stage 5 合并交付）开发分支**：`feat/stage2-5-full-upgrade`（各阶段在本地保留增量检查点提交，全部完成并经完整验证后按最新 `origin/main` 压缩为单一提交并发起单一 PR #3）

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
| **大里程碑 PR 节奏** | **PR #2**（已合并 `ff47976e`）：Stage 0 + Stage 1 → **PR #3**（按用户指令将 Stage 2 + Stage 3 + Stage 4 + Stage 5 合并为单一提交与单一 PR 交付），经全量测试/视觉审阅与 `liaoagent123` 审批后 Squash 合并进 `main` |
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

### Stage 2（P1）：图标精简、三角色 RBAC、大类拆解与崩溃诊断 — 归属 PR #3（阶段检查点已完成）

- [x] **Step 2.1 · Fluent SVG 精简入库与 `.rcc` 打包**
  - 新增 `tools/sync-fluent-icons.py`：自动扫描源码 `IconManager::bind`/`icon`、QSS 引用及显式白名单，提取实际使用到的 261 个 SVG（保留 `LICENSE` 与 `UPSTREAM.json`）至 `resources/icons/curated/`。
  - 通过 `qt_add_resources` 将精选图标编译进 `.rcc` 资源；更新 `src/ui/theme/IconManager.cpp`、`src/ui/layouts/WorkspaceLayout.cpp`、`CMakeLists.txt`、`tools/check-repository.py`、`tests/CtMigrationTest.cpp`、`docs/contracts/dependency_registry.md` 与 `docs/PROJECT_STATUS.md`。
  - 从 Git 源码树及构建目录移除剩余 2.1 万个未引用 SVG 散文件，确保 0 图标缺失回归。
- [x] **Step 2.2 · 完整三角色 RBAC（操作员 / 工程师 / 管理员）**
  - 新增 Widget-Free 安全认证服务 `src/security/UserAuthService.{h,cpp}`：加盐 PBKDF2-HMAC-SHA256（100,000 次迭代）凭据库、5 次失败防暴力锁定（300 s）、900 s 闲置自动锁屏、默认 `admin` 首次改密拦截及最后活跃 Admin 保护。
  - 建立 UI + 服务层双层权限拦截，将 `AlarmAuditService` 所有审计日志绑定 `actorUserId + role`，保留软件关束/全轴停止无条件放行；升级替换 `ct.acq.role`，新增 `LoginDialog`、`#SafetyRoleButton` / `#SafetyLockBtn` 胶囊与设置页「用户与权限」面板。
- [x] **Step 2.3 · God-Class 模块化拆解与历史细节加固（零行为退化）**
  - `src/CtModules.cpp` → 拆分为 `src/modules/{ModuleHelpers.h,RibbonBuilder.cpp,ImageModule.cpp,DeviceModule.cpp,LogAndSettingsModules.cpp}`。
  - `src/ui/windows/ImageWindow.cpp` → 抽离 `ImageWindowToolbarController.cpp` 与 `ImageWindowProcessingCoordinator.cpp`。
  - `src/ui/components/StatusPanels.cpp` → 拆分为 `StatusPanelsInternal.h` + `SourceControlPanel.cpp`、`DetectorAuxPanel.cpp`、`MotionControlPanel.cpp`、`AcquisitionControlPanel.cpp`。
  - `workbench/widgets/WorkbenchShell.cpp` → 抽离私有 `WorkbenchShellImpl.h`（不进入安装树）、`TaskProgressController.cpp`、`DockKeyboardNavigator.cpp`、`LayoutPersistenceCoordinator.cpp`。
  - 补强 `workbench/core/Logging.cpp` `removeSink` 线程局部活动栈与条件变量排空，消除双 sink 跨线程自移除 AB-BA 边界。
- [x] **Step 2.4 · 崩溃捕获与离线诊断包**
  - 新增 Widget-Free `src/diagnostics/CrashHandler.{h,cpp}`（Windows `SetUnhandledExceptionFilter` + `MiniDumpWriteDump` 保留近 10 份，及 ZLIB 标准 `.zip` 离线诊断包，强制排除原始 CT 图像、`users.json` 及凭据），接入 `main.cpp`、`SettingsDialog::exportDiagnostics()` 与 Ribbon `ct.diag.bundle`。
- [x] **Step 2.5 · Stage 2 验收门槛**
  - 新增 4 项专项回归（双 sink 自移除并发、RBAC 越权硬拒与锁定/审计、脱敏诊断包 `.zip`、`.rcc` 全命令图标与 RBAC 弹窗视觉）；Release 6/6 CTest（193.37 s）、`--ui-snapshot`、`WorkbenchKit` 安装与 `WorkbenchNotes.exe --smoke`、`check-repository.py` 及视觉检视全部通过。

---

### Stage 3（P2-A）：GPU 渲染层重构（高帧率纹理直传与 Shader 映射）— 归属 PR #3 (合并)

- [x] **Step 3.1 · `ImageCanvas` 渲染解耦**
  - 拆解 `src/ui/components/ImageCanvas.cpp` 为 `ImageCanvas.cpp`、`ImageCanvasOverlayPainter.cpp` 与 `ImageViewportController.cpp`，引入 `ImageCanvasInternal.h` 与 `IImageViewportRenderer` 抽象后端接口（预留 `RhiReserved` 扩展槽位），保持 `WorkbenchKit` 零 OpenGL 依赖。
- [x] **Step 3.2 · `OpenGLImageViewport`（OpenGL 3.3 Core）**
  - 初始化 `Qt::AA_ShareOpenGLContexts` 与 OpenGL 3.3 Core 默认格式（先实化 `WorkbenchShell` 顶层 `HWND` 避免首次 OpenGLSurface 污染 QWindowKit WndProc）；GPU 纹理仅作显示缓存，像素唯一真相保留在 `ImageDocument::ImageBuffer`。
  - `GL_R8` / `GL_R16` / `GL_R32F` 原始像素直传 + 双 ping-pong PBO 异步 DMA 上传 + GLSL 330 Shader 实时窗宽/窗位、Gamma、反相、1D LUT 伪彩（`Grayscale`/`HotIron`/`Viridis`/`Rainbow`）与过/欠曝高亮。
  - 纯 OpenGL 3.3 Core 离屏 HiDPI 预乘 `RGBA8888_Premultiplied` 叠加纹理缓存（消除 `QOpenGLWidget` 上 `QPainter(this)` 引发的 Core Profile `QOpenGL2PaintEngineEx` 退出崩溃），保留亚像素矢量测量、十字准星与直方图 HUD；隐藏标签按 `512 MiB` 显存 LRU 回收。
- [x] **Step 3.3 · `SoftwareImageViewport` 自动回退**
  - OpenGL 3.3 Core 不可用或传入 `--software-render` / `CTSTUDIO_SOFTWARE_RENDER=1` 时无缝降级到 CPU `QPainter` (`Format_ARGB32`) 渲染与 HiDPI `captureRenderedFrame()`。
- [x] **Step 3.4 · Stage 3（PR #3 合并）验证与性能基准**
  - GPU/CPU 渲染一致性回归（Diff $\le 1/255$）、ADS 反复浮动/停靠上下文恢复压力测试、`3072×3072 Mono16` 连续 W/L 拖拽（mean `4.79 ms` / `~208.6 FPS`）与实时帧上传渲染（mean `29.28 ms` / `~34.2 FPS`），Release 6/6 CTest（`220.91 s`）与 GPU/CPU 双 `--ui-snapshot`（20/20 pass）及视觉核查全部通过。

---

### Stage 4（P2-B）：动态插件与扩展体系（纯 C 稳定 ABI + SDK）— 归属 PR #3 (合并)

- [x] **Step 4.1 · 纯 C 稳定 ABI 契约定义（仅隶属 CTStudio）**
  - 已同步更新 `docs/contracts/execution_contract.md` 第 3 条与 `interface_registry.md`，明确动态插件体系仅限 CTStudio 业务层（`src/plugins/`），保持 `WorkbenchKit` 编译时注册纯洁性。
  - 新建 `include/ctstudio_plugin_abi/`（`ct_plugin_common.h`、`ct_algorithm_plugin.h`、`ct_device_plugin.h`，纯 C v1.0 稳定 ABI）。
- [x] **Step 4.2 · Header-Only C++ SDK 与独立示例工程**
  - 新建无 Qt/OpenCV/CTStudio 内部依赖的 `include/ctstudio_plugin_sdk/PluginSdk.hpp` 与独立可编译的 `examples/plugins/`（`ct_plugin_algo_gain_offset.dll` + `ct_plugin_sim_detector.dll`）及 ABI 失配测试 DLL。
- [x] **Step 4.3 · 宿主 `PluginManager` 与安全隔离**
  - 新增无 QtWidgets 依赖的 `ct_plugin_host`（`src/plugins/PluginManager.{h,cpp}`）：扫描校验 `manifest.json`（`formatVersion==1`/ABI 主次版本/`x64`/防路径穿越/可选白名单与 SHA-256），Windows SEH + C++ 异常隔离封装，`ImageFilterRegistry::unregisterAlgorithm` 与 `DeviceManager::registerPluginDetector` / `acquirePluginDetectorFrame`（强制校验联锁门禁与 `hardware.json` `plugins` 白名单策略）。
- [x] **Step 4.4 · 插件管理器 UI 与集成验收（PR #3 合并）**
  - `SettingsDialog` 新增「插件管理」页签（`plug_connected` 图标，仅 `Admin` 可启停/重扫且持久化 `AppSettings::disabledPluginIds()` 与重启生效横幅）；新增 `CtPluginHost`（5 项全链路安全/SEH/RBAC/联锁用例）及 `CtVisual` 管理员/操作员双态截图，Release 7/7 CTest（`205.57 s`）与独立 `examples/plugins` 编译全部通过。

---

### Stage 5（P2-C & P2-D）：`tr()` 国际化与 UI/UX 动作级精修 — 归属 PR #3 (合并)

- [x] **Step 5.1 · 稳定 Ribbon 路由 ID + `tr()` + Qt Linguist**
  - 已为 `workbench::CommandPlacement` 新增 `pageId`，`WorkbenchShell` 新增 `pageIds()`、`setCurrentPageById()` 与 `installWorkbenchTranslator()`；CTStudio 定义 `ct::pages::*` 稳定页 ID 与 `--ui-snapshot` 英文文件命名（`<pageId>.png` 等），消除以中文标题作路由键的脆性耦合。
  - `CMakeLists.txt` 接入 `Qt6::LinguistTools`（`qt_add_lrelease` + `qt_add_resources`），交付 `translations/{workbenchkit,ctstudio}_{zh_CN,en_US}.ts`（`lrelease` 编译 540 条全部 `finished` / 0 `unfinished`），新增 `--lang <locale>` 与 `SettingsDialog` 语言选择；`tools/check-repository.py` 对 15 个已迁移 UI 文件执行裸中文 `QStringLiteral` 与 TS XML 完整性校验。
- [x] **Step 5.2 · 扩展 `design/design-tokens.json` 至 v2.0 全 8 态矩阵**
  - 已升级至 `ctstudio-design-tokens/v2`（`version: 2.0.0`），补齐 4 套主题全状态表面/边框/表格行/标签/分隔条/滚动条与 `motion`（`fastMs=80`, `normalMs=120`, `reducedMs=0`）令牌；同步更新 `resources/themes/*.qss`（含 Light 滚动条高可见度与 150% DPI 自适应）及 `docs/UI_DESIGN_SPEC.md`（修正八页 Ribbon 与 Section 11 规格）。
- [x] **Step 5.3 · 落地全控件动作级视觉规格（零 1px 几何抖动）**
  - 已严格落地 **Normal / Hover / Pressed / Focus / Checked-Active / Disabled / ReadOnly / Error** 8 态视觉样式（含 `[validationState="error"]`、`:read-only`、tab 恒定 `border-bottom` 零跳动），新增 `SmoothTransitionHelper`（80/120 ms `OutCubic`）、`ColorSwatchButton` 及 `AppSettings::reducedMotion()` 开关。
- [x] **Step 5.4 · 内联 QSS 清零与细节打磨**
  - 已彻底清零 `workbench/` 全部内联 `setStyleSheet()`（提取 `default_ribbon.qss` / `default_sysbuttons.qss` 资源与 `statusState="error"` 动态属性）及 `src/` 非主题内联样式（仅保留 `ThemeManager.cpp` 全局模板入口）；`WorkbenchShell` 设置 `setButtonMaximumAspectRatio(2.2)` 消除英文 Ribbon 按钮截断，重构 `ScanRecipePanel` / `FileExplorerPanel` / `TaskQueuePanel` 紧凑留白与 `&` 助记符文本（避免 `_` 下划线）。
- [x] **Step 5.5 · Stage 5（PR #3 联合交付）视觉与双语终极验收**
  - Release 7/7 CTest 全部通过（`234.22 s`，`CT_HAVE_ITK=0`）；`zh_CN` / `en_US` / `150% DPI` `--ui-snapshot`（各 20 张）、独立 `examples/plugins` 编译及 `WorkbenchNotes.exe --smoke` 退出码 `0`；只读视觉审校子代理对 4 主题×8 态控件画廊、双语全页/弹窗与 150% DPI 截图二次复核全部 **PASS**。

---

## 四、总纲进度与审核追踪看板

| 阶段 | 归属 PR | 核心范围 | 状态 | 分支 / 提交 | 自动化测试 | 视觉审阅 | 审核签字 |
| :--- | :---: | :--- | :---: | :---: | :---: | :---: | :---: |
| **Stage 0** | **PR #2** | `vcpkg.json` + CI + 本地 `D:\vcpkg-work` 就绪 + 基线 6/6 CTest | `[x] 已合并` | `main@ff47976e` | Release 6/6 + `check-repository.py` 0错 | — | 已通过（`liaoagent123` 批准合并） |
| **Stage 1 (P0)** | **PR #2** | `WorkbenchShell::setTopBannerWidget` + `SafetyStatusBanner` | `[x] 已合并` | `main@ff47976e` | Release CTest 6/6 (199.57s, `CT_HAVE_ITK=0`) + `--ui-snapshot` 0错 + `WorkbenchNotes --smoke` 0错 + CI 3/3 绿 | `out/acceptance/stage1-safety-banner` | 已验证（`liaoagent123` 批准合并） |
| **Stage 2 (P1)** | **PR #3 (合并)** | `.rcc` 精简图标 + 三角色 RBAC + 大类拆解 + `Logging` + Crash/诊断包 | `[x] 已完成` | `feat/stage2-5-full-upgrade` | Release CTest 6/6 (193.37s, `CT_HAVE_ITK=0`) + `--ui-snapshot` 0错 + `WorkbenchNotes --smoke` 0错 + `check-repository.py` 0错 | `out/acceptance/stage2-rbac-icons` | 本地检查点已验收（随 Stage 3–5 合并入 PR #3） |
| **Stage 3 (P2-A)** | **PR #3 (合并)** | `QOpenGLWidget` (R8/R16/R32F + 双PBO + GLSL) + 缓存RGBA叠加 + CPU回退 | `[x] 已完成` | `feat/stage2-5-full-upgrade` | Release CTest 6/6 (`220.91s`, `CT_HAVE_ITK=0`) + GPU/CPU双`--ui-snapshot` 0错 + `WorkbenchNotes --smoke` 0错 + `3072×3072` W/L `4.79ms` (`~208.6 FPS`) | `out/acceptance/stage3-gpu-viewport` | 本地检查点已验收（随 Stage 4–5 合并入 PR #3） |
| **Stage 4 (P2-B)** | **PR #3 (合并)** | CTStudio 专属纯 C 稳定 ABI + SDK + 示例插件 + `PluginManager` | `[x] 已完成` | `feat/stage2-5-full-upgrade` | Release CTest 7/7 (`205.57s`, `CT_HAVE_ITK=0`) + 独立 SDK 构建 + `--ui-snapshot` 0错 + `WorkbenchNotes --smoke` 0错 | `out/acceptance/stage4-plugins` | 本地检查点已验收（随 Stage 5 合并入 PR #3） |
| **Stage 5 (P2-C/D)** | **PR #3 (合并)** | 稳定页 ID + `tr()` + Linguist + 8 态 Token + 动作微规范 + 内联 QSS 清零 | `[x] 已完成` | `feat/stage2-5-full-upgrade` | Release CTest 7/7 (`234.22s`, `CT_HAVE_ITK=0`) + `lrelease` 540/540 + `zh_CN`/`en_US`/`150% DPI` `--ui-snapshot` 0错 + `WorkbenchNotes --smoke` 0错 | 4 主题 8 态画廊 + 双语 + 150% DPI 二轮审校 **PASS** | 本地检查点已验收（随 Stage 2–4 压平合并入 PR #3） |
