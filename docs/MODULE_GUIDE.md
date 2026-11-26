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

Use globally unique command IDs and document type IDs. The `moduleId()` is
also the namespace for entries in `SettingsStore`; call
`context.settings().setValue(moduleId(), key, value)` for persistent settings.
Use a stable document instance ID for each open document. Keep arbitrary image
data and device state out of the shell layout JSON; the shell saves only what
your document `save` callback returns.

For a tool panel call `addPanel(id, title, widget, DockLocation::Right)`.
Use `PanelPlacement{DockLocation::Right, "group-id", width, height}` to place
related panels in one tab group and choose their initial extent. For Ribbon
commands, `CommandPlacement{page, group, CommandSize::Large, {}}` displays a
large command; `CommandSize::MenuOnly` plus a menu title places the same
`QAction` in a named menu. `addTitleAction(action)` adds an already registered
action to the quick-access strip without creating a second command.

Use `observeDocuments(lifetime, callback)` for open, close and activation
events. The QObject lifetime disconnects the observer automatically. The
shell handles split/focus/pin/float state and writes `layout.json`; document
callbacks should save only domain state such as image source and viewport.
The `create` callback can return null for invalid state, in which case
`openDocument` fails. For missing external files, show a readable error and
decide whether the application should keep an error placeholder.

For a settings tab call `addSettingsPage(id, title, factory)`. A module may
register multiple commands, panels, types and settings pages. Registration is
one-time per module ID. Check Boolean return values for duplicate IDs or
invalid registrations. No runtime DLL loading or ABI-stable plugin interface
is provided.
