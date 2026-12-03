# Varex4343HE

面向 Windows x64 的 Varex 4343HE / Virtual CP 独立 C++20 设备库。可独立构建安装，也被 CTStudio `ct_acquisition_core` 通过 `VarexD4343Adapter` 链接接入；库本身不依赖 Qt Widgets、WorkbenchKit 或 CTStudio 业务代码。

- `Varex4343HE::Core`：串行 SDK 工作线程、状态机、异步命令、有界帧队列、校准和模板事务。
- `Varex4343HE::Qt`：可选 Qt Core 适配；不依赖 Widgets、WorkbenchKit 或 CTStudio。
- 默认构建 DLL、导入 `.lib`、公开头文件及 CMake 安装包；支持静态构建。
- 示例默认模拟设备。真实设备必须显式选择 `--real` 并提供 SDK、原始配置和工作副本目录。

## 构建

在 x64 Native Tools Command Prompt / 已加载 MSVC 环境的 PowerShell 中运行。需要 CMake 3.24+、Ninja、C++20 编译器；Qt 适配需要 Qt 6.5+ Core。

```powershell
cmake -S devices/varex4343he -B out/build/windows-msvc-debug/validation/varex4343he -G Ninja `
  -DCMAKE_BUILD_TYPE=Debug `
  -DCMAKE_PREFIX_PATH=<path-to-qt6> `
  -DVAREX_SDK_ROOT="<path-to-4343he-developer>" `
  -DCMAKE_INSTALL_PREFIX=out/build/windows-msvc-debug/validation/install-varex4343he
cmake --build out/build/windows-msvc-debug/validation/varex4343he
ctest --test-dir out/build/windows-msvc-debug/validation/varex4343he --output-on-failure
cmake --install out/build/windows-msvc-debug/validation/varex4343he
```

Release 使用 `out/release`、`-DCMAKE_BUILD_TYPE=Release` 和不同安装目录。DLL Debug 后缀为 `d`。不能混用 Debug / Release CRT 或不兼容的 MSVC 工具链。

可选参数：

| 参数 | 默认 | 含义 |
|---|---|---|
| `VAREX_SDK_ROOT` | 空 | 指向含 `Includes/` 的厂商 `developer` 目录；只在编译适配实现时使用，不暴露给使用方 |
| `VAREX4343HE_BUILD_SHARED` | ON | OFF 构建静态 `.lib` |
| `VAREX4343HE_BUILD_QT` | ON | OFF 可完全不依赖 Qt |
| `VAREX4343HE_BUILD_EXAMPLES` | ON | CLI 与可选 Qt 示例 |
| `VAREX4343HE_BUILD_TESTS` | ON | 离线测试，不访问真实设备 |

未指定 SDK 时仍可构建并使用模拟设备，`makeVcpBackend()->connect` 明确返回 `Unsupported`，不会悄悄替换为模拟设备。根项目开关 `CTSTUDIO_BUILD_VAREX4343HE` 默认 ON（供 `ct_acquisition_core` 链接 `Varex4343HE::Core`）；子工程安装开关 `VAREX4343HE_INSTALL` 默认 `${PROJECT_IS_TOP_LEVEL}`，避免污染主产品安装目录。

## 使用安装包

```cmake
find_package(Varex4343HE 1 REQUIRED COMPONENTS Core)
target_link_libraries(my_device_app PRIVATE Varex4343HE::Core)
# Qt 应用改为 COMPONENTS Core Qt，链接 Varex4343HE::Qt
```

```cpp
#include <varex4343he/Detector.h>
using namespace varex4343he;
Detector detector(makeSimulatedBackend());
auto connected = detector.connect({}).get();
if (!connected) { /* 记录 connected.operation/message/nativeCode */ }
AcquisitionOptions options;
options.frameCount = 1;
if (detector.configure(options).get() && detector.start().get()) {
    auto frame = detector.waitFrame(std::chrono::seconds(2));
    // frame->pixels 为独立所有权，只读 Mono16 小端数据。
}
detector.disconnect().get();
```

安装包自带 `share/Varex4343HE/examples`，复制到任意独立目录后：

```powershell
cmake -S <examples副本> -B <consumer-build> -G Ninja `
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=<安装目录>
cmake --build <consumer-build>
```

Qt 示例增加 `-DVAREX4343HE_BUILD_QT=ON`，并在 `CMAKE_PREFIX_PATH` 中加入 Qt 安装路径。运行时让应用找到本库 DLL 和 Qt Core DLL（复制到可执行目录或给该进程设置 PATH）。安装包不擅自复制 Qt、厂商 SDK 或驱动。

## 示例

```powershell
varex4343he_cli info
varex4343he_cli single --output capture
varex4343he_cli live --frames 10 --fps 10 --seconds 5
varex4343he_cli live --frames 0 --preview --seconds 5
varex4343he_cli offset --cal-frames 16
varex4343he_cli gain --cal-frames 16
varex4343he_cli export --kind gain --package new-gain-package
varex4343he_cli import --kind gain --package new-gain-package
varex4343he_qt_example
```

校准示例会等待键盘确认，模拟模式也不会替用户确认出束／关束。`Ctrl+C` 请求协作取消。`diagnose --real --sdk ... --config ... --work ...` **仅检查本地路径**；`info --real ...` 才会连接真实设备。使用真实设备前按[真机验收清单](docs/HARDWARE_ACCEPTANCE.md)进行验证。

详细约定见[接口与线程](docs/API.md)、[部署与模板管理](docs/DEPLOYMENT.md)、[SDK 审查](docs/SDK_REVIEW.md)和[验收记录](docs/VALIDATION.md)。
