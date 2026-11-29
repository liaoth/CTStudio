# X-COM SDK 审查与适配依据

本轮完整审阅了 `03 Software X-COM` 目录内的官方编程手册（`X-COM_Programming_Manual_V2.1_EN.pdf`）、重要变更说明（`X-COM V1.7.2.0 Important Notes.pdf`）、Release Notes、C++ COM 示例（`ConnectionSampleCOM`）及类型库反编译头文件（`xrayworxbase.tlh` / `xrayworxbasecom.tlh` / `xrayworxbasecom.tli`）。

## 审查发现与处理

| 级别 | 发现问题 | 本库处理 |
| --- | --- | --- |
| P1 | 官方示例 `TubeInterfaceEventHandler.cpp` 析构时先 `Release()` 再 `Unadvise()`（释放后使用），且 20+ 个事件 Sink 共用单个 `pIConnectionPoint`/`dwEventCookie`，全部泄漏；`if (!pIConnectionPointContainer) Release()` 判空反转 | `ComBackend` 维护 `std::vector<SinkBinding>`，析构/断开时先 `detach()` 再逆序逐个 `Unadvise` + `Release`，并在 `FakeComServer` 契约测试中断言断开后活跃 Sink 数为 0 |
| P1 | 官方示例 `EventSinkBase::Release()` 注释掉了 `delete this`，且 `QueryInterface` 写死单一事件接口 IID | 实现独立引用计数 `ComEventSink`，精确匹配每个 Sink 的出站事件 `IID`，引用归零安全析构 |
| P1 | V1.7.2.0 重要变更说明指出 COM 事件 DISPID 统一合并到 `enum DispIds`（如 `CountChanged=38`、`LockingXrayChanged=39`、`StateChanged=5`） | 直接以官方 `XRAYWorXBaseCOM.tlb` 导出的 `XRAYWorXBaseCOM::DispIds_*` 枚举为准，并通过加载真实 TLB 的 `FakeComServer` 契约测试验证事件路由 |
| P1 | 未检查 `HasReadAccess()`/`HasReadWriteAccess()` 直接访问属性在 PLC 未就绪或权限受限时易读到无效值或触发 COM 异常 | 读写每个子对象前严格校验 `HasReadAccess()` / `HasReadWriteAccess()`；`XRayOn`/`XRayOff` 不可读时 `xrayActualOn` 置为 `std::nullopt`，绝不伪装为已关束 |
| P1 | 属性写入 `PcDemandValue` 成功不代表 PLC 命令执行完成 | 所有参数写入与 `XRayOn`/`XRayOff`/自动维护均持续泵送 STA 消息并跟踪 `CommandStates`（`Acknowledged`/`Busy`/`Warning`/`Error`/`OK`），停留 `Acknowledged` 超时显式报错 |
| P2 | 编程手册 2.10 指出 `SmartRefresh` 会升压至设定值 `+10 kV`，且有效采集门必须持续监控 `XrayReady` | 在 `SmartRefresh` 前校核 `demandKv + 10 <= maxKv` 并设置 `Refresh->LimitedKV`；在 `Emitting` 状态持续监控 `XrayReady`、闪络与联锁 |
| P2 | 进程内并发创建多个真实 X-COM 会话容易引发 PVI/COM 通道冲突 | 引入进程级单真实 COM 会话互斥（`std::atomic_flag`），二次连接返回 `ErrorCode::Busy` |
| P2 | 在未向系统注册 `XRAYWorXBase.tlb`（或注册表指向失效目录）的构建机上，`#import "XRAYWorXBaseCOM.tlb"` 对跨库枚举属性会触发 C4772 并省略包装属性 | 显式 `#import "XRAYWorXBase.tlb"` 获取全部枚举定义，跨库枚举属性（`TubeState`/`State`/`IsAccessible`/`StatusWord`/`ActionInfo`/`XrayOutControl`）改经 `IDispatch::GetIDsOfNames` + `Invoke` 读写，使无管理员注册表的 CI/构建机也可零警告编译 |

## 审阅输入标识（SHA-256）

厂商 COM 组件基线：`XRAYWorXBaseCOM.dll` **v1.7.4.0**（配套 `XRAYWorXBase.tlb` / `XRAYWorXBaseCOM.tlb`）。

| 文件 | SHA-256 |
| --- | --- |
| `XRAYWorXBase.tlb` | `EE8B77CFA6E79A024E29BDBF4B7FBDC292CF64C7C241A9834FFAF284F1FC489B` |
| `XRAYWorXBaseCOM.tlb` | `05D6474BB7B5F624CEACC004EE8617652E03D9DE80B6D56E623873B80A34415F` |
| `XRAYWorXBaseCOM.dll` | `77F22B77FDAE6E4E9980EA6AA1A1B5596A3DD2DD6E7C89C1C4BD6F991B44E46C` |
| `X-COM_Programming_Manual_V2.1_EN.pdf` | `6EF3DF9DD787AEB4D778B084AE6946DBD25E9F921406872A8DF25732C5E55BA5` |
| `X-COM V1.7.2.0 Important Notes.pdf` | `47277BCB956BC8ED37CE612AC196C0C0F389D6BEDC1CD8C8A40AE6594B40B0F8` |

以上厂商文件仅作为外部开发参考/编译期类型库输入，绝不提交到代码仓库或安装包。
