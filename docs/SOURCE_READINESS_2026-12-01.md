# 源码整理与推送准备（2026-12-01）

## 范围与目录归属

以 `bc2fbfa6` 及当前工作区为基础，整理已有图像处理、CPU 管线、关闭预审、界面、测试与审查文档，保留原 Git 历史。在本地 `codex/source-readiness-20261201` 分支形成源码快照；本轮为推送准备，不更改远端分支。

- `src/imaging/`：文档、不可变原始/工作缓冲、缓存池、任务调度、实时流与分析服务。
- `src/processing/`：降噪、增强、校准、频域、多图、ITK、测量和配方。
- `src/ui/`：画布与窗口绑定、参数和处理对话框；通用外壳仍在 WorkbenchKit。
- `tests/CtImagePipelineTest.cpp`：任务与文档生命周期、R1–R6、F1/F2 的正式回归。
- `docs/contracts/`：接口、依赖及测试入口；历史审查保留原始结果，最新判断以本记录和 PROJECT_STATUS 为入口。
- `resources/icons/fluent/`：固定 SVG 与 MIT 许可保留；完整图标库是源码，不作清理。
- 生成物和临时探针仅位于忽略目录；新证据集中到 `out/acceptance/latest/source-readiness-20261201/`。

## 整理结果

1. 根 README 对齐当前八页 Ribbon、CPU 管线及 ITK 可选后端，去除与已知审查结果冲突的真机放行保证。
2. 文档索引区分当前交付与历史审查；此前 R1–R6/F1/F2 记录不改写为通过，追加本次修复验证。
3. 安全清理脚本预览没有待删项。`out/build/` 仅有标准 Debug、Release 两组；不删除构建、验收证据、SDK 原件、用户设置或扫描项目。
4. `tools/check-repository.py` 校验全部候选源码：链接、凭据模式、50 MiB 大文件和二进制/生成物边界。保留全部 21,847 个 Fluent SVG 及许可。模式扫描不能保证发现任何形式的秘密；提交前另行核对暂存路径。
5. CMakePresets 仍是明确标注的本机便利配置；跨机器构建按 BUILD_AND_RELEASE 使用实际依赖路径，不将本机安装目录当作可移植保证。

## 本次执行的验证

环境：Windows x64 / MSVC 14.44 / Qt 6.11.0 / OpenCV 4.12 / ITK 5.4.4。Qt 桌面测试、探针与模板启动串行运行。未连接真实设备、修改 COM 注册或出束。

| 项目 | 本轮实际结果 |
| --- | --- |
| Release 构建、完整 CTest | 构建成功；6/6 程序、111 个 GoogleTest 通过，71.20 秒 |
| Debug 构建、首次完整 CTest | 构建成功；前五组 104 个 GoogleTest 通过，CtVisual 在原 180 秒预算内完成六项后超时；总计 263.86 秒，保留失败记录 |
| Debug 视觉专项 | 最后焦点用例独立复跑通过，约 26.85 秒；完整视觉组在 300 秒预算下 1/1 CTest、7 个 GoogleTest 全通过，212.16 秒。与首次通过的 104 项合计覆盖 111 项，不宣称首次整轮全通过 |
| 原始六项与 F1/F2 独立复现探针 | 按当前源码重新编译链接；下列关键输出符合预期 |
| 安装后的 WorkbenchKit | Release Workbench 组件重新安装成功 |
| 安装包独立模板 | 使用安装包 find_package 构建成功，WorkbenchNotes --smoke 退出 0 |
| 安全清理预览 | 无待删除的匹配目录，两组标准构建保留 |
| 仓库完整性检查 | 22,093 个文件检查通过，包含 21,847 个 Fluent SVG；相对链接、凭据模式及生成物/二进制/大文件边界无错误 |

```text
QUEUE pendingB=1 executedB=1
LIVE / STOPPED_LIVE afterEvents=9000 live=0
SAVE_RACE closed=0 exists=1 savedPixel=3100 newestPixel=9200
UI_BACKLOG afterDetachEvents=0
UI_SYNC_COMMIT elapsedMs=0 roiCount=8 size=4096x4096
UI_MAPPING beforeEvents=0 afterEvents=0 uiCenter=9000
REBIND oldCount=0 newCount=1 pending=0
LIVE_CLOSE done=1 proceed=1 liveDirty=0
```

毫秒计时输出 0 只表示低于该次测量的计时分辨率，不代表零成本或跨机器性能保证。上述探针与新增正式用例共同支持：前两轮图像管线审查的六项问题及 F1/F2 在已测范围内闭环。

本轮还修正了 CtVisual 的整组超时预算：完整 Debug 主题/处理窗口矩阵实测需要超过原 180 秒，已将预算改为有限的 300 秒；不改断言、用例或截图基线。首次超时日志与重跑日志分别保留，不能将原始失败改写成首次全通过。

## 发布边界与未闭环事项

本记录支持源码整理和云端备份准备，不是“所有业务功能无缺陷”或真实工业采集放行证明。

- [2026-11-30 全项目审查](PROJECT_CODE_REVIEW_2026-11-30.md)中的采集授权来源、故障锁存、停机结果、原始帧留存和扫描存储完整性问题，没有在本轮完成修复验收；不能因图像管线回归通过就将它们标为关闭。
- 本次不重跑独立设备库 SDK 契约测试，设备库源码未变；没有真实触发、源维护、联锁、运动、图像质量或校准效果验收。
- 运行了现有 CtVisual 测试；未额外执行人工全屏、跨显示器 DPI 或屏幕阅读器检查。既有基线没有为通过本次整理而更新。
- 不打包厂商 SDK、真实 hardware.json、校准、原始帧、构建产物、截图或令牌。安装版产品发布与运行数据备份需单独验收。

## 复验入口

```powershell
cmake --build --preset windows-msvc-release --parallel 4
ctest --preset windows-msvc-release
cmake --build --preset windows-msvc-debug --parallel 4
ctest --preset windows-msvc-debug
python tools/check-repository.py
git diff --cached --check
./tools/clean-generated.ps1
```

源码暂存/提交之前检查候选范围；推送使用正常前进方式，不强推或改写历史。当前远端为 `https://github.com/liaoth/CTStudio.git`；实际提交号以 Git 输出为准。

最终候选为 64 个代码、配置及文档文件；新增内容均在现有工程层次内，不包含本机 SDK 或运行产物。云端传输在本轮仅执行 dry-run 检查，不更新远端引用。

实际本地源码提交为 `1075b77c`。执行 `git push --dry-run origin HEAD:refs/heads/codex/source-readiness-20261201` 时，GitHub 返回 HTTP 403 / Permission denied；当前凭据的写请求被拒绝，未完成云端写权限验证，也未更新远端引用。需检查 Git Credential Manager/GitHub 凭据是否具备该仓库的 Contents 写入权限或相应仓库访问授权；不要将令牌放进源码或聊天。恢复权限后再执行正常推送，不强推。

## 后续云端交付（用户明确要求检查并推送后）

2026-12-01 已确认账号对仓库具有 ADMIN 权限；当前环境凭据的 HTTPS 写请求仍返回 403。仅在本次进程内改用系统凭据库中已登录的同一账号，通过 GitHub CLI credential helper 完成正常推送，未输出令牌、未修改全局 Git 凭据设置。

当时已创建云端分支 `codex/source-readiness-20261201`，包含[源码快照及交付记录](https://github.com/liaoth/CTStudio/tree/0f05b345e700cfea87465d0c68346b206adc68db)。本地设置了该分支的 upstream，并核对远端提交一致；该步骤尚未合并 main。上面的 403 记录是实际历史，不代表此次交付仍受阻。

## 后续合并与分支清理

2026-12-01 按用户明确要求，将 `main` 从 `bc2fbfa6` 快进到 `0f05b345` 并正常推送；核对云端 main 与整理分支提交相同后，删除本地及云端 `codex/source-readiness-20261201`。当前开发及交付入口为 [main](https://github.com/liaoth/CTStudio/tree/main)，保留原有提交历史，没有强推。此次合并不改变已验证的产品代码，本记录随后随 main 同步。
