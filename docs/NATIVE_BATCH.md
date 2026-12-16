# CTStudio 原始数据与批量处理

开发基线为本地 `main` 的 `c798fb6e`，原有 GPU 修复保存在本地 `759f0fdf`，本轮升级在 `codex/native-batch-studio` 分支完成（基于基线 `63adbbe8` 全面重构并补齐剩余项）。测试只使用模拟环境，真实数据目录（`F:\CT\电路板-2\DCIM`、`F:\CT\elcb\Projection Data`、`F:\CT\切割件铝\Projection Data`）严格只读，现场验收输出写入工作区 `out/` 下独立目录。

## 核心能力与使用路径

1. **原始 9 种灰度数据类型贯穿读取、分析、渲染与保存**：
   - `ImageBuffer` 与 `ImageDataDescriptor` 完整保留 `UInt8`、`Int8`、`UInt16`、`Int16`、`UInt24`、`Int24`、`UInt32`、`Int32`、`Float32` 原生精度（24 位在磁盘三字节大小端读写，内存以 32 位容器保存；`UInt32` 保留完整无符号 32 位整数精度；有效位数如 12-bit 独立于容器位数保留）。
   - 取消 `Int16` 统一偏移 +32768 与 `Float32` 隐式转 16 位；统计计算全部采用双精度并行 Welford/Chan 算法并按图像版本缓存，正确处理负值、常量图、`NaN`/`±Inf` 和极端值。
   - OpenGL 3.3 Core 视口提供三套着色器（`sampler2D`、`isampler2D`、`usampler2D`）与整数偏移减法，保证 32 位整数窄窗与原生浮点直接 GPU 渲染，与软件渲染保持 ≤ 1 个色阶一致。
   - 图像窗口底部状态栏默认精简显示：视图缩放百分比、图像分辨率（`W × H`）与鼠标悬停像素坐标和文件真实原始数值（`原始 V`，未经拉伸截断）；右侧提供带图标的「详情 / 精简」切换按钮（持久化于 `AppSettings::showFullImageStatus()`），展开后完整显示：`W × H | 类型 | 有效位 N | 类型范围 A～B | 实际范围 C～D | W xx | L yy`、饱和徽标、标定值与 8 位屏幕灰度（`屏幕灰度 x/255`）。工具栏提供一键范围预设（完整类型范围 / 实际有限范围 / 百分位范围 / 序列统一范围）与 DICOM 原始值/标定单位切换。
2. **批量处理中心（BatchStudio）**：
   - 位于 Ribbon「文件」页「批量处理」分组（批量转换 / 批量裁剪 / 批量处理 / 序列与体数据 / 任务管理），所有入口共用同一非模态窗口，并接入 `WorkbenchShell` 底部统一后台任务进度条与取消机制。
   - **原生 `ImageWindow` 预览复用与交互增强**：中央预览区直接复用完整的 `ImageWindow`（原生精度 GPU/软件渲染、滚轮缩放、窗宽窗位/范围预设、直方图、探针、饱和高亮与底栏详情切换），支持「原图（原生精度）/ 处理结果或组融合预览 / 左右对比」及「框选裁剪 ROI」按钮与坐标双向实时同步；左侧列表新增搜索过滤框、全选/反选/移除/分组快捷栏及右键菜单（在主窗口打开原图、设为配准固定基准图、手动分组）；任务页新增「在主窗口打开结果」与可复制的「查看失败详情」对话框。
   - **完整批量配准、拼接与 HDR 融合**：序列与多图页动态呈现配准（变换模型/度量/最大迭代/多分辨率金字塔/外部固定参考图并行配准/对比图输出模式）、拼接（布局/融合方式/重叠率/增益补偿/手动步进）及 HDR 融合（模式/色调曲线/暗部下限/饱和上限/Gamma/自动几何曝光权重）完整参数，并支持单图工具 `MultiImageStudioDialog` 一键「转入批量处理中心…」。
   - **文件浏览直开自定义格式与 RAW**：文件树支持单击或双击直接打开 `.raw` 及 `.rvct` 等自定义二进制图像，结合 `config.txt`、文件头尺寸探测 `detectCustomRawFormat()` 与按目录/扩展名/字节数记忆缓存实现零弹窗直开，仅在无法唯一确定参数时自动弹出预填好的 `RawImportDialog`（右键「作为自定义/RAW导入…」仍可随时覆写参数）。
   - 顶部工具栏包含：添加文件、添加目录、导入序列、清空、保存方案、加载方案。支持文件树多选右键、拖放文件/目录与复用当前图像选中矩形测量 ROI。
   - **自定义 RAW 批量处理（含 `.rvct` 等任意扩展名）**：勾选「自定义 RAW 模式」或添加仅含二进制文件的目录时自动识别；提供「智能推断」按钮，结合相邻 `config.txt`（如 `1263*1112`、`size0.099`）与文件头偏移探测 `guessRawImageDimensions()` 自动填充宽高、像素类型、头偏移与间距。
   - **32→16 位映射与转换预检**：支持整批统一映射（默认）、逐张自动映射、自定义范围与保留数值并限幅四种模式；转换页内置 256 槽直方图微缩图与「转换预检（直方图与量化误差）」，转换前实时计算截断比例、RMS/最大量化误差与无效像素数。
   - **ROI 批量裁剪与越界预检**：支持原图框选拖动缩放、精确坐标、Z 范围、分组 ROI、按比例适配、处理前/后裁剪（全幅校准优先于前裁剪），越界策略支持三选一（阻止越界裁剪 / 自动裁边 / 跳过越界文件）及「预检越界文件」标红提示。
   - **算法配方与显示映射导出**：复用 `ImageFilterRegistry` 全部现有算法及版本化配方，内置 `rotate90` 与 `display.map`（窗宽窗位 / Gamma / 反相 / 伪彩色 RGB24 导出）。有符号/宽整数（`Int8`/`Int16`/`Int24`/`UInt24`）对浮点滤镜无损提升至 `Float32` 保留负值，无符号专用算法（`enhance.clahe`、`enhance.hist_eq`、`denoise.bm3d`、HDR）明确报错拒绝。
   - **输出安全、目录结构与失败重试**：默认创建可读时间戳目录 `CTStudio_YYYYMMDD_HHMMSS/`，文件扁平直出（不再生成每文件独立 `000001/` 子目录）；可选保留源目录结构、添加顺序编号前缀、直接输出到目标目录（含重名冲突预检拒绝覆盖）与 DICOM 去标识化。任务页提供实时内存/显存监控条、中断恢复与「仅重试失败项」。
   - **零缓存单阶段快路径、大内存预读与两阶段全内存驻留**：
     - 独立输出且无需跨批统一范围时，采用流式单阶段「免渲染批处理解码 + `unpack` 整块 `memcpy` + 纯转格式/ROI 零拷贝直通 + 原子写入 + 快速头校验（`ImageCodecRegistry::verifyHeader()`）」；任务页保留「写后逐像素回读校验」复选框（写锁外并发执行）。
     - **局部 ROI 解码加速**：LZW/Deflate TIFF 按需解码至 `roi.bottom()` 即止（跳过 ROI 上下无关条带）；未压缩 RAW/DICOM 按 `seek` 只读 ROI 对应行区间；同步修正同源类型（如 `forceRawInput` 同位深直转）不误入两阶段。
     - **两阶段全内存驻留**：整批共享范围 32→16 位 / 滤波后共享范围 / 体数据合并先预估裁剪后总字节数，只要 `≤ 内存预算 × 75%`，直接全部驻留内存（一次读盘、一次解码、零 `.cache` 磁盘读写、阶段 3 直走向量化 CPU `Float32→UInt16/8` 或 CUDA 显存直推映射并逐帧释放）；超预算自动无缝降级回退无缓存二次读取或磁盘 `.cache`。

## 格式兼容性

| 格式 | 灰度输入 | 本机构建输出 | 特性与边界 |
|---|---|---|---|
| RAW / BIN / IMG / VOL / 自定义扩展名（如 `.rvct`） | 九种类型 | 九种类型 | 24 位单通道磁盘三字节支持大小端；自定义 RAW 模式支持任意扩展名与任意头偏移 |
| TIFF / TIF | 8、16、32 位整数及 Float32（含 LZW/Deflate/Predictor） | 同左，多页、**无压缩（`COMPRESSION_NONE`）大条带直写** | 24 位保留源类型时无损扩至对应 32 位整数并保留 `validBits=24` |
| DCM / DICOM / IMA | 未压缩单通道整数 + GDCM 压缩 DICOM 回退读取 | UInt8、UInt16、Int16（`ExplicitVRLittleEndian` 无压缩） | 派生切片，新生成 SOP/Study/Series UID，完整保留 3D 原点/方向/间距/窗宽窗位/标定，支持去标识化标签（`0012,0062=YES`） |
| MHA / MHD | 8、16、32 位整数及 Float32（含 ITK 压缩 MetaImage 回退） | 同左（2D/3D，显式无压缩 `SetUseCompression(false)`） | 严格限制 `ElementDataFile` 防止路径穿越 |
| NII / NII.GZ | 8、16、32 位整数及 Float32 | 同左（2D/3D；`.nii` 显式无压缩，`.nii.gz` GZip） | 优先 `sform`，缺失时自动回退至 `qform` 四元数几何；旧 Float64 兼容显示 |
| PNG | UInt8、UInt16 | UInt8、UInt16（伪彩支持 RGB24） | 无损 |
| BMP / JPEG / PGM / WebP | Qt 支持的灰度输入 | UInt8（伪彩支持 RGB24，JPEG 支持质量设置） | JPEG 有损仅校验尺寸和解码 |

## 多线程与 CUDA 加速

- **CPU 调度、HDD/SSD 自适应与内存预算**：自动模式默认 `idealThreadCount - 2` 个工作线程（12 线程机器为 10 线程，保留主线程交互预算；手动模式支持最高 `idealThreadCount`）；按 `std::max(1, threads / actualWorkers)` 动态划分 OpenCV 内部线程数。通过 Windows 免管理员权限 `IOCTL_STORAGE_QUERY_PROPERTY(StorageDeviceSeekPenaltyProperty)` 自动识别源盘/目标盘介质：
  - **HDD 机械源盘**：启用 **1 路严格顺序预读线程**，将文件连续读入有界大内存队列（上限 `内存预算 × 50%`，无硬封顶）供全部工作线程从内存并行解码（含 `TIFFClientOpen` 内存流局部 ROI 解码），杜绝多路磁头寻道抖动；
  - **SSD / NVMe**：读、写并发上限均放开至 `qBound(4, threads, 64)`（最高 **64 路**）；HDD 目标盘收敛至 2 路写（源/目标同机械盘收敛至 1 路）；网络盘/虚拟盘回退 4 路。
  - 物理内存预算默认 `75%`，任务页「内存上限」支持 `10%～90%` 可调，并同步受实时可用内存安全裕量约束。
- **CUDA 设备常驻管线（`ct_batch_cuda`）**：可选 CMake 开关 `CTSTUDIO_BATCH_CUDA=ON`，链接 `CUDA::cudart` 与 `CUDA::cufft`，编译参数 `--fmad=false`（禁用融合乘加与 FP16/fast-math，不依赖 OpenCV CUDA）。
  - 双非阻塞 CUDA 流池（上限 2 路），显存预算严格不超过总显存 60% 且受实时可用显存约束，超预算或出错自动回退 CPU 并记录原因。
  - 单帧设备常驻会话 `cuda::ResidentSession` 支持在显存内连续执行：ROI 裁剪、暗场/平场/坏点校正、均值/高斯/双边降噪、形态学 7 运算、反相/USM/高斯背景扣除、cuFFT 频域滤波（低通/高通/带通/带阻/陷波）、cuFFT Wiener/RL 反卷积、双精度极值统计与全部 9 种目标类型线性映射打包；多帧提供双精度 `cuda::FrameAccumulator`（帧平均/时间递归滤波）。
  - 生产路径不再强制逐帧双跑 CPU（精度由单元测试门禁保证，另提供调试开关「严格 GPU/CPU 逐帧核验」按需开启）；`Auto` 模式根据算子密度、像素规模与显存预算自动路由。

## 模块化源码架构

本轮升级同步完成系统化分层解耦，确保核心计算与 IO 层零 `QWidget` 依赖：

| 层级 | 文件 | 职责 |
|---|---|---|
| IO 层（`ct_image_io`） | `src/io/ImageDataDescriptor.h`、`src/io/CtImageCodec.{h,cpp}`、`src/io/ImageCodecRegistry.{h,cpp}` | 9 种像素类型与统一 `computeNativeRange()`；统一 `ImageDecodeOptions`（含 `forBatch()`）重载读写与跨代码页 Unicode 编解码 |
| 批处理引擎（`ct_image_processing`） | `src/processing/BatchExecutionInternal.h`、`BatchStorageScheduler.cpp`、`BatchFramePipeline.cpp`、`BatchCudaBridge.cpp`、`BatchProcessing.cpp` | 存储介质识别/I/O 调度与原子写入、单帧解码/ROI/滤镜与组合成、CUDA 显存常驻桥接、对外 `BatchProcessingEngine` 编排与 JSON 序列化 |
| CUDA 后端（`ct_batch_cuda`） | `src/processing/BatchCuda.h`、`src/processing/BatchCuda.cu` | 设备常驻管线 `ResidentSession`、多帧双精度累加与 cuFFT 频域/反卷积内核 |
| 批处理中心 UI（`ct_application_modules`） | `src/ui/dialogs/BatchPreviewWidgets.h`、`BatchStudioInternal.h`、`BatchStudioTabs.cpp`、`BatchStudio.cpp` | 轻量直方图与实时缩放 RGB 预览控件、5 页签构建与方案同步、主壳/列表/嵌入 `ImageWindow` 预览与任务调度 |
| 专项回归测试 | `tests/CtBatchAndCodecTest.cpp` | 原生 9 类型、扩展编解码、批处理引擎、CUDA 常驻精度、高吞吐流水线、Unicode 路径与 BatchStudio UI 全套专项回归（编入 `CtImageProcessingTest`） |
