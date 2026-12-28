# 采集与重建文件

## 2026-12-18 D4343 方向与选区

在“设置 → 探测器图像”选择探测器原始分辨率。方向对整个面阵探测器生效，选区分别对应每种原始分辨率。先顺时针旋转 0、90、180 或 270 度，再按画面左右和上下翻转，最后裁剪。X、Y 从旋转翻转后的画面左上角起算，原点为 (0,0)，宽高按像素计。方向改变时沿用画面坐标，超出画幅时按边界限制。框选时预览显示完整画面，选区外变暗。运行期间保留最近的原始帧供设置预览，重启仅保留参数。

点击应用或保存设置后，后续 D4343 预览、单帧、录制、面阵 DR 和 CT 均只显示和输出选区。当前任务结束前不能更换方向。原始像素按索引重排，无插值。JPEG 和 BMP 沿用原有 8 位导出，保留 16 位请选 RAW、TIFF 或 16 位 PNG。自动曝光在选区内查找空气和工件，半自动允许重新框选。校正模板仍为全幅。线阵模式和磁盘中以前保存的文件保持原样。

本机共享配置位于 %ProgramData%/CTStudio/DetectorImages，按探测器身份散列命名，模拟与真实设备分开。配置写入失败时不替换当前配置。方向默认 0° 且不翻转，ROI 默认全幅。输入图像缺少对应分辨率的选区时使用全幅。恢复全幅仅清除当前分辨率的选区，重置本组会清除本探测器所有选区和方向。

### 重建坐标

将方向设置视为安装方向校正，变换后的完整图像定义正常朝向。机械测得的投影角度顺序、SOD、SDD 保持不变。90° 和 270° 时交换两轴像元间距。假设光轴落在完整探测器中心，以像素中心为坐标，主点为 ((W−1)/2−X, (H−1)/2−Y)。裁剪中心偏移为 ((X+w/2−W/2)·px, (Y+h/2−H/2)·py)，单位 mm，向右和向下为正。W、H 是校正后全幅尺寸，w、h 是选区尺寸。该计算不包含未标定的设备偏心或倾斜。

Acquisition.json 和 Frames.jsonl 中的 detectorImage 保存原始尺寸、旋转、翻转、选区、输出像素到探测器像素的仿射矩阵、主点及偏移。恢复导出使用冻结的几何记录。VG_Reconstruction.json 使用输出尺寸与物理尺寸，对非中心选区写入 detectorOffset，并按物方尺度调整重建范围。未在目标 VG 版本验证此偏移字段的识别和符号约定，首次偏心重建请对照 Acquisition.json 核对。裁剪丢弃的像素无法从文件恢复。

### 方向和选区验收记录

2026-12-18 在本机 Windows 上使用 cmake --build --preset local-debug 和 local-release 构建，Release 原地安装至 E:/CTStudio-Dev/apps/CTStudio，CTStudio.exe SHA-256 为 F28F761E92C185F81417EF8C525387BA9657DE69642268DBE1E2C6F6F0273DF2。

- CtAcquisitionTest 最终 Release 通过 69 项，跳过两项实机测试。Debug 通过 7 项专项。覆盖全部 16 种方向组合、行跨度、配置损坏、独立序列号、单帧、连续录制、DR 逐像素比对、CT 偏心选区及跨圈角度。见 out/local/orient-guard-*.log。
- CtAutoExposureTest 通过 26 项。CtImagePipelineTest 的方向、实时预览、冻结和流测试通过 9 项。CtMigrationTest 通过 25 项，未启用 RibbonMatrix。CtVisualTest 通过 21 项。见 out/local/orient-release-Ct*.log。
- 安装版 CTStudio.exe --ui-snapshot 通过 29 项。报告与设置页截图在 E:/CTStudio-Dev/acceptance/orientation-1218/installed/report.txt 和 detector-image.png。
- 使用模拟设备和临时配置测试，未出束、未连接真实硬件、未修改 PLC。未执行 VG 导入或重建。真实安装方向、主点、裁剪后视野和 VG 中偏移量需现场确认。

## 2026-12-18 面阵接收与停止采集

D4343 面阵 DR、CT 和实时预览按当前模式的 Mono16 存储大小计算接收上限，容量为 1 GiB 除以单帧字节数后向下取整。有效位数为 14 时仍按 16 位存储。3072 × 3072 时每帧 18 MiB，可容纳 56 帧，在 4 fps 下约为 14 秒。此数值只表示软件队列的容量。SDK 环形区和异步保存队列分别管理。保存队列默认 64 GiB，沿用已有用户设置。接收队列按需占用内存。

预览保留最新完整帧。录制开始时切换为顺序接收，Frames.jsonl 中的 sequence 从切换后的首个探测器帧号开始。出现接收溢出或序号缺口时，录制停在连续段末尾，已提交的文件继续写入。手动停止录制会恢复预览，未提交的接收队列不再录制。预览丢弃计数包含主动替换旧帧和切换时清空的旧帧，不能直接作为录制缺帧数。正式采集发现缺帧或溢出将失败，不能作为完整任务交付。

停止采集时先向源控制线程提交关束，再并发请求停采和停轴。系统确认三方反馈后释放占用。确认失败时保持锁定。探测器状态提示中可查看队列、峰值、末帧及错误，审计日志的 RunStop 记录请求来源、确认耗时和错误码。实机复验需要检查停止后连接状态、关束反馈、停轴反馈和下一次手动启动。

### 本机验收记录

2026-12-18 在 Windows 上使用 local-debug 和 local-release 构建。Release 安装至 E:/CTStudio-Dev/apps/CTStudio，CTStudio.exe 的 SHA-256 为 58AA6A6DBACA166CA10ACA374C2C0A6C3790AFA61ABCE868EC1F3ED841506BBA。安装版模拟截图中保存队列显示为 128 GiB，本轮保留该设置。

- 独立探测器库的 core、qt、sdk_contract 均通过。SDK 使用 FakeVcp。队列溢出和断线通过小队列和模拟故障注入，未实际占满 1 GiB。
- Release 采集 65 项通过，跳过 2 项实机测试。模拟 4 fps 下关束确认延迟 4715 ms 和 14500 ms，探测器在 2 秒检查窗口内先退出采集，关束未确认前拒绝再次启动。另验证连续启停 100 次、录制切换、丢帧和保存积压。3072 × 3072 容量以字节计算单独验证。
- 运动 39 项、界面 21 项、自动曝光 25 项、Debug 两组专项 15 项和 5 项通过。日志在 out/local/recv-*.log。安装版 --ui-snapshot 通过 28 项，见 E:/CTStudio-Dev/acceptance/recv-1218/installed/report.txt。
- 未连接真实设备、出束或修改 PLC。以上结果不替代实机停止与重新采集验证。

## 使用

在设置的文件页选择采集保存目录、DR 格式及 CT 格式。不修改时默认使用当前账户图片目录下的 CTStudio。写入任务按本地年份、DR 或 CT、启动时间、工件名称及防重名后缀分层。跨年不拆分正在采集的任务。

F9 启动面阵实时预览。采集配方下方可保存当前帧或开始录制。停止录制后仍保持预览，Shift+F9 停止采集与出束。录制目录内 Frames.jsonl 逐帧记录文件名和序号。录制结束后可直接开始新录制，各自使用独立目录和序号。

## 保存队列

在设置的文件页调整图像保存缓存，默认 64 GiB，可设 1 至 192 GiB。按需分配，系统动态预留物理内存的 20%（区间 1 GiB 至 16 GiB，例如 16 GiB 主机预留 3.2 GiB、32 GiB 主机预留 6.4 GiB、≥80 GiB 工作站封顶 16 GiB），避免中小内存主机因固定 16 GiB 预留而无法入队，同时在实时可用内存低于预留阈值（剩余可用不足 64 MiB）时立即触发低内存保护并在压力解除后恢复。缓存计入排队及写入中的原始帧、线块和派生图像，编码器工作空间、预览及 SDK 另占内存。80% 预警，95% 或预计剩余空间不足时执行保护。持续吞吐量不足时无法无限缓存。

- 步进 CT 在完整投影、线阵 CT 在完整切片处暂停。确认关束及停止，等待缓存降至 70% 以内且空间足够后手动继续。无法在安全边界前继续接收时终止采集并保留未完成记录。录制单独停止，不中断实时预览。
- 设备停止后任务进入 Finalizing，下一次采集可使用空闲设备。底部“保存队列”按输出图像列出序号、角度、大小和状态，原始帧组尚未凑齐时仅计入缓存。速度是每秒提交的归档及结果字节，剩余时间为按待存图像估算的参考值。编码期间无可靠百分比时显示横线。
- 写入失败后在列表右键重试任务或更换根目录。重试不重发任何设备命令。若迁移原始分块，原目录仍须可读。已保存文件不会覆盖，新的导出使用新目录。清除已完成只影响列表。未完成的扫描不会自动补帧或提升为完整任务。
- 退出可等待、取消，或二次确认后放弃等待中的数据。正在执行的单次文件操作须返回后才能结束。退出过程中已停止的设备不会因取消退出而重新启动。内存缓存无法抵御断电或进程崩溃。

执行配方按 DR 成像组、步进 CT 投影分别做四舍五入平均，排除丢弃帧。面阵连续 CT 依赖硬件编码触发。线阵 DR 输出拼接结果，线阵 CT 输出各层正弦图并保留索引。原始归档先写在任务下的 .capture-* 临时目录。默认在输出完成并校验后清理。以 `--ct-cache` 启动并保存面阵步进 CT 时保留该目录，供[双机接收](CT_STATION_RECEIVER.md)读取。采集机的常规导出、重建机的 TIFF 归档和正式切片发布各自有独立的完成状态。本地空间不足等导致导出失败时，在任务队列点“重新导出”，选择含 .capture-* 的任务目录。仅恢复已完成采集并保存了几何确认的任务，结果写入新目录，原故障目录保留。未完成的扫描只保留诊断数据。

## 几何和格式

S300 + 4343HE 使用当前有符号 PLC 坐标，SOD = 264.6620 − TY，SDD = 668.5079 − DY，单位 mm。像元尺寸为 0.139 mm 乘各方向的合并倍率。模拟器正坐标直接表示距离。实机标定点 TY = −550、DY = −1350 对应 SOD = 814.6620、SDD = 2018.5079。几何异常或未确认的源探组合不得生成正式 CBCT 模板。

推荐 16 位 TIFF。RAW 是无头小端 UInt16。DR 还支持 16 位 PNG、DICOM 和显示级 BMP、JPEG。后两者仅保留 8 位，选择前确认是否需要定量数据。DICOM 使用探测器本地坐标和 OT 模态。

VGSTUDIO MAX 2023.2 的 CT 重建模块中加载 VG_Reconstruction.json，保持 Projections 子目录及其文件名不变。使用厂商 JSON-itf 1.0 结构，参考 Information-1144-v007-001-en。投影列表使用采集顺序和实测角度。默认重建范围按物方视野估算，未修正安装倾斜和偏心。实际重建前需核对轴方向、镜像、中心与范围。本轮未在 VG 内加载。

TR 先就近对准起始角，再按配方方向跨圈运行。转台速度取配方、设备限值和 40 °/s 三者中的最小值。旧设备配置不会自动提速。在设备管理页调整转台限速。SZ/DZ 同步不自动改变 V 组开关或抱闸。CT 初始化不会接管外部同步。

## 本机验证记录

2026-12-17，Windows、MSVC 2022、Qt 6.11。使用 cmake --build --preset local-release、local-debug 构建，正式安装使用 cmake --install out/build/windows-msvc-release --config Release --prefix E:/CTStudio-Dev/apps/CTStudio-Capture。Release 采用本机 SDK 配置，Debug 用模拟设备。未向 PLC、探测器和射线源发送现场控制命令。

- CtAcquisitionTest 54 通过，2 项真实硬件测试跳过。最后补充元数据后，重跑 6 个存储、录制、预览和同步用例均通过，未重复计数。
- CtOpcMotionTest 38 通过。使用本地 OPC 服务验收软件角速度上限、手动同步、禁止 TX 独立运动，以及 CT 初始化时确认 GearStart 解除和四轴到位。
- CtMigrationTest 25 通过，RibbonMatrix 跳过。CtAutoExposureTest 25 通过。
- 证据保留在本机 out/local/vg-acq.log、vg-meta-test.log、vg-next-CtOpcMotionTest.log、vg-next-CtMigrationTest.log、vg-CtAutoExposureTest.log。前期调试日志保留，不代表最终结果。
- 标定换算、16 位投影、逐组平均、实测角度序列和 VG JSON 字段为本地数据测试。未使用 VG 软件完成导入验收，亦未验证现场的准直、倾斜、轴心及方向。
- CtVisualTest 21 通过。最终安装版 CTStudio.exe --ui-snapshot 使用独立模拟项目，20 项通过。报告见 out/local/vg-next-CtVisualTest.log 及 out/local/vg-snap-path.txt 指向的目录。

## 异步保存验收记录 · 2026-12-17

在本机 Windows、MSVC、Qt 6.11 环境使用 local-release 和 local-debug 预设构建 CTStudio、CtAcquisitionTest。Release 安装在 E:/CTStudio-Dev/apps/CTStudio-AsyncSave，程序 SHA-256 为 0B59988C38F4D13910F0FA38BEA0AAD3C6C292D3379FCBB1CA5EF15F14874F67。

- 最终 Release CtAcquisitionTest 通过 60 项，跳过 2 项实机测试。Debug 使用 SaveQueue*、CaptureFormats*、ExportGrouped* 筛选通过 8 项。日志见 out/local/async-final-release.log 及 async-final-debug.log。
- 通过阻塞两个写入线程验证两次独立 DR 采集可完成硬件收束，恢复后各输出三张图。模拟缓存按字节计费达到 96% 时步进 CT 暂停，低于恢复阈值后仍需手动操作，最终提交四个投影。首轮发现日志事件导致重复暂停，改为按边界重新计算后复验通过。另覆盖文件冲突后保留原文件并改目录重试、连续录制 32 帧后立即单帧保存、明确放弃队列和十万条列表定位。
- 本轮较早的 Release 回归通过 CtMigrationTest 25 项、CtVisualTest 21 项、CtAutoExposureTest 25 项、CtOpcMotionTest 38 项，跳过 RibbonMatrix。日志见 out/local/async-release-Ct*.log。
- 最终安装版 CTStudio.exe --ui-snapshot 在 E:/CTStudio-Dev/acceptance/async-save-1217/installed/report.txt 记录 21 项通过。保存列表截图位于 installed/save-queue.png 和上级目录 save-queue-100k.png。
- 本轮使用模拟设备及逻辑缓存压力。未实际填满硬盘、分配满 64 GiB 或进行实机运动、出束、VG 重建，未逐项人工点击退出弹窗。安装目录独立，旧版本保留。
