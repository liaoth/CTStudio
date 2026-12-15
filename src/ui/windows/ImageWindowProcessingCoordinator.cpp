#include "ui/windows/ImageWindow.h"

#include "AppSettings.h"
#include "ui/theme/IconManager.h"
#include "Logging.h"
#include "NotificationManager.h"
#include "ui/dialogs/RawImportDialog.h"
#include "ui/dialogs/UnsavedDocumentsDialog.h"
#include "TestImages.h"
#include "ui/theme/ThemeManager.h"
#include "io/CtImageCodec.h"
#include "processing/CvQtBridge.h"

#include <QAction>
#include <QColorDialog>
#include <QCoreApplication>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QGridLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QImageWriter>
#include <QJsonValue>
#include <QLabel>
#include <QMenu>
#include <QMessageBox>
#include <QMetaObject>
#include <QPointer>
#include <QResizeEvent>
#include <QSaveFile>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSizePolicy>
#include <QSpinBox>
#include <QStandardPaths>
#include <QStyle>
#include <QProxyStyle>
#include <QStyleFactory>
#include <QToolBar>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <limits>

namespace ct {

ImageWindow::ScopedTaskHandle ImageWindow::registerScopedTask(
    const QString &title, int initialPercent, std::function<void()> onCancel) {
    ScopedTaskHandle h;
    if (!onTaskBegin) {
        h.update = [](int, const QString &) {};
        h.finishOnce = []() {};
        return h;
    }
    const quint64 tid = onTaskBegin(title, initialPercent, std::move(onCancel));
    if (tid == 0) {
        h.update = [](int, const QString &) {};
        h.finishOnce = []() {};
        return h;
    }
    auto doneFlag = std::make_shared<std::atomic<bool>>(false);
    auto updateCb = onTaskUpdate;
    auto finishCb = onTaskFinish;
    QPointer<ImageWindow> selfGuard(this);

    h.id = tid;
    h.update = [doneFlag, updateCb, tid](int pct, const QString &detail) {
        if (doneFlag->load()) return;
        if (updateCb) updateCb(tid, pct, detail);
    };
    h.finishOnce = [doneFlag, finishCb, tid, selfGuard]() {
        if (doneFlag->exchange(true)) return;
        if (finishCb) finishCb(tid);
        if (selfGuard) {
            auto &vec = selfGuard->activeProgressTasks_;
            vec.erase(std::remove_if(vec.begin(), vec.end(),
                                     [tid](const ActiveProgressTask &t) { return t.taskId == tid; }),
                      vec.end());
        }
    };
    activeProgressTasks_.push_back({tid, h.finishOnce});
    return h;
}

void ImageWindow::finishAllScopedTasks() {
    auto pending = std::move(activeProgressTasks_);
    activeProgressTasks_.clear();
    for (auto &t : pending) {
        if (t.finishOnce) t.finishOnce();
    }
}

bool ImageWindow::isFilterRunning() const {
    return document_ && imaging::ImageProcessingRuntime::instance().isDocumentBusy(document_->instanceId());
}

void ImageWindow::cancelRunningFilter() {
    activeJobId_ = 0;
    if (document_) {
        imaging::ImageProcessingRuntime::instance().cancelDocumentJobs(document_->instanceId());
    }
}

ImageWindow *ImageWindow::resolveOfflineMutationTarget() {
    if (!isLiveStream()) return this;
    if (onFreezeLiveSnapshotRequested) {
        return onFreezeLiveSnapshotRequested(this);
    }
    return nullptr;
}

void ImageWindow::commitFilterResultUndoable(const proc::FilterExecutionResult &res, int validBits) {
    if (!document_ || !res.ok) return;
    imaging::ImageBuffer outBuf;
    if (!res.outputMat.empty()) {
        const int outBits = (res.outputMat.depth() == CV_32F) ? 32
                            : (res.outputMat.depth() == CV_8U || res.outputMat.depth() == CV_8S) ? 8
                            : validBits;
        outBuf = imaging::ImageBuffer::fromCvMatCopy(
            res.outputMat, outBits, imaging::IntensitySemantics::NormalizedLinear);
    } else if (!res.outputImage.isNull()) {
        outBuf = imaging::ImageBuffer::fromQImage(
            res.outputImage, validBits, imaging::IntensitySemantics::NormalizedLinear);
    }
    if (outBuf.isNull()) return;
    outBuf = outBuf.withNativeMetadata(document_->rawBuffer().native.get());
    document_->commitWorkingBufferUndoable(std::move(outBuf), res.algorithmName, res.summary, true);
}

void ImageWindow::clearFilterPreview() {
    if (!filterPreviewJob_.valid() && (!canvas_ || !canvas_->hasFilterPreview())) return;
    ++filterPreviewGeneration_;
    filterPreviewJob_.cancelToken.cancel();
    if (filterPreviewJob_.valid() && document_) {
        imaging::ImageProcessingRuntime::instance().cancelCoalescedKey(
            QStringLiteral("filter-preview:%1").arg(document_->instanceId()));
    }
    filterPreviewJob_ = {};
    if (canvas_) canvas_->setFilterPreviewBuffer({});
}

bool ImageWindow::requestFilterPreview(
    const QString &algorithmId, const proc::FilterParameterMap &params,
    bool applyOnRaw,
    std::function<void(const proc::FilterExecutionResult &)> onFinished) {
    clearFilterPreview();
    if (!document_ || !document_->hasImage() || isLiveStream()) return false;
    const auto algo = proc::ImageFilterRegistry::instance().find(algorithmId);
    if (!algo || algo->isTemporalMultiFrame()) return false;
    const auto input = applyOnRaw ? document_->rawBuffer() : document_->workingBuffer();
    if (input.isNull()) return false;
    const auto generation = filterPreviewGeneration_;
    const auto version = document_->contentVersion();
    const auto epoch = document_->sourceEpoch();
    const int validBits = input.validBits();
    QPointer<ImageWindow> guard(this);
    imaging::JobSubmission sub;
    sub.lane = imaging::JobLane::InteractiveAnalysis;
    sub.documentId = id_;
    sub.documentInstanceId = document_->instanceId();
    sub.inputContentVersion = version;
    sub.coalesceKey = QStringLiteral("filter-preview:%1").arg(document_->instanceId());
    sub.inputBuffer = input;
    sub.receiver = this;
    sub.work = [algo, input, params](const imaging::JobExecutionContext &ctx,
                                    imaging::JobOutcome &out) {
        if (ctx.isCanceled()) { out.canceled = true; return; }
        cv::Mat src;
        if (input.format() == imaging::PixelFormat::Gray8 ||
            input.format() == imaging::PixelFormat::Gray16 ||
            input.format() == imaging::PixelFormat::Float32) {
            src = algo->isInputReadOnly() ? input.readOnlyMatView() : input.cloneToCvMat();
        } else {
            input.analysisMat().convertTo(src, CV_32FC1);
        }
        auto result = std::make_shared<proc::FilterExecutionResult>(
            algo->execute(src, params, ctx.toFilterContext(true)));
        out.ok = result->ok && !result->canceled && !ctx.isCanceled();
        out.canceled = result->canceled || ctx.isCanceled();
        out.errorMessage = result->errorMessage;
        out.payload = std::move(result);
    };
    sub.onCompleted = [guard, generation, version, epoch, validBits,
                       onFinished = std::move(onFinished)](const imaging::JobOutcome &out) {
        if (!guard || generation != guard->filterPreviewGeneration_ ||
            guard->document_->contentVersion() != version ||
            guard->document_->sourceEpoch() != epoch || guard->isLiveStream()) return;
        guard->filterPreviewJob_ = {};
        proc::FilterExecutionResult result;
        if (out.payload) result = *std::static_pointer_cast<proc::FilterExecutionResult>(out.payload);
        result.ok = out.ok && !out.canceled && result.ok;
        result.canceled = out.canceled;
        if (result.errorMessage.isEmpty()) result.errorMessage = out.errorMessage;
        if (result.ok) {
            const int outBits = (!result.outputMat.empty() && result.outputMat.depth() == CV_32F) ? 32 : validBits;
            auto buffer = !result.outputMat.empty()
                ? imaging::ImageBuffer::fromCvMatCopy(result.outputMat, outBits,
                                                     imaging::IntensitySemantics::NormalizedLinear)
                : imaging::ImageBuffer::fromQImage(result.outputImage, validBits,
                                                  imaging::IntensitySemantics::NormalizedLinear);
            if (buffer.isNull()) result.ok = false;
            else {
                buffer = buffer.withNativeMetadata(guard->document_->rawBuffer().native.get());
                guard->canvas_->setFilterPreviewBuffer(std::move(buffer));
            }
        }
        if (onFinished) onFinished(result);
    };
    filterPreviewJob_ = imaging::ImageProcessingRuntime::instance().submit(std::move(sub));
    return filterPreviewJob_.valid();
}

bool ImageWindow::applyFilterAsync(
    const QString &algorithmId,
    const proc::FilterParameterMap &params,
    bool applyOnRaw,
    std::function<void(int)> onProgress,
    std::function<void(const proc::FilterExecutionResult &)> onFinished) {
    if (!document_ || !document_->hasImage()) return false;
    if (isLiveStream()) {
        ImageWindow *target = resolveOfflineMutationTarget();
        if (!target || target == this) return false;
        return target->applyFilterAsync(algorithmId, params, applyOnRaw,
                                        std::move(onProgress), std::move(onFinished));
    }
    auto algo = proc::ImageFilterRegistry::instance().find(algorithmId);
    if (!algo) return false;

    const auto inputBuf = applyOnRaw ? document_->rawBuffer() : document_->workingBuffer();
    if (inputBuf.isNull()) return false;

    const std::uint64_t expectedVer = document_->contentVersion();
    const int validBits = inputBuf.validBits();
    QPointer<ImageWindow> selfGuard(this);
    auto handleBox = std::make_shared<imaging::JobHandle>();
    const auto scoped = registerScopedTask(
        algo->displayName(), 5,
        [handleBox, selfGuard]() {
            if (handleBox->valid()) {
                handleBox->cancelToken.cancel();
                if (handleBox->documentInstanceId != 0) {
                    imaging::ImageProcessingRuntime::instance().cancelDocumentJobs(
                        handleBox->documentInstanceId);
                }
            }
            if (selfGuard) {
                selfGuard->cancelRunningFilter();
            }
        });

    imaging::JobSubmission sub;
    sub.lane = imaging::JobLane::HeavyOffline;
    sub.documentId = id_;
    sub.documentInstanceId = document_->instanceId();
    sub.inputContentVersion = expectedVer;
    sub.inputBuffer = inputBuf;
    sub.receiver = this;
    sub.onProgress = [scopedUpdate = scoped.update, onProgress = std::move(onProgress)](int pct) {
        if (scopedUpdate) scopedUpdate(pct, QString());
        if (onProgress) onProgress(pct);
    };
    sub.work = [algo, inputBuf, params](const imaging::JobExecutionContext &ctx,
                                        imaging::JobOutcome &out) {
        imaging::ScratchBufferPool::Lease scratchLease;
        cv::Mat srcMat;
        if (inputBuf.format() == imaging::PixelFormat::Gray8 ||
            inputBuf.format() == imaging::PixelFormat::Gray16 ||
            inputBuf.format() == imaging::PixelFormat::Float32) {
            if (algo->isInputReadOnly()) {
                srcMat = inputBuf.readOnlyMatView();
            } else {
                scratchLease = imaging::ScratchBufferPool::instance().acquire(
                    inputBuf.height(), inputBuf.width(), inputBuf.cvType());
                if (!scratchLease.mat().empty()) {
                    inputBuf.readOnlyMatView().copyTo(scratchLease.mat());
                    srcMat = scratchLease.mat();
                } else {
                    srcMat = inputBuf.cloneToCvMat();
                }
            }
        } else {
            inputBuf.analysisMat().convertTo(srcMat, CV_32FC1);
        }
        const auto fctx = ctx.toFilterContext(/*skipQImageCopy=*/true);
        auto res = std::make_shared<proc::FilterExecutionResult>(algo->execute(srcMat, params, fctx));
        if (ctx.isCanceled() || res->canceled) {
            res->ok = false;
            res->canceled = true;
            out.ok = false;
            out.canceled = true;
            out.errorKind = imaging::JobErrorKind::Canceled;
            out.errorMessage = res->errorMessage.isEmpty()
                                   ? QCoreApplication::translate("CtStudio", "Operation canceled")
                                   : res->errorMessage;
            return;
        }
        out.ok = res->ok;
        out.errorMessage = res->errorMessage;
        out.payload = std::move(res);
    };
    sub.onCompleted = [selfGuard, algorithmId, expectedVer, validBits,
                       finishOnce = scoped.finishOnce,
                       onFinished = std::move(onFinished)](const imaging::JobOutcome &out) {
        if (finishOnce) finishOnce();
        if (!selfGuard || !selfGuard->document_) return;
        const bool isCurrent = (selfGuard->activeJobId_ == out.jobId);
        if (isCurrent) selfGuard->activeJobId_ = 0;

        proc::FilterExecutionResult finalRes;
        if (out.payload) {
            finalRes = *std::static_pointer_cast<proc::FilterExecutionResult>(out.payload);
        } else {
            finalRes.algorithmId = algorithmId;
            finalRes.ok = false;
            finalRes.canceled = out.canceled;
            finalRes.errorMessage = out.errorMessage;
        }

        const bool validCommit = out.ok && !out.canceled && isCurrent &&
                                 selfGuard->document_->contentVersion() == expectedVer &&
                                 finalRes.ok && !finalRes.canceled;
        if (validCommit) {
            selfGuard->commitFilterResultUndoable(finalRes, validBits);
        } else {
            finalRes.ok = false;
            if (out.canceled || !isCurrent || selfGuard->document_->contentVersion() != expectedVer) {
                finalRes.canceled = true;
                if (finalRes.errorMessage.isEmpty()) {
                    finalRes.errorMessage = QCoreApplication::translate("CtStudio", "Operation canceled or image content changed");
                }
            }
        }
        if (onFinished) onFinished(finalRes);
    };

    const auto handle = imaging::ImageProcessingRuntime::instance().submit(std::move(sub));
    *handleBox = handle;
    if (!handle.valid()) {
        if (scoped.finishOnce) scoped.finishOnce();
        return false;
    }
    activeJobId_ = handle.jobId;
    return true;
}

bool ImageWindow::applyMultiFrameRecursiveStackAsync(
    std::vector<cv::Mat> frames,
    const proc::TemporalRecursiveFilter::Options &opts,
    std::function<void(int)> onProgress,
    std::function<void(const proc::FilterExecutionResult &)> onFinished) {
    if (!document_ || frames.empty()) return false;
    if (isLiveStream()) {
        ImageWindow *target = resolveOfflineMutationTarget();
        if (!target || target == this) return false;
        return target->applyMultiFrameRecursiveStackAsync(std::move(frames), opts,
                                                          std::move(onProgress), std::move(onFinished));
    }

    const std::uint64_t expectedVer = document_->contentVersion();
    const int validBits = document_->hasImage() ? document_->validBits() : 16;
    QPointer<ImageWindow> selfGuard(this);
    auto handleBox = std::make_shared<imaging::JobHandle>();
    const auto scoped = registerScopedTask(
        QCoreApplication::translate("CtStudio", "Multi-frame Recursive Filter"), 5,
        [handleBox, selfGuard]() {
            if (handleBox->valid()) {
                handleBox->cancelToken.cancel();
                if (handleBox->documentInstanceId != 0) {
                    imaging::ImageProcessingRuntime::instance().cancelDocumentJobs(
                        handleBox->documentInstanceId);
                }
            }
            if (selfGuard) {
                selfGuard->cancelRunningFilter();
            }
        });

    imaging::JobSubmission sub;
    sub.lane = imaging::JobLane::HeavyOffline;
    sub.documentId = id_;
    sub.documentInstanceId = document_->instanceId();
    sub.inputContentVersion = expectedVer;
    sub.receiver = this;
    sub.onProgress = [scopedUpdate = scoped.update, onProgress = std::move(onProgress)](int pct) {
        if (scopedUpdate) scopedUpdate(pct, QString());
        if (onProgress) onProgress(pct);
    };
    sub.work = [frames = std::move(frames), opts](const imaging::JobExecutionContext &ctx,
                                                  imaging::JobOutcome &out) {
        const auto fctx = ctx.toFilterContext(/*skipQImageCopy=*/true);
        auto res = std::make_shared<proc::FilterExecutionResult>(
            proc::TemporalRecursiveFilter::processStack(frames, opts, fctx));
        if (ctx.isCanceled() || res->canceled) {
            res->ok = false;
            res->canceled = true;
            out.ok = false;
            out.canceled = true;
            out.errorKind = imaging::JobErrorKind::Canceled;
            out.errorMessage = res->errorMessage.isEmpty()
                                   ? QCoreApplication::translate("CtStudio", "Operation canceled")
                                   : res->errorMessage;
            return;
        }
        out.ok = res->ok;
        out.errorMessage = res->errorMessage;
        out.payload = std::move(res);
    };
    sub.onCompleted = [selfGuard, expectedVer, validBits,
                       finishOnce = scoped.finishOnce,
                       onFinished = std::move(onFinished)](const imaging::JobOutcome &out) {
        if (finishOnce) finishOnce();
        if (!selfGuard || !selfGuard->document_) return;
        const bool isCurrent = (selfGuard->activeJobId_ == out.jobId);
        if (isCurrent) selfGuard->activeJobId_ = 0;

        proc::FilterExecutionResult finalRes;
        if (out.payload) {
            finalRes = *std::static_pointer_cast<proc::FilterExecutionResult>(out.payload);
        } else {
            finalRes.ok = false;
            finalRes.canceled = out.canceled;
            finalRes.errorMessage = out.errorMessage;
        }

        const bool validCommit = out.ok && !out.canceled && isCurrent &&
                                 selfGuard->document_->contentVersion() == expectedVer &&
                                 finalRes.ok && !finalRes.canceled;
        if (validCommit) {
            if (!selfGuard->hasImage()) {
                auto buf = !finalRes.outputMat.empty()
                               ? imaging::ImageBuffer::fromCvMatCopy(finalRes.outputMat, validBits)
                               : imaging::ImageBuffer::fromQImage(finalRes.outputImage, validBits);
                selfGuard->openInMemoryBuffer(std::move(buf), QCoreApplication::translate("CtStudio", "Multi-frame Recursive Result"));
            } else {
                selfGuard->commitFilterResultUndoable(finalRes, validBits);
            }
        } else {
            finalRes.ok = false;
            if (out.canceled || !isCurrent || selfGuard->document_->contentVersion() != expectedVer) {
                finalRes.canceled = true;
            }
        }
        if (onFinished) onFinished(finalRes);
    };

    const auto handle = imaging::ImageProcessingRuntime::instance().submit(std::move(sub));
    *handleBox = handle;
    if (!handle.valid()) {
        if (scoped.finishOnce) scoped.finishOnce();
        return false;
    }
    activeJobId_ = handle.jobId;
    return true;
}

bool ImageWindow::applyCustomTaskAsync(
    std::function<proc::FilterExecutionResult(const cv::Mat &, const proc::FilterExecutionContext &)> task,
    bool applyOnRaw,
    std::function<void(int)> onProgress,
    std::function<void(const proc::FilterExecutionResult &)> onFinished,
    const QString &taskTitle) {
    if (!document_ || !document_->hasImage() || !task) return false;
    if (isLiveStream()) {
        ImageWindow *target = resolveOfflineMutationTarget();
        if (!target || target == this) return false;
        return target->applyCustomTaskAsync(std::move(task), applyOnRaw,
                                            std::move(onProgress), std::move(onFinished),
                                            taskTitle);
    }

    const auto inputBuf = applyOnRaw ? document_->rawBuffer() : document_->workingBuffer();
    if (inputBuf.isNull()) return false;

    const std::uint64_t expectedVer = document_->contentVersion();
    const int validBits = inputBuf.validBits();
    QPointer<ImageWindow> selfGuard(this);
    auto handleBox = std::make_shared<imaging::JobHandle>();
    const auto scoped = registerScopedTask(
        taskTitle.isEmpty() ? QCoreApplication::translate("CtStudio", "Image Processing") : taskTitle, 5,
        [handleBox, selfGuard]() {
            if (handleBox->valid()) {
                handleBox->cancelToken.cancel();
                if (handleBox->documentInstanceId != 0) {
                    imaging::ImageProcessingRuntime::instance().cancelDocumentJobs(
                        handleBox->documentInstanceId);
                }
            }
            if (selfGuard) {
                selfGuard->cancelRunningFilter();
            }
        });

    imaging::JobSubmission sub;
    sub.lane = imaging::JobLane::HeavyOffline;
    sub.documentId = id_;
    sub.documentInstanceId = document_->instanceId();
    sub.inputContentVersion = expectedVer;
    sub.inputBuffer = inputBuf;
    sub.receiver = this;
    sub.onProgress = [scopedUpdate = scoped.update, onProgress = std::move(onProgress)](int pct) {
        if (scopedUpdate) scopedUpdate(pct, QString());
        if (onProgress) onProgress(pct);
    };
    sub.work = [task = std::move(task), inputBuf](const imaging::JobExecutionContext &ctx,
                                                  imaging::JobOutcome &out) {
        // Unaudited custom tasks receive an isolated pooled scratch copy on boundary
        imaging::ScratchBufferPool::Lease scratchLease =
            imaging::ScratchBufferPool::instance().acquire(
                inputBuf.height(), inputBuf.width(), inputBuf.cvType());
        cv::Mat srcMat;
        if (!scratchLease.mat().empty()) {
            inputBuf.readOnlyMatView().copyTo(scratchLease.mat());
            srcMat = scratchLease.mat();
        } else {
            srcMat = inputBuf.cloneToCvMat();
        }
        const auto fctx = ctx.toFilterContext(/*skipQImageCopy=*/true);
        auto res = std::make_shared<proc::FilterExecutionResult>(task(srcMat, fctx));
        if (ctx.isCanceled() || res->canceled) {
            res->ok = false;
            res->canceled = true;
            out.ok = false;
            out.canceled = true;
            out.errorKind = imaging::JobErrorKind::Canceled;
            out.errorMessage = res->errorMessage.isEmpty()
                                   ? QCoreApplication::translate("CtStudio", "Operation canceled")
                                   : res->errorMessage;
            return;
        }
        out.ok = res->ok;
        out.errorMessage = res->errorMessage;
        out.payload = std::move(res);
    };
    sub.onCompleted = [selfGuard, expectedVer, validBits,
                       finishOnce = scoped.finishOnce,
                       onFinished = std::move(onFinished)](const imaging::JobOutcome &out) {
        if (finishOnce) finishOnce();
        if (!selfGuard || !selfGuard->document_) return;
        const bool isCurrent = (selfGuard->activeJobId_ == out.jobId);
        if (isCurrent) selfGuard->activeJobId_ = 0;

        proc::FilterExecutionResult finalRes;
        if (out.payload) {
            finalRes = *std::static_pointer_cast<proc::FilterExecutionResult>(out.payload);
        } else {
            finalRes.ok = false;
            finalRes.canceled = out.canceled;
            finalRes.errorMessage = out.errorMessage;
        }

        const bool validCommit = out.ok && !out.canceled && isCurrent &&
                                 selfGuard->document_->contentVersion() == expectedVer &&
                                 finalRes.ok && !finalRes.canceled;
        if (validCommit) {
            selfGuard->commitFilterResultUndoable(finalRes, validBits);
        } else {
            finalRes.ok = false;
            if (out.canceled || !isCurrent || selfGuard->document_->contentVersion() != expectedVer) {
                finalRes.canceled = true;
                if (finalRes.errorMessage.isEmpty()) {
                    finalRes.errorMessage = QCoreApplication::translate("CtStudio", "Operation canceled or image content changed");
                }
            }
        }
        if (onFinished) onFinished(finalRes);
    };

    const auto handle = imaging::ImageProcessingRuntime::instance().submit(std::move(sub));
    *handleBox = handle;
    if (!handle.valid()) {
        if (scoped.finishOnce) scoped.finishOnce();
        return false;
    }
    activeJobId_ = handle.jobId;
    return true;
}

bool ImageWindow::applyRecipeAsync(
    const proc::ProcessingRecipePreset &recipe,
    bool applyOnRaw,
    std::function<void(int)> onProgress,
    std::function<void(const proc::RecipeExecutionResult &)> onFinished) {
    if (!document_ || !document_->hasImage()) return false;
    if (isLiveStream()) {
        ImageWindow *target = resolveOfflineMutationTarget();
        if (!target || target == this) return false;
        return target->applyRecipeAsync(recipe, applyOnRaw,
                                        std::move(onProgress), std::move(onFinished));
    }

    const auto inputBuf = applyOnRaw ? document_->rawBuffer() : document_->workingBuffer();
    if (inputBuf.isNull()) return false;

    const std::uint64_t expectedVer = document_->contentVersion();
    const int validBits = inputBuf.validBits();
    QPointer<ImageWindow> selfGuard(this);
    auto handleBox = std::make_shared<imaging::JobHandle>();
    const auto scoped = registerScopedTask(
        QCoreApplication::translate("CtStudio", "Recipe: %1").arg(recipe.name), 5,
        [handleBox, selfGuard]() {
            if (handleBox->valid()) {
                handleBox->cancelToken.cancel();
                if (handleBox->documentInstanceId != 0) {
                    imaging::ImageProcessingRuntime::instance().cancelDocumentJobs(
                        handleBox->documentInstanceId);
                }
            }
            if (selfGuard) {
                selfGuard->cancelRunningFilter();
            }
        });

    imaging::JobSubmission sub;
    sub.lane = imaging::JobLane::HeavyOffline;
    sub.documentId = id_;
    sub.documentInstanceId = document_->instanceId();
    sub.inputContentVersion = expectedVer;
    sub.inputBuffer = inputBuf;
    sub.receiver = this;
    sub.onProgress = [scopedUpdate = scoped.update, onProgress = std::move(onProgress)](int pct) {
        if (scopedUpdate) scopedUpdate(pct, QString());
        if (onProgress) onProgress(pct);
    };
    sub.work = [recipe, inputBuf](const imaging::JobExecutionContext &ctx,
                                  imaging::JobOutcome &out) {
        // executeRecipe handles read-only vs copy-boundary isolation per step
        const cv::Mat srcMat = inputBuf.readOnlyMatView();
        const auto fctx = ctx.toFilterContext(/*skipQImageCopy=*/true);
        auto res = std::make_shared<proc::RecipeExecutionResult>(
            proc::ProcessingPresetStore::executeRecipe(srcMat, recipe, fctx));
        if (ctx.isCanceled() || res->canceled) {
            res->ok = false;
            res->canceled = true;
            out.ok = false;
            out.canceled = true;
            out.errorKind = imaging::JobErrorKind::Canceled;
            out.errorMessage = res->errorMessage.isEmpty()
                                   ? QCoreApplication::translate("CtStudio", "Operation canceled")
                                   : res->errorMessage;
            return;
        }
        out.ok = res->ok;
        out.errorMessage = res->errorMessage;
        out.payload = std::move(res);
    };
    sub.onCompleted = [selfGuard, recipeName = recipe.name, expectedVer, validBits,
                       finishOnce = scoped.finishOnce,
                       onFinished = std::move(onFinished)](const imaging::JobOutcome &out) {
        if (finishOnce) finishOnce();
        if (!selfGuard || !selfGuard->document_) return;
        const bool isCurrent = (selfGuard->activeJobId_ == out.jobId);
        if (isCurrent) selfGuard->activeJobId_ = 0;

        proc::RecipeExecutionResult finalRes;
        if (out.payload) {
            finalRes = *std::static_pointer_cast<proc::RecipeExecutionResult>(out.payload);
        } else {
            finalRes.recipeName = recipeName;
            finalRes.ok = false;
            finalRes.canceled = out.canceled;
            finalRes.errorMessage = out.errorMessage;
        }

        const bool validCommit = out.ok && !out.canceled && isCurrent &&
                                 selfGuard->document_->contentVersion() == expectedVer &&
                                 finalRes.ok && !finalRes.canceled;
        if (validCommit) {
            if (finalRes.stepsExecuted > 0) {
                imaging::ImageBuffer outBuf;
                if (!finalRes.outputMat.empty()) {
                    outBuf = imaging::ImageBuffer::fromCvMatCopy(
                        finalRes.outputMat, validBits, imaging::IntensitySemantics::NormalizedLinear);
                } else if (!finalRes.outputImage.isNull()) {
                    outBuf = imaging::ImageBuffer::fromQImage(
                        finalRes.outputImage, validBits, imaging::IntensitySemantics::NormalizedLinear);
                }
                if (!outBuf.isNull()) {
                    selfGuard->commitExternalBufferUndoable(
                        std::move(outBuf),
                        QCoreApplication::translate("CtStudio", "Recipe: %1").arg(finalRes.recipeName),
                        finalRes.summary);
                }
            }
            if (finalRes.display.applyDisplay && selfGuard->canvas_) {
                if (finalRes.display.autoWindowLevel) {
                    selfGuard->canvas_->autoWindowLevel(
                        finalRes.display.lowPercentile, finalRes.display.highPercentile);
                    auto st = selfGuard->canvas_->viewState();
                    selfGuard->canvas_->applyWindowLevel(
                        st.center, st.width, finalRes.display.gamma, finalRes.display.invert);
                } else {
                    selfGuard->canvas_->applyWindowLevel(
                        finalRes.display.windowCenter, finalRes.display.windowWidth,
                        finalRes.display.gamma, finalRes.display.invert);
                }
                if (selfGuard->invert_) {
                    const QSignalBlocker block(selfGuard->invert_);
                    selfGuard->invert_->setChecked(finalRes.display.invert);
                }
            }
        } else {
            finalRes.ok = false;
            if (out.canceled || !isCurrent || selfGuard->document_->contentVersion() != expectedVer) {
                finalRes.canceled = true;
                if (finalRes.errorMessage.isEmpty()) {
                    finalRes.errorMessage = QCoreApplication::translate("CtStudio", "Operation canceled or image content changed");
                }
            }
        }
        if (onFinished) onFinished(finalRes);
    };

    const auto handle = imaging::ImageProcessingRuntime::instance().submit(std::move(sub));
    *handleBox = handle;
    if (!handle.valid()) {
        if (scoped.finishOnce) scoped.finishOnce();
        return false;
    }
    activeJobId_ = handle.jobId;
    return true;
}

void ImageWindow::commitExternalResultUndoable(const QImage &outputImage,
                                               const QString &commandTitle,
                                               const QString &summaryLabel) {
    if (!document_ || outputImage.isNull()) return;
    if (isLiveStream()) {
        if (ImageWindow *target = resolveOfflineMutationTarget(); target && target != this) {
            target->commitExternalResultUndoable(outputImage, commandTitle, summaryLabel);
        }
        return;
    }
    auto buf = imaging::ImageBuffer::fromQImage(
        outputImage, document_->validBits(), imaging::IntensitySemantics::NormalizedLinear);
    commitExternalBufferUndoable(std::move(buf), commandTitle, summaryLabel);
}

void ImageWindow::commitExternalBufferUndoable(imaging::ImageBuffer outputBuffer,
                                               const QString &commandTitle,
                                               const QString &summaryLabel) {
    if (!document_ || outputBuffer.isNull()) return;
    if (isLiveStream()) {
        if (ImageWindow *target = resolveOfflineMutationTarget(); target && target != this) {
            target->commitExternalBufferUndoable(std::move(outputBuffer), commandTitle, summaryLabel);
        }
        return;
    }
    document_->commitWorkingBufferUndoable(std::move(outputBuffer), commandTitle, summaryLabel, true);
}

bool ImageWindow::applyFilterSyncForTest(const QString &algorithmId,
                                         const proc::FilterParameterMap &params,
                                         bool applyOnRaw,
                                         proc::FilterExecutionResult *outResult) {
    if (!document_ || !document_->hasImage()) return false;
    if (isLiveStream()) {
        ImageWindow *target = resolveOfflineMutationTarget();
        if (!target || target == this) return false;
        return target->applyFilterSyncForTest(algorithmId, params, applyOnRaw, outResult);
    }
    auto algo = proc::ImageFilterRegistry::instance().find(algorithmId);
    if (!algo) return false;
    const auto inputBuf = applyOnRaw ? document_->rawBuffer() : document_->workingBuffer();
    const cv::Mat srcMat = algo->isInputReadOnly() ? inputBuf.readOnlyMatView() : inputBuf.cloneToCvMat();
    const auto res = algo->execute(srcMat, params, {});
    if (outResult) *outResult = res;
    if (!res.ok) return false;
    commitFilterResultUndoable(res, inputBuf.validBits());
    return true;
}

void ImageWindow::resetToRawUndoable() {
    if (!document_ || !document_->hasProcessedWorking() || isLiveStream()) return;
    cancelRunningFilter();
    document_->resetToRawUndoable();
}

void ImageWindow::toggleCompareRaw() {
    if (!canvas_ || !canvas_->hasProcessedImage()) return;
    setCompareRaw(!canvas_->isComparingRaw());
}

void ImageWindow::setCompareRaw(bool compare) {
    if (!canvas_) return;
    canvas_->setCompareRaw(compare);
    notifyLiveDisplayMappingChanged(/*userChangedWindow=*/false);
    if (compareRawBtn_) {
        const QSignalBlocker block(compareRawBtn_);
        compareRawBtn_->setChecked(canvas_->isComparingRaw());
    }
    updateStatus();
}

bool ImageWindow::isComparingRaw() const {
    return canvas_ && canvas_->isComparingRaw();
}

void ImageWindow::ensureLivePipeline() {
    if (livePipeline_) return;
    const std::uint64_t boundToken = ++liveSessionToken_;
    livePipeline_ = imaging::LivePreviewPipeline::create(&imaging::ImageProcessingRuntime::instance());
    lastPresentedLiveGen_ = 0;
    lastPresentedLiveConfigVer_ = 0;
    lastPresentedLiveSeq_ = 0;
    hasNotifiedLiveMapping_ = false;
    QPointer<ImageWindow> selfGuard(this);
    livePipeline_->setReceiver(this, [selfGuard, boundToken](imaging::LivePresentedPacket pkt) {
        if (selfGuard) selfGuard->handleLivePresentedPacket(boundToken, std::move(pkt));
    });
    syncLivePipelineConfig(true);
}

void ImageWindow::syncLivePipelineConfig(bool resetStatefulFilters) {
    if (!livePipeline_) return;
    imaging::LivePreviewConfig cfg;
    cfg.calibOpts = liveCalibOpts_;
    cfg.calibSnapshot = proc::CalibrationWorkspace::instance().snapshot();
    lastSyncedCalibVersion_ = cfg.calibSnapshot.version;
    cfg.slidingAverageEnabled = liveSlidingAvgEnabled_;
    cfg.slidingAverageWindow = liveSlidingAvgFilter_.windowSize();
    cfg.recursiveEnabled = liveRecursiveEnabled_;
    cfg.recursiveOpts = liveRecursiveFilter_.options();
    if (canvas_) {
        const auto st = canvas_->viewState();
        cfg.displayParams = {st.center, st.width, st.gamma, st.invert};
        cfg.compareRaw = canvas_->isComparingRaw();
        lastNotifiedLiveMapping_ = cfg.displayParams;
        lastNotifiedLiveCompareRaw_ = cfg.compareRaw;
        hasNotifiedLiveMapping_ = true;
    }
    cfg.autoWindowInitialized = liveAutoWindowInitialized_;
    if (document_) {
        cfg.measurements = document_->measurements();
        cfg.edgeOptions = document_->edgeDetectOptions();
        cfg.cnrReferenceId = document_->cnrReferenceId();
    }
    requiredLiveConfigVer_ = livePipeline_->updateConfig(cfg, resetStatefulFilters);
    requiredLiveMappingVer_ = livePipeline_->currentDisplayMappingVersion();
    requiredLiveMetrologyVer_ = livePipeline_->currentMetrologyVersion();
}

void ImageWindow::notifyLiveDisplayMappingChanged(bool userChangedWindow) {
    if (!livePipeline_ || !canvas_) return;
    const auto st = canvas_->viewState();
    const imaging::DisplayMappingParams cur{st.center, st.width, st.gamma, st.invert};
    const bool curCompare = canvas_->isComparingRaw();
    const bool windowChanged = !hasNotifiedLiveMapping_ || (cur != lastNotifiedLiveMapping_);
    const bool compareChanged = !hasNotifiedLiveMapping_ || (curCompare != lastNotifiedLiveCompareRaw_);
    if (!windowChanged && !compareChanged) {
        return; // Pure pan/zoom — do NOT bump displayMappingVersion or alter auto-WL!
    }
    if (userChangedWindow && windowChanged) {
        liveAutoWindowInitialized_ = true;
    }
    lastNotifiedLiveMapping_ = cur;
    lastNotifiedLiveCompareRaw_ = curCompare;
    hasNotifiedLiveMapping_ = true;
    requiredLiveMappingVer_ =
        livePipeline_->updateDisplayMapping(cur, curCompare, liveAutoWindowInitialized_);
}

void ImageWindow::stopLivePipelineAsync() {
    // Always advance liveSessionToken_ unconditionally (NEVER reset to 0!) so any
    // previously queued UI delivery for an old pipeline session is permanently invalidated.
    ++liveSessionToken_;
    if (livePipeline_) {
        livePipeline_->detachReceiver();
        livePipeline_->requestStopAsync();
        livePipeline_.reset();
    }
    lastPresentedLiveGen_ = 0;
    lastPresentedLiveConfigVer_ = 0;
    lastPresentedLiveSeq_ = 0;
    requiredLiveConfigVer_ = 0;
    requiredLiveMappingVer_ = 0;
    requiredLiveMetrologyVer_ = 0;
    hasNotifiedLiveMapping_ = false;
    liveAutoWindowInitialized_ = false;
}

imaging::LivePipelineStats ImageWindow::livePipelineStats() const {
    return livePipeline_ ? livePipeline_->stats() : imaging::LivePipelineStats{};
}

void ImageWindow::submitLiveStreamPacket(imaging::LivePreviewInput input) {
    if (!canvas_ || !document_ || input.rawBuffer.isNull()) return;
    const bool firstPipeline = !livePipeline_;
    ensureLivePipeline();
    if (!firstPipeline &&
        proc::CalibrationWorkspace::instance().version() != lastSyncedCalibVersion_) {
        syncLivePipelineConfig(false);
    }
    livePipeline_->submitFrame(std::move(input));
}

void ImageWindow::handleLivePresentedPacket(std::uint64_t sessionToken,
                                            imaging::LivePresentedPacket pkt) {
    // Strict R2 guard: reject any callback from a stopped, detached, or replaced pipeline session!
    if (sessionToken != liveSessionToken_ || !livePipeline_) return;
    if (!canvas_ || !document_ || !pkt.bundle.valid()) return;

    // Reject stale processing config, stale stream generation, or out-of-order packets
    // (NEVER reject a valid current-generation packet solely because a newer input arrived!)
    if (pkt.configVersion < requiredLiveConfigVer_) return;
    if (pkt.streamGeneration < lastPresentedLiveGen_) return;
    if (pkt.streamGeneration == lastPresentedLiveGen_ &&
        pkt.configVersion < lastPresentedLiveConfigVer_) {
        return;
    }
    if (pkt.streamGeneration == lastPresentedLiveGen_ &&
        pkt.processedSequence <= lastPresentedLiveSeq_) {
        return;
    }

    lastPresentedLiveGen_ = pkt.streamGeneration;
    lastPresentedLiveConfigVer_ = pkt.configVersion;
    lastPresentedLiveSeq_ = pkt.processedSequence;

    hasError_ = false;
    statusError_.clear();
    const QString prevTitle = document_->title();
    const QSize prevSize = canvas_->imageSize();
    const bool wasEmpty = !canvas_->hasImage();

    const bool prevSync = syncingScrollBars_;
    syncingScrollBars_ = true;
    document_->presentLiveFrameBundle(std::move(pkt.bundle), /*skipSyncMeasurementRecompute=*/true);
    if (!document_->measurements().empty()) {
        if (pkt.metrologyVersion == requiredLiveMetrologyVer_ && !pkt.measurements.empty()) {
            document_->applyPrecomputedMeasurements(std::move(pkt.measurements));
        } else {
            scheduleAsyncMetrologyRecompute();
        }
    }

    const bool currentCompareRaw = canvas_->isComparingRaw();
    const bool mappingFresh =
        (pkt.displayMappingVersion == requiredLiveMappingVer_) &&
        (pkt.appliedCompareRaw == currentCompareRaw);
    const bool sizeChanged = (canvas_->imageSize() != prevSize);

    if (mappingFresh) {
        if (pkt.usedInitialAutoWl && !liveAutoWindowInitialized_) {
            liveAutoWindowInitialized_ = true;
            canvas_->syncWindowStateWithoutRebuild(
                pkt.appliedMapping.center, pkt.appliedMapping.width,
                pkt.appliedMapping.gamma, pkt.appliedMapping.invert);
            lastNotifiedLiveMapping_ = pkt.appliedMapping;
            lastNotifiedLiveCompareRaw_ = currentCompareRaw;
            hasNotifiedLiveMapping_ = true;
        }
        ++displayMapGen_; // Supersede any older async display mapping job
        canvas_->presentPreparedDisplay(pkt.displayImage, pkt.stats, /*wasEmptyBeforePresent=*/false, sizeChanged);
    } else {
        // R4: User changed W/L/Gamma/Invert or CompareRaw while this frame was in flight or queued.
        // Keep the new frame pixels on document_, NEVER stamp stale displayImage or clobber manual W/L,
        // and immediately re-prepare display using the current interactive mapping!
        if (pkt.appliedCompareRaw == currentCompareRaw && pkt.stats.valid) {
            canvas_->injectPreparedStats(pkt.stats);
        }
        scheduleAsyncDisplayMapping(canvas_->viewState(), pkt.appliedCompareRaw != currentCompareRaw);
    }

    if (wasEmpty && canvas_->width() > 16 && canvas_->height() > 16) {
        canvas_->fitToWindow();
    }
    syncingScrollBars_ = prevSync;

    if (wasEmpty || sizeChanged) {
        updateStatus();
        updateScrollBars();
    } else {
        updateStatus();
    }
    if (!document_->title().isEmpty() && prevTitle != document_->title()) {
        notifyTitleChanged();
    }
}

void ImageWindow::scheduleAsyncDisplayMapping(const ImageCanvas::ViewState &vs, bool computeStats) {
    if (!canvas_ || !document_ || !document_->hasImage()) return;
    const auto activeBuf = canvas_->activeBuffer();
    if (activeBuf.isNull()) return;

    const std::uint64_t mapGen = ++displayMapGen_;
    const std::uint64_t mapVer = canvas_->displayMappingVersion();
    const std::uint64_t pixels =
        static_cast<std::uint64_t>(activeBuf.width()) * static_cast<std::uint64_t>(activeBuf.height());
    // Small images (< 512x512) map in < 0.2 ms directly; large CT frames coalesce off-UI!
    if (pixels < 262144ULL) {
        const QImage img = imaging::DisplayPreparationService::renderDisplayImage(
            activeBuf, {vs.center, vs.width, vs.gamma, vs.invert});
        if (computeStats) {
            const auto st = document_->statsForBuffer(activeBuf);
            canvas_->presentPreparedDisplay(img, st, false, false, mapVer);
            updateStatus();
        } else {
            canvas_->setPreparedDisplayOnly(img, activeBuf.bufferId(), mapVer);
        }
        return;
    }

    const std::uint64_t contentVer = document_->contentVersion();
    const std::uint64_t bufId = activeBuf.bufferId();
    QPointer<ImageWindow> selfGuard(this);
    imaging::DisplayPreparationService::requestDisplayMapping(
        imaging::ImageProcessingRuntime::instance(),
        document_->instanceId(),
        contentVer,
        mapGen,
        activeBuf,
        {vs.center, vs.width, vs.gamma, vs.invert},
        this,
        [selfGuard, mapGen, mapVer, contentVer, bufId](imaging::PreparedDisplayResult res) {
            if (!selfGuard || !selfGuard->canvas_ || !selfGuard->document_) return;
            if (!res.ok || res.mappingGeneration != selfGuard->displayMapGen_) return;
            if (selfGuard->canvas_->displayMappingVersion() != mapVer) return;
            if (selfGuard->document_->contentVersion() != contentVer) return;
            if (selfGuard->canvas_->activeBuffer().bufferId() != bufId) return;
            if (res.hasStats) {
                selfGuard->canvas_->presentPreparedDisplay(res.displayImage, res.stats, false, false, mapVer);
                selfGuard->updateStatus();
            } else {
                selfGuard->canvas_->setPreparedDisplayOnly(res.displayImage, bufId, mapVer);
            }
        },
        computeStats);
}

void ImageWindow::scheduleAsyncMetrologyRecompute() {
    if (!canvas_ || !document_ || !document_->hasImage()) return;
    const auto workBuf = document_->workingBuffer();
    if (workBuf.isNull() || document_->measurements().empty()) return;

    const std::uint64_t mGen = ++metrologyGen_;
    const std::uint64_t mInputVer = document_->metrologyInputVersion();
    const std::uint64_t bufId = workBuf.bufferId();
    QPointer<ImageWindow> selfGuard(this);
    imaging::DisplayPreparationService::requestMetrologyRecompute(
        imaging::ImageProcessingRuntime::instance(),
        document_->instanceId(),
        mGen,
        workBuf,
        document_->measurements(),
        document_->edgeDetectOptions(),
        document_->cnrReferenceId(),
        this,
        [selfGuard, mGen, mInputVer, bufId](imaging::PreparedMetrologyResult res) {
            if (!selfGuard || !selfGuard->document_ || !selfGuard->canvas_) return;
            if (!res.ok || res.metrologyGeneration != selfGuard->metrologyGen_) return;
            if (selfGuard->document_->metrologyInputVersion() != mInputVer) return;
            if (selfGuard->document_->workingBuffer().bufferId() != bufId) return;
            selfGuard->document_->applyPrecomputedMeasurements(std::move(res.items));
            selfGuard->canvas_->invalidateOverlay();
        },
        mInputVer);
}

void ImageWindow::setLiveCalibrationOptions(const proc::LiveCalibrationOptions &opts) {
    liveCalibOpts_ = opts;
    syncLivePipelineConfig(true);
    updateStatus();
}

void ImageWindow::setLiveSlidingAverage(bool enabled, int windowSize) {
    liveSlidingAvgEnabled_ = enabled;
    liveSlidingAvgFilter_.setWindowSize(windowSize);
    if (!enabled) {
        liveSlidingAvgFilter_.reset();
    }
    syncLivePipelineConfig(true);
    updateStatus();
}

void ImageWindow::resetLiveSlidingAverage() {
    liveSlidingAvgFilter_.reset();
    if (livePipeline_) {
        livePipeline_->requestResetSlidingAverage();
        requiredLiveConfigVer_ = livePipeline_->currentConfigVersion();
    }
}

void ImageWindow::setLiveRecursiveFilter(
    bool enabled, const proc::TemporalRecursiveFilter::Options &opts) {
    liveRecursiveEnabled_ = enabled;
    liveRecursiveFilter_.setOptions(opts);
    if (!enabled) {
        liveRecursiveFilter_.reset();
    }
    syncLivePipelineConfig(true);
    updateStatus();
}

proc::TemporalRecursiveFilter::Options ImageWindow::liveRecursiveOptions() const {
    return liveRecursiveFilter_.options();
}

void ImageWindow::resetLiveRecursiveFilter() {
    liveRecursiveFilter_.reset();
    if (livePipeline_) {
        livePipeline_->requestResetRecursiveFilter();
        requiredLiveConfigVer_ = livePipeline_->currentConfigVersion();
    }
}

void ImageWindow::clearMeasurementsUndoable() {
    if (document_) document_->clearMeasurementsUndoable();
}

void ImageWindow::deleteMeasurementUndoable(std::uint64_t id) {
    if (document_) document_->deleteMeasurementUndoable(id);
}

void ImageWindow::setEdgeDetectOptionsUndoable(const proc::EdgeDetectOptions &opts) {
    if (document_) document_->setEdgeDetectOptionsUndoable(opts);
}

void ImageWindow::setPixelSpacingUndoable(double mmPerPx) {
    if (document_) document_->setPixelSpacingUndoable(mmPerPx);
}

} // namespace ct
