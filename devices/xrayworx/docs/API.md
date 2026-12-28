# XRayWorX API 与线程模型

维护任务结束时，先发布最终状态及故障信息，再交付异步结果。维护期间请求取消、关束或断开时，如取消失败或缺少关束确认，工作线程另行请求关束。即使后续关束成功，取消失败仍会报告。连接状态下的关束成功需要新鲜、可读取且明确为关闭的反馈。断开后的幂等调用不提供现场射线状态证明。

## 1. 线程所有权

- `XRayWorX::Core` 内部维护一条专用 Windows STA 工作线程（`CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)`），每轮循环调用 `PeekMessageW` 泵送 Win32 消息，确保所有 COM 对象创建、属性读写、`IConnectionPoint` 回调和释放均发生在同一 STA 线程。
- 业务/UI 线程调用 `Source` 的异步方法（返回 `std::future<Result>`）或只读 `snapshot()`，不会在 GUI 线程阻塞于 COM I/O。
- `Source` 析构时先取消进行中的维护任务、发送 `requestXRayOff()` 并 `disconnect()`，再在 STA 线程上销毁 `Backend` 后调用 `CoUninitialize()`。

## 2. 状态机与核心安全契约

- `State`: `Disconnected` → `Connecting` → `Ready` ⇄ `Maintenance` / `Emitting`；任何联锁断开、闪络锁定、读取失效或超时进入 `Faulted`。
- **异步维护不阻塞关束**：`runMaintenance(...)` 在 STA 线程触发自动命令后立即进入 `Maintenance` 状态并轮询 `State`/`MonitorValue` 进度；期间随时可调用 `requestXRayOff()` 或 `cancelMaintenance()` 立即中止。
- **命令完成语义**：严格区分 `Acknowledged`、`Busy`、`Warning`、`Error`、`OK`，绝不将 `PcDemandValue` 赋值成功或 `Acknowledged` 当作命令完成。
- **实际关束反馈**：`Telemetry::xrayActualOn` 为 `std::optional<bool>`；仅当 `XRayOn` 与 `XRayOff` 均具备 `HasReadAccess()` 且 `!XRayOn->MonitorValue && XRayOff->MonitorValue` 时，`confirmedXRayOff()` 才为 `true`。权限丢失时保持 `std::nullopt`，绝不伪装为关闭。
- **SmartRefresh 升压校验**：`SmartRefresh` 按手册会升压至设定值 `+10 kV`，执行前校验 `demandKv + 10 <= maxKv`。
- **闪络保护**：检测到 `Flashover->Count` 增长或 `IsLockingXray == true` 立即发出 `EventKind::Flashover` 并转入 `Faulted`；在 PLC 解除 `IsLockingXray` 前 `resetFault()` 显式失败。

## 3. Qt 适配层 (`XRayWorX::Qt`)

- `QtSource` 所有公共方法必须在所属 `QObject` 线程调用；跨线程误调用返回 `commandId == 0`。
- 通过 `commandFinished`、`stateChanged`、`telemetryUpdated`、`maintenanceProgress`、`flashoverDetected`、`errorOccurred` 信号将核心状态同步至 Qt 事件循环。
