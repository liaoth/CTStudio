# 测试登记

| 入口 | 位置 | 范围 |
| --- | --- | --- |
| WorkbenchKit | tests/WorkbenchKitTest.cpp | 通用注册、设置隔离、文档/布局、安装契约相关行为 |
| CtMigration | tests/CtMigrationTest.cpp | 应用组装、图像状态、导出、主题、设置取消及缓存 |
| CtAcquisition | tests/CtAcquisitionTest.cpp | 模拟采集/安全/组合/写盘/部署配置，T编号以源码为准 |
| CtImageProcessing | tests/CtImageProcessingTest.cpp | 处理、测量、编解码与像素尺寸 |
| CtVisual | tests/visual/VisualRegressionTest.cpp | 实际Qt渲染、主题与令牌、尺寸、键盘/菜单/自动隐藏、统一外围焦点 |
| varex4343he.* | devices/varex4343he/tests | 独立Core/Qt及有SDK时FakeVcp调用契约 |
| xrayworx.* | devices/xrayworx/tests | 独立Core/Qt及有TLB时FakeComServer契约 |

根CTest不自动运行被根工程禁用的设备库测试。设备库必须另行configure/build/ctest；SDK缺失导致未生成契约测试要记为未覆盖，不能称SDK测试全通过。Qt桌面测试串行；隔离QStandardPaths和项目目录，预览可降帧，正式数据错误必须可见。

最新数量和时长看实际CTest/GoogleTest输出；不得把69等历史数量写成固定验收门槛。UI专项证据见UI_DESIGN_ACCEPTANCE与本机out/acceptance；主程序验收不等于硬件验收。
