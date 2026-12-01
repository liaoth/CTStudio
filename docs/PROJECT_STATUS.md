# CTStudio 项目现状与源码地图

整理日期：2026-12-01。面向Windows x64的工业DR/CT采集、图像处理与计量软件。这里描述当前源码，不把模拟结果等同真机能力。

## 交付组成

| 目录 | 职责与边界 |
| --- | --- |
| `src/main.cpp`、`src/CtModules.*` | 应用启动、非阻塞退出收束（采集确认 → 未保存批量预审 → 硬件与管线并行异步关闭）、图像/设备/日志/设置模块组装；八页Ribbon |
| `workbench/core`、`include/workbench` | 通用应用身份、设置、日志、命令/模块/文档及异步关闭预审（`DocumentCloseGuard`）公开契约 |
| `workbench/widgets` | Shell、命令搜索、双层ADS、分屏、固定、专注、焦点轮廓、异步批量关闭/布局替换预审及布局；禁止CT业务类型 |
| `src/ui/theme`、`design`、`resources/themes` | 主题与图标管理、唯一设计令牌、QSS模板 |
| `src/ui/components`、`dialogs`、`layouts`、`windows` | 可复用控件、绑定 `ImageDocument` 的无冗余画布、文件浏览、设备表单、设置、`UnsavedDocumentsDialog` 批量保存确认框、6个非模态图像处理/校准/分析浮窗、主窗口适配、图像窗及启动页 |
| `src/acquisition` | 设备身份/组合、租约、预检、采集执行、安全看门狗、校准目录、告警审计、项目及数据存储 |
| `src/imaging` | 无Widget的CPU图像处理管线静态库（`ct_image_pipeline`）：`ImageBuffer`/`ScratchBufferPool`、`ImageDocument`、`ImageProcessingRuntime` 多车道调度与异常/取消隔离、`LivePreviewPipeline` 有界单流实时处理、`DisplayPreparationService` 异步显示映射与交互分析合并 |
| `src/io`、`src/processing` | 无Widget的图像格式编解码（`ct_image_io`）、OpenCV 4.12 + ITK 5.4.4 16位校准（不可变快照+并行融合暗平场）/增强/降噪（受控并行大核中值）/频域/散射/复原/配准/拼接/HDR、版本化预设配方、亚像素测量/剖面/CNR及撤销状态 |
| `devices/varex4343he` | Varex独立C++20 Core/Qt库、动态SDK适配、模拟后端、示例和测试 |
| `devices/xrayworx` | X-COM独立Core/Qt库、STA COM适配、模拟后端、示例和测试 |
| `devices/s300_xcom`等其余设备目录 | 将厂商库或占位能力接入采集公共契约，尚待实机参数/协议确认 |
| `templates`、`cmake` | 可安装WorkbenchKit的find_package配置与独立应用模板 |
| `tests`、`tests/visual` | 框架、迁移、采集、处理、视觉/交互回归 |
| `third_party/edges_subpix` | 保留许可的第三方源码，禁止与本项目代码混淆归属 |
| `resources/icons/fluent` | 固定版本1.1.347完整SVG及许可；不得作为清理对象 |
| `out` | 被Git忽略的构建、测试和本机验收产物；不是源码输入 |

## 当前能力与边界

- 主程序已使用WorkbenchShell；旧MainWindow、ImageWorkspaceManager与src/Theme实现已退役。公开框架不读取CT图像或设备协议。
- 八页为文件、图像、图像增强与校准、高级复原与融合、测量工具、工作区、设备、设置。已支持独立图像视图、固定顺序、初始均分、浮动/停靠、专注、布局保存恢复、搜索、通知与设置，以及 6 个与活动图像同步的非模态处理/校准/分析浮窗。
- 四主题、正文11pt/辅助10pt/标题12pt、三档密度、字号预览及取消回滚；UI规则统一维护于设计规范。连体焦点框只沿当前标签和内容外围绘制，连接处不画紫线。
- 图像读写、16位工业 DR/CT 校准（暗场/平场/坏点图/多帧平均/实时预览软校准/散射校正）、对比与增强（窗宽窗位/百分位与ROI自动窗/Gamma/显示与像素反相/直方图均衡/CLAHE/USM/多频带/背景减除/同态/形态学）、降噪（均值/高斯/中值/双边/导向/各向异性/NLM/维纳/小波/BM3D/TV/实时递归）、频域 FFT 交互陷波、ITK 5.4.4 反卷积复原与 2D 多尺度配准、16位拼接与 OpenCV Stitcher、HDR 多曝光融合、双层版本化 JSON 预设配方，以及亚像素测量/1D 灰度剖面/ROI 统计与 CNR 均已实现并有离线测试；支持格式的具体限制以CtImageCodec及API实际返回为准，不承诺任意厂商DICOM/NIfTI变体均可读。
- CPU 图像处理管线重构（`ct_image_pipeline`）已完成五阶段落地：应用级 `ImageProcessingRuntime` 统一托管重型离线（并发1）、交互分析/后台批处理（并发1，交互优先并按目标合并）、串行无损文件 I/O（并发1）及按流独立线程的 `LivePreviewPipeline`（1在途+1最新待处理，不取消在途帧），启动时一次性设定 OpenCV/ITK 算子线程上限 `max(1, floor((H-2)/3))`；`ImageDocument` 独立持有原图/工作缓冲、25步去重计费历史与脏状态；实时流执行离线操作自动克隆冻结快照文档继续预览；关闭标签/浮动窗/批量关闭/布局替换/退出统一经 `WorkbenchShell` 异步 `DocumentCloseGuard` 预审，支持无损原子写盘+回读校验且永不覆盖原始源文件，非法示例索引恢复显示显式错误占位。
- 四种源探组合、单活动源/探测器仲裁、面阵/线阵DR与CT流程、运动与安全接口、数据完整性与模拟系统已存在。具体真机接入和系统级放行仍受硬件确认表及部署配置约束。
- S300适配已转接XRayWorX::Core；4343HE已有独立库并由采集适配层使用。厂商头文件/TLB存在只证明可编译，Fake SDK/COM测试只证明调用契约；真实出束、帧率、图像质量、轨迹和安全回路未在本次整理中验收。
- S600、异厂商线阵、运动控制器/辅助机构/安全IO的真实协议、点位和验收仍需现场资料。模拟成功不能打开真实能力；真实错误不得静默回落模拟。

## 持久化与输入边界

应用设置和layout.json位于按应用身份隔离的用户配置目录，见SettingsStore；历史workspace.json保留，不强制转换。hardware.json是部署输入，不能提交实际机器身份、网络地址或校准模板。扫描项目/原始帧/线块/任务清单与UI布局分离；改变当前源探组合必须收束旧任务，旧帧不得进入新任务。

## 已知环境限制

本轮源码整理与管线问题闭环见 [推送准备记录](SOURCE_READINESS_2026-12-01.md)。图像管线 R1–R6 与 F1/F2 的验证不代表全项目历史缺陷全部关闭；采集授权、故障锁存、停机及原始数据完整性等问题仍需按 [全项目审查](PROJECT_CODE_REVIEW_2026-11-30.md)逐项完成修复验收。

当前根CMakePresets是本机便利预设，包含本机Qt与依赖路径；新机器使用构建指南中的显式配置。根应用目前需要两类设备Core目标，关闭相应根开关不是已验证产品配置。独立库可以不提供SDK构建模拟后端。

最近完整根回归（2026-12-01 二次复核 F1/F2 修复后）：6个CTest程序、111个GoogleTest用例（11/17/26/17/33/7），启用 OpenCV 4.12 与 ITK 5.4.4，Release（61.63s）/Debug（242.76s）串行通过；`WorkbenchKit` 安装包与独立模板 `templates/workbench-app`（`WorkbenchNotes.exe`）Release 消费方构建通过；最新UI与Release性能验收见[UI验收记录](UI_DESIGN_ACCEPTANCE.md)，不沿用历史数量作为永恒门槛。UI跨显示器DPI、屏幕阅读器和真实硬件（含4343HE/S300/S600/DLine实机标定、拼接、多kV采样与真实帧率）仍待专项验收。
