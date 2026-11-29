# CTStudio 项目现状与源码地图

整理日期：2026-11-29。面向Windows x64的工业DR/CT采集、图像处理与计量软件。这里描述当前源码，不把模拟结果等同真机能力。

## 交付组成

| 目录 | 职责与边界 |
| --- | --- |
| `src/main.cpp`、`src/CtModules.*` | 应用启动、图像/设备/日志/设置模块组装；七页Ribbon |
| `workbench/core`、`include/workbench` | 通用应用身份、设置、日志、命令/模块/文档公开契约 |
| `workbench/widgets` | Shell、命令搜索、双层ADS、分屏、固定、专注、焦点轮廓及布局；禁止CT业务类型 |
| `src/ui/theme`、`design`、`resources/themes` | 主题与图标管理、唯一设计令牌、QSS模板 |
| `src/ui/components`、`dialogs`、`layouts`、`windows` | 可复用控件、画布、文件浏览、设备表单、设置及其他对话框、主窗口适配、图像窗及启动页 |
| `src/acquisition` | 设备身份/组合、租约、预检、采集执行、安全看门狗、校准目录、告警审计、项目及数据存储 |
| `src/io`、`src/processing` | 图像格式读取/导出、OpenCV处理、16位降噪、亚像素测量及撤销状态 |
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
- 七页为文件、图像、图像处理、测量工具、工作区、设备、设置。已支持独立图像视图、固定顺序、初始均分、浮动/停靠、专注、布局保存恢复、搜索、通知与设置。
- 四主题、正文11pt/辅助10pt/标题12pt、三档密度、字号预览及取消回滚；UI规则统一维护于设计规范。连体焦点框只沿当前标签和内容外围绘制，连接处不画紫线。
- 图像读写、16位处理与测量已实现并有离线测试；支持格式的具体限制以CtImageCodec及API实际返回为准，不承诺任意厂商DICOM/NIfTI变体均可读。
- 四种源探组合、单活动源/探测器仲裁、面阵/线阵DR与CT流程、运动与安全接口、数据完整性与模拟系统已存在。具体真机接入和系统级放行仍受硬件确认表及部署配置约束。
- S300适配已转接XRayWorX::Core；4343HE已有独立库并由采集适配层使用。厂商头文件/TLB存在只证明可编译，Fake SDK/COM测试只证明调用契约；真实出束、帧率、图像质量、轨迹和安全回路未在本次整理中验收。
- S600、异厂商线阵、运动控制器/辅助机构/安全IO的真实协议、点位和验收仍需现场资料。模拟成功不能打开真实能力；真实错误不得静默回落模拟。

## 持久化与输入边界

应用设置和layout.json位于按应用身份隔离的用户配置目录，见SettingsStore；历史workspace.json保留，不强制转换。hardware.json是部署输入，不能提交实际机器身份、网络地址或校准模板。扫描项目/原始帧/线块/任务清单与UI布局分离；改变当前源探组合必须收束旧任务，旧帧不得进入新任务。

## 已知环境限制

当前根CMakePresets是本机便利预设，包含本机Qt与依赖路径；新机器使用构建指南中的显式配置。根应用目前需要两类设备Core目标，关闭相应根开关不是已验证产品配置。独立库可以不提供SDK构建模拟后端。

最近完整根回归：5个CTest程序、69个GoogleTest用例（10/17/26/9/7），Debug/Release通过；本次整理重新核对与运行的结果见[维护验收记录](REPOSITORY_MAINTENANCE_ACCEPTANCE.md)，不沿用数量作为永恒门槛。UI跨显示器DPI、屏幕阅读器和真实硬件仍待专项验收。
