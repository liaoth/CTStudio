# CTStudio 当前工作区代码复审

> 历史审查：以下结论和源码行号对应 2026-11-30 的基线。设备授权、故障锁存和数据完整性事项仍需逐项验收；当前图像与工作台问题见[最新问题汇总](CODE_REVIEW_CONSOLIDATED_2026-12-02.md)，管线结构和历史修复证据见[项目现状](PROJECT_STATUS.md)。

日期：2026-11-30。基线：`bc2fbfa6`及当前未提交的增强、校准、ITK、配方、多图和UI修改。只审查，不修改产品代码，不提交/推送现有工作。

结论：**现有回归通过，但仍有真实业务缺陷；应先修复授权/故障锁定、原始数据留存与恢复，再推进架构和性能优化。** 本报告不将硬件待接入、纯风格偏好或未测性能猜测列为已确认bug。

## 发现（按严重程度排序）

### R01 · P1：真实源与模拟联锁可以组成出束授权链

位置：[AcquisitionRuntime.cpp:215](../src/acquisition/AcquisitionRuntime.cpp#L215)、[DeviceManager.cpp:269](../src/acquisition/DeviceManager.cpp#L269)、[S300XComSource.cpp:280](../devices/s300_xcom/S300XComSource.cpp#L280)。

Runtime允许单独设置`s300UseRealCom=true`，而安全IO、运动及其他设备仍由全局`useRealHardware=false`创建为模拟设备。CLI也可单独打开S300实机模式。`acquireLease(allowXRay=true)`仅检查Fresh/联锁位等状态，没有校验安全监测来源是否模拟、硬件确认条件及活动源的部署授权。维护流程取得此租约即可向X-COM提交可能出束的维护操作，无需经过扫描的几何预检。

验证：纯模拟包装源只将快照身份标记为`simulated=false, hardwareConfirmed=false`，其余仍使用模拟设备，不调用出束；安全监测为`simulated=true`时，出束租约仍授予成功。这验证授权谓词缺口；**没有连接真实COM设备或验证真实出束**。

建议：将通信调试与出束授权分离；任一非模拟源申请出束/维护时，要求已确认且非模拟的安全链、身份及部署配置。模拟联锁不得放行真实源；未知条件必须拒绝。补混合模式与维护入口测试。

### R02 · P1：组合切换覆盖并发产生的FaultLocked

位置：[DeviceManager.cpp:738](../src/acquisition/DeviceManager.cpp#L738)、[DeviceManager.cpp:755](../src/acquisition/DeviceManager.cpp#L755)。

切换开始后释放锁执行硬件操作，门禁回调可在此期间进入FaultLocked、撤销租约。但切换成功分支直接赋值`state=Idle`，预检失败分支也直接回Idle，没有核对切换事务是否已被安全事件撤销。

模拟复现：延迟切换P600_AREA，进入Switching后打开门禁；立即得到FaultLocked，切换结束却返回成功，状态变成Idle。安全锁定被清除，操作界面及手动运动准入也会错误恢复。

建议：提交切换结果前核对事务代号、pending目标及当前状态仍为Switching；FaultLocked保持锁存，只允许显式恢复路径清除。失败分支同样不能覆盖故障状态。

### R03 · P1：停止反馈未知仍将扫描标记Completed并回Idle

位置：[AcquisitionService.cpp:253](../src/acquisition/AcquisitionService.cpp#L253)、[AcquisitionService.cpp:985](../src/acquisition/AcquisitionService.cpp#L985)。

采集收尾忽略探测器stop与运动stopAll的结果，只将源关束失败并入runErr；最终releaseLease默认回Idle，也未对实际安全停机状态统一核实。

模拟复现：步进CT注入运动停止反馈未知，任务仍为Completed，系统Idle，`allAxesStopped()==false`。源关束错误虽能导致Failed，后续也不应在无法确认安全状态时自动回Idle。

建议：统一收尾状态机，保存三类停止结果及实际反馈；任一关键结果失败/未知则锁定并报告，数据完整状态与设备安全状态分别记录。覆盖正常结束、取消、故障及切换中的收尾。

### R04 · P1：DR多帧平均静默丢失参与平均的原始帧

位置：[AcquisitionService.cpp:354](../src/acquisition/AcquisitionService.cpp#L354)、[AcquisitionService.cpp:377](../src/acquisition/AcquisitionService.cpp#L377)。

内层循环收到avgN帧并累加，但只留下lastFrame；循环外只appendFrame一次，并将sequence改为逻辑样本序号。派生平均图使用所有输入，而正式原始数据只保留每组最后一帧。

模拟复现：frameCount=2、averageFrames=3，实际请求6帧，Completed记录只保存2帧，不能从正式原始数据重新生成该平均结果。这违反开发规范中平均作为派生结果、保留输入原始帧的要求。T12目前只校验派生图和逻辑计数，未覆盖输入留存。

建议：逐帧保存原始数据并保留硬件身份；区分原始帧数、逻辑输出数和派生关系。按全部原始输入计算磁盘预检与完整性计数，不能用重编号掩盖输入减少。

### R05 · P1：恢复扫描项目时损坏数据仍标记Completed

位置：[RunStore.cpp:735](../src/acquisition/RunStore.cpp#L735)、[RunStore.cpp:766](../src/acquisition/RunStore.cpp#L766)。

恢复函数检查数据chunk的SHA，但坏块只是不计入verifiedSamples；原manifest若为Completed，仍返回Completed，未设置损坏错误。索引文件及其角度/时间关联也没有同等完整性检查。

复现：已完成1样本任务的chunk修改一个字节后，恢复返回`Completed / verifiedSamples=0 / plannedSamples=1`；删除其索引后仍返回`Completed / verifiedSamples=1`。

建议：区分历史执行完成与当前数据有效性；坏块、缺索引、计数不一致或配置快照校验失败必须显式报告不可用/损坏。不得自动修复成完成或删除原数据。增加终态项目损坏测试，而不只测运行中崩溃恢复。

### R06 · P1：内存处理结果恢复成示例图D

位置：[ImageWindow.cpp:1016](../src/ui/windows/ImageWindow.cpp#L1016)、[ImageWindow.cpp:1100](../src/ui/windows/ImageWindow.cpp#L1100)。

`openInMemoryImage`将任意处理结果标记为Sample，sampleIndex=-1；保存布局时sourceDescriptor写成`kind=sample,index=-1`。恢复调用openSample(-1)，索引归一化成示例D，而不是恢复原结果或提示缺失。

复现：32×32内存结果保存sourceDescriptor再restoreSource，返回true，得到1280×960“图像 D”。多图融合/平均等生成窗口存在实际使用入口。布局仅负责UI状态，也不能把无法持久化的内容静默替换成其他图像。

建议：增加明确的内存/派生来源类型，引用已保存项目artifact；尚未保存则标为瞬态或明确提示无法恢复，禁止伪装为Sample。测试布局、重启和保存后的重新定位。

### R07 · P1：异步处理取消、换图与实时历史缺陷仍未修复

位置：[ImageWindow.cpp:513](../src/ui/windows/ImageWindow.cpp#L513)、[ImageWindow.cpp:673](../src/ui/windows/ImageWindow.cpp#L673)、[ImageCanvas.cpp:185](../src/ui/components/ImageCanvas.cpp#L185)。

当前取消只设置标志，普通回调不检查输入revision；换图不增加任务代号，实时帧推进也不隔离历史。此前复核已经用受控探针复现“取消仍提交”“换图被旧结果覆盖”“实时撤销回旧帧”；本轮检查当前实现仍有这些路径，未将旧结果当成已修复。

建议：任务拥有独立状态和输入身份/revision；取消及内容替换无条件作废旧结果。离线处理面向冻结文档，实时算子独立维护配置与帧状态。当前职责与后续验证见[项目现状](PROJECT_STATUS.md)。

### R08 · P1：长任务仍同步阻塞UI，源维护尤其影响停止入口

位置：[StatusPanels.cpp:214](../src/ui/components/StatusPanels.cpp#L214)、[S300XComSource.cpp:293](../devices/s300_xcom/S300XComSource.cpp#L293)、[ImageWindow.cpp:541](../src/ui/windows/ImageWindow.cpp#L541)。

预热按钮直接调用DeviceManager维护，再等待厂商库future.get，直到维护完成/超时才返回UI。真实维护较长时，同一UI上的停止/关束按钮无法处理输入。图像worker的析构及新任务入口也同步join；多图工作台关闭同样等待。

源维护阻塞由调用链静态确认，未进行真实维护时长测量；图像join已由此前受控180ms任务验证。不能简单detach，因为worker捕获this并引用窗口成员。

建议：业务长任务异步化，停止与状态读取保持独立可达；独立任务所有权后回收线程，明确应用退出策略。软件停止不能代替硬件安全回路。

### R09 · P2：存储元数据写入失败被当作成功

位置：[RunStore.cpp:599](../src/acquisition/RunStore.cpp#L599)、[RunStore.cpp:629](../src/acquisition/RunStore.cpp#L629)、[RunStore.cpp:682](../src/acquisition/RunStore.cpp#L682)。

参考帧、派生图和非完成终态忽略atomicWriteJson返回值；finalizeNonCompleted还忽略尾块提交错误，并总返回none。上层finishRun也不检查其结果。

复现：在隔离临时项目中使manifest目标不可写，finalizeNonCompleted仍返回ok。可造成界面终态/审计与磁盘记录不同，或有二进制而缺来源/算法元数据。

建议：逐层传播落盘错误，保留原失败和后续收尾错误；不能因原任务已失败就忽略保存失败。增加每个元数据/rename/manifest边界的故障注入。

### R10 · P2：预设保存失败仍改变内存目录

位置：[ProcessingPresetStore.cpp:434](../src/processing/ProcessingPresetStore.cpp#L434)、[ProcessingPresetStore.cpp:494](../src/processing/ProcessingPresetStore.cpp#L494)。

增删预设/配方先修改当前vector，再调用save；QSaveFile只保护磁盘原子写入，失败不会回滚内存。用户收到失败后，失败对象仍可能出现在后续列表中，并被下一次成功保存顺带持久化。

复现：阻止创建保存目录，saveRecipe返回false，但配方总数从3变4。

建议：构建候选目录、写入成功后交换，或失败时完整回滚；覆盖新增、覆盖、删除、导入及重启一致性。

### R11 · P2：扫描接受与实际焦点不一致的配方

位置：[AcquisitionService.cpp:196](../src/acquisition/AcquisitionService.cpp#L196)、[AcquisitionService.cpp:1108](../src/acquisition/AcquisitionService.cpp#L1108)。

执行准备只configure电压/电流；预检用当前实际焦点/滤片/开口验证校准，没有把recipe内对应值应用或与实际值比较。UI构建配方通常从profile填值，因此普通路径可能掩盖此问题，但公共startRun接口仍可接受不一致输入。

模拟复现：S600实际Large，提交Small配方，任务Completed，实际仍Large，recipe.json却写Small。

建议：要么通过受控准备应用并校验配方设定，要么明确拒绝与已生效组合不一致的配方；不能一部分字段只是“声明”。首帧前再次核对实际值及匹配校准。

### R12 · P2：所谓不可变扫描配方快照没有完整保存

位置：[RunStore.cpp:325](../src/acquisition/RunStore.cpp#L325)。

recipe.json手工列出部分字段，遗漏framesPerProjection、explicitAnglesDeg、rotationDirection、keepXRayOnBetweenSteps、continuousAngularVelDegPerSec、线阵轨迹、slicePositionsMm、linesPerAngle及trigger等。上述字段真实参与执行，缺失后不能还原实际扫描策略；文件有SHA也无法补回未写入的信息。

建议：使用单一版本化全量序列化契约，测试每个非默认字段的保存/读取往返；输入配方、执行计划及实际硬件值分别追溯。

## 验证记录与边界

- 本轮Release构建：`cmake --build --preset windows-msvc-release --parallel 4`成功（no work to do）。完整`ctest --preset windows-msvc-release`为5/5程序、77项GoogleTest通过，62.11秒：10框架、17迁移、26采集、17处理、7视觉。
- 当前新增验证使用`out/acceptance/project-review-20261130/probe.cpp`，复用当前Release编译参数和库，QStandardPaths测试模式及QTemporaryDir；所有Runtime均`useRealHardware=false`，模拟身份测试仅包装快照，不请求真实COM、SDK或出束。
- 新探针复现：切换故障锁定丢失、扫描停止未知仍完成、损坏chunk/缺索引仍完成、内存图错误恢复、预设失败变内存、终态写入失败返回成功、多帧平均原始留存不足、配方与实际焦点不符、模拟联锁批准非模拟身份租约。前6个主断言计数6/6，其余为明确输出观测，不把9个场景误报为9个正式新增测试。
- 日志：`out/acceptance/project-review-20261130/build.log`、`ctest.log`、`probe-final.log`；临时源码、exe和日志均不提交。缺陷测试证明异常行为，不等于修复验收。
- 审查重点覆盖采集/设备管理/安全协调、RunStore、图像异步与来源/布局、预设持久化、相关UI调用链；兼查框架注册与恢复事务、编解码和独立设备库边界。不是逐行穷尽所有第三方、每种算法或SDK分支。
- 本轮没有重跑Debug、独立SDK契约和安装consumer；没有连接真实设备、真实联锁、维护或出束，没有新UI改动或人工视觉验收。通过的模拟回归不代表上述路径安全，也不能替代现场硬件回路验收。
- 保留审查开始时全部未提交修改；本轮只新增报告和文档入口，不修复、不提交或推送产品代码。

## 修复顺序与验收门槛

先R01–R03补授权来源、锁存故障和停机结果，再修R04–R06的数据完整性与来源；R07–R08按独立任务生命周期处理。R09–R12补原子内存提交、错误传播及配方契约。每项先加能失败的正式回归，再修复；模拟通过后按适用范围执行SDK/真机验收，不以修改测试预期掩盖缺陷。
