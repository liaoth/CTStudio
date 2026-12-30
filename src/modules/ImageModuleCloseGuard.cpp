#include "CtModules.h"
#include "modules/ModuleHelpers.h"

#include "imaging/ImageDocument.h"
#include "ui/dialogs/HelicalReconStudio.h"
#include "ui/dialogs/UnsavedDocumentsDialog.h"
#include "ui/windows/ImageWindow.h"

#include <QAction>
#include <QCoreApplication>
#include <QMessageBox>
#include <QPointer>
#include <QSet>
#include <QSignalBlocker>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace ct {

bool ImageModule::hasDirtyDocuments() const {
    for (const auto &docId : shell_.documentIds()) {
        if (auto *win = dynamic_cast<ImageWindow *>(shell_.documentWidget(docId))) {
            if (win->isDirty()) return true;
        }
    }
    return false;
}

std::vector<ImageModule::DocumentExitSnapshotToken> ImageModule::captureDocumentExitSnapshotTokens() const {
    std::vector<DocumentExitSnapshotToken> tokens;
    const auto ids = shell_.documentIds();
    tokens.reserve(static_cast<std::size_t>(ids.size()));
    for (const auto &docId : ids) {
        if (auto *win = dynamic_cast<ImageWindow *>(shell_.documentWidget(docId))) {
            DocumentExitSnapshotToken t;
            t.documentId = docId;
            t.instanceId = win->documentInstanceId();
            t.contentVersion = win->contentVersion();
            if (win->document()) {
                t.workingBufferId = win->document()->workingBuffer().bufferId();
            }
            t.dirty = win->isDirty();
            t.liveStream = win->isLiveStream();
            tokens.push_back(std::move(t));
        }
    }
    return tokens;
}

void ImageModule::requestApplicationExitPrecheck(std::function<void(bool proceed)> finish) {
    shell_.requestClosePrecheck(
        shell_.documentIds(),
        workbench::DocumentCloseReason::ApplicationExit,
        std::move(finish));
}

void ImageModule::discardTransientMemoryDocumentsForExit() {
    QStringList transientIds;
    for (const auto &docId : shell_.documentIds()) {
        if (auto *win = dynamic_cast<ImageWindow *>(shell_.documentWidget(docId))) {
            if (win->sourceKind() == ImageWindow::SourceKind::Memory ||
                win->sourceKind() == ImageWindow::SourceKind::LiveStream) {
                transientIds.append(docId);
            }
        }
    }
    if (transientIds.isEmpty()) return;
    auto prevGuard = onUnsavedPromptOverride;
    shell_.setDocumentCloseGuard({});
    shell_.closeDocuments(transientIds, workbench::DocumentCloseReason::ApplicationExit);
    shell_.setDocumentCloseGuard([this](const workbench::DocumentCloseRequest &req,
                                        std::function<void(bool)> finish) {
        runDocumentCloseGuard(req, std::move(finish));
    });
    onUnsavedPromptOverride = std::move(prevGuard);
}

QString ImageModule::unsavedPromptSummaryForReason(workbench::DocumentCloseReason reason) {
    switch (reason) {
    case workbench::DocumentCloseReason::ApplicationExit:
        return QCoreApplication::translate(
            "CtStudio",
            "The following images have unsaved edits. Canceling or save failure aborts closing the application only; "
            "hardware safety stop already initiated will continue and equipment will not auto-resume.");
    case workbench::DocumentCloseReason::ReplaceLayout:
        return QCoreApplication::translate(
            "CtStudio",
            "Restoring the layout will replace currently open image windows. Canceling or save failure will keep current windows.");
    case workbench::DocumentCloseReason::ResetLayout:
        return QCoreApplication::translate(
            "CtStudio",
            "Restoring default layout will close current image windows. Canceling or save failure will abort reset.");
    case workbench::DocumentCloseReason::FloatingWindow:
        return QCoreApplication::translate(
            "CtStudio",
            "The floating window contains unsaved image edits. Saving always writes working pixels and never overwrites source files.");
    case workbench::DocumentCloseReason::BatchDocuments:
        return QCoreApplication::translate(
            "CtStudio",
            "Checked images will be saved losslessly in order and verified before closing; any cancel or failure aborts closing (already saved files are kept).");
    case workbench::DocumentCloseReason::SingleDocument:
    default:
        return QCoreApplication::translate(
            "CtStudio",
            "Current image has unsaved pixel edits. Saving always writes working pixels and never overwrites source files.");
    }
}

void ImageModule::runDocumentCloseGuard(const workbench::DocumentCloseRequest &request,
                                        std::function<void(bool proceed)> finish) {
    struct TargetSnapshot {
        QString documentId;
        QPointer<ImageWindow> window;
        std::uint64_t instanceId = 0;
        std::uint64_t initialContentVersion = 0;
        std::uint64_t initialWorkingBufferId = 0;
        bool initiallyLiveStream = false;
        bool initiallyDirty = false;
        bool selectedForSave = false;
        bool authorizedDiscard = false;
        bool savedVerified = false;
        std::uint64_t postSaveContentVersion = 0;
        std::uint64_t postSaveWorkingBufferId = 0;
    };

    const bool workspaceWideClose =
        (request.reason == workbench::DocumentCloseReason::ApplicationExit ||
         request.reason == workbench::DocumentCloseReason::ReplaceLayout ||
         request.reason == workbench::DocumentCloseReason::ResetLayout);

    // Protect active CT Reconstruction Studio tasks when closing its dock tab or exiting the app.
    for (const auto &docId : request.documentIds) {
        QWidget *docWidget = shell_.documentWidget(docId);
        if (!docWidget || !isHelicalReconStudioBusy(docWidget)) continue;
        if (!confirmCloseHelicalReconStudio(docWidget, shell_.window())) {
            if (finish) finish(false);
            return;
        }
        stopHelicalReconStudioActiveWork(docWidget);
    }

    auto targets = std::make_shared<std::vector<TargetSnapshot>>();
    auto trackedIds = std::make_shared<QSet<QString>>();
    std::vector<UnsavedDocumentEntry> entries;
    for (const auto &docId : request.documentIds) {
        auto *win = dynamic_cast<ImageWindow *>(shell_.documentWidget(docId));
        if (!win || !win->document()) continue;
        win->cancelRunningFilter();

        TargetSnapshot snap;
        snap.documentId = docId;
        snap.window = win;
        snap.instanceId = win->documentInstanceId();
        snap.initialContentVersion = win->contentVersion();
        snap.initialWorkingBufferId = win->document()->workingBuffer().bufferId();
        snap.initiallyLiveStream = win->isLiveStream();
        snap.initiallyDirty = win->isDirty();
        targets->push_back(snap);
        trackedIds->insert(docId);

        if (snap.initiallyDirty) {
            UnsavedDocumentEntry e;
            e.documentId = docId;
            e.displayName = win->rawTitle();
            e.sourceKindText = (win->sourceKind() == ImageWindow::SourceKind::Memory)
                                   ? QCoreApplication::translate("CtStudio", "In-memory Result / Snapshot")
                                   : QCoreApplication::translate("CtStudio", "Modified Working Image");
            e.detailText = QStringLiteral("%1 × %2 · %3")
                               .arg(win->canvas() ? win->canvas()->imageSize().width() : 0)
                               .arg(win->canvas() ? win->canvas()->imageSize().height() : 0)
                               .arg(win->canvas() ? win->canvas()->formatDescription() : QString());
            e.selectedForSave = true;
            entries.push_back(std::move(e));
        }
    }
    if (entries.empty()) {
        if (finish) finish(true);
        return;
    }

    QString ctxTitle;
    switch (request.reason) {
    case workbench::DocumentCloseReason::ApplicationExit:
        ctxTitle = QCoreApplication::translate("CtStudio", "Save Unsaved Images Before Exit");
        break;
    case workbench::DocumentCloseReason::ReplaceLayout:
        ctxTitle = QCoreApplication::translate("CtStudio", "Save Unsaved Images Before Restoring Layout");
        break;
    case workbench::DocumentCloseReason::ResetLayout:
        ctxTitle = QCoreApplication::translate("CtStudio", "Save Unsaved Images Before Resetting Layout");
        break;
    case workbench::DocumentCloseReason::FloatingWindow:
        ctxTitle = QCoreApplication::translate("CtStudio", "Save Changes Before Closing Floating Window");
        break;
    case workbench::DocumentCloseReason::BatchDocuments:
        ctxTitle = QCoreApplication::translate("CtStudio", "Save Changes Before Batch Closing Images");
        break;
    case workbench::DocumentCloseReason::SingleDocument:
    default:
        ctxTitle = QCoreApplication::translate("CtStudio", "Save Changes Before Closing Image");
        break;
    }
    const QString ctxSummary = unsavedPromptSummaryForReason(request.reason);

    UnsavedPromptResult promptRes;
    if (onUnsavedPromptOverride) {
        promptRes = onUnsavedPromptOverride(entries, request.reason);
    } else {
        UnsavedDocumentsDialog dlg(entries, ctxTitle, ctxSummary, shell_.window());
        dlg.exec();
        promptRes = dlg.result();
    }

    auto hasUnseenNewDirtyDocument = [this, workspaceWideClose, trackedIds]() -> bool {
        if (!workspaceWideClose) return false;
        for (const auto &docId : shell_.documentIds()) {
            if (trackedIds->contains(docId)) continue;
            if (auto *w = dynamic_cast<ImageWindow *>(shell_.documentWidget(docId));
                w && w->isDirty()) {
                return true;
            }
        }
        return false;
    };

    auto verifyNoTargetChangedSinceInitial = [this, targets, hasUnseenNewDirtyDocument]() -> bool {
        if (hasUnseenNewDirtyDocument()) return false;
        for (const auto &t : *targets) {
            auto *cur = dynamic_cast<ImageWindow *>(shell_.documentWidget(t.documentId));
            if (cur != t.window.data()) return false;
            if (!cur || !cur->document()) continue;
            if (cur->documentInstanceId() != t.instanceId) return false;
            if (t.initiallyLiveStream && !t.initiallyDirty) {
                if (!cur->isLiveStream() || cur->isDirty()) return false;
                continue;
            }
            if (cur->isLiveStream()) return false;
            if (cur->contentVersion() != t.initialContentVersion ||
                cur->document()->workingBuffer().bufferId() != t.initialWorkingBufferId) {
                return false;
            }
            if (!t.initiallyDirty && cur->isDirty()) return false;
        }
        return true;
    };

    if (promptRes.action == UnsavedPromptAction::Cancel) {
        if (finish) finish(false);
        return;
    }
    if (!verifyNoTargetChangedSinceInitial()) {
        detail::reportModuleStatus(
            shell_, QCoreApplication::translate("CtStudio", "Image content changed during pre-close check; close aborted to preserve latest edits"), true);
        if (finish) finish(false);
        return;
    }
    if (promptRes.action == UnsavedPromptAction::DiscardAll) {
        if (finish) finish(true);
        return;
    }

    auto saveQueue = std::make_shared<std::vector<std::size_t>>();
    for (std::size_t i = 0; i < targets->size(); ++i) {
        auto &t = (*targets)[i];
        if (!t.initiallyDirty) continue;
        if (promptRes.selectedIdsToSave.contains(t.documentId)) {
            t.selectedForSave = true;
            saveQueue->push_back(i);
        } else {
            t.authorizedDiscard = true;
        }
    }

    auto verifyAllTargetsSafeToClose = [this, targets, hasUnseenNewDirtyDocument]() -> bool {
        if (hasUnseenNewDirtyDocument()) return false;
        for (const auto &t : *targets) {
            auto *cur = dynamic_cast<ImageWindow *>(shell_.documentWidget(t.documentId));
            if (cur != t.window.data()) return false;
            if (!cur || !cur->document()) continue;
            if (cur->documentInstanceId() != t.instanceId) return false;
            if (t.initiallyLiveStream && !t.initiallyDirty) {
                if (!cur->isLiveStream() || cur->isDirty()) return false;
                continue;
            }
            if (cur->isLiveStream()) return false;
            const std::uint64_t curVer = cur->contentVersion();
            const std::uint64_t curBuf = cur->document()->workingBuffer().bufferId();
            if (t.selectedForSave) {
                if (!t.savedVerified || cur->isDirty() ||
                    curVer != t.postSaveContentVersion ||
                    curBuf != t.postSaveWorkingBufferId) {
                    return false;
                }
            } else if (t.authorizedDiscard) {
                if (curVer != t.initialContentVersion ||
                    curBuf != t.initialWorkingBufferId) {
                    return false;
                }
            } else {
                if (cur->isDirty() ||
                    curVer != t.initialContentVersion ||
                    curBuf != t.initialWorkingBufferId) {
                    return false;
                }
            }
        }
        return true;
    };

    auto stepFn = std::make_shared<std::function<void(std::size_t)>>();
    auto finishCb = std::make_shared<std::function<void(bool)>>(std::move(finish));
    auto completeGuard = [stepFn, finishCb](bool proceed) {
        auto keepFn = std::move(*stepFn);
        *stepFn = nullptr;
        auto cb = std::move(*finishCb);
        *finishCb = nullptr;
        if (cb) cb(proceed);
    };
    *stepFn = [this, targets, saveQueue, verifyAllTargetsSafeToClose, stepFn, completeGuard](std::size_t idx) {
        if (idx >= saveQueue->size()) {
            if (!verifyAllTargetsSafeToClose()) {
                detail::reportModuleStatus(
                    shell_,
                    QCoreApplication::translate("CtStudio", "Image modified again before close; close aborted to preserve latest pixels (saved files are kept)"),
                    true);
                completeGuard(false);
                return;
            }
            completeGuard(true);
            return;
        }
        const std::size_t targetIdx = (*saveQueue)[idx];
        auto &target = (*targets)[targetIdx];
        auto win = target.window;
        if (!win || !win->document()) {
            detail::reportModuleStatus(shell_, QCoreApplication::translate("CtStudio", "Target image window state changed; close aborted"), true);
            completeGuard(false);
            return;
        }
        if (win->documentInstanceId() != target.instanceId ||
            win->contentVersion() != target.initialContentVersion ||
            win->document()->workingBuffer().bufferId() != target.initialWorkingBufferId) {
            detail::reportModuleStatus(
                shell_, QCoreApplication::translate("CtStudio", "Image changed while waiting to save; close aborted to preserve latest edits"), true);
            completeGuard(false);
            return;
        }

        const std::uint64_t expectedVer = target.initialContentVersion;
        const std::uint64_t expectedBufId = target.initialWorkingBufferId;
        const std::uint64_t expectedInstId = target.instanceId;

        auto afterSave = [this, targets, targetIdx, expectedVer, expectedBufId, expectedInstId,
                          idx, stepFn, completeGuard](bool saved, bool canceled, const QString &err) {
            if (canceled) {
                detail::reportModuleStatus(
                    shell_, QCoreApplication::translate("CtStudio", "Save canceled; close aborted (previously saved files are kept)"));
                completeGuard(false);
                return;
            }
            if (!saved) {
                const QString msg = err.isEmpty() ? QCoreApplication::translate("CtStudio", "Lossless save or read-back verification failed") : err;
                detail::reportModuleStatus(
                    shell_, QCoreApplication::translate("CtStudio", "Save failed, close aborted: %1").arg(msg), true);
                if (!onUnsavedPromptOverride && !onSaveDocumentOverride) {
                    QMessageBox::warning(shell_.window(), QCoreApplication::translate("CtStudio", "Save Image Failed"), msg);
                }
                completeGuard(false);
                return;
            }
            auto &t = (*targets)[targetIdx];
            if (t.window && t.window->document()) {
                const bool stillExactSavedVersion =
                    t.window->documentInstanceId() == expectedInstId &&
                    t.window->contentVersion() == expectedVer &&
                    t.window->document()->workingBuffer().bufferId() == expectedBufId &&
                    !t.window->isDirty();
                if (!stillExactSavedVersion) {
                    detail::reportModuleStatus(
                        shell_,
                        QCoreApplication::translate("CtStudio", "New edits occurred during save; close aborted to preserve latest pixels (older saved version on disk is kept)"),
                        true);
                    completeGuard(false);
                    return;
                }
                t.savedVerified = true;
                t.postSaveContentVersion = t.window->contentVersion();
                t.postSaveWorkingBufferId = t.window->document()->workingBuffer().bufferId();
            } else {
                t.savedVerified = true;
            }
            if (*stepFn) (*stepFn)(idx + 1);
            else completeGuard(false);
        };
        if (onSaveDocumentOverride) {
            onSaveDocumentOverride(win.data(), std::move(afterSave));
        } else {
            win->saveWorkingInteractiveAsync(std::move(afterSave));
        }
    };
    (*stepFn)(0);
}

void ImageModule::closeOtherImages(const QString &keepId) {
    if (!shell_.documentWidget(keepId)) return;
    QStringList targets;
    for (const auto &id : shell_.documentIds()) {
        if (id != keepId && !shell_.isDocumentPinned(id)) targets.append(id);
    }
    if (!targets.isEmpty()) {
        shell_.closeDocuments(targets, workbench::DocumentCloseReason::BatchDocuments);
    }
}

void ImageModule::openReconStudio() {
    const QString docId = QStringLiteral("recon.studio");
    const QString docTitle = QCoreApplication::translate("CtStudio", "CT Reconstruction");
    if (!shell_.documentWidget(docId)) {
        shell_.openDocument(QStringLiteral("ct.recon_studio"), docId, docTitle,
                            {{QStringLiteral("id"), docId}});
    } else {
        shell_.activateDocument(docId);
        if (QWidget *w = shell_.documentWidget(docId)) {
            if (QWidget *win = w->window(); win && win != shell_.window()) {
                win->show();
                win->raise();
                win->activateWindow();
            }
        }
    }
}

void ImageModule::registerReconStudioAndWorkspaceExtras(workbench::WorkbenchContext &context) {
    registered_ &= context.addDocumentType({
        QStringLiteral("ct.recon_studio"),
        [this](const QJsonObject &, QWidget *parent) -> QWidget * {
            return createHelicalReconStudioWidget(parent, makeBatchTaskHooks());
        },
        [](QWidget *) { return QJsonObject{}; },
        {},
        [](QWidget *) { return false; }
    });

    const QString pWorkspace = QCoreApplication::translate("CtStudio", "Workspace");
    const QString grpLayout = QCoreApplication::translate("CtStudio", "Layouts");
    const QString idWorkspace = QString::fromLatin1(pages::kWorkspace);
    ribbonCollapseAction_ = registerAction(
        context,
        QStringLiteral("ct.workspace.ribbon_collapse"),
        QCoreApplication::translate("CtStudio", "Collapse Ribbon"),
        QStringLiteral("chevron_down"),
        {},
        {pWorkspace, grpLayout, workbench::CommandSize::Small, {}, idWorkspace},
        [this]() {
            if (ribbonCollapseAction_) {
                shell_.setRibbonCollapsed(ribbonCollapseAction_->isChecked());
            } else {
                shell_.setRibbonCollapsed(!shell_.isRibbonCollapsed());
            }
        });
    if (ribbonCollapseAction_) {
        ribbonCollapseAction_->setCheckable(true);
        ribbonCollapseAction_->setChecked(shell_.isRibbonCollapsed());
        ribbonCollapseAction_->setToolTip(
            QCoreApplication::translate("CtStudio", "Collapse or expand the Ribbon command bar (Ctrl+F1)"));
        QObject::connect(&shell_, &workbench::WorkbenchShell::ribbonCollapsedChanged,
                         shell_.window(), [this](bool collapsed) {
                             if (!ribbonCollapseAction_) return;
                             const QSignalBlocker b(ribbonCollapseAction_);
                             ribbonCollapseAction_->setChecked(collapsed);
                         });
    }
}

} // namespace ct
