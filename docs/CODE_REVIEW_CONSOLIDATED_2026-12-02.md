# CTStudio 代码审查问题汇总

整理日期：2026-12-02。覆盖本次对话中的代码提交审查、快捷键专项与完整快捷键触发矩阵；原始审查共 **12 项去重问题：2 项 P1、10 项 P2**。后续独立复审在 I09 实时预览修复中新增两项 P2，作为 I09a/I09b 在文末单独追踪。

## 审查范围与状态口径

- 第一轮代码基线：`1075b77c9a6d9dbd0ed71074efe8fbd7e519522c`，CPU 图像管线与处理工作台整合。
- 第二轮代码基线：`2a1d259e7aadd8a8d12735530db06c2ea375e5f6` 相对父提交 `fb4972a2` 的差异，包含 TIFF、RAW、工作台交互、统一任务进度、设置与快捷键。
- `fb4972a2` 是交付记录文档提交，本身没有产品代码变更。
- 初次汇总时仅见 I01、I03、I04 的未提交实现，其余 9 项尚无针对性修复；原始复现和当时的待验状态保留为历史证据。
- 后续完成首轮修复验证；独立复审又发现 I09 实时预览的两项 P2 问题。当前状态以文末“实时预览补充复审与修复”及对应测试证据为准，不能用首轮设置初始化测试替代预览行为验收。
- 以下源文件定位说明的是审查基线中的路径和函数；工作区继续修改后行号可能移动。

## 去重问题清单

| 编号 | 级别 | 问题与影响 | 发现基线 | 当前状态（工作区已修复并复验，待提交） |
| --- | --- | --- | --- | --- |
| I01 | P1 | 旧异步保存回调污染换图后文档的输出与恢复路径 | 1075b77c | 已修复并复验通过（Release + Debug） |
| I02 | P1 | 损坏 TIFF 元数据偏移回绕，打开文件可触发访问冲突 | 2a1d259e | 已修复并复验通过（含隔离子进程退出码 0） |
| I03 | P2 | 调窗后立即导出可能使用旧显示缓存 | 1075b77c | 已修复并复验通过（含 PNG/TIFF/反相/Gamma） |
| I04 | P2 | 奇数尺寸 FFT 频谱移位错误，影响交互陷波选点 | 1075b77c | 已修复并复验通过（含 15×15/15×16/16×15/1×15 陷波） |
| I05 | P2 | TIFF 灰度极性与方向标签被忽略，图像解释错误 | 2a1d259e | 已修复并复验通过（8/16 位大小端与方向 1–8 对齐 Qt） |
| I06 | P2 | 未标定测量被换算成虚假的 µm 数值 | 2a1d259e | 已修复并复验通过（画布/列表/CSV 统一保持 px） |
| I07 | P2 | 关闭运行滤波的文档后，全局任务进度残留 | 2a1d259e | 已修复并复验通过（关闭/销毁立即清零） |
| I08 | P2 | 实时冻结快照的取消回调指向原实时窗口 | 2a1d259e | 已修复并复验通过（绑定 JobHandle 且不可中断算子拒绝提交） |
| I09 | P2 | 多项新增处理设置只保存配置，没有业务消费路径 | 2a1d259e | 配置消费已修复；追加 I09a/I09b 已修复并通过本轮 Release 回归（见文末；不套用首轮 Debug 结果） |
| I10 | P2 | 命令快捷键依赖 Ribbon 页可见性及窗口作用域 | 2a1d259e 专项与完整矩阵 | 已修复并复验通过（8 页 + 浮动面板/浮动图像全矩阵） |
| I11 | P2 | 快捷键冲突表遗漏搜索键，冲突配置仍可保存 | 2a1d259e | 已修复并复验通过（纳入 Ctrl+K、前缀检测、阻断保存与加载清洗） |
| I12 | P2 | 声明保留的 Ctrl+S 仍可编辑、清空并保存 | 2a1d259e | 已修复并复验通过（锁定控件/规则层拒绝/配置清洗） |

I05 将同一 TIFF 快速读取路径的灰度极性和方向问题合并。I10 将跨 Ribbon 页、浮动工具面板、浮动图像窗口和设备键的作用域问题合并。I11 将未登记组合键遗漏与已提示冲突仍可保存合并，避免重复计数。

## 数据完整性与图像解释

### I01 P1 旧保存回调污染换图后的文档

- 定位：[ImageWindow.cpp](../src/ui/windows/ImageWindow.cpp) 的 `saveWorkingLosslessAsync()`；[ImageDocument.cpp](../src/imaging/ImageDocument.cpp) 的 `markSavedToFile()`。
- 触发：保存图像 A 期间，在同一窗口打开 B；旧保存回调仍对当前 `document_` 更新保存状态。窗口对象及文档实例没有因换图而更换，单靠存活检查不足以隔离来源。
- 复现：换图后 B 原本不脏；A 保存完成后，B 被标为脏，`originalSourcePath` 仍是 B，而 `sourceDescriptor.path` 错误指向 A 的派生文件。后续布局恢复将加载错误图像。
- 修复方向：引入独立来源代次，并在保存回调中核对；区分普通像素编辑与加载/替换图像。旧版本文件可以完成写盘，但不能污染新来源的保存状态。
- 初次汇总的待验差异（历史）：工作区新增 `sourceEpoch()` 与保存代次校验，并加入 `P1_SaveCallbackRejectsStaleSourceEpochAfterImageReplacement`；当时待独立复验换图、普通并发编辑及旧文件写盘后的恢复路径，后续结果见首轮修复记录。

### I02 P1 TIFF 元数据偏移回绕导致崩溃

- 定位：[CtImageCodec.cpp](../src/io/CtImageCodec.cpp) 的 `tryLoadBaselineOrFloatTiff()`，尤其 `ImageDescription` 的 `off + count` 检查；同类分辨率元数据偏移检查也需审查。
- 原因：`off`、`count` 使用 32 位无符号加法，可能在与文件长度比较前回绕，再使用越界指针构造数据。
- 复现：152 字节 TIFF，描述标签偏移为 `0xfffffff0`、长度为 32；新版本子进程退出码稳定为 `0xC0000005`。加载 Qt TIFF 插件后的父版本能够正常返回且未崩溃。
- 修复方向：以受检的宽类型处理偏移和长度，先检查 `off <= size`，再检查 `count <= size - off`；对所有元数据块、IFD 和条带统一边界验证。损坏输入须明确失败。
- 必补验证：正常元数据、截断、超大偏移、整数边界及无效有理数偏移；使用隔离子进程确认坏文件不会使应用崩溃。

### I03 P2 显示图导出可能使用过期映射

- 定位：[ImageWindow.cpp](../src/ui/windows/ImageWindow.cpp) 的 `saveImageToPath()`；[ImageCanvas.cpp](../src/ui/components/ImageCanvas.cpp) 的显示缓存状态。
- 触发：大图调窗异步计算尚未完成时立即导出。像素缓冲 ID 不变，但窗宽、窗位、Gamma 或反相已经变化，旧缓存仅凭缓冲 ID 被接受。
- 复现：阻塞分析通道后，将窗位改为 9000、窗宽改为 500；导出像素仍为 128，而当前参数的正确结果为 0。
- 修复方向：缓存同时记录像素版本与显示映射版本；缓存过期时按捕获的当前参数生成导出图，并拒绝迟到映射回写。
- 初次汇总的待验差异（历史）：工作区新增显示映射版本与 `isDisplayMappingCurrent()`，并加入 `P2_ExportDisplayedImageChecksDisplayMappingVersionWhenAnalysisBlocked`；当时待复验 PNG/TIFF、反相/Gamma、原图对比及迟到回调，后续结果见首轮修复记录。

### I04 P2 奇数尺寸 FFT 频谱移位遗漏末行末列

- 定位：[FrequencyAndMultiImage.cpp](../src/processing/FrequencyAndMultiImage.cpp) 的 `fftShift()`。
- 原因：四个相同大小的象限无法完整覆盖奇数尺寸，末行或末列停留在错误位置；最优 DFT 尺寸也可能是奇数。
- 复现：15×15 正弦输入，负频率峰应位于 `(6,7)`，实际出现在 `(14,0)`。用户按亮斑点选陷波时会选到错误频率。
- 修复方向：实现覆盖完整矩阵的二维循环移位，并保持频谱展示坐标与实际陷波坐标一致。
- 初次汇总的待验差异（历史）：工作区已替换为完整移位实现，并加入 `P2_FftShiftCoversOddDimensionsAndExactSymmetricPeaks`；当时待复验奇/偶宽高、单行/单列、峰值位置及陷波效果，后续结果见首轮修复记录。

### I05 P2 TIFF 灰度极性和方向解释错误

- 定位：[CtImageCodec.cpp](../src/io/CtImageCodec.cpp) 的 `tryLoadBaselineOrFloatTiff()` 及 `loadCtImageFile()` 快速返回路径。
- 原因：新增 8/16 位快速读取接受单通道无压缩 TIFF，却忽略 `PhotometricInterpretation` 与 `Orientation`，并在返回成功后跳过原 Qt 读取路径。
- 复现：WhiteIsZero 文件首像素，父版本及 Qt 结果为 255，新版本为 0；方向标签为 6 的文件，父版本及 Qt 得到 3×2，新版本仍为 2×3，首像素也不匹配。
- 修复方向：正确解释极性与方向，或者将不支持的组合交给能够处理这些标签的读取器；同步核对坐标、尺寸、像素和显示元数据。
- 必补验证：BlackIsZero/WhiteIsZero、方向 1–8、8/16 位及大小端。Qt 方向处理契约见 [Qt 6.11 QImageReader](https://doc.qt.io/qt-6.11/qimagereader.html#setAutoTransform)。

### I06 P2 未标定测量被显示为物理长度

- 定位：[ImageCanvas.cpp](../src/ui/components/ImageCanvas.cpp) 的 `formatMeasurementCallout()` / `fmtLen()`。
- 原因：选择 µm 单位时，缺失的 `pixelSpacingMm` 被替换为 1.0，等同于虚构 `1 mm/px`。
- 复现：标定值为 0、长度为 10 px 的测量，在 Windows 实际渲染中显示为 `10000.00 µm`。
- 修复方向：未标定时保留像素单位或明确提示未标定；长度和面积采用一致的标定可用性判断，不能假设物理比例。
- 必补验证：标定缺失、有效标定、单位切换、各测量类型，以及画布/列表/导出结果的一致性。

## 任务与设置

### I07 P2 文档关闭后全局任务进度不收束

- 定位：[ImageToolDialogs.cpp](../src/ui/dialogs/ImageToolDialogs.cpp) 的任务开始/完成回调；[ImageWindow.cpp](../src/ui/windows/ImageWindow.cpp) 的析构；[ImageProcessingRuntime.cpp](../src/imaging/ImageProcessingRuntime.cpp) 的注销逻辑。
- 原因：`finishTask()` 依赖图像任务完成回调，但文档销毁后运行期会抑制该回调，全局任务仍保留。
- 复现：`closed=1 destroyed=1 runtimeIdle=1 remainingTasks=1`。
- 修复方向：全局任务采用独立且只结束一次的生命周期；文档销毁、取消、替换、提交失败和应用退出均应收束。检查其他通过文档回调结束的进度条目。
- 必补验证：关闭运行/排队任务的文档、多文档、取消与任务替换；最终后台空闲且全局任务数归零。

### I08 P2 实时冻结快照取消对象错误

- 定位：[ImageToolDialogs.cpp](../src/ui/dialogs/ImageToolDialogs.cpp) 的 `runCurrentAlgorithm()`；FFT/校准同类取消回调也需检查。
- 原因：统一取消回调捕获原实时窗口，`applyFilterAsync()` 却将离线操作转发到新冻结快照，取消没有作用于实际任务。
- 复现：`activeIsSnapshot=1 snapshotBusy=1 cancellationSeen=0`。
- 修复方向：取消绑定实际 `JobHandle` 或解析后的执行目标，避免依赖提交前窗口或提交后当前活动窗口。
- 必补验证：实时流触发快照后取消、切换活动窗口后取消、目标关闭、不可中断算子的取消后拒绝提交。

### I09 P2 新增处理设置没有业务消费路径

- 定位：[SettingsDialog.cpp](../src/ui/dialogs/SettingsDialog.cpp)、[AppSettings.cpp](../src/AppSettings.cpp)，以及相应图像和工作台组件。
- 涉及配置：默认 Gamma、直方图分箱、算法参数实时预览、FFT 对数尺度默认值、多图配准默认变换。
- 复现：设置 Gamma=2.2 后新图仍为 1.0；设置默认仿射模型后，新建配准面板仍选择刚体。上述配置在基线中仅由设置页与 AppSettings 读写。
- 修复方向：接入实际组件的初始化/应用路径，并明确即时生效与下次打开生效的范围。
- 必补验证：每项配置保存后实际影响行为，重新打开组件/重启后的行为正确，取消设置不会应用修改。

## 快捷键

### I10 P2 跨页与浮窗快捷键作用域错误

- 定位：[CtModules.cpp](../src/CtModules.cpp) 的命令绑定；[WorkbenchShell.cpp](../workbench/widgets/WorkbenchShell.cpp) 的 `addCommand()` / `showPanel()` 及浮窗命令关联。
- 完整矩阵：39 个绑定 × 8 个主窗口页面，加两类浮窗各 39 个场景，共 390 个按键场景。
- 主窗口中只有 `Ctrl+N`、`Ctrl+O`、`Ctrl+S`、`Ctrl+K` 的命令跨页触发；`Esc` 由画布自身逻辑兜底；其他 34 个仅在所属 Ribbon 页触发。
- 浮动工具面板获得焦点时，39 个绑定均不触发；浮动图像中只有画布自身处理的 `Esc` 生效。所有浮窗场景都核对了实际活动窗口。
- 新浮动面板的回归对照：原 `Qt::Tool` 窗口能触发 `Ctrl+N`，新 ADS 浮动工具窗口不能触发。
- 完整矩阵还确认 `F9`、`Shift+F9`、`F12` 仅在“设备”页触发，浮窗中不触发。设备键的注册/作用域限制在父版本已存在，是本轮扩大验证确认的既有风险，不另算本提交新增缺陷。尤其应优先处理“紧急关束”快捷入口的可达性。
- 修复方向：统一将共享命令关联到工作台各顶层窗口，使快捷键不依赖当前 Ribbon 页的可见控件；保留输入控件优先级、权限及设备业务门禁。
- 必补验证：完整触发矩阵、自定义组合键、禁用状态、输入框、快捷键编辑器、模态设置框及浮窗往返。

### I11 P2 冲突处理不完整

- 定位：[SettingsDialog.cpp](../src/ui/dialogs/SettingsDialog.cpp) 的 `populateShortcutsTable()` / `saveToSettings()`；[WorkbenchShell.cpp](../workbench/widgets/WorkbenchShell.cpp) 的独立搜索 `QShortcut`。
- 搜索用 `Ctrl+K` 未纳入命令冲突表。通过设置页将“新建”改为它时无冲突提示，保存后搜索和新建都不触发，实际收到歧义事件。
- 已登记命令的重复组合键虽有警告，仍可保存。在两个命令都可用的页面中，将“适应窗口”与“新建”同时绑定 `Ctrl+N`，两者均不触发。
- 修复方向：统一登记生效作用域内的命令和独立快捷键，在保存/加载配置时处理冲突；不能只依赖页面警告。
- 必补验证：Ctrl+K、普通重复键、组合键前缀、清空、恢复默认、自定义覆盖加载以及不同作用域。

### I12 P2 Ctrl+S 保留契约没有实现

- 定位：[SettingsDialog.cpp](../src/ui/dialogs/SettingsDialog.cpp) 的快捷键页编辑器、清空按钮和保存路径。
- 页面声明“保留 Ctrl+S 保存布局”，但“保存布局”仍使用普通可编辑字段且可以清空；保存后绑定消失。
- 修复方向：落实保留键约束，覆盖编辑、清空、保存与配置加载；限制应在应用规则层统一执行。
- 必补验证：保留键不可被清空或非法覆盖，其他命令不能抢占；恢复默认和旧配置加载行为一致。

## 原提交已绑定快捷键的实测范围（修复前）

以下斜杠字母共用前面的修饰键。矩阵统一启用命令并断开业务槽，以计数器验证按键到命令的可达性；这不是业务权限、扫描流程或真实设备功能验收。设备为显式模拟配置，没有执行硬件动作。

| 快捷键 | 主窗口可触发页面 |
| --- | --- |
| Ctrl+N、Ctrl+O、Ctrl+S、Ctrl+K | 全部 8 页 |
| Ctrl+Shift+O、Ctrl+Shift+S、Ctrl+W、Ctrl+Q | 文件 |
| Ctrl+0、Ctrl+1、Ctrl+=、Ctrl+-、Ctrl+Alt+X、F11 | 图像 |
| Ctrl+Alt+D/W/A/I/B/C、Ctrl+Z、Ctrl+Y | 图像增强与校准 |
| Ctrl+Alt+F | 高级复原与融合 |
| Ctrl+Alt+L/P/N/E/R/G/K/M | 测量工具 |
| Ctrl+Tab、Ctrl+Shift+R | 工作区 |
| F5、F9、Shift+F9、F12 | 设备 |
| Ctrl+, | 设置 |
| Esc | 图像画布兜底，包括浮动图像 |

已确认正常的边界：已测图像模块默认组合键未发现重复；快捷键录入能捕获组合键而不误触发“新建”；自定义配置保存及重新加载正常。以上正常项不能抵消冲突与作用域问题。

## 初次汇总的验证与证据（历史）

环境：Windows x64、MSVC 14.44、Qt 6.11.0、OpenCV 4.12.0、ITK 5.4.4。产品源码未在本轮汇总中修改，没有使用子代理，没有提交或推送。

- `1075b77c` 独立副本：WorkbenchKit、CtImageProcessing、CtImagePipeline 三组通过，CTest 总计 15.83 秒；补充探针复现 I01/I03/I04。
- `2a1d259e` 独立副本：WorkbenchKit、CtMigration、CtImageProcessing、CtImagePipeline 四组、78 用例通过，CTest 总计 23.46 秒；补充探针复现 I02/I05–I09。
- 迁移测试曾从临时可执行文件位置运行，因图标资源目录不匹配出现两项失败；随后从独立构建的标准 CTest 入口复验通过，原始日志保留。该环境问题未计为产品缺陷。
- 快捷键专项使用 Windows Qt 按键事件，完整矩阵返回码为 0；初次日志收集发生 UTF-8 解码错误，修正采集后重跑成功，结果保留。
- I06 的 Windows 实际渲染截图已目视确认 `10000.00 µm` 标注。
- 本次汇总没有对当前未提交修复重新编译或验收；不将旧测试通过记作修复通过。真实硬件及完整跨屏 DPI 不在本次验证范围。

独立副本回归命令：

```powershell
ctest --test-dir out/acceptance/commit-review-1075b77c-20261202/build144 -R '^(WorkbenchKit|CtImagePipeline|CtImageProcessing)$' --output-on-failure -j 1
ctest --test-dir out/acceptance/commit-review-2a1d259e-20261202/build -R '^(WorkbenchKit|CtMigration|CtImageProcessing|CtImagePipeline)$' --output-on-failure -j 1
python out/acceptance/commit-review-2a1d259e-20261202/build_probes.py io_probe ui_probe shortcuts_probe shortcut_matrix
```

探针编译需 MSVC x64 环境；脚本使用本机依赖路径。所有探针、独立源码副本、构建、日志和截图均位于被 Git 忽略的 `out/acceptance`，不提交生成物：

- [第一轮探针源码](../out/acceptance/commit-review-1075b77c-20261202/probe.cpp)：I01/I03/I04 的原始控制台数值见本次对话执行输出。
- [TIFF 正常文件对照](../out/acceptance/commit-review-2a1d259e-20261202/io_probe.log)、[父版本对照](../out/acceptance/commit-review-2a1d259e-20261202/io_probe_parent.log)、[损坏文件退出码](../out/acceptance/commit-review-2a1d259e-20261202/io_probe-corrupt.log)。
- [任务与设置探针](../out/acceptance/commit-review-2a1d259e-20261202/ui_probe.log)、[未标定测量截图](../out/acceptance/commit-review-2a1d259e-20261202/ui_probe.exe-unit.png)。
- [快捷键专项日志](../out/acceptance/commit-review-2a1d259e-20261202/shortcuts_probe.log)、[39 个绑定完整矩阵](../out/acceptance/commit-review-2a1d259e-20261202/shortcut_matrix.exe.json)、[矩阵日志](../out/acceptance/commit-review-2a1d259e-20261202/shortcut_matrix.log)。

## 初次审查的建议处理顺序（历史）

1. 处理 I02 的坏文件崩溃，并复验 I01 的保存来源隔离；优先核对 I10 中紧急关束快捷入口的可达性。
2. 处理 I05/I06 的图像与物理量解释，避免错误结果进入观察和计量流程。
3. 处理 I07/I08 的任务生命周期，再复验 I03/I04 的显示和频域修复。
4. 完成 I10–I12 的快捷键统一关联、冲突校验和保留键契约，再接通 I09 的配置消费路径。
5. 每项关闭时附修复提交、回归测试名、实际运行结果和未覆盖边界；更新本汇总中的状态，保留原始发现与失败证据。

## 首轮修复验证记录（2026-12-02，工作区未提交改动）

首轮修复记录报告 I01–I12 已完成源码修复及 Release/Debug 回归（尚未 `git commit`）。后续独立复审确认原回归通过，但发现设置初始化测试未覆盖实时预览的实际行为，故 I09 在补充修复前不能作为完全闭环。上述原始发现与基线复现证据完整保留；本轮追加修改的配置与验证范围另列如下。

### 逐项闭环映射

| 编号 | 主要修复文件 | 回归测试名称 | 实际结果 |
| --- | --- | --- | --- |
| I01 | `src/imaging/ImageDocument.h/.cpp`、`src/ui/windows/ImageWindow.cpp` | `CtImagePipeline.P1_SaveCallbackRejectsStaleSourceEpochAfterImageReplacement` | PASS（Release + Debug） |
| I02 | `src/io/CtImageCodec.cpp`（64 位 `sliceFits`、显式 `TiffLoadStatus::Corrupt`） | `CtImagePipeline.P1_CorruptTiffMetadataOverflowAndTruncationFailCleanlyWithoutCrash`（含 `QProcess` 隔离子进程退出码 0 核验） | PASS（Release + Debug） |
| I03 | `src/ui/components/ImageCanvas.h/.cpp`、`src/ui/windows/ImageWindow.cpp` | `CtImagePipeline.P2_ExportDisplayedImageChecksDisplayMappingVersionWhenAnalysisBlocked` | PASS（Release + Debug） |
| I04 | `src/processing/FrequencyAndMultiImage.cpp` | `CtImageProcessing.P2_FftShiftCoversOddDimensionsAndExactSymmetricPeaks` | PASS（Release + Debug） |
| I05 | `src/io/CtImageCodec.cpp`（`PhotometricInterpretation` 反相 + 无损 `applyTiffOrientation` 1–8） | `CtImagePipeline.P2_TiffPhotometricPolarityAndOrientationMatchQtReference` | PASS（Release + Debug） |
| I06 | `src/ui/components/ImageCanvas.h/.cpp`（`formatMeasurementCallout` 强制校验标定） | `CtImageProcessing.P2_UncalibratedMeasurementNeverFabricatesMicrometerValues` | PASS（Release + Debug） |
| I07 | `src/ui/windows/ImageWindow.h/.cpp`、`src/CtModules.h/.cpp`、`src/ui/dialogs/ImageToolDialogs.cpp`、`src/ui/dialogs/RecipeAndMultiImageDialogs.cpp` | `CtImagePipeline.P2_ClosingDocumentMidFilterAndMidSaveClearsGlobalTaskProgress` | PASS（Release + Debug） |
| I08 | `src/ui/windows/ImageWindow.h/.cpp`（解算冻结快照目标后按 `JobHandle` 绑定取消与单次收束） | `CtImagePipeline.P2_LiveStreamFrozenSnapshotCancelTargetsSnapshotJobAndRejectsCommit` | PASS（Release + Debug） |
| I09 | `ImageCanvas.cpp`、`ImageWindow.cpp`、`DisplayAnalysisDialogs.cpp`、`ImageToolDialogs.h/.cpp`、`CalibrationAndFftDialogs.cpp`、`AdvancedImageDialogs.h`、`RecipeAndMultiImageDialogs.cpp`、`DisplayPreparationService.h/.cpp`、`FrequencyAndMultiImage.h/.cpp` | `CtImageProcessing.P2_ProcessingSettingsDriveRuntimeConsumersAndCancelReverts` | PASS（Release + Debug） |
| I10 | `include/workbench/WorkbenchShell.h`、`workbench/widgets/WorkbenchShell.cpp`（`WindowShortcut` 关联主窗与内外层 `CFloatingDockContainer`、`workbench.command_search` 统一登记） | `WorkbenchKitTest.ShellShortcutsWorkAcrossRibbonPagesAndFloatingWindows`、`CtMigration.P2_ShortcutMatrixCrossRibbonPagesAndFloatingWindows` | PASS（Release + Debug） |
| I11 | `include/workbench/CommandRegistry.h`、`workbench/widgets/CommandRegistry.cpp`、`src/ui/dialogs/SettingsDialog.h/.cpp`、`src/CtModules.cpp` | `WorkbenchKitTest.CommandRegistryLockAndConflictChecks`、`CtMigration.P2_ShortcutConflictBlockingAndReservedCtrlSContract` | PASS（Release + Debug） |
| I12 | `include/workbench/CommandRegistry.h`、`workbench/widgets/CommandRegistry.cpp`、`src/ui/dialogs/SettingsDialog.h/.cpp`、`src/CtModules.cpp`（锁定 `ct.workspace.save` = `Ctrl+S`） | `WorkbenchKitTest.CommandRegistryLockAndConflictChecks`、`CtMigration.P2_ShortcutConflictBlockingAndReservedCtrlSContract` | PASS（Release + Debug） |

### 复验命令与实测结果（Windows x64 / MSVC 14.44 / Qt 6.11.0 / OpenCV 4.12.0 / ITK 5.4.4）

- **Release 全量编译 + CTest 6/6**：`cmake --build --preset windows-msvc-release -j 8 && ctest --preset windows-msvc-release -j 1 --output-on-failure` → **6/6 全部通过**（`WorkbenchKit`、`CtMigration`、`CtAcquisition`、`CtImageProcessing`、`CtImagePipeline`、`CtVisual`，0 失败）。
- **Debug 清理重编 + 核心 CTest 5/5**：`WorkbenchKit`（9.05s）、`CtMigration`（79.66s）、`CtAcquisition`（10.54s）、`CtImageProcessing`（21.23s）、`CtImagePipeline`（19.37s）**全部通过**（0 失败）。
- **真实运行截图验收**：`out/build/windows-msvc-release/CTStudio.exe --ui-snapshot out/acceptance/review-fixes-20261202 --no-restore` 正常生成全套界面截图（位于被 Git 忽略的 `out/acceptance/review-fixes-20261202/`）。

### 未覆盖边界

- 真实硬件设备（S300 X-COM / 4343HE VCP / 运动控制器 / 急停联锁）均采用默认模拟配置，未执行真实出束或硬件动作。
- 多显示器混合跨屏 DPI 与 `Ctrl+Tab`（部分平台/控件焦点链拦截 Tab）未纳入自动化按键矩阵断言。
- `Debug` 下未重复运行 `CtVisual`（已在 `Release` 完整通过 51.64s）。

## 实时预览补充复审与修复（2026-12-02）

基线为 `2a1d259e` 加工作区首轮修复；修复前 Release 六组 CTest 全通过（95.39 秒），补充探针仍稳定复现以下两项 P2，证明原有测试覆盖不足。原始日志：[独立复审探针](../out/acceptance/review-fixes-rereview-20261202/preview_probe.log)。

| 编号 | 复审发现与实际复现 | 本轮修复 |
| --- | --- | --- |
| I09a / P2 | 实时预览调用正式滤波并写入工作图/撤销历史；关闭“基于原始图像执行”后，高斯预览中心像素为 2387，点击执行后继续叠加为 1194 | `ImageWindow::requestFilterPreview` 使用独立显示缓冲和交互分析任务，输入固定取文档 raw/working；预览不更新文档像素、来源、contentVersion、脏状态、撤销/重做。手动执行先取消预览，再由原正式滤波路径提交一次 |
| I09b / P2 | 220 ms 防抖未绑定原目标；A 调参后立即切 B，A 保持 60000，B 被滤波为 2387；关闭面板后也继续修改工作图 | 调参时捕获窗口及 contentVersion/sourceEpoch；切换目标、隐藏/关闭、禁用预览、重开算法、正式执行均停止定时器、取消任务并还原显示。完成回调核对请求代次和来源/内容版本，拒绝忽略取消算子的迟到结果；销毁目标由 QPointer 和 runtime receiver 隔离 |

新增三项 `CtImagePipeline` 回归：

- `FilterPreviewPreservesDocumentAndApplyCommitsExactlyOnce`：多次调参仍使用原工作输入；预览不改 raw/working、来源、脏状态、版本或历史；执行结果逐像素等于一次 GaussianBlur，支持撤销/重做，防抖超时前点击执行也仅提交一次。
- `FilterPreviewDebounceIsInvalidatedByTargetHideCloseAndReplacement`：待执行预览期间切换目标、隐藏、关闭、换图、禁用预览，均不得修改任一文档或留下预览。
- `FilterPreviewRejectsLateUninterruptibleResultsAndRestoresDisplay`：使用忽略取消的受控算子，确认切换目标、关闭、换图后的迟到结果被拒绝；隐藏已完成的预览恢复原显示。

### 本轮结果与证据

I09a/I09b 均已修复并在 Windows x64 / MSVC 14.44 / Qt 6.11.0 / OpenCV 4.12.0 / ITK 5.4.4 的隔离 Release 构建复验通过，修改尚未提交。

- **构建**：隔离目录 `out/acceptance/filter-preview-fix-20261202/build` 完整重编通过；最终增量构建通过，[构建日志](../out/acceptance/filter-preview-fix-20261202/build-final.log)。首次在标准 Release 目录尝试增量构建时，既有 Ninja 缓存对 `CtModules.cpp` 记录 0 项头文件依赖，混入旧对象导致重复析构符号；运行中的 `CTStudio.exe` 还阻止了原路径链接。原应用未被强制关闭，改用隔离完整构建；新目录确认 `ImageWindow.cpp` 的头文件依赖正确登记（339 项）。这次失败未计作修复验证通过。
- **新增回归**：上述三项测试 3/3 通过，9.21 秒；[测试日志](../out/acceptance/filter-preview-fix-20261202/targeted-tests.log)、[结构化结果](../out/acceptance/filter-preview-fix-20261202/targeted-tests.json)。
- **全量回归**：`ctest --test-dir out/acceptance/filter-preview-fix-20261202/build --output-on-failure --parallel 1`，六组 6/6 通过，0 失败，124.03 秒；包括 `CtImagePipeline` 42 个用例和 `CtVisual`（67.91 秒）。[CTest 汇总](../out/acceptance/filter-preview-fix-20261202/ctest-release.log)、[用例日志](../out/acceptance/filter-preview-fix-20261202/ctest-detail-release.log)。
- **真实运行与视觉检查**：新增用例分别在专项和全量测试中生成 `targeted-captures/`、`full-captures/` 的预览面板及图像窗口截图；已查看两次面板截图，预览提示可读、参数与按钮未截断/重叠。主程序 `--ui-snapshot .../app-snapshots --no-restore` 退出码 0，20/20 场景通过；已查看主程序深色滤波浮窗和浅色工作区截图。[场景结果](../out/acceptance/filter-preview-fix-20261202/app-snapshots/report.txt)。
- **边界**：本轮仅复验 Release，不将首轮 Debug 通过套用到追加修改；未执行跨屏混合 DPI 或真实硬件操作。截图使用隔离模拟项目；未新增依赖、持久化配置键或硬件访问。

复验命令（MSVC 14.44 x64 环境，Qt 运行库可用；Qt 测试串行）：

```powershell
$previewBuild = 'G:/Codex/CTStudio/out/acceptance/filter-preview-fix-20261202/build'
cmake --build $previewBuild --parallel 6
Push-Location $previewBuild
try {
    .\CtImagePipelineTest.exe --gtest_filter=CtImagePipeline.FilterPreview*
    ctest --output-on-failure --parallel 1
    .\CTStudio.exe --ui-snapshot G:/Codex/CTStudio/out/acceptance/filter-preview-fix-20261202/app-snapshots --no-restore
} finally {
    Pop-Location
}
```
