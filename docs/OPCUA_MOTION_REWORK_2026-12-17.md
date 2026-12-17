# 运动速度、点动、重连与 Dock 验证（2026-12-17）

本轮以用户确认的方案替代旧的 0.1 单位分段点动和 GUI 意图心跳。PLC 工程未修改、未下载。本轮只执行本地测试和真实 PLC 只读观察，没有实际轴运动、出束、限位触发或安全输入切换。

## 交付行为

- 直线轴 0.01…25 mm/s；TR 0.01…25 °/s，独立配置 `trSpeedLimitDegPerSecond`；TG 仍不超过 0.5 °/s。NC 更低限制继续生效。
- 原生连续点动先确认 JogSpeed 再给方向位；按下前的速度直接用于本次点动，运动期间锁定输入，松开后可调整。相对距离不再有 ±10 人工上限，数值必须有限，NC 行程和干涉条件继续检查。
- Dock 通过轴表格选轴，去除重复下拉，合并为绝对／相对／点动模式；更多菜单收纳公共复位、同步和详情。停止固定在滚动区外，使用全局四主题令牌。
- 掉线后全部瞬时按钮恢复未按下，取消本地旧操作；自动重连只恢复读取，不写使能、复位、Stop、点动清零、耦合或旧命令。手动断开禁止自动重连。
- 按用户选择不新增原生点动自动超时保护。PLC 的远端点动位可能在网络中断后仍保持，本地按钮弹起不构成停止确认；界面显示旧命令结果未知。点位运动原有 25 ms 看门狗保留。

## 静止掉线原因与修复

旧 Release 只读程序在连接后 449.647 秒报告 BadTimeout 并退出（`out/local/opc-plan-disconnect-baseline-20261217.log`）。服务器 SecureChannel 生命周期为 600 秒，约 75% 时续期。旧版连接成功后将服务超时设为 300 ms，单次读失败即主动销毁会话且不重连。本轮真实续期读取观测到 926 ms，足以触发旧超时。

改为异步 Read／Write 和 20 ms 协议事件循环，应用与 SDK 服务期限均为 2 秒；仍有效的会话遇到单次读超时只标记反馈未知并重试。100 ms 轮询、500 ms 状态新鲜度限制保持独立，延迟期间不允许新运动。真实断线采用 0.5／1／2／5 秒退避恢复读取。证书或身份拒绝不自动切换认证。服务器时间偏差提示不等于此次根因，未修改电脑或 PLC 时钟。

停止优先级回归还发现缓存可能早于 Stop 启动边沿，现要求写入后刷新反馈，收到 Stop.Done 和实际静止后清除 Stop，再等待命令锁定解除。

## 验证环境与证据

Windows 11 x64、VS 2022 MSVC 14.44、Qt 6.11.0、open62541 1.5.10、OpenSSL 3.5.10；Debug／Release 使用本机 CMake presets。测试与截图不进入 Git。

本地回环 PLC 和独立 TLS 服务覆盖十轴映射、参数及边沿握手、停止抢占、逐轴质量／故障／限位、门／急停／联锁、同步隔离、原生点动速度和释放、无心跳、相对 12 单位、延迟／超时恢复、断线按钮释放、重连零写入及短生命周期通道续期。真实设备与模拟状态明确区分。

真实 PLC 只读观察：09:43:57 至 10:13:57，1800 秒、69,543 次采样、连接丢失 0、服务超时计数 0、三次 SecureChannel 续期成功。67 次采样短时过期，最大反馈年龄 1038 ms；期间按 500 ms 规则显示未知并禁止新动作，没有将其当作有效反馈。证据 `out/local/opc-renewal-fix-30min.log`，命令为 `MotionCommissioningTool --config E:\CTStudio-Dev\config\hardware.json --read-only --observe-seconds 1800 --allow-transient-stale`。观察程序构建于通信修复后，后续修改仅涉及点动取消、停止握手和界面；最终程序另做只读复核。

Debug 首轮运动专项 33/34，长时 TR 本地测试失败；增加错误输出后，在无并行编译时单项复查及完整 34/34 复查通过。没有放宽 500 ms 门槛。最后增加快速松开取消标记测试，完整专项已扩为 35 项。

| 验证 | 结果 | 证据（仓库外／忽略目录） |
| --- | --- | --- |
| Release `CtOpcMotionTest` | 35/35 通过 | `out/local/opc-rework-release-tests.log`，`E:\CTStudio-Dev\acceptance\opc-rework-release.xml` |
| Debug `CtOpcMotionTest` | 35/35 通过 | `out/local/opc-rework-debug-final-tests.log`，`E:\CTStudio-Dev\acceptance\opc-rework-debug.xml` |
| Release 采集回归 | 42/42 通过 | `out/local/opc-rework-acquisition.log` |
| Debug 采集回归 | 42/42 通过 | `out/local/opc-rework-debug-acquisition.log` |
| Release 工作台回归 | 25 通过、1 条件跳过（RibbonMatrix） | `out/local/opc-rework-migration.log` |
| Release 界面回归 | 18/18 通过，含四主题／菜单／停靠／150% 缩放 | `out/local/opc-rework-visual.log` |
| 最新程序只读复核 | 60 秒、2327 采样、零掉线／零过期、最大年龄 131 ms | `out/local/opc-rework-final-readonly.log` |
| 最后界面／取消专项 | Release 3/3、Debug 3/3 通过 | `out/local/opc-rework-final-ui-release.log`、`opc-rework-final-ui-debug.log` |

最后的限位汇总文字调整另用运动面板／掉线按钮／取消意图三项在两种配置中复核，避免未提供的硬限位被汇总成正常。四主题与窄 Dock 截图在 `E:\CTStudio-Dev\acceptance\opc-rework-ui`，Debug 在 `opc-rework-debug-ui`；生成文件不进入 Git。

当前配置在 `E:\CTStudio-Dev\config\hardware.json`，证书和私钥保持仓库外；部署到 `E:\CTStudio-Dev\apps\CTStudio-OPC`，桌面入口 `CTStudio 运动调试.lnk`。

最终 Debug／Release 完整构建成功（`out/local/motion-rework-debug-build.log`、`motion-rework-release-final-build.log`）；Release 安装成功，安装目录主程序 SHA256 与构建产物一致。已实际启动安装版并连接读取：PLC 在线、门关闭／急停释放／联锁满足、TR 单圈显示 301.84°，其余位置与只读工具一致；更多菜单、模式区和固定停止按钮与软件主题一致。顶部仍显示其他联锁未验证；保留操作员身份，未登录提权或按下运动／停止／复位／同步按钮。程序留在在线监视界面。

仓库链接／翻译／凭据模式／生成物边界检查及 `git diff --check` 通过；没有提交或推送 Git。预先备份的源码在忽略目录 `out/local/motion-before-rework-20261217.zip`。

SZ/DZ 因 V1/V2 隔离反馈不满足继续阻止；没有以本轮测试扩大现场功能的验收范围。2026-12-16 的 TX 低速 2 mm 往返仅见[历史验收](OPCUA_MOTION_ACCEPTANCE_2026-12-16.md)，不作为本轮 25 单位速度的实机结论。
