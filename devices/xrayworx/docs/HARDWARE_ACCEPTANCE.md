# 真机验收清单（待现场设备与辐射安全联锁条件具备后执行）

本轮只做离线构建与 Fake COM Server 契约验证，以下项目均**未执行**；禁止以模拟后端或假 COM DLL 的通过结果代替真机射线安全验收。所有实机操作必须由具备辐射安全操作资格的人员在现场硬件急停与门禁联锁生效的前提下完成。

1. **版本与注册基线核对**：记录现场 PLC 固件版本、射线管型号/序列号、实际注册的 `XRAYWorXBaseCOM.dll` 版本及 `CodeBase` 路径；确认 x64 进程下 `xrayworx_cli diagnose` 返回正确 CLSID 且 `CoCreateInstance` 成功，确认与编译所用 TLB 的事件 DISPID 完全一致。
2. **无射线连接与身份查询**：执行 `xrayworx_cli info --real --ip <PLC_IP>`，核对序列号、`BaseVersion`、`PlcVersion`、电压/电流/功率上下限、真空与冷却配置状态、`HasReadAccess`/`HasReadWriteAccess` 权限反馈，并确认连接不会自动出束。
3. **重复连接与断线恢复**：无射线下验证正常连接/断开/重复连接、拔网线或 PLC 不可达时的超时与 `TubeInterfaceError` 错误解析、以及进程异常退出重启后的重新连接行为。
4. **参数边界与写入核实**：无射线下写入合法及越界 kV/µA/W，确认越界被拒绝，合法写入后 `PcDemandValue`、`PlcDemandValue` 与 `CommandState == OK` 一致；验证只读权限下拒绝写入。
5. **自动准备与维护流程**：在确认满足辐射安全条件及门禁联锁闭合后，按规程执行 `StartUp`、`Refresh` / `SmartRefresh`、`FilamentAdjust`、`CenterActive`；检查进度更新、`CommandState` 转换、以及中途点击 `X-Ray OFF` / 取消时的立即中止行为。
6. **受控出束与 `XrayReady` 门控**：在联锁生效下执行 `XRayOn`，核实仅在 `XrayReady == true` 后才允许有效采集；记录出束电压/电流实测精度与稳定时间。
7. **关束与联锁/闪络响应**：验证正常 `XRayOff` 后 `XRayOn.MonitorValue == false && XRayOff.MonitorValue == true`；验证门禁断开、闪络触发（`IsLockingXray == true`）时有效采集立即中止、系统进入故障锁定且在 PLC 恢复前拒绝复位。
8. **CTStudio 联合验收**：通过 `--hardware-config` 加载现场 `hardware.json`（含 S300 与 4343HE 真机参数），按规范 M2 门槛执行单帧/有限帧面阵 DR 联合验证并归档记录。

记录要素：日期、操作员、射线管序列号、PLC/X-COM 版本、实测日志与错误码、异常处置结论。禁止将现场真实凭据或涉密配置提交至代码仓库。
