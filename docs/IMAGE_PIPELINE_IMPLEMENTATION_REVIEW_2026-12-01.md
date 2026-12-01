# CPU 图像管线实施复审（2026-12-01）

本记录审查当前工作区对 CPU 图像管线计划的实现，不替代历史审查，不修改产品行为。审查基线为 `main` / `bc2fbfa6` 加本轮已有未提交修改；新建的 `src/imaging/` 等未跟踪文件也纳入审查。未执行设备连接、COM 注册或出束，未开展 GPU 工作。

## 结论

独立文档、不可变像素所有权、运行时调度、实时串行处理和异步关闭预审已形成可继续维护的结构；原来窗口析构/换任务时等待工作线程的问题已有针对性改造。不过，尚不能把五阶段全部视为验收完成：已确定复现 **2 项 P1、4 项 P2**，其中包含未保存像素丢失和旧实时帧覆盖新文档。

全部现有回归通过与这些缺陷并不矛盾：现有用例没有覆盖保存过程中再次修改、计算结束但 Qt 回调尚未消费时替换文档、另一个文档占用离线通道等交接边界。

## 按严重度排序的发现

### R1 / P1：关闭预审只检查保存返回值，会关闭仍有新修改的图像

- 位置：[`CtModules.cpp:613`](../src/CtModules.cpp#L613)、[`CtModules.cpp:638`](../src/CtModules.cpp#L638)；保存回调见 [`ImageWindow.cpp:2041`](../src/ui/windows/ImageWindow.cpp#L2041)。
- 保存捕获的是提交时的 `workingBuffer`。写盘期间原窗口仍可接受处理结果/像素修改；`markSavedToFile(path, savedBufId)` 正确保留了这种情况下的 dirty 状态，但关闭预审不读取该状态或版本，保存回调成功后直接推进，最终 `finish(true)`。
- 确定性探针：创建像素 3100 的脏文档，发起真正的异步无损保存，随后提交像素 9200 的新结果。关闭回调返回成功，窗口被删除，文件回读仍是 3100；最新 9200 丢失。探针通过公开测试替代入口避开原生文件选择器，保存和关闭执行的是实际实现。
- 影响：单标签、批量关闭、浮动窗口关闭、布局替换和退出共用该预审。批量中已经保存过的文档，在等待后续文档保存时也可能再次变脏。
- 修复要求：为整个预审建立明确的文档/像素版本边界，冻结或阻止目标的像素提交，取消并作废相关任务；在最终放行前重新确认所有目标的保存版本/舍弃授权仍有效。版本变化必须中止或重新预审，不能只依赖 I/O 成功。
- 必补回归：单文档保存中结果到达、批量中已保存文档再次修改、提示框嵌套事件循环期间修改，以及保存成功后到最终批量关闭之间发生修改。

### R2 / P1：已排入 Qt 队列的实时回调能把新静态图像覆盖成旧实时帧

- 位置：[`LivePreviewPipeline.cpp:410`](../src/imaging/LivePreviewPipeline.cpp#L410)、[`ImageWindow.cpp:1113`](../src/ui/windows/ImageWindow.cpp#L1113)、[`ImageWindow.cpp:1139`](../src/ui/windows/ImageWindow.cpp#L1139)。
- 投递给 Qt 的 lambda 已经复制了 `cb` 和完整 `pkt`，只检查接收窗口是否还活着。`detachReceiver()` 清空的是管线中的成员，不能撤销该 lambda；停止时又把窗口的 `lastPresentedLive*` 清零。
- `handleLivePresentedPacket()` 不验证当前管线实例/接收代次/目标文档版本，因此旧回调仍能执行 `presentLiveFrameBundle()`，重设来源为 LiveStream，清空静态历史、源路径并改写工作像素。
- 确定性探针：让旧实时帧 1111 完成计算但暂不处理 UI 事件，打开像素 9000 的 PNG（实际执行了 `stopLivePipelineAsync()`），然后处理 Qt 事件。结果从 9000 变成 1111，`isLiveStream()` 从 false 变成 true。内存图替换也复现，且 `openInMemoryBuffer()` 本身没有停止旧实时管线。
- 修复要求：接收端引入不会随计数器清零而复用的管线/文档接收代次；替换内容、停止或重建管线时使旧投递失效。入队后和真正应用时均检查，单纯检查 `QPointer<ImageWindow>` 不够。
- 必补回归：停止后延迟回调、同窗口打开文件/RAW/内存图、重建管线后旧回调到达；与“同一有效代次中新输入到达不能让在途帧永远无法显示”的规则分别测试。

### R3 / P2：未开始执行的第二文档可以累积任意多个重型离线任务

- 位置：[`ImageProcessingRuntime.cpp:180`](../src/imaging/ImageProcessingRuntime.cpp#L180)。
- 只有文档自己的 `runningHeavy` 非空时，新任务才进入 `pendingHeavy` 替换槽。若 A 正占用全局重型通道，B 的请求在 `heavyQueue_` 中等待，B 的两个槽仍为空；B 后续每个请求都再次入队，既不取消也不移除旧请求。
- 探针：阻塞 A，连续为 B 提交 5 个任务，诊断得到 `pendingHeavyJobs=5`，释放 A 后 B 的工作函数实际执行了 5 次，期望均为 1。旧结果最终被判 stale，并不能避免此前的完整计算与缓冲占用。窗口的 `applyCustomTaskAsync()` 直接提交，因此不是仅测试接口才可触发的问题。
- 修复要求：把全局队列中的待执行任务也纳入每文档唯一 pending 的所有权；替换时立即释放旧任务输入并投递一次取消结果，开始执行前再核实最新请求。
- 必补回归：A 执行、B 连续提交，B 从 pending 转 running 的竞争，多个文档交替提交，取消回调次数与缓冲释放。

### R4 / P2：实时显示参数变化没有有效版本边界，旧映射会覆盖新映射

- 位置：[`LivePreviewPipeline.cpp:89`](../src/imaging/LivePreviewPipeline.cpp#L89)、[`ImageWindow.cpp:1143`](../src/ui/windows/ImageWindow.cpp#L1143)。
- `updateDisplayMapping()` 不增加映射版本；更新处理配置时虽有 `configVersion`，窗口也仅与“最后显示版本”比较，没有与“当前要求版本”比较。计算中的旧映射包仍被当成有效包提交。
- 探针：阻塞已捕获窗位 100 的帧，设置窗位 9000 后继续计算，配置版本仍为 2，投递的版本也是 2、应用映射仍为 100。UI 接收路径没有进一步拒绝条件。旧包可以覆盖新显示，首次自动窗的旧结果还会回写窗宽窗位状态；下一帧到来前可能持续显示旧结果。
- 实际窗口补充复现：第一帧显示完成后将窗位设为 100，提交第二帧并等待其计算完毕但不消费 UI 回调，再改窗位为 9000。回调前显示像素为 0，回调后变成 255，而 `canvas()->viewState().center` 仍是 9000，显示画面与当前窗位状态不一致。
- 修复要求：将处理配置、显示映射和测量输入分别版本化，在接收端与当前要求核对；过期的像素帧若仍可用于连续预览，应按当前映射重新准备显示，而不是覆盖新交互状态。改变窗宽窗位不应无故重置时域滤波。
- 必补回归：计算中/已排队时调窗、反相、原图对比、首次自动窗遇到手动调窗、处理配置变化后旧包到达；检查显示像素及控件显示值一致。

### R5 / P2：实时输入有界，但 UI 输出队列无界

- 位置：[`LivePreviewPipeline.cpp:395`](../src/imaging/LivePreviewPipeline.cpp#L395)。
- 每完成一帧就为接收窗口排入一个持有整包数据的 Qt 回调，没有 UI 消费确认、输出替换槽或“只排一个通知”的机制。输入的 `1 在途 + 1 pending` 限制不能约束这些已计算的输出。
- 探针：不处理 UI 事件，逐帧提交并确认处理完 40 帧，再断开接收端并停止管线；处理 UI 队列后实际调用了 40 次旧展示回调。大图时这些包继续持有 raw/working/display 内存，UI 恢复后还会逐一回放旧图，延迟与内存随阻塞时长增加。
- 修复要求：为展示端增加最新输出槽和至多一个待处理通知，UI 原子取走最新有效包；保留任务/代次检查及必要的丢弃计数。正式采集的数据通道不得复用预览丢帧策略。
- 必补回归：长时间不消费 UI 时输出持有数量有界，恢复后展示最新包，detach 后零旧回调，高速持续输入仍能稳定展示。

### R6 / P2：像素结果提交与撤销仍在 UI 线程同步计算全量测量和显示统计

- 位置：[`ImageDocument.cpp:555`](../src/imaging/ImageDocument.cpp#L555)、[`ImageDocument.cpp:733`](../src/imaging/ImageDocument.cpp#L733)、[`ImageCanvas.cpp:148`](../src/ui/components/ImageCanvas.cpp#L148)。
- `restoreWorkingBufferDirect()` 在通知之前同步调用 `recomputeMeasurementsSync()`。它既用于处理结果提交，也用于像素撤销/重做；这些调用发生在 UI 回调中。后续 `onChanged` 又会触发 `refreshPresentationFromDocument()` 的统计与 LUT 重建。
- 设置边缘参数、CNR 参考以及新增/修改测量的多条路径也同步重算。已有异步 metrology 接口主要覆盖拖动交互，没有取代这些路径。
- Release 两次实测：4096×4096、8 个覆盖全图的矩形 ROI，调用 `commitExternalResultUndoable()` 的 UI 同步耗时分别为 **435ms、411ms**。该时长包含本次提交触发的测量、统计及显示准备，不将它全部归因于某一个算子；少量测量也不是跨机器性能门槛。
- 修复要求：模型变更只更新引用/版本并失效缓存，将统计、显示准备和非轻量测量交给已有分析通道；用缓冲 ID、测量输入版本及映射代次校验提交。保留轻量几何反馈，避免为了异步而使撤销顺序和当前文档内容失真。
- 必补回归：大图多 ROI 的提交/撤销/边缘设置期间事件循环持续响应；分析结果迟到时不覆盖新像素、ROI 或参数。

## 计划落实核对

| 项目 | 本轮判断 |
|---|---|
| 窗口不再 join/detach 工作线程，运行时托管任务/实时流 | 主路径已实现，现有取消/换图/关闭窗口测试通过 |
| 文档实例、内容版本、任务 ID、独立取消令牌 | 离线主路径已实现；实时接收边界仍有 R2/R4 |
| 重型并发 1、每文档最新 pending | 全局并发已实现；多文档 pending 不满足，见 R3 |
| 独立 ImageDocument / ImageBuffer / raw-working-display 分离 | 已实现，目标不依赖 QWidget/ADS/设备 SDK |
| 工作缓冲复用 | ScratchBufferPool 已实现并有测试；源码搜索仅见定义与测试，未见生产处理路径 acquire，不能视为实际内存复用收益已验证 |
| 像素历史、缓冲去重、dirty / 保存标记 | 有实现及测试；保存关闭事务仍有 R1 |
| 实时处理离开 UI、有状态算子重置、同帧打包 | 计算主体已迁出；输出背压和显示参数有效性仍有 R4/R5 |
| 交互优先分析、串行 I/O、启动时算子线程上限 | 已实现且有测试；不是可抢占正在执行的后台任务 |
| 处理结果展示/测量不阻塞 UI | 未完整达到，见 R6 |
| 实时离线操作转冻结快照 | 已实现且有现有回归 |
| 无像素自动缓存、关闭预审、无损保存/回读/原始路径保护 | 基本路径已实现；并发修改下不能放行关闭，见 R1 |
| 不做 GPU、不改变正式采集算法/设备接口 | 本轮 CPU 边界保持；未开展真机或 GPU 验收 |

## 验证证据

环境：Windows、MSVC 14.44、Qt 6.11.0、OpenCV 4.12、ITK 5.4.4。使用当前工程预设和隔离测试目录。Qt 测试与探针串行运行。

```powershell
cmake --build --preset windows-msvc-release --parallel 4
ctest --preset windows-msvc-release
cmake --build --preset windows-msvc-debug --parallel 4
ctest --preset windows-msvc-debug
```

- Release 构建成功（无待构建目标），6/6 CTest、103 个 GoogleTest 用例通过，71.98 秒。
- Debug 构建成功（无待构建目标），6/6 CTest、103 个 GoogleTest 用例通过，246.67 秒。
- 确定性探针使用当前 Release 静态库及公开接口，源码、构建脚本、日志仅保留在忽略目录 `out/acceptance/pipeline-implementation-review-20261201/`，没有修改正式测试来制造通过结果。
- `git diff --check`、文档链接与本次新增文件范围在交付前核对。

关键实际输出：

```text
QUEUE pendingB=5 expected=1
QUEUE executedB=5 expected=1
LIVE processed=1 beforeEvents=9000 afterEvents=1111 live=1 expected=9000,false
STOPPED_LIVE loaded=1 afterEvents=1111 live=1 expected=9000,false
SAVE_RACE done=1 dirtyBeforeClose=1 closed=1 exists=0 savedPixel=3100 newestPixel=9200
MAPPING oldVer=2 newVer=2 packetVer=2 packetCenter=100 currentCenter=9000
UI_BACKLOG beforeEvents=0 afterDetachEvents=40 expectedLatestOnly<=1
UI_SYNC_COMMIT elapsedMs=411 roiCount=8 size=4096x4096
UI_MAPPING beforeEvents=0 afterEvents=255 uiCenter=9000 expectedDisplay=0
```

这些输出是缺陷复现证据，不是新增的正式回归测试。建议先修 R1/R2，再修队列与版本边界，最后清理 UI 同步计算并把探针转换为稳定的正式测试。

边界：本次是代码/离线行为审查；运行了现有视觉测试程序，但未重新执行人工全屏、跨显示器 DPI 或真实设备验收。不以模拟或截图测试通过替代真机安全验收。未修改产品代码、未提交、未推送。
