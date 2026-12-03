# 测试登记

| 入口 | 位置 | 范围 |
| --- | --- | --- |
| WorkbenchKit | tests/WorkbenchKitTest.cpp | 通用注册、设置并发与隔离、文档/布局、异步关闭与布局替换预审（含守卫自毁/丢弃回调不死锁、空默认布局保护与真实浮动窗关闭预审）、同步 `Logging::removeSink` 并发压力、命令注册表保留键锁定/冲突/前缀检测及跨页与浮窗快捷键作用域、安装契约相关行为 |
| CtMigration | tests/CtMigrationTest.cpp | 应用组装、图像状态、导出、主题、设置取消及缓存、`.raw` 参数布局恢复与 `Ctrl+S` 跳过未保存瞬态窗及打开失败保留原图（P1-23）、跨 8 页 Ribbon 与 ADS 浮动工具/浮动图像窗口的真实 Qt 快捷键触发矩阵（含禁用态/模态框/`QLineEdit` 保护）与 `SettingsDialog` 冲突阻断/保留 `Ctrl+S` 契约/配置加载清洗 |
| CtAcquisition | tests/CtAcquisitionTest.cpp | 模拟采集/安全/组合/写盘/部署配置，及全项目审查修复回归 `T27`（R01/R02/R03/R04/R05/R09/R11/R12 与 P1-04/05/08/09/13），T编号以源码为准 |
| CtImageProcessing | tests/CtImageProcessingTest.cpp | 16位校准/坏点/多帧平均、增强/形态学/散射/FFT陷波（含奇数及奇偶混合尺寸完整循环移位）、窗宽直方图/剖面/CNR、双层预设配方（含 R10 写盘失败内存保持）、HDR/拼接、ITK反卷积与2D配准（含 P1-18 取消令牌）、`Float32` + `NaN`/`±Inf` 安全（P1-19）、9个可停靠工作台工具面板、无损 Baseline TIFF 编解码与自定义 RAW 文件头智能尺寸猜测、统一进度取消/十字焦点/自定义快捷键回归、亚像素测量（含未标定禁止虚构 µm 回归）、5 项图像处理设置消费路径与取消回滚验证 |
| CtImagePipeline | tests/CtImagePipelineTest.cpp | 任务取消/换图/撤销/关闭/ID重用/多文档每文档唯一pending/异常隔离/异步退出、`ImageBuffer` 外部owner零拷贝与Scratch池生产复用、`ImageDocument` 脏状态与去重历史、实时流冻结快照（含取消指向快照实际 JobHandle 及不可中断算子拒绝提交）、无损 `.tif` 保存+原图对比防覆盖与换图来源代次校验（I01）、损坏 TIFF 32位偏移回绕/截断/边界及隔离子进程无崩溃回归（I02）、TIFF 灰度极性（WhiteIsZero/BlackIsZero）与方向 1–8 大小端对齐 Qt 回归（I05）、显示图导出缓存显示映射版本校验含反相/Gamma（I03）、文档关闭中途滤波/排队任务全局进度即时清零（I07）、关闭预审并发修改/批量重验/提示框嵌套循环竞态与干净实时流持续刷新放行（F1）、延迟实时回调防覆盖、有界输入与1槽输出邮箱背压及接收端重绑定跨epoch隔离（F2）、独立显示映射与自动窗版本防回写、4K×8ROI非阻塞提交/撤销/边缘参数与迟到分析拒绝、线程上限与并行参考误差、以及 `P0_P1_CodecSecurityLivePipelineAndRuntimeConcurrencyRegressions`（NIfTI/RAW 溢出、`.mhd` 路径穿越/UNC、TIFF 预分配炸弹、`LivePreviewPipeline` 析构安全与 8-bit 过滤、多线程 `reportProgress` 与注销竞态）及修复后的交互抢占顺序断言 |
| CtVisual | tests/visual/VisualRegressionTest.cpp | 实际Qt渲染、八页Ribbon、主题与令牌、浅色停靠箭头与高对比度深色勾选图标/Shell 同步（P1-25）、尺寸、6个处理/分析浮窗（明/暗主题）、`UnsavedDocumentsDialog` 与脏状态 `*`/冻结快照标签页（100%/150% DPI）、键盘/菜单/自动隐藏、统一外围焦点 |
| varex.* | devices/varex4343he/tests | 独立 `varex.core`、`varex.qt` 及有 SDK 时 `varex.sdk_contract` FakeVcp 调用契约 |
| xrayworx.* | devices/xrayworx/tests | 独立 `xrayworx.core`、`xrayworx.qt` 及有 TLB 时 `xrayworx.com_contract` FakeComServer 契约（含 P1-06 紧急关束抢占与 P1-07 维护态回归） |

根CTest不自动运行被根工程禁用的设备库测试。设备库必须另行configure/build/ctest；SDK缺失导致未生成契约测试要记为未覆盖，不能称SDK测试全通过。Qt桌面测试串行；隔离QStandardPaths和项目目录，预览可降帧，正式数据错误必须可见。

CtVisual 完整主题/窗口矩阵超时预算为 300 秒：2026-12-01 Debug 实测在完成六项后触及原 180 秒总时限，故保留原断言、用例与截图检查，仅调整整组执行预算；原始超时和复验结果见[项目现状中的历史验证](../PROJECT_STATUS.md#历史验证与文档精简)，不把超时改写成首次通过。

最新数量和时长看实际CTest/GoogleTest输出；不得把69等历史数量写成固定验收门槛。UI专项证据见UI_DESIGN_ACCEPTANCE与本机out/acceptance；主程序验收不等于硬件验收。

2026-12-02 补充 `CtImagePipeline.FilterPreviewPreservesDocumentAndApplyCommitsExactlyOnce`、`FilterPreviewDebounceIsInvalidatedByTargetHideCloseAndReplacement`、`FilterPreviewRejectsLateUninterruptibleResultsAndRestoresDisplay`：验证预览像素/历史/脏状态/来源隔离、固定输入、多次调参和正式执行一次、撤销/重做、未超时即执行、防抖期间切换目标/隐藏/关闭/换图/禁用，以及忽略取消的迟到结果和原显示恢复。`CTSTUDIO_PREVIEW_CAPTURE_DIR` 可指定该用例的真实 Qt 运行截图输出目录（不提交生成物）。
