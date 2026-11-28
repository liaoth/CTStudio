#pragma once

#include <workbench/WorkbenchShell.h>

#include <QPointer>
#include <QKeySequence>

namespace ct {

class ImageWindow;
class DeviceStatusPanel;
class MotionStatusPanel;
class LogPanel;

class ImageModule final : public workbench::IWorkbenchModule {
public:
    explicit ImageModule(workbench::WorkbenchShell &shell);
    QString moduleId() const override;
    void registerWith(workbench::WorkbenchContext &context) override;
    bool registered() const { return registered_; }
    QString newImage();
    bool openFile(const QString &path);
    bool openSample(int index, QString *createdId = nullptr);
    ImageWindow *activeImage() const;
    void openDemoImages();
private:
    QString nextId();
    void closeOtherImages(const QString &keepId);
    bool registerAction(workbench::WorkbenchContext &context,
                        const QString &id, const QString &text,
                        const QString &icon, const QKeySequence &shortcut,
                        const workbench::CommandPlacement &placement,
                        const std::function<void()> &callback,
                        bool titleAction = false);
    workbench::WorkbenchShell &shell_;
    int nextSequence_ = 0;
    bool registered_ = true;
};

class DeviceModule final : public workbench::IWorkbenchModule {
public:
    explicit DeviceModule(workbench::WorkbenchShell &shell) : shell_(shell) {}
    QString moduleId() const override;
    void registerWith(workbench::WorkbenchContext &context) override;
    bool registered() const { return registered_; }
private:
    workbench::WorkbenchShell &shell_;
    bool registered_ = true;
    QPointer<DeviceStatusPanel> source_;
    QPointer<DeviceStatusPanel> detector_;
    QPointer<MotionStatusPanel> motion_;
};

class LogModule final : public workbench::IWorkbenchModule {
public:
    explicit LogModule(workbench::WorkbenchShell &shell) : shell_(shell) {}
    QString moduleId() const override;
    void registerWith(workbench::WorkbenchContext &context) override;
    bool registered() const { return registered_; }
private:
    workbench::WorkbenchShell &shell_;
    bool registered_ = true;
    QPointer<LogPanel> log_;
};

class SettingsModule final : public workbench::IWorkbenchModule {
public:
    explicit SettingsModule(workbench::WorkbenchShell &shell) : shell_(shell) {}
    QString moduleId() const override;
    void registerWith(workbench::WorkbenchContext &context) override;
    bool registered() const { return registered_; }
private:
    workbench::WorkbenchShell &shell_;
    bool registered_ = true;
};

} // namespace ct
