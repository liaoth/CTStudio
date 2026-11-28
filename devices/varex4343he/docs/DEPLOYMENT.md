# 部署、配置与模板

## 运行依赖

真实后端在 `ConnectionOptions.sdkDirectory` 显式给定的目录加载 `VirtCp64.dll`。使用 Windows `LoadLibraryExW` 的 DLL_LOAD_DIR + DEFAULT_DIRS 搜索规则，不更改整个进程的 PATH、当前工作目录或全局 DLL 搜索目录。SDK 通过 `LibPath` 获得附属模块所在目录。

需要按厂商安装说明部署匹配的 x64 Virtual CP、HcpRp/HcpFg/HcpCorr 等 DLL、VC Runtime、Pleora/帧采集驱动、网卡配置和设备配置。供应包里的 SDK 是厂商专有文件，本仓库与安装包不复制它们；安装/再分发资格由实际许可决定。不能仅复制 VirtCp64.dll 后假设设备可用。

`SdkUnavailable` 区分缺失 DLL/依赖的 Win32 错误和缺失具体导出符号。32 位 DLL 也不能在 x64 进程加载。当前编译时绑定官方头文件布局，升级厂商 SDK 时应重跑契约测试和真机清单。

VCP 的配置与 LibPath 为 ANSI 有限长度缓冲。本库先进行无损转换并检查长度，无法表示时返回 InvalidArgument，绝不截断路径或用问号替换。使用本机活动代码页可表示的短路径；Unicode `LoadLibraryExW` 只解决主 DLL 路径，不改变厂商内部的 ANSI 限制。

## 原始配置与工作副本

真实调用者提供：

- `configurationDirectory`：原始设备配置（至少含 HcpConfig.ini）；永不写入。
- `workingDirectory`：设备专属、可写、与原始目录不重叠的工作副本；由本库复制。
- `sdkDirectory`：含 VirtCp64.dll 和依赖的运行目录，与编译时 VAREX_SDK_ROOT 独立。

工作目录第一次必须为空或不存在；以后通过 `.varex-config-source` 标识验证来源。复制采用 skip_existing，以保留 SDK 已产生的校准文件。工作目录应按设备分开，切换源配置不复用旧目录。源目录、目标已有内容中的符号链接和 junction/reparse point 会被拒绝；路径重叠检测考虑 Windows 大小写。不要在连接过程中并发修改这些目录。

库不会删除原始配置、SDK、已有工作目录或旧模板。SDK 的模式设置、校准持久化只指向工作副本。工作目录是一项部署资产，应备份并限制写权限；它不是自动清空的临时目录。

## 模板包

模板包是包含 `manifest.txt` 和 `template.bin` 的目录。manifest v1 记录设备稳定身份、模式编号、尺寸、模板种类及字节数。载荷为 SDK `get_image` 取出的校准/坏点 WORD 数据，不是配置 dat 或固件。

导出只接受不存在的目标目录；先在同一父目录完整写入临时包，再 rename 发布。不覆盖用户已有包。

导入先校验身份/模式/尺寸/种类/载荷大小，再导出当前 SDK 模板为备份、复制输入至暂存区，然后调用 put_image。模式重新选择、加载已有覆盖模板并通过 put_image 加载新模板，再 get_image 读回完全一致后才成功。首次没有可备份模板时拒绝导入；可先通过厂商校准流程建立有效模板。坏点采用 SDK base defect 类型，SDK 若不支持则保留明确原始错误码。

put_image 的文档不保证文件持久化，因此本库另在工作目录 `.varex4343he-templates` 下按设备身份、模式和尺寸保存经过验证的覆盖模板；先写暂存文件，再原子替换。重连及模式切换时重放模板到 SDK。开始新校准前会持久写入对应覆盖模板的失效标记，保留原覆盖文件作为维护备份；即使后续查询失败、取消或进程退出，重连也不会恢复旧模板覆盖校准结果。取消或失败后若要重新启用旧导入模板，需要显式重新导入已保存的模板包。成功导入会清除失效标记。

导入失败会用备份回退并重新验证；回退失败进入 Faulted，并把备份保留路径放入错误文本，供人工恢复。自动删除只限本次操作生成的暂存目录。模板原包始终不改。格式校验不包含数字签名，模板来自受信任设备维护流程，不把 manifest 当作防篡改认证。

**不使用** `vip_get_config_data` 导出模板，也不使用 `vip_put_config_data`；后者涉及固件写入，超出本库范围。

## 分发方式

默认 DLL 接口使用 C++20 STL 类型，面向同工具链、相同 CRT/配置构建的 C++ 应用，不是跨编译器稳定 C ABI。公开 include/Core 不依赖 Qt；Qt 包仅在 `find_package(... COMPONENTS Qt)` 时查找 Qt。

建议纯 C++ 正式采集服务使用 Core，UI 层使用 Qt 适配显示状态。未来集成 CTStudio 时，只让设备模块依赖本库，不让本库反向引用应用窗口或 WorkbenchKit。
