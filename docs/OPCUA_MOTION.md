# OPC UA 运动控制与 PLC 状态

## 分段起点和终点复核

回退与扫描使用独立的计划起点。写入参数前及置位前各读取一次 PLC，比对 TR 累计角度、TX、SZ、DZ、联动与连接代次。任一不一致时拒绝该段启动，不能把外部移轴后的新位置当作相对运动原点。运动期间固定轴不得漂移。停止时须确认 DZ 与 SZ 都达到各自目标，联动误差带不能代替终点容差。清除启动位后再次核对位置、各轴静止反馈和启动位回读。

## 2026-12-27 面阵连续 CT 的 10° 预转

入口为“采集配方 → 面阵连续飞拍 CT → 自由运行 · 预转 10°”。实机路径会执行运动和出束。当前验证限本地回环 PLC、离线帧及全模拟设备。不得按模拟参数直接在现场试扫。临时模拟入口不连接真实设备。

### 部署与准入

- 真实路径仅对 P300 面阵组合开放。要求具备厂商后端的构建、真实源、真实 4343HE、已确认轴映射的 OPC UA 控制器、有效设备租约、几何标定及当前安全联锁。任一设备混用模拟后端均阻断。沿用原有认证与证书策略。无自动连接、自动回零或自动建立同步。
- 运动控制和 TR 全圈机械行程必须已分别确认。仅凭已有的 `controlEnabled`、`trFullRotationEnabled` 不足以发起实机扫描。必须核实累积角的整段行程和电缆余量，包括回退、预转和螺旋多圈。TR 使用轴 7，螺旋由已确认归本会话的 10 号通道驱动 SZ，DZ 跟随。TX 保持用户对中的 −201.53 mm 加有符号偏置。螺旋预定位需为两个 Z 轴分别保留 −螺距/36 的有符号余量。
- 在既有 `hardware.json` 的根对象中，`formatVersion` 仍为 1。选填 `freeRunningCt` 数组，缺省为空，最多 256 条。必须来自现场实测，缺失时拒绝发起实机自由运行。不使用模拟默认值。加载后修改配置需重启。驱动、探测器、控制器、网络路径或时钟条件改变后需要重新核对。

| 每条记录的字段 | 类型、范围与用途 |
| --- | --- |
| detectorSerial | 非空字符串，匹配当前探测器上报的序列号 |
| modeId | 非负整数，必须支持连续和自由运行 |
| rateHz | 数值，0.5 至 100 Hz，受模式上限约束，与当前有效帧率精确匹配 |
| latencyNs | 整数，主机接收相对曝光基准的延迟，非负且严格小于一帧周期 |
| maxGapNs | 整数，1 至 250000000 ns，限制反馈间隔及采集中的反馈年龄与 PLC 读取耗时 |

前三项组合不允许重复。拒绝缺项、额外字段和非法数值，载入失败不覆盖原配置。记录只提供时间基准，不构成同步证明或正式投影发布许可。

### 执行、反馈与停止

1. 从名义起点关束反向定位。TR、Z 分别用 ° 和 mm，速度单位为 °/s、mm/s。校验速度、方向许可、软硬限位、升降防干涉、联锁、原始命令通道空闲和连接代次。两次移动均使用相对量，保留累计角，避免跨零取最短路径。
2. 在现有单一 OPC UA 客户端线程上批写各通道的 Double 类型 PosSpeed、Incpos，回读并复查控制条件后批写 Boolean 类型 IncPosStart。各自的 AX_MoveRelative 确认 Busy 或 Active 且轴进入运动后返回。写请求的批次不能证明同一 PLC 周期内启动。未收到完整确认或部分启动超时会请求停轴。水平轴不在连续移动的写入列表中。
3. 预定位完成要求功能块 Done、轴静止、累计位置符合容差，并等待从轴停止。清除启动位后复查状态。核实探测器配置和联锁，按已有守卫请求出束，再从预转位置连续运动到原终点。加速时间只用于计划，未写 PLC 加速度。预检至少保留 2° 验速。实际按 NC ActVelo 和 ActPos 判断，越过起点前至少 1° 稳速，至少 3 个时间不同的样本覆盖 150 ms，窗口斜率及速度误差均不超过 1%。反馈时钟为主机读取完成时间，抖动会触发保守中止。螺旋还核对两轴高度随累计角的变化。
4. 真实探测器在预转时启动无损自由运行，检查原始帧号和代次。按接收时间扣除标定延迟，在相邻反馈之间插值。丢弃起点前的帧，首个有效帧必须落在第一个角度间隔内，后续检查保持相同相位，不改写成理论角。最后一帧必须在有效区段内完成匹配。停机减速或反馈延迟导致末帧无效时本次扫描失败。未增加额外终点行程。
5. 缺帧、速度异常、联动失效、联锁变化、轴异常或通信中断会中止，走统一关束、停探测器及停轴确认。不会自动写 GearStart 或自动重发运动。通信丢失不能证明 PLC 已停或射线源已关闭。按现场程序确认安全状态。三设备未确认停止时沿用 FaultLocked。完整估算投影只保留在项目缓存，不自动导出、归档或触发重建。

现场尚需核验驱动与模式、实际启动偏差、速度符号、反馈质量、同步跟随、制动距离、各模式时序标定以及断线时独立保护。回环测试不覆盖这些物理条件。

## 2026-12-18 SZ/DZ 同步状态保持

停止采集、全部停止、故障停轴、断开、退出、重连和切换超时均不写 MAIN.GearStart。仅手动切换和 CT 初始化解除本机会话同步可写该位。重连后 GearStart、InGear、Z2.Coupled 均有效且为真时，操作员需先核实其他控制端已释放控制，再由有权限的用户点击“确认已有同步”。软件复核会话、联锁、静止和命令通道后记录位置差，不写 PLC，不自动恢复运动。反馈矛盾时检查按钮提示的具体节点。


2026-12-17：PLC 原工程保持不变。运动使用独立 open62541 后端，与七轴扫描模拟器分离；SCX、SCZ、TG 仅加入手动轴列表。设备层不依赖 QWidget。

## 部署与启动

`hardware.json` 保持 `formatVersion: 1`，新增 `motion` 对象。未指定时保持原有模拟模式；指定后不自动连接任何真实硬件。界面“连接运动 PLC”只连接运动与 PLC 状态，不执行射线源、滤波器、光阑初始化。

```json
{
  "formatVersion": 1,
  "useRealHardware": false,
  "motion": {
    "backend": "opcua",
    "endpointUrl": "opc.tcp://192.168.26.111:4840",
    "authentication": "anonymous",
    "credentialTarget": "CTStudio/OPCUA/Motion/192.168.26.111",
    "namespaceUri": "urn:BeckhoffAutomation:Ua:PLC1",
    "expectedServerUri": "urn:BeckhoffAutomation:TcOpcUaServer",
    "clientCertificate": "opcua/client.der",
    "clientPrivateKey": "opcua/client-key.der",
    "trustedServerCertificate": "opcua/server.der",
    "controlEnabled": true,
    "commissioningSpeedLimit": 25,
    "trSpeedLimitDegPerSecond": 25,
    "tgSpeedLimitDegPerSecond": 15,
    "trFullRotationEnabled": true
  }
}
```

`authentication` 默认 `username`，凭据由 Windows Credential Manager 读取；`anonymous` 必须显式配置，不因用户名认证失败自动切换。两种身份均要求 Basic256Sha256 / SignAndEncrypt、客户端证书和服务器信任证书。明文密码及测试安全绕过字段不被 JSON 接受。相对证书路径以配置文件所在目录解析，证书、私钥、账户和本机配置不进入 Git。`controlEnabled: false` 是纯读取模式，停止与析构也不会写 PLC。`commissioningSpeedLimit` 默认 0.5，线速度配置仅允许大于 0 且不超过 25 mm/s，仍受逐轴 NC 最大速度限制；本机按用户要求设为 25。TR 使用独立配置 `trSpeedLimitDegPerSecond`（默认 0.5，合法范围 0.01…40 °/s），本机显式设为 25；TG 使用独立配置 `tgSpeedLimitDegPerSecond`（默认 15 °/s，合法范围 0.01…20 °/s），用于 15 槽位滤波片轮绝对定位（2.0mmSn=300° 按 15° 递减至 0.5mmFe=120°，W=90°，Air=60°）。手动速度最小值 0.01，真实 PLC 线轴/TR 初始速度仍为 0.5；每轴保留本次会话所选速度，切换轴不覆盖其他轴设置。

本机部署文件在 `E:\CTStudio-Dev\config\hardware.json`；客户端私钥限制当前用户和 SYSTEM 访问。服务器证书 SHA256：`53994af8b7a7db4f70be640d7aabecdff8ac178adbb07e5827239dba33432e83`。提供的用户名身份被服务器拒绝（BadUserAccessDenied）；用户授权尝试匿名后，匿名加密会话及在线读取成功。服务器时间与本机存在偏差，未修改 PLC 或系统时钟。

```powershell
CTStudio.exe --hardware-config E:\CTStudio-Dev\config\hardware.json
MotionCommissioningTool.exe --config E:\CTStudio-Dev\config\hardware.json --read-only
MotionCommissioningTool.exe --config E:\CTStudio-Dev\config\hardware.json --read-only --observe-seconds 60
```

运动面板显示真实 PLC，其他设备按各自配置运行。三个 PLC 安全状态不意味着冷却、警示灯、双源硬联锁等其他项已经验收，更不授权真实出束。控制动作仍要求 CTStudio 未锁定的工程师／管理员会话。

## 合并后安全联锁与单实例启动规则（2026-12-17）

- 当 `hardware.json` 配置 `motion`（OPC-UA PLC）时，`AcquisitionRuntime` 将 PLC 的 `doorClosed`、`doorKeyPermit`、`emergencyStopReleased` 与 `interlockReady`（默认 2500 ms 新鲜度）桥接至 `ISafetyMonitor` 参与出束安全门控，并在 `DeviceManager` 中叠加射线源本体冷却/真空/联锁检查；真实 PLC 反馈有效、系统空闲、两源确认关束、轴已停止且急停及紧急限位正常时，打开防护门只禁止新启动。恢复门和联锁后无需故障复位，不自动继续任何动作。已收到的急停、关门状态下的联锁丢失、运动期间开门均不适用空闲开门例外。
- 顶部 `SafetyStatusBanner` 在联锁满足时显示“PLC 总联锁生效”，阻断时实时显示具体联锁故障文本（绝不遮蔽告警）。
- 正常启动（非 `--ui-snapshot`）会先抢占本机 `ctstudio-hw-instance.lock`（`QLockFile`，自动回收僵尸锁）：若为唯一实例，则自动连接 `hardware.json` 中已启用的实机（运动 PLC 仅执行只读 `connectMotionOnly()`，零控制写入）；若检测到已有另一 CTStudio 实例运行，则跳过全部实机自动连接并提示操作员。保存 S300/4343HE 配置时保留原 `hardware.json` 中的 `motion` 段。

## 映射和 NC 配置依据

依据用户提供的旧零基映射、`PLC1204(屏蔽光幕信号).pro`、`CT600KV 1128.tsm` 和在线 NC AxisId 交叉确认。PLC 数组下标为旧索引加 1，不能当作 NC ID；TR 实际绑定 NC 13，TG 绑定 NC 14。

| 轴 | AxisControl 下标 | PLC 轴 | NC ID | 单位 | NC 软限位 | NC 最大速度 |
| --- | ---: | --- | ---: | --- | --- | ---: |
| TR | 7 | R1 | 13 | ° | 未启用 | 9972.0833 |
| TX | 1 | X1 | 1 | mm | -1100…5 | 80 |
| TY | 3 | Y1 | 2 | mm | -1350…45 | 33.3333 |
| DX | 2 | X2 | 7 | mm | -1020…-250 | 40 |
| DY | 4 | Y2 | 5 | mm | -1350…5 | 25 |
| DZ | 6 | Z2 | 4 | mm | -1350…5 | 41.6667 |
| SZ | 5 | Z1 | 3 | mm | -1050…5 | 41.6667 |
| SCX | 8 | U1 | 9 | mm | -76…0.1 | 41.6667 |
| SCZ | 9 | W1 | 10 | mm | -76…0.1 | 41.6667 |
| TG | 12 | TG | 14 | ° | 未启用 | 21.6667 |

表中 NC 最大速度是备份参数，不是默认运行速度。线速度上限现为 25 mm/s，TR 可设至 40 °/s，TG 默认 15 °/s、上限 20 °/s，均受后端更低上限约束。

用户已确认 TR 允许全圈旋转，本机显式开启 `trFullRotationEnabled: true`；该选项在其他部署中默认 false，未确认时仍保留首次累计坐标 ±10° 的调试范围。TG 不随 TR 放开，仍保留原 ±10° 范围。

TR 主显示与手动目标使用单圈角度：主显示为 [0,360)，目标输入允许 0…360°，360° 等同于 0°。例如 PLC 累计坐标 13616.39° 显示为 296.39°，悬停仍显示累计坐标。手动定位经 `moveTrModulo` 在后台读取最新反馈并按最短角差执行已确认的相对运动通道，359°→1° 为 +2°，1°→359° 为 -2°；不清零或篡改 PLC 坐标，不依赖原 PLC 绝对输入的圈数换算公式。七轴扫描及原 `moveAbsolute` 的累计坐标契约保持不变；原 PLC 绝对命令无法表达的跨圈目标仍明确拒绝。TR 回零位可能为 false，该状态独立显示。

手动定位等待预算按距离／速度加 10 秒计算；TR 单圈最短路线按最多 180° 计算。相对输入没有人为 ±10 或 6 小时上限，必须为有限数值且等待时间可表示；NC 行程、干涉包络和运动许可继续检查。

## 轴状态与命令契约

- 每 100 ms 批量读取，同一会话提供所有轴及安全信号；以本地单调时钟记录读取时间。默认超过 2500 ms、非 Good、类型错误、NC ID 不匹配或 IO 无效均令受影响状态未知。其他正常轴保持独立显示。
- 就绪检查使能反馈、Operational、ControlLoopClosed、无故障／运动／Stopping／MotionCommandsLocked／IoDataInvalid。回零独立显示。运动综合 NC Moving、实际／设定速度、定位功能块 Busy/Active。
- 故障读取 AxisControl.ERROR、NC Error/ErrorStop/ErrorCode 和 MoveAbsolute/MoveRelative/Stop 的 Error/ErrorID；不以按钮操作推断成功。
- TX/TY/DX/DY/DZ/SZ 硬限位读取 `.Axis_Limit` 整体 WORD 数组的低两位，0 表示触发；软件不假设存在 `.Axis_Limit[n]` 节点。SCX/SCZ/TR/TG 未发现硬限位反馈，详情显示“未提供”。软限位及方向许可独立显示，阻止继续进入受限方向但允许退出。
- 参数写入、逐项结果与回读确认之后才设置启动边沿；完成必须收到执行反馈、实际静止且到位。写入部分失败不触发启动。只有明确列举的命令字段允许写入，反馈和功能块内部变量不写。
- 按用户确认改用 PLC 原生连续点动：先写入并回读 JogSpeed，再写 Jog_F／Jog_R；不再拆成 0.1 相对段，也不要求 300 ms GUI 心跳。按下时使用当前速度，运动期间锁定轴、模式和参数，松开后才可修改。松开／失焦／隐藏／锁屏及权限丢失时，在连接有效的条件下请求停止。没有已确认的 PLC OPC 断线自动停止功能；本轮按用户要求不增加原生点动通信超时自动保护，远端点动位在掉线后可能仍为 true。按钮松开仅代表本地交互状态，不是 PLC 停止确认。
- 点位运动保留 25 ms 独立看门狗与优先停止队列，任一取消或异常退出路径均发送停止指令；原生点动不引入人为心跳超时，但在会话在线期间若 PLC 安全联锁跌落或当前点动轴出现故障，看门狗将自动触发停止。真正断线取消本地命令代次、所有瞬时按钮弹起、停止结果标为未知；以 0.5／1／2／5 秒退避自动重连，只恢复读取，不写使能、复位、Stop、点动清零或耦合，也不重发旧动作。手动断开不自动重连；证书／身份拒绝不降级。
- 停止清除运动请求、触发 MC_Stop，收到 Stop.Done 且实际静止后再清除 Stop，并等待命令锁定解除；写入后强制刷新反馈，避免沿用启动前缓存。SZ 原生通道 5 与联动通道 10 不能同时对同一 NC 主轴发 Stop；依据实际耦合选择通道。
- 轴使能由 PLC 自动管理；未确认回零入口和扫描硬件编码触发均返回 CapabilityUnsupported。公共复位影响全部轴；TG 源码只发现驱动复位，没有确认 NC 复位入口，TG NC 故障时拒绝伪造成功。

## 门、急停、联锁和同步

| 显示 | PLC 节点 | true 含义 |
| --- | --- | --- |
| 防护门 | MAIN.DoorClosingSignal | 关闭，不代表锁舌已锁 |
| 钥匙许可（详情） | MAIN.DoorLockKey | 许可 |
| 急停 | .Emer_Stop_Ok | 释放／回路正常；MAIN.EmergencyStop 是其复制值 |
| 紧急限位（详情） | .Emer_Stop_Limit | 回路正常 |
| 联锁 | .Q_42KA02_1 | I_41SB03_1 AND I_41SB03_2 满足 |

门、急停、紧急限位、钥匙许可、联锁中任一异常或未知均禁止新运动；点位运动过程中优先停止，恢复后不自动续动。原生连续点动按上述用户选择依赖既有 PLC 保护及明确的停止请求，不宣称上位机超时自动停机。界面文字与主题令牌颜色共同表达正常／异常／未知，并提供节点、质量、更新年龄和错误详情。

SZ/DZ 手动同步只切换 `MAIN.GearStart`。开启写 true，确认 Z 组 InGear 和 Z2 Coupled 后仅允许通过 SZ 操作同步通道 AxisControl[10]。DZ 同向 1:1 跟随，保持耦合时的位置差。解除时先停稳，再写 false 并确认 Z 组脱开。CT 初始化先解除本会话的手动同步。保留门、急停、联锁、轴状态、行程、防干涉及外部控制权检查。

2026-12-18 起 V1/V2 状态仅用于诊断。上位机不再以 GearStart_V、V 组 GearOut.Done、Coupled、IoDataInvalid 或速度作为 SZ/DZ 同步前置条件。PLC 中 V 组 GearIn 仍使用 MAIN.GearStart AND NOT MAIN.GearStart_V，GearOut 由 MAIN.GearStart_V 控制。Z 组解除不代表 V 组也已脱开。上位机不写 GearStart_V、BrackControl、V 组运动指令或抱闸输出。

## 验证

2026-12-18 在本机使用 MSVC local-release 和 local-debug 构建 CTStudio、MotionCommissioningTool、CtOpcMotionTest 及 CtAcquisitionTest。Debug 运动专项 7 项通过。Release CtOpcMotionTest 39 项通过，CtAcquisitionTest 60 项通过、2 项实机测试跳过。日志见 out/local/gear-debug-test.log、gear-final-CtOpcMotionTest.log、gear-final-CtAcquisitionTest.log。cmake --install 原地更新 E:/CTStudio-Dev/apps/CTStudio，程序与 Release 构建 SHA-256 一致。仅以本地模拟服务复现 V 组状态，未写真实 PLC 或验证实际联动、抱闸与门开关动作。

CTest `CtOpcMotion` 使用本地回环 PLC 契约服务与独立 TLS 服务，覆盖映射、10 轴命令、启动顺序、拒绝写入、停止抢占、状态质量、限位、门／急停／联锁、原生点动速度／释放、只读重连、超时／续期、同步与证书／用户名验证；不会连接真实设备。`MotionCommissioningTool` 的默认路径只读；实际 TX 测试必须显式指定 `--tx-roundtrip --field-observer-ready` 并以环境变量提供 CTStudio 本地账户，经过 DeviceManager 权限与联锁入口执行。

本轮变更见[速度、点动、重连与 Dock 验收](OPCUA_MOTION_REWORK_2026-12-17.md)。历史实测及测试结果在[交付验收记录](OPCUA_MOTION_ACCEPTANCE_2026-12-16.md)中单独登记，不将本地契约测试或只读通信表述为全部轴实机验收。

2026-12-16 TX 实机验证：停止通道回读成功后，以 0.5 mm/s 相对 +1 mm，再绝对返回起点；起点 -201.53000373481063 mm，返回 -201.53111045557048 mm，误差约 -0.00110672 mm，总指令行程 2 mm，确认停止，未检测到其他手动轴超过监测阈值的位移。没有回零、转台、其他轴运动、硬限位触发或故障制造测试。首次尝试因 PLC 停止锁定尚未解除而在发位移命令前被拒绝；现已增加停止锁定解除反馈等待并回归。

## Dock 和通信恢复

点击轴表格行选择轴；下方仅保留速度、绝对／相对／点动模式以及当前输入和执行按钮。SZ/DZ 同步位于运动面板，公共复位和轴与连接详情收在“更多”；不支持的回零隐藏。停止与全部停止固定在滚动区域外。主题使用全局颜色、尺寸与字体令牌。

OPC 服务改为异步请求并以 20 ms 间隔推进协议循环，服务超时 2 秒；100 ms 状态轮询和 2500 ms 新鲜度阈值保持独立，超过阈值显示未知并禁止新动作。单次超时不主动销毁仍有效的会话。诊断记录在配置目录 `motion-opcua.log`，记录事件、状态码、耗时和节点数量，不记录凭据。只读观察可追加 `--allow-transient-stale` 记录短时未知而继续统计；不是忽略过期。
