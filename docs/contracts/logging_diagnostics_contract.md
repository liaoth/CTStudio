# 全链路日志、可观测性与离线诊断包契约（永久必读）

> 目标：任何现场异常、功能失败、硬件断线、性能退化或崩溃，均可通过导出的**离线诊断包（ZIP）**在无现场环境、无原始涉密图像的前提下完成根因定位。  
> 核心代码：`include/workbench/Logging.h`、`src/diagnostics/CrashHandler.{h,cpp}`、`src/diagnostics/DiagnosticRegistry.{h,cpp}`、`src/diagnostics/StandardDiagnosticProviders.{h,cpp}`。

---

## 1. 统一日志入口与分类命名空间

1. **唯一日志接口**：所有 C++ 代码统一使用 `ct::logging::trace/debug/info/warn/error/critical`（底层经 `workbench::logging` + `spdlog` 线程安全轮转落盘至 `<AppLocalData>/logs/CTStudio.log`）；禁止用 `std::cout` / `printf` / 裸 `qDebug()` 替代正式业务日志。
2. **标准 `category` 命名空间**（小写点分格式，便于按模块检索与过滤）：

| 命名空间前缀 | 覆盖范围 |
|---|---|
| `app.*` | 启动参数、版本/环境检测、主窗口初始化、安全退出序列、崩溃处理器安装 |
| `ui.*` | 关键窗口打开/关闭、主题/语言/DPI 切换、未保存预审、长任务交互阻塞告警 |
| `device.*` | 双源（`s300`/`s600`）、双探测器（`d4343`/`dline`）、准直器/滤片轮连接、断线、重试、参数下发与遥测过期 |
| `motion.*` | OPC-UA PLC 连接/会话续期、十轴运动指令、点动、SZ/DZ 同步、限位与超时 |
| `safety.*` | 门禁/急停/联锁状态变化、进入与解除 `FaultLocked`、`emergencyStopAll()` 全链路 |
| `acq.*` | 扫描预检、采集开始/暂停/恢复/完成/中止、ROI 裁剪与几何修正、AEOS 寻优阶段、异步保存队列 |
| `storage.*` | `<projectRoot>/ctstudio.db` SQLite 打开/迁移/失败降级、配方版本审批、运行归档与恢复 |
| `io.*` / `processing.*` / `batch.*` / `cuda.*` | 图像编解码失败、算法执行异常、批处理启停/资源预算/错误跳过、CUDA 显存不足回退 CPU 及原因 |
| `settings.*` | 设置加载、范围钳位、保存变更（记录变更键与脱敏后摘要）、目录校验降级决策 |
| `security.*` | 登录/登出、角色切换、会话自动锁定、RBAC 拒绝、启动默认角色应用 |
| `plugin.*` | 纯 C ABI 插件扫描、白名单/SHA-256 校验、加载成功/拒绝/运行时故障隔离 |
| `diagnostics.*` | 诊断包导出开始/包含条目/失败原因、崩溃转储清理 |

---

## 2. 日志级别语义与强制埋点事件

### 2.1 级别定义
- `Trace` / `Debug`：高频帧级/轮询细节、算法中间参数、缓存命中（默认运行期不刷屏，排障时可放开）。
- `Info`：**所有用户可感知的状态跃迁与生命周期起止**（启动、退出、连断、采集/批处理/寻优开始与结果、设置保存、登录/角色变更、诊断包导出）。
- `Warn`：**可恢复异常与降级决策**（GPU 显存不足回退 CPU、历史失效目录跳过阻断、配置值越界被钳位、单文件损坏跳过、重连重试、遥测短暂过期）。
- `Error`：**功能失败或操作被拒绝**（I/O 读写失败、设备命令失败、SQLite 校验/写入失败、插件加载失败、RBAC 拒绝）。
- `Critical`：**安全与不可恢复故障**（急停触发、联锁破坏进入 `FaultLocked`、数据一致性破坏、未捕获异常/致命初始化失败）。

### 2.2 强制埋点契约（新增功能必须自检）
每新增一个功能、命令、硬件适配器、算法或后台任务，**必须**至少记录：
1. **入口上下文**：关键非敏感参数、目标模式/后端（CPU/CUDA/Sim/Real）、关联 `runId` / `jobId` / `commandId`。
2. **状态跃迁与降级原因**：例如为何回退 CPU、为何跳过某文件、为何拒绝出束或拦截扫描。
3. **结果与耗时**：成功/失败/取消态、总耗时（ms）、处理计数、精确错误码与底层系统错误信息（`errno` / `GetLastError` / `QSqlError` / SDK error code）。

---

## 3. 严禁泄露与脱敏红线（Security & Privacy）

日志与离线诊断包**绝对禁止**包含：
- 任何密码明文、密码哈希、PIN、API Key、Bearer/GitHub/Telegram Token、私钥内容；
- `users.json`（及 `users.json.*` 备份）；
- 原始 X 射线/CT 图像像素数据（`.tif`/`.tiff`/`.raw`/`.dcm`/`.nii`/`.nii.gz`/`.png`/`.jpg` 等）；
- 未脱敏的用户主目录绝对路径（必须统一替换为 `<USER_HOME>`）。

所有诊断文本与附加条目在写入 ZIP 前**必须**经过 `ct::diag::redactSensitiveText(...)` 统一脱敏，并由 `ct::diag::sanitizeDiagnosticEntryName(...)` 阻断路径穿越（`..` / 绝对路径）与禁止文件名。

注册提供者和调用方附件共用同一入口。只接收启用脱敏的 UTF-8 JSON、TXT 和 LOG，不接收 NUL 字节或无效 JSON。textRedaction=false 会拒绝附件。JSON 按对象和数组递归处理，敏感键的值整体替换，消息文本同时过滤授权头。标准日志和 Windows 崩溃转储由各自的受限入口收集。

---

## 4. 可插拔离线诊断包架构（`DiagnosticRegistry`）

1. **禁止往 `SettingsDialog.cpp` 硬塞诊断拼接代码**：新增子系统（例如 `S600`、`DLINE`、新扫描模式、新批处理引擎）必须通过 `ct::diag::DiagnosticRegistry::instance().registerProvider(...)`（推荐配合 RAII `ScopedDiagnosticProvider`）注册自己的诊断快照提供者。
2. **异常隔离**：单个 `DiagnosticProvider` 抛异常或超时失败不得阻断诊断包导出，必须在诊断包内记录该提供者的错误条目以便排障。
3. **标准诊断包 ZIP 目录结构**：

| 压缩包条目 | 来源 | 核心排障内容 |
|---|---|---|
| `system-info.json` | `CrashHandler` + 环境采集 | 导出时间（UTC）、应用版本、Qt 版本、OS、CPU 架构/逻辑核数、界面主题/语言/DPI 缩放、运行时基础状态 |
| `settings-snapshot.json` | `settings` Provider | 脱敏后的 `AppSettings` 全部 5 大领域配置（外观/工作区/文件与图像/处理/计量）及关键开关 |
| `runtime-state.json` | `runtime` Provider | 活动设备组合、系统状态、双源/双探测器连接与就绪快照、OPC-UA PLC 与安全联锁状态、保存队列计数 |
| `storage-health.json` | `storage` Provider | 项目根目录（脱敏）、`ctstudio.db` SQLite Schema 版本/WAL/文件大小、配方模板数/批准版本数/队列数/运行索引数、磁盘可用空间 |
| `plugins-inventory.json` | `plugins` Provider | 已扫描目录（脱敏）、每个纯 C ABI 插件的 ID/版本/状态/失败原因、是否需要重启 |
| `gpu-cuda-info.json` | `gpu` Provider | CUDA 加速可用状态、GPU 型号、计算能力、总显存/可用显存与批处理显存预算 |
| `batch-summary.json` | `batch` Provider | 最近一次批处理任务输入数、输出格式、后端、成功/跳过/失败计数、耗时与脱敏错误摘要 |
| `alarms-and-audit.json` | `AlarmAuditService` | 最近告警与脱敏审计流水 |
| `logs/CTStudio.log*.txt` | 日志目录 | 全部脱敏后的轮转运行日志 |
| `crashes/manifest.json` + `crashes/*.dmp` | 崩溃转储目录 | 最近最多 5 份 Windows Minidump 及清单 |

4. **测试要求**：每次新增诊断提供者或变更脱敏规则，必须在回归测试中验证：ZIP 可正常解析、目标条目存在且为合法 JSON、敏感字段与路径已被脱敏、禁止文件被排除。
