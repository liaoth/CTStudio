# CTStudio 界面样式规范（Visual Studio 2026 Fluent UI）

CTStudio 界面以 **Visual Studio 2026 Fluent UI** 为设计基准，摒弃高饱和霓虹渐变与多余装饰，强调克制的层次对比、统一的控件几何尺寸与清晰的交互状态反馈。所有新界面必须复用 `theme::tokens()`、`theme::visualPalette()` 与 `theme::metrics()`，由 [Theme.cpp](../src/Theme.cpp) 与 `WorkbenchShell` 统一驱动。字号与密度取自 `AppSettings`，尺寸均为 Qt 逻辑像素。

## 四套官方主题语义令牌

| 语义令牌 | 深色（VS 2026 Dark） | 浅色（VS 2026 Light） | Cool Breeze | 高对比度（High Contrast） | 用途 |
| --- | --- | --- | --- | --- | --- |
| `shellBg` | `#181818` | `#F3F3F3` | `#1A1F26` | `#000000` | 主窗体、标题栏、状态栏、停靠容器底色 |
| `panelBg` | `#1F1F1F` | `#FFFFFF` | `#212730` | `#0A0A0A` | 工具面板、属性表单、设置页与悬浮对话框背景 |
| `canvasBg` | `#141414` | `#202020` | `#14171C` | `#000000` | CT 灰度图像暗场视口（浅色模式亦保持护眼暗场） |
| `surfaceSubtle` | `#252526` | `#F8F8F8` | `#272E38` | `#141414` | 分组卡片、输入框底层、表头与次级区块 |
| `controlBg` | `#2B2B2B` | `#FFFFFF` | `#2D3542` | `#000000` | 按钮、下拉框、数值框默认填充 |
| `controlHover` | `#343434` | `#F5F5F5` | `#36404F` | `#1F1F1F` | 悬停态背景 |
| `controlPressed` | `#232323` | `#EAEAEA` | `#252C36` | `#2B2B2B` | 按下态背景 |
| `controlDisabled` | `#222222` | `#F5F5F5` | `#242932` | `#000000` | 禁用态背景 |
| `borderDefault` | `#3D3D3D` | `#E1DFDD` | `#3A4352` | `#1AEBFF` | 1px 标准控件与卡片边界 |
| `borderStrong` | `#525252` | `#C8C6C4` | `#4F5B6E` | `#FFFFFF` | 悬停/聚焦强化边界 |
| `borderSubtle` | `#2C2C2C` | `#EDECEA` | `#2E3643` | `#1AEBFF` | 内部分割线与表格细线 |
| `textPrimary` | `#F0F0F0` | `#1F1F1F` | `#EDF2F7` | `#FFFFFF` | 主正文与读数 |
| `textSecondary` | `#A6A6A6` | `#616161` | `#9CA8B8` | `#E0E0E0` | 辅助说明与次级标签 |
| `textDisabled` | `#666666` | `#A19F9D` | `#5C6675` | `#808080` | 禁用态文字 |
| `accent` | `#9184EE` | `#5649B0` | `#4CA3E8` | `#1AEBFF` | 焦点框、选中态、主按钮填充与连体轮廓 |
| `accentHover` | `#A397F2` | `#6658C4` | `#64B2EE` | `#66F3FF` | 主按钮悬停 |
| `accentPressed` | `#7D6FDF` | `#473B99` | `#3A8FD4` | `#00C8DB` | 主按钮按下 |
| `selectionBg` | `#312D4B` | `#ECEAF8` | `#24384D` | `#003A40` | 列表/树/表格选中高亮 |
| `ok` / `warn` / `danger` | `#4EC9B0` / `#CCA700` / `#F14C4C` | `#107C10` / `#9D5D00` / `#C42B1C` | `#4EC9B0` / `#CCA700` / `#F14C4C` | `#3FF23F` / `#FFD600` / `#FF5555` | 设备联锁、饱和警告与故障状态语义 |

## 统一字体、几何尺寸与圆角规范

- **字体栈**：界面正文统一 `Segoe UI`（中文回退 `Microsoft YaHei UI`），默认 9pt（随 `fontScale` 等比缩放）；数值读数、测量标注气泡与日志区域采用等宽 `Cascadia Mono`。
- **控件高度与密度**：均衡密度下按钮、输入框、下拉框、SpinBox 统一基准高度 `28px`（紧凑 `24px`、舒适 `32px`）；最小宽度和左右内边距统一由 `Theme.cpp` 的 `substituteTokens()` 集中注入，禁止各面板零散硬编码。
- **圆角体系**：基础控件（按钮/输入/菜单项）`4px`；卡片/面板容器 `6px`；停靠区与对话框 `8px`；状态徽标按胶囊圆角处理。
- **状态显性化**：`hover`、`pressed`、`checked`、`focus`、`disabled` 五种状态必须同时通过背景色与 1px 边框色明显区分；禁用态文字与控件同步降对比度。

## 关键界面组件规范

- **七页 Ribbon 与主窗体**：默认启动最大化；七页为 `文件 / 图像 / 图像处理 / 测量工具 / 工作区 / 设备 / 设置`，通栏连贯背景配合 1px 组间竖线，启用 `DisableTabTextEliding` 防止中文标签截断。
- **全停靠自动隐藏（Auto-Hide）**：所有外层停靠面板均启用 `DockWidgetPinnable`，点击标题栏图钉可收折至左右底侧边栏，悬停或点击侧边栏标签即可滑出，最大化保留中央 CT 图像视口。
- **按需悬浮工具对话框**：滤波参数设置、寻边与物理标定设置、测量结果列表等不常驻左侧停靠栏，仅在用户触发功能时以无模态悬浮窗弹出，且与当前活动图像窗口自动联动同步。
- **连体焦点轮廓（`DockFocusFrame`）**：在内外两层 ADS 之间绘制唯一 1px `accent` 连体轮廓；内部缓存几何签名与 `QPainterPath`，几何未变化时不重建 `QPainterPathStroker` 也不调用 Win32 `setMask()`，确保零闪烁与低开销。
- **极简启动窗口（`SplashScreen`）**：采用纯自绘 1px 边框与无框窗口（不提前调用 `winId()` 或 `DwmSetWindowAttribute`，避免 Windows 11 空心边框），主窗口首次完成布局并显示后自动隐藏释放。
- **原生系统文件对话框**：打开/保存图像统一使用系统原生 Windows 文件对话框并支持多选；左侧 `FileExplorerPanel` 提供系统目录树与单/双击直开。
