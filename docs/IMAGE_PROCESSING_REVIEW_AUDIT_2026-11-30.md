# 图像处理架构 review 的复核

日期：2026-11-30。被审核文件：用户提供的 `image_processing_architecture_review.md`（Antigravity brain目录，原文未修改）。依据是当前工作区，包括基线 `bc2fbfa6` 之后尚未提交的增强、校准、ITK、配方与多图功能，不只看HEAD。

结论：**方向可采纳，但不能原样作为实施计划。** UI同步等待、显示计算与控件数据耦合确实存在；“没有配方”“无法无头处理”等判断需纠正。原文漏掉了比部分性能优化更优先的取消和图像版本失效问题，并且移除join的建议缺少生命周期前提。

## 已确认的行为与优先级

### P1：取消与换图不能阻止旧任务提交，原文高估了代号保护

[`cancelRunningFilter`](../src/ui/windows/ImageWindow.cpp#L513)只设置取消位，没有增加代号。[普通滤波完成回调](../src/ui/windows/ImageWindow.cpp#L573)检查代号和结果的canceled字段，没有检查当前取消位或输入图像版本；[自定义任务](../src/ui/windows/ImageWindow.cpp#L673)相同。[openInMemoryImage](../src/ui/windows/ImageWindow.cpp#L1006)与[openFile](../src/ui/windows/ImageWindow.cpp#L906)在换图时调用取消，但同样未使任务代号失效。

部分算法不读取取消位，比如[双边滤波](../src/processing/DenoisingAlgorithms.cpp#L241)及[BM3D](../src/processing/DenoisingAlgorithms.cpp#L812)。所以“旧任务不能提交”只对被新任务代号替换的情况成立，不覆盖单独取消、换图、实时帧前进及同文档撤销。

隔离探针：不可中断模拟任务输出5000；取消后仍提交5000（原图1000）；同窗口换成9000后，旧任务仍覆盖为5000。用户在图像工具栏打开文件的[实际路径](../src/ui/windows/ImageWindow.cpp#L1253)会复用当前窗口，不只是测试接口风险。

建议：每个任务独立取消令牌，捕获文档身份、输入revision及任务代号；取消/替换图像后无条件拒绝过期结果。取消响应速度与禁止提交是两项不同的契约，不能依赖算法主动检查才能保证后者。

### P1：UI线程join属实，但不能直接detach或扔给守护线程

[`applyFilterAsync`](../src/ui/windows/ImageWindow.cpp#L538)、[`applyCustomTaskAsync`](../src/ui/windows/ImageWindow.cpp#L642)、[`applyRecipeAsync`](../src/ui/windows/ImageWindow.cpp#L692)和[析构](../src/ui/windows/ImageWindow.cpp#L261)均同步等待；[MultiImageStudioDialog](../src/ui/dialogs/RecipeAndMultiImageDialogs.cpp#L893)也有同类关闭等待，原文范围没有覆盖。

受控探针让旧任务等待180ms，UI调用下一任务耗时187ms，确认同步等待路径。**这不是BM3D或真机性能数据，也不证明永久死锁。** 当前大多表现为算法返回前UI无响应；算法永不返回时才可能一直等待。通用参数窗会在busy时禁用应用按钮，因此“同一窗连续改参数必然重入”也不能一概而论，关闭与其他任务入口仍有风险。

关键修正：当前worker[捕获裸this](../src/ui/windows/ImageWindow.cpp#L554)，取消上下文指向ImageWindow成员，之后还写filterRunning_。QPointer只保护部分UI回调。直接去掉join让对象先析构，会新增悬空引用。应先把任务状态和结果所有权迁出窗口，再由有界执行器回收；应用退出也必须有受管理的收束路径。

### P1：实时窗口离线处理与撤销混用可显示旧帧

原文第6项成立。[实时帧](../src/ui/components/ImageCanvas.cpp#L185)清除processed标志，但[历史栈](../src/ui/windows/ImageWindow.cpp#L506)继续有效，普通[处理按钮](../src/ui/dialogs/ImageToolDialogs.cpp#L455)也未按LiveStream禁用。[撤销回写](../src/ui/windows/ImageWindow.cpp#L114)不核对帧身份。

探针：实时帧1000→两次离线处理→新实时帧9000→撤销，显示回1000。不是每一次首步撤销都会复现，需要历史中存在先前处理态；原文应给出这个明确条件。下一帧又会覆盖，可能造成显示与测量对象混淆，不代表正式RunStore原始数据被改写。

建议：实时预览与冻结文档明确区分。离线处理/像素撤销应针对冻结输入；流式校准、平均、递归维持独立配置与帧序列。不要把测量、视图参数和像素撤销全部一刀切禁用。

### P2：实时显示成本成立，且原文漏掉新增的更重路径

[`DeviceModule`](../src/CtModules.cpp#L1064)只取最新预览，UI同步调用ImageWindow；Canvas执行整帧memcpy、[统计](../src/ui/components/ImageCanvas.cpp#L484)、[映射](../src/ui/components/ImageCanvas.cpp#L802)，有测量时重算。原文对此判断正确，模拟器[小尺寸限制](../src/acquisition/VarexD4343Adapter.cpp#L452)也仍存在，但这只能说明验收缺少代表性尺寸，不能据此断言实机已不达标。

新增遗漏：[`updateLiveStreamFrame`](../src/ui/windows/ImageWindow.cpp#L1053)在UI调用链执行软校准、滑动平均和递归滤波。其中[`CalibrationWorkspace::maps`](../src/processing/CalibrationAlgorithms.cpp#L157)每次复制时深克隆所有非空校准Mat；只打开一项校准也可能复制其他已加载图。后续统计/映射后台化之前，应将这些一并纳入性能预算，否则瓶颈仍在UI线程。

建议记录完整链路的帧龄、UI事件延迟、p50/p95/p99、处理吞吐、预览丢弃及峰值内存。覆盖真实能力返回的尺寸、无校准/全部校准、有无测量、单/多视图；20Hz定时器不等于保证20fps。不改变正式数据写盘与缺帧错误策略。

## 对原文七项的逐项裁定

| 原文判断 | 裁定 | 修正 |
| --- | --- | --- |
| 高1：UI join、不可中断算子 | 成立，修复建议需补前提 | 先独立任务生命周期；不同算法分别验证取消能力及分块等价性，不能统一强行切块 |
| 高2：缓冲归Canvas、缺ImageDocument | 结构事实成立，严重度需分开 | 作为P2架构演进项；算法/编解码/配方本身已无Widget，现有无头计算能力不能说不存在。缺的是统一可共享的文档状态、历史及生命周期 |
| 中3：深拷贝和重复σ | 主要成立 | 明确实际深拷贝与QImage隐式共享；ensureCvMat按dirty缓存，只有测量等使用时发生，不是每次必拷。σ仅MAD采样，前面的float转换/卷积仍全图 |
| 中4：单工作图、量化、无配方、快照历史 | 部分成立，存在错误事实 | 单物化工作图和25步快照成立；已有版本化双层预设/recipe、导入导出及executeRecipe。大部分算子仍还原输入整数位深，但链路通过outputMat传递，不是每步都从QImage重新读取 |
| 中5：全图UI显示计算与模拟尺寸 | 成立，缺性能实测 | 补入软校准/平均/递归和校准图clone，明确预览与正式数据分支；不得用小帧通过推导大帧性能 |
| 中6：实时处理/历史语义 | 成立，提升为P1 | 已复现旧帧恢复，须先明确冻结/流式契约及帧身份 |
| 低7：线程过量/TV串行 | 风险成立，部分推断未验证 | 大核中值线程数是min(硬件并发,行数/32)，不是每次必创建所有核数；后端实测为Concurrency，非TBB不等于无并行。多窗口并发预算应同时考虑OpenCV、ITK与自建线程 |

## 应更正或收紧的建议

1. **“当前无法编译”已不适用。** 本次实际增量构建CTStudio和CtImageProcessingTest成功，17项处理测试通过。原文是当时状态，不能继承为当前结论。
2. **已有配方，也有可独立调用的计算层。** [ProcessingPresetStore](../src/processing/ProcessingPresetStore.h#L81)持久化版本1预设；[executeRecipe](../src/processing/ProcessingPresetStore.cpp#L590)按outputMat串联，已有[配方测试](../tests/CtImageProcessingTest.cpp#L1007)。Canvas数据模型仍应改进，但不需要重建已有注册表和配方系统。
3. **快照不等于每个QImage对象都深拷贝。** 相邻命令before/after及Canvas可共享数据，不能按对象数量乘整图。25个不同结果的16位9MP数据本身仍约450MB，外加原图、临时Mat、显示、校准及其他文档，确实需要按字节预算；这是估算，不是已测峰值。依据：[Qt隐式共享](https://doc.qt.io/qt-6/implicit-sharing.html)、[QImage](https://doc.qt.io/qt-6/qimage.html)。
4. **32F不是无代价通用替换。** [dynamicRangeMax](../src/processing/CvQtBridge.h#L69)只区分16U与其他类型，多个算子按8/16输入归一化；[ITK输出](../src/processing/ItkAlgorithms.cpp#L294)也显式回到输入深度。应先定义位深、强度单位、范围、支持类型、精度与输出语义。非8/16输入在bridge转8U且不缩放已用探针确认，但未证明现有内置算子正在把错误32F送到此处。
5. **取消不能只靠分块，分块不能默认等价。** 局部卷积可以验证halo/crop；BM3D多阶段聚合、NLM搜索范围、FFT/维纳全局域、ITK复原/配准各不相同。先保证结果作废和UI存活，再分别设计中断点/ITK observer/可验证的分块；不能统一承诺“重叠一个搜索窗口就正确”。
6. **不能直接以recipe重放代替精确撤销。** 重放依赖不可变原始帧、校准图/外部文件内容与版本、算法版本及参数、随机性、多图输入、几何和像素尺寸。当前校准还读取可变全局workspace。应先做快照字节预算及依赖快照，再谈淘汰缓存后重放；不能让撤销结果因模板变化而改变。
7. **零拷贝是所有权契约，不是简单包装裸指针。** 外部QImage/cv::Mat视图须保有源owner、步长、对齐与只读约束；Mat可写别名也可能绕过QImage的CoW保护。固定64字节对齐可以评估，但不是现有正确性的必要条件。
8. **GPU结论只能是待测决策。** 同意暂不因本review强制引入CUDA或替换技术栈；10MP/15fps/30ms没有本机和真机证据，只能列为待确认目标。上传、同步、绘制、资源管理仍有成本，不能写“零开销”；opengl32sw.dll存在也不证明软件GL回退已验收。缩小采样改善须检查细线与测量叠加，不能保证启用mipmap就完全无混叠。三维重建按产品边界另行立项。

## 校正后的推进顺序

1. 先补取消/换图/任务输入revision、实时冻结与历史隔离的回归；独立任务状态，消除UI等待及关闭时悬空风险。
2. 定义源图/工作图/显示图、位深/单位、任务结果、校准与几何来源契约；在现有计算层和配方上逐步抽文档模型，不整体推倒。
3. 增加代表性大帧与并发预算测试，先量化再调整预览后台链路、校准图缓存、σ开销与快照内存预算。
4. 选择性实现并行、分块与共享buffer，逐算法核对输出等价性和取消；有数据后再决定GPU显示。

## 本次验证与限制

- 只新增本复核文档及docs/README入口；原review及项目现有代码/未提交修改保留，不提交或推送本次审查。
- 命令：MSVC14.44环境下 `cmake --build --preset windows-msvc-release --target CTStudio CtImageProcessingTest --parallel 4`；构建成功（no work to do）。`ctest --test-dir out/build/windows-msvc-release -R "^CtImageProcessing$" --output-on-failure`：1/1程序、17项通过，6.34秒。
- 临时探针在out/acceptance/architecture-review-20261130，复用当前Release编译参数与库，不修改主程序/CMake；使用QStandardPaths测试模式、小型合成图与受控阻塞任务。4种行为均复现；float bridge输出8位并饱和；cv::getBuildInformation显示Parallel framework: Concurrency。
- 探针首次运行因独立目录缺Qt平台插件搜索路径未能初始化；明确指向现有platforms后成功。属于探针部署问题，不当作CTStudio缺陷。所有临时进程已退出。
- 本次未重跑完整Debug/Release CTest、未做BM3D/真机大图性能基准、未连接设备或出束；不修改UI，无新增UI视觉验收主张。现有17项通过不能替代本报告提出的异步/内存/大帧测试。
- Context7当前无可用工具，QImage共享/外部缓冲语义以Qt官方文档及项目Qt6.11实现契约核对；网页当前为滚动版6.x，不据此声称新API已在6.11可用。

## 架构、工作缓冲、GPU及并行的补充复审

本节为用户进一步询问后的当前源码核对与小型测量。以下接口/阶段是建议，未在产品代码实施，不改变既有功能或设计契约。

### 工作缓冲的准确结论

静态图已经分离rawImage_与processedImage_；image_是当前选取/显示分析用的图，display_是显示映射结果，cachedCvMat_是按dirty更新的计算缓存。worker还取得独立复制的srcMat，并由算法创建输出/临时Mat。因此不能说“没有工作缓冲”或“算法直接覆盖原始图”。

真正缺少的是独立于QWidget的文档所有权、统一类型/强度语义、有界工作内存及任务提交契约。processedImage_是已提交的工作结果，并不等于通用scratch池。实时窗口每帧清除raw/processed状态，也不提供稳定的离线处理输入身份。

建议区分：

- CaptureBuffer：不可变原始帧/线数据及身份、时间和位置，正式保存不经显示量化。
- WorkingImage：文档当前处理结果及revision、处理来源；保留算法需要的8/16/32F类型与强度单位，不无条件改成32F。
- JobScratch：任务私有或池化复用的中间buffer，按尺寸/类型匹配；共享读输入不能被复用为可写输出。必要时双缓冲，复杂FFT/复原按实际所需中间结果分配。
- DisplaySurface：8位显示图或GPU纹理；窗宽、Gamma、反相、缩放不回写原始像素，像素探针/测量读取约定的数据域。

### 本机合成帧CPU准备测量

MSVC14.44、当前Release库；独立探针使用现有ImageWindow::updateLiveStreamFrame，每组合2帧预热+12帧计时。输入为合成16位灰度，分别测基础、暗场+平场、4帧滑动平均+默认递归。窗口不显示，不触发屏幕绘制，无测量对象；数据生成与校准图建立在计时外，校准图在现有逐帧读取路径中的clone计入耗时。没有真实设备、SDK、网络或出束。

| 合成尺寸 | 配置 | 中位CPU准备耗时 | 本轮最大值 |
| --- | --- | --- | --- |
| 1024×1024 | 基础 | 2.33ms | 2.79ms |
| 1024×1024 | 暗场+平场 | 8.00ms | 9.21ms |
| 1024×1024 | 滑动平均+递归 | 25.72ms | 28.23ms |
| 3072×3072 | 基础 | 24.06ms | 25.91ms |
| 3072×3072 | 暗场+平场 | 78.14ms | 118.96ms |
| 3072×3072 | 滑动平均+递归 | 239.88ms | 272.86ms |

这是当前机器及当时负载下的短样本微测量，不是P95/P99、真机尺寸声明、端到端FPS或GPU比较。3072²仅为压力样本，不代表4343HE实际模式。若产品目标为20Hz预览，一帧周期为50ms，上述两种重处理配置仅CPU准备已超过该周期，且尚未包含绘制/输入事件/测量。结论是当前UI同步处理需要迁移，不能从这些数字推导“必须GPU才能满足所有场景”。

源码、构建脚本和日志保留在out/acceptance/image-pipeline-review-20261130；复用当前Release编译参数及库，不修改产品/CMake。探针退出0；本补充不重复运行刚通过的77项完整回归，不声称新增正式性能测试或UI视觉验收。

### 建议的职责划分

ImageDocument持有原图引用、工作结果、元数据、来源、revision和历史；每个视图单独保存zoom/pan等显示状态。ProcessingExecutor接受输入快照和参数，拥有任务取消及工作内存；所有结果检查documentId/revision/jobId后提交。显示/统计准备作为独立服务，UI只提交视图状态和呈现结果。

实时流按顺序执行有状态的滑动平均/递归，允许在一帧内部并行，不将同一递归序列的相邻帧随意并发。预览只取最新且队列有界；正式数据另走完整性受控的写盘路径，不能沿用预览丢帧策略。离线任务支持冻结输入，不能让实时历史覆盖新帧。

### GPU显示决策

建议将GPU显示作为大幅面连续DR目标后端进行验证，并保留Raster回退；当前第一优先级仍是任务正确性和UI解耦。可以用QOpenGLWidget实现16位纹理上传、shader窗宽/Gamma/反相与缩放，Qt官方支持在Widgets中集成该控件：[Qt6.11 QOpenGLWidget](https://doc.qt.io/qt-6.11/qopenglwidget.html)。

GPU显示不会自动加速CPU上的暗/平场、平均、递归、σ统计或ITK/OpenCV算子；也不意味着无上传/同步开销。先做代表性数据对比，再决定预览算子是否值得常驻GPU。CPU原始值及计量契约保持独立，避免逐帧GPU读回。必须验收ADS浮动/重停靠、上下文重建、资源释放、多视图/DPI、远程桌面及软件回退；仅有OpenGL DLL不算通过。

CUDA计算不作为默认全量迁移目标。按具体算子覆盖、传输成本、输出误差和部署条件选择后端，保持CPU参考实现。CT重建仍按产品范围单独立项。

### 多线程计算决策

项目已经使用每窗口worker、部分自建并行循环及OpenCV/ITK内部并行；OpenCV实际后端此前确认是Windows Concurrency。问题是缺少跨窗口/库的并发预算，同时UI仍同步执行实时处理。

建议引入有界全局处理调度并协调算子内部线程数；预览、采集和写盘不能被离线批处理饿死。自定义独立像素/行循环可评估cv::parallel_for_，不逐次临时创建全核线程；依赖数据及归约须正确拆分。[OpenCV4.12 parallel_for_官方说明](https://docs.opencv.org/4.12.0/d7/dff/tutorial_how_to_use_OpenCV_parallel_for_.html)。线程上限根据测量配置，不能同时假定多个重任务各占满所有核心。

实施顺序：先补输入revision/取消/非阻塞回收，再拆文档与显示准备；随后减少校准图clone、重复σ和格式转换、增加快照字节预算，并验证并行；最后对比GPU显示。验收使用实际设备模式的尺寸/帧率，覆盖预览丢弃、正式数据完整性、交互延迟、任务取消、内存峰值及输出数值一致性。
