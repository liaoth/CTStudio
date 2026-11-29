# 项目文档入口

## 当前依据

- [项目现状与目录职责](PROJECT_STATUS.md)：当前实现、硬件边界、源码地图。
- [构建、测试、安装与发布](BUILD_AND_RELEASE.md)：主程序、两类设备库、模板、离线验证。
- [维护与清理规则](MAINTENANCE.md)：源码/生成物/SDK/运行数据的归属与清理方法。
- [本轮工程整理与交付验收](REPOSITORY_MAINTENANCE_ACCEPTANCE.md)：当前构建、安装consumer、清理及上传边界。
- [执行契约](contracts/execution_contract.md)、[接口登记](contracts/interface_registry.md)、[依赖登记](contracts/dependency_registry.md)、[测试登记](contracts/test_registry.md)。
- [工业DR/CT开发规范](INDUSTRIAL_CT_DEVELOPMENT_SPEC.md)：产品和采集业务的长期需求；状态以当前源码及PROJECT_STATUS为准。
- [UI组件规范](UI_DESIGN_SPEC.md)、[令牌](../design/design-tokens.json)、[简要用法](UI_STYLE_GUIDE.md)、[UI验收](UI_DESIGN_ACCEPTANCE.md)。
- [WorkbenchKit](WORKBENCHKIT.md)、[模块开发](MODULE_GUIDE.md)、[独立模板](../templates/workbench-app/README.md)。
- [4343HE库](../devices/varex4343he/README.md)、[X-RAY WorX库](../devices/xrayworx/README.md)：各库自己的API、部署、SDK审阅及真机验收文档。

## 历史记录

[ACCEPTANCE](ACCEPTANCE.md)、[CODE_REVIEW](CODE_REVIEW.md)、[WORKBENCHKIT_ACCEPTANCE](WORKBENCHKIT_ACCEPTANCE.md)记录历史里程碑，旧模块路径和当时测试数量不作为当前入口。不得通过改写旧结果掩盖失败；新增结果必须附日期、版本、环境、命令和未验证项。最近的UI专项位于UI_DESIGN_ACCEPTANCE末尾，综合现状见PROJECT_STATUS。
