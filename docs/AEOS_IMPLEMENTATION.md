# AEOS 自动与半自动曝光寻优

2026-12-03。入口：“设备 → 采集与安全 → 曝光寻优”（`ct.acq.aeos`）。原始 `Industrial_CT_AEOS_Design_V1.0.md` 保留为方案输入。

2026-12-03 AEOS 复审缺陷已全部修复并合入（原复审文档 `AEOS_REVIEW_2026-12-03.md` 已于 2026-12-20 归档至 Git 历史）；2026-12-08 的最新主线集成记录见本文末尾。下方早期验收记录作为历史保留，不能替代新版本验收。

## 质量与搜索

共用无 QWidget 的质量评价/联合搜索核心。先满足穿透、未饱和、CT SNR/CNR/目标对比度预测下界、分辨率预测上界和设备约束，再比较 `kV×μA/1000` 靶功率估计。最低有效电压独立维护，可与最低功率组合不同。功率不是焦点实测，焦点档位/尺寸与分辨率保守界来自签发档案。

投影实测最不利局部透射率、信号、时间噪声、全帧饱和及峰值。空气 ROI 配合匹配暗平场检查遮挡/不均匀并辅助归一化，不能替代平场。局部滑动窗口结合低信号连通域，后者使用档案 minLowSignalAreaPixels 控制最小面积，不稀释小块不穿透区域。自动工件框覆盖识别出的材料范围，质量评价覆盖全部材料窗口透射区间与双侧不确定度，取所有相关模型节点的最不利界。显示窗宽窗位/平移/缩放不改变测量像素。

CT SNR、缺陷 CNR、目标对比度及分辨率来自独立重建验证的模型，不能用工件—空气投影对比冒充缺陷 CNR。噪声模型为 `σ_CT²=(a/I+b/I²+c)×varianceFactor`，系数非负，使用保守信号/对比边界。`modelRelativeTolerance` 为工艺标定的透射率相对不确定度界，穿透及节点选择使用 `T_lower=T_measured×(1-bound)`。模拟阈值不能用于真实工件。

首版质量档案绑定面阵步进 CT，增加 `projectionCount` 和 `scanSpanDeg`，与帧率/平均帧/重建协议共同限定模型适用工况。界面在应用前展示投影数和角度；确认应用会同步对应步进 CT 配方，仍不启动采集。手动修改曝光、投影数、平均帧、角度范围或流程类型后，清除配方对 AEOS 档案的绑定，质量结论不再适用于修改后的配方。连续 CT、线阵及其他重建协议不能借用此档案的质量证明。

快速默认 180 秒，先覆盖初始电压附近两侧和网格端点，再补测其他标定点；不假设全域单调。完整搜索逐个实测电流，直到找到同电压更低功率合格解后才省略被支配点；快速模式可用电流外推筛选，但不能据此给穷尽证明或无解。预算不含人工准备，预留推荐组合、最低电压的覆盖复核及运动时间；安全收束不被预算打断。完整搜索仍有用户设定的时间上限，只有实测/可判定网格排除证据充分才给证明；不是连续全域最优。模型缺失或预算耗尽返回未确定；未回访人工位置的预测不能作为完整排除证据。

## 操作流程

1. 选择模式、档案、初始 kV、搜索策略及预算。准备会话独占租约，核对设备/几何/标定/滤片/焦点/联锁，从最低合法电流试拍并冻结原始参考帧。
2. 半自动用户定位并框选 B/O，确认固定后提交。准备态软件调角经业务服务先停采、关束，定位稳定后重取帧；也可在准备前用现场机构或原设备面板定位。无可信编码器只允许档案批准的静态工况，角度记录为空，不伪造 0°。自动识别不替代半自动人工确认。
3. 开始后均自动联调电压和电流。半自动寻优不发自动旋转定位。自动按档案角度间隔（默认 15°）采样，快速搜索选择低透射/高峰值位置，最终重测全部实际预扫描角度；新限制在剩余预算内扩大约束重搜。不宣称有限预扫描覆盖全部正式投影。
4. 半自动完成后可人工移到另一位置，追加位置并重新框选，各自保留 epoch/ROI 版本。旧位置仅以同电压数据进行预测筛选，旧参数通过记录不能冒充新参数实拍。推荐改变后待复核位置禁止应用；用户返回所选位置复核，已知角度及其他轴位置不一致会拒绝。
5. 结果分别报告低功率组合与最低有效电压、质量依据、位置/ROI/电压覆盖和证明程度。用户确认工件/配置未改变后，重新核对设备/档案/几何/标定/探测器代次与模式，预检、应用源参数并保持关束。采集配方同步曝光、平均帧、帧率和模式；正式采集另行启动及预检。

取消、联锁、帧错误、写盘失败或上下文变化都安全收束。停机未确认保留 FaultLocked。准备态也通过单活动任务租约，UI 不直接调用设备 SDK。活动会话关闭窗口时先请求停止，等待确认才关闭。

## 接口与持久化

`AutoExposure.*` 定义 profile/reference/result、ROI 评价和纯搜索；`AutoExposureSession.*` 负责准备/搜索/复核/应用及设备安全。`AcquisitionService::autoExposure()` 协调停止和退出；`CalibrationCatalog` 管理导入与语义摘要；`AutoExposureDialog` 复用 ImageCanvas；`AeosProfileTool` 提供标定工具。采集层无 QWidget，未新增第三方依赖。

请求含模式/策略/档案身份/起始电压/预算/可选电压范围。结果含完成、待复核、未确定、无解、取消、故障及不可用，功率/电压各有证明字段。每条测量保存位置、参数代次、原始 run ID/起始序号/帧数、ROI 和实测/预测标识。

每个会话或追加/复核 pass 有独立 RunStore 目录。`aeos-context.json` 保存固定条件与完整档案快照；`auto-exposure.json` 为 schemaVersion=1 结果/覆盖报告。原始帧沿用 chunk/索引/SHA-256，每帧记录实际曝光/位置/代次及校准摘要。manifest 增加 `sessionType=AutoExposure`、报告和上下文摘要，恢复校验。RunStore 的 Completed 只说明数据完整收束，质量看 AEOS 报告。多个 pass 相互关联，不把变参数试拍冒充正式统一曝光扫描。

导入档案在当前运行会话登记，文件持久保存，重启后重新导入；真实档案/厂商标定/机器配置不入 Git。

## 标定工具与格式

```text
AeosProfileTool simulation-template synthetic.json
AeosProfileTool validate profile.json
AeosProfileTool pack-reference width height reference-uA dark.f32 flat.f32 bad.u8 output.aeosref
AeosProfileTool build manifest.json profile.json
```

模板明确标记模拟。真实档案须填设备序列号、几何版本、固定模式/帧率/平均帧/滤片/焦点、重建协议、签发人/有效期、目标尺度、质量阈值、负载/分辨率/焦点界、透射率范围/不确定度及独立证据。工具检查一致性，不能证明试块真实性或替代签发。

参考输入为紧密小端 float32 暗/平场均值、逐像素 0/1 字节坏点图。`AEOSREF1` 格式：8 字节 magic、两个 uint32 小端尺寸、dark float32、flat float32、bad uint8；工具输出 SHA-256。节点参考电流须与平场匹配。真实 JSON 仅接受同目录参考文件名，拒绝路径穿越/符号链接/缺失文件，校验长度/值/摘要。

拟合清单沿用完整 profile schema，增加与 nodes 等长的 `calibrationGroups`。每组 fit 至少三个不同电流，validation 至少两个不同于拟合电流的独立样本；条目字段为 `currentMicroAmp`、`ctNoiseStd`、`meanAttenuation`、`contrastDelta`、`contrastRatio`、`resolutionUm`、`focalSpotUm`。统计必须来自批准的重建/试块流程。工具拟合非负噪声系数、取保守信号/对比/分辨率界，独立验证超界拒绝发布；输出与清单/参考同目录。

## 验收与限制

专项 `CtAutoExposureTest` / CTest `CtAutoExposure` 覆盖帧/ROI/噪声/饱和/坏点、穷举对照、两模式共用评价、最低电压/功率分离、标定/路径/摘要、半自动不旋转、自动覆盖、追加位置、配置失效、取消/联锁/写盘/停止反馈和真实 Qt 坐标交互。截图在 `out/acceptance/aeos`，生成物不提交。实际运行结果在后续验收记录中填写。

首版执行器限定 **S300＋4343HE 面阵组合**，其他组合 Unavailable，模拟档案不匹配真机。本机 4343 SDK 头文件缺失，运动/安全真实接口未现场确认；本次不连接硬件、不改 COM 注册、不出束。真实 CT SNR/CNR/对比度/分辨率、重复性、实际焦点/功率、跨屏混合 DPI 和真机 1–3 分钟耗时仍待现场验收。

方案依据：[ISO 15708-2:2025 节选](https://cdn.standards.iteh.ai/samples/87454/bb460b0d8c094ea09eba5d527f1e6c45/ISO-15708-2-2025.pdf)、[ISO 15708-3:2025 页面](https://standards.iteh.ai/catalog/standards/iso/a970eac7-18fd-4082-b5bb-5ff3a193779c/iso-15708-3-2025)。未进行标准符合性认证，工艺阈值须按适用要求验证。

## 本轮软件验收记录

2026-12-03，MSVC 14.44、Qt 6.11.0、OpenCV 4.12.0、ITK 5.4.4。Context7 工具当前不可用，使用项目既有接口及本机 SDK/头文件编译核对；未引入新的库 API 或依赖。

| 检查 | 实际结果与证据（本机 out，不提交生成物） |
| --- | --- |
| Release 全构建 | 通过；`out/aeos-current-release-build.log` |
| Release 根 CTest，`-j 1 --output-on-failure` | 7/7 通过，109.92 秒；`out/aeos-current-release-ctest.log` |
| AEOS 专项 | 13/13，含鼠标框选/原始像素坐标、150% 字号无横向溢出、结果/报告页；根 CTest 的 CtAutoExposure 与 `out/aeos-result-ui-test.log` |
| Debug 全构建 | 通过；`out/aeos-current-debug-build.log` |
| Debug 核心回归 | 6/6，195.77 秒，`out/aeos-final-debug-ctest.log`；随后仅调整会话参数在界面的同步，最终 AEOS＋采集 2/2，33.74 秒，`out/aeos-current-debug-ctest.log`。最终未重复 Debug 全视觉矩阵 |
| 档案 CLI | simulation-template、validate 退出 0；独立拟合/验证与越界引用由专项测试覆盖 |
| 输入/仓库检查 | `python tools/check-repository.py` 与 `git diff --check` 通过，无新增凭据或生成物入库 |
| 真实 Qt 截图 | `out/acceptance/aeos/{dark,light,compact,font150,result-light,result-dark,report}.png`，已人工视觉检查：选区语义、明暗主题、窄窗/150% 字号、模型/实测区分、功率/电压独立结果。密集结果表使用横向滚动，长组合选项可展开查看 |

中间失败保留：首次构建的 MSVC 14.44 编译器与 14.51 INCLUDE 不匹配；修正开发环境后通过。既有 Ninja 缓存的部分对象为零头文件依赖，新增画布成员后混用旧布局对象引发 UI 堆异常；对项目源/测试重新编译恢复依赖跟踪，随后全量回归通过（`out/aeos-verified-ctest.log` 保留原失败，`out/aeos-consistent-ctest.log` 为修复后结果）。无编码器测试改为明确禁用轴配置，避免误以为模拟默认轴未回零。150% 设置栏曾有横向溢出，现按内容最小尺寸和叠放表单修复并回归。

完整重编译另发现既有 `EnhancementAlgorithms.cpp:529` 的 C4456 局部变量遮蔽告警，本任务未修改该文件，不将全项目称为零告警。以上均为模拟软件验收，不能替代真实工件和硬件现场验收。未提交 Git。

## 2026-12-08 主线集成交付

基线为已合并 PR #3 的 `da371a8b`。原 `a32a64e4` 工作区内的 AEOS 实现保留在原目录，交付在独立 `codex/aeos-exposure-optimization` 分支整理；生成物、真实档案与凭据不进入提交。

- 将旧 `CtModules.cpp`、`StatusPanels.cpp` 和 `ImageCanvas.cpp` 的接线分别迁入 `DeviceModule.cpp`、`AcquisitionControlPanel.cpp` 和 `ImageCanvasOverlayPainter.cpp`，沿用新主线的稳定 pageId、内嵌 SVG 图标、任务进度和模块边界。
- AEOS 准备、ROI、定位、搜索、复核及应用均要求未锁屏的 Engineer/Admin；工作线程继续检查权限，失权或锁屏时安全取消。停止始终可用，界面在角色改变时同步禁用控制。
- 结果参数仅同步工程师可编辑的步进 CT 配方；操作员仍受服务端已批准配方精确匹配限制，不自动批准或启动扫描。
- 构建入口为 `CtAutoExposureTest` / CTest `CtAutoExposure` 与 `AeosProfileTool`；继续采用原始帧、报告、上下文摘要和版本化持久化格式。

本次独立验收（MSVC 14.44、Qt 6.11.0、OpenCV 4.12.0、ITK 5.4.4，Release，默认模拟）：

| 检查 | 实际结果与本机证据（均在独立工作树 `out/`，不提交生成物） |
| --- | --- |
| 全构建及最终增量构建 | 通过；`aeos-build.log`、`aeos-final-build.log` |
| 串行根 CTest | 8/8 通过，184.66 秒；`aeos-ctest.log` |
| AEOS 专项 | 22/22 通过，49.62 秒；包括权限、锁屏、角色切换后的配方证据清除及原 21 项算法/安全/真实 Qt 交互回归 |
| 档案 CLI | `simulation-template` 与 `validate` 退出 0；`aeos-profile-{template,validate}.log` |
| 主程序启动与截图 | `CTStudio --ui-snapshot ... --no-restore --lang zh_CN` 退出 0，20/20；`acceptance/aeos/app-verified/report.txt`，已检查设备 Ribbon 上的曝光寻优入口与权限呈现 |
| AEOS 运行截图 | 已视觉检查 `acceptance/aeos/{dark,light,compact,font150,result-dark}.png`：ROI 标记、原始坐标、明暗主题、窄窗/150% 字号及结果表滚动正常；开始/停止始终可达 |
| 仓库与暂存检查 | `python tools/check-repository.py` 578 个文件通过；`git diff --cached --check` 通过 |

完整构建出现的 3 条既有告警为第三方 ADS `C4834`、`EnhancementAlgorithms.cpp` 的 `C4456`、`DockKeyboardNavigator.cpp` 的 Qt 废弃 API `C4996`，不将本轮称为零告警。未重跑 Debug 或跨显示器混合 DPI 验收。AEOS 专用窗口/业务报告沿用中文文案，新增 Ribbon 入口及配方提示接入现有中英目录，不宣称完整英文覆盖。原有实机能力、质量模型、物理焦点与现场耗时限制仍适用。
