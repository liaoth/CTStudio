# 构建、测试、安装与发布

## Windows 工作站部署

用同一个 Release 构建目录生成 CTStudio、AeosProfileTool、MotionCommissioningTool，然后运行 `cmake --install <构建目录> --prefix <新的部署目录>`。使用默认 vcpkg 依赖时，许可取自该 triplet 的 share。单独安装依赖时，配置阶段通过 OPENSSL_ROOT_DIR 指定含 bin 的实际安装前缀，通过 CT_OPENSSL_LICENSE_FILE 和 CT_OPEN62541_LICENSE_FILE 指定各自版本随附的许可文件。许可缺失会阻止安装。将整个部署目录一并移动，两个工作站启动脚本按自身位置定位程序。

在没有开发工具路径的环境里运行 bin 下的 CTStudio-Reconstruction-Offline.cmd 和 CTStudio-Acquisition-Simulation.cmd。检查空配置保存、离线重建、模拟提示和退出。模拟入口不用于生产。双机接收部署请参阅 [工作站说明](CT_STATION_RECEIVER.md)。

## 前置条件

Windows x64、C++20 MSVC、CMake>=3.25、Ninja、Qt>=6.5（含相同版本private headers）、OpenCV及contrib（core/imgproc/photo/ximgproc/xphoto）、wavelib、ZLIB。当前验收环境Qt6.11与MSVC14.44，不保证其他组合无需调整。

运动后端另需 open62541（discovery、subscriptions、openssl features）和 OpenSSL，已纳入同一 vcpkg 清单；本机版本为 1.5.10／3.5.10。构建 OpenSSL 需要可用的 Perl。新增 `MotionCommissioningTool` 随完整安装部署；真实连接证书与凭据由部署电脑单独配置，参见 [OPC UA 运动接入](OPCUA_MOTION.md)。

首次configure需要获取CMake固定的ADS/SARibbon/QWindowKit/spdlog/GoogleTest依赖；运行时不联网。OpenCV/wavelib/ZLIB（及可选ITK feature）已通过根目录 `vcpkg.json` 锁定基线，可直接使用 `vcpkg install --triplet=x64-windows` 安装，或由本机已安装的兼容前缀提供。

## 主工程

在MSVC x64 Developer PowerShell中，以实际安装路径替换下面变量：

```powershell
$qtPrefix='C:/Qt/6.11.0/msvc2022_64'
$dependencyPrefix='E:/Code/_deps/vcpkg/installed/x64-windows'
$opencvPrefix='E:/Code/_deps/opencv-4.12-ct'
cmake -S . -B out/build/windows-msvc-release -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON "-DCMAKE_PREFIX_PATH=$qtPrefix;$opencvPrefix;$dependencyPrefix"
cmake --build out/build/windows-msvc-release --parallel 6
$env:CTSTUDIO_VISUAL_OUT="$PWD/out/acceptance/latest/release-ui"
ctest --test-dir out/build/windows-msvc-release --output-on-failure
```

Debug替换目录与CMAKE_BUILD_TYPE。`CMakePresets.json` 不含个人绝对路径；新机器可使用上面显式配置，或复制 `CMakeUserPresets.json.example` 为被忽略的 `CMakeUserPresets.json` 指向本机 Qt 与 `vcpkg` 安装前缀。禁止在源码目录内构建。Qt UI测试必须串行，Debug/Release不要同时抢占桌面。

根工程目前默认开启并使用Varex与XRayWorX Core，关闭这两个根开关不是已验收配置。真实后端可通过`VAREX_SDK_ROOT`、`XRAYWORX_SDK_ROOT`在本机提供SDK；不提供时编入模拟及显式Unavailable后端。SDK不会被自动下载或上传。

## 独立设备库

两库可脱离CTStudio直接构建、安装，默认DLL+导入lib，可选静态Core。示例默认模拟。设备真实模式只能在人工确认硬件与联锁条件后启用。

```powershell
cmake -S devices/varex4343he -B out/build/windows-msvc-release/validation/varex -G Ninja -DCMAKE_BUILD_TYPE=Release "-DCMAKE_PREFIX_PATH=$qtPrefix"
cmake --build out/build/windows-msvc-release/validation/varex
ctest --test-dir out/build/windows-msvc-release/validation/varex --output-on-failure
cmake --install out/build/windows-msvc-release/validation/varex --prefix out/build/windows-msvc-release/validation/install-varex
cmake -S devices/xrayworx -B out/build/windows-msvc-release/validation/xrayworx -G Ninja -DCMAKE_BUILD_TYPE=Release "-DCMAKE_PREFIX_PATH=$qtPrefix"
cmake --build out/build/windows-msvc-release/validation/xrayworx
ctest --test-dir out/build/windows-msvc-release/validation/xrayworx --output-on-failure
```

Debug使用对应组目录。不带SDK时，SDK契约测试不会生成；需要SDK的FakeVcp/FakeComServer并非真实设备验收，也不得安装进产品。API、SDK版本及安装consumer命令见各库README和docs。

## WorkbenchKit安装与独立模板

```powershell
cmake --install out/build/windows-msvc-release --component Workbench --prefix out/build/windows-msvc-release/validation/install-workbench
cmake -S templates/workbench-app -B out/build/windows-msvc-release/validation/template -G Ninja -DCMAKE_BUILD_TYPE=Release "-DCMAKE_PREFIX_PATH=$qtPrefix;$PWD/out/build/windows-msvc-release/validation/install-workbench"
cmake --build out/build/windows-msvc-release/validation/template
```

运行模板前确保安装包bin与Qt运行库在PATH，或使用windeployqt部署。完整CTStudio安装使用不带component的cmake --install；发布前检查Qt插件、ADS、OpenCV/ZLIB、完整SVG及许可。Qt运行库许可由分发者核对。

## 验收与发布

检查git diff --check、文档链接、主工程Debug/Release CTest、独立库/模板适用测试；记录无SDK/无硬件的未覆盖项。UI验收使用隔离设置与模拟系统，不能在实际用户配置目录直接做破坏性恢复测试。原生桌面验证需要交互会话；无桌面时不能声称视觉通过。

源码提交采用普通Git提交和推送。默认创建私有GitHub仓库；二进制安装包如需分发另行使用版本化release artifact，不放Git历史。源码上传前不得包含SDK、TLB、真实机器配置、校准和帧数据。
