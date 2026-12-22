#include "SettingsDialog.h"
#include "SettingsDialogInternal.h"
#include "AppSettings.h"
#include "acquisition/CaptureOutput.h"

#include <QComboBox>

#include <QDialogButtonBox>
#include <QFutureWatcher>
#include <QMessageBox>
#include <QPromise>
#include <QThreadPool>
#include <QTimer>
#include <array>

namespace ct {
namespace {
// Keep an offline share from exhausting the image-processing pool.
class DirectoryPool final : public QThreadPool {
public:
    DirectoryPool() { setMaxThreadCount(3); }
};

void runDirectoryJob(QObject *owner, std::function<bool()> job, std::function<void(bool)> done) {
    static DirectoryPool pool;
    auto *watcher = new QFutureWatcher<bool>(owner);
    QObject::connect(watcher, &QFutureWatcher<bool>::finished, owner,
                     [watcher, done = std::move(done)] {
        watcher->deleteLater();
        done(watcher->result());
    });
    QPromise<bool> promise;
    promise.start();
    watcher->setFuture(promise.future());
    pool.start([job = std::move(job), task = std::move(promise)]() mutable {
        bool available = false;
        try {
            available = job();
        } catch (...) {
            available = false;
        }
        task.addResult(available);
        task.finish();
    });
}
} // namespace

void SettingsDialog::bindDirectoryChecks(QDialogButtonBox *buttons) {
    saveButtons_ = buttons;
    connect(captureDirectory_, &QLineEdit::textChanged, this, &SettingsDialog::cancelDirectorySave);
    for (auto *format : {captureDr_, captureCt_})
        connect(format, &QComboBox::currentIndexChanged, this, &SettingsDialog::cancelDirectorySave);
    connect(this, &QDialog::finished, this, [this] { cancelDirectorySave(); });
    for (auto *edit : {imageDirectoryEdit_, exportDirectoryEdit_, calibrationDirectory_}) {
        auto *timer = new QTimer(edit);
        directoryTimers_.insert(edit, timer);
        timer->setSingleShot(true);
        timer->setInterval(180);
        connect(timer, &QTimer::timeout, this, [this, edit] { checkDirectory(edit, false); });
        connect(edit, &QLineEdit::textChanged, this, [this, edit, timer] {
            cancelDirectorySave();
            ++directoryVersions_[edit];
            timer->stop();
            settings_detail::setDirectoryValidity(edit, false);
            if (!edit->text().trimmed().isEmpty()) timer->start();
        });
    }
}

void SettingsDialog::checkDirectory(QLineEdit *edit, bool create, std::function<void(bool)> done) {
    directoryTimers_.value(edit)->stop();
    const auto version = ++directoryVersions_[edit];
    const auto path = edit->text().trimmed();
    runDirectoryJob(this, [path, create, probe = directoryProbe_] {
        if (create) return QDir().mkpath(path) && QDir(path).exists();
        return probe ? probe(path) : QDir(path).exists();
    }, [this, edit, version, done = std::move(done)](bool available) {
        if (directoryVersions_.value(edit) != version) return;
        settings_detail::setDirectoryValidity(edit, !available);
        if (done) done(available);
    });
}

void SettingsDialog::cancelDirectorySave() {
    if (!saving_) return;
    ++saveRequest_;
    saving_ = false;
    saveButtons_->button(QDialogButtonBox::Ok)->setEnabled(true);
    saveButtons_->button(QDialogButtonBox::Apply)->setEnabled(true);
}

void SettingsDialog::requestSave(bool closeAfter) {
    if (saving_) return;
    saving_ = true;
    closeAfterSave_ = closeAfter;
    saveButtons_->button(QDialogButtonBox::Ok)->setEnabled(false);
    saveButtons_->button(QDialogButtonBox::Apply)->setEnabled(false);
    checkNextDirectory(0, ++saveRequest_);
}

void SettingsDialog::checkNextDirectory(int index, quint64 request) {
    if (request != saveRequest_) return;
    const std::array fields{imageDirectoryEdit_, exportDirectoryEdit_, calibrationDirectory_};
    const std::array initial{initialImageDir_, initialExportDir_, initialCalibrationDir_};
    for (; index < int(fields.size()); ++index) {
        auto *edit = fields[index];
        const auto path = settings_detail::normalizeDirectoryPath(edit->text());
        if (path.isEmpty() || path == initial[index]) continue;
        checkDirectory(edit, false, [this, edit, index, request](bool available) {
            if (request != saveRequest_) return;
            if (available) checkNextDirectory(index + 1, request);
            else confirmMissingDirectory(edit, index, request, false);
        });
        return;
    }
    // Capture folders must be prepared successfully before committing any settings.
    const acq::CaptureOptions capture{captureDirectory_->text().trimmed(),
                                      captureDr_->currentData().toString(),
                                      captureCt_->currentData().toString()};
    const auto finish = [this, request](bool ready) {
        if (request != saveRequest_) return;
        cancelDirectorySave();
        if (!ready) {
            QMessageBox::warning(this, windowTitle(),
                QCoreApplication::translate("CtStudio", "Cannot create acquisition folders"));
            return;
        }
        if (saveToSettings() && closeAfterSave_) accept();
    };
    if (capture.root == AppSettings::instance().captureOptions().root) finish(true);
    else runDirectoryJob(this, [capture] { return capture.prepare(); }, finish);
}

void SettingsDialog::confirmMissingDirectory(QLineEdit *edit, int index, quint64 request,
                                             bool createFailed) {
    const QString path = edit->text().trimmed();
    auto *box = new QMessageBox(this);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setIcon(QMessageBox::Warning);
    box->setObjectName(createFailed ? QStringLiteral("SettingsCreateDirectoryFailedPrompt")
                                    : QStringLiteral("SettingsMissingDirectoryPrompt"));
    box->setWindowTitle(createFailed ? QCoreApplication::translate("CtStudio", "Cannot Create Directory")
                                     : QCoreApplication::translate("CtStudio", "Directory Unavailable"));
    box->setTextFormat(Qt::PlainText);
    box->setText((createFailed
        ? QCoreApplication::translate("CtStudio", "Could not create directory: %1\n\nSave the path anyway or cancel?")
        : QCoreApplication::translate("CtStudio", "Directory does not exist: %1\n\nChoose whether to create it now, save the path anyway, or cancel.")).arg(path));
    QPushButton *create = nullptr;
    if (!createFailed) {
        create = box->addButton(QCoreApplication::translate("CtStudio", "Create && Save"), QMessageBox::AcceptRole);
        create->setObjectName(QStringLiteral("SettingsDirCreateBtn"));
    }
    auto *keep = box->addButton(QCoreApplication::translate("CtStudio", "Save Path Anyway"), QMessageBox::ActionRole);
    keep->setObjectName(createFailed ? QStringLiteral("SettingsDirKeepAfterFailBtn")
                                    : QStringLiteral("SettingsDirKeepBtn"));
    auto *cancel = box->addButton(QMessageBox::Cancel);
    cancel->setText(QCoreApplication::translate("CtStudio", "Cancel"));
    box->setDefaultButton(cancel);
    connect(box, &QDialog::finished, this, [this, box, edit, index, request, create, keep] {
        if (request != saveRequest_) return;
        if (create && box->clickedButton() == create) {
            checkDirectory(edit, true, [this, edit, index, request](bool created) {
                if (request != saveRequest_) return;
                if (created) checkNextDirectory(index + 1, request);
                else confirmMissingDirectory(edit, index, request, true);
            });
        } else if (box->clickedButton() == keep) {
            checkNextDirectory(index + 1, request);
        } else {
            cancelDirectorySave();
            reveal(edit);
            edit->setFocus();
        }
    });
    box->open();
}
} // namespace ct
