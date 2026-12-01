# 公共接口登记

| 契约 | 真源 | 约束 |
| --- | --- | --- |
| 模块注册/文档工厂/命令放置 | include/workbench/WorkbenchContext.h、CommandRegistry.h | 稳定命令ID绑定同一个QAction；支持 `defaultShortcut`/`setShortcut`/`resetAllShortcuts`/`shortcutChanged` 自定义快捷键；`PanelPlacement` 支持 `floatingByDefault`/`visibleByDefault`；文档回调保存/恢复业务状态 |
| 应用身份/设置 | ApplicationInfo.h、SettingsStore.h、src/AppSettings.h | 应用与模块命名空间隔离；涵盖托盘最小化、默认无损 TIFF 导出、图像处理/测量/十字线外观及自定义 RAW/快捷键 JSON 持久化；默认值和旧键兼容须说明 |
| Shell/焦点/布局与关闭预审 | WorkbenchShell.h、DockFocusFrame.h | 双层ADS隔离；版本1 layout.json；恢复失败保留原状态；完整外框唯一绘制；支持统一状态栏分段状态徽标（`addStatusPill`/`setStatusFieldRich`/`setStatusFieldVisible`）、统一后台任务进度胶囊与取消（`beginTask`/`updateTask`/`finishTask`/`cancelTask`/`activeTaskCount`）、整窗文件拖拽（`setFileDropHandler`）及浮动默认可停靠面板（`showPanel`/`setPanelTitle`）；`closeDocument`、`closeDocuments`、`restoreLayout`、`resetToDefaultLayout` 采用异步回调签名，经 `setDocumentCloseGuard`/`requestClosePrecheck` 统一预审单标签、浮动容器、批量关闭、布局替换与退出（模板默认放行，框架不引入业务UI） |
| 设备与采集 | src/acquisition/DomainTypes.h、DeviceInterfaces.h及DeviceManager、AcquisitionService、AcquisitionRuntime | 厂商类型不泄漏业务；组合授权/任务身份/安全状态完整 |
| 4343HE公开库 | devices/varex4343he/include | Core与Qt适配分离，帧独立所有权、工作线程串行SDK |
| X-RAY WorX公开库 | devices/xrayworx/include | Core与Qt适配分离，COM工作线程与权限/维护/关束确认 |
| CPU图像处理管线 | src/imaging（`ct_image_pipeline`：`ImageBuffer.h`、`ImageDocument.h`、`ImageProcessingRuntime.h`、`LivePreviewPipeline.h`、`DisplayPreparationService.h`） | 严格无QWidget/无ADS/无厂商SDK；引用计数不可变像素缓冲与256 MiB上限空闲Scratch池（已接入统计、自动窗、LUT与非只读滤波隔离副本）；统一取消令牌/每文档唯一pending替换/版本校验/结构化异常屏障/≤10 Hz进度节流与异步收束；有界单流实时预览（1在途+1待处理输入与1槽合并UI输出邮箱，独立处理/显示映射/测量版本及非复用接收代次）；启动一次性设置OpenCV/ITK算子线程上限 `max(1, floor((H-2)/3))` |
| 图像与处理 | src/io（`ct_image_io`）、src/processing（`ct_image_processing`：ImageFilterFramework/CalibrationAlgorithms/FrequencyAndMultiImage/ItkAlgorithms/ProcessingPresetStore/MetrologyFramework） | 来源与显示像素区分，IO/处理/测量/预设均不依赖QWidget；已移除 `.ctimg` 专有格式，默认无损保存为 16-bit 无压缩 Baseline TIFF（`.tif`，含标准分辨率与 `ImageDescription` JSON 元数据，兼容第三方看图与回读校验）；`guessRawImageDimensions()` 支持从跳过文件头字节智能推断二进制/ASCII 自定义图像长宽；`CalibrationWorkspace::snapshot()` 零克隆共享不可变版本校准图；`IImageFilterAlgorithm::isInputReadOnly()` 与 `FilterExecutionContext::skipQImageCopy` 减少多步配方拷贝；`setItkGlobalThreadLimit` 统一线程上限；版本1预设JSON使用QSaveFile原子写盘并拒绝损坏JSON；预览软校准不篡改RunStore正式原始帧；ITK头文件隔离在`.cpp`内且缺失时明确返回Unavailable |
| UI呈现 | ThemeManager、IconManager、UiPrimitives | 数值来自design-tokens.json；组件规则见UI_DESIGN_SPEC |

具体签名以对应头文件为准。公共破坏性变更须同时更新模块指南、独立模板/consumer、持久化兼容说明与回归测试；不得只改主程序使安装包失效。
