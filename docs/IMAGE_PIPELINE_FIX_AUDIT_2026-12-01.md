# 六项图像管线修复结果复核（2026-12-01）

复核对象：`main` / `bc2fbfa6` 加当前未提交实现，包含新增 `src/imaging/` 和 `CtImagePipelineTest`。这是对 [首次实施复审](IMAGE_PIPELINE_IMPLEMENTATION_REVIEW_2026-12-01.md) 的后续核验，不覆盖原记录。只修改审查文档及忽略目录中的验证探针，不修改产品实现、正式测试，不提交或推送。

## 结论与六项状态

六个原始缺陷复现均已得到修正；新增的 R1–R6 六组回归测试通过。但补充边界复核确认两个 P2 问题，R1 和 R5 尚不能完整关闭。

| 原问题 | 结论 | 当前证据 |
| --- | --- | --- |
| R1 保存关闭丢失并发修改 | 部分通过 | 原探针现在返回关闭失败，窗口和新像素保留；提示后、保存后及批量结束前版本复核已接入。仍错误拦截实时预览刷新，见 F1 |
| R2 旧实时回调覆盖静态文档 | 通过已测场景 | 管线接收 epoch 与窗口 session token 双重校验；打开文件/RAW/内存图、管线重建已有新增回归；原探针保留新图 9000，且来源不是实时流 |
| R3 跨文档待处理请求不合并 | 通过已测场景 | 队列与文档 pending 所有权统一；A 占用时，B 提交 5 次只保留、执行 1 次；新增测试检查取消及缓冲释放 |
| R4 旧显示映射覆盖手动调窗 | 通过已测场景 | 显示、处理、测量版本分离；旧映射数据按当前映射重新准备。原窗口探针显示像素始终为 0，窗位保持 9000 |
| R5 UI 输出队列无界 | 部分通过 | 单槽邮箱使 40 帧只保留最新、统计丢弃；detach 后旧回调不展示。接收端重绑定仍有跨 epoch 清理错误，见 F2 |
| R6 提交/撤销同步全量计算 | 通过已测场景 | 大图显示准备、ROI/边缘计算移至分析通道并校验输入版本。原 4K/8 ROI 提交探针约 0ms（毫秒计时分辨率），此前 411–435ms；新增用例检查提交/撤销/重做/边缘配置及迟到分析，ScratchBufferPool 已有生产调用 |

“通过已测场景”不代表覆盖任意图像、任意负载或硬件条件。R4 的 `currentConfigVersion()` 现在专指处理配置；原探针中该值不因调窗变化是正常的，不能据此继续认定旧缺陷存在。实际窗口显示结果及独立映射版本才是验收依据。

## F1 / P2：实时预览的正常刷新会使保存关闭预审永久难以通过

- 位置：[CtModules.cpp:625](../src/CtModules.cpp#L625)、[CtModules.cpp:638](../src/CtModules.cpp#L638)；退出路径见 [main.cpp:433](../src/main.cpp#L433)。
- 新预审将所有图像目标加入版本快照，包括始终不 dirty 的 LiveStream。只要保存提示框内又呈现一帧，实时文档的 `contentVersion` 和缓冲 ID 就会变化，提示结束后的统一版本复核直接返回 false。
- 当“一个未保存静态结果 + 一个持续实时预览”一起关闭/退出时，正常预览刷新不应被视为待保存的用户像素修改。当前退出流程在预审通过后才停止采集，因此无法依赖稍后的停机让预审通过。持续流下用户重复确认仍可能持续被拦截。
- 确定性复现：注册真实 ImageModule，创建脏静态图及实时图；在提示替代回调中使用实际异步管线提交并呈现下一实时帧，然后返回 DiscardAll。结果 `done=1 proceed=0 liveDirty=0`；阻止关闭的仅是实时刷新，静态图并未再次修改。
- 建议：区分可保存静态内容的修改版本与临时实时帧序号，或在预审前明确冻结展示并在取消时恢复。保留静态图的严格版本保护，不宜简单删除全部版本检查。
- 必补测试：实时预览 + 脏静态图的单容器/批量/应用退出；SaveSelected 与 DiscardAll；保存等待期间持续实时刷新；取消预审后预览仍正常且硬件流程不被误触发。

## F2 / P2：旧 epoch 通知会清掉新接收端的邮箱

- 位置：[LivePreviewPipeline.cpp:503](../src/imaging/LivePreviewPipeline.cpp#L503)。
- `setReceiver`/`detachReceiver` 已提升 epoch 并清空旧邮箱，但已排队的旧 Qt lambda 执行时，先将 `uiNotificationPending_` 设为 false；检测 epoch 不一致后仍执行 `latestOutput_.reset()`。此时这个邮箱可能已经属于新接收端，旧通知实际删除了新结果。
- 确定性复现：为接收端 A 提交帧 1 并等待计算完成，不消费 Qt 事件；detach 后绑定 B，提交帧 2 并等待完成；再消费事件。A 收到 0 次（正确），B 也收到 0 次（错误），新邮箱已为空。有限帧采集结束或暂停后若无后续帧，新的接收端将一直没有最后结果。
- 建议：在持锁状态下先检查 epoch；旧 epoch 回调应立即无副作用返回，不能修改当前代次的 pending 标志或输出槽。也可把通知和邮箱状态一并绑定其所属 epoch。
- 必补测试：同一管线 setReceiver 重绑定、detach 后再绑定，旧通知先于新通知执行；B 必须收到帧 2，且不因旧通知而丢弃邮箱或产生多余通知。

## 实际验证

环境：Windows / MSVC 14.44 / Qt 6.11.0 / OpenCV 4.12 / ITK 5.4.4。沿用预设，使用隔离测试目录；Qt 测试与验证探针串行执行。

```powershell
cmake --build --preset windows-msvc-release --parallel 4
ctest --preset windows-msvc-release
cmake --build --preset windows-msvc-debug --parallel 4
ctest --preset windows-msvc-debug -R "CtImagePipeline|WorkbenchKit"
```

- Release 构建成功（无待构建目标），6/6 CTest、109 个 GoogleTest 全部通过，72.35 秒（11/17/26/17/31/7）。
- Debug 构建成功（无待构建目标），WorkbenchKit / CtImagePipeline 专项 2/2 CTest、42 个 GoogleTest 全部通过，20.76 秒。本轮未重跑 Debug 全量其余四个测试程序。
- 原始探针按当前源码重新编译、链接，没有运行旧可执行文件。日志和探针只保留在 `out/acceptance/pipeline-fix-audit-20261201/`。

```text
QUEUE pendingB=1 expected=1
QUEUE executedB=1 expected=1
LIVE processed=1 beforeEvents=9000 afterEvents=9000 live=0
STOPPED_LIVE loaded=1 afterEvents=9000 live=0
SAVE_RACE done=1 dirtyBeforeClose=1 closed=0 exists=1 savedPixel=3100 newestPixel=9200
UI_BACKLOG beforeEvents=0 afterDetachEvents=0
UI_SYNC_COMMIT elapsedMs=0 roiCount=8 size=4096x4096
UI_MAPPING beforeEvents=0 afterEvents=0 uiCenter=9000 expectedDisplay=0
REBIND oldCount=0 newCount=0 expected=0,1 pending=0
LIVE_CLOSE done=1 proceed=0 liveDirty=0 expectedProceed=1
```

本次未重新进行人工全屏/DPI 矩阵、真实设备或 GPU 验收。现有测试通过不覆盖 F1/F2；应补入正式回归后再关闭相应问题。
