# 测试登记

| 入口 | 位置 | 范围 |
| --- | --- | --- |
| WorkbenchKit | tests/WorkbenchKitTest.cpp | 通用注册、设置隔离、文档/布局、异步关闭与布局替换预审（单标签/批量/浮动容器/恢复/重置）、安装契约相关行为 |
| CtMigration | tests/CtMigrationTest.cpp | 应用组装、图像状态、导出、主题、设置取消及缓存 |
| CtAcquisition | tests/CtAcquisitionTest.cpp | 模拟采集/安全/组合/写盘/部署配置，T编号以源码为准 |
| CtImageProcessing | tests/CtImageProcessingTest.cpp | 16位校准/坏点/多帧平均、增强/形态学/散射/FFT陷波、窗宽直方图/剖面/CNR、双层预设配方、HDR/拼接、ITK反卷积与2D配准、9个可停靠工作台工具面板、无损 Baseline TIFF 编解码与自定义 RAW 文件头智能尺寸猜测、统一进度取消/十字焦点/自定义快捷键回归、亚像素测量 |
| CtImagePipeline | tests/CtImagePipelineTest.cpp | 任务取消/换图/撤销/关闭/ID重用/多文档每文档唯一pending/异常隔离/异步退出、`ImageBuffer` 外部owner零拷贝与Scratch池生产复用、`ImageDocument` 脏状态与去重历史、实时流冻结快照、无损 `.tif` 保存+原图对比防覆盖、关闭预审并发修改/批量重验/提示框嵌套循环竞态与干净实时流持续刷新放行（F1）、延迟实时回调防覆盖、有界输入与1槽输出邮箱背压及接收端重绑定跨epoch隔离（F2）、独立显示映射与自动窗版本防回写、4K×8ROI非阻塞提交/撤销/边缘参数与迟到分析拒绝、线程上限与并行参考误差 |
| CtVisual | tests/visual/VisualRegressionTest.cpp | 实际Qt渲染、八页Ribbon、主题与令牌、尺寸、6个处理/分析浮窗（明/暗主题）、`UnsavedDocumentsDialog` 与脏状态 `*`/冻结快照标签页（100%/150% DPI）、键盘/菜单/自动隐藏、统一外围焦点 |
| varex4343he.* | devices/varex4343he/tests | 独立Core/Qt及有SDK时FakeVcp调用契约 |
| xrayworx.* | devices/xrayworx/tests | 独立Core/Qt及有TLB时FakeComServer契约 |

根CTest不自动运行被根工程禁用的设备库测试。设备库必须另行configure/build/ctest；SDK缺失导致未生成契约测试要记为未覆盖，不能称SDK测试全通过。Qt桌面测试串行；隔离QStandardPaths和项目目录，预览可降帧，正式数据错误必须可见。

CtVisual 完整主题/窗口矩阵超时预算为 300 秒：2026-12-01 Debug 实测在完成六项后触及原 180 秒总时限，故保留原断言、用例与截图检查，仅调整整组执行预算；原始超时和复验结果见 SOURCE_READINESS_2026-12-01，不把超时改写成首次通过。

最新数量和时长看实际CTest/GoogleTest输出；不得把69等历史数量写成固定验收门槛。UI专项证据见UI_DESIGN_ACCEPTANCE与本机out/acceptance；主程序验收不等于硬件验收。
