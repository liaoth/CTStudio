# XRayWorX

面向 Windows x64 的 X-RAY WorX / X-COM 独立 C++20 射线源设备库。对标 `devices/varex4343he` 的独立分层设计，既可作为独立 CMake 安装包被外部程序 `find_package(XRayWorX)` 使用，也被 CTStudio 的 `S300XComSource` 适配器集成复用。

- `XRayWorX::Core`：专用 Windows STA COM 工作线程 + Win32 消息泵、安全状态机、异步命令、事件订阅（`IConnectionPoint`）、参数包络与访问权校验、自动维护命令跟踪（`StartUp` / `Refresh` / `SmartRefresh` / `FilamentAdjust` / `CenterActive` / `CenterAll`）、闪络与 `XrayReady` 监控。**不依赖 Qt、Widgets 或 CTStudio 类型**。
- `XRayWorX::Qt`：可选 `Qt6::Core` 信号适配层；不依赖 Widgets 或 WorkbenchKit。
- 默认构建 DLL、导入 `.lib`、公开头文件与 CMake 安装包；支持静态构建。
- 示例默认运行模拟后端；真实硬件必须显式使用 `--real` 且确认现场安全联锁条件。

## 构建

在 x64 Native Tools Command Prompt / 已加载 MSVC 环境的 PowerShell 中运行（CMake 3.24+、Ninja、C++20；Qt 适配需要 Qt 6.5+ Core）：

```powershell
cmake -S devices/xrayworx -B out/build/windows-msvc-debug/validation/xrayworx -G Ninja `
  -DCMAKE_BUILD_TYPE=Debug `
  -DCMAKE_PREFIX_PATH=C:/Qt/6.11.0/msvc2022_64 `
  -DXRAYWORX_SDK_ROOT="D:/path/to/03 Software X-COM/ConnectionSampleCOM/ConnectionSampleCOM" `
  -DCMAKE_INSTALL_PREFIX=out/build/windows-msvc-debug/validation/install-xrayworx
cmake --build out/build/windows-msvc-debug/validation/xrayworx
ctest --test-dir out/build/windows-msvc-debug/validation/xrayworx --output-on-failure
cmake --install out/build/windows-msvc-debug/validation/xrayworx
```

可选参数：

| 参数 | 默认 | 含义 |
| --- | --- | --- |
| `XRAYWORX_SDK_ROOT` | 空（或环境变量） | 指向含 `XRAYWorXBase.tlb` 与 `XRAYWorXBaseCOM.tlb` 的目录；仅用于编译 `ComBackend.cpp`，不暴露给使用方，不入库厂商文件 |
| `XRAYWORX_BUILD_SHARED` | `ON` | `OFF` 构建静态 `.lib` |
| `XRAYWORX_BUILD_QT` | `ON` | `OFF` 完全不依赖 Qt |
| `XRAYWORX_BUILD_EXAMPLES` | `ON` | 构建 CLI 与可选 Qt 示例 |
| `XRAYWORX_BUILD_TESTS` | `ON` | 构建离线测试（含 Fake COM Server 契约测试） |

未提供 `XRAYWORX_SDK_ROOT` 时仍可完整构建与运行模拟后端；`makeComBackend()->connect(...)` 显式返回 `Unsupported`，不会静默回落模拟模式。

## 使用安装包

```cmake
find_package(XRayWorX 1 REQUIRED COMPONENTS Core)
target_link_libraries(my_app PRIVATE XRayWorX::Core)
# Qt 应用改为 COMPONENTS Core Qt 并链接 XRayWorX::Qt
```

详细约定见 [API.md](docs/API.md)、[DEPLOYMENT.md](docs/DEPLOYMENT.md)、[SDK_REVIEW.md](docs/SDK_REVIEW.md)、[VALIDATION.md](docs/VALIDATION.md) 和 [HARDWARE_ACCEPTANCE.md](docs/HARDWARE_ACCEPTANCE.md)。
