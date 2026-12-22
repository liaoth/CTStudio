# 可靠性、安全、持久化、并发与扩展契约（永久必读）

> 目标：补齐除 UI、日志/诊断、设置与说明书之外的底层系统工程红线，确保 CTStudio 在工业现场、多线程高吞吐及长期多人/多 Agent 演进中保持可预测、可恢复与零静默退化。  
> 配合文档：[ARCHITECTURE_GUARDRAILS.md](../ARCHITECTURE_GUARDRAILS.md)、[execution_contract.md](execution_contract.md)、[BUILD_AND_RELEASE.md](../BUILD_AND_RELEASE.md)。

---

## 1. 错误处理、失败语义与硬件安全铁律

1. **Fail-Closed（故障向安全侧失效）**：
   - 任何安全联锁不确定、PLC 遥测过期、硬件通信异常、数据库损坏、配方版本不受支持或权限不足时，**必须拒绝执行并明确报错**，严禁默认放行或静默降级为成功。
2. **严禁静默模拟伪装真机**：
   - 缺少厂商 SDK、COM 注册、协议或现场确认条件时，统一返回 `Unavailable` / `CapabilityUnsupported` 并在 UI 与日志中明确告知原因。
3. **分层错误表达**：
   - 底层服务返回结构化错误（错误码 + 机器可诊断上下文 + 底层系统/SDK 错误），不得吞掉异常或只返回裸 `bool false`；
   - UI 层向操作员展示可行动的中文/英文双语提示，同时将完整上下文写入对应 `category` 的 `Error`/`Warn` 日志。
4. **硬件安全与急停零退化**：
   - 任何修改不得削弱 `FaultLocked` 锁存、`emergencyStopAll()` 急停响应与异常隔离、`AppShutdownCoordinator` 安全退出序列、出束前联锁与校准门控；
   - 真实设备联调前所有自动化测试与开发验证默认在模拟环境下进行，禁止自动连接真实硬件、修改 COM 注册或触发出束。

---

## 2. 数据持久化、Schema 版本化与原子写入契约

1. **全部持久化格式必须显式版本化**：
   - SQLite 数据库（`<projectRoot>/ctstudio.db`，WAL 模式）使用 `schema_version` / `PRAGMA user_version` 管理升级；遇到**高于当前程序支持的版本**或损坏数据库时必须 Fail-Closed 拒绝覆盖写入，并提示用户升级或修复。
   - 所有 JSON 配置文件、配方、预设、批处理方案、运行清单均须携带 `schemaVersion` 字段，新增字段保持向后兼容并提供安全默认值。
2. **原子写入与用户数据零破坏**：
   - 单文件保存（图像导出、设置、配方 JSON、诊断 ZIP、报告）一律使用“写入临时文件（如 `QSaveFile` / `.tmp`）→ 校验完整性 → 原子替换”，防止写入中途断电或崩溃产生半截损坏文件。
   - 加载损坏文件前，**禁止先清空当前内存中有效的用户状态**；确认新状态合法后再原子切换。
   - 批量处理与测试验证严禁覆盖用户原始扫描目录（默认输出到独立结果目录）。
3. **双层存储自包含铁律**：
   - `<projectRoot>/ctstudio.db` 负责快速检索、配方库与审批版本管理；
   - 每次扫描的 `<projectRoot>/runs/<runId>/` 目录必须持续保持完全自包含（含冻结 `recipe.json`、`geometry.json`、`manifest.json` 与分块原始数据），单独拷贝至外部重建工作站（如 VG）仍可独立消费。

---

## 3. 并发、线程归属、取消与资源预算契约

1. **线程归属清晰**：
   - `QWidget` 及其子类严格仅在 Qt UI 主线程访问；后台工作线程禁止直接操作控件，统一通过 `Qt::QueuedConnection` 或 `QMetaObject::invokeMethod` + `QPointer` 守卫回传结果。
   - UI 主线程单次连续阻塞目标 `≤100 ms`（大型目录扫描、解码、统计、算法、设备 I/O 均须异步化）。
2. **单飞防重入、取消与安全收束**：
   - 所有长耗时异步操作必须支持取消（`std::atomic<bool>` / 任务令牌）、过期结果丢弃（世代版本号防旧结果覆盖新视图）与窗口/程序关闭时的有序收束；
   - 回调/锁边界严禁持有内部互斥锁期间直接调用外部用户回调导致死锁，回调内部异常必须隔离防止 `broken_promise` 或主流程崩溃。
3. **显式资源预算与精度优先的 GPU 加速**：
   - 批处理与多线程引擎必须遵守显式 CPU 线程预算、防 OpenCV/ITK 内部线程叠加过订阅、受限内存队列与 GPU 显存预算；
   - **严禁为提速自动降位深、降分辨率、减迭代或默认启用有损/FP16 近似**；任何 CUDA 算子必须先通过对应 CPU 参考精度验证再纳入自动调度，显存不足或设备不可用时记录 `cuda.*` Warn 日志并无损回退 CPU。

---

## 4. 领域扩展与纯 C ABI 插件契约

1. **横向扩展禁止复制粘帖**：
   - 新增硬件（如 `S600`、`DLINE`）：独立设备库不得反向依赖 `src/`，通过适配器映射至 `ct::acq` 接口，并注册至 `DeviceManager` 与 `DiagnosticRegistry`；
   - 新增 CT 扫描模式：扩展 `ScanRecipeTypes.h` 与独立扫描 Runner，面阵模式统一走公共 `AreaScanRoi` 与 `DetectorImageMap` 几何修正管线；
   - 新增图像算法：复用 `FilterAlgorithmHelpers.h` 注册到 `ImageFilterRegistry`，同步覆盖批处理引擎与 `CtDynamic` 双语词条；
   - 新增图像格式编解码：在 `src/io/` 新增独立按格式命名的 `.cpp` 文件并注册至 `ImageCodecRegistry`，完整保留 9 种工业灰度原生类型与有效位数。
2. **纯 C ABI 插件隔离**：
   - 运行时插件仅属于 CTStudio 业务层（`include/ctstudio_plugin_abi/` + `src/plugins/`），绝不引入 `WorkbenchKit`；
   - ABI 结构体必须包含版本号与 `struct_size` 以维持向后兼容；插件加载受 RBAC（`ManagePlugins`）、白名单/SHA-256 与异常隔离保护，单个插件故障不得拖垮主程序。

---

## 5. 变更交付准入清单（Definition of Done）

所有 PR 在请求审阅前，必须逐项完成以下硬核对：
- [ ] **架构与分层**：遵守 `ARCHITECTURE_GUARDRAILS.md`（无 3D 重建、无 Widget 层零 `QWidget`、`WorkbenchKit` 零 `ct::` 泄漏、无超标巨石新文件）。
- [ ] **UI / i18n / 样式**：零内联 `setStyleSheet`、零裸中文、零按钮/页签单 `&`、四主题/高 DPI/双语实机截图验证（涉及 UI 时）。
- [ ] **日志与诊断**：新增关键流程已按 `logging_diagnostics_contract.md` 埋点，新增子系统已注册 `DiagnosticProvider` 且严格脱敏。
- [ ] **设置与说明书**：新增配置遵守 `settings_extension_contract.md`；用户可见功能/参数/控件已同步写入 `ctstudio_user_manual_zh_CN.html`。
- [ ] **登记与验证**：同步更新 `docs/contracts/{interface,dependency,test}_registry.md` 与 `docs/PROJECT_STATUS.md`；通过 `python tools/check-repository.py`、`git diff --check`、Release 编译与适用 CTest 回归。
