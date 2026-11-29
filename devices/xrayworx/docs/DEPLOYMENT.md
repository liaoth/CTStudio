# 部署与 COM 运行环境说明

## 1. 禁止在普通启动时自动注册 COM

- `XRayWorXBaseCOM.dll` 为 .NET Framework 4.x COM Interop 组件（依赖 `XRAYWorXBase.*.dll`、`X-Lab.*.dll` 与 `BR.AN.PVIServices.dll`）。
- 遵循工程安全规范：本库在普通启动时**绝不**静默提权，也**绝不**自动运行厂商 `RegisterCOM.bat`。
- 部署人员需按厂商手册使用对应 64 位 `RegAsm.exe /codebase /tlb` 完成一次性 COM 注册，并确保注册表 `CodeBase` 指向真实存在的 x64 DLL 目录。

## 2. 诊断工具

先执行无连接的本地注册诊断：

```powershell
xrayworx_cli diagnose --progid XRAYWorXBaseCOM.TubeLoaderCOM
```

排查常见启动错误：
- `CLSIDFromProgID` 返回 `0x800401F3` (`CO_E_CLASSSTRING`)：未完成 x64 COM 注册。
- `CoCreateInstance` 失败：常见原因为 32/64 位数不匹配、注册表 `CodeBase` 指向已删除的旧目录、或缺少 .NET Framework 4.x / PVI 运行时。

## 3. 自定义数据目录

若需隔离 X-COM 日志与配置文件，可在 `ConnectionOptions` 中同时指定 `defaultDataPath`、`appDataPath` 和 `userDataPath`，库会按 `keepDefaultLogging` 调用 `SetCustomPathsWithAdditionalDefaultLogging` 或 `SetCustomPaths`。

## 4. 打包边界

- `cmake --install` 仅安装本库 DLL/lib、公开头文件、CMake Package Config、示例源码和文档。
- **绝不**打包、复制或提交厂商 `XRAYWorXBase*.dll` / `.tlb` / `BR.AN.PVIServices.dll` 或任何现场设备配置/凭据。
