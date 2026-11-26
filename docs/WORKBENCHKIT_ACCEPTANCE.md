# WorkbenchKit 迁移验收（2026-11-26）

## 产品结构

- `CTStudio` 由 `src/main.cpp` 创建 `workbench::WorkbenchShell`，按编译时顺序注册图像、设备、日志和设置模块。旧 `MainWindow` 已从产品源码移除。
- CT 图像组件、文件读取、像素探针和设备占位面板保留在 CT 专用静态库；`WorkbenchKit` 公开头文件不引用 CT 类型。
- 新布局写入应用隔离的 `layout.json`。旧 `workspace.json` 不删除也不自动迁移。新结构首次启动使用默认布局。
- `ImageWorkspaceManager` 仅保留在历史回归测试目标中，产品程序不链接它。

## 构建与独立使用

- MSVC Debug、Release 的 CTStudio、WorkbenchCore、WorkbenchWidgets 和三个测试程序均构建成功。
- 两种配置均通过 `cmake --install --component Workbench` 安装公共头文件、DLL、导入库、ADS 依赖、CMake 包和模板。
- 安装后的模板在独立构建目录中使用 `find_package(WorkbenchKit 1.0 CONFIG REQUIRED)` 构建；Debug、Release 的 `WorkbenchNotes --smoke` 均返回 0，无 CTStudio 源码路径依赖。
- Release 完整安装目录包含 21,847/21,847 个 Fluent SVG 和 `LICENSE`；安装版 `CTStudio.exe --ui-snapshot` 返回 0，12 项报告均通过。

## 自动与界面检查

| 检查 | 实际结果 |
| --- | --- |
| WorkbenchKitTest | 7 个测试通过 |
| CtMigrationTest | 10 个测试通过，覆盖模块、命令身份、四窗格均分、专注、布局与图像视图恢复、固定与浮动、面板和主题、错误反馈，标题栏与状态栏更新、布局失败回退、后台标签批量关闭、专注时打开图像和关闭系统通知后的错误提示 |
| ImageWorkspaceTest | 46 个历史兼容用例；其中剪贴板用例在当前桌面无法保留图像路径时跳过 |
| CTStudio `--ui-snapshot` | Debug 在 100% 和 150%、Release 在 100% 均返回 0；每次报告 12 项通过，覆盖五页、四图、专注、浮动、设置、浅色、深色及窄窗口 |
| 安装模板截图 | Release 深色 100%、Debug 浅色 150% 成功；浅色标题、页签和窗口按钮对比度已检查 |

Debug、Release 完整 CTest 均为 3/3 测试程序通过。每种配置包含 46 个历史兼容用例、7 个框架用例和 10 个 CT 迁移用例。本轮 Debug 通过 63 个用例，Release 通过 62 个，系统剪贴板用例在 Release 中跳过。

## 验收边界

46 个历史用例仍针对旧停靠管理器，作为行为兼容基线；迁移后真实 Shell 行为由 10 个 CT 集成用例和 7 个框架用例验证。自动截图检查了像素结果，但没有记录独立人工操作 100%／150% 全流程。设备后端仍未接入，面板展示只读占位状态。

## 标题栏与停靠外观回归

CTStudio 恢复独立快捷工具栏、应用标识、活动图像标题、居中搜索与等宽系统按钮；WorkbenchKit 常驻状态栏提供活动图像、窗口数、消息和产品信息。Fluent 实心／轮廓图钉与新增按钮由应用配置，ADS 基础样式和主题覆盖样式合并。Debug 100%／150% 的深浅主题与窄窗口截图已检查；Debug、Release 完整 CTest 均为 3/3 通过，重新安装的 Release CTStudio 截图报告 12/12 通过，安装后模板的 Debug、Release 启动检查也通过。
