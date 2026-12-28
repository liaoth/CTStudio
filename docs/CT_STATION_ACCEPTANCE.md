# CT 工作站分阶段验收记录

## 2026-12-27 代码巡检与回归

Windows x64、MSVC 19.43、Qt 6.10.2、Ninja Release。检查全仓工程规则，人工重点检查运动、采集、射线源状态、部署配置和导出。未连接真实设备、未操作现场联锁、未出束。

- 分批执行 `cmake --build out/ct-release --target all` 和 `ctest --test-dir out/ct-release -j1 -V` 的分组筛选。9 组初测 256 项通过，日志 `out/audit-other.log`。运动、采集、工作站分别通过 52、140、9 项，日志 `out/audit-plc.log`、`out/audit-acq2.log`、`out/audit-station2.log`。最后再次单跑 `OpcMotion.Flight*` 6 项通过，见 `out/audit-final-flight.log`。
- 设置 `CTSTUDIO_RIBBON_OUT` 额外执行 `CtMigrationTest.exe --gtest_filter=CtMigration.RibbonMatrix`。150% 桌面可用 1707×1019，初测 64 条窗口尺寸断言失败，见 `out/audit-matrix.log`。宽窗口按桌面上限精确断言，复测通过。100% 完整测试 1920×1080。两档各 256 行、错误列之和各为 0，见 `out/audit-ribbon100/matrix.csv` 和 `out/audit-ribbon150/matrix.csv`。未验证跨物理屏幕拖动。
- 主工程 12 组及单独启用的矩阵合并去重后，458 项通过，7 项未执行。包括 4343HE 和 S300 真实设备调试、两项 CUDA、ITK 以及真实锥束和螺旋数据集。未配置 VAREX_SDK_ROOT、XRAYWORX_SDK_ROOT，不含厂商 SDK 契约或实机时序验证。
- 修复起点变化、DZ 停偏及步进非运动轴漂移。回归中修正了收尾期间任务仍活动引发的误判，以及模拟器内部状态缺少采样质量的问题。部署文件损坏或新版本禁止覆盖，三设备并发写入用完整配置重新加载验证。恢复导出同时校验数据与索引，不能确认旧索引时保留原始数据。
- 独立构建 `devices/varex4343he` 和 `devices/xrayworx`。Varex 离线 Core 32、Qt 7 项通过，见 `out/audit-varex-tests.log`。射线源初测复现维护故障结果早于快照发布，见 `out/audit-xray-tests.log`。修复后 `ctest --test-dir out/audit-xray --repeat until-fail:10` 两组均连续通过十次，见 `out/audit-xray-redo.log`。独立安装后通过 `find_package` 编译 CLI 及 Qt 示例，见 `out/audit-xray-client.log`。
- `cmake --install out/ct-release --prefix D:/Agent/CTStudio/out/CTStudio-UI` 后校验安装版与解压版可执行文件，设置 `CT_BRIDGE_PROCESS` 指向解压目录的 CTStudio.exe 复测 `CtStation.RecoverSplitProjectionAndCheckStreamAgainstOffline` 通过，见 `out/audit-package-receive.log`。使用本地临时目录，未验证双机千兆网络性能。连续自由运行的估算位姿仍只可用于诊断。

2026-12-26 开发分支 `codex/ct-scan-workstations`，基线 `2fa34c80`。仅记录可复核证据，未通过的现场项目保持开放。

| 阶段 | 当前证据 | 尚待验收 |
| --- | --- | --- |
| P0 基线 | 两种构建、运动回环、帧时序回放和逐帧校验 | 各模式曝光时延、角度与图像质量基准 |
| P1 工作站 | 同一程序按模式注册模块，角色限制、独立布局、重建端无设备启动分支 | 现场账号迁移、安装包、不同账号的配置与多屏恢复 |
| P2 步进 | 三条轨迹、ROI、真实位置字段、原帧索引的模拟回归 | 现场正负 TX、螺距、升降跟随及故障联锁 |
| P3 连续 | 三轨迹回放、全模拟采集、OPC UA 有界相对联动回环、10° 预转和稳速检查。估算位姿仅写项目 | SDK 实机构建、实机联动与制动、按模式标定曝光时刻、正式发布及六种组合试扫 |
| P4 接收 | 临时目录模拟共享中断、重启补收、冲突拒绝、独立 TIFF、桌面健康检查 | 实体千兆链路、长时间断网积压、现场托盘交互和磁盘极限 |
| P5 重建 | 圆周、TX 和螺旋 CPU 模体计算、试算及 UInt16 导出，截断切片重启恢复 | 真实数据几何、在线离线结果误差、GPU 精度与显存压力 |
| P6 调度与配方 | 接收器协作暂停，跨进程在线优先测试，滤波与两类校正参数回写、去重、冲突检查 | 多 GPU 让出延迟、重算精度、更多校正参数及跨扫描配方版本回退 |
| P7 交付 | 离屏截图、模拟故障回归、部署与操作说明 | 双机 24 小时、六种组合每种 10 次、至少 20 次不同阶段网络中断，以及统一安装包和正式验收报告 |

## 2026-12-27 调度、历史参数与独立重算

Windows x64，Ninja、MSVC 19.43、Qt 6.10.2，使用模拟设备与 CPU 模体。对照 GitHub，PR #21 仍为 21c3e192，未在本轮合并 PR。

- 调度版本 Release：`ctest --test-dir out/ct-release -j1 --output-on-failure -R "^(Ct.*|WorkbenchKit)$"` 通过 12 组、435 项，8 项跳过（工具栏矩阵、两项现场设备、两套真实数据、两项 CUDA、ITK）。见 out/p6-final-reg.log 与 out/p6-final-reg-detail.log。偏置数据不足 360° 的报错源自拒绝角度不足输入的测试，该项通过。
- `CtReconTest.exe` 与 `CtHelicalReconTest.exe` 运行 `--gtest_filter="*SafetyRegressionsResume*:*.BatchResumeRejects*:CtComputeLease.*" --gtest_repeat=3`，三轮通过。逐字节比较 CPU 四层 TIFF，覆盖正常让出、停止后复用已有两层与继续输出另两层。跨进程等待与恢复回调各发生一次。证据见 out/p6-Ct*ReconTest.log。
- 独立临时目录运行 `CtVisualTest.exe --gtest_filter=CtVisual.HelicalReconStudioRendersCleanlyInDarkAndLight`，回放 96 张 TIFF，注入等待标记后点击预览和停止，确认等待、恢复按钮及保留投影视图。见 out/p6-wait.log 与 out/acceptance/p6-wait。
- 加入重算和参数历史后，Debug 运行 `CtAcquisitionTest.exe --gtest_filter="CtStation.*Phantom*"`，圆周、TX 和螺旋三项均通过。检查独立目录、保留原结果、未提交同步、错误范围拒绝、已取消任务、异任务和失败历史排除。见 out/p6-debug-r2-test.log。工作站截图中切换历史参数并检查重算按钮返回选中值，未通过 UI 向现场采集端发送配方。

- 另存重算、历史参数和进度显示接入后，Release 用 `ctest --test-dir out/ct-release -j1 --output-on-failure -R "^(CtStation|CtRecon|CtHelicalRecon)$"` 复测，55 项通过，两个真实数据集和 CUDA 对照跳过。见 out/p6-recheck.log 与 out/p6-recheck-detail.log。本次未对最终改动重复执行全部 12 组。
- 最终 out/CTStudio-UI-x64.zip 的 SHA256 为 `ae8032e18f27a177fe443044bfe1619b4423d3dc338ada69e0073d33ba18091d`。188 项解压完整性检查通过，含 96 张合成 TIFF。清空 Qt 插件环境变量并仅保留 Windows 系统路径，从 out/acceptance/p6-package 执行下节截图命令，中文四种入口和英文采集、重建、模拟接收均返回 0，共 83 张截图。保存在 out/acceptance/p6-package-check-*。用解压投影重复加载、排队和取消测试，见 out/p6-final-wait.log。部署工具依旧提示缺 dxcompiler.dll 和 dxil.dll，使用软件渲染进行检查。真实多 GPU 调度、正式双机及曝光未验收。

## 2026-12-27 采集配方与重建工作台改版

Windows x64，MSVC 19.43，Qt 6.10.2，Ninja Release，软件渲染。未操作现场硬件或读取真实工件。下列证据在本机 out 目录，不随源码提交。

- 用 `cmake --install out/ct-release --prefix D:/Agent/CTStudio/out/CTStudio-UI` 部署，压缩包 `CTStudio-UI-x64.zip` 经解压校验。构建、安装和解压的主程序 SHA256 一致。仅保留 Windows 系统路径并清空 QT_PLUGIN_PATH，解压版通过 `--station-view acquisition|reconstruction|single --ui-snapshot <目录> --no-restore --software-render` 分别启动，在线视图用 `--station-preview` 和临时配置。
- `out/acceptance/ux-final-*` 保存 68 张运行截图。四种外观，中文 150% 与英文 125% 覆盖采集和离线重建，另含中文单机与模拟接收。复看 960×640 和 1400×860 重建窗口。注意窄屏英文停靠面板标题使用省略显示，完整名称可通过对应面板确认。
- `CtStation.CircularPhantomAutomaticallyExportsOnCompletion` 保存 96 张 96×64 的模拟 UInt16 TIFF。设置 `CT_HELICAL_REAL_VISUAL_DIR` 指向模拟 Projections 路径，执行 `CtVisualTest.exe --gtest_filter=CtVisual.HelicalReconStudioRendersCleanlyInDarkAndLight`。检查导入前后的视图切换、ROI 坐标和标题不重叠、有效范围标记与刻度分离。此数据不提供现场几何标定。
- `ctest --test-dir out/ct-release -j1 --output-on-failure -R "^(CtMigration|CtVisual|CtStation|CtAcquisition)$"` 首轮发现英文 150% 字体且双侧停靠面板打开时的按钮遮挡。修复后针对性回归见 `out/ux-narrow.log`。采集 125 项、工作站 9 项通过，跳过 Varex 与 S300 两项实机测试。迁移回归 32 项通过。启动其他窗口期间键盘焦点断言曾返回空值，复测应避免同时运行桌面截图命令。

- 单独运行 `ctest --test-dir out/ct-release -j1 -R "^CtVisual$"`，22 项通过。复测解压版模拟投影通过。工具栏矩阵在 150% 下仅 1920×1080 超过桌面可用尺寸，64 次尺寸断言失败。以 QT_SCALE_FACTOR=0.8333333333 重测 `CtMigrationTest.exe --gtest_filter=CtMigration.RibbonMatrix`，125% 下 256 行记录的 errors 合计为 0，尺寸断言通过。见 out/ux-serial.log、out/ux-review.log、out/ux-ribbon125.log 和 out/acceptance/ux-ribbon125/matrix.csv。

## 2026-12-27 工作站首页、连续配方与 PR #21

- Windows x64，MSVC 19.43，Qt 6.10.2，Ninja。Release 运行 `CTStudio.exe --station-view reconstruction --ui-snapshot <新目录> --no-restore --software-render --lang zh_CN`，替换为 acquisition、single 和 en_US，并用 `--station-preview` 核对带接收配置的临时重建工作站。Windows 原生平台下四种主题、两种窗口大小、中文 150% 和英文约 125% 缩放运行成功。首轮小窗主按钮被遮挡，修复标题高度后重测，通过按钮实际打开重建工作台。证据在 out/acceptance/home-final-*，未测试多屏切换。
- `ctest --test-dir out/r21-rel -R "^(CtRecon|CtHelicalRecon)$" -j1 --output-on-failure` 独立复核 21c3e192，CPU 43 项通过，2 个真实数据集及 CUDA 对照跳过。重新应用 out/r21-a917-reproductions.patch 后执行 `CtReconTest.exe --gtest_filter=CtReconStreaming.Review*`，7 项通过。已消费数据替换后进度为 0，前缀相同时为 40。日志为 out/r21-21c-clean-ctest.log 和 out/r21-21c-probes.log。[复验反馈](https://github.com/liaoth/CTStudio/pull/21#issuecomment-8114866148)。当前工作区已集成这版变更，保留本地计算调度，未执行远程合并。
- `CT_STEP_SNAPSHOTS` 指向 out/acceptance/ct21-combined2-probe，执行 Release `CtAcquisitionTest.exe --gtest_filter=CtTrajectory.PreviewCropAndModeChange`。第一次测试在切回步进时误将已选择的圆周期望为螺旋，补上明确的螺旋选择后通过。三种轨迹核对配方、控件、速度及 ROI，圆周从按钮取消再确认，40 张 16×12 ROI，验证分块长度、无触发计数和三设备收尾。TX 未到起点、螺旋未同步时页面显示实际阻断。日志在 out/ct21-combined2-probe.log。模拟服务三条轨迹另由 FreeRunningExecutorThreeTrajectoriesNoEncoderTriggers 覆盖。

### 联调回归与部署包

- 合入工作区后用默认 Windows 桌面运行 `ctest --test-dir out/ct-release -j1 --output-on-failure -R "^(Ct.*|WorkbenchKit)$"`。12/12 组通过，435 项通过，8 项跳过，含额外功能区矩阵、2 项真机、2 个现场数据集、2 项 CUDA 和 1 项 ITK。详见 out/ct21-integrated-release.log 和 out/ct21-integrated-release-details.log。Debug 运行 CtStation、CtRecon、CtHelicalRecon，3/3 组通过，55 项通过、3 项跳过，见 out/ct21-integrated-debug.log。
- 额外设置 CTSTUDIO_RIBBON_OUT 运行 `CtMigrationTest.exe --gtest_filter=CtMigration.RibbonMatrix`。150% 缩放时 1920×1080 逻辑尺寸被系统限制为 1709×1077，64 项尺寸断言失败，256 个页面的控件错误计数均为零。在同一桌面通过 QT_SCALE_FACTOR=0.8333333333 得到 125% 缩放，256 个页面及尺寸断言全部通过。证据为 out/ct21-matrix.log、out/ct21-matrix125.log 和 out/acceptance/ct21-ribbon*。150% 下的完整 1920×1080 仍待更大屏幕复测。
- 首次并发打包因桌面测试锁定 WorkbenchWidgets.dll 而失败。测试结束后单独配置供应包许可和运行库路径，重新构建 CTStudio、AeosProfileTool、MotionCommissioningTool 并执行 `cmake --install out/ct-release --prefix D:/Agent/CTStudio/out/CTStudio-Workstations`。Qt 部署工具提示未发现 dxcompiler.dll、dxil.dll。未验证 DirectX 着色器编译路径。安装后使用仅系统路径运行三个 FreeRunning*、PreviewCropAndModeChange、空配置重读、桌面接收启停测试，6/6 通过，见 out/ct21-release-postdeploy.log。
- 将 PATH 限为 Windows 系统目录并清除 Qt 插件环境变量，部署包下运行前述四种截图命令，均返回 0，见 out/acceptance/portable1-*。运行包 out/CTStudio-Workstations-x64.zip 只包含应用运行文件、运行库、插件、许可和使用说明，排除设备调试工具、开发头文件与测试程序。92 个条目经解压完整性检查，解压到 out/acceptance/portable-relocated 后两个相对路径启动脚本均出现响应窗口，关闭后进程均退出。此为同机换目录联调，未在第二台机器或全新 Windows 环境验证。安装包签名、实机与长时间双机验收未完成。

## 2026-12-27 增量联调

- 运行 `python tools/verify-ct-station.py out/ct-release --rounds 10`，逐份核对 out/station-simulation-gw4mihqa 中 30 份 XML，90 个测试实例通过，无漏项、失败或跳过。其中三条步进轨迹和三条模拟自由运行轨迹各完成 10 次，共 60 次模拟扫描。另外完成 20 轮本地日志不完整恢复与异常归档拒绝，取消和丢帧测试各 10 次。汇总见 out/p7-simulation.log。独立注入空报告、跳过、失败和重复记录均被脚本拒绝。以上不计入双机断网、24 小时稳定性或现场试扫指标。
- 调度接入后在默认桌面运行 `ctest --test-dir out/ct-release -j1 --output-on-failure -R "^(CtAcquisition|CtRecon|CtStation|CtHelicalRecon)$"`，4/4 组通过，173 项通过。Debug 同命令将构建目录切换到 out/ct-debug，筛选 CtRecon、CtStation 和 CtHelicalRecon，3/3 组通过，48 项通过。Release 跳过两项真机调试，两种配置都跳过两项真实数据集和一项 CUDA 对照。证据在 out/p6-full-ctest-release.log 和 out/p6-full-ctest-debug.log。
- Windows x64、MSVC 19.43、Qt 6.10.2、Ninja，CPU 与模拟设备。首轮模拟 TX 和圆周偶发 AngleDeviation。修正模拟面板按轮询时刻累积周期误差后，Release 的 CtTrajectory 15 项通过。初次组合构建继承了离屏设置，CtMigration 缓存测试失败，该次中断。在独立默认桌面环境执行 `ctest --test-dir out/ct-release -j1 --output-on-failure`，12/12 组通过。证据在 out/p3run-run.log、out/p3run2-run.log、out/p3run3-run.log、out/p3flightall-ctest-release.log、out/p3common-ctest-release.log。此全组结果早于下列扩展。
- `devices/varex4343he` 独立 Release 模拟包使用 CMake Ninja 构建并安装。运行 `ctest --test-dir out/p3-varex --output-on-failure`，Core 和 Qt 两组通过。使用 `devices/varex4343he/examples` 和安装目录重新配置，两个 find_package 示例均编译通过。证据在 out/p3-varex.log。
- TX 测试增加模式 1、2×2 合并和 30 ms 模拟延迟。只切换探测器时被原模式标定阻断。补充匹配的模拟记录，保留错配拒绝断言。Release 的 CtTrajectory.FreeRunning* 三项通过。增加接收端发布校验后，Debug 的 CtAcquisition 125 项通过、2 项真机调试跳过，CtStation 8 项通过。证据在 out/p3-mode-ctest-debug.log、out/p5-regression-run.log 和 out/p5-regression-ctest-debug.log。
- `CtReconTest.exe --gtest_filter=CtComputeLease.* --gtest_repeat=3` 在 Release 使用子进程和独立临时目录，三轮均通过。验证在线优先、离线恢复、取消撤回和不可用目录。证据在 out/p6-lock.log。未覆盖不同 Windows 账号、实机显存释放与多 GPU。
- 对 PR #21 的 649acd33 独立工作区应用 GitHub 2d329632 的六个文件差异。Release 的 Checkpoint* 两项及上轮独立回归通过。60 张投影先提交 41 张，检查点水位为 40。将两项进度改为 20，保留原累计体，补齐后重启，切片相对于基准的投影系数为 1.331481，仍标为可发布。未改动进度的对照通过。已在[审阅中要求修改](https://github.com/liaoth/CTStudio/pull/21#pullrequestreview-6518838171)。证据在 out/r21-current-check.log 和 out/r21-latest-probe3.log。开发分支未合入该版本。TIFF 结构检查无法检出这类数值错误。

## 2026-12-27 OPC UA 面阵连续诊断

Windows x64、MSVC、Qt 6.10.2、Ninja Release，open62541 本地回环 PLC。命令与时序配置见 [OPC UA 接入](OPCUA_MOTION.md)。本节更新下文的模拟交付边界。无现场运动、出束或真实图像。

- `cmake --build out/ct-release --parallel 7 --target CTStudio CtAcquisitionTest CtOpcMotionTest` 成功，见 out/opc-flight5.log。`OpcMotion.Flight*` 四项回环专项通过，见 out/opc-flight5-loop.log。三轨迹运行预定位，检查累计转角、TX 和螺旋回退。另测 7、10 号通道独立速度，370° 有界指令中途取消、丢失跟随、控制权限和停机。首次测试中从轴比主轴晚一周期静止，改为等待 DZ 确认。没有以回环完成实机全圈曝光。
- `CtTrajectory.Plc*` 三项使用合成轴反馈和帧，覆盖正反转首帧相位、预转排除、断帧、过晚入场、稳速检测和部署标定拒绝，见 out/opc-flight4-physical.log。模拟配方面板用 `CT_STEP_SNAPSHOTS` 及 `CtTrajectory.PreviewCropAndModeChange` 两次运行，见 out/acceptance/opc-flight-ui1 与 opc-flight-ui2。核对中文深色的同步方式、模式及阻断提示。未做现场设备界面或全主题全 DPI 验收。
- `ctest --test-dir out/ct-release -j1 -V -R "^(CtOpcMotion|CtAcquisition)$"` 两组均通过。运动 50 项、采集 138 项通过，跳过 4343HE 与 S300 实机用例各一项。见 out/opc-flight5-suite.log。解压程序以隔离 PATH 执行 `--ct-replay`，示例 4 帧校验通过，publishable=false，见 out/acceptance/opc-flight-package/smoke.json.replay.json。
- `cmake --install out/ct-release --prefix D:/Agent/CTStudio/out/CTStudio-UI` 后打包 out/CTStudio-OPCUA-Diagnostic-x64.zip。190 项解压完整性校验通过，构建、安装和解压程序 SHA256 均为 `b929383183b0e46f265a9a532f2745df6962d0dd2384529d19837431848e04a5`。VAREX_SDK_ROOT 和 XRAYWORX_SDK_ROOT 均为空，此包只供模拟及软件联调。没有修改现场配置或替换现场程序。

## 2026-12-27 面阵连续预转 10°

Windows x64、MSVC、Qt 6.10.2、Ninja Release。仅全模拟。预定位、加速与起点判据见[连续采集服务模拟验收](CT_STATION_RECEIVER.md#连续采集服务模拟验收)。

- `cmake --build out/ct-release --parallel 7 --target CTStudio CtAcquisitionTest CtOpcMotionTest` 成功。首次界面配方测试出现 AngleDeviation。保留角度容差，缩短起扫附近反馈轮询间隔。两项预转判据及界面启动测试连续四轮通过，见 out/lead-first.log、out/lead-repeat.log。
- 最终 `CtAcquisitionTest.exe --gtest_filter=-CtStation.*` 通过 135 项，跳过 4343HE、S300 两项真机调试。见 out/lead-acq.log。模拟覆盖预定位关束、启动侧软限位、反转、螺距正负、失速、速度与位置变化率不符、过零前探测器未启动、取消及丢帧收束。90°/s 在模拟轴 360°/s² 下加速需 11.25°，验证为拒绝启动。三种轨迹均以 60°/s 检查完成帧数及终点。
- out/CTStudio-Lead10-x64.zip 解压检查 188 项，主程序与安装目录及构建目录 SHA256 均为 `90aed0639686322c35edf01fe5c2c9ef93d91912607da8ca1d2687e76874ce58`。解压程序使用 `--ct-replay` 检查三轨迹双向合成数据 5760 帧和 4 项异常拒绝，见 out/acceptance/lead10-replay。回放只检查位姿关联，不证明机械预转或曝光时序。未连接真实设备。

## 2026-12-27 面阵共用图像流

Windows x64、MSVC、Qt 6.10.2、Ninja Release。仅使用模拟设备、回环 PLC、合成时间序列和临时目录，未连接现场硬件。操作与缓存字段见[选帧规则](CT_STATION_RECEIVER.md#步进和连续的选帧规则)。

- `CtAcquisitionTest.exe --gtest_filter=CtTrajectory.Step*:CtTrajectory.TxOffset*:CtTrajectory.Linked*:CtTrajectory.Circular*` 9 项通过，见 out/area6scan.log。覆盖 359° 跨零、每角度两张有效图、原帧号与逻辑序号、单段一次出束、暂停后新的探测器代次、丢弃阶段中止或断帧、TX 和螺旋的混合设备拒绝。
- `CtOpcMotionTest.exe --gtest_filter=OpcMotion.StepCancel*:OpcMotion.AuditRegressionJog*:OpcMotion.StopPreempts*` 3 项通过，见 out/area5opc.log。覆盖写参数前取消时零写入、写入后取消时启动位未置高、运动期间取消及停止反馈。
- 使用解压版 `CTStudio.exe --ct-replay` 分别回放圆周、TX 偏置和双圈螺旋的正反向合成数据。前两类每方向各 720 帧，螺旋每方向 1440 帧。5760 帧均标记为估算且不允许发布。再分别注入断号、代次变化、模式变化、反馈间隔超限，四次均返回 4，见 out/acceptance/area8-replay。该数据与现场帧率、角度误差和真实曝光时延无关。

- `ctest --test-dir out/ct-release -j1 -V -R "^(CtAcquisition|CtOpcMotion|CtStation)$"` 三组通过，分别为 131、46、9 项。跳过 4343HE、S300 两项真机调试。见 out/area7test.log。之后补充恢复前位置、模式与校正复核，最终 Release 复跑 `CtTrajectory.*:CtAcquisition.T14*:CtAcquisition.T15*:CtAcquisition.Pr10ReviewR9*:CtAcquisition.Pr10ReviewR10*:CtAcquisition.SaveQueuePressure*:CtAcquisition.T27*`，30 项通过。暂停期间模拟转台偏移 2°，再次开始前拒绝移动和出束。见 out/area8scan.log。
- 最终版运行 `python tools/verify-ct-station.py out/ct-release --rounds 1`，12 项扫描测试与 4 项归档恢复测试通过。日志及 XML 见 out/station-simulation-kmqkfx70。
- 安装到 out/CTStudio-UI，打包 out/CTStudio-Stream-x64.zip。188 个文件解压校验通过；构建、部署、解压主程序 SHA256 均为 `8fd1d1eb54281a6fe0510b6560322ddedfd684bbbb27906c885d89f8682981b7`。隔离 PATH 后运行 `--station-view acquisition --ui-snapshot <目录> --lang zh_CN|en_US --no-restore --software-render`，截图位于 out/acceptance/stream-installed-zh_CN 和 stream-installed-en_US。步进与连续配方另见 out/acceptance/step-stream-final。新增步进提示在中英文界面均可见。Qt 在此桌面报告窗口尺寸调整警告，英文窄停靠页签沿用省略号。未验收所有显示器或缩放组合。

## 可复核的开发检查

2026-12-27，Windows x64、MSVC 19.43、Ninja、Qt 6.10.2，开发分支工作区。Release 全组串行离屏跑过 10/12，强制软件渲染时 CtMigration 的显示缓存复用、CtVisual 的键盘和 OpenGL 预热检查失败。独立的 PR #21 版本 649acd33 在相同设置下也复现了缓存复用失败。恢复默认桌面环境后执行 `ctest --test-dir out/ct-release -j1 --output-on-failure -R "^(CtMigration|CtVisual|CtAcquisition|CtStation)$"`，4/4 通过。采集 122 项通过、两项真机调试跳过，含 12 项 CtTrajectory 通过。日志位于 out/p3-ctest-release.log、out/p3native-ctest-release.log、out/p3baseline-check.log。

其中 `ContinuousStreamAcceptsSimulated4343FreeRunningFrames` 通过设备管理器租约读取 4343HE 模拟后端的连续帧，使用其原始主机收帧时刻，运动轴时间与位置为合成输入。三轨迹双向缓存测试以临时 RunStore 检查原始分块长度、ROI 像素、时刻和非可信索引。Debug、Release 各用 `--ct-replay` 检查正常跨圈、序号重复、反馈过期、TX 漂移、尾端缺反馈、模式切换及错误升程共七种输入，报告在 out/p3-checks。上述结果不作为连续出束、曝光时刻或双机验收证据。

同日 Debug 默认桌面首轮 CtStation 8 项通过，CtAcquisition 关机保护用例出现访问异常，组超时。离屏环境下该组通过，首次单独运行默认桌面仍复现未保存文档用例异常。将测试程序启动时的视口初始化与主程序对齐后，默认桌面执行 `ctest --test-dir out/ct-debug -j1 --output-on-failure -R "^CtAcquisition$"`，142.67 秒通过，122 项通过，跳过 2 项真机调试。Release 再跑 `CtAcquisitionTest.exe --gtest_filter=CtAcquisition.Pr10ReviewR2_P0_*:CtTrajectory.*`，14 项通过。日志位于 out/p3native-ctest-debug.log、out/p3soft-ctest-debug.log、out/p3aligned-ctest-debug.log、out/p3-aligned-release.log。

- 在对应构建目录运行 `ctest --test-dir out/ct-release -R "^(CtOpcMotion|CtAcquisition|CtStation|CtHelicalRecon|CtRecon)$" --output-on-failure`。Debug 使用 out/ct-debug。完整组应分批串行，避免共享桌面和 PLC 回环端口争用。按 Google Test 内部用例统计，跳过项另列。
- `CtAcquisitionTest.exe --gtest_filter=CtStation.TxPhantom* --gtest_repeat=4` 在 Windows 模拟已有读取器临时占用清单。即使重试，检查点、源帧数量及最终切片检查也须全部通过。
- `CTStudio.exe --station-preview --ui-snapshot <临时目录> --software-render --lang zh_CN` 运行临时重建工作站。检查重建和工作站命令存在、急停设备命令不存在，打开四种主题的面板和设置页。自动接收临时空目录、显式退出并检查离线状态。en_US 配合 QT_SCALE_FACTOR=1.25 复测。界面示范行使用合成数据。需要试算图片时先将 CT_STATION_SNAPSHOT_DIR 设为该目录并运行圆周模体测试。
- 将[时序样例](examples/ct-replay.json)复制到临时目录进行 [回放](CT_STATION_RECEIVER.md)。检查跨零角度及不可发布标志。篡改一帧序号，应拒绝回放并指明首个异常行。
- 运行 `python tools/check-repository.py` 与 `git diff --check`。测试日志、截图和模体文件只放在 out 或专用临时目录。

## 现场记录字段

对每个设备组合、模式、方向和轨迹分别记录版本、日期、任务编号、ROI、像素尺寸、放大比、TR 方向、TX 偏移、升程、标定版本、帧数、位姿来源、丢帧和重传、归档散列、网络峰值与持续吞吐、缓存峰值、重建结果和故障恢复结论。仅有收帧时间无法证明曝光位姿。现场未验证前，连续回放不得替代正式采集。
