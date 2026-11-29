# CTStudio 与 WorkbenchKit 综合验收记录

> 历史里程碑记录。当前结构见PROJECT_STATUS.md，最新UI专项见UI_DESIGN_ACCEPTANCE.md，实际测试入口见contracts/test_registry.md；以下时长/数量仅对当时运行有效。

## 最新全量验收（2026-11-29）

### 产品结构与功能覆盖

- **应用外壳**：`src/main.cpp` 创建 `workbench::WorkbenchShell`（默认最大化启动、全停靠面板支持 ADS Auto-Hide 自动隐藏），按顺序注册图像、设备、日志和设置模块；极简自绘 `SplashScreen` 在主窗体显示后同步退场，修复 Windows 11 空心边框问题。
- **七页 Ribbon 与视觉规范**：采用 Visual Studio 2026 Fluent UI 规范（Dark / Light / Cool Breeze / High Contrast 四套主题），七页为 `文件 / 图像 / 图像处理 / 测量工具 / 工作区 / 设备 / 设置`。
- **图像处理与亚像素计量**：`ct_image_processing` 集成 OpenCV 4.12（`core/imgproc/photo/ximgproc/xphoto`）、`wavelib` 与 `EdgesSubPix`，实现 12 种 16-bit 降噪算法、自动寻边直线/角度/圆-椭圆（Shift 锁正圆）/矩形/多边形测量、按需悬浮参数窗、物理像素标定持久化与单窗独立撤销／重做栈。
- **扩展 CT 图像编解码与文件浏览器**：新增 DICOM、NIfTI-1（含 `.nii.gz`）、MetaImage（`.mhd`/`.mha`）、32-bit Float TIFF、RAW（含导入向导）与自定义 `.ctimg`（CRC32）读取，接入原生 Windows 多选文件对话框与左侧系统文件浏览器（`FileExplorerPanel`）。
- **工业 DR／CT 采集核心**：`ct_acquisition_core` 与六类硬件适配库完成四组合事务切换、25 ms 独立安全看门狗、四类 DR／CT 流程、`.part` 分块 `CRC32+SHA-256` 崩溃恢复与真机确认门控（`H01..H16` 未签字时真机模式拒绝静默模拟）。
- **空闲与采集态性能根治**：消除主线程 20 Hz 预检同步磁盘 I/O 与全表销毁重建，解耦 20 Hz 预览帧流与 5 Hz 遥测面板，修复实时帧 `QImage` CoW 整图深拷贝，加入 LUT/直方图/`cv::Mat` 缓存、`DockFocusFrame` 几何缓存（消除无效 Win32 `SetWindowRgn`）以及 `DocumentDropGuard` 拖拽起点守卫。

### 自动化测试结果（2026-11-29，Release 完整套件）

命令：`ctest --test-dir out/build/windows-msvc-release --output-on-failure`

| 编号 | 测试套件 | 结果 | 耗时（Release） | 核心覆盖范围 |
| --- | --- | --- | --- | --- |
| 1 | `WorkbenchKit` | **Passed** | 2.18 s | 框架命令注册、双层停靠隔离、焦点轮廓、分屏均分、固定标签、布局保存与恢复 |
| 2 | `CtMigration` | **Passed** | 8.80 s | CT 模块注册、七页 Ribbon、活动窗口切换联动、自动隐藏、四窗格分屏、专注模式、设置与主题切换、故障反馈 |
| 3 | `CtAcquisition` | **Passed** | 5.40 s | `T01..T25` 全覆盖：四组合独占与安全切换、25 ms 安全看门狗、X-COM STA 线程与 `SmartRefresh` 拦截、S600 功率包络、4343HE 代次屏障、七轴防碰撞、四类 DR／CT 采集、`.part` 落盘与崩溃恢复、告警确认与复位分离 |
| 4 | `CtImageProcessing` | **Passed** | 3.77 s | 9/9 用例：12 种 16-bit 降噪算法精度与后台取消、亚像素自动寻边与几何面积测量、单窗撤销／重做、DICOM/NIfTI/MetaImage/Float32 TIFF/RAW/`.ctimg` 编解码与像素标定持久化 |
| 5 | `CtVisual` | **Passed** | 7.23 s | 视觉回归测试：`design-tokens.json` 与外部 `resources/themes/*.qss` 零未替换令牌校验；深色／浅色／Cool Breeze 工作区、悬浮参数窗、设置对话框、启动页与 `960×600` 窄窗真实渲染截图及亮度/对比度/非空心断言（基线保存在 `out/acceptance/latest/`） |

**总计：Release 与 Debug 均为 5/5 测试程序全部通过（100% passed；Release 27.53 s，Debug 90.56 s）。**

### 验收边界说明

- 历史 `ct_image_workspace` / `ImageWorkspaceTest` 已随架构演进正式退役，所有现行产品能力由上述 5 套活跃测试套件直接验证。
- 真实硬件联调仍受 [INDUSTRIAL_CT_DEVELOPMENT_SPEC.md](INDUSTRIAL_CT_DEVELOPMENT_SPEC.md) 第 14 节硬件确认表（`H01..H16`）约束；模拟测试通过不代表真机已放行出束或运动。

---

## 历史里程碑：WorkbenchKit 迁移验收（2026-11-26）

- `CTStudio` 由 `src/main.cpp` 创建 `workbench::WorkbenchShell`，移除了旧 `MainWindow`；`WorkbenchKit` 公开头文件不引用任何 CT 领域类型。
- Debug 与 Release 均通过 `cmake --install --component Workbench` 安装公共头文件、DLL、导入库、ADS 依赖、CMake 包与独立模板；安装版模板 `WorkbenchNotes --smoke` 独立构建返回 0。
- 完整安装目录包含 21,847/21,847 个 Fluent SVG 图标与 `LICENSE`，`CTStudio.exe --ui-snapshot` 在 100% 与 150% DPI 下均通过全部视觉检查。
