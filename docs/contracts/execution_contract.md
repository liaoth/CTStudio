# 开发执行契约

1. 先读根 [AGENTS.md](../../AGENTS.md)、[架构护栏与演进契约](../ARCHITECTURE_GUARDRAILS.md)、[UI/窗口契约](ui_window_contract.md)、[日志与诊断包契约](logging_diagnostics_contract.md)、[设置扩展契约](settings_extension_contract.md)、[使用说明书契约](user_manual_contract.md)、[可靠性与并发契约](reliability_concurrency_contract.md)及所属目录 AGENTS，再读当前接口/测试登记；以源码和有效规范为依据，历史记录不是当前设计输入。
2. 开工记录Git分支、基线和未提交范围；共享工作区不得覆盖他人修改。只有明确授权范围才提交；跨模块变更在登记表记录影响。
3. 工作层次：WorkbenchKit通用框架保持编译时模块/命令注册（不引入运行时动态插件加载与 CT 业务耦合）；CT模块承载应用；采集/设备/IO/处理/插件宿主层不得依赖QWidget。运行时纯 C ABI 算法与模拟/扩展设备插件能力仅隶属 CTStudio 业务层（`src/plugins/` + `include/ctstudio_plugin_abi/`）。
4. 硬件操作必须走业务服务与设备管理；禁止UI直接绕过组合授权、联锁、就绪与数据收束。自动化测试默认模拟/自制SDK，不连接真实设备、不注册COM、不出束。
5. 改动公共接口、持久化格式、依赖、测试入口或用户可见功能/参数/控件时，必须同 PR 同步对应登记表与 `resources/manual/ctstudio_user_manual_zh_CN.html`。格式须版本化，损坏输入明确失败，不能先销毁用户工作状态再验证恢复。
6. UI改动遵循 [ui_window_contract.md](ui_window_contract.md)（令牌→组件→代表工作区→推广→主题/DPI/双语交互验证），零内联 `setStyleSheet`、零裸中文、零按钮/页签单 `&`；必须真实运行与截图，不能以编译或更新基线代替验收。
7. 新增关键流程与子系统须遵循 [logging_diagnostics_contract.md](logging_diagnostics_contract.md) 按规范 `category` 埋点并注册脱敏 `DiagnosticProvider`；新增设置遵循 [settings_extension_contract.md](settings_extension_contract.md) 独立页注册与分级非阻断校验。
8. 完成前运行 `python tools/check-repository.py`、`git diff --check` 与适用构建/测试，记录命令、实际通过/失败/跳过及环境限制。Qt桌面UI测试按配置串行运行，避免窗口焦点、剪贴板和设置目录互相干扰。
9. 清理遵循MAINTENANCE，先预览和校验绝对路径；不得运行git clean -xfd、清空用户配置/扫描项目或删除厂商原件。上传前检查秘密、许可、大文件和暂存差异。
10. Git提交/推送使用普通前进方式，不强推、不重写既有历史；首次发布默认私有，除非用户明确要求公开。通知凭据只从环境读取，通知失败不能伪装成功。
