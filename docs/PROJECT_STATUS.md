# CTStudio 项目现状与源码地图

2026-12-17：TR 软件上限独立配置为 25 °/s，线速度 25 mm/s，手动最小速度 0.01；原生连续点动跟随按下前速度，相对输入无人工距离上限。运动 Dock 改为表格选轴和单一模式区，掉线时释放本地按钮，自动重连只恢复读取。修复约 450 秒安全通道续期时旧 300 ms 超时引发的断开。PLC 未修改，本轮无实际运动；当前规则与验证见 [运动说明](OPCUA_MOTION.md) 及 [本轮记录](OPCUA_MOTION_REWORK_2026-12-17.md)。下列 12-16 记录为历史。

2026-12-16 后续调整：按用户要求，本机直线轴软件速度上限改为 25 mm/s，TR/TG 仍不超过 0.5 °/s。用户确认 TR 可全圈旋转后，开启本机 `trFullRotationEnabled`；TR 主显示和手动目标为 0…360°，按最短角差定位，PLC 累计坐标保留。新速度及 TR 全圈未做实机运动，原 TX 低速测试结果不作高速验收结论。当前参数以 [接入说明](OPCUA_MOTION.md) 为准。

2026-12-16 运动接入更新：新增独立 OPC UA 加密后端、十轴手动控制及逐轴就绪／运动／故障／限位质量状态，并统一读取防护门、急停与联锁。PLC 工程保持不变。Debug、Release 专项各 22/22；TX 已以 0.5 mm/s 完成 +1 mm 后返回起点，误差约 0.0011 mm。SZ/DZ 同步因 V1/V2 隔离反馈未满足而保持阻止；其他轴实际运动及安全输入切换尚未验收。节点与运行边界见 [运动接入说明](OPCUA_MOTION.md)，本轮证据见 [验收记录](OPCUA_MOTION_ACCEPTANCE_2026-12-16.md)。

2026-12-08 AEOS 集成更新：基于已合并 Stage 2–5 的 `da371a8b` 整理自动/半自动曝光寻优，入口迁入 `DeviceModule`，支持未锁屏 Engineer/Admin 的准备/搜索/复核/应用并保留无权限停止。最新 Release 根 CTest 为 8/8（184.66 秒），AEOS 专项 22/22；主程序快照 20/20。交付范围、真实截图、历史记录及实机边界见 [AEOS 实现](AEOS_IMPLEMENTATION.md#2026-12-08-主线集成交付)，下文早期验收数量不替代本轮结果。

整理日期：2026-12-03；已提交检查点基线为 `fb9eff25`，全项目审查修复施工方案与进展见 [PROJECT_REMEDIATION_PLAN_2026-12-02.md](PROJECT_REMEDIATION_PLAN_2026-12-02.md) 与 [代码审查问题汇总](CODE_REVIEW_CONSOLIDATED_2026-12-02.md)。面向Windows x64的工业DR/CT采集、图像处理与计量软件。这里描述实现与边界，不把模拟结果等同真机能力。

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
- AEOS 交付后根 CTest 增为 7 组；最新 [AEOS 复审](AEOS_REVIEW_2026-12-03.md) 修正质量、搜索、证据与取消/应用收束缺陷，Release 7/7，专项 21/21。当前结果、截图和中间失败以复审记录为准，不覆盖下文历史验收记录。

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

当前图像、任务、设置与快捷键及全项目审查修复方案见[代码审查问题汇总](CODE_REVIEW_CONSOLIDATED_2026-12-02.md)与[全项目整改施工方案](PROJECT_REMEDIATION_PLAN_2026-12-02.md)。2026-12-03 已完成该方案的 Phase A–D 全部修复与全量离线验收（含安全互锁/编解码防护/采集落盘/成像并发与算法/WorkbenchKit 退出与并发/UI 布局持久化与离主线程对话框/CMake `/W4` 与第三方许可打包，以及 150% 字号和 960×600 窄窗两轮视觉复检闭环），详细测试与视觉结论见[UI验收记录](UI_DESIGN_ACCEPTANCE.md)。

当前根 `CMakePresets.json` 已移除个人绝对路径，保持跨机器可移植；本机依赖路径写入 gitignored `CMakeUserPresets.json` 或由 `CMAKE_PREFIX_PATH` 环境变量提供。根工程与测试目标开启 `/W4 /permissive-`，构建与安装按配置匹配部署 Qt、OpenCV、ITK、ZLIB 与 `Qt6::Test` DLL 并完整打包第三方许可。根应用目前需要两类设备 Core 目标，独立设备库可不提供 SDK 构建模拟后端。

最新离线全量回归（2026-12-03，MSVC 14.44 + Qt 6.11.0 + OpenCV 4.12.0 + ITK 5.4.4，`/W4 /permissive-` 零告警，串行 `-j 1`）：Release CTest 6/6 全部通过（含 `CtVisual` 8/8）；Debug 核心 5/5（`WorkbenchKit`/`CtMigration`/`CtAcquisition`/`CtImageProcessing`/`CtImagePipeline`）全部通过；独立设备库 `devices/xrayworx`（3/3）与 `devices/varex4343he`（3/3）在对应厂商 SDK 头文件/TLB 契约下通过；`WorkbenchKit` 安装与独立模板 `templates/workbench-app`（`WorkbenchNotes.exe --smoke`）通过；`CTStudio.exe --ui-snapshot`（20/20）与 `CtVisualTest.exe`（109 张多主题/对话框/150%/960×600 截图）经两轮视觉审阅通过（0 P0 / 0 P1）；`python tools/check-repository.py` 0 报错。UI 跨显示器混合 DPI、屏幕阅读器、Debug `CtVisual` 和真实硬件（含 4343HE/S300/S600/DLine 实机标定、拼接、多 kV 采样与真实出束安全回路）仍待专项实机验收。

## 历史验证与文档精简

2026-12-03 后续独立复审在 `46fa92cc` 中发现并追加修复四项问题（联锁回调析构竞态、异步暗/平场互相覆盖、MetaImage 相对路径误拒绝、Windows 中文日志路径），随后在二次复审中补强退休回调跨线程二次解除排空（含 `Logging::removeSink` 同类排空）、坏点图（BPM 导入/自动检测）独立分量合并及后台导入/多任务胶囊跟踪。全部新增与补强回归通过；最终复验 Release CTest 6/6（99.81 秒，含 CtVisual 8/8）、Debug 核心 5/5（`-E CtVisual`）及 `WorkbenchKit` 安装 + `WorkbenchNotes.exe --smoke` 通过。具体修复、证据与本轮未覆盖边界见[提交复审与四项修复](CODE_REVIEW_46FA92CC_2026-12-03.md)。上文独立 SDK 及首轮视觉“0 P0 / 0 P1”等记录属于首轮整改验证，不替代本轮追加修改的验收。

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
