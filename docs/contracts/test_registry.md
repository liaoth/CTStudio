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

2026-12-03 / `46fa92cc` 后续四项修复新增六项回归：

- `CtAcquisition.SafetyCallbackTeardownWaitsForInflightAndAllowsSelfUnsubscribe`：受控在途联锁事件期间析构 DeviceManager，验证解除注册等待且 snapshot/自行解除注册可重入；不连接硬件。
- `CtAcquisition.SafetyCallbackDrainsRetiredSlotsAcrossRepeatedAndSelfUnsubscribe`：验证旧回调自解除注册或被前一次替换移出当前槽后，后续第二次解除注册/析构仍同步等待该在途回调退出而不提前返回。
- `CtAcquisition.SafetyCallbackCrossThreadSelfUnsubscribeDoesNotDeadlock`：验证旧回调安装新回调后两者在各自线程同时自解除注册绝不 AB-BA 死锁，且外部第三线程析构仍同步等待双回调退出。
- `CtImageProcessing.CalibrationReferencesMergeBothOrdersWithoutMutatingOldSnapshots`：暗/平场两种提交顺序、真实并发合并、增益数值和旧快照不变性。
- `CtImageProcessing.CalibrationReferenceRejectsSupersededCancelledClearAndImport`：同类请求被更新、取消、清空、导入以及旧版本坏点结果拒绝。
- `CtImageProcessing.CalibrationDialogQueuedReferencesPreserveEachOtherAndRespectReplacement`：真实面板按钮排队合成两类参考、清空/导入后不回写旧值；`CTSTUDIO_CALIB_CAPTURE_DIR` 可指定测试截图目录。
- `CtImageProcessing.CalibrationDefectUpdatesPreserveReferencesAndQueuedDarkSynthesis`：验证 BPM 导入与自动检测按坏点分量独立合并，不丢弃新暗/平场且不递增 epoch 取消较晚发起的暗场合成（覆盖工作区 API 与真实面板排队组合）。
- `CtImageProcessing.CalibrationCancelOldTaskHandlePreservesQueuedNewDarkTask`：验证 `ImageProcessingRuntime::cancelJob(JobHandle)` 与真实 `CalibrationDialog` 取消旧胶囊时仅取消对应句柄，不误伤同 `coalesceKey` 的较新排队暗场任务。
- `CtImageProcessing.CancelJobNeverDropsCompletionUnderDispatchRace`：验证 `cancelJob(JobHandle)` 在 80 轮调度临界竞态与直接 `handle.cancel()` 绕过路径下均严格投递 1 次 canceled 完成回调，绝不漏发或卡住进度胶囊。
- `CtImagePipeline.MetaImageRelativeAndAbsolutePathsMatchWithoutAllowingTraversal`：合法相对/绝对路径一致，继续拒绝 `..`、盘符、UNC 与 ADS 数据路径。
- `WorkbenchKitTest.UnicodeLogDirectoryWritesAndRotatesAtTheExpectedPath`：独立子进程在多级中文目录写入与轮转，避免日志 singleton 的初始化顺序影响结果（并在 `RemediationCloseGuardLoggingAndSettingsConcurrency` 中覆盖 `removeSink` 自移除后的二次解除等待）。

2026-12-03 / Stage 1 新增三项回归：

- `WorkbenchKitTest.TopBannerSlotMountsReplacesAndClearsWithoutBreakingLayout`：验证 `WorkbenchShell::setTopBannerWidget` 挂载、替换（旧部件清理）、清空、以及配合文档水平分屏与 `toggleDocumentFocus()` 时顶部横幅与多区域布局均保持完整。
- `CtAcquisitionTest.SafetyStatusBannerReflectsIdleXRayFaultAndAsyncRecovery`：验证 `SafetyStatusBanner` 在模拟采集下准确反映 `idle` / `xray` / `fault` 状态转换、高对比身份/联锁/千伏微安/操作员徽标、`故障复位` 按故障显隐以及异步 `软件关束 (F12)` 与异步故障复位恢复路径（不连真机、不出束）。
- `VisualRegressionTest.SafetyStatusBannerStatesAndThemes`（含 `bannerWarnBg` 令牌校验）：校验 `design/design-tokens.json` 四套主题均定义 `bannerWarnBg`，并渲染深色出束、浅色出束与深色故障锁定的独立像素截图以供人工与视觉审查。
