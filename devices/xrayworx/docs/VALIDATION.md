# 离线验收记录

日期：2026-11-29。环境：Windows x64、MSVC（14.44 / 14.51）、CMake/Ninja、Qt 6.11.0。SDK 编译输入与 SHA-256 见 [SDK_REVIEW.md](SDK_REVIEW.md)。所有测试均在离线环境通过模拟后端或自制 `FakeComServer.dll` 完成，**未修改系统 COM 注册表、未连接真实 X-RAY WorX 射线源、未产生实际射线**。

| 验证项 | 结果 |
| --- | --- |
| 独立库 Debug DLL + 导入库 + Qt 适配 + 示例 + 安装 | 构建与安装通过；CTest 3/3 通过（`xrayworx.core`、`xrayworx.qt`、`xrayworx.com_contract`） |
| 独立库 Release DLL + 导入库 + Qt 适配 + 示例 + 安装 | 构建与安装通过；CTest 3/3 通过 |
| 独立库静态 Release Core（无 Qt 依赖，含 TLB） | 构建通过；CTest 2/2 通过（`xrayworx.core`、`xrayworx.com_contract`） |
| 无 `XRAYWORX_SDK_ROOT` 模拟版（无 Qt 依赖） | 构建通过；`xrayworx.core` 通过；真实 COM 后端编入 `ComUnavailable` 并显式返回 `Unsupported` |
| 安装包独立 Consumer 示例（Release + Qt） | `find_package(XRayWorX 1 REQUIRED COMPONENTS Core Qt)` 独立构建成功；`xrayworx_cli demo-cycle` 与 `xrayworx_qt_example` 均退出码 0 |
| Core 独立包依赖隔离 | `XRayWorX::Core` 不依赖 Qt、Widgets、WorkbenchKit 或 CTStudio；公开安装 CMake 不含厂商绝对路径或厂商二进制 |
| CTStudio 主工程集成（Debug & Release，含 `XRAYWORX_SDK_ROOT`） | 构建与部署通过；CTest 均 5/5 通过（`WorkbenchKit`、`CtMigration`、`CtAcquisition` `T01..T26`、`CtImageProcessing`、`CtVisual`） |
| 真实射线源连接、出束、联锁与长期稳定性 | **未执行**，须按 [HARDWARE_ACCEPTANCE.md](HARDWARE_ACCEPTANCE.md) 在现场硬件联锁条件下执行 |

## 测试覆盖摘要

- `xrayworx.core`：连接失败、未连接拦截、非法超时、重复连接、幂等断开、StartUp 先于出束、kV/µA/W 包络、SmartRefresh +10 kV 检查、FilamentAdjust/CenterActive、出束/关束、异步维护中 `requestXRayOff` 立即取消、Acknowledged 停留超时、读写访问权门控、闪络锁定与复位恢复、未确认关束（`std::nullopt`）拦截。
- `xrayworx.qt`：跨线程提交返回 `0`、`commandFinished`/`stateChanged`/`maintenanceProgress`/`flashoverDetected` 信号与完整模拟生命周期。
- `xrayworx.com_contract`（加载真实 `XRAYWorXBaseCOM.tlb` 的 `FakeComServer.dll`）：缺失 DLL、未注册 ProgID、`TubeInterfaceError` + `GetErrorInfo` 解析、延迟 `Initialized` 事件、进程级单真实 COM 会话互斥、StartUp/SmartRefresh/参数写入、`XRayOn`→`XrayReady`、真实 `IConnectionPoint` 闪络事件与锁定、权限降级、Acknowledged 超时、不可读关束反馈、断开后活跃 COM Sink 计数归零（0 泄漏）。
- `CtAcquisition` `T01..T26`：包含新增的 `T26_HardwareDeploymentConfigAndXRayWorXIntegration`（`hardware.json` 合法加载、损坏 JSON 与未知 `formatVersion` 拒绝且不污染原配置、S300 真机未注册 ProgID 显式失败且绝不宣称 simulated）。
