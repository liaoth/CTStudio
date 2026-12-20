#pragma once

// In-application user manual viewer. The manual itself is a Chinese HTML
// resource (:/ct/manual/ctstudio_user_manual_zh_CN.html) embedded into the
// executable; this dialog only provides navigation, search and theme-aware
// rendering. UI source strings use the CtStudio translation context.

#include <QDialog>
#include <QString>

class QLabel;
class QLineEdit;
class QListWidget;
class QTextBrowser;

namespace ct {

class UserManualDialog final : public QDialog {
    Q_OBJECT
public:
    explicit UserManualDialog(QWidget *parent = nullptr);

    // Opens (or raises) a non-modal, self-deleting manual window owned by
    // parent. Used by the Ribbon settings-page command.
    static void showManual(QWidget *parent);

private:
    void buildUi();
    void reloadDocument(bool keepPosition);
    void buildChapters();
    void jumpToAnchor(const QString &anchor);
    void findNext();
    QString themedHtml(QString *error) const;

    QListWidget *nav_ = nullptr;
    QTextBrowser *browser_ = nullptr;
    QLineEdit *search_ = nullptr;
    QLabel *status_ = nullptr;
    QString loadedHtml_;
    bool sizesInitialized_ = false;
};

} // namespace ct
