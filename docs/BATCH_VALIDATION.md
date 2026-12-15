# 批量处理与原始像素升级验收记录（v2）

环境为 Windows x64、MSVC 19.44（`vcvars_ver=14.44`）、Qt 6.11.0、OpenCV 4.12、ITK 5.4.4、CUDA 12.5.40、NVIDIA GeForce RTX 4060 Ti（8 GB VRAM）、12 逻辑 CPU、32 GB RAM。基于本地 Release 配置（`CTSTUDIO_BATCH_CUDA=ON`），全程使用模拟环境，不连接真实设备、不注册 COM、不出束。三套真实工业 CT 数据目录严格只读，输出全部写入工作区 `out/validation-v2/`。

## 一、文件浏览器性能（DCIM 与大目录）

在文件浏览面板显示后计时，展开目录不解析 DICOM 头、不读取像素、不生成缩略图。

| 目录与实现 | 入口返回 | 首批显示 | 全部加载 | 最长主线程阻塞 |
|---|---:|---:|---:|---:|
| DCIM 原 `QFileSystemModel`（历史基线） | 1 ms | 73 ms | 1,709 ms | 1,636 ms |
| DCIM 仅关闭自动列宽（历史基线） | 0 ms | 55 ms | 1,285 ms | 1,230 ms |
| DCIM 新异步模型（v2，20 轮重复进入） | **0 ms** | **11～38 ms** | **64～88 ms** | **8～11 ms** |
| 模拟目录 10,000 项（基线实测） | 0 ms | 37 ms | 231 ms | 10 ms |
| 模拟目录 50,000 项（基线实测） | 0 ms | 167 ms | 1,226 ms | 13 ms |
| 模拟目录 100,000 项（基线实测） | 0 ms | 293 ms | 2,981 ms | 18 ms |

- 新增 `DirectoryModel::sort()` 后台线程池内存重排（不重扫磁盘），`DirectoryModelInMemoryResort` 通过（600 项内存异步倒序重排无需触盘）。
- 所有性能指标远优于验收目标（反馈 ≤ 100 ms、首批 ≤ 500 ms、3,001 项 ≤ 2 s、单次主线程阻塞 ≤ 100 ms）。

## 二、CUDA 多算子显存常驻精度与性能对比

`CudaResidentMultiOpParityAndBenchmark`（4 × `1024×1024` `UInt16` 图像，8 线程 CPU vs RTX 4060 Ti 显存常驻 CUDA，v5 全链路优化：无压缩大条带 TIFF + 免 `display()` 解码 + SSD 12 路并发 + 快速头校验，编译参数 `--fmad=false`）：

| 算子 | 8 线程 CPU（原始 → v5） | RTX 4060 Ti CUDA（原始 → v5） | 内部像素 RMS 误差（满量程 65535） | 最大像素差 |
|---|---:|---:|---:|---:|
| `denoise.mean`（均值滤波） | 310 ms → **45 ms（6.89×）** | 311 ms → **57 ms（5.46×）** | **0.00** | **0.00** |
| `denoise.gaussian`（高斯滤波） | 289 ms → **47 ms（6.15×）** | 288 ms → **60 ms（4.80×）** | **0.51** | **1.00** |
| `denoise.bilateral`（双边滤波） | 325 ms → **123 ms（2.64×）** | 365 ms → **131 ms（2.79×）** | 19.56（0.030%） | 48.00 |
| `morph.ops`（形态学开运算） | 241 ms → **45 ms（5.36×）** | 254 ms → **65 ms（3.91×）** | **0.00** | **0.00** |
| `enhance.invert`（反相） | 296 ms → **44 ms（6.73×）** | 245 ms → **57 ms（4.30×）** | **0.00** | **0.00** |
| `enhance.usm`（USM 锐化） | 253 ms → **59 ms（4.29×）** | 242 ms → **64 ms（3.78×）** | **0.00** | **0.00** |
| `freq.fft`（cuFFT 高斯低通） | 342 ms → **134 ms（2.55×）** | 262 ms → **140 ms（1.87×）** | 24.59（0.038%） | 73.00 |
| `restore.deconv`（cuFFT Wiener） | 408 ms → **252 ms（1.62×）** | 259 ms → **70 ms（3.70×）** | 1948.78（边界填充差异） | 4625.00 |

`BatchStudioBackendParity`（6 × `1280×960` `Float32` → `UInt16` 整批共享范围映射，两阶段全内存驻留，逐字节比对 100% 一致）：
- CPU 单线程：1,021 ms → v4 834 ms → **v5 112 ms（9.12×）**
- CPU 6 线程：482 ms → v4 234 ms → **v5 43 ms（11.21×）**
- CUDA RTX 4060 Ti（显存常驻）：491 ms → v4 266 ms → **v5 56 ms（8.77×）**（逐字节完全一致）

## 三、三套真实工业 CT 只读数据集全量验收（v5 大内存预读 + 两阶段全内存驻留 + HDD/SSD 自适应 + 局部 ROI 零拷贝）

源盘 `F:` 为 4 TB 5400 RPM SATA 机械盘（`ST4000VX015`），目标盘 `G:` 为 PCIe 4.0 NVMe SSD（`E680 40E 2TB`）。

| 真实数据集（只读） | 规模与任务 | 原始基线 | v4 耗时 | **v5 最终耗时** | 总加速比 | 写入 / 失败 | 输出校验 |
|---|---|---:|---:|---:|---:|---:|---|
| `F:\CT\电路板-2\DCIM` | 3,001 张 `774×2513` `UInt16` DICOM（11.68 GB）→ 无压缩 TIFF | 318.9 s（v2: 218.0 s） | 118.0 s | **84.4 s**（35.6 张/s，138 MB/s 跑满机械盘顺序读） | **3.78×**（较 v2 **2.58×**） | **3,001 / 0** | 3,001 个无压缩 `.tif`（`compression=1`） |
| `F:\CT\elcb\Projection Data` | 1,440 张 `3079×3132` LZW `UInt16` TIFF（21.4 GB 盘上）ROI `1200×1200` 裁剪 → 无压缩 TIFF | 212.1 s | 206.0 s | **134.1 s**（160 MB/s 跑满机械盘顺序读 + 跳过 62% LZW 解压） | **1.58×**（节省 78.0 s） | **1,440 / 0** | 1,440 个无压缩 `.tif`（`1200×1200`，`compression=1`） |
| `F:\CT\切割件铝\Projection Data` | 720 张 `.rvct` Float32 RAW（4.05 GB）→ 共享范围 `UInt16` 无压缩 TIFF（8 线程 CPU） | 87.0 s | 45.9 s | **33.2 s**（含冷盘首读 HDD ~27 s + 内存中 8 核转换写盘 ~6 s） | **2.62×** | **720 / 0** | 720 个无压缩 `.tif`（`1263×1112`，`compression=1`） |
| `F:\CT\切割件铝\Projection Data` | 同上（720 张 `.rvct`，**RTX 4060 Ti 显存常驻 CUDA**） | 61.1 s | 17.2 s | **6.4 s**（**112.6 张/s**，两阶段全内存驻留 + 12 路 NVMe 并发写） | **9.56×**（较旧 CPU **13.6×**） | **720 / 0** | 720 个无压缩 `.tif`（`1263×1112`，`compression=1`） |

（验收临时输出目录已按 `docs/MAINTENANCE.md` 在核验完成后即时清理，三套真实目录保持只读零改动。架构模块化重构后复测 `F:\CT\切割件铝\Projection Data` 720 张 `.rvct`（热缓存）：CPU `4.42 s`（`163.0 FPS`）、CUDA resident `5.56 s`（`129.5 FPS`），`720 / 0` 失败，零性能退化。）

## 四、全量回归测试与代码质量检查

- **CTest 全量串行回归（Release）**：**8 / 8 套件全部通过（0 失败）**：
  - `CtAutoExposure`、`WorkbenchKit`、`CtMigration`、`CtAcquisition`、`CtImageProcessing`（51 项，拆分为 `tests/CtImageProcessingTest.cpp` + `tests/CtBatchAndCodecTest.cpp`，涵盖原生 9 类型/编解码/扁平输出/自定义 `.rvct`/CUDA 多算子/内存排序、状态栏精简切换、自定义 RAW 自动识别、批量配准/拼接/HDR 全参数、BatchStudio 复用 `ImageWindow`、PR #8 一至四轮审查回归 `Pr8ReviewP0P1Regressions` / `Pr8Round4ReviewRegressions`、`UncompressedOutputFastVerifyAndHighMemoryBudget`、`HighThroughputPrefetchInMemoryTwoStageAndPartialRoiParity` 及 `CrossCodePageUnicodePathsAndLiveRgbPreviewResize`）、`CtImagePipeline`（含 GPU/软件 ≤ 1 色阶一致与 3072×3072 非阻塞提交）、`CtVisual`、`CtPluginHost`。
- **仓库静态合规检查**（`python tools/check-repository.py`）：**通过**（617 文件、261 精选 Fluent SVG、双语翻译、零裸中文 UI 字符串、文档链接与安全边界全部通过）。

## 五、界面视觉验收与缺陷修复闭环

- 在临时截图目录生成双语（`zh_CN`/`en_US`）× 四套主题（Light / Dark / Cool Breeze / High Contrast）× 5 个 BatchStudio 页签与 `ImageWindow` 共 48 张真实 Release 截图，及清洁 PATH 主窗口快照。
- 独立视觉审计（v2 + v3 + v4 任务页新增「内存上限（10%～90%，默认 75%）」与「写后逐像素回读校验」复核）全部 `PASS`（0 项 P0/P1/P2 截断、重叠或对齐缺陷）：
  1. `BatchStudio.cpp` 英文预检按钮 `&` 未转义、`ImageWindow` 范围预设下拉按钮 `ImageRangePresetButton` 宽度偏窄导致箭头遮挡图标（v2 已修复复验通过）。
  2. v3 复审发现状态栏切换按钮 `Details` 复用了旧中文译文「说明」且缺少按钮轮廓与有效图标、`BatchStudio` 预览元数据条重复显示 `W × H` 且紧贴分割线、转换页默认高度微溢出 → 改用独立译文键 `Full Info`/`Brief`（中文「详情」/「精简」）并绑定精选图标 `document_bullet_list`、补充边框胶囊样式、去除重复分辨率前缀并增加 `8 px` 内边距、收紧转换页垂直间距与直方图高度；复截覆盖 4 主题双语全部 `PASS`。
  3. v4 任务页复核：`Memory limit` / `内存上限`（`75%`）与 `Write-time pixel readback verify` / `写后逐像素回读校验` 在 4 套主题与中英文下无截断、无重叠、对比度清晰（`PASS`）。

## 六、最终 Release 交付包

- 完整安装目录：`out/CTStudio-Batch-Release/`（可执行入口 `out/CTStudio-Batch-Release/bin/CTStudio.exe`）。
- 便携发布压缩包：`out/CTStudio-Release-x64.zip`（**241.03 MB**，SHA-256：`CD4E4FC7635167B67FDB4DC09F007170B3BD40F878047C505AA4DAE6A75539F8`），包含 `CTStudio.exe`、`WorkbenchCore/Widgets.dll`、Qt 6.11 插件、OpenCV 4.12、ITK 5.4.4 / GDCM / libtiff、以及 `cudart64_12.dll` / `cufft64_11.dll`。
- 清洁 PATH 冒烟测试（仅保留 `C:\Windows\System32;C:\Windows`）：`CTStudio.exe --no-restore --lang zh_CN --ui-snapshot` 退出码 `0`。

## 七、已知未验证边界

- 未在无 CUDA 驱动或第二台纯净 Windows 机器上独立测试便携包。
- 未执行真实硬件采集、真实 COM 注册、真机出束及多物理不同 DPI 显示器间拖拽验证。
