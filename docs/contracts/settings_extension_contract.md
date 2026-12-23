# 设置与配置零膨胀扩展契约（永久必读）

> 目标：确保后续持续新增硬件配置、扫描工艺参数、图像/批处理选项或用户偏好时，不会让 `AppSettings` 与 `SettingsDialog` 再度膨胀为数千行巨石文件。  
> 核心代码：`src/AppSettingsTypes.h`、`src/AppSettings.{h,cpp}`、`src/ui/dialogs/SettingsDialogInternal.h`、`src/ui/dialogs/SettingsDialog.cpp`、`src/ui/dialogs/Settings*Pages.cpp`、`src/ui/dialogs/DetectorImagePage.{h,cpp}`。

---

## 1. 数据归属分流铁律（防止 `AppSettings` 无限膨胀）

新增配置项前，必须先判断其归属层，严禁“一律往 `AppSettings.h` 塞 getter/setter”：

| 配置类型 | 唯一合法落点 | 示例 |
|---|---|---|
| **跨模块全局应用偏好**（属于现有 5 大领域之一） | 放入 `src/AppSettingsTypes.h` 对应领域 struct（`AppearanceSettings` / `WorkspaceSettings` / `FileAndImageSettings` / `ProcessingSettings` / `MetrologySettings`），由 `AppSettings` 的领域快照接口读写 | 主题、语言、默认导出格式、自动窗宽百分位、默认像素标定 |
| **单一模块/弹窗/工具的局部配置** | 直接通过 `workbench::SettingsStore`（`moduleId` + `key` 命名空间）读写，不进入全局 `AppSettings` | 某新插件专用选项、单工具窗口记忆状态 |
| **工艺配方 / 审批版本 / 扫描历史 / 多工位队列** | 写入 `<projectRoot>/ctstudio.db`（SQLite WAL，`RecipeRepository` / `RunIndexStore`），严禁写入 `QSettings` | CT 扫描配方、ROI 预设、前置定位点表 |
| **现场硬件部署连接参数** | 写入 `<projectRoot>/hardware.json`（由 `HardwareConfig` 加载），与用户界面偏好隔离 | PLC IP、S300 ProgID、Varex SDK 目录 |

---

## 2. 新增设置页的唯一标准接入方式（防止 `SettingsDialog` 膨胀）

1. **禁止向 `SettingsDialog.cpp` 堆砌页面控件**：`SettingsDialog.cpp` 仅负责窗口壳层、导航树、搜索过滤、统一保存/取消/应用/重置调度。
2. **独立页类模式**：新增设置分类必须参照 `DetectorImagePage`（`src/ui/dialogs/DetectorImagePage.{h,cpp}`）在 `src/ui/dialogs/` 下创建独立的 `*SettingsPage.{h,cpp}` 类（单文件 `≤600 LOC`），对外仅暴露统一生命周期方法：
   - `loadFromSettings()` / 构造时加载；
   - `validateBeforeSave(QString *error)`（如适用）；
   - `applyToSettings()`；
   - `resetToDefaults()`；
   - `dirty()` / 变更信号（可选）。
3. **复用共享页面构造器**：在 `SettingsDialogInternal.h` 中复用统一的卡片（`CardBuilder`）、行布局与目录选择器，保证 15+ 个设置页间距、标题层级与控件高度完全一致。
4. **搜索与按钮防误触**：
   - 每个设置页的标题、分组与关键字必须纳入侧栏搜索索引；
   - 页内所有按钮（浏览、测试、重置、打开子窗口）必须显式 `setAutoDefault(false)`，避免抢占底部“保存设置”主按钮。

---

## 3. 路径与目录类设置的分级非阻断校验契约

任何目录/路径型设置（如打开目录、导出目录、校准目录、未来新增的插件/归档目录）**必须**遵守已在 PR 4 确立的**方案 1 分级非阻断策略**：
1. **实时非阻断提示**：输入或加载时若目录不存在，仅对输入框设置 `validationState="error"` 红框与悬停说明，**禁止**弹窗打断输入。
2. **未改动历史失效目录不阻断保存**：用户修改其他设置后点击“保存设置 / 应用”时，对于**本次未手动改动**的既有失效目录（例如离线外接盘路径），静默保留原值并正常保存其余设置，绝不弹窗阻断。
3. **本次主动输入的不存在路径给出明确三选一**：
   - **创建并保存**（尝试 `QDir().mkpath(...)`；若创建失败，二次提示允许“仍保存路径”或“取消”）；
   - **仍保存路径**（允许提前录入暂未挂载的盘符/网络路径）；
   - **取消**（返回修改）。

---

## 4. 健壮性、生效语义、诊断与测试要求

每新增一个设置项，交付时必须同时确认：
1. **安全默认值与范围钳位**：读取持久化配置时必须校验范围并安全钳位到合法区间，配置文件损坏或缺失字段时回退安全默认值并记录 `settings.*` Warn 日志。
2. **明确生效时机**：优先热生效（发射信号刷新相关模块）；若必须重启生效（如部分插件开关/渲染后端），必须在设置项旁明确提示“重启后生效”，并在使用说明书中标明。
3. **纳入诊断快照与日志**：保存变更时记录 `settings.*` 级别 `Info` 日志（仅记录非敏感键名与脱敏值）；属于 `AppSettings` 领域 struct 的字段必须同步输出至 `settings-snapshot.json`（见 [logging_diagnostics_contract.md](logging_diagnostics_contract.md)）。
4. **双语与测试**：新增文案走 `ct::i18n::tr(...)` 并补齐中英文 `.ts`；至少补充 1 项自动化用例覆盖默认值、修改保存、重启重载与非法值钳位。

### 目录异步行为

输入防抖后在独立的三线程池中查询，结果仅对当前输入版本有效。保存时先跳过空值及未改动路径。检查期间禁用重复保存，修改路径或关闭对话框使本次请求失效。创建目录、准备新采集根目录也应在后台执行，采集目录准备失败时不得提交设置。
