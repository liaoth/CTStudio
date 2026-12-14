# 工业 CT 自动电压与自动电流寻优系统（AEOS）技术设计方案

> Automatic Exposure Optimization System（AEOS）<br>
> 状态：历史方案输入，不能视为最终方案、目标承诺或现行验收规范；实际实现与限制见 [AEOS 实现](AEOS_IMPLEMENTATION.md)。<br>
> 版本：V1.0 · 实施设计稿<br>
> 目标平台：Windows 11 / Qt 6 / C++<br>
> 适用范围：工业 CT 投影采集控制软件，支持多射线源、多探测器及运动控制系统。
> 文档用途：开发 Agent 实现、代码评审、设备适配、工艺标定及验收。

## 0. 文档约定

- 管电压使用 kV，管电流使用 mA，功率使用 W，积分时间使用 ms，焦点尺寸使用 μm，角度使用 °；透射率内部使用 0–1，界面显示百分数。
- 本文所有数值示例、默认搜索步长、灰度和 SNR 阈值均为演示或待验证工程初值，不是 Varex 4343HE 或任何射线源的已实测额定参数。
- 未提供的射线源功率曲线、焦点曲线、探测器线性响应及噪声数据必须通过厂家资料和现场标定补齐；不得臆造设备能力。
- 第一版仅优化电压、电流，固定积分时间、平均帧数、增益、滤波及几何配置；不默认改变硬件组合或扫描工艺。
- 文中的伪代码用于规定实现逻辑，不是可直接编译运行的完整工程。
- 参考标准：ISO 15708-2:2025、ISO 15708-3:2025。项目应使用正式标准文本核对适用条款。约 10%–20% 的透射率和约 90% 的饱和灰度上限可作为工艺优化的初始参考，不应将其误作所有设备、所有工件的统一强制合格界限。

## 1. 设计目标及非目标

### 1.1 设计目标

1. 自动识别工件最不利穿透区域及投影角度。
2. 在固定管电压下自动计算管电流可行区间，并通过实测闭环验证。
3. 搜索满足质量与硬件约束的最低有效管电压。
4. 输出推荐电压、电流、功率、灰度、透射率、SNR 及限制因素。
5. 避免探测器饱和、光子饥饿、源功率超限和焦点尺寸超限。
6. 支持单独自动电流、单独自动电压、联合寻优三种模式。
7. 支持模拟设备和真实设备，并保存完整寻优记录。

### 1.2 非目标

- 不依赖预先输入工件材料、密度或穿透厚度。
- 不将最低单像素灰度、固定 5000/6554 灰度或 10% 透射率作为唯一判据。
- 不将最低有效电压等同于缺陷检出性能最优电压。
- 不替代独立硬件辐射安全联锁、运动安全控制或厂家保护机制。
- 未经工艺验证不得自动宣称缺陷检出合格。

## 2. 总体架构

采用外层电压搜索、内层电流寻优的嵌套闭环结构。

```mermaid
flowchart TD
    A[初始化与安全检查] --> B[检查标定和检测任务]
    B --> C[多角度预扫描]
    C --> D[选择候选电压]
    D --> E[低风险试曝光并采集投影]
    E --> F[计算电流可行区间]
    F --> G{存在可行电流?}
    G -->|否| H[记录限制因素并搜索其他电压]
    H --> D
    G -->|是| I[设置推荐电流并实测]
    I --> J{图像质量通过?}
    J -->|否| K[闭环修正或记录不可行]
    K --> F
    J -->|是| L[记录候选解并搜索更低电压]
    L --> M{搜索结束?}
    M -->|否| D
    M -->|是| N[候选参数多角度验证]
    N --> O{验证通过?}
    O -->|否| P[更新最差角度和约束]
    P --> D
    O -->|是| Q[输出结果与报告]
```

所有循环均受最大尝试次数、时间预算、取消信号和硬件安全状态限制。测量无效、标定缺失、硬件故障不能被当作某一电压物理不可行的证据。

## 3. 输入、图像阶段及质量指标

### 3.1 输入配置

- 当前射线源、探测器、滤波片、几何布置、工件有效检测区域及运动控制能力。
- 源电压、电流、功率、焦点、热负载的允许范围及离散设定步长。
- 探测器采集模式、积分时间、平均帧数、有效位深、线性响应范围、坏点掩膜。
- 工艺要求：最低 SNR、最低有效信号（如适用）、最高饱和比例、目标焦点尺寸、可选最低透射率、允许搜索范围及时间预算。

### 3.2 图像数据

| 数据 | 建议类型 | 用途 |
|---|---|---|
| RawImage | UInt16 或实际 SDK 原始类型 | 原始饱和、有效性检查 |
| DarkImage | Float32 | 暗场参考 |
| FlatImage | Float32 | 空场参考 |
| SignalImage | Float32 | 暗场扣除后的原始线性信号 |
| CorrectedImage | Float32 | 保持线性尺度的增益校正图像 |
| TransmissionImage | Float32 | 归一化透射率 |
| BadPixelMask | UInt8 | 标识已知坏点及无效像素 |
| ObjectMask | UInt8 | 工件检测区域 |
| LogProjectionImage | Float32 | 负对数投影，用于重建而非曝光评价 |

对原始投影 P、暗场 D、空场 F，定义：

$$
G=P-D,\qquad T=\frac{P-D}{F-D}
$$

如已使用 SDK 完成暗场或空场校正，必须依据其输出语义，避免重复校正。透射率只可使用匹配且未饱和的空场参考；分母过低、无效像素单独标记，不得静默截断为正常信号。

禁止使用窗宽窗位、直方图均衡、自动对比度、非线性增强、降噪增强或负对数变换后的显示图像计算曝光质量。若增益校正将空场统一映射至固定值，校正后灰度可能代表相对透射率而非绝对曝光量；此时不得直接套用电流线性预测公式，应使用 SignalImage 或经过验证的固定尺度线性图像。

### 3.3 指标定义

| 指标 | 符号 | 说明 |
|---|---|---|
| 最暗有效信号 | G_L | 工件区域内最低有效局部线性信号 |
| 最亮有效信号 | G_H | 必须保持非饱和的区域内最大有效信号 |
| 最低有效透射率 | T_L | 对应匹配空场的最低局部透射率 |
| 最差区域 SNR | SNR_L | 时间域噪声统计或已标定模型 |
| 饱和像素数 | N_sat | 从原始帧计算，不从校正图像判断 |
| 低信号区域比例 | R_low | 低于工艺阈值的有效像素比例 |
| 最差角度与区域 | θ_worst / ROI | 记录坐标、角度、有效像素覆盖率 |
| 源负载 | W | W = U × I |

### 3.4 最暗有效区域识别

1. 根据有效探测器区域、工件轮廓或匹配空场透射率生成 ObjectMask。
2. 排除已知坏点、无效边缘；不得把真实低信号区域作为坏点排除。
3. 计算多尺度滑动窗口局部平均（5×5、11×11 可作为初始配置），仅统计满足有效覆盖率要求的窗口。
4. 记录最小局部平均信号及坐标，同时统计 P0.1、P1、P99 等分位数。
5. 对低信号连通区域进行分析，防止分位数或大窗口漏检狭窄厚壁、金属嵌件等区域。
6. 最亮区域应包括工艺要求保留的薄壁及空场区域；原始饱和检测覆盖全部必要探测区域，不得用高分位数代替硬饱和检查。
7. 窗口大小依据目标缺陷尺寸、探测器像素尺寸和放大倍率配置。

性能实现建议：使用积分图计算窗口均值，使用直方图或分位数选择算法统计分位数。保留原始掩膜与区域坐标供 UI 和报告使用。

## 4. 自动电流寻优（Auto mA）

### 4.1 基本模型

固定电压 U、积分时间、增益、平均帧数及几何条件，在经过标定的线性响应范围内：

$$G(I_2)\approx G(I_1)\frac{I_2}{I_1}$$

取当前试曝光电流 I₀，在一个或多个角度采集图像，计算最暗及最亮有效信号。原始数据应未饱和，信号应高于可测量噪声底，设备实际反馈应与请求参数一致。

### 4.2 最低所需电流

$$I_{gray}=I_0\frac{G_{L,target}}{G_L}$$

根据标定噪声模型反解满足 SNR 要求的信号及所需电流 I_SNR。最终：

$$I_{min}=\max(I_{gray},I_{SNR},I_{source,min})$$

若工艺没有单独规定最低灰度，可以只使用经标定的 SNR/信号可测性要求，不应凭空指定灰度阈值。

### 4.3 最大允许电流

探测器饱和约束建议以逐像素暗场扣除后的原始线性信号计算：

$$I_{det}=\min_{p\in\Omega}\left[I_0\frac{R_{limit}(p)-D(p)}{R_0(p)-D(p)}\right]$$

其中 R₀ 为试曝光原始信号，R_limit 为实际线性响应上限（含预留裕量），Ω 为必须保持有效的像素集合。分母接近零时不能用于外推。简化模型在同尺度条件下可用：

$$I_{det}\approx I_0\frac{G_{H,limit}}{G_H}$$

射线源功率约束：

$$I_{power}=\frac{W_{allow}(U)}{U}$$

结合焦点尺寸、厂家电流能力、实时热负载和连续运行限制：

$$I_{max}=\min(I_{det},I_{power},I_{focus},I_{hardware},I_{thermal})$$

I_focus 应通过厂家焦点特性或经过验证的设备标定数据获得。若允许电流集合非连续，应按实际允许集合过滤，而非仅依赖一个上限值。

### 4.4 可行域判定

$$\boxed{I_{min}\le I_{max}}$$

还必须存在一个设备支持的离散电流设定值落在允许区间内。若不存在，则当前电压在固定采集条件下不可行。若测量质量或模型有效性不足，返回 `Indeterminate`，不得误判为 `Infeasible`。

### 4.5 推荐电流

| 模式 | 策略 |
|---|---|
| 最低负载 | 选择满足约束的最小离散电流 |
| 平衡（默认） | 在最低所需电流基础上保留可配置裕量 |
| 高信噪比 | 在全部约束内选择更高电流并验证 |

平衡模式初值：

$$I_{target}=\min(1.1I_{min},I_{max})$$

10% 为可配置工程初值。按设备电流步长选择可行设定值后，必须重新采集验证，不能仅凭模型预测判定通过。若可行区间很窄，应明确提示曝光裕量不足，而不是默认认为稳定。

### 4.6 数值示例（非实测）

| 参数 | 数值 |
|---|---:|
| 电压 | 200 kV |
| 试曝光电流 | 0.4 mA |
| 最亮有效信号 | 30000 |
| 最暗有效信号 | 2000 |
| 工艺最低信号 | 5000 |
| 最高允许信号 | 58000 |

所需电流 = 0.4 × 5000 / 2000 = 1.000 mA；探测器上限 = 0.4 × 58000 / 30000 ≈ 0.773 mA。因此仅靠调节电流无法同时达到该示例的上下灰度要求。应搜索其他电压；如允许改变采集条件，也可另行评估新的曝光配置。

## 5. 自动电压寻优（Auto kV）

### 5.1 最低有效电压定义

设 Feasible(U) 表示：在给定采集配置下存在一个实际可设定的电流，同时满足最暗信号、SNR、原始饱和、设备功率、热负载、焦点尺寸及工艺要求，并通过规定的多角度实测验证。

$$\boxed{U_{min}=\min\{U:\operatorname{Feasible}(U)=true\}}$$

最低有效电压是工件、设备组合、采集配置和检测任务共同决定的，不是材料本身的固定属性。10% 透射率可以作为推荐参考或启用的工艺硬约束，但并非物理穿透极限。

### 5.2 三种功能模式的语义

| 模式 | 电压 | 电流 | 行为 |
|---|---|---|---|
| Auto mA | 固定用户设定 | 自动 | 求固定电压下的可行电流 |
| Auto kV | 自动 | 固定用户设定 | 搜索满足工艺及硬件约束的电压；不能自动改变电流 |
| Joint Auto | 自动 | 自动 | 外层电压搜索，内层电流寻优（推荐） |

若 UI 的“自动电压”允许电流随之变化，应明确标注为联合寻优或显示此选项，避免误解。

### 5.3 搜索策略

- 粗搜索：按设备合法电压列表，以约 10–20 kV 的目标间距采样，保留所有结果。
- 精搜索：在候选临界区间按 1–5 kV 或实际支持的更细步长检查；二分仅在局部可行性单调性经验证时作为加速手段。
- 每个候选电压重新评估匹配空场、线性信号、噪声及源能力，不能复用不匹配的电压标定。
- 对最优候选执行多角度复测，并在最差角度集合变化时更新候选结果。
- 可行性可能因电压相关功率、焦点、能谱和探测器响应而非单调。严格证明全范围最低值要求排除全部更低合法候选，或采用经过验证的模型证明排除；快速模式只能声称“已测试最低可行电压”。

### 5.4 搜索示例（非实测）

| 电压 kV | 所需电流 mA | 最大允许电流 mA | 结论（灰度等约束示例） |
|---:|---:|---:|---|
| 180 | 1.800 | 1.000 | 不可行 |
| 200 | 1.000 | 0.773 | 不可行 |
| 210 | 0.850 | 0.730 | 不可行 |
| 215 | 0.740 | 0.720 | 不可行 |
| 216 | 0.730 | 0.715 | 不可行 |
| 217 | 0.710 | 0.715 | 候选可行 |
| 218 | 0.690 | 0.710 | 候选可行 |
| 220 | 0.650 | 0.700 | 候选可行 |

217 kV 是表内已测试的最低候选电压；其电流裕量仅 0.005 mA，需要确认设定分辨率、稳定性和测量不确定度。可推荐更高、裕量更充足的电压，但必须区分最低候选与推荐参数。

## 6. 多角度预扫描（Scout Scan）

### 6.1 流程

1. 在允许的初始曝光条件下进行 360° 预扫描。
2. 默认可使用 15° 间隔（24 个不重复角度），按对象几何和工艺风险加密。
3. 记录每个角度的最暗信号、最亮信号、SNR、透射率及异常区域。
4. 初始选择最不利的 3–5 个角度；最暗、最亮、最低 SNR 等角度可能不同，应取各类极端角度的并集。
5. 寻优中对候选电压测试这些角度，必要时更新集合。
6. 最终对候选参数重新预扫描；如发现新极端区域，更新集合并再次寻优。
7. 正式扫描时持续监控实际采集的每个投影，按工艺策略处理不合格帧。

### 6.2 统一电流条件

$$I_{min}^{all}=\max_{\theta}I_{min}(\theta),\qquad I_{max}^{all}=\min_{\theta}I_{max}(\theta)$$

只有统一电流区间非空且存在实际支持的设定值，才能使用恒定电压、恒定电流完成这些角度的扫描。

有限角度预扫描不是对全部真实投影角度的证明。报告应列出验证角度数量、间隔及覆盖范围，不应将 24 张投影标为“所有正式扫描帧已通过”。

## 7. 标定与工艺阈值

### 7.1 最低灰度与 SNR 的关系

对固定位置、固定采集条件下的连续多帧线性图像，逐像素计算时间均值和标准差，再对有效 ROI 统计：

$$SNR=\frac{\bar G}{\sigma_G}$$

不能把结构纹理造成的空间变化直接当作时间噪声；也不能通过显示降噪或过大 ROI 平均人为提高 SNR。需要定义 SNR 是单帧还是正式平均帧输出的指标，并确保标定与验收一致。

可拟合经验噪声模型：

$$\sigma_G^2=aG+b+cG^2$$

其中 a、b、c 为实际标定系数，分别描述光子相关、读出及相对波动噪声项。满足目标 SNR 所需信号可通过模型数值反解（只在有效标定范围内）。若存在噪声平台导致目标不可达，应明确返回原因。

| 暗场校正信号（示例） | 噪声标准差 | SNR |
|---:|---:|---:|
| 500 | 60 | 8.3 |
| 1000 | 80 | 12.5 |
| 2000 | 110 | 18.2 |
| 3000 | 130 | 23.1 |
| 4000 | 145 | 27.6 |
| 5000 | 160 | 31.3 |
| 6000 | 175 | 34.3 |
| 10000 | 220 | 45.5 |

如通过缺陷试块验证目标 SNR ≥ 30，则该模拟标定中的最低信号可初步取 5000。但不能把这个数值直接用于真实设备。能谱、滤波、探测器模式、工件束硬化和积分时间均可能改变同一灰度下的噪声关系，标定应覆盖代表性穿透条件。

### 7.2 标定数据库

建议索引：DetectorID、SourceID、Voltage、GainMode、Binning、IntegrationTime、AverageFrames、FilterID、GeometryID、TemperatureRange、CalibrationVersion；空场还应关联电流、输出强度和采集时间或经验证的缩放规则。

保存：

- 暗场、空场、有效像素及坏点数据；
- ADC 饱和、有效线性上限、响应曲线和标定不确定度；
- 灰度－噪声－SNR 模型及有效区间；
- 源能力、焦点－功率－电压关系、热负载约束；
- 标定日期、版本、数据来源、验证状态及过期策略。

### 7.3 标定有效性

改变电压时，应有对应的有效空场；无需无条件重新执行全部 SDK 校正，但需要验证标定匹配。无匹配参考时，禁止输出透射率达标结论。若缺少正式质量标定，可提供受限的试曝光建议，但必须标记为未验证。无安全能力数据时不得进行真实设备自动控制。

## 8. 综合评价及推荐策略

### 8.1 硬约束

| 项目 | 判定 |
|---|---|
| 原始最大灰度 | 不超过设备已验证线性上限；90% 饱和值仅为初始参考 |
| 原始饱和像素 | 必须保留的有效区域内为 0（或按经验证工艺规定） |
| 最暗有效信号 | 满足标定阈值（启用时） |
| 最差 SNR | 满足经缺陷试块验证的任务阈值 |
| 最低透射率 | 可选工艺约束；非默认绝对物理界限 |
| 源功率/热负载/焦点 | 符合厂家能力和工艺分辨率要求 |
| 安全状态 | 硬件联锁有效，源和运动设备状态正常 |
| 多角度验证 | 所有已验证投影通过；正式扫描持续监测 |

### 8.2 优化目标

| 策略 | 目标 | 实施阶段 |
|---|---|---|
| 最低有效电压 | 最小化可行电压 | V1 |
| 平衡 | 保证质量并保留曝光裕量 | V1 |
| 高分辨率 | 限制焦点并优先分辨率 | V1，依赖标定 |
| 高对比度 | 最大化已知缺陷 CNR | 后续，依赖试块或验证模型 |
| 快速扫描 | 最小化满足质量的总扫描时间 | 后续，需开放时间参数 |

最低电压不一定提供最佳缺陷 CNR。无缺陷样本、CNR 模型或重建验证时，只输出曝光优化结论。

## 9. Qt6/C++ 模块架构

算法层不得直接依赖 Varex SDK、具体射线源串口协议或 ADS/OPC 实现。通过统一设备服务读取能力、提交参数请求及获取带元数据的帧。采用当前设备选择中的 SourceID + DetectorID + GeometryID 组合加载标定；不固定绑定源与探测器。

```mermaid
flowchart TD
    UI[Qt UI / ViewModel] --> Controller[AutoExposureController]
    Controller --> KV[VoltageOptimizer]
    Controller --> MA[CurrentOptimizer]
    Controller --> Scout[ScoutScanController]
    KV --> MA
    MA --> Analyzer[ImageQualityAnalyzer]
    MA --> Calibration[CalibrationManager]
    Controller --> Guard[ExposureSafetyGuard]
    Scout --> Device[UnifiedDeviceService / HAL]
    Guard --> Device
    Device --> Source[XRaySource]
    Device --> Detector[FlatPanelDetector]
    Device --> Motion[MotionController]
    Controller --> Report[ExposureReportGenerator]
```

### 9.1 模块职责

| 模块 | 责任 |
|---|---|
| AutoExposureController | 任务调度、模式选择、状态机、取消、进度及结果 |
| VoltageOptimizer | 合法候选生成、粗精搜索、可行性缓存和最低值证明状态 |
| CurrentOptimizer | 试曝光、可行电流区间、量化与闭环复测 |
| ImageQualityAnalyzer | 线性信号、透射率、饱和、SNR、区域统计 |
| ObjectMaskGenerator | 工件与有效检测区域识别 |
| WorstRegionDetector | 多尺度最暗 ROI、最亮区域、低信号连通区 |
| NoiseAnalyzer | 时间域噪声估计和标定模型调用 |
| CalibrationManager | 标定匹配、有效期、版本及能力数据 |
| ScoutScanController | 角度采样、定位反馈、触发采集 |
| ExposureSafetyGuard | 设备约束校验、状态检查、操作许可 |
| ExposureReportGenerator | 候选数据、结果、失败原因和审计日志 |
| UnifiedDeviceService | 设备锁、命令调度、反馈核验、异常和安全停止 |

### 9.2 建议目录

```text
AutoExposure/
├── Core/
│   ├── AutoExposureController.h/.cpp
│   ├── ExposureStateMachine.h/.cpp
│   ├── ExposureConfig.h
│   └── ExposureResult.h
├── Optimizer/
│   ├── VoltageOptimizer.h/.cpp
│   ├── CurrentOptimizer.h/.cpp
│   └── ExposureEvaluator.h/.cpp
├── Analysis/
│   ├── ImageQualityAnalyzer.h/.cpp
│   ├── HistogramAnalyzer.h/.cpp
│   ├── ObjectMaskGenerator.h/.cpp
│   ├── WorstRegionDetector.h/.cpp
│   └── NoiseAnalyzer.h/.cpp
├── Calibration/
│   ├── CalibrationManager.h/.cpp
│   ├── DetectorResponseModel.h/.cpp
│   └── FocalSpotModel.h/.cpp
├── Scout/
│   └── ScoutScanController.h/.cpp
├── Safety/
│   └── ExposureSafetyGuard.h/.cpp
├── Report/
│   └── ExposureReportGenerator.h/.cpp
└── Tests/
```

### 9.3 设备抽象能力

复用项目已有 HAL，以下仅为语义接口建议，禁止在已有接口之外重复实现一套设备驱动。

- 射线源：查询合法电压/电流组合、当前实际反馈、稳定状态、额定与动态负载约束、焦点能力；通过设备服务安全应用参数。
- 探测器：采集原始帧与线性校正帧，查询采集配置、线性上限、帧序号、时间戳、异常与丢帧状态。
- 运动：查询角度及定位状态，在授权运动范围内请求定位，等待稳定反馈。
- 所有异步命令携带任务 ID、取消令牌、超时和设备配置版本；必须能够识别过期帧、配置不匹配及迟到响应。
- 独占当前设备组合及采集通道；禁止寻优与正式扫描、手动参数调整或冲突运动任务并行控制同一设备。

## 10. 核心数据结构（接口草案）

```cpp
// 语义草案；实际项目中补充 includes、命名空间、序列化及验证。
enum class ExposureMode { AutoCurrent, AutoVoltage, Joint };
enum class ExposureStrategy { MinimumLoad, Balanced, HighSNR, MinimumVoltage };
enum class Feasibility { Feasible, Infeasible, Indeterminate, Cancelled, Fault };
enum class MinimumProof { NotEstablished, LowestTested, ExhaustivelyVerified, ValidatedModel };

struct AutoExposureConfig {
    ExposureMode mode = ExposureMode::Joint;
    ExposureStrategy strategy = ExposureStrategy::Balanced;
    double minVoltageKv{};
    double maxVoltageKv{};
    double coarseVoltageStepKv = 20.0;
    double fineVoltageStepKv = 1.0;
    double saturationHeadroomRatio = 0.90;
    std::optional<double> minSignal;
    std::optional<double> minSNR;        // 正式质量判定前必须配置
    std::optional<double> maxFocalSpotUm;
    std::optional<double> minTransmission;
    double preferredTransmission = 0.15;
    double currentMargin = 0.10;
    double scoutAngleStepDeg = 15.0;
    int previewFrameCount = 5;
    int noiseFrameCount = 32;
    int maxIterations = 100;
    int maxCurrentRetries = 5;
    // V1 固定；后续可扩展为多维寻优。
    bool allowIntegrationTimeChange = false;
    bool allowGainChange = false;
    bool allowAverageFramesChange = false;
};

struct ExposureMetrics {
    double voltageKv{};
    double currentMa{};
    double integrationTimeMs{};
    double minEffectiveSignal{};
    double maxEffectiveSignal{};
    double maxRawGray{};
    std::optional<double> minTransmission;
    std::optional<double> minSNR;
    double percentile01{};
    double percentile1{};
    double percentile99{};
    double lowSignalRatio{};
    uint64_t saturatedPixels{};
    double worstAngleDeg{};
    QRect worstRegion;
    bool calibrationValid{};
    bool imageValid{};
    bool linearAndMeasurable{};
};

struct CurrentOptimizationResult {
    Feasibility status = Feasibility::Indeterminate;
    std::optional<double> requiredCurrentMa;
    std::optional<double> detectorLimitCurrentMa;
    std::optional<double> powerLimitCurrentMa;
    std::optional<double> focalSpotLimitCurrentMa;
    std::optional<double> hardwareLimitCurrentMa;
    std::optional<double> thermalLimitCurrentMa;
    std::optional<double> maxAllowedCurrentMa;
    std::optional<double> recommendedCurrentMa;
    QString limitingFactor;
    QString reason;
};

struct AutoExposureResult {
    Feasibility status = Feasibility::Indeterminate;
    MinimumProof minimumProof = MinimumProof::NotEstablished;
    std::optional<double> minimumEffectiveVoltageKv;
    std::optional<double> recommendedVoltageKv;
    std::optional<double> recommendedCurrentMa;
    std::optional<double> tubePowerW;
    std::optional<double> estimatedFocalSpotUm;
    ExposureMetrics metrics;
    int verifiedAngleCount{};
    double verifiedAngleStepDeg{};
    bool scoutVerificationPassed{};
    QString sourceId;
    QString detectorId;
    QString calibrationId;
    QString failureReason;
};
```

缺失标定量使用 optional 或显式无效状态，不得将 0、NaN 或默认构造值解释为实测结果。配置层应校验所有输入范围、单位及模式依赖。运行上下文应保存几何、滤波片、采集模式、任务 ID、参数版本和源实际反馈。

## 11. 核心算法伪代码

### 11.1 固定电压自动电流

```text
optimizeCurrent(U, angles, context):
    assert taskActive AND safetyValid AND calibrationCompatible
    request voltage/current transition via guarded device service
    select legal low-risk probe current for U
    wait for stable actual feedback and fresh frames

    repeat within bounded probe budget:
        metrics = acquireAndAnalyze(angles)
        if cancelled or hardware fault: return corresponding status
        if stale frames / invalid calibration: return Indeterminate
        if saturated: choose lower legal probe current; reacquire
        else if signal not measurable:
            choose higher legal probe current within known safe bounds
            if no safe informative probe: return Indeterminate
        else: break
    if no valid probe: return Indeterminate

    intervals = estimateCurrentIntervals(metrics, calibratedModels, capabilities)
    lower = max(all angle lower bounds, hardware minimum)
    upper = min(all angle upper bounds, hardware/power/focus/thermal limits)
    candidates = legalCurrentSettingsWithin(lower, upper)

    if no candidates:
        if model valid and bounds conclusive: return Infeasible with limiting factors
        else: return Indeterminate

    target = chooseCandidate(candidates, strategy, margin)
    repeat within bounded retry budget:
        request target via guarded device service
        wait for stable actual feedback
        metrics = acquireAndAnalyze(angles, verificationFrameCount)
        if all active quality constraints pass:
            return Feasible with verified target and metrics
        if measurement invalid or hardware fault: return corresponding status
        update response model / bounds from verified measurements
        choose untested legal candidate if possible
    return Infeasible only if all legal candidates excluded with valid evidence
    otherwise return Indeterminate
```

### 11.2 联合寻优

```text
optimizeJoint(context):
    validate configuration, safety, hardware capabilities, calibration
    acquire exclusive device lease
    scout = performInitialScoutScan()
    angles = selectWorstAngles(scout)  // union of low/high/SNR extremes
    candidates = enumerateLegalVoltageSettings()
    queue = scheduleCoarseThenFine(candidates)
    evidence = empty

    while queue not empty AND within search budget:
        U = nextCandidate(queue)
        result = optimizeCurrent(U, angles, context)
        record result and reason in evidence
        if fault or cancelled: terminate safely
        update queue using coarse/fine search and available evidence

    ranked = chooseVerifiedFeasibleCandidates(evidence, strategy)
    for candidate in ranked within remaining budget:
        apply candidate through guarded device service
        verification = verifyScoutAngles(candidate)
        if verification passed:
            determine minimumProof using coverage of lower voltages
            return report(candidate, minimumProof, evidence, verification)
        if verification reveals new extreme angles:
            update angles and invalidate affected candidate evidence
            resume search within remaining budget
        if fault or cancelled: terminate safely

    if all legal settings conclusively excluded: return Infeasible
    else: return Indeterminate with search budget / missing evidence reason
```

自动电压单独模式将 `optimizeCurrent` 替换为固定电流的候选验证；自动电流单独模式只调用当前电压的内环。真实设备参数变更必须遵循厂商规定的升降压顺序、稳定等待和安全联锁，不能由上述伪代码替代设备服务。

## 12. 状态机、并发及安全

```mermaid
stateDiagram-v2
    [*] --> Idle
    Idle --> Initializing
    Initializing --> SafetyChecking
    SafetyChecking --> CalibrationChecking
    CalibrationChecking --> ScoutScanning
    ScoutScanning --> SettingExposure
    SettingExposure --> WaitingStable
    WaitingStable --> Acquiring
    Acquiring --> Analyzing
    Analyzing --> OptimizingCurrent
    OptimizingCurrent --> SettingExposure: current adjustment
    OptimizingCurrent --> OptimizingVoltage: candidate evaluated
    OptimizingVoltage --> SettingExposure: next voltage
    OptimizingVoltage --> Verifying: select result
    Verifying --> OptimizingVoltage: verification failed, retry allowed
    Verifying --> Completed: pass
    Completed --> Idle
```

任一活动状态均允许在超时、通信故障、联锁异常、任务取消或设备状态变化时进入 Fault/Cancelled，并由统一设备服务执行厂商规定的安全停止过程。不可自动恢复出束，必须重新完成安全检查及所需授权。

- UI 主线程只负责交互、状态展示及任务启动/取消请求。
- 硬件通信和采集由设备服务线程管理；图像统计可在工作线程执行。
- Qt 信号槽传递进度、候选结果、状态及错误；不得跨线程直接修改 UI。
- 所有设备请求执行前检查安全状态、独占权、参数能力及任务版本；任何设备反馈和请求不一致均视为无效测量。
- 持续监视独立硬件联锁；软件保护是补充，不替代硬件安全系统。
- 寻优结束后按设备策略进入安全待机，并保存推荐参数；默认不自动启动正式扫描。
- 对真实设备的参数命令必须有操作授权、审计记录和超时控制；禁止无限循环曝光。

## 13. UI 与结果报告

### 13.1 界面字段

| 区域 | 字段 |
|---|---|
| 模式 | 自动电压 / 自动电流 / 联合寻优 |
| 工艺 | 任务配置、目标 SNR、最低信号、可选透射率、焦点要求 |
| 搜索 | 电压范围、搜索步长、角度间隔、最大次数、超时 |
| 实时状态 | 当前/实际反馈电压、电流、功率、角度、迭代次数 |
| 实时质量 | 最暗/最亮线性信号、原始灰度、饱和数、透射率、SNR |
| 电流可行域 | 最低所需、最大允许、推荐电流、限制因素 |
| 结果 | 最低已测/已证明电压、推荐参数、验证角度覆盖、裕量 |
| 控制 | 开始、取消、查看报告、确认应用参数 |

### 13.2 结果显示示例（模拟）

```text
自动曝光寻优                  [预扫描验证通过]
模式：联合寻优 / 平衡模式

最低已测试可行电压：217 kV
推荐扫描电压：220 kV
推荐扫描电流：0.65 mA
射线源功率：143 W

最低有效信号：6500
最高原始灰度：56200
最低透射率：12.0%
最差 SNR：36.8
最差角度：135°
已验证角度：24 / 间隔 15°
当前限制：焦点功率上限

[查看寻优曲线] [导出报告] [确认应用推荐参数]
```

以上为 UI 示例，非实际设备参数。必须注明“最低已测试”与“严格最低”区别；推荐电压可能高于最低候选以获得更可靠的曝光裕量。

### 13.3 报告持久化

建议输出 JSON（机器可读）和可选 Markdown/CSV（人工检查），包含 schemaVersion、任务 ID、设备组合、配置快照、标定 ID、每次实际反馈参数、试曝光帧数、角度及 ROI、指标、预测与实测偏差、限制因素、候选判定、最低值证明状态、最终验证范围、错误及时间戳。必要时保存原始投影引用及校验值，便于复现和审计。

## 14. 异常处理与决策

| 异常 | 决策 |
|---|---|
| 最暗信号不足且当前测量有效 | 估算所需电流，检查允许区间 |
| 最亮区域或原始图像饱和 | 降低试曝光电流后重新采集；禁止用截断值外推 |
| 信号接近噪声底 | 在合法范围内尝试提高试曝光，无法可靠测量则 Indeterminate |
| 所需电流超过饱和限制 | 当前固定曝光条件下无解时搜索其他电压 |
| 功率/焦点/热负载受限 | 不越限；搜索其他合法电压或提示调整工艺 |
| 灰度足够但 SNR 不足 | 重新估计 SNR 所需电流；V1 无解则提示用户调整其他采集条件 |
| 标定不匹配 | 禁止相关质量达标结论；提示标定 |
| 新角度出现欠曝 | 扩展最差角度集合，重新验证统一电流区间 |
| 最大电压失败 | 不直接认定全范围无解；检查其他候选及非单调性 |
| 迭代耗尽 | 返回未确定或已验证候选，不宣称严格最低或全范围无解 |
| 用户取消/通信故障/联锁异常 | 终止任务、触发设备安全停止、保留报告 |

## 15. 测试与验收

| 测试 | 验收要求 |
|---|---|
| 线性响应模拟 | 预测误差在标定容差内；量纲和暗场扣除正确 |
| 自动电流 | 在合法离散电流集合内收敛到经实测验证的可行点 |
| 自动电压 | 与相同约束的人工穷举/参考算法一致，正确标识最低值证明状态 |
| 非单调可行性 | 不漏判已覆盖的低压可行点；不得错误宣称全范围最小 |
| 饱和 | 原始饱和可检出；不使用饱和数据线性外推 |
| 固定空场映射 | 不把归一化透射率误当作随电流成比例的绝对信号 |
| 坏点和低灰度连通区 | 排除标定坏点，保留真实欠曝区域 |
| 多角度 | 新最差角度可触发重新寻优，统一电流满足所有验证角度 |
| 电流量化 | 识别区间内没有合法设定值的情况 |
| 源功率/焦点/热限制 | 任一实际请求均处于合法组合内 |
| SNR 标定 | 与独立时间域统计一致，标定失效能被识别 |
| 无解/未确定 | 不混淆全范围无解与预算耗尽、测量失败 |
| 重复性 | 在相同工件及工况下，结果偏差满足现场标定容差 |
| 缺陷试块 | 在目标重建分辨率下满足正式工艺的缺陷检出要求 |
| 取消/超时/联锁 | 正确终止，无后续未经授权的出束或运动请求 |
| 并发和过期帧 | 阻止冲突设备控制；不采信旧参数的投影 |

真实验收阈值须由项目工艺人员依据设备、试块和检测要求签发。没有这些数据时，只能验收模拟算法与软件功能，不得验收真实缺陷检出性能。

## 16. 开发实施顺序

- [ ] 阶段一：模拟源、模拟探测器及测试夹具；完成图像统计、饱和识别、线性信号预测和 Auto mA。
- [ ] 阶段二：完成 Auto kV、联合寻优、候选缓存、可行域与离散参数处理。
- [ ] 阶段三：接入模拟/真实运动接口，完成多角度预扫描、最差角度定位和验证。
- [ ] 阶段四：完成标定数据库、噪声模型、源功率/焦点/热约束及报告功能。
- [ ] 阶段五：真实 SDK 适配、联锁与安全验证、设备试曝光和缺陷试块工艺验收。
- [ ] 阶段六（可选）：扩展积分时间、平均帧数、增益、CNR 与扫描时间多目标优化。

Agent 应先检查现有项目架构及接口再实施，不新增无关功能，不替换已有 SDK 适配层，不在缺少厂家数据时写死硬件参数。每个阶段应提交可运行测试与变更说明。

## 17. 当前双源、多探测器系统适配

| 设备 | 要求 |
|---|---|
| 300 kV 微焦点源（最小有效焦点 50 μm） | 依照实际焦点－功率－电压曲线限制电流；最小焦点不代表满功率焦点 |
| 600 kV 源（最小有效焦点 500 μm） | 依据实际额定能力优化厚工件曝光；独立评估分辨率 |
| Varex 4343HE | 核实 SDK 原始/校正输出定义，标定有效位深、响应、饱和与噪声 |
| 其他探测器 | 建立独立设备及组合标定配置 |
| OPC/ADS 运动控制 | 通过既有 HAL 实现角度定位、稳定反馈与同步采集 |

设备组合由上层任务选择，不允许寻优模块擅自切换射线源或探测器。某组合无解时可报告其他组合待评估；经操作授权后另起寻优任务。

## 18. 核心原则与交付检查

$$I_{min}=f(G_L,SNR_{target})$$
$$I_{max}=f(G_H,\text{detector limits},\text{source limits},\text{focal spot},\text{thermal limits})$$
$$U_{min}=\min\{U:\exists I\text{ satisfying all active constraints}
\}$$

核心不是追求最高灰度，而是判断固定电压下是否存在同时满足质量和安全要求的电流，并通过实测闭环验证。最低有效电压与推荐扫描电压分别输出。

交付内容：独立算法模块、模拟测试、设备抽象接口适配、状态机、标定配置、UI 接入、寻优报告及测试记录。真实设备完整功率/焦点曲线、探测器噪声数据及工艺验收阈值目前仍待提供。
