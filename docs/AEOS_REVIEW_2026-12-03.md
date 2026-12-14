# AEOS 实现复审与修复

2026-12-03。审查基线为 `a32a64e4` 之上的 AEOS 未提交实现，原有工作区改动及设计文档均保留。本次未提交 Git、未连接硬件、未修改 COM 注册或出束。

## 结论与符合性

原实现不能判为完整符合方案：存在错误排除低功率点、漏查局部质量条件、旧位置通过标记被沿用、取消遗留租约，以及正常停止后无法应用结果等缺陷。下列问题已直接修复，新的验收范围见文末。两种模式的共同目标、独立最低电压结果、原始数据留存和安全预检继续保留。

软件支持范围仍明确限定 S300＋4343HE 面阵、预先批准的步进 CT 重建协议。S600、线阵、连续 CT 协议与缺少 SDK/真实运动/安全确认的部署返回 Unavailable，不将模拟视为真机实现。真实 CT 质量/焦点/功率及现场耗时未验收，因此不能宣布整个硬件方案或 ISO 符合性认证完成。

## 主要发现与修复（P1 为高优先级）

| 级别 | 原问题及触发条件 | 修复与证据 |
| --- | --- | --- |
| P1 | 完整搜索用一次投影的电流外推失败直接跳过未测点。原始峰值随电流的简单缩放含暗偏置、噪声及剪切，可能把实际合格点排除，甚至错误报告网格无解 | [AutoExposure.cpp](../src/acquisition/AutoExposure.cpp)：完整模式逐个实测尚未被同电压更低功率合格解支配的电流；只有实际、可判定排除才可给网格证明。快速外推只作启发，不给穷尽证明/无解；未回访人工位置的预测也不能作为完整排除证据。`CompleteSearchMeasuresPointsExcludedByAnInaccurateCurrentExtrapolation` |
| P1 | 质量模型只选最小透射率的单个节点；其他局部区域或不确定度跨越的节点可有更差 CNR、对比度或分辨率 | [AutoExposure.cpp](../src/acquisition/AutoExposure.cpp)：聚合材料局部窗口透射区间及上下不确定度，要求模型连续覆盖，取全部相关节点最不利的 SNR/CNR/对比度/分辨率界。拒绝含 NaN 的帧、位深/饱和阈值错配及非线性实机平场。`QualityChecksMaterialRangeAndUncertaintyInsteadOfOnlyTheDarkestBin` |
| P1 | 仅用滑动均值可稀释较小连通低信号区；自动工件 ROI 也只覆盖最暗单块 | 自动识别改为材料块包围区，空气框选在其外；评价增加坏点排除后的低信号连通域，最小面积由工艺档案 `minLowSignalAreaPixels` 指定。测试包含 2×2 暗区嵌在 5×5 分析窗口的反例。材料不足或无可靠空气/匹配平场时不继续给合格结论 |
| P1 | 新候选最终复核遇到预算结束时，未访问的旧位置可能仍带旧参数的 verified 标记；后续单点复核可误把全部位置视为新参数已验证 | [AutoExposureSession.cpp](../src/acquisition/AutoExposureSession.cpp)：追加、刷新、重选 ROI 清空候选及标记；每轮复核先清标记，再按位置 ID、ROI 坐标/版本/参考 epoch、实际 kV/μA 从原始测量重建。最近的失败覆盖早期通过。`ExpiredFinalReviewCannotCarryOldVerifiedFlagsIntoANewCandidate` |
| P1 | 探测器 stop 会把活动 acquisitionEpoch 清零，而应用参数却要求它等于最后曝光 epoch，导致正常停止后的应用被误拒；旧测试只检查关束未检查应用成功 | [DomainTypes.h](../src/acquisition/DomainTypes.h)、[VarexD4343Adapter.cpp](../src/acquisition/VarexD4343Adapter.cpp)：增加持续递增的 contextRevision，连接/配置/启动尝试使其递增，正常 stop 不清零。AEOS 检查并记录该上下文版本。原闭环测试补充应用后 Completed 断言；模式更改再恢复也必须使证据失效 |
| P1 | Ready 切换附近取消时，工作线程仍标 busy，取消只置标志；线程随后退出但准备租约仍占有 | [AutoExposureSession.cpp](../src/acquisition/AutoExposureSession.cpp)：取消决策和空闲发布原子协调；工作线程回调内取消不自 join。两侧 publication 边界均有确定性测试 `CancelAtBothReadyPublicationBoundariesReleasesTheLease` |
| P1 | 组合切走再切回后，旧位置复核可重新取得租约并覆盖 pairGeneration，从而重新认可旧证据 | 追加/开始/人工复核前先检查原设备代次、档案及几何/标定和探测器上下文。Fault、Ready、NeedsRegions 等状态不能绕过准备复核旧候选。`PairSwitchBackCannotRevalidateThePreviousRun`、`DetectorModeChangedAndRestoredInvalidatesFrozenRoi` |
| P2 | 先等待探测器 stop 才关源；异步停机只看瞬时反馈；半自动阶段可能未停止已知仍在移动的轴 | 先请求关源，再停探测器及已连接运动；在命令期限内等待反馈，失败保留 FaultLocked。每帧检查静止状态和有限数位置/曝光反馈，不能用未知角度或 NaN 冒充测量 |
| P2 | 报告写盘失败时未必终结 RunStore，下一次准备可能反复进入旧故障；非标准异常和工作线程回调取消故障可能只更新界面、不更新结果/报告状态 | 不论报告成功与否均尝试失败收束，关闭当前存储会话。统一异常处理，清除候选，更新快照与报告状态。`MidRunWriteFailureStopsAndDoesNotPoisonTheNextSession`、`NonStandardExceptionKeepsSnapshotAndStoredReportInFaultState` |
| P2 | 拟合工具允许发布超出所有采样电流范围的模型，焦点/分辨率最大值却只来自较小电流样本 | 拒绝声明范围超出拟合和验证采样包络的档案；原标定测试增加外推范围拒绝用例。工具仍不能代替外部工艺签发 |
| P1 | 源参数应用完成到 UI 同步配方之间，当前档案可能被替换，UI 却把新档案的扫描配置与旧推荐混用 | 应用尾部再次检查上下文；UI 只有在当前档案摘要仍等于结果摘要时才同步配方，否则禁用应用并提示重新寻优。真实 UI 闭环增加此交接窗口反例 |

## 其他方案补齐

自动模式增加当前角度的有界初步联合寻优（最多总预算的 10%，且不超过 10 秒），再采样全角度。快速约束集合包括低透射、高峰值及低质量裕量位置。已有同会话、同 ROI/参数的真实预扫描数据可用于搜索，最终覆盖复核仍重新实拍。测量增加 purpose，区分 pilot/scout/search/verification/manual-review，避免把初寻优辅助帧当作正式预扫描覆盖证明。

有效数据但信号不足与结构错误分开：`validStatistics` 表示帧/参考/选区已能计算统计，曝光不足或时间噪声不可测只使当前参数未确定，不因最小电流的黑区域直接暂停整个升压搜索。错误背景、尺寸、帧代次或非原始数据则回到准备。

## 工程与数据兼容

新增 maxTransmission、validStatistics、detectorContextRevision、purpose 为结果 JSON 的追加字段；现有 raw chunk 和 catalog 格式不变。`minLowSignalAreaPixels` 为 profile schemaVersion=1 的可选追加字段，旧文件缺少时默认 4，实机必须按目标尺度和坏点特性标定。仅新增 QtCore 业务逻辑，未添加依赖或 QWidget 到采集层。

DetectorSnapshot 的新增字段需要重新编译消费者。本机部分旧设备对象曾没有 Ninja 头文件依赖，已保留构建目录、重新编译设备包装层，以避免新旧结构布局混用；未清空标准 Debug/Release 或修改厂商库原件。

## 验收记录

环境：MSVC 14.44、Qt 6.11.0、OpenCV 4.12.0、ITK 5.4.4，默认模拟。源和探测器未连接真实硬件。库资料沿用本机头文件与原接口；没有新增外部依赖。

| 检查 | 实际结果 |
| --- | --- |
| Release 全构建 | 通过，`out/aeos-review-delivery-build.log` |
| 最终独立串行根 CTest | 7/7，126.18 秒；`out/aeos-review-serial-release-ctest.log`，执行前已等待其他桌面测试退出 |
| AEOS 专项 | 21/21（原 Aeos 13 项＋AeosReview 8 项），包含 2×2 连通暗区、模式改回、取消两侧边界、旧标记、应用交接；根 CTest 的 LastTest.log |
| Debug 全构建及关键回归 | 全构建通过，`out/aeos-review-final-debug-build.log`；Release 桌面测试退出后串行执行 CtAutoExposure/CtAcquisition，2/2，57.10 秒，`out/aeos-review-final-debug-ctest.log`。未重复 Debug 全量视觉矩阵 |
| 档案 CLI | 最终 simulation-template、validate 均退出 0；`out/acceptance/aeos/review-profile.json` |
| 仓库检查 | `python tools/check-repository.py`、`git diff --check` 通过；没有提交构建物、真实档案或凭据 |
| 真实 Qt 视觉复查 | 已检查 `out/acceptance/aeos/{dark,font150,result-dark}.png`：框选覆盖工件、空气区在外、像素坐标保留、150% 无设置栏横向溢出，结果与模型标识清楚；密集表格横向滚动保留 |

中间失败与处理没有删除：`out/aeos-review-tests.log` 记录初次加强 epoch 检查时的回归，随后确认 stop 会清零活动 epoch，改用持续 contextRevision；`out/aeos-review-tests2.log` 的复核超时测试最初未进入目标回调，随后将测试范围固定在 220 kV，确保确定性触发超时。`out/aeos-review-final-release-ctest.log` 中 T21 的一次失败来自既有测试把 FaultLocked 当作关束回执，修正为先检查命令锁止，再在 500 ms 内等待实际 OFF，未改变生产代码的锁止/关束顺序；复验通过。

实际功率/焦点、真实 CT SNR/CNR/对比度/分辨率与标定重复性、曝光反馈的时间归属、跨显示器混合 DPI 和真机 1–3 分钟耗时仍需现场验收。不能由本次模拟通过推断这些指标已达标。
