# CTStudio 在线/离线统一重建会话协议（`ctstudio-recon-session/v1`）

> 关联 PR：#20（统一 LLNL/LEAP 重建架构）及依赖 PR（在线增量投影源、TX `tau` 偏置与螺旋层段调度）。  
> 适用范围：采集机 A → 重建机 B 有线传输落盘后的在线增量重建、扫完补齐校验与离线重算；圆周 CBCT、TX 偏置 CBCT 与螺旋 Helical 共用本协议；VG 仅作为兼容导出，既有旧离线目录格式（`.rvct` / `header.ini` / `output-geometry.json` + `Angles.csv` / TIFF / RAW）继续完全兼容。

---

## 1. 双机职责边界与故障隔离

| 角色 | 职责 | 严禁越界 |
| --- | --- | --- |
| **采集机 A** | 控制硬件采集，本地磁盘完整暂存原始帧；通过千兆有线网络发送与断点补传 | — |
| **B 端接收与归档服务** | 校验网络包，分离保存**原始帧归档**与**多帧平均后的有效重建投影**；按 `.part` → 原子 `rename` 写盘后，追加 `projections.committed.jsonl`；扫描结束/中止后原子写 `session_final.json` | 归档确认必须独立于算法进度，重建算力落后不得阻塞接收与落盘 |
| **B 端重建核心（`src/processing/recon/`）** | 无网络、无设备控制、无 `QWidget`；**只读** B 端本地 3 个会话文件与所引用的图像/标定文件；支持同目录多个独立重建会话（`Committed` 水位归属投影源，`Processed` 进度归属各独立会话） | 不直接处理网络连接或控制硬件；不改写 B 端归档目录内的会话文件与原始投影 |

---

## 2. 目录布局与原子提交规则

```text
<runDir>/
  scan_session.json              # [必需] 扫描启动前原子写入，全程不可变
  projections.committed.jsonl    # [必需] 逐行 UTF-8 JSON，每行 1 条已校验原子落盘的有效投影
  session_final.json             # [结束/中止后写入] 扫描封印清单（绑定会话头与提交日志摘要）
  Projections/
    Proj_000001.tif              # 有效重建投影（或 .raw；多帧平均后仅产出 1 张）
    ...
  Calibration/                   # [推荐] 本次扫描冻结的暗场/平场副本（只读）
    dark.tif
    flat.tif
```

### 原子写与半写行容错
1. 图像文件、标定文件、`scan_session.json` 与 `session_final.json` 必须先写临时 `*.part` 文件并刷盘，再原子 `rename` 至目标路径。
2. `projections.committed.jsonl` 为追加写日志，每条记录以 `\n`（或 `\r\n`）结尾。重建端刷新读取时，若末行**缺少换行符**或**处于半写未闭合状态**（如写到一半的 JSON 片段），必须**忽略该未完成尾行并保留偏移量待下次 `refresh()` 重试**，严禁将其误判为冲突或崩溃。
3. 所有 `relativePath` 必须是相对 `<runDir>` 的规范相对路径，严禁包含 `..`、绝对盘符或 UNC 路径（路径穿越硬拒绝）。

---

## 3. `scan_session.json` 规范（扫描级不可变头）

### 3.1 顶层结构
- `schema`：`string`，固定 `"ctstudio-recon-session/v1"`
- `schemaVersion`：`int`，固定 `1`
- `runId`：`string`，本次扫描全局唯一标识
- `scanKind`：`string`，取值 `"CircularCBCT"` | `"TxOffsetCBCT"` | `"HelicalCBCT"` | `"FanBeam"`
- `stationCalibrated`：`bool`（可选，默认 `true`）；当显式为 `false` 时表示当前工位尚未完成正式标定——允许完整归档、投影散列校验与切片预览验片，但 `verifyFinalManifestIntegrity()` 与 `finalizeAndVerify()` 在完成图像 SHA-256 核验后严格拒绝发布正式结果（`publishable = false`）；旧数据缺失该字段时保持原规则（默认 `true`）
- `coordinateSystem`：坐标系与单位声明（固定 `"RightHanded"`, `"mm"`, `"deg"`, `"TopLeftPixelCenter"`, `"+ColRight"`, `"+RowDown"`, `"+Upward"`）
- `plannedTrajectory`：计划轨迹（**全程锁定**，在线重建绝不按当前到达帧数重分全圈角度）
- `geometry`：几何与标定版本（含 TX 三元组、4343HE 多模式探测器与方向/ROI 映射）
- `intensity`：强度域、已应用校正项与冻结暗平场摘要
- `validationPolicy`：可配置校验容差（仅作本会话校验参数，**不得将示例值硬编码为设备默认值**，现场标定后由设备配置写入）

### 3.2 4343HE 多模式与防重复校正（`geometry.detector` 与 `intensity`）
- `detector.model`：探测器型号（如 `"Varex4343HE"`）
- `detector.modeId`：`string`，探测器工作模式编号（如 `"Mode0_1x1_Full"` / `"Mode2_2x2_HighSpeed"`）
- `detector.binX`, `detector.binY`：`int`（`>= 1`），探测器水平/垂直合并倍数
- `detector.rawWidth`, `detector.rawHeight`：`int`，当前模式原始输出宽高（像素）
- `detector.pixelWidthMm`, `detector.pixelHeightMm`：`double`，合并后的有效像元间距（mm）
- `detector.configuredFrameRateHz`：`double`，配置采集帧率（Hz）
- `detector.clockwiseDegrees`：`int`（`0 | 90 | 180 | 270`），与 `DetectorImageMap` 一致
- `detector.flipX`, `detector.flipY`：`bool`，旋转后的水平/垂直翻转
- `detector.roi`：`[x, y, w, h]`，方向变换后的裁剪窗口（像素）
- `detector.opticalPrincipalPointRawPx`：`[u0_raw, v0_raw]`，**未变换未裁剪**原始探测器上的光轴主点（像素中心坐标）
- `detector.principalPointOutputPx`：`[u_out, v_out]`，经 `DetectorImageMap`（旋转/翻转/ROI 裁剪）映射到当前投影图像后的光轴主点；重建端会按 `raw -> output` 映射公式自动复核，不一致时报错拒绝，防止主点与裁剪偏移重复计入
- `detector.corResidualPx`：`double`，当前投影图像列坐标下的机械/热漂移 COR 残差（像素），与光轴主点和 TX 偏移严格分离
- `detector.detectorTiltDeg`：`double`，探测器面内倾角（度）
- `intensity.domain`：`"RawCounts"` | `"DarkFlatCorrected"` | `"LineIntegral"`
- `intensity.pixelType`：`"UInt16"` | `"Float32"` | `"Int16"` | `"UInt32"`
- `intensity.storageContainer`：`"tiff"` | `"raw"`
- `intensity.endianness`：`"Little"` | `"Big"`
- `intensity.headerBytes`：`int`（`raw` 容器文件头字节数，默认 `0`）
- `intensity.validBits`：`int`（有效位深，如 `14` / `16`）
- `intensity.appliedCorrections`：
  - `offsetApplied`：`bool`（采集/接收端是否已减暗场）
  - `gainApplied`：`bool`（采集/接收端是否已做平场增益归一）
  - `defectMapApplied`：`bool`（是否已做坏点修补）
  - **防重复校正铁律**：当 `offsetApplied == true` 时重建端禁止再次减暗场；当 `gainApplied == true` 或 `domain == "DarkFlatCorrected"` 时重建端禁止再次除原始平场（若 `domain == "LineIntegral"` 则直接按线积分处理，不取 `-ln`）。

### 3.3 TX 偏置（TX 带动 TR + 工件横移、DX 固定）与方向唯一性
- 物理事实：光源与探测器 DX 固定，**TX 轴带动整个 TR 旋转台及工件沿垂直于光轴的横向平移**。
- `geometry.tx` 字段定义：
  - `txCenterMm`：`double`，旋转轴与光轴重合（对中）时的 TX 机械坐标基准（mm）
  - `txActualMm`：`double`，本次扫描 TX 实测机械坐标（mm）
  - `txMechanicalOffsetMm`：`double`（可选复核字段），必须严格等于 `txActualMm - txCenterMm`（差值超过 `1e-4 mm` 报配置冲突）
  - `txSignToDetectorU`：`int`（`+1` 或 `-1`），标定符号：**在未翻转的原始探测器坐标中**，当 `txActualMm > txCenterMm` 时，旋转轴投影沿 `+u`（列增大方向）移动取 `+1`，沿 `-u` 移动取 `-1`
  - `txPoseSource` / `txPoseTrusted`：TX 位置来源与可信标记
- **LEAP 映射与方向只应用一次原则**：
  1. 传给 LEAP `set_conebeam` 的 `centerCol` **仅包含光轴主点与 COR 残差**，绝不混入 TX 行程：
     $$\text{centerCol} = u_{\text{out}} + \Delta u_{\text{cor}}$$
  2. 设图像水平翻转因子 $s_{\text{flip}} = \text{detector.flipX} ? -1 : +1$，则传给 LEAP `set_conebeam(..., tau)` 的唯一物方偏移量为：
     $$\tau_{\text{mm}} = s_{\text{flip}} \cdot \text{txSignToDetectorU} \cdot (\text{txActualMm} - \text{txCenterMm})$$
     （当输入已经过 `DetectorImageMap` 旋转/翻转时，若标定 `txSignToDetectorU` 已按输出图像坐标定义，可在 `txSignAppliedInOutputCoords: true` 下令 $s_{\text{flip}} = +1$；**无论哪种约定，方向变换全局只执行一次，绝不重复叠加**。）
  3. LEAP 内部自动完成：源坐标 $(\mathrm{SOD}\cos\phi + \tau\sin\phi,\, \mathrm{SOD}\sin\phi - \tau\cos\phi,\, z_s)$、预滤波雅可比权 $(1 + \frac{\tau}{\mathrm{SOD}}u)/\sqrt{1+u^2+v^2}$、以及基于有符号垂距 $s(u,\tau) = (\mathrm{SOD}\cdot u - \tau)/\sqrt{1+u^2}$ 的偏置重叠加权与对称零填充。

### 3.4 螺旋轨迹与双轴（SZ / DZ）基准映射
现场已验证 TR 可与 SZ、DZ 同步运动，而 4343HE 当前处于自由运行状态（曝光时刻与轴位置硬同步尚未最终证实），因此螺旋协议显式声明并校验所有坐标约定：
- `plannedTrajectory.projsPerTurn`：`int`，计划每圈有效投影数
- `plannedTrajectory.rotationDir`：`"CW"` | `"CCW"`，与 `plannedAngularSpanDeg`、`cumulativeAngleDeg` 严格绑定符号约定（共享 `evaluateMeasuredAngularCoverage` 校验）：
  - `"CW"`：必须配 `plannedAngularSpanDeg > 0`，实测 `cumulativeAngleDeg` 严格单调递增（`+t`）；
  - `"CCW"`：必须配 `plannedAngularSpanDeg < 0`，实测 `cumulativeAngleDeg` 严格单调递减（`-t`）；
  - 矛盾组合（`"CW"` 配负跨度、`"CCW"` 配正跨度，或实测角序列与声明方向相反/冻结/缺角）显式拒绝，禁止锁定自动 COR 或发布正式结果；
  - 螺旋物方输出坐标系在 `"CW"` 与 `"CCW"` 下保持一致（同一偏心物体不发生象限翻转），CCW 水平镜像反投影严格锚定于 `ReconRoiBox::ny()` 实际采样网格 `[yMinMm, yMinMm + ny * voxelSizeMm]`，消除奇数行取整导致的 1 行偏移。
- `plannedTrajectory.angleZeroRef`：`string`，零点参考约定（如 `"TR_Home_0deg"`）
- `plannedTrajectory.helical`：
  - `enabled`：`bool`
  - `plannedPitchMmPerTurn`：`double`，计划螺距（mm/圈）
  - `plannedTurns`：`double`，计划总圈数
  - `helicalDir`：`"Upward"` | `"Downward"`（物方 Z 推进方向）
  - `zReferenceConvention`：`"FirstFrame"` | `"Midpoint"`（定义 `z = 0` 对应第 1 帧还是全扫描中点帧，**全程锁定**，在线阶段绝不随已到帧数漂移）
  - `szOriginMm`：`double`，第 1 帧（或基准点）处 SZ 基准坐标（mm）
  - `dzOriginMm`：`double`，第 1 帧（或基准点）处 DZ 基准坐标（mm）；**保留双轴初始差** $\Delta_{\text{init}} = \text{dzOriginMm} - \text{szOriginMm}$
  - `szToObjectZSign`：`int`（`+1` 或 `-1`），SZ 机械增量为正时对应物方 Z 的符号：
    $$z_{\text{source}}(k) = z_{\text{refOffset}} + \text{szToObjectZSign} \cdot (\text{szMm}(k) - \text{szOriginMm})$$
  - 逐帧校验双轴同步偏差 $|(\text{dzMm}(k) - \text{szMm}(k)) - \Delta_{\text{init}}| \le \text{validationPolicy.szDzSyncToleranceMm}$（可配置，为 `0` 表示关闭该项硬校验仅告警），超差标记不可信并禁止发布正式结果。
  - 终审前按时序核验实测轨迹（`HelicalTrajectoryValidation`）：拒绝首帧偏离计划 `szOriginMm` 基准、非均匀采样（保护固定步长/权重 Katsevich 精度）、中途反向/停滞/大跳变、角跨度与计划圈数不符，以及请求 ROI 与实测 PI 完整区间无正长度交集的情况；可复用断点摘要（`computeReconOptionsDigestSha256` `v8`，强绑定 `recon-coord-mapping/v2-helical-ccw-grid-anchored`、`cbct-weighting/v3-view1-seam-provenance`、`helical-vcenter/v1-principal-point-y`、`center-policy/v1-acq-geometry-direct`，并在启用 BHC 时附加 `bhc-effective-poly/v2` 与生效多项式系数）对跨版本、跨中心策略或启用旧版 BHC 语义的检查点直接返回 `Conflict` 拒绝复用（关闭 BHC 的 `v8` 检查点保持兼容）。**现场升级注意**：启用旧版 BHC 语义或 `v7` 及更早版本生成的暂停断点不可直接原位续算，须保留原始投影归档并在新的干净输出目录重新计算。

---

## 4. `projections.committed.jsonl` 规范（逐投影已提交日志）

每行 1 个 JSON 对象，以 `(runId, projectionIndex)` 为唯一主键（`projectionIndex` 从 `1` 开始，与现有 `Angles.csv` 一致）：

| 字段 | 类型 | 必填 | 含义 |
| --- | --- | --- | --- |
| `schemaVersion` | `int` | 是 | 固定 `1` |
| `runId` | `string` | 是 | 必须与 `scan_session.json` 的 `runId` 一致 |
| `projectionIndex` | `int` | 是 | 从 `1` 开始的有效投影编号（`1..plannedProjectionCount`） |
| `sourceFrameRange` | `[int, int]` | 是 | 原始帧起止序号（单帧时 `[k, k]`，多帧平均时 `[first, last]`） |
| `averagedFrames` | `int` | 是 | 参与本次有效投影聚合的原始帧数（`>= 1`） |
| `aggregationVersion` | `string` | 是 | 聚合/预处理算法版本标识（如 `"mean-u16-v1"` / `"single-raw-v1"`） |
| `relativePath` | `string` | 是 | 有效投影相对 `<runDir>` 路径（无 `..`/盘符） |
| `pixelFormat` | `string` | 是 | `"UInt16"` \| `"Float32"` \| `"Int16"` \| `"UInt32"` |
| `storageContainer` | `string` | 是 | `"tiff"` \| `"raw"` |
| `width`, `height` | `int` | 是 | 图像宽高，必须匹配 `detector.roi` 输出尺寸 |
| `byteLength` | `int64` | 是 | 文件精确字节长度 |
| `sha256` | `string` | 是 | 文件小写 64 位十六进制 SHA-256 摘要 |
| `appliedCorrections` | `object` | 是 | 本帧实际已应用校正（`offsetApplied`/`gainApplied`/`defectMapApplied`） |
| `cumulativeAngleDeg` | `double` | 是 | 实测累计转台角度（度，允许跨圈 $> 360^\circ$ 或负向递减） |
| `szMm`, `dzMm`, `txMm` | `double` | 是 | 本投影对应 SZ / DZ / TX 机械位置（mm） |
| `poseSource` | `string` | 是 | `"Measured"` \| `"Interpolated"` \| `"Estimated"` |
| `poseTrusted` | `bool` | 是 | 采集侧位姿可信度标记；仅 `Measured && true` 允许发布正式结果 |

### 重传去重与冲突判定规则
当同一 `(runId, projectionIndex)` 再次出现于 `projections.committed.jsonl`：
- **幂等去重**：仅当 `relativePath`、`pixelFormat`、`storageContainer`、`width`、`height`、`byteLength`、`sha256`、`sourceFrameRange`、`averagedFrames`、`aggregationVersion`、`appliedCorrections`、`cumulativeAngleDeg`、`szMm`、`dzMm`、`txMm`、`poseSource`、`poseTrusted` **全部一致**时视为安全重传去重；
- **硬冲突（`Conflict`）**：上述任意字段不一致，立即进入 `Conflict` 状态，停止后续累加并禁止发布为正式结果。

---

## 5. `session_final.json` 规范与独立完整性核验

```json
{
  "schema": "ctstudio-recon-session-final/v1",
  "schemaVersion": 1,
  "runId": "<runId>",
  "status": "Completed",
  "scanSessionSha256": "<sha256 of scan_session.json>",
  "committedLogSha256": "<sha256 of canonical deduplicated index manifest>",
  "plannedProjectionCount": 1440,
  "committedUniqueCount": 1440,
  "missingIndices": [],
  "untrustedPoseCount": 0,
  "publishable": true,
  "abortReason": ""
}
```

**强校验规则（严禁只相信 `publishable` 标志）**：
`finalizeAndVerify()` 必须独立核验全部 7 项条件，全部满足才允许返回 `publishable == true`：
1. `session_final.json` 存在且 `status == "Completed"`、`runId` 一致；
2. 本地 `scan_session.json` 实际 SHA-256 等于 `scanSessionSha256`（防止几何/标定版本被替换）；
3. `projections.committed.jsonl` 无任何冲突、无损坏行，按 `projectionIndex` 去重后的唯一集合精确覆盖 `1..plannedProjectionCount`（`missingIndices` 为空）；
4. 独立计算的规范索引清单摘要（按 `1..N` 排序每条 `index|sha256|byteLength|angle|sz|dz|tx|poseSource|poseTrusted` 的 SHA-256）与 `committedLogSha256` 一致（若存在该字段）；
5. 全部已提交投影图像文件存在且字节数/SHA-256 校验通过；
6. 全部投影满足 `poseSource == "Measured" && poseTrusted == true`，且未超出 `validationPolicy` 中配置的 TX 漂移/双轴同步容差；
7. 不存在未完成的后台补算或待全量重算项；
8. 在完成全部图像文件 SHA-256 核验后，复核可选字段 `scan_session.json.stationCalibrated`（未提供时默认为 `true`）：若为 `false`，则返回 `ok = true, publishable = false` 拒绝发布正式结果（若图像文件本身已被篡改/损坏，仍优先在步骤 5 报 `Conflict` 且 `ok = false`）。

---

## 6. 在线增量能力边界与采集侧待补字段清单

### 6.1 强度域与 `calibrationScale`（v1.1 补充）
- `intensity.domain` 明确区分 4 种语义：
  - `RawCounts`：未校正原始灰度，需冻结暗/平场或 `effectiveAirI0`；
  - `CorrectedCounts`（兼容旧值 `DarkFlatCorrected`）：采集前已完成暗/平场校正并以定量比例存储的 UInt16/Int16/Float32 计数；**严禁重复减暗场/除平场，严禁从 UInt16 位深或 ROI 猜测空气 `I0`**，必须通过 `intensity.calibrationScale.effectiveAirI0 > 0`（及可选 `zeroOffset`）换算透射率；缺失尺度时进入可诊断等待态 `WaitingForCalibrationScale` 并禁止发布；
  - `NormalizedTransmission`：已归一化浮点透射率 $T \in (0, 1]$，直接取 $-\ln(\max(T, 10^{-6}))$；
  - `LineIntegral`：线积分 $-\ln T$，直接使用。

### 6.2 ROI 裁剪、基础像元/倍率一致性与有效重建覆盖
- 采集机 A 仅传输并保存确认后的 ROI 框内校正像素；B 端绝不依赖框外全幅或二次裁剪。
- `geometry.detector` 区分 `basePixelWidthMm`/`basePixelHeightMm`（未合并基础像元）与 `pixelWidthMm`/`pixelHeightMm`（有效像元，自动核验 `base * bin`），`geometry.declaredMagnification` 自动核验与 `sddMm / sodMm` 一致性。
- `computeRoiValidReconCoverage()` 计算并上报有效重建半径、TX 重叠宽度（`sMin < 0 < sMax` 与可配置 `minTxOverlapPx`）、螺旋首尾 Katsevich 余量与 Tam-Danielsson ROI 高度截断告警。

### 6.3 B 端自动 COR 就绪条件、采集几何直用（免标定）与复核重算状态机
- `geometry.detector.corInitMode` 支持 `"PendingAuto"`（A 端无需预求 COR）与 `"LockedManual"`；求解结果持久化于本次任务 `recon_session_state.json`，永不改写 `scan_session.json`。
- **采集几何主点严格解析与「使用采集几何（原图尺寸 + ROI，免图像标定）」模式（`ReconCenterPolicy::AcquisitionGeometryDirect`）**：
  - **原协议严格校验（`PrincipalPointResolutionMode::RequireExplicit`，默认）**：`CommittedStreamProjectionSource::open` 要求 `opticalPrincipalPointRawPx` 与 `principalPointOutputPx` 均显式提供且为 2 元有限数值数组，并通过 `DetectorModeDescriptor::mapRawToOutput` 交叉核验；缺失主点数组、非数字/非法格式或主点冲突一律明确报错，严禁将缺字段静默当作 `(0, 0)`（合法显式 `[0, 0]` 正常接受）。
  - **采集几何直用模式（`IncrementalSessionOptions::centerPolicy = ReconCenterPolicy::AcquisitionGeometryDirect` / `BatchQueueItem::centerPolicy` / UI「使用采集几何（原图尺寸 + ROI，免图像标定）」）**：
    1. 无需手工修改 `scan_session.json`，也不跳过任何 SHA-256 / 清单 / 位姿 / 覆盖校验；同时兼容写入 `corInitMode: "PendingAuto"` 的新采集归档与缺失主点数组但含 `rawWidth`/`rawHeight`/`roi`/`clockwiseDegrees`/`flipX`/`flipY` 的老归档（使用 `PrincipalPointResolutionMode::AllowRawSizeMidpointFallback` 打开）。
    2. 优先使用采集端已标定 `opticalPrincipalPointRawPx` 经 `mapRawToOutput` 映射到输出坐标（`CorCenterSource::AcquisitionGeometryCalibrated`）；仅当原图主点缺失时，按当前读出模式实际 `rawWidth x rawHeight`（绝不重复 bin、重复裁剪或重复翻转）取零基中点 `((rawWidth - 1) / 2, (rawHeight - 1) / 2)` 依次经旋转、翻转、减 ROI 起点推导输出主点（`CorCenterSource::AcquisitionGeometryRawMidpoint`）；若同时提供了 `principalPointOutputPx` 则强制交叉核验，冲突或非法 ROI 立即报错且绝不静默回退裁剪图中点。
    3. 全程**零图像搜索**（不执行 `calibrateVerticalCenter`、对向匹配、锐度搜索或二阶段自动重标定，`autoCorSearchInvocationCount == 0`），首帧即锁定 `uCor = principalPointOutputX + corResidualPx`（残差为 `0` 时显式标注为几何假设）、`vCenter = principalPointOutputY`，TX 机械偏置继续走独立 `tau` 并保留完整覆盖校验。
    4. **工作台与批量正式导出强一致终审（`ReconSessionExportBridge`）**：未结束的 `ctstudio-recon-session/v1` 任务允许在工作台查看临时单层预览与正交总览，但**所有正式体数据导出（含工作台导出与批量队列导出，且覆盖 `AcquisitionGeometryDirect` / `AutoCalibrate` / `ManualFixed` 全部三种中心策略）均强制复用 `CommittedStreamProjectionSource` + `IIncrementalReconSession::finalizeAndVerify()`**，完整执行 `session_final.json`、逐帧文件 SHA-256、计划帧数、位姿可信度、TX 漂移/螺旋双轴同步、`stationCalibrated`、`calibrationScale.effectiveAirI0` 与 TX/ROI 覆盖校验（基于纯几何射线可达轴向区间 `[axialRayReachMinMm, axialRayReachMaxMm]` 严格区分锥束边缘部分覆盖与整层无射线切片，存在整层无射线切片时默认拒绝静默正式发布并在报错/元数据/批量摘要暴露有效 Z 区间与缺失层范围，仅在显式设置 `allowZeroRayUncoveredSlices=true` 时放行并落盘完整覆盖统计）；任意终审条件不满足时明确失败且严禁产出正式切片或 `recon_metadata.json`。工作台与桥接层以不可变 `(runId, scanSessionSha256)` 绑定已加载归档与后续预览/自动 COR/导出（允许同一在线会话追加已提交帧；同路径替换为不同 `runId` 或同 `runId` 不同头时拒绝旧操作、零正式文件并要求重载，重载后彻底丢弃旧工件 TX/几何/ROI 并清空失败页定位像与单层画布）。同时，用户可选重建配方（体素尺寸 `voxelWidthOverrideMm`/`voxelHeightOverrideMm`、投影器模型 `projectorModel`、短扫模式 `shortScanMode`、滤波核 `filterKernel` 与 `ManualFixed` 手动 `u`/`v` 中心）均贯穿会话、覆盖校验、导出、元数据与 `v8` 续算摘要，而不可覆盖的 v1 采集硬件字段（SOD/SDD/像素尺寸/探测器尺寸/角度/垂直翻转/暗亮场）在工作台界面自动锁定。
    5. **新采集任务对接约定**：若采集侧新任务在 `scan_session.json` 中已具备可信主点与 `corResidualPx` 且希望默认免搜索，可直接写 `corInitMode: "LockedManual"` + `corResidualPx`（沿用既有直锁通路）；若采集侧继续写 `corInitMode: "PendingAuto"`，重建侧可通过 `centerPolicy = AcquisitionGeometryDirect` 在配方/任务层覆写并绑定至 `v8` 续算摘要与检查点。
- **立即增量试算预览 → 本次自动复核 → 按需重算**（覆盖圆周 CBCT / 单圈 TX 偏置 CBCT / 螺旋三类轨迹）：
  1. **初始中心来源**：B 端优先按 `geomCalibVersion`、探测器模式/binning/方向与采集几何匹配已验证历史残差（`HistoricalVerifiedSeed`，以物理 mm 存储并按本次 ROI 裁剪后的 `principalPointOutputX` 重新换算，绝不沿用旧 ROI 局部像素中心）；无匹配历史时使用本次名义几何（`NominalGeometrySeed`，残差为 `0`，保留实际 TX `tau` 与主点）。
  2. **立即临时预览**：满足最低视图/层段条件即开始增量累加预览，`IncrementalPreviewSlice` 明确暴露 `isProvisional`、`corCenterSource`、`activeUCorPx`、`accumulatedViews`/`plannedViews`、`recomputeInProgress`、`recomputeProgress01`；复核确认前严格保持 `WaitingForCor`，禁止正式发布（`publishable=false`）且禁止更新历史 COR 库。
  3. **独立自动复核与复用/重放**：在线与离线共用尺度不变 L2/L1 梯度锐度（`computeScaleInvariantCorSharpness`）+ 三点二次抛物线亚像素算法，仅按探针 Z 所需最小探测器行区间读取（避免 2048×2048×1800 全幅栈 28+ GiB 内存膨胀）。复核通过且与试算中心差 $\le \text{corReuseTolerancePx}$（且几何/权重一致、无全扫伪影重算）时直接复用临时累加体（`reusedProvisionalAccumulation=true`）；否则废弃受影响累加体，从 B 端已归档 ROI 投影重放（`replayTriggered=true`，绝不混用新旧结果）并继续接收新帧。
  4. **实测展开角与步长严格校验**：逐帧核验 `cumulativeAngleDeg` 实测展开角、单调方向性、是否存在异常重复/卡滞角及中间大缺口（可配置 `validationPolicy.maxAllowedAngularGapDeg`），兼容正常不重复 360° 端点序列；**严禁以帧数达到计划总帧数直接代替角度覆盖**（例如 TX 帧数齐但仅转 270°、中间缺角或重复角均拒绝锁定并禁止发布）。
  5. 圆周 CBCT（$\tau=0$）需 $\ge 180^\circ + 2\gamma_m$、TX 偏置 CBCT（$|\tau|>0$）需满 $360^\circ$、螺旋 Helical 需首个有效 Z 探针层窗口 $[k_{\text{lo}}..k_{\text{hi}}+1]$ 到齐；圆周首轮低置信度 `FailedLowConfidence` 在后续有效投影到达后自动重评，不永久卡死且绝不把历史值认作正式值。
- 若自动 COR 或 Stage-2 峰值内存预检超出可用预算（或 `std::bad_alloc`），进入可诊断态 `MemoryInsufficient`（记录 `requiredMemoryBytes` / `budgetMemoryBytes`），**保留全部已归档投影且禁止发布正式结果**。

### 6.4 严格二阶段门禁、分块内存预检、统一 UInt16 输出与配方参数回传（`ctstudio-recon-recipe-patch/v1`）
- 本工作流默认可选伪影校正全关（仅保留必需 FDK Ramp / Katsevich Hilbert 滤波），正式切片统一输出 `UInt16` 并在 `recon_metadata.json` 记录 `[quantizationFloatMin, quantizationFloatMax]` 量化映射。
- 若开启全量去环（RAR）/ 双材料 iBHC / MAR（FS-MAR/NMAR），未完成二阶段重算时会话严格返回 `PendingRecompute` 且 `publishable = false`（仅预览，不产出正式元数据）；二阶段投影域 RAR 优先按 Z-Slab 最小行范围分块执行，体数据 MAR/iBHC 在分配前强制执行峰值内存预检（不足进入 `MemoryInsufficient` 禁发并保留归档投影）；实际完成二阶段重算后方可置 `stage2Completed = true` 与 `publishable = true`。
- 用户在 B 端调参重算后，由 `buildReconRecipePatchJson()` 产出 `ctstudio-recon-recipe-patch/v1`（含 `sourceRunId`、`scanRecipeId`、`reconRecipeId`、`baseReconRecipeVersion` 与 `changedParams`，严禁包含采集几何、本次 ROI、TX 位置或历史快照），供通信层回传 A 端执行版本检查与关联配方写入。

### 6.5 在线优先协作暂停/让出 GPU、恢复粒度与位姿临时预览边界（v1.2 补充）
- **协作暂停与让出接口（`IIncrementalReconSession`）**：提供 `requestPause(reason)`、`resumeFromPause(error)` 与 `pauseStatus()`，显式区分 `Pausing`（完成当前安全单元，绝不强杀 GPU 计算）、`Paused`（已释放暂态 GPU/LEAP 显存并原子保存任务隔离检查点 `<outputDir>/.recon_checkpoints/<taskId>/`）、`Aborted`（取消终态）、`Conflict`（版本冲突）与 `Failed`。
  - **可安全让出位置与恢复粒度**：圆周/TX 增量 FDK 按完整安全投影批（`maxViewsPerIncrementalUnit`，默认 32 帧，`InPlaceViewBatch`）、螺旋按完整层段（`InPlaceSlabBoundary`）、Stage-2 投影域 RAR 按完整 Z-Slab（`InPlaceSlabBoundary`）、最终 TIFF 导出按单层切片（`InPlaceSlabBoundary`，全部导出完前绝不提前写 `recon_metadata.json`）。
  - **不可中断阶段诚实上报**：Auto-COR 精扫与体数据 Stage-2（FS-MAR / NMAR / DualMaterial iBHC）运行期置 `nonInterruptiblePhaseActive = true`，在阶段前后响应暂停并显式上报 `ResumeGranularity::StageRestart`（绝不误报为原位续算）。
  - **恢复与异常退出校验**：恢复/重启时通过 `ReconSessionCheckpoint` 校验 `runId`、`geomCalibVersion`、`scanSessionSha256`、`paramDigestSha256` 与每块 `slab_*.bin` SHA-256，参数或输入变更拒绝为 `Conflict`，检查点损坏退回 `FromStart`，严禁重复累加或提前发布。
- **未证实位姿/时间源的临时预览边界**：当 `options.allowUnverifiedPreview == true`（默认）时，带 `Interpolated`/`Estimated`/`Unknown`、`timeSource="HostReceipt"|"Missing"` 或 `SZ/DZ` / `TX` 超差的投影仍可独立进行在线临时预览与离线回放（`IncrementalPreviewSlice.isProvisional = true`、`isFinalOfficial = false`、`reusableOfficial* = 0`），但 `finalizeAndVerify()` 仍严格保留 `poseSource == Measured && poseTrusted == true`（且排除 `HostReceipt`/`Missing` 时间源与超差位姿）门禁，绝不发布正式切片。

### 6.6 需采集侧（A 端 / B 接收端）补充的字段
相比当前 `src/acquisition/CaptureOutput.cpp` 产出的 `output-geometry.json` 与 `Angles.csv`，需补充：
1. `scan_session.json`：`runId`、`scanKind`、`plannedTrajectory`（含螺旋 `zReferenceConvention`、`szOriginMm`、`dzOriginMm`、`szToObjectZSign`）、`geomCalibVersion`、`declaredMagnification`、`tx` 三元组、`detector` 多模式（`modeId`/`binX`/`binY`/`basePixelWidthMm`/`basePixelHeightMm`/`corInitMode`/`appliedCorrections`）、`intensity.calibrationScale.effectiveAirI0` 与 `recipeBinding`。
2. `projections.committed.jsonl`：逐投影追加 1-based `projectionIndex`、`sourceFrameRange`、`averagedFrames`、`aggregationVersion`、`appliedCorrections`、`byteLength`、`sha256`、`cumulativeAngleDeg`、`szMm`、`dzMm`、`txMm`、`poseSource`、`poseTrusted`。
3. `session_final.json`：扫描结束/中止时原子写入，绑定 `scanSessionSha256` 与去重索引摘要 `committedLogSha256`。
