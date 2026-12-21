# OPC UA 运动接入验收（2026-12-16）

后续参数调整：用户要求直线速度上限 25 mm/s，并确认 TR 允许全圈旋转。当前配置及界面已按 [接入说明](OPCUA_MOTION.md) 更新；下列低速 TX 实测保持为原始独立记录，不代表 25 mm/s 或 TR 全圈已完成实机运动验收。

本轮在 Windows x64 调试电脑完成；源码基线 `fd33237de5eda146de5c4a647f690636b9dad103`，改动尚未提交。原有 DPI 测试修改保留。PLC 原工程未修改、未下载；真实出束及其他设备初始化不在本轮范围。

## 软件验证

| 配置／项目 | 实际结果 | 证据 |
| --- | --- | --- |
| Debug 全目标构建 | 成功 | `out/local/build-debug-opc-final.log` |
| Release 全目标构建 | 成功 | `out/local/build-release-opc-final.log` |
| Debug OPC 专项 | 22/22，无失败／跳过，32.653 秒 | `E:/CTStudio-Dev/acceptance/opc-debug.xml` |
| Release OPC 专项 | 22/22，无失败／跳过，23.824 秒 | `E:/CTStudio-Dev/acceptance/opc-release.xml` |
| Debug 采集回归 | 42/42 | `E:/CTStudio-Dev/acceptance/acquisition-opc-debug.xml` |
| Release 相关 CTest | CtAutoExposure、CtMigration、CtOpcMotion、CtAcquisition、CtVisual，5/5，210.87 秒 | `out/local/opc-release-ctest.log`、`E:/CTStudio-Dev/acceptance/opc-release-ctest.xml` |
| 翻译调整后的 Release 界面回归 | CtMigration、CtVisual，2/2，139.77 秒 | `out/local/opc-ui-release-ctest.log`、`E:/CTStudio-Dev/acceptance/opc-ui-release-ctest.xml` |
| 浅／深主题运动面板 | 已检查十轴、独立状态、故障和门异常颜色及文字 | `E:/CTStudio-Dev/acceptance/opc-ui/motion-1.png`、`motion-2.png` |
| 独立安装部署 | 成功；仅系统 PATH 下运行已安装只读工具 60 秒成功，Qt／OpenSSL／open62541 DLL 可加载 | `out/local/install-release-opc.log`、`opc-installed-readonly-final.log` |

OPC 专项由 20 项运动／界面测试和 2 项 TLS／身份测试组成，使用本地服务；覆盖范围见 [测试登记](contracts/test_registry.md)。最终停止锁定等待及界面翻译调整后，已重新执行两套配置的全部 22 项专项。新增界面文字已登记到中英文目录，仓库检查通过（626 文件、261 SVG）。Qt 界面测试串行运行。本轮未重跑所有无关测试组；早期开发环境完整测试记录不作为此次全部改动的完整回归结论。

本机构建入口：

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\out\local\build.ps1 -Configuration Debug
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\out\local\build.ps1 -Configuration Release
# 在本机开发终端中，分别执行，避免两套 UI 测试重叠：
.\out\build\windows-msvc-debug\CtOpcMotionTest.exe --gtest_output=xml:E:/CTStudio-Dev/acceptance/opc-debug.xml
.\out\build\windows-msvc-release\CtOpcMotionTest.exe --gtest_output=xml:E:/CTStudio-Dev/acceptance/opc-release.xml
ctest --preset local-release -R "^(CtAutoExposure|CtMigration|CtOpcMotion|CtAcquisition|CtVisual)$" --output-on-failure -j 1
```

## 在线读取与实际运动

服务器通过固定证书验证，使用 Basic256Sha256 / SignAndEncrypt。提供的用户名身份返回 BadUserAccessDenied；经用户明确授权尝试匿名后，匿名加密连接成功。连接配置显式选择身份，没有自动降级或跳过证书校验。

另以 Debug 后端进行 180 秒连续只读观察，25 ms 采样，共 6944 次检查；十轴和五项关键 PLC 信号始终有效，最大反馈更新年龄 127 ms，无过期或断线。证据：`out/local/opc-observe-debug.log`。此观察与构建、离线测试同时进行，不写 PLC；不替代长期通信稳定性或在途断网验收。

最终已安装 Release 在仅保留 Windows 系统目录的 PATH 下再观察 60 秒，2326 次采样全部通过，最大反馈更新年龄 118 ms，证明该部署不依赖开发终端的 Qt／vcpkg PATH。

在线十轴映射与 NC ID 匹配，十轴反馈有效；TR 尚未回零但就绪，未被错误标为故障。门关闭、急停释放、钥匙许可、紧急限位正常、联锁满足。主程序运动面板与顶部状态区已通过真实画面核查，模拟射线设备不被表述为整机硬件联锁验收通过。检查中一次读取失败时界面显示未知并断开；显式重新连接后恢复正常，没有自动重连或恢复运动。未以短时观察替代长期通信稳定性验收。

用户确认旧运动软件已退出，并在设备旁观察。工具经 DeviceManager 的权限和联锁入口执行 TX 停止核查及往返测试：

| 项目 | 结果 |
| --- | --- |
| 速度 | 0.5 mm/s |
| 指令 | 相对 +1 mm，然后绝对返回初始位置 |
| 初始坐标 | -201.53000373481063 mm |
| 返回坐标 | -201.53111045557048 mm |
| 返回误差 | -0.00110672075985 mm |
| 总指令行程 | 2 mm |
| 完成确认 | 两次运动均成功，停止反馈确认 |
| 其他轴 | 监测未发现其他手动轴超过 0.05 单位阈值的位移 |

首次尝试在停止锁定尚未解除时拒绝新位移命令，没有发出运动；修正为等待 PLC 停止锁定解除后，重新进行上述成功测试。完整结果：`E:/CTStudio-Dev/acceptance/motion-commissioning/tx-roundtrip.json`；原始日志：`out/local/opc-tx-roundtrip-final.log`。不得将此结果表述为十轴全部实际运动验收。

PLC 文件 SHA256 在现场检查结束时与原记录一致：

- `PLC.pro`：`675c3868cc6be403d17de978219b507522a1ebd8102b5cc24388977c3fd28479`。
- `PLC1204(屏蔽光幕信号).pro`：`6d87c354f5b9b686a63033101afc39b946beb591f933bd7243ae10458723ea20`。

## 交付入口和保留边界

- 桌面“CTStudio 运动调试”使用 `E:/CTStudio-Dev/apps/CTStudio-OPC/bin/CTStudio.exe` 和 `E:/CTStudio-Dev/config/hardware.json`；原 Debug／Release 模拟启动入口保留。
- 已安装 Release 与构建目录主程序 SHA256 一致。开发工程、Qt Natvis、MSVC 环境、本机编译入口继续可用；OPC 依赖为 open62541 1.5.10、OpenSSL 3.5.10。
- [运动接入说明](OPCUA_MOTION.md) 记录十轴节点、NC 范围、身份、证书、命令握手及运行边界；私钥和凭据不随源码交付。
- SZ/DZ 专用控制已实现并经本地服务验证；现场 V1/V2 未确认隔离且反馈无效，所以按钮受限。软件不修改 V 组开关或抱闸，尚未做真实同步运动。
- 防护门、急停、联锁仅在线读取正常电平；异常组合经本地服务验证，未实际切换现场回路。其他九轴、真实公共故障复位、限位切换、断网在途停止尚未做现场验收。
- PLC 无已确认的 OPC 断线看门狗；有限段点动限制在途行程，但断线后的停止结果仍可能未知。自动回零、未确认的 TG NC 复位和扫描硬件触发保持不可用。

安装输出包含第三方许可。安装阶段的 DXCompiler／DXIL 查找提示未阻止部署；当前默认 OpenGL 启动路径已运行检查。

## 后续：25 mm/s 与 TR 单圈角度

用户要求将线速度上限调整到 25 mm/s，并明确确认 TR 允许全圈旋转。已更新源码、本机 `hardware.json` 和独立部署版本；保留调整前配置 `E:/CTStudio-Dev/config/hardware-before-speed25-tr360.json`。本机启用 `trFullRotationEnabled: true`，TG 的调试范围与角速度不随之改变。

TR 主显示与手动目标使用 0…360°，360° 等同于 0°；原始累计坐标保留。单圈定位使用最短角差并走 PLC 相对命令通道，避免原绝对命令的圈数换算导致反向整圈。新增专用服务入口保留工程师权限、逐轴就绪、联锁及停止处理。低速大角度运动的等待时间覆盖所需转动时间，不再受通用 10 秒默认值截断。没有进行 25 mm/s、TR 全圈或其他新增实机运动测试。

| 验证 | 结果 | 证据 |
| --- | --- | --- |
| Debug／Release 全目标构建 | 均成功 | `out/local/build-debug-speed25-tr360-final.log`、`build-release-speed25-tr360-final.log` |
| Debug 运动专项 | 26/26，55.920 秒，无失败／跳过 | `E:/CTStudio-Dev/acceptance/opc-speed25-tr360-debug.xml` |
| Release 运动专项 | 26/26，41.570 秒，无失败／跳过 | `E:/CTStudio-Dev/acceptance/opc-speed25-tr360-release.xml` |
| Release 采集回归 | 42/42，18.315 秒 | `E:/CTStudio-Dev/acceptance/acquisition-speed25-tr360-release.xml` |
| 新配置真实 PLC 只读观察 | 15 秒、583 次采样均通过，最大反馈年龄 119 ms | `out/local/opc-speed25-tr360-readonly.log` |
| 独立部署 | 安装成功，主程序与构建目录 SHA256 相同 | `out/local/install-speed25-tr360.log` |

运动专项现在由 24 项运动／界面测试与 2 项 TLS 测试构成。新增覆盖 25 mm/s、速度超限零写入、TR 正／负累计多圈坐标、0° 跨越、360° 等价输入、全圈权限开关和超过 10 秒的定位；界面用例验证模角显示、输入范围、速度上限切换及工程师权限。浅／深主题运行截图均已检查。实际 PLC 在线读取同时报告 `position` 累计坐标和 `displayAngleDeg`，仅显示转换，不写编码器位置。此前低速 TX 2 mm 往返结果仍单独保留。

2026-12-17 交付复核：确认本机配置仍为线速度上限 25、TR 全圈开启，安装主程序与构建输出 SHA256 一致；启动已安装版本并只读连接真实 PLC。界面显示 TR 单圈角度 301.84°，TX 速度输入框实际接受 25 mm/s，门／急停／联锁显示正常。仅切换轴和编辑速度输入，没有发出运动命令；程序保持操作员身份打开。仓库检查及 `git diff --check` 通过。
