# 统一设计语言验收记录

日期：2026-11-29。基于当前工作区，不覆盖既有未提交迁移和图像处理改动。设备运行使用模拟配置，未调用真实硬件。

## 改动范围

- JSON 令牌集中控制正文/辅助/标题字号、三档密度、圆角、表面与语义颜色。保留四主题映射，清除主题覆盖文件中的重复调色规则。
- 主按钮与品牌强调色分离；停止按钮采用明确文字、Fluent 图标、红色边界；禁用、键盘焦点及输入错误有独立样式。
- 标准布局、表格行高、面板标题、对话框和日志应用统一规则；滚动内容保留完整值可达性。
- 工具栏由 Qt 样式度量控制垂直留白，底部分隔线独立绘制一次；不通过移动按钮伪造居中。
- ADS 尊重内容最小宽度；初始面板尺寸按同一分隔器统一计算，修复文件浏览区占据半屏、图像区被压缩的问题。恢复/重新显示不重置合法分屏比例。
- Shell 系统按钮复用应用样式；同属深色的主题切换更新图标缓存。默认 SVG 渲染使用当前设备像素比。
- 日志语义色跟随主题；切换时保持阅读位置。无硬件命令、处理算法或采集状态机变更。

## 自动化检查

`CtVisualTest` 从2项扩展至5项。新增/扩展覆盖：

1. JSON必需颜色角色与四主题映射、QSS令牌替换。
2. 主按钮正常/悬停/按下文字对比度 ≥4.5；禁用主/次/停止按钮；焦点、按下、选中与错误控件实渲染。
3. 紧凑/均衡/舒适 ×100%/150%用户字号的控件高度、字体度量、表格行高和面板边距。
4. Dark→Cool Breeze图标刷新；既有迁移测试继续检查直接深浅切换缓存复用。
5. 实际 Shell 布局保存恢复后隐藏/重开面板的可用宽度；1280/1600窗口图像区宽度；工具栏上下留白误差≤1逻辑像素。

最终构建：Debug / Release均成功。Release完整CTest 5/5通过，共66个GoogleTest用例（10+17+25+9+5），总耗时52.84秒。

日志：`out/design-language/debug-build.log`、`release-build.log`、`ctest-debug.log`、`ctest-release.log`。Debug完整CTest同样5/5通过、66用例通过，总耗时173.62秒。

主按钮对比度复核（正常/悬停/按下）：深色 6.15/5.09/7.81，浅色 7.06/5.59/8.92，Cool Breeze 6.17/5.29/7.96，高对比度 14.37/15.83/10.28，均高于4.5。Markdown相对链接与代码围栏检查通过，`git diff --check`通过。

## 视觉证据

图片只保留在 `out/design-language/`，不提交生成图片。程序真实运行、抓取实际 Qt Widgets，未用设计稿代替。

| 场景 | 证据 |
| --- | --- |
| 最大化深色/浅色/Cool Breeze | `release-100/01-dark-workspace.png`、`02-light-workspace.png`、`03-coolbreeze-workspace.png` |
| 七页Ribbon | `release-100/page-*.png` |
| 1280×720、1600×1000逻辑区域 | `release-100/workspace-*.png` |
| 高对比度、150%用户字号 | `release-100/high-contrast.png`、`font-150.png`、`settings-font-150.png` |
| 射线源/探测器/运动/配方 | `release-100/panel.*.png` |
| 设置各页、RAW导入、保存、滤波 | `settings-*.png`、`raw-import.png`、`image-save.png`、`04-filter-dialog.png` |
| 四图与浮动 | `four-images.png`、`floating.png` |
| 控件状态 | `states-1.png`至`states-4.png` |
| 150% DPI | `release-150/`同名图片；通过`QT_SCALE_FACTOR=1.5`运行 |

已复查最大化、窄窗口、设置及局部面板：图像可见，设置底部操作可达；设备表单可滚动，运动实测角度完整显示；主按钮、停止、禁用和错误有明确差异。浅色画布仍为暗色。

## 边界与未验证项

- 150% DPI为同一显示器的Qt缩放测试；未改变用户Windows显示设置，未验收多显示器跨DPI拖动和实际系统DPI热切换。
- 程序截图不包含Windows原生标题栏非客户区；原生浮动窗框、系统菜单和文件选择对话框保留系统行为，未声称像素级验收。
- 已验证自动聚焦及现有命令快捷键回归；尚未逐一人工遍历所有菜单/自动隐藏浮层的完整Tab顺序和屏幕阅读器流程。
- 窄区内容使用滚动、菜单溢出和完整值提示；文件树长路径仍遵循原生省略规则。未改变运动单位或DR/CT参数含义。
- 混合未提交基线下不做整体提交，保持原有Git暂存区。仅本轮相对开工备份的差异位于`out/design-language/implementation.patch`与`changed-files.json`，后续可独立审查。

## 最终收尾

Debug：5/5 CTest、66用例通过（173.62秒）；Release：5/5 CTest、66用例通过（52.84秒）。最终Release的150% Qt DPI专项5/5通过。无测试跳过，环境与人工检查边界如上。


## 后续交互验收：键盘、菜单、自动隐藏（2026-11-29）

本次继续使用隔离设置、示例图像及无硬件命令的验收面板。新增`CtVisual.KeyboardMenusAndAutoHide`，通过真实Qt键盘/鼠标事件验证交互，而非只调用业务方法。

### 已修复

- ADS标签与侧栏标签可聚焦；图钉可用Space操作，并提供可访问名称。
- 普通、悬停、按下、选中、键盘焦点使用独立状态；选中/固定不覆盖悬停及按下。预留焦点边界，切换状态不改变标签尺寸。鼠标释放、隐藏和失去抓取清除按下状态。
- F6/Shift+F6切换文档与工具窗格；跨浮动窗口时先激活目标窗口、再排队聚焦，修复焦点留在浮动窗的问题。
- 方向键/Home/End切换组内标签，Enter/Space进入内容；Shift+F10及菜单键打开标签菜单。
- 自动隐藏标签可通过Tab到达；Enter/Space展开进入内容，Esc收起返回侧栏；恢复停靠保持控件可用。
- 自动隐藏标题栏覆盖ADS高优先级紫底规则，使用中性表面与主文字；标题按钮补齐焦点、悬停、按下反馈。
- 默认ADS菜单在CTStudio呈现层翻译为“浮动窗口/自动隐藏/恢复停靠/关闭”等，子菜单方位也本地化；框架不注入CT语言。
- 搜索执行同一个QAction后收起候选浮层。

### 验收证据

`out/interaction-acceptance/release-100/`：`keyboard-tabs-1..4.png`、`tab-normal-*`、`tab-hover-*`、`tab-pressed-*`、`keyboard-menu-*`、`autohide-open-*`、`autohide-menu-*`；1/2/3/4分别为浅色、深色、Cool Breeze、高对比度。150%Qt DPI对应`release-150/`。

自动检查覆盖：F6正反向、浮动窗返回、组内切换、图钉Space、标签按下清理与尺寸不变；自动隐藏Tab可达、Enter进入、内容Tab顺序、Esc返回、恢复停靠；键盘菜单Down/Right/Enter/Esc、禁用项跳过、子菜单执行一次、命令搜索候选关闭。

另使用Windows真实键盘输入，在最大化隔离窗口检查F6和Shift+F10；观察到标签焦点与默认停靠菜单。桌面截图用于观察，生成物不提交。自动事件截图复查确认浮出标题已去除紫底、中文菜单完整。

结果以本节最终测试记录为准。仍未覆盖：屏幕阅读器逐项朗读、多显示器跨DPI切换、Windows原生文件对话框所有键盘路径。此前关于停靠键盘/菜单/自动隐藏的未验证项由本节验收替代；不将这三项以外的环境验收宣称完成。


浅色150%截图追加修复：ADS基础QSS给自动隐藏标题按钮强制指定白色图标，导致浅色背景上的关闭/收起/恢复停靠不可辨。保留ADS基础几何，移除其硬编码icon属性，通过现有IconManager绑定Fluent SVG并响应主题刷新。复查`release-150/autohide-open-1.png`确认三个图标恢复深色线条，命中区与键盘焦点不变。

补充回归：自动隐藏面板中的子对话框按Esc仅关闭对话框、面板保持展开；全局导航过滤器绕过QDialog和Qt Popup，避免抢占菜单/下拉框键盘操作。


最终结果（当前工作区）：Debug完整CTest 5/5通过（163.77秒），Release完整CTest 5/5通过（50.89秒）。实际GoogleTest用例68项：框架10、迁移17、采集26、图像处理9、视觉/交互6；采集项包括并行开发已加入的测试，非沿用旧计数。150%Qt DPI交互专项通过，覆盖四主题及子对话框隔离。`git diff --check`通过。

最终日志：`out/interaction-acceptance/ctest-debug.log`、`ctest-release.log`、`keyboard-150.log`。原有暂存与其他设备改动保留；本轮8个文件的审查差异保存在`out/interaction-acceptance/implementation.patch`，未混合提交其他改动。


## 完整外围紫色边框专项（2026-11-29）

修复两类根因：一是相同窗格重复聚焦直接返回、切换内容后绘制层可能被遮住；二是Qt会向子控件广播WindowActivate，旧逻辑在每个子Dock上重新选区，最后可错误落到文件浏览面板。现在统一绘制层、补齐同区刷新、合并布局后更新并重置层级，仅处理顶层窗口激活。

去掉ADS标签focused独立紫色顶部线；键盘焦点虚线移至文字内侧，标签与内容连接处没有紫色线。绘制层透明穿透鼠标，分屏尺寸不变。浮动命令同时明确激活目标文档。

新增`CtVisual.UnifiedJointOutlineAcrossWorkspaceTransitions`：浅/深主题分别覆盖反复点击标签、画布、工具栏、浮动、重新停靠、直接ADS重排（拖放的布局路径）、分屏后点击、保存恢复后切换。主动降低并隐藏绘制层后点击画布，确认可恢复；对子Dock发送WindowActivate，确认不会抢占图像高亮。自动检查单一可见绘制层、正确区域、置顶叠放、左右外沿及接合处无描边。

图片在`out/focus-outline/release-100/`与`release-150/`，文件名`joint-1-*`（浅色）、`joint-2-*`（深色）；后缀包括tab-a/tab-b、canvas、toolbar、floating、redocked、ads-drop、child-window-activation、split、restored、restored-tab。本轮为真实Qt窗口及事件验收，未连接真实设备；未声称人工拖动所有罗盘位置或跨显示器DPI已验收。


本专项最终结果：Debug完整CTest 5/5通过（190.20秒），Release完整CTest 5/5通过（62.97秒），各69项GoogleTest通过（10+17+26+9+7）。150%Qt缩放专项通过（9.00秒），深浅主题重新停靠与恢复截图已复查。`git diff --check`通过。

日志：`out/focus-outline/ctest-debug.log`、`ctest-release.log`、`focus-150.log`。本轮相对实施前的7文件差异保存在`out/focus-outline/implementation.patch`，保留原有Git暂存及其他设备改动。
