# 接口、线程与能力契约

## 2026-12-18 面阵接收与停止采集

AcquisitionOptions.sdkRingBytes 单独限制 VCP 录制环形区，为零时沿用 queueBytes。无限 LatestPreview 会话显式启用 switchablePreview 后，setLiveRecording(true) 切换到顺序队列并返回首个预期序号，返回零表示拒绝。调用方须校验连续性，处理 Frame.recordingOverflowAfter 标明的最后连续帧，再调用 setLiveRecording(false) 回到最新帧。切换会清空未消费的帧。recoverReceiveOverflow 仅在软件队列溢出、停止成功并回读身份和模式一致后允许恢复 Ready，lastError 仍保留至下一次启动。Statistics 提供 peakQueuedFrames、lastSequence 和 recording。

## 公共边界

命名空间为 `varex4343he`；公开目录 `include/varex4343he/`。厂商结构、Win32 DLL 句柄、Qt 类型都不进入 Core 接口。SDK 类型仅在 `VcpBackend.cpp` 使用官方头文件；函数指针由 `decltype(&vip_...)` 获取，避免猜测调用约定。

`Detector` 拥有 `Backend` 和专用工作线程。后端可注入，所有后端调用及析构都在该线程串行进行。调用者可以从多个线程提交 Core 命令、读取 snapshot 和消费帧；不要在对象销毁同时调用它。每个实际后端实例只允许由一个 Detector 拥有。当前真实适配器限制同一库实例在一个进程内只有一个 SDK 会话；应用不得另外直接调用 VCP 或加载多份静态封装副本。

`std::future<Result>` 表示**命令已经执行／操作已经启动**，不等同于采集或校准结束。通过 `snapshot()`、`waitEvent()` 和 `waitFrame()` 观察完成。`Result` 含类别、操作名、SDK/Win32 原始错误码和文本。

状态：`Disconnected → Connecting → Ready → Acquiring/Calibrating → Ready`。采集超时、断线、丢帧、队列溢出及校准失败转为 `Faulted`；调用 `disconnect()` 后可重连。非法参数和不支持的请求不破坏 Ready 状态。后端可能部分应用配置，configure 失败会尝试恢复之前的参数；恢复失败转 Faulted。

命令队列最多 128 项，满时返回 Busy。事件队列最多 128 项，满时丢弃最早事件；完整最新状态和 lastError 始终在 snapshot 中。事件用于通知，不能作为持久审计日志。

## 模式与采集

`DeviceInfo` 含稳定设备身份（真实后端使用 SDK 报告的 MAC）、模式列表、SDK 版本及校准信息。模式尺寸、有效位数、Binning、模拟增益和额定/最大帧率均来自 SDK。不会把 4343HE 的产品名称推导为固定像素数。

| 模式/功能 | 实现 |
|---|---|
| 标准连续 Fluoro | 自由运行或 `vip_set_user_sync(TRUE)` 外部同步；单帧、指定帧数和连续采集 |
| 标准 RAD accumulation | 软件 PREPARE / VALID_XRAYS 握手；每次 trigger 请求一个采集帧；有限帧数；使用模式固定帧率 |
| Fluoro 软件触发 | Unsupported，不调用文档标为 N/A 的 `vip_signal_frame_start` |
| 动态增益、双增益扩展、Tomo | 不声明采集支持；需要独立协议，不能按普通 Fluoro 处理 |
| Binning / analogGain | 通过模式选择；可选参数必须匹配该模式，否则 Unsupported |
| exposureTime | SDK 适配未暴露独立曝光时间设置，明确 Unsupported；1/FPS 是帧周期，不是曝光时间 |
| 帧率 | 连续模式调用 SDK 设置并保留其错误码；固定帧率设备只接受额定值 |

外部触发依赖物理 UserSync 输入；软件握手不操作 X 射线源。调用方负责曝光联锁与协调，`trigger()` 是在源已经按外部流程就绪后提交的软件握手请求，不应被当作射线源开关。

SDK 默认旋转/翻转在开始采集时清零，输出保持传感器坐标，避免尺寸与像素方向不一致；图像显示旋转属于调用方。

## 帧与背压

`Frame` 是只读共享数据，含宽高、strideBytes、Mono16LittleEndian、validBits、sequence、HostReceipt 时间戳。收到的帧可在停止、断开、Detector 销毁后继续使用。不是设备曝光时刻，不用于硬件时间同步。

后端从 SDK 缓冲复制后才交给调用者。正式采集 `Lossless` 检测到 SDK 序列缺帧、hook overrun、缓冲覆盖或队列容量溢出就停止并报错。预览 `LatestPreview` 可以丢弃队列旧帧，SDK 环形缓冲落后时跳到最近帧；序号缺口计入 droppedFrames。SDK 本身报告的物理掉帧仍报错。

同时限制 `queueFrames` 和 `queueBytes`。SDK 记录缓冲另用一份同等 `queueBytes` 上限预算，有限采集会申请全部 N 个 SDK 缓冲，不截短 N；预算不足明确拒绝。连续采集至少三个 SDK 缓冲。内存上界还包括当前复制帧、SDK 内部 grab/calibration 缓冲和调用者自行保留的帧；不会承诺整个进程只占 queueBytes。

实时采集使用 SDK 承诺动态更新的 `SLivePrms.NumFrames`，记录槽从每次 grabber_start 的 0 开始。有限采集达到目标数或离开 RECORDING 状态后，先停止抓取，再用 `SSeqStats.CaptFrms` 验证完整帧数；不会在采集过程中依赖文档仅保证结束后有效的统计。连续环形缓冲复制前后核对实时计数，并预留正在写入的槽。RAD 读图必须等待 Complete，防止提前截断后续偏置读出。sequence 从每次 start 的 1 开始。

## 校准与模板

标准模式暗场校准通过 offset_cal；标准 Fluoro 增益校准按厂商流程：Preparing → AwaitingXRayOn → FlatField → AwaitingXRayOff → DarkField → Completed。RAD gain、动态增益校准目前明确 Unsupported。

`confirmXRay(true/false)` 只在对应等待阶段有效。不会产生出束控制；超时／取消后仍由调用方确保外部射线源关束。暗场开始前调用者必须确认无射线；CLI 会询问。每阶段有独立超时，取消执行 SDK reset/cal_end 清理。

`DeviceInfo.calibration.available` 只表示 `get_cal_info` 成功，附带厂商状态和统计量；不代表模板质量、曝光正确性或图像已通过质量验收。offset/gain/defect 校正可单独开关。模板流程见 DEPLOYMENT.md。

## 超时与取消

帧等待超时是应用层无新帧期限，阶段超时在阶段变更时重置。连接使用 SDK ConnectTimeout。所有 SDK 调用保持同线程；厂商同步调用阻塞时，不能强行终止线程或保证 cancel 在指定毫秒内返回。cancel 在当前 SDK 调用返回后执行，停止当前采集／校准，不取消已经完成的命令；断开和析构同样可能等待厂商超时。需要进程级硬超时隔离时，由未来应用使用独立设备服务进程实现。

## Qt

QtDetector 所有操作必须在其 QObject 所属线程调用（snapshot 线程安全）。错误线程调用返回 commandId 0；正常命令产生 commandFinished。信号还有 stateChanged、calibrationProgress、errorOccurred 和 frameAvailable。

不通过 queued signal 逐帧传递大块像素。适配器最多缓存一帧，发一次 frameAvailable 后等调用方 `takeLatestFrame()` 消费；该函数实际取出**下一待消费帧**，Lossless 模式不会悄悄跳过帧。Core 队列负责背压。GUI 消费缓慢且要求无损时，会收到溢出错误；高帧率正式采集应直接用 Core 的独立消费者线程写盘，Qt 仅处理状态或预览。

失败的重复 start 保留待消费帧；成功的新 start / disconnect 清除适配器缓存。帧的外部 shared_ptr 所有权不受影响。析构可能等待 SDK，应在应用退出流程中先异步停止和断开。

### 故障快照的事件顺序

采集故障的 StateChanged 和 Error 在同一临界区按顺序入队并发布快照。读取方观察到 Faulted 后，无须额外等待错误事件入队。已验证可恢复的本地接收溢出也遵循相同顺序，终态为 Ready。队列仍有容量限制，多个消费者会竞争同一事件，不能依赖重复投递。

### Windows 模板发布

模板和清单写完并关闭后，在同一父目录中以不覆盖目标的方式重命名暂存目录。仅对访问被拒或共享冲突做最多五次短暂重试（共等待不超过 155 ms，不含系统调用及调度时间）。不重复调用厂商导出，不替换并发创建的目录。失败时返回 IoError 和原生错误码。
