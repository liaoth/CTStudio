# 46fa92cc 提交复审与四项修复

日期：2026-12-03。审查基线为 `46fa92cc325bb21f1d836193e81261ccc6f25697` 相对 `fb9eff25`（95 个文件）；修复在该基线后的工作区，尚未提交。此前 Phase A–D、2026-12-02 问题汇总和验收结果保留原适用范围，本记录不把新增发现改写为首轮通过。

当前状态：F01–F04 四项软件缺陷及文末「2026-12-03 二次复审两项 P1 补强修复」（退休回调排空、日志 `removeSink` 同类排空、坏点分量独立合并及离主线程 BPM 导入/多任务胶囊跟踪）均已修复，并通过下述 Release / Debug 全量回归与 `WorkbenchKit` 消费方烟雾。该结论不包含真实硬件或跨屏混合 DPI 验收。

## 问题、证据与修复

| 编号 | 级别 | 修复前证据 | 本轮修复 |
| --- | --- | --- | --- |
| F01 | P1 | SafetyMonitor 在锁内复制、锁外调用捕获 DeviceManager 裸 this 的回调。析构只清空登记，不能等待已经取出的回调；受控子进程在析构后恢复联锁回调，多次以 `0xC0000005` / `0xC0000409` 异常退出 | 使用共享回调槽；解除注册先失效旧槽，再在 snapshot 锁外等待旧调用完成，阻止排队旧回调重入已销毁对象。调用锁支持 snapshot 重入与自解除注册；SafetyMonitor 自身析构也解除注册 |
| F02 | P1 | 暗场和平场任务各自捕获旧的整套 baseMaps。两任务同时排队后仅剩 `dark=0 flat=1 gain=1`；逐个等待完成的对照为 `dark=1 flat=1` | 暗场/平场分别带 epoch、分量序号；处理线程合并最新快照、重算增益，并在版本竞争时重试。完整替换/清空、同类后续请求或取消使旧结果失效；重算增益前分离旧输出缓冲，保护实时读者持有的不可变快照。坏点检测增加版本条件提交，避免反向覆盖新参考 |
| F03 | P2 | 同一合法 `image.mhd` 与相对数据文件，绝对路径成功、当前目录中的相对路径失败，误报路径越界 | 将候选路径基于规范化的头文件目录展开为绝对路径，再做包含及符号链接目标检查；保留原有遍历、盘符、UNC 和 NTFS ADS 限制 |
| F04 | P2 | ASCII 日志目录生成预期日志，中文目录未生成预期位置的日志。Windows 构建未启用宽字符文件名，却将 UTF-8 窄字符串传给现有文件后端 | Windows 在创建 spdlog 目标前启用 `SPDLOG_WCHAR_FILENAMES`，让库和消费者的 filename_t 配置一致；Logging 明确使用宽路径并在配置不匹配时编译失败。非 Windows 继续使用 UTF-8 路径；版本仍为 spdlog 1.17.0 |

修复文件：`devices/safety_io/SafetyMonitor.cpp`、`src/acquisition/DeviceInterfaces.h`、`src/processing/CalibrationAlgorithms.h/.cpp`、`src/ui/dialogs/CalibrationAndFftDialogs.cpp`、`src/io/CtImageCodec.cpp`、`workbench/core/Logging.cpp`、`CMakeLists.txt`。

原始审查及独立子进程/校准/路径/日志探针保存在本机 gitignored 的 `out/acceptance/commit-review-46fa92cc-20261203/`；`review.md`、`review_probe.cpp` 和修复前各 `.log` 保留。该目录不属于干净克隆的文档依赖，不提交生成物。

## 回归测试

新增六项测试，详见[测试登记](contracts/test_registry.md)：

1. `CtAcquisition.SafetyCallbackTeardownWaitsForInflightAndAllowsSelfUnsubscribe`。
2. `CtImageProcessing.CalibrationReferencesMergeBothOrdersWithoutMutatingOldSnapshots`。
3. `CtImageProcessing.CalibrationReferenceRejectsSupersededCancelledClearAndImport`。
4. `CtImageProcessing.CalibrationDialogQueuedReferencesPreserveEachOtherAndRespectReplacement`。
5. `CtImagePipeline.MetaImageRelativeAndAbsolutePathsMatchWithoutAllowingTraversal`。
6. `WorkbenchKitTest.UnicodeLogDirectoryWritesAndRotatesAtTheExpectedPath`。

校准测试验证增益为 `10000 / (50000 - 1000)`，同时检查旧快照的 gain 未被后续重算修改；面板测试通过占用分析通道稳定重现排队场景，不靠计算耗时碰运气。日志测试在独立进程写入超过 5 MiB，验证当前与轮转日志均位于预期中文目录。

## 验证结果

环境：Windows x64、MSVC 14.44、Qt 6.11.0、OpenCV 4.12.0、ITK 5.4.4、spdlog 1.17.0。库配置资料来自本机 spdlog CMake/头文件；本轮 Context7 工具不可用。

- 修复前，原 Release CTest 6/6 通过（112.01 秒），但补充探针仍复现 F01–F04；该结果不能作为修复通过。
- 新增六项专项测试 6/6 通过；真实 Qt 校准面板按钮测试覆盖两种排队顺序及清空/导入。
- Release 最终构建通过；完整 CTest **6/6 通过，110.24 秒**，含 CtVisual 45.85 秒。
- 新增日志测试初次编译因动态字符串不满足 `std::format_string` 常量要求而失败；改为常量占位符后重编通过，原始及最终构建日志均保留，不把初次失败写成通过。
- Debug 构建通过；串行核心 CTest **5/5 通过，145.35 秒**，包含上述六项新回归；本轮未运行 Debug CtVisual。
- 实际运行：专项及完整回归分别生成 `fix-targeted-captures/merged-calibration.png`、`fix-full-captures/merged-calibration.png`；已查看专项截图，暗场/平场均保留，暗场均值 1000、扣暗后的平场目标均值 49000，标签、按钮和状态提示可读。主程序 `--ui-snapshot .../fix-app-snapshots-verified --no-restore` 观察到退出码 **0**，**20/20** 场景通过；已查看主程序深色浮窗及浅色工作区，没有发现本轮引入的布局或对比度问题。
- 仓库守卫：`python tools/check-repository.py` 通过（22,091 文件、21,847 Fluent SVG），检查文档链接、凭据模式和生成物边界；`git diff --check` 通过。日志/截图全部保存在 gitignored 验收目录，修复前证据未覆盖。

关键证据文件（均在上述验收目录）：`fix-build-initial.log`、`fix-build-tests.log`（初次新增测试编译失败）、`fix-build-tests-final.log`、`fix-build-debug.log`、四个 `*-fix-targeted.log/.json`、`fix-ctest-release.log`（及 `-detail` 用例日志）、`fix-ctest-debug.log`（及 `-detail`）、`fix-app-snapshots-verified.log`、场景 `report.txt`、`fix-repository-check.log`。

复验命令（MSVC 14.44 x64 环境，Qt 测试串行）：

```powershell
cmake --build out/build/windows-msvc-release --parallel 6
ctest --test-dir out/build/windows-msvc-release --output-on-failure --parallel 1
cmake --build out/build/windows-msvc-debug --parallel 4
ctest --test-dir out/build/windows-msvc-debug -E CtVisual --output-on-failure --parallel 1
```

本轮不连接真实设备、不出束、不修改 COM 注册；未执行多显示器混合 DPI 的实机测试。Debug 的视觉测试范围按最终实际运行记录，不套用 Release 结果。

本轮未重跑独立厂商 SDK/COM 契约和安装消费者测试；原有这些验收仅属于 `46fa92cc` 首轮记录，不宣称覆盖追加修改。

## 2026-12-03 二次复审两项 P1 补强修复

针对上述 F01/F02 首轮修复后的两处边界缺口已完成补强修复并复验通过：

1. **旧回调可能被漏等（P1）**：`SafetyMonitorAdapter::setEventCallback`（[SafetyMonitor.cpp](../devices/safety_io/SafetyMonitor.cpp)）与 `workbench::logging::removeSink`（[Logging.cpp](../workbench/core/Logging.cpp)）原本在第一次解除注册或回调自解除注册时即把旧回调移出当前槽/`g_sinks`，后续第二次解除注册或析构仅检查当前槽而提前返回，存在 UAF 崩溃风险。已为两者引入退休/排空回调跟踪表与锁内 `pendingCalls` 引用计数，在持有调用锁退出前完成递减与摘除；每次解除注册均同步排空所有仍在途的退休回调（保留递归锁自解除注册不死锁特性）。
2. **坏点更新仍可能覆盖或取消新参考（P1）**：BPM 导入原走 `maps()+setMaps()`、自动检测原走 `setMapsIfVersion()`，均会整体替换校准工作区并递增 `epoch_`，导致丢弃并发新暗场或误取消较晚发起的暗场合成。已在 `CalibrationWorkspace`（[CalibrationAlgorithms.h](../src/processing/CalibrationAlgorithms.h)、[CalibrationAlgorithms.cpp](../src/processing/CalibrationAlgorithms.cpp)）新增独立 `beginDefectUpdate` / `commitDefectUpdate` / `setDefectMap`（独立 `defectSerial_`，仅合并坏点分量、不递增 `epoch_`），并将 [CalibrationAndFftDialogs.cpp](../src/ui/dialogs/CalibrationAndFftDialogs.cpp) 的 BPM 导入与自动检测（在 worker 执行时刻读取最新快照并分量提交）统一迁入该接口。
3. **新增回归与复验**：
   - `CtAcquisition.SafetyCallbackDrainsRetiredSlotsAcrossRepeatedAndSelfUnsubscribe`
   - `WorkbenchKitTest.RemediationCloseGuardLoggingAndSettingsConcurrency`（补充 `removeSink` 自移除后二次解除等待用例）
   - `CtImageProcessing.CalibrationDefectUpdatesPreserveReferencesAndQueuedDarkSynthesis`（覆盖工作区 API 与真实 `CalibrationDialog` 按钮三种排队/导入顺序）
   - 顺带补强：`CalibrationDialog` BPM 掩膜导入改为经 `BackgroundBatch` 异步读取与分量提交（避免大文件阻塞 UI），`activeCalibTaskId_` 升级为多任务 ID 列表 `activeCalibTaskIds_`（同时排队暗/平场与坏点任务时不提前结束前一个进度胶囊）。
   - 三次复审发现并修复 2 项边界问题：
     1. **联锁回调跨线程自解除注册 AB-BA 死锁（P1）**：[SafetyMonitor.cpp](../devices/safety_io/SafetyMonitor.cpp) 改为使用线程局部活动回调栈 `tl_activeSafetyCallbacks` 区分回调线程与外部线程，非回调线程经 `callbackCv`（在持 `impl_->mutex` 期间 `notify_all()`）无 `callMutex` 排空全部退休回调；回调线程内调用 `setEventCallback` 仅更新/退休槽位不交叉等待其他槽，彻底消除旧回调安装新回调后双方跨线程自解除注册的死锁，同时保持外部析构等待屏障。新增 `CtAcquisition.SafetyCallbackCrossThreadSelfUnsubscribeDoesNotDeadlock`。
     2. **取消旧校准任务误伤同 `coalesceKey` 新任务（P2）**：在 [ImageProcessingRuntime.h](../src/imaging/ImageProcessingRuntime.h) / [ImageProcessingRuntime.cpp](../src/imaging/ImageProcessingRuntime.cpp) 新增按句柄精确取消接口 `cancelJob(JobHandle)`（排队任务立即投递 canceled 完成回调），并将 [CalibrationAndFftDialogs.cpp](../src/ui/dialogs/CalibrationAndFftDialogs.cpp) 全部 5 处任务胶囊取消回调由 `cancelCoalescedKey` 绑定至各自 `JobHandle`。新增 `CtImageProcessing.CalibrationCancelOldTaskHandlePreservesQueuedNewDarkTask`。
   - 四次复审发现并修复 `cancelJob` 与调度器之间的完成回调丢失竞态（P2）：将 `cancelJob()` 中的 `handle.cancel()` 移入 `mutex_` 锁内以与出队清理严格原子化，并在 `scheduleHeavyDispatchLocked` / `scheduleAnalysisDispatchLocked` / `executeJobRecord` 跳过已取消排队任务时统一收集并经 `deliverCompletionOnce` 补发 canceled 完成回调（防御直接 `handle.cancel()`）。新增 `CtImageProcessing.CancelJobNeverDropsCompletionUnderDispatchRace`。
   - 最终复验：MSVC 14.44 `/W4 /permissive-` 零告警；Release CTest **6/6 通过（含 CtVisual 8/8）**；Debug 受影响套件（`CtImageProcessing`/`CtImagePipeline` 与其余核心套件共 5/5）通过；`python tools/check-repository.py` 0 报错；`git diff --check` 通过。未连接真实硬件，未执行 Debug `CtVisual`、独立设备库或跨屏混合 DPI 实机测试。
