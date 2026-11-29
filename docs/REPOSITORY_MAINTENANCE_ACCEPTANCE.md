# 工程整理与源码交付验收

日期：2026-11-29。范围：当前仓库全部授权源码、既有未提交的UI分层与XRayWorX适配、资源、测试、模板及工程文档；保留既有Git历史。本轮整理不修改采集算法、设备控制或UI业务行为。

## 内容与长期规则

- 根README与docs/README分别作为产品及文档入口；PROJECT_STATUS描述当前实现，BUILD_AND_RELEASE描述可复现入口，MAINTENANCE描述安全清理。
- 根及目录AGENTS维护架构边界、设计令牌、默认模拟、真实设备禁区、验收、Git和通知规则；docs/contracts维护执行、接口、依赖、测试登记。
- 旧Theme路径替换为src/ui/theme/ThemeManager；修复有效文档的失效路径。历史审阅、历史测试数量和旧证据目录保留原意并标注，不改写成新结果。
- 原工作区的UI、焦点轮廓、键盘交互和XRayWorX代码共同纳入源码快照；厂商头文件、TLB、DLL及真实hardware.json均不进入Git。
- .gitignore补齐独立库构建、截图、日志、缓存、IDE文件和敏感部署输入；tools/check-repository.py检查文档链接、凭据模式、大文件、二进制边界及Fluent完整性。模式扫描不能替代人工审查。

## 本轮执行结果

Windows x64、MSVC14.44、Qt6.11.0、CMake/Ninja；设备测试使用模拟后端或自制Fake SDK/COM，不连接真实硬件，不修改COM注册。

| 验证 | 实际结果 |
| --- | --- |
| 主工程Release build + CTest | 构建无需重编；5/5通过，69项GoogleTest，72.67秒 |
| 主工程Debug build + CTest | 构建无需重编；5/5通过，69项GoogleTest，214.04秒 |
| Varex独立Debug/Release DLL、Qt、安装 | 每配置3/3通过：core、qt、sdk_contract |
| XRayWorX独立Debug/Release DLL、Qt、安装 | 每配置3/3通过：core、qt、com_contract |
| 安装包独立consumer（两库、Debug/Release） | 从安装的examples源码使用find_package构建；纯C++与Qt示例均退出0，使用模拟设备 |
| 安装后的WorkbenchKit模板（Debug/Release） | 从独立模板与安装包构建，WorkbenchNotes --smoke均退出0 |
| 仓库检查 | 文档相对链接、21,847个Fluent SVG及许可通过；候选源码及历史文本blob凭据模式扫描未命中；无SDK/可执行大文件待上传 |
| 清理 | 源码快照95b5a9b5提交后删除17个明确生成目录；标准两组构建及精选验收证据保留，复查无剩余匹配项 |

关键命令：

```powershell
cmake --build --preset windows-msvc-release --parallel 4
ctest --preset windows-msvc-release
cmake --build --preset windows-msvc-debug --parallel 4
ctest --preset windows-msvc-debug
python tools/check-repository.py
git diff --cached --check
./tools/clean-generated.ps1
# 源码提交、证据归档、核对路径后执行：
./tools/clean-generated.ps1 -Apply
```

设备库使用cmake -S devices/<库> -B out/build/windows-msvc-<配置>/validation/<库>独立configure/build/ctest/install；WorkbenchKit使用--component Workbench安装。完整参数见构建指南与两库README。本机批处理记录保留在out/acceptance/latest/validate-*.ps1，不作为跨机器构建入口。

## 证据、清理与边界

本机证据集中保留out/acceptance/latest：logs下root-build/root-ctest、devices、consumers、template的配置日志；ui下18张代表图，覆盖深浅主题、自动隐藏、键盘菜单及外围焦点；review下既有专项差异。证据不上传Git。

本次没有新增UI视觉改动。主程序测试执行真实Qt渲染；此前的人工与截图专项结论见UI_DESIGN_ACCEPTANCE，不宣称本次重新完成跨显示器DPI、屏幕阅读器或真机验收。

标准Debug/Release两组保留；独立库的新构建、安装与consumer归入各组validation。旧专项截图、旧设备out、下载工具与文档提取缓存可清理；原始厂商资料、用户设置及扫描项目不删除。

交付使用私有GitHub仓库及普通Git推送，不新增整个项目的开源许可，不强推或重写历史。编译通过不代表系统已获真实出束、轨迹或安全回路放行；没有在本轮验证的静态库/无SDK组合沿用各库明确标注的历史结果，不冒称重新验收。

仓库地址：https://github.com/liaoth/CTStudio 。保留原main全部历史，后续普通提交继续跟踪origin/main；本机登录凭据只由GitHub CLI凭据助手提供，不写入源码或远程URL。
