# Writing a WorkbenchKit module

Create a class implementing `workbench::IWorkbenchModule` and register its
instance before showing the shell. Actions, widgets and callbacks installed
into the context must not capture a shorter-lived object.

```cpp
class NotesModule final : public workbench::IWorkbenchModule {
public:
    QString moduleId() const override { return "notes"; }
    void registerWith(workbench::WorkbenchContext &context) override {
        context.addDocumentType({
            "notes.text",
            [](const QJsonObject &state, QWidget *parent) -> QWidget * {
                auto *editor = new QTextEdit(parent);
                editor->setPlainText(state.value("text").toString());
                return editor;
            },
            [](QWidget *widget) -> QJsonObject {
                return {{"text", static_cast<QTextEdit *>(widget)->toPlainText()}};
            }});
        auto *newNote = new QAction("New note");
        QObject::connect(newNote, &QAction::triggered, newNote, [&context]() {
            context.openDocument("notes.text", QUuid::createUuid().toString(),
                                 "Note");
        });
        context.addCommand("notes.new", newNote, "File", "Documents");
    }
};
```

## Registration & Persistence Rules

- Use globally unique command IDs and document type IDs. The `moduleId()` is
  also the namespace for entries in `SettingsStore`; call
  `context.settings().setValue(moduleId(), key, value)` for persistent settings.
- Use a stable document instance ID for each open document. Keep arbitrary
  image data and device state out of the shell layout JSON; the shell saves
  only what your document `save` callback returns.
- For tool panels call `addPanel(id, title, widget, DockLocation::Left | Right | Top | Bottom)`
  or `PanelPlacement{location, "group-id", width, height}` to tab-group related
  panels and choose their initial extent. Every registered panel automatically
  receives ADS Auto-Hide pin support (`DockWidgetPinnable`).
- For Ribbon commands, `CommandPlacement{page, group, CommandSize::Large, {}}`
  displays a large command; `CommandSize::MenuOnly` plus a menu title places the
  same `QAction` in a named menu. `addTitleAction(action)` adds an already
  registered action to the quick-access strip without creating a second command.
- Use `observeDocuments(lifetime, callback)` for open, close and activation
  events. The QObject lifetime disconnects the observer automatically.
- For a settings tab call `addSettingsPage(id, title, factory)`. Registration
  is one-time per module ID. Check Boolean return values for duplicate IDs or
  invalid registrations. No runtime DLL loading or ABI-stable plugin interface
  is provided.

## Performance Best Practices for Modules

- **Never run synchronous disk I/O or full table rebuilds in high-frequency GUI timers**:
  adapt timer cadence between active streaming (e.g. 50 ms frame pull with
  decoupled 5 Hz telemetry) and idle state (400–500 ms), cache slow filesystem
  checks, and update labels/tables in-place with dirty checks (`if (text != next)`).
- **Clean up callbacks and timers in the module destructor**: explicitly stop
  any `QTimer` and clear cross-thread callbacks (e.g. `setStateChangedCallback({})`)
  before module teardown.

## Extending CTStudio Image Processing, Pipeline & Metrology

Within CTStudio itself (outside `WorkbenchKit`), image ownership, background scheduling,
filters, and metrology tools are cleanly layered:

- **Widget-free CPU pipeline (`ct_image_pipeline`, `src/imaging/`)**:
  - `ImageBuffer` & `ScratchBufferPool`: immutable reference-counted pixel owners supporting
    zero-copy external acquisition frame buffers (`wrapMono16Owner`) and a 256 MiB bounded idle scratch pool.
  - `ImageDocument`: owns raw/working `ImageBuffer`s, content version, measurements, pixel spacing,
    25-step deduplicated-memory undo history (`ImageHistoryStack`), and lossless working-file dirty state.
    `ImageCanvas` binds to `ImageDocument *` and retains only viewport/selection/presentation cache.
  - `ImageProcessingRuntime`: application-level multi-lane scheduler (`HeavyOffline` = 1,
    `InteractiveAnalysis` + `BackgroundBatch` = 1 with interactive priority and key coalescing,
    `FileIo` = 1 serial lossless save + read-back verification), independent `JobCancelToken`,
    structured OpenCV/ITK/OOM exception barrier, <= 10 Hz throttled progress, and non-blocking async shutdown.
  - `LivePreviewPipeline`: dedicated single serial worker thread per active stream with bounded
    1 in-flight + 1 latest pending slot (never cancels in-flight frames), immutable `CalibrationSnapshot`,
    auto-reset on boundary/config changes, and atomic same-frame `LivePresentedPacket` output.
  - `DisplayPreparationService`: off-UI coalesced display LUT mapping, interactive metrology drag
    recomputation, 256-bin histogram, 1D line profile, and 2D FFT spectrum preview.
- **Unsaved document close guard**: register a `workbench::DocumentCloseGuard` on
  `WorkbenchShell::setDocumentCloseGuard` to intercept tab close, floating container close,
  batch close, layout restore/reset, and application exit (`requestClosePrecheck`) asynchronously.
- **Adding a denoising/processing algorithm**: implement `ct::proc::IImageFilterAlgorithm`
  (in `src/processing/ImageFilterFramework.h`), override `isInputReadOnly()` to `true` only when
  verified not to mutate the input `cv::Mat`, honor `FilterExecutionContext::skipQImageCopy` for
  multi-step Mat pipelines, declare its `ParameterDescriptor` metadata, and register it in
  `ImageFilterRegistry::instance()`. Ribbon commands, floating parameter dialogs, background
  execution, live-stream freeze-to-snapshot forking, and per-window Undo/Redo wire up automatically.
- **Adding a measurement tool**: implement `ct::proc::IMeasurementToolDescriptor`
  (in `src/processing/MetrologyFramework.h`) and register it in
  `MeasurementToolRegistry::instance()`.


## 功能区和设置更新（2026-12-12）

模块先注册命令与稳定 pageId，组合完成后由宿主通过 movePage 调整流程顺序。每个页面与分组只绑定一个 setGroupOption 动作。动作应归属窗口，使用可访问名称并仅打开设置或配置面板，不得直接触发设备动作。
