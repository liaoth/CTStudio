# 项目文档入口

> **新上手开发者与 AI Agent 必读顺序**：先读根目录 [AGENTS.md](../AGENTS.md) 与 [架构护栏与演进契约](ARCHITECTURE_GUARDRAILS.md)，再按改动类型查阅下方 **永久工程契约分册**（其中可机械化规则由 `tools/check-repository.py` 在 CI 强制阻断）。

## 永久工程契约（强制遵守）

- **[架构护栏与演进契约](ARCHITECTURE_GUARDRAILS.md)**：产品定位与非目标（不做 3D 重建）、CT 采集配方与 SQLite 演进方向、分层铁律、标准扩展落点与防膨胀红线。
- **[UI、窗口与交互开发契约](contracts/ui_window_contract.md)**：样式/令牌单轨（零内联 `setStyleSheet`）、标准 UI 原语与弹窗复用、`ct::i18n` 双语与零单 `&` 助记符、焦点/关闭守卫与实机截图验收。
- **[全链路日志与离线诊断包契约](contracts/logging_diagnostics_contract.md)**：标准 `category` 命名空间与级别语义、强制运行期埋点事件、敏感信息脱敏红线、可插拔 `DiagnosticRegistry` 与标准诊断 ZIP 结构。
- **[设置与配置零膨胀扩展契约](contracts/settings_extension_contract.md)**：全局领域 struct / 模块 `SettingsStore` / SQLite / `hardware.json` 分流、独立 `*SettingsPage` 接入模式、路径分级非阻断校验与诊断/测试要求。
- **[软件使用说明书同步契约](contracts/user_manual_contract.md)**：同 PR 强制同步 `resources/manual/ctstudio_user_manual_zh_CN.html`、逐控件/逐参数编写模板、`@TOKEN@` 主题令牌兼容与未来英文版扩展路径。
- **[可靠性、安全、持久化与并发契约](contracts/reliability_concurrency_contract.md)**：Fail-Closed 与硬件安全铁律、Schema 版本化与原子写入、UI ≤100ms 并发取消与 GPU 精度优先、领域/插件 ABI 扩展与 PR 交付准入清单（DoD）。
- **[执行契约](contracts/execution_contract.md)**、[接口登记](contracts/interface_registry.md)、[依赖登记](contracts/dependency_registry.md)、[测试登记](contracts/test_registry.md)。

## 工程与设计入口

- [OPC UA 运动控制与 PLC 状态](OPCUA_MOTION.md)：十轴映射、门／急停／联锁、加密身份、手动运动与现场边界。

- [AEOS 曝光寻优实现](AEOS_IMPLEMENTATION.md)：自动/半自动流程、档案工具、证据与实机边界。

- [项目现状与目录职责](PROJECT_STATUS.md)：当前实现、硬件边界、源码地图。
- [CT 工作站分阶段验收](CT_STATION_ACCEPTANCE.md) 区分模拟回归、现场验证和交付状态。可用[模拟复测工具](../tools/verify-ct-station.py)重复检查六种扫描组合与分块恢复。
- [面阵步进 CT 双机接收](CT_STATION_RECEIVER.md) 提供缓存、接收、自动重建、验片和故障恢复的联调说明。
- [采集与重建文件](CAPTURE_OUTPUT.md)：DR / CT 输出、异步保存队列、格式、几何与 VG 配置导出。
- [构建、测试、安装与发布](BUILD_AND_RELEASE.md)：主程序、两类设备库、模板、离线验证。
- [维护与清理规则](MAINTENANCE.md)：源码/生成物/SDK/运行数据的归属与清理方法。
- [工业DR/CT开发规范](INDUSTRIAL_CT_DEVELOPMENT_SPEC.md)：产品和采集业务的长期需求；状态以当前源码及PROJECT_STATUS为准。
- [UI组件规范](UI_DESIGN_SPEC.md)、[令牌](../design/design-tokens.json)、[简要用法](UI_STYLE_GUIDE.md)。
- [WorkbenchKit](WORKBENCHKIT.md)、[模块开发](MODULE_GUIDE.md)、[独立模板](../templates/workbench-app/README.md)。
- [4343HE库](../devices/varex4343he/README.md)、[X-RAY WorX库](../devices/xrayworx/README.md)：各库自己的API、部署、SDK审阅及真机验收文档。

## 审查与验收

- [代码审核与未闭环台账（2026-12-20）](CODE_AUDIT_2026-12-20.md)：当前唯一活跃审核台账，汇总经源码逐行核对的 P0/P1/P2 未闭环项及已清理历史审核文档索引。
- [使用说明书实现与验证（2026-12-17）](USER_MANUAL_2026-12-17.md)：设置页入口、应用内查看器、内容范围与验证限制。
- [运动速度、点动、重连与 Dock 验收（2026-12-17）](OPCUA_MOTION_REWORK_2026-12-17.md)：本轮当前规则、续期故障复现及验证证据。
- [OPC UA 运动接入验收（2026-12-16）](OPCUA_MOTION_ACCEPTANCE_2026-12-16.md)：构建、专项与相关回归、真实状态读取、TX 往返及同步阻塞边界。
- [UI验收记录](UI_DESIGN_ACCEPTANCE.md)：主题、布局、工作台交互、图像管线及性能专项；每项结果仅对记录中的版本和环境有效。
- [历史验证摘要](PROJECT_STATUS.md#历史验证与文档精简)：已被现行资料覆盖的框架迁移、设备库安装、图像管线修复、历史已闭环审查与超时复验记录。

## 旧文档查阅

- 2026-12-20 按用户要求清理 8 份已全部闭环或被替代的审查与计划文档（`PROJECT_CODE_REVIEW_2026-11-30.md`、`CODE_REVIEW_CONSOLIDATED_2026-12-02.md`、`PROJECT_CODE_REVIEW_2026-12-02.md`、`PROJECT_REMEDIATION_PLAN_2026-12-02.md`、`CODE_REVIEW_46FA92CC_2026-12-03.md`、`AEOS_REVIEW_2026-12-03.md`、`UPGRADE_MASTER_PLAN_2026-12-03.md`、`CODE_AUDIT_2026-12-17.md`）；原文可在 Git 历史（`git show 9866c1fb:docs/<原文件名>`）或本机备份 `out/acceptance/docs-cleanup-20261220/` 查阅。
- 2026-12-02 清理的 8 份早期验收、架构复审与推送记录原文仍在 Git 历史中，可用 `git show 2a1d259e:docs/<原文件名>` 查阅；备份位于 `out/acceptance/docs-cleanup-20261202/docs-before.zip`。旧路径、测试数量和历史推送状态不作为当前入口，既有失败不改写为通过。
