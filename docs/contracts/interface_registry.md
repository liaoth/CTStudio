# 公共接口登记

| 契约 | 真源 | 约束 |
| --- | --- | --- |
| 模块注册/文档工厂/命令放置 | include/workbench/WorkbenchContext.h | 稳定命令ID绑定同一个QAction；文档回调保存/恢复业务状态 |
| 应用身份/设置 | ApplicationInfo.h、SettingsStore.h、src/AppSettings.h | 应用与模块命名空间隔离；默认值和旧键兼容须说明 |
| Shell/焦点/布局 | WorkbenchShell.h、DockFocusFrame.h | 双层ADS隔离；版本1 layout.json；恢复失败保留原状态；完整外框唯一绘制 |
| 设备与采集 | src/acquisition/DomainTypes.h、DeviceInterfaces.h及DeviceManager、AcquisitionService、AcquisitionRuntime | 厂商类型不泄漏业务；组合授权/任务身份/安全状态完整 |
| 4343HE公开库 | devices/varex4343he/include | Core与Qt适配分离，帧独立所有权、工作线程串行SDK |
| X-RAY WorX公开库 | devices/xrayworx/include | Core与Qt适配分离，COM工作线程与权限/维护/关束确认 |
| 图像与处理 | src/io、src/processing | 来源与显示像素区分，处理/测量不依赖Widget |
| UI呈现 | ThemeManager、IconManager、UiPrimitives | 数值来自design-tokens.json；组件规则见UI_DESIGN_SPEC |

具体签名以对应头文件为准。公共破坏性变更须同时更新模块指南、独立模板/consumer、持久化兼容说明与回归测试；不得只改主程序使安装包失效。
