#include <workbench/WorkbenchShell.h>
#include <workbench/Services.h>

#include <QAction>
#include <QApplication>
#include <QJsonObject>
#include <QLabel>
#include <QTextEdit>
#include <QWidget>

class NotesModule final : public workbench::IWorkbenchModule {
public:
    QString moduleId() const override { return QStringLiteral("notes"); }
    void registerWith(workbench::WorkbenchContext &context) override {
        context.addDocumentType({
            QStringLiteral("notes.text"),
            [](const QJsonObject &state, QWidget *parent) -> QWidget * {
                auto *editor = new QTextEdit(parent);
                editor->setPlainText(state.value(QStringLiteral("text")).toString());
                return editor;
            },
            [](QWidget *widget) {
                return QJsonObject{{QStringLiteral("text"),
                                    static_cast<QTextEdit *>(widget)->toPlainText()}};
            }});
        auto *action = new QAction(QStringLiteral("新建笔记"));
        QObject::connect(action, &QAction::triggered, action, [&context]() {
            static int sequence = 0;
            context.openDocument(QStringLiteral("notes.text"),
                                 QStringLiteral("note.%1").arg(++sequence),
                                 QStringLiteral("笔记 %1").arg(sequence));
        });
        context.addCommand(QStringLiteral("notes.new"), action,
                           QStringLiteral("文件"), QStringLiteral("笔记"));
        context.addPanel(QStringLiteral("notes.info"), QStringLiteral("信息"),
                         new QLabel(QStringLiteral("这是独立构建的 WorkbenchKit 应用")),
                         workbench::DockLocation::Right);
        context.addSettingsPage(QStringLiteral("notes.preferences"),
            QStringLiteral("笔记"), [](QWidget *parent) -> QWidget * {
                return new QLabel(QStringLiteral("笔记模块设置"), parent);
            });
    }
};

int main(int argc, char **argv) {
    workbench::WorkbenchShell::prepareHighDpi();
    QApplication app(argc, argv);
    workbench::ApplicationInfo info{QStringLiteral("example"),
                                    QStringLiteral("notes"),
                                    QStringLiteral("Workbench Notes"),
                                    QStringLiteral("1.0"),
                                    QStringLiteral("note")};
    workbench::WorkbenchShell shell(info);
    if (app.arguments().contains(QStringLiteral("--light")))
        shell.appearance().setThemeMode(workbench::ThemeMode::Light);
    if (app.arguments().contains(QStringLiteral("--dark")))
        shell.appearance().setThemeMode(workbench::ThemeMode::Dark);
    NotesModule notes;
    if (!shell.registerModule(notes)) return 2;
    if (app.arguments().contains(QStringLiteral("--smoke"))) {
        if (!shell.openDocument(QStringLiteral("notes.text"),
                                QStringLiteral("note.smoke"),
                                QStringLiteral("Smoke test"))) return 3;
        return shell.saveLayout() ? 0 : 4;
    }
    const int screenshotArg = app.arguments().indexOf(QStringLiteral("--screenshot"));
    if (screenshotArg >= 0 && screenshotArg + 1 < app.arguments().size()) {
        if (!shell.openDocument(QStringLiteral("notes.text"),
                                QStringLiteral("note.preview"),
                                QStringLiteral("预览笔记"))) return 5;
        shell.window()->show();
        app.processEvents();
        return shell.window()->grab().save(app.arguments().at(screenshotArg + 1))
            ? 0 : 6;
    }
    shell.window()->show();
    return app.exec();
}
