# 项目文档入口

## 工程与设计入口

- [OPC UA 运动控制与 PLC 状态](OPCUA_MOTION.md)：十轴映射、门／急停／联锁、加密身份、手动运动与现场边界。

- [AEOS 曝光寻优实现](AEOS_IMPLEMENTATION.md)：自动/半自动流程、档案工具、证据与实机边界。

- [项目现状与目录职责](PROJECT_STATUS.md)：当前实现、硬件边界、源码地图。
- [构建、测试、安装与发布](BUILD_AND_RELEASE.md)：主程序、两类设备库、模板、离线验证。
- [维护与清理规则](MAINTENANCE.md)：源码/生成物/SDK/运行数据的归属与清理方法。
- [执行契约](contracts/execution_contract.md)、[接口登记](contracts/interface_registry.md)、[依赖登记](contracts/dependency_registry.md)、[测试登记](contracts/test_registry.md)。
- [工业DR/CT开发规范](INDUSTRIAL_CT_DEVELOPMENT_SPEC.md)：产品和采集业务的长期需求；状态以当前源码及PROJECT_STATUS为准。
- [UI组件规范](UI_DESIGN_SPEC.md)、[令牌](../design/design-tokens.json)、[简要用法](UI_STYLE_GUIDE.md)。
- [WorkbenchKit](WORKBENCHKIT.md)、[模块开发](MODULE_GUIDE.md)、[独立模板](../templates/workbench-app/README.md)。
- [4343HE库](../devices/varex4343he/README.md)、[X-RAY WorX库](../devices/xrayworx/README.md)：各库自己的API、部署、SDK审阅及真机验收文档。

## 审查与验收

- [运动速度、点动、重连与 Dock 验收（2026-12-17）](OPCUA_MOTION_REWORK_2026-12-17.md)：本轮当前规则、续期故障复现及验证证据。

- [OPC UA 运动接入验收（2026-12-16）](OPCUA_MOTION_ACCEPTANCE_2026-12-16.md)：构建、专项与相关回归、真实状态读取、TX 往返及同步阻塞边界。

- [AEOS 实现复审与修复（2026-12-03）](AEOS_REVIEW_2026-12-03.md)：质量、最低功率、ROI 证据失效及安全收束的缺陷与回归。

- [最近提交四项问题及修复验收（2026-12-03）](CODE_REVIEW_46FA92CC_2026-12-03.md)：`46fa92cc` 复审发现的 2 项 P1、2 项 P2，含新增回归与本轮验证范围。
- [全项目代码审查报告（2026-12-02）](PROJECT_CODE_REVIEW_2026-12-02.md)：覆盖 5 大子系统的全仓库深度代码审查（4 项 P0、26 项 P1 及核心 P2/P3，含 2026-11-30 遗留项最新状态核对）。
- [全项目审查问题修复施工方案（2026-12-02）](PROJECT_REMEDIATION_PLAN_2026-12-02.md)：经确认的 Phase A–D 分阶段修复策略、关键工程决策与全量验收门禁。
- [代码审查问题汇总（2026-12-02）](CODE_REVIEW_CONSOLIDATED_2026-12-02.md)：本次对话各轮审查的 12 项去重问题、复现证据、修复状态及 39 个快捷键的完整触发范围。
- [设备与采集相关历史审查（2026-11-30）](PROJECT_CODE_REVIEW_2026-11-30.md)：仍需逐项验收的授权、故障锁存、停机反馈、原始数据与项目恢复问题。历史源码定位不代表当前实现。
- [UI验收记录](UI_DESIGN_ACCEPTANCE.md)：主题、布局、工作台交互、图像管线及性能专项；每项结果仅对记录中的版本和环境有效。
- [历史验证摘要](PROJECT_STATUS.md#历史验证与文档精简)：已被现行资料覆盖的框架迁移、设备库安装、图像管线修复和超时复验记录。

## 旧文档查阅

2026-12-02 按用户要求清理 8 份被替代的早期验收、架构复审与推送记录。原文仍在 Git 历史中，可用 `git show 2a1d259e:docs/<原文件名>` 查阅；清理前工作区完整备份位于 `out/acceptance/docs-cleanup-20261202/docs-before.zip`。旧路径、测试数量和历史推送状态不作为当前入口，既有失败不改写为通过。
