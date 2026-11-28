#pragma once

#include <QString>
#include <QWidget>

namespace ct {

// Precision industrial frameless splash screen displayed while CTStudio
// initializes subsystems, modules, and saved workspace documents.
class SplashScreen final : public QWidget {
    Q_OBJECT
public:
    explicit SplashScreen(const QString &versionText, QWidget *parent = nullptr);

    void setProgress(int percent, const QString &stageText);
    void finish(QWidget *mainWindow, bool animate = true);

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    QString versionText_;
    QString stageText_;
    int progress_ = 0;
};

} // namespace ct
