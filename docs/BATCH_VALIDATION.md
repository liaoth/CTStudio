# 批量处理验收记录

环境为 Windows x64、MSVC 19.44、Qt 6.11.0、OpenCV 4.12、ITK 5.4.4、CUDA 12.5、RTX 4060 Ti。基于本地 Release 配置，保持既有 GPU 显示与软件渲染最多相差一个色阶的标准。设备功能仅使用模拟器。路径相对工作区，out 下内容不纳入源代码版本管理。

## 文件浏览器性能

在文件浏览面板显示后开始计时。加载目标是目录列表本身，测试没有打开图像、读取 DICOM 头或生成缩略图。界面阻塞以事件循环两次采样之间的最长时间近似。下表为本机观察值，单位毫秒。

| 目录与实现 | 入口返回 | 首批 | 全部 | 最长事件间隔 |
|---|---:|---:|---:|---:|
| DCIM 原模型 | 1 | 73 | 1709 | 1636 |
| DCIM 仅关闭自动列宽 | 0 | 55 | 1285 | 1230 |
| DCIM 新模型，20 次重新进入 | 0 | 11～22 | 65～83 | 最大 12 |
| 模拟目录 10000 项 | 0 | 37 | 231 | 10 |
| 模拟目录 50000 项 | 0 | 167 | 1226 | 13 |
| 模拟目录 100000 项 | 0 | 293 | 2981 | 18 |

只改列宽仍有超过一秒的界面阻塞。新实现把目录访问、过滤及自然排序交给工作线程，取消旧任务，主线程每次最多插入 256 个节点。图标从应用资源获取。证据支持原目录模型在列表更新阶段阻塞，尚不能把耗时精确分摊到 Windows Shell、排序和视图布局。首批时间包含整目录后台排序，大型网络目录有可能等待更久。现场以重复进入根目录为主，没有把它当成连续展开折叠的内存泄漏证明。

数据见 out/browse-before.log、browse-column.log、browse-after.log、browse-10000.log、browse-50000.log、browse-100000.log。

## 转换与计算

6 张 1280 × 960 的合成 Float32 灰度图转 RAW UInt16，使用同一批次范围。计时包括读取、双精度缓存、映射、写入、回读和报告。所有比较均以文件字节一致为通过条件。不是纯 GPU 内核吞吐测试。

| 执行方式 | 首轮耗时 | 重测耗时 |
|---|---:|---:|
| CPU 单线程 | 883 ms | 929 ms |
| CPU 六线程 | 380 ms | 407 ms |
| GPU 优先，六工作线程，逐帧 CPU 校验 | 592 ms | 520 ms |

当前 GPU 方案增加了传输与双重计算开销，未超过多线程 CPU。自动模式使用 CPU。GPU 优先模式保留逐像素校验，未降低精度。没有测到覆盖全部算法、全部尺寸的最优后端切换阈值。见 out/native.log。

首轮现场转换使用 3001 张 DICOM，UInt16 原值直接写入无损压缩 TIFF。全部回读对比通过，321839 ms，平均每秒 9.32 张。详见 out/dcim-check/CTStudio-VlaCHC/report.json。报告和输出使用独立目录。

## 界面检查

- out/native-snapshot-8138a76 保存 CTStudio.exe 的模拟运行截图。页面、主题、工具窗口及工作区等 20 个检查项通过。真实切片 00000.dcm 的读数为 774 × 2513，UInt16，有效 16 位，类型 0～65535，实测 0～2044，W 2045，L 1022。窄图像窗口使用第二行放置窗宽窗位。
- out/native-final-native-matrix 与 out/native-final-4k-matrix 的五份 matrix.csv 共 1280 行，errors 合计为 0。100%、125% 使用本机桌面，150%、175%、200% 使用 Qt offscreen 虚拟 4K 屏幕，未验证多台实体显示器之间拖动。
- out/batch-preview 使用 Release 测试进程直接实例化真实批量窗口，检查转换、裁剪、处理、序列、任务五页和图像窗口。检查过中文窄窗信息省略、英文算法名、裁剪框、右侧横向滚动及图标缺失。截图生成不等于逐项人工视觉审阅。

## 风险与未覆盖项

详见 [能力和限制](NATIVE_BATCH.md)。目前没有完整验证真实传感器接入、厂商压缩 DICOM、所有算法排列组合、断电恢复、异常网络文件系统、磁盘与显存耗尽故障注入。未执行实际硬件操作。

## 最终 Release 检查

- out/final-batch-ctest.log 记录 8 个套件全部通过，串行用时 233.55 秒。out/batch-full-tests.log 的 8 个可执行程序分别报告 25、20、25、42、35、51、18、6 项通过，合计 222 项。常规 CTest 会跳过按环境变量开启的 RibbonMatrix，另行启动五次已通过。真实目录、截图和大目录入口的默认空运行不能作为实际验收证据，单独运行结果见下文。
- out/batch-sim-varex4343he.log 和 out/batch-sim-xrayworx.log 分别记录两项独立模拟测试通过。没有注册 COM、连接设备或发出实际射线。
- out/batch-parity-*.xml 共 15 份，在原生 NVIDIA OpenGL 上每个缩放档运行 3 次，每次 15 项，合计 225 项。最大偏差 1 个色阶。
- out/browse-release.log 在第二轮大批量转换后台运行时重复进入真实目录 20 次。入口 0～1 ms，首批 14～42 ms，全部 71～116 ms，最大一次事件间隔 14 ms。
- out/batch-final-shots 在五档缩放的 Qt 虚拟 4K 环境保存 240 张批量界面截图。out/batch-preview 为本机原生桌面截图。完整缩放截图已生成并抽查，未逐张人工检查。
- out/CTStudio-Release-x64.zip 包含程序和运行依赖。SHA-256 为 2e06fcff6a15769bfd3e0069c4183f2d44089cb49901a2b874bad91229e90f16。解压至 out/package-smoke，PATH 限制为 Windows 系统目录，移除 QT_PLUGIN_PATH 和 QT_QPA_PLATFORM_PLUGIN_PATH。运行 CTStudio.exe 的 --ui-snapshot 和 --no-restore，使用只读现场首张图像，退出码 0。out/installed-snapshot-1d7cf6b/report.txt 共 20 项通过。这是本机安装验证，没有在另一台纯净系统上执行。
- 最终程序复跑现场数据，out/dcim-release/CTStudio-qqmpsq/report.json 中有 3001 个不同输入和 3001 个可读取的输出，全部 UInt16 原值，无映射、无限幅或非有限样本。每张 TIFF 回读比对像素，在具有定位信息时核对方向、位置与平面间距。用时 347407 ms，约 8.64 张/秒。输出图像合计 8.30 GiB。此次与其他回归测试并行运行，观测到转换测试进程峰值工作集约 263 MiB，未独立测量峰值显存。
- out/batch-ribbon.csv 汇总五份矩阵，out/batch-parity.json 汇总原始 XML 中的最大色阶差。out/batch-full-tests.log 是全量串行测试原始日志。
