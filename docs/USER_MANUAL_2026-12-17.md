# 软件使用说明书与设置页入口（2026-12-17）

## 交付内容

- 新增完整中文软件使用说明书 `resources/manual/ctstudio_user_manual_zh_CN.html`（约 99 KB，含 22 个编号章节与 4 个附录）。内容覆盖：
  - 产品概览、安全须知、安装/启动/退出与命令行参数；
  - 主界面、八个 Ribbon 页签、停靠/自动隐藏/专注/布局；
  - 文件与格式、RAW 导入、保存与未保存预审、图像显示与窗宽窗位、十字焦点；
  - 校准、12 种降噪、7 种增强、配方、FFT、反卷积、形态学、配准、拼接、HDR；
  - 七类测量工具、亚像素寻边、物理标定、CNR、剖面与 CSV；
  - 批量处理中心（转换、裁剪、滤镜、序列/体数据、任务、性能与输出安全）；
  - 采集流程、配方参数、预检/暂停/停止、实时预览与录制、异步保存队列、输出格式、几何与 VG 配置；
  - 设备管理中心、S300、4343HE、运动 PLC、安全联锁、CT 初始化、SZ/DZ 同步、断线重连；
  - AEOS 自动/半自动曝光寻优、设置各页、用户与权限、插件、日志/诊断/维护、快捷键与故障排除；
  - 明确“模拟不等于真机放行”、软件停止与硬件急停的区别、CT 重建在外部软件完成、校准目录和速度限值等当前限制。
- 新增应用内查看器 `src/ui/dialogs/UserManualDialog.{h,cpp}`：
  - 非模态可缩放窗口；左侧章节导航（长标题完整显示，可滚动）、右侧 `QTextBrowser` 渲染内嵌 HTML；
  - 支持页内章节链接、搜索框回车查找下一个匹配（含回绕）、主题切换时即时重新注入设计令牌并重绘；
  - 文本只读；UI 文案使用 `CtStudio` 翻译上下文。
- 入口：
  - “设置”Ribbon 页 → “诊断与关于”分组 → “使用说明书”（`ct.help.manual`，F1）；
  - 设置对话框 → “诊断与关于”页 → 关于区域 “打开使用说明书”（`SettingsManualButton`）；
  - 同一主窗口只保留一个非模态实例，重复触发只前置已有窗口。
- 资源与构建：`resources/resources.qrc` 增加 `:/ct/manual/ctstudio_user_manual_zh_CN.html`；`ct_application_modules` 增加查看器源文件；中英文 `.ts` 各补充 10 条新文案；`tools/check-repository.py` 将 `UserManualDialog.cpp` 纳入已迁移 i18n 文件检查。
- 文档：README、docs/README、UI_DESIGN_SPEC、接口/测试/依赖登记、PROJECT_STATUS 同步更新；当前代码审核台账见 [CODE_AUDIT_2026-12-20.md](CODE_AUDIT_2026-12-20.md)（原 12-17 审核文档已合并归档）。

## 显示与交互设计

- 颜色不在说明书 HTML 中硬编码：`@TEXT@`、`@BG@`、`@ACCENT@`、`@TABLE_HEAD@`、`@NOTE_BG@`、`@BORDER@`、`@CODE_BG@` 等占位符在载入时由 `ThemeManager` 令牌替换，因此浅色、深色、Cool Breeze 与高对比度主题共享同一份正文。
- 章节导航宽度按最长标题的字体度量计算（上限 360 px）；避免标题截断。搜索框保留清除按钮。
- 关闭按钮不设为默认按钮，避免在搜索框按回车时误关闭窗口（验证过程中发现并修复）。
- 紧凑窗口下正文允许必要的水平滚动，控件不重叠；标题、搜索与关闭按钮保持可达。

## 验证环境与命令

环境：Windows 11 x64、VS 2022 MSVC 14.44、CMake 4.4.5、Qt 6.11.0、`local-release` 预设（模拟设备，使用 `--software-render`）。未连接真实设备、未出束、未注册 COM。

```powershell
cmd /c '"C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul && "E:\CTStudio-Dev\CMake-4.4.5\bin\cmake.exe" --build --preset local-release --target CTStudio --parallel 6'
Start-Process .\out\build\windows-msvc-release\CTStudio.exe -ArgumentList @(
  '--ui-snapshot', "$PWD\out\acceptance\user-manual-20261217-final2",
  '--software-render', '--lang', 'zh_CN', '--no-restore') -Wait -PassThru
python tools/check-repository.py
git diff --check
```

- Release 构建通过；构建输出中保留既有告警（`AutoExposureSession.cpp` C4458、`CvQtBridge.h` C4996、`OpcUaMotionController.cpp` getenv C4996），说明书相关源文件未出现新告警。
- `CTStudio.exe --ui-snapshot ...` 退出码 0，报告 28 项全部通过（原 21 项 + 说明书新增 7 项：`settings-user-manual-entry`、`settings-manual-button`、`user-manual`、`user-manual-navigation`、`user-manual-search`、`user-manual-dark-theme`、`user-manual-compact`）。
- 自动化检查点：
  - “设置”页 Ribbon 命令执行后找到并显示说明书窗口；
  - 设置对话框“诊断与关于”页存在并显示说明书按钮，点击后实际打开窗口，随后自动关闭；
  - 章节数 ≥ 20；点击第 12 章后正文滚动位置发生变化；
  - 在搜索框输入“校准”并回车，文本被选中；
  - 窗口打开期间执行主题切换，正文/表格/标题仍可绘制并保存截图。
- 真实 Qt 截图（`out/acceptance/user-manual-20261217-final2/`）：
  - `user-manual.png`（默认 1180×780，浅色）
  - `user-manual-dark.png`（深色，搜索选中后切换主题）
  - `user-manual-compact.png`（900×600 紧凑窗口）
  - `settings-user-manual-entry.png`（设置对话框中的入口）
  - `page.settings.png`（设置 Ribbon 页上的“使用说明书”按钮）
  - 已人工查看上述截图：标题/正文对比度正常，表格与提示框可读，左侧章节完整显示（紧凑窗口正文允许必要的水平滚动），按钮/搜索/关闭无重叠，设置页入口可见。
- `CtMigration` CTest 1/1 通过（59.81 秒，`out/local/user-manual-migration-test.log`）；覆盖设置、快捷键、布局与 Ribbon 相关回归。本轮未重跑完整 CTest 矩阵、Debug 构建与真实设备测试。
- `python tools/check-repository.py` 通过；`git diff --check` 通过（仅有既有 LF/CRLF 提示，无空白错误）。

## 构建过程中的附带修正

- 工作区中 `src/modules/DeviceModule.cpp` 在活动硬件任务期间调用了不存在的 `UserAuthService::recordActivity()`，导致 Release 构建在此前已存在的未提交改动上失败；本次改为调用现有 `notifyActivity()` 后构建通过。该修正只恢复既有意图（活动任务期间不因闲置自动锁定），需在合并前由该改动的原作者复核。

## 限制

- 说明书正文仅为简体中文；英文界面下按钮/窗口标题为英文，正文仍为中文。
- 只对浅色、深色与紧凑窗口做了真实截图人工检查；Cool Breeze 与高对比度主题依赖同一套令牌替换逻辑，未单独截图验收；150% 用户字号下说明书未单独复测。
- 说明书不包含实际操作截图或外部链接；内容以当前源码与界面为准，设备相关参数以现场部署配置为准。
- 本次交付不修复 [代码审核台账](CODE_AUDIT_2026-12-20.md) 中列出的安全、权限与结构性问题；在真实硬件投用前应优先处理这些发现。
- 审核期间工作区出现的 `devices/s300_xcom/S300XComSource.cpp` 与 `devices/xrayworx/src/Source.cpp` 额外修改不是本功能产生，本次保留并参与构建，未做回退。
