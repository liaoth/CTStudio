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

## Extending CTStudio Image Processing & Metrology

Within CTStudio itself (outside `WorkbenchKit`), image filters and metrology
tools are also registry-driven so new algorithms can be added without modifying
the core canvas or window shell:

- **Adding a denoising/processing algorithm**: implement `ct::proc::IImageFilterAlgorithm`
  (in `src/processing/ImageFilterFramework.h`), declare its `FilterParameterSpec`
  metadata, and register it in `ImageFilterRegistry::instance()` (`src/processing/DenoisingAlgorithms.cpp`).
  Ribbon commands, floating parameter dialogs, background execution, and
  per-window Undo/Redo (`ImageHistoryStack`) wire up automatically.
- **Adding a measurement tool**: implement `ct::proc::IMeasurementTool`
  (in `src/processing/MetrologyFramework.h`) and register it in
  `MeasurementToolRegistry::instance()`.
