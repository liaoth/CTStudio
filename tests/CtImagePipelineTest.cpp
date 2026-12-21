#include <gtest/gtest.h>

#include "CtModules.h"
#include "Logging.h"
#include "imaging/DisplayPreparationService.h"
#include "imaging/ImageBuffer.h"
#include "imaging/ImageDocument.h"
#include "imaging/ImageProcessingRuntime.h"
#include "imaging/LivePreviewPipeline.h"
#include "io/CtImageCodec.h"
#include "processing/CalibrationAlgorithms.h"
#include "processing/CvQtBridge.h"
#include "processing/ProcessingPresetStore.h"
#include "ui/components/ImageCanvas.h"
#include "ui/viewport/SoftwareImageViewport.h"
#include "ui/windows/ImageWindow.h"
#include "ui/dialogs/ImageToolDialogs.h"
#include "AppSettings.h"
#include "i18n/TranslatorLoader.h"

#include <workbench/WorkbenchShell.h>

#include <QApplication>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QImage>
#include <QImageReader>
#include <QLabel>
#include <QMouseEvent>
#include <QOpenGLContext>
#include <QOpenGLWidget>
#include <QProcess>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QCheckBox>
#include <QDoubleSpinBox>
#include <QPushButton>
#include <QScopeGuard>
#include <QDir>

#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <future>
#include <memory>
#include <numeric>
#include <thread>
#include <tuple>
#include <vector>

namespace {

using namespace std::chrono_literals;

QImage makeConstant16(int w, int h, std::uint16_t val) {
    QImage out(w, h, QImage::Format_Grayscale16);
    for (int y = 0; y < h; ++y) {
        auto *row = reinterpret_cast<quint16 *>(out.scanLine(y));
        for (int x = 0; x < w; ++x) row[x] = val;
    }
    return out;
}

std::uint16_t readPixel00(const ct::ImageWindow &w) {
    const QImage img = w.canvas()->workingImage();
    if (img.isNull() || img.format() != QImage::Format_Grayscale16) return 0;
    return *reinterpret_cast<const quint16 *>(img.constScanLine(0));
}

bool pumpUntil(const std::function<bool()> &pred, int timeoutMs = 4000) {
    QElapsedTimer timer;
    timer.start();
    while (!pred() && timer.elapsed() < timeoutMs) {
        QApplication::processEvents(QEventLoop::AllEvents, 10);
        std::this_thread::sleep_for(1ms);
    }
    QApplication::processEvents(QEventLoop::AllEvents, 10);
    return pred();
}

ct::proc::FilterExecutionResult makeConstResult(std::uint16_t val,
                                                const QString &name = QStringLiteral("probe")) {
    ct::proc::FilterExecutionResult res;
    res.ok = true;
    res.algorithmId = QStringLiteral("test.probe");
    res.algorithmName = name;
    res.summary = name;
    res.outputImage = makeConstant16(32, 32, val);
    return res;
}

} // namespace

// ============================================================================
// Phase 1 Formal Regressions (converted directly from architecture review probes)
// ============================================================================

TEST(CtImagePipeline, CancelUninterruptibleTaskNeverCommitsResult) {
    ct::ImageWindow w(QStringLiteral("pipe.cancel"));
    w.openInMemoryImage(makeConstant16(32, 32, 1000), QStringLiteral("initial"));
    ASSERT_EQ(readPixel00(w), 1000);

    auto entered = std::make_shared<std::atomic<bool>>(false);
    auto release = std::make_shared<std::atomic<bool>>(false);
    auto finishedCount = std::make_shared<std::atomic<int>>(0);
    auto lastCanceled = std::make_shared<std::atomic<bool>>(false);

    ASSERT_TRUE(w.applyCustomTaskAsync(
        [entered, release](const cv::Mat &, const ct::proc::FilterExecutionContext &) {
            entered->store(true);
            // Intentionally ignores ctx.isCanceled() to simulate uninterruptible algorithms (e.g. BM3D/bilateral)
            while (!release->load()) std::this_thread::sleep_for(1ms);
            return makeConstResult(5000);
        },
        true, {},
        [finishedCount, lastCanceled](const ct::proc::FilterExecutionResult &res) {
            lastCanceled->store(res.canceled);
            finishedCount->fetch_add(1);
        }));

    ASSERT_TRUE(pumpUntil([entered]() { return entered->load(); }));
    w.cancelRunningFilter();
    release->store(true);

    // Wait for worker completion and event delivery
    ASSERT_TRUE(pumpUntil([finishedCount, &w]() {
        return !w.isFilterRunning() && finishedCount->load() >= 1;
    }));
    pumpUntil([]() { return false; }, 30);

    EXPECT_EQ(readPixel00(w), 1000) << "Canceled uninterruptible task must NEVER commit stale output";
    EXPECT_FALSE(w.canUndo()) << "Canceled task must NOT pollute undo history";
    EXPECT_EQ(finishedCount->load(), 1) << "Completion callback must fire at most once";
    EXPECT_TRUE(lastCanceled->load());
}

TEST(CtImagePipeline, ReplaceImageWhileTaskRunningRejectsStaleResult) {
    ct::ImageWindow w(QStringLiteral("pipe.replace"));
    w.openInMemoryImage(makeConstant16(32, 32, 1000), QStringLiteral("initial"));
    ASSERT_EQ(readPixel00(w), 1000);

    auto entered = std::make_shared<std::atomic<bool>>(false);
    auto release = std::make_shared<std::atomic<bool>>(false);
    auto finishedCount = std::make_shared<std::atomic<int>>(0);

    ASSERT_TRUE(w.applyCustomTaskAsync(
        [entered, release](const cv::Mat &, const ct::proc::FilterExecutionContext &) {
            entered->store(true);
            while (!release->load()) std::this_thread::sleep_for(1ms);
            return makeConstResult(5000);
        },
        true, {},
        [finishedCount](const ct::proc::FilterExecutionResult &) {
            finishedCount->fetch_add(1);
        }));

    ASSERT_TRUE(pumpUntil([entered]() { return entered->load(); }));

    // Replace image on the UI thread BEFORE releasing the uninterruptible old worker!
    QElapsedTimer replaceTimer;
    replaceTimer.start();
    w.openInMemoryImage(makeConstant16(32, 32, 9000), QStringLiteral("replacement"));
    EXPECT_LT(replaceTimer.elapsed(), 80) << "Replacing image must NOT synchronously join old worker";

    release->store(true);
    ASSERT_TRUE(pumpUntil([&w]() { return !w.isFilterRunning(); }));
    pumpUntil([]() { return false; }, 50);

    EXPECT_EQ(readPixel00(w), 9000) << "Stale task from previous image version must NEVER overwrite new image";
    EXPECT_FALSE(w.canUndo());
}

TEST(CtImagePipeline, SubmittingNewTaskNeverBlocksUiOnOldWorker) {
    ct::ImageWindow w(QStringLiteral("pipe.nonblock_submit"));
    w.openInMemoryImage(makeConstant16(32, 32, 1000), QStringLiteral("initial"));

    auto entered1 = std::make_shared<std::atomic<bool>>(false);
    auto release1 = std::make_shared<std::atomic<bool>>(false);
    auto finished2 = std::make_shared<std::atomic<bool>>(false);
    auto heartbeatTicks = std::make_shared<std::atomic<int>>(0);

    ASSERT_TRUE(w.applyCustomTaskAsync(
        [entered1, release1](const cv::Mat &, const ct::proc::FilterExecutionContext &) {
            entered1->store(true);
            while (!release1->load()) std::this_thread::sleep_for(1ms);
            return makeConstResult(5000, QStringLiteral("old"));
        },
        true));

    ASSERT_TRUE(pumpUntil([entered1]() { return entered1->load(); }));

    // Submit a replacement task while task 1 is still blocked on the worker thread!
    QTimer heartbeat;
    QObject::connect(&heartbeat, &QTimer::timeout, [&heartbeatTicks]() {
        heartbeatTicks->fetch_add(1);
    });
    heartbeat.start(10);

    // Safety unblock after 200 ms so pre-fix synchronous join fails fast on EXPECT_LT instead of deadlocking
    std::thread safetyUnblock([release1]() {
        std::this_thread::sleep_for(200ms);
        release1->store(true);
    });

    QElapsedTimer submitTimer;
    submitTimer.start();
    ASSERT_TRUE(w.applyCustomTaskAsync(
        [](const cv::Mat &, const ct::proc::FilterExecutionContext &) {
            return makeConstResult(6000, QStringLiteral("latest"));
        },
        true, {},
        [finished2](const ct::proc::FilterExecutionResult &res) {
            if (res.ok && !res.canceled) finished2->store(true);
        }));
    const qint64 submitMs = submitTimer.elapsed();
    EXPECT_LT(submitMs, 80) << "Submitting replacement task must return immediately without joining old worker";

    // Keep UI pumping while old worker is STILL blocked — UI heartbeat MUST advance before 200 ms!
    ASSERT_TRUE(pumpUntil([heartbeatTicks]() { return heartbeatTicks->load() >= 4; }, 1000));
    EXPECT_GE(heartbeatTicks->load(), 4);

    // Wait for latest queued request to execute and commit 6000 after release1 fires
    ASSERT_TRUE(pumpUntil([finished2]() { return finished2->load(); }));
    heartbeat.stop();
    safetyUnblock.join();

    EXPECT_EQ(readPixel00(w), 6000);
}

TEST(CtImagePipeline, ClosingWindowWhileTaskRunningNeverBlocksUiOrDangles) {
    auto entered = std::make_shared<std::atomic<bool>>(false);
    auto release = std::make_shared<std::atomic<bool>>(false);
    auto workerDone = std::make_shared<std::atomic<bool>>(false);
    auto callbackFiredAfterDestroy = std::make_shared<std::atomic<bool>>(false);

    std::thread safetyUnblock;
    {
        auto w = std::make_unique<ct::ImageWindow>(QStringLiteral("pipe.close"));
        w->openInMemoryImage(makeConstant16(32, 32, 1000), QStringLiteral("initial"));
        ASSERT_TRUE(w->applyCustomTaskAsync(
            [entered, release, workerDone](const cv::Mat &, const ct::proc::FilterExecutionContext &) {
                entered->store(true);
                while (!release->load()) std::this_thread::sleep_for(1ms);
                workerDone->store(true);
                return makeConstResult(5000);
            },
            true, {},
            [callbackFiredAfterDestroy](const ct::proc::FilterExecutionResult &) {
                callbackFiredAfterDestroy->store(true);
            }));

        ASSERT_TRUE(pumpUntil([entered]() { return entered->load(); }));

        // Safety unblock after 200 ms so pre-fix ~ImageWindow join fails fast instead of deadlocking
        safetyUnblock = std::thread([release]() {
            std::this_thread::sleep_for(200ms);
            release->store(true);
        });

        QElapsedTimer closeTimer;
        closeTimer.start();
        w.reset(); // Destroy ImageWindow while worker is STILL blocked!
        EXPECT_LT(closeTimer.elapsed(), 80) << "Destroying ImageWindow must NOT join running worker on UI thread";
        EXPECT_FALSE(workerDone->load()) << "Worker should finish asynchronously AFTER UI window destruction";
    }

    ASSERT_TRUE(pumpUntil([workerDone]() { return workerDone->load(); }));
    safetyUnblock.join();
    pumpUntil([]() { return false; }, 40);
    EXPECT_FALSE(callbackFiredAfterDestroy->load());
}

TEST(CtImagePipeline, UndoWhileTaskRunningRejectsStaleResult) {
    ct::ImageWindow w(QStringLiteral("pipe.undo_stale"));
    w.openInMemoryImage(makeConstant16(32, 32, 1000), QStringLiteral("initial"));
    w.commitExternalResultUndoable(makeConstant16(32, 32, 2000), QStringLiteral("step1"), QStringLiteral("step1"));
    ASSERT_EQ(readPixel00(w), 2000);

    auto entered = std::make_shared<std::atomic<bool>>(false);
    auto release = std::make_shared<std::atomic<bool>>(false);
    auto finished = std::make_shared<std::atomic<bool>>(false);

    ASSERT_TRUE(w.applyCustomTaskAsync(
        [entered, release](const cv::Mat &, const ct::proc::FilterExecutionContext &) {
            entered->store(true);
            while (!release->load()) std::this_thread::sleep_for(1ms);
            return makeConstResult(7000);
        },
        false, {},
        [finished](const ct::proc::FilterExecutionResult &) { finished->store(true); }));

    ASSERT_TRUE(pumpUntil([entered]() { return entered->load(); }));
    ASSERT_TRUE(w.undo());
    ASSERT_EQ(readPixel00(w), 1000);
    release->store(true);

    ASSERT_TRUE(pumpUntil([finished]() { return finished->load(); }));
    pumpUntil([]() { return false; }, 30);
    EXPECT_EQ(readPixel00(w), 1000) << "Stale job launched before undo must NOT overwrite undone image";
}

TEST(CtImagePipeline, ReusedDocumentStringIdNeverAcceptsStaleResult) {
    auto entered = std::make_shared<std::atomic<bool>>(false);
    auto release = std::make_shared<std::atomic<bool>>(false);
    auto workerDone = std::make_shared<std::atomic<bool>>(false);

    auto w1 = std::make_unique<ct::ImageWindow>(QStringLiteral("image.reused"));
    w1->openInMemoryImage(makeConstant16(32, 32, 1000), QStringLiteral("old"));
    ASSERT_TRUE(w1->applyCustomTaskAsync(
        [entered, release, workerDone](const cv::Mat &, const ct::proc::FilterExecutionContext &) {
            entered->store(true);
            while (!release->load()) std::this_thread::sleep_for(1ms);
            workerDone->store(true);
            return makeConstResult(5555);
        },
        true));
    ASSERT_TRUE(pumpUntil([entered]() { return entered->load(); }));
    w1.reset(); // Close old window with ID "image.reused"

    // Immediately reopen a new window with the EXACT same string ID "image.reused"
    ct::ImageWindow w2(QStringLiteral("image.reused"));
    w2.openInMemoryImage(makeConstant16(32, 32, 8888), QStringLiteral("new"));
    EXPECT_NE(w2.documentInstanceId(), 0u);

    release->store(true);
    ASSERT_TRUE(pumpUntil([workerDone]() { return workerDone->load(); }));
    pumpUntil([]() { return false; }, 40);

    EXPECT_EQ(readPixel00(w2), 8888) << "Reused document string ID must NEVER receive stale results from previous instance";
}

TEST(CtImagePipeline, PendingReplacementKeepsOnlyLatestAndCancelsSuperseded) {
    ct::ImageWindow w(QStringLiteral("pipe.coalesce_pending"));
    w.openInMemoryImage(makeConstant16(32, 32, 1000), QStringLiteral("initial"));

    auto entered1 = std::make_shared<std::atomic<bool>>(false);
    auto release1 = std::make_shared<std::atomic<bool>>(false);
    auto executed = std::make_shared<std::atomic<int>>(0);
    auto canceledMiddle = std::make_shared<std::atomic<int>>(0);
    auto done4 = std::make_shared<std::atomic<bool>>(false);

    // Job 1 (running)
    ASSERT_TRUE(w.applyCustomTaskAsync(
        [entered1, release1](const cv::Mat &, const ct::proc::FilterExecutionContext &) {
            entered1->store(true);
            while (!release1->load()) std::this_thread::sleep_for(1ms);
            return makeConstResult(1111, QStringLiteral("job1"));
        },
        true));
    ASSERT_TRUE(pumpUntil([entered1]() { return entered1->load(); }));

    // Jobs 2 & 3 (superseded pending requests — must be canceled and never run!)
    for (int k : {2, 3}) {
        ASSERT_TRUE(w.applyCustomTaskAsync(
            [executed, k](const cv::Mat &, const ct::proc::FilterExecutionContext &) {
                executed->fetch_add(1);
                return makeConstResult(static_cast<std::uint16_t>(k * 1000));
            },
            true, {},
            [canceledMiddle](const ct::proc::FilterExecutionResult &r) {
                if (r.canceled) canceledMiddle->fetch_add(1);
            }));
    }

    // Job 4 (latest pending replacement — must execute & commit!)
    ASSERT_TRUE(w.applyCustomTaskAsync(
        [](const cv::Mat &, const ct::proc::FilterExecutionContext &) {
            return makeConstResult(4444, QStringLiteral("job4"));
        },
        true, {},
        [done4](const ct::proc::FilterExecutionResult &r) {
            if (r.ok && !r.canceled) done4->store(true);
        }));

    release1->store(true);
    ASSERT_TRUE(pumpUntil([done4]() { return done4->load(); }));
    pumpUntil([]() { return false; }, 30);

    EXPECT_EQ(executed->load(), 0) << "Superseded pending jobs 2 and 3 must never execute";
    EXPECT_EQ(canceledMiddle->load(), 2) << "Superseded pending jobs must each deliver exactly one canceled notification";
    EXPECT_EQ(readPixel00(w), 4444);
}

TEST(CtImagePipeline, RuntimeCatchesExceptionsWithoutCorruptingDocument) {
    ct::ImageWindow w(QStringLiteral("pipe.exceptions"));
    w.openInMemoryImage(makeConstant16(32, 32, 1234), QStringLiteral("initial"));

    for (int kind : {0, 1, 2}) {
        auto done = std::make_shared<std::atomic<bool>>(false);
        auto okFlag = std::make_shared<std::atomic<bool>>(true);
        auto hasErrMsg = std::make_shared<std::atomic<bool>>(false);

        ASSERT_TRUE(w.applyCustomTaskAsync(
            [kind](const cv::Mat &, const ct::proc::FilterExecutionContext &) -> ct::proc::FilterExecutionResult {
                if (kind == 0) CV_Error(cv::Error::StsBadArg, "synthetic cv error");
                if (kind == 1) throw std::bad_alloc();
                throw std::runtime_error("synthetic itk/std error");
            },
            true, {},
            [done, okFlag, hasErrMsg](const ct::proc::FilterExecutionResult &r) {
                okFlag->store(r.ok);
                hasErrMsg->store(!r.errorMessage.isEmpty());
                done->store(true);
            }));

        ASSERT_TRUE(pumpUntil([done]() { return done->load(); }));
        EXPECT_FALSE(okFlag->load());
        EXPECT_TRUE(hasErrMsg->load());
        EXPECT_EQ(readPixel00(w), 1234);
        EXPECT_FALSE(w.canUndo());
    }
}

TEST(CtImagePipeline, RuntimeProgressThrottledAndAsyncShutdownDrainsWhileUiLives) {
    ct::imaging::ImageProcessingRuntime isolatedRt;
    const auto docInst = ct::imaging::ImageProcessingRuntime::allocateDocumentInstanceId();

    auto entered = std::make_shared<std::atomic<bool>>(false);
    auto release = std::make_shared<std::atomic<bool>>(false);
    auto progressEvents = std::make_shared<std::atomic<int>>(0);
    auto completions = std::make_shared<std::atomic<int>>(0);

    QObject receiver;
    ct::imaging::JobSubmission sub;
    sub.lane = ct::imaging::JobLane::HeavyOffline;
    sub.documentId = QStringLiteral("iso.doc");
    sub.documentInstanceId = docInst;
    sub.receiver = &receiver;
    sub.onProgress = [progressEvents](int) { progressEvents->fetch_add(1); };
    sub.onCompleted = [completions](const ct::imaging::JobOutcome &) { completions->fetch_add(1); };
    sub.work = [entered, release](const ct::imaging::JobExecutionContext &ctx,
                                  ct::imaging::JobOutcome &out) {
        // Spam 500 progress calls within ~25 ms — runtime must throttle to <= 10 Hz!
        for (int i = 1; i <= 99; ++i) {
            ctx.reportProgress(i);
        }
        entered->store(true);
        while (!release->load()) std::this_thread::sleep_for(1ms);
        out.ok = true;
    };
    ASSERT_TRUE(isolatedRt.submit(std::move(sub)).valid());
    ASSERT_TRUE(pumpUntil([entered]() { return entered->load(); }));
    pumpUntil([]() { return false; }, 30);

    EXPECT_LE(progressEvents->load(), 3) << "Progress spam inside 25 ms must be throttled (<= 10 Hz)";

    // Trigger non-blocking async shutdown while worker is STILL blocked!
    auto drained = std::make_shared<std::atomic<bool>>(false);
    auto uiTicks = std::make_shared<std::atomic<int>>(0);
    QTimer uiHeart;
    QObject::connect(&uiHeart, &QTimer::timeout, [uiTicks]() { uiTicks->fetch_add(1); });
    uiHeart.start(10);

    QElapsedTimer shutCall;
    shutCall.start();
    isolatedRt.beginShutdownAsync(&receiver, [drained]() { drained->store(true); });
    EXPECT_LT(shutCall.elapsed(), 40) << "beginShutdownAsync must return immediately without blocking UI";

    // New submissions during shutdown must be rejected cleanly
    ct::imaging::JobSubmission rejectedSub;
    rejectedSub.work = [](const ct::imaging::JobExecutionContext &, ct::imaging::JobOutcome &o) { o.ok = true; };
    EXPECT_FALSE(isolatedRt.submit(std::move(rejectedSub)).valid());

    // UI continues pumping events while blocked worker runs
    ASSERT_TRUE(pumpUntil([uiTicks]() { return uiTicks->load() >= 4; }, 1000));
    EXPECT_FALSE(drained->load());

    // Release worker; async shutdown drains cleanly!
    release->store(true);
    ASSERT_TRUE(pumpUntil([drained]() { return drained->load(); }));
    uiHeart.stop();
    EXPECT_EQ(completions->load(), 1) << "Completion callback must fire at most once";
    isolatedRt.shutdownBlocking();
}

// ============================================================================
// Phase 2: ImageBuffer, ScratchBufferPool, ImageDocument, History & Live Freeze
// ============================================================================

TEST(CtImagePipeline, ImageBufferExternalOwnerZeroCopyLifetime) {
    auto ownerDestroyed = std::make_shared<std::atomic<bool>>(false);
    auto storage = std::shared_ptr<std::vector<std::uint16_t>>(
        new std::vector<std::uint16_t>(64 * 48, 4321),
        [ownerDestroyed](std::vector<std::uint16_t> *p) {
            ownerDestroyed->store(true);
            delete p;
        });
    const void *rawPtr = storage->data();

    QImage qView;
    {
        auto buf = ct::imaging::ImageBuffer::wrapMono16Owner(64, 48, 16, storage);
        EXPECT_FALSE(buf.isNull());
        EXPECT_EQ(buf.rawBytes(), reinterpret_cast<const std::uint8_t *>(rawPtr))
            << "wrapMono16Owner must wrap external storage zero-copy";
        double val = 0.0;
        ASSERT_TRUE(buf.samplePixel(10, 10, &val));
        EXPECT_DOUBLE_EQ(val, 4321.0);

        qView = buf.toQImage();
        EXPECT_EQ(qView.constBits(), reinterpret_cast<const uchar *>(rawPtr))
            << "toQImage must wrap Gray16 ImageBuffer zero-copy";

        // Release caller's shared_ptr — buffer & qView keep owner alive!
        storage.reset();
        EXPECT_FALSE(ownerDestroyed->load());
    }
    // Even after ImageBuffer dies, QImage cleanup holds owner alive!
    EXPECT_FALSE(ownerDestroyed->load());
    EXPECT_EQ(*reinterpret_cast<const quint16 *>(qView.constScanLine(5)), 4321);

    // Once QImage dies, external owner must be destroyed cleanly
    qView = QImage();
    EXPECT_TRUE(ownerDestroyed->load());
}

TEST(CtImagePipeline, ScratchBufferPoolCapsIdleAndReleasesOversized) {
    ct::imaging::ScratchBufferPool pool(16 * 1024 * 1024, 4 * 1024 * 1024); // 16 MiB idle cap, 4 MiB single cap

    // 1. Reuse normal scratch buffer
    const void *firstPtr = nullptr;
    {
        auto lease1 = pool.acquire(1024, 1024, CV_16UC1); // 2 MiB
        EXPECT_EQ(pool.stats().activeBytes, 2u * 1024u * 1024u);
        EXPECT_EQ(pool.stats().idleBytes, 0u);
        firstPtr = lease1.mat().data;
    }
    EXPECT_EQ(pool.stats().activeBytes, 0u);
    EXPECT_EQ(pool.stats().idleBytes, 2u * 1024u * 1024u);
    {
        auto lease2 = pool.acquire(1024, 1024, CV_16UC1);
        EXPECT_EQ(lease2.mat().data, firstPtr) << "Idle buffer of matching shape must be reused";
    }

    // 2. Oversized buffer (> 4 MiB single cap) must NOT enter idle pool!
    {
        auto huge = pool.acquire(2048, 2048, CV_16UC1); // 8 MiB
        EXPECT_EQ(pool.stats().activeBytes, 8u * 1024u * 1024u);
    }
    EXPECT_EQ(pool.stats().activeBytes, 0u);
    EXPECT_EQ(pool.stats().idleBytes, 2u * 1024u * 1024u)
        << "Oversized scratch buffer must be released immediately after job ends";
    EXPECT_EQ(pool.stats().oversizedReleases, 1u);

    // 3. Global idle cap eviction: acquire 10 concurrent 2 MiB buffers and release all -> capped at 16 MiB!
    {
        std::vector<ct::imaging::ScratchBufferPool::Lease> leases;
        for (int i = 0; i < 10; ++i) {
            leases.push_back(pool.acquire(1024, 1024, CV_16UC1));
        }
        EXPECT_EQ(pool.stats().activeBytes, 20u * 1024u * 1024u);
    }
    EXPECT_EQ(pool.stats().activeBytes, 0u);
    EXPECT_LE(pool.stats().idleBytes, 16u * 1024u * 1024u)
        << "Global idle pool must never exceed configured cap";
}

TEST(CtImagePipeline, ImageDocumentDirtyStateRestoresCleanOnUndoAndDeduplicatesHistory) {
    ct::imaging::ImageDocument doc(QStringLiteral("doc.dirty"));
    ct::io::LoadedCtImage loaded;
    loaded.image = makeConstant16(64, 64, 1000);
    loaded.validBits = 16;
    loaded.formatDescription = QStringLiteral("Mono16");
    doc.loadFromLoadedImage(loaded, ct::imaging::DocumentSourceKind::File,
                            QStringLiteral("C:/fake/orig.tif"), QStringLiteral("orig"));

    EXPECT_FALSE(doc.isDirty());
    EXPECT_EQ(doc.displayTitleWithDirtyMarker(), QStringLiteral("orig"));

    const std::size_t oneFrameBytes = 64u * 64u * 2u;
    EXPECT_EQ(doc.uniqueHistoryMemoryBytes(), oneFrameBytes)
        << "rawBuffer and workingBuffer share the same bufferId initially";

    // Commit 1 step -> dirty, title has ' *'
    auto buf1 = ct::imaging::ImageBuffer::fromQImage(makeConstant16(64, 64, 2000));
    ASSERT_TRUE(doc.commitWorkingBufferUndoable(buf1, QStringLiteral("op1"), QStringLiteral("op1")));
    EXPECT_TRUE(doc.isDirty());
    EXPECT_EQ(doc.displayTitleWithDirtyMarker(), QStringLiteral("orig *"));
    EXPECT_EQ(doc.uniqueHistoryMemoryBytes(), 2u * oneFrameBytes)
        << "Shared before/after bufferIds in history must be deduplicated";

    // Undo back to original saved bufferId -> clean again!
    ASSERT_TRUE(doc.undo());
    EXPECT_FALSE(doc.isDirty());
    EXPECT_EQ(doc.displayTitleWithDirtyMarker(), QStringLiteral("orig"));

    // Push 28 distinct edits -> capped at 25 undo steps + deduplicated unique memory
    for (int i = 1; i <= 28; ++i) {
        auto b = ct::imaging::ImageBuffer::fromQImage(
            makeConstant16(64, 64, static_cast<std::uint16_t>(2000 + i)));
        ASSERT_TRUE(doc.commitWorkingBufferUndoable(b, QStringLiteral("step%1").arg(i), QStringLiteral("s")));
    }
    EXPECT_EQ(doc.history().undoCount(), 25u);
    // At most raw + 25 commands' distinct buffers (raw + buf_3..buf_28 = 27 unique frames, NEVER 2*25 + 2 = 52!)
    EXPECT_LE(doc.uniqueHistoryMemoryBytes(), 27u * oneFrameBytes);
}

TEST(CtImagePipeline, LiveStreamUndoDoesNotResurrectStaleFrame) {
    ct::ImageWindow w(QStringLiteral("doc.live.undo"));
    w.openInMemoryImage(makeConstant16(32, 32, 1000), QStringLiteral("static"));
    w.commitExternalResultUndoable(makeConstant16(32, 32, 2000), QStringLiteral("op"), QStringLiteral("op"));
    ASSERT_TRUE(w.canUndo());

    // Transition to LiveStream -> clears old static pixel history
    std::vector<std::uint16_t> frame1(32 * 32, 3333);
    w.updateLiveStreamFrame(32, 32, frame1.data(), 16, QStringLiteral("实时采集"), QStringLiteral("F1"));
    EXPECT_TRUE(w.isLiveStream());
    EXPECT_FALSE(w.isDirty());
    EXPECT_FALSE(w.canUndo());

    // Add a measurement on LiveStream -> measurement undo/redo MUST still work!
    ct::proc::MeasurementItem item;
    item.id = w.canvas()->allocateMeasurementId();
    item.kind = ct::proc::MeasurementKind::Line;
    item.points = {QPointF(2, 2), QPointF(20, 2)};
    w.document()->addMeasurementUndoable(item);
    EXPECT_TRUE(w.canUndo());
    EXPECT_EQ(w.canvas()->measurements().size(), 1u);

    // Offline mutation without freeze callback must NOT mutate live stream or push pixel undo
    w.commitExternalResultUndoable(makeConstant16(32, 32, 9999), QStringLiteral("bad"), QStringLiteral("bad"));
    EXPECT_EQ(readPixel00(w), 3333);

    // Next live frame arrives; undo only removes measurement and NEVER resurrects frame1!
    std::vector<std::uint16_t> frame2(32 * 32, 4444);
    w.updateLiveStreamFrame(32, 32, frame2.data(), 16, QStringLiteral("实时采集"), QStringLiteral("F2"));
    ASSERT_TRUE(w.undo());
    EXPECT_EQ(w.canvas()->measurements().size(), 0u);
    EXPECT_EQ(readPixel00(w), 4444) << "LiveStream undo must NEVER resurrect a stale pixel frame";
}

TEST(CtImagePipeline, LiveFreezeSnapshotPreservesRawWorkingMetrologyAndViewState) {
    workbench::ApplicationInfo appInfo;
    appInfo.organizationId = QStringLiteral("ctstudio-test");
    appInfo.applicationId = QStringLiteral("ctstudio-freeze-test");
    appInfo.displayName = QStringLiteral("CTStudio-FreezeTest");
    appInfo.version = QStringLiteral("1.0.0");
    workbench::WorkbenchShell shell(appInfo);
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(images));

    const QString liveId = images.newImage();
    auto *liveWin = dynamic_cast<ct::ImageWindow *>(shell.documentWidget(liveId));
    ASSERT_NE(liveWin, nullptr);

    // Enable live sliding average so rawBuffer != workingBuffer on the same LiveFrameBundle!
    liveWin->setLiveSlidingAverage(true, 4);
    std::vector<std::uint16_t> f1(48 * 48, 1000);
    std::vector<std::uint16_t> f2(48 * 48, 5000);
    liveWin->updateLiveStreamFrame(48, 48, f1.data(), 16, QStringLiteral("实时采集"), QStringLiteral("F1"));
    liveWin->updateLiveStreamFrame(48, 48, f2.data(), 16, QStringLiteral("实时采集"), QStringLiteral("F2"));
    ASSERT_TRUE(liveWin->isLiveStream());
    ASSERT_TRUE(liveWin->canvas()->hasProcessedImage());
    EXPECT_EQ(readPixel00(*liveWin), 3000); // Average of 1000 & 5000

    // Same-bundle 原图对比 works on LiveStream!
    liveWin->setCompareRaw(true);
    EXPECT_TRUE(liveWin->isComparingRaw());
    EXPECT_EQ(*reinterpret_cast<const quint16 *>(liveWin->canvas()->sourceImage().constScanLine(0)), 5000);
    liveWin->setCompareRaw(false);

    // Add a measurement and custom ViewState on the live window
    ct::proc::MeasurementItem m;
    m.id = liveWin->canvas()->allocateMeasurementId();
    m.kind = ct::proc::MeasurementKind::Rectangle;
    m.points = {QPointF(4, 4), QPointF(24, 24)};
    liveWin->document()->addMeasurementUndoable(m);
    liveWin->setPixelSpacingUndoable(0.125);
    auto customView = liveWin->canvas()->viewState();
    customView.zoom = 2.5;
    customView.center = 4000.0;
    customView.width = 2000.0;
    customView.gamma = 1.3;
    liveWin->canvas()->setViewState(customView, false);

    // Trigger an offline filter on the live window -> MUST fork frozen snapshot tab & run there!
    auto done = std::make_shared<std::atomic<bool>>(false);
    auto ok = std::make_shared<std::atomic<bool>>(false);
    ASSERT_TRUE(liveWin->applyFilterAsync(
        QStringLiteral("denoise.gaussian"),
        {{QStringLiteral("radius"), 1}, {QStringLiteral("sigma"), 1.0}},
        /*applyOnRaw=*/false, {},
        [done, ok](const ct::proc::FilterExecutionResult &r) {
            ok->store(r.ok && !r.canceled);
            done->store(true);
        }));

    // Live window stays untouched and active document switched to the brand-new frozen snapshot!
    EXPECT_EQ(shell.documentIds().size(), 2);
    auto *snapWin = images.activeImage();
    ASSERT_NE(snapWin, nullptr);
    ASSERT_NE(snapWin, liveWin);
    EXPECT_FALSE(snapWin->isLiveStream());
    EXPECT_EQ(snapWin->sourceKind(), ct::ImageWindow::SourceKind::Memory);
    EXPECT_TRUE(snapWin->isDirty());
    EXPECT_TRUE(snapWin->displayTitle().endsWith(QStringLiteral(" *")));

    // Wait for Gaussian filter to finish on snapshot
    ASSERT_TRUE(pumpUntil([done]() { return done->load(); }));
    EXPECT_TRUE(ok->load());

    // Snapshot preserved raw (5000), metrology, pixelSpacing, viewState, and has 1 undo step (Gaussian)!
    EXPECT_EQ(*reinterpret_cast<const quint16 *>(snapWin->canvas()->rawSourceImage().constScanLine(0)), 5000);
    EXPECT_EQ(snapWin->canvas()->measurements().size(), 1u);
    EXPECT_DOUBLE_EQ(snapWin->canvas()->pixelSpacingMm(), 0.125);
    EXPECT_NEAR(snapWin->canvas()->viewState().zoom, 2.5, 1e-6);
    EXPECT_NEAR(snapWin->canvas()->viewState().gamma, 1.3, 1e-6);
    EXPECT_EQ(snapWin->history().undoCount(), 1u);

    // Original live stream keeps receiving new frames unaffected!
    std::vector<std::uint16_t> f3(48 * 48, 9000);
    liveWin->updateLiveStreamFrame(48, 48, f3.data(), 16, QStringLiteral("实时采集"), QStringLiteral("F3"));
    EXPECT_EQ(readPixel00(*liveWin), 5000); // Average of 1000, 5000, 9000
}

TEST(CtImagePipeline, RecipeMatPipelineAvoidsUnnecessaryQImageRoundTrips) {
    cv::Mat src(64, 64, CV_16UC1);
    for (int y = 0; y < 64; ++y) {
        auto *row = src.ptr<std::uint16_t>(y);
        for (int x = 0; x < 64; ++x) {
            row[x] = static_cast<std::uint16_t>((x * 500 + y * 200) % 65535);
        }
    }
    ct::proc::ProcessingRecipePreset recipe;
    recipe.name = QStringLiteral("TestMatPipeline");
    recipe.steps.push_back({QStringLiteral("denoise.gaussian"), QStringLiteral("Gaussian"),
                            {{QStringLiteral("radius"), 1}, {QStringLiteral("sigma"), 1.0}}, true});
    recipe.steps.push_back({QStringLiteral("enhance.usm"), QStringLiteral("USM"),
                            {{QStringLiteral("sigma"), 1.0}, {QStringLiteral("amount"), 0.8}, {QStringLiteral("threshold"), 0.0}}, true});

    ct::proc::FilterExecutionContext ctxNoQImg;
    ctxNoQImg.skipQImageCopy = true;
    const auto resFast = ct::proc::ProcessingPresetStore::executeRecipe(src, recipe, ctxNoQImg);
    ASSERT_TRUE(resFast.ok);
    EXPECT_EQ(resFast.stepsExecuted, 2);
    EXPECT_TRUE(resFast.outputImage.isNull()) << "skipQImageCopy=true must avoid QImage copy";

    ct::proc::FilterExecutionContext ctxWithQImg;
    ctxWithQImg.skipQImageCopy = false;
    const auto resCompat = ct::proc::ProcessingPresetStore::executeRecipe(src, recipe, ctxWithQImg);
    ASSERT_TRUE(resCompat.ok);
    EXPECT_FALSE(resCompat.outputImage.isNull());
    EXPECT_DOUBLE_EQ(cv::norm(resFast.outputMat, resCompat.outputMat, cv::NORM_INF), 0.0);
}

TEST(CtImagePipeline, InvalidSampleIndexShowsExplicitErrorPlaceholder) {
    ct::ImageWindow w(QStringLiteral("doc.bad.sample"));
    QJsonObject badSource;
    badSource.insert(QStringLiteral("kind"), QStringLiteral("sample"));
    badSource.insert(QStringLiteral("index"), 99);
    badSource.insert(QStringLiteral("title"), QStringLiteral("损坏示例"));

    QString err;
    EXPECT_FALSE(w.restoreSource(badSource, &err));
    EXPECT_FALSE(err.isEmpty());
    EXPECT_TRUE(w.hasError());
    EXPECT_FALSE(w.hasImage());
    EXPECT_TRUE(w.displayTitle().contains(QStringLiteral("图像不可用")));
}

// ============================================================================
// Phase 3: Off-UI LivePreviewPipeline & DisplayPreparationService
// ============================================================================

TEST(CtImagePipeline, LivePreviewPipelineBoundedDropAndNoStarvation) {
    ct::imaging::ImageProcessingRuntime isolatedRt;
    auto pipe = ct::imaging::LivePreviewPipeline::create(&isolatedRt);

    auto firstStarted = std::make_shared<std::atomic<bool>>(false);
    auto releaseFirst = std::make_shared<std::atomic<bool>>(false);
    auto firstPresented = std::make_shared<std::atomic<bool>>(false);
    auto presentedSeqs = std::make_shared<std::vector<std::uint64_t>>();
    auto presentedPixels = std::make_shared<std::vector<std::uint16_t>>();
    QObject receiver;

    pipe->setTestFrameHook([firstStarted, releaseFirst, firstPresented](const ct::imaging::LivePreviewInput &in) {
        if (in.identity.sampleSequence == 1) {
            firstStarted->store(true);
            while (!releaseFirst->load()) std::this_thread::sleep_for(1ms);
        } else if (in.identity.sampleSequence == 10) {
            // Wait deterministically for UI to consume frame 1 so the bounded 1-slot
            // output mailbox delivers both frame 1 (no starvation) and latest frame 10.
            const auto deadline = std::chrono::steady_clock::now() + 3s;
            while (!firstPresented->load() && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(500us);
            }
        }
    });
    pipe->setReceiver(&receiver, [presentedSeqs, presentedPixels, firstPresented](ct::imaging::LivePresentedPacket pkt) {
        if (pkt.bundle.identity.sampleSequence == 1) {
            firstPresented->store(true);
        }
        presentedSeqs->push_back(pkt.bundle.identity.sampleSequence);
        double v = 0.0;
        if (pkt.bundle.workingBuffer().samplePixel(0, 0, &v)) {
            presentedPixels->push_back(static_cast<std::uint16_t>(v));
        }
        // Verify atomic same-frame consistency: stats mean == pixel value!
        EXPECT_NEAR(pkt.stats.meanVal, v, 1.0);
        EXPECT_FALSE(pkt.displayImage.isNull());
    });

    auto submitSeq = [&](std::uint64_t seq, std::uint16_t val) {
        auto storage = std::make_shared<std::vector<std::uint16_t>>(64 * 64, val);
        ct::imaging::LivePreviewInput in;
        in.rawBuffer = ct::imaging::ImageBuffer::wrapMono16Owner(64, 64, 16, storage);
        in.identity.runId = "run-live-1";
        in.identity.pairId = 1;
        in.identity.epoch = 1;
        in.identity.sampleSequence = seq;
        in.streamTitle = QStringLiteral("实时采集");
        pipe->submitFrame(std::move(in));
    };

    // Frame 1 enters worker and blocks
    submitSeq(1, 1000);
    ASSERT_TRUE(pumpUntil([firstStarted]() { return firstStarted->load(); }));

    // Rapidly push frames 2..10 while frame 1 is in-flight -> bounded 1-slot pending drops 2..9!
    for (std::uint64_t s = 2; s <= 10; ++s) {
        submitSeq(s, static_cast<std::uint16_t>(s * 1000));
    }

    // Release frame 1 -> frame 1 finishes (no starvation!), then latest frame 10 runs!
    releaseFirst->store(true);
    ASSERT_TRUE(pumpUntil([presentedSeqs]() { return presentedSeqs->size() >= 2; }));
    pumpUntil([]() { return false; }, 30);

    ASSERT_EQ(presentedSeqs->size(), 2u);
    EXPECT_EQ((*presentedSeqs)[0], 1u) << "In-flight frame must finish instead of starving";
    EXPECT_EQ((*presentedSeqs)[1], 10u) << "Pending slot must retain latest frame #10";
    EXPECT_EQ((*presentedPixels)[0], 1000u);
    EXPECT_EQ((*presentedPixels)[1], 10000u);

    const auto st = pipe->stats();
    EXPECT_EQ(st.submittedFrames, 10u);
    EXPECT_EQ(st.processedFrames, 2u);
    EXPECT_EQ(st.droppedFrames, 8u);

    pipe->requestStopAsync();
    isolatedRt.shutdownBlocking();
}

TEST(CtImagePipeline, DetectorImageCalibratesFullFrameBeforeCropping) {
    ct::imaging::ImageProcessingRuntime runtime;
    auto pipe=ct::imaging::LivePreviewPipeline::create(&runtime);
    auto maps=std::make_shared<ct::proc::CalibrationMapSet>();
    maps->imageSize=cv::Size(24,16);
    maps->darkMap32F=cv::Mat(16,24,CV_32FC1);
    for(int i=0;i<384;++i)maps->darkMap32F.ptr<float>()[i]=float(i);
    ct::imaging::LivePreviewConfig cfg;
    cfg.calibOpts.enableDark=true;
    cfg.calibSnapshot={1,maps};
    pipe->updateConfig(cfg,true);
    QObject receiver;
    std::vector<ct::imaging::LivePresentedPacket> outputs;
    pipe->setReceiver(&receiver,[&](ct::imaging::LivePresentedPacket pkt){outputs.push_back(std::move(pkt));});
    ct::imaging::LivePreviewInput input;
    input.identity.runId="crop";
    input.identity.epoch=1;
    input.identity.sampleSequence=1;
    input.imageMap={24,16,1,true,false,3,5,10,12};
    input.previewSource=std::make_shared<const std::vector<uint16_t>>(384,2000);
    input.rawBuffer=ct::imaging::ImageBuffer::wrapMono16Owner(10,12,16,
        std::make_shared<std::vector<uint16_t>>(120,2000));
    pipe->submitFrame(std::move(input));
    ASSERT_TRUE(pumpUntil([&]{return !outputs.empty();}));
    double px=0;
    ASSERT_TRUE(outputs.back().bundle.workingBuffer().samplePixel(0,0,&px));
    EXPECT_EQ(px,2000-(3*24+5));
    ASSERT_TRUE(outputs.back().bundle.rawBuffer.samplePixel(0,0,&px));
    EXPECT_EQ(px,2000);
    pipe->requestStopAsync();
    runtime.shutdownBlocking();
}

TEST(CtImagePipeline, LivePreviewPipelineResetsOnBoundaryAndSharesImmutableCalibSnapshot) {
    // Verify CalibrationWorkspace::snapshot() shares immutable shared_ptr without per-frame clone!
    ct::proc::CalibrationMapSet cmap;
    cmap.imageSize = cv::Size(32, 32);
    cmap.darkMap32F = cv::Mat(32, 32, CV_32FC1, cv::Scalar(100.0f));
    ct::proc::CalibrationWorkspace::instance().setMaps(cmap);
    const auto snapA = ct::proc::CalibrationWorkspace::instance().snapshot();
    const auto snapB = ct::proc::CalibrationWorkspace::instance().snapshot();
    EXPECT_EQ(snapA.maps.get(), snapB.maps.get()) << "Calibration snapshots must be shared zero-copy";
    EXPECT_EQ(snapA.version, snapB.version);

    ct::imaging::ImageProcessingRuntime isolatedRt;
    auto pipe = ct::imaging::LivePreviewPipeline::create(&isolatedRt);

    ct::imaging::LivePreviewConfig cfg;
    cfg.calibOpts.enableDark = true;
    cfg.calibSnapshot = snapA;
    cfg.slidingAverageEnabled = true;
    cfg.slidingAverageWindow = 4;
    cfg.recursiveEnabled = true;
    cfg.recursiveOpts.alpha = 0.5;
    pipe->updateConfig(cfg, true);

    auto packets = std::make_shared<std::vector<ct::imaging::LivePresentedPacket>>();
    QObject receiver;
    pipe->setReceiver(&receiver, [packets](ct::imaging::LivePresentedPacket pkt) {
        packets->push_back(std::move(pkt));
    });

    auto pushAndWait = [&](std::uint64_t epoch, int pairId, std::uint16_t val, std::size_t expectCount) {
        auto storage = std::make_shared<std::vector<std::uint16_t>>(32 * 32, val);
        ct::imaging::LivePreviewInput in;
        in.rawBuffer = ct::imaging::ImageBuffer::wrapMono16Owner(32, 32, 16, storage);
        in.identity.runId = "run-reset";
        in.identity.pairId = pairId;
        in.identity.epoch = epoch;
        in.identity.sampleSequence = expectCount;
        pipe->submitFrame(std::move(in));
        ASSERT_TRUE(pumpUntil([packets, expectCount]() { return packets->size() >= expectCount; }));
    };

    pushAndWait(1, 1, 2100, 1); // dark subtracted -> 2000
    pushAndWait(1, 1, 2100, 2);
    EXPECT_EQ(pipe->stats().slidingAverageCount, 2);
    EXPECT_EQ(pipe->stats().recursiveFrameCount, 2);
    const auto genBefore = packets->back().streamGeneration;

    // Epoch changes -> streamGeneration advances AND stateful avg/recursive MUST reset to 1!
    pushAndWait(2, 1, 4100, 3); // dark subtracted -> 4000, fresh avg/recursive count = 1
    EXPECT_GT(packets->back().streamGeneration, genBefore);
    EXPECT_EQ(pipe->stats().slidingAverageCount, 1);
    EXPECT_EQ(pipe->stats().recursiveFrameCount, 1);
    double px = 0.0;
    ASSERT_TRUE(packets->back().bundle.workingBuffer().samplePixel(0, 0, &px));
    EXPECT_NEAR(px, 4000.0, 2.0) << "Reset stateful filters must not blend with previous epoch";

    ct::proc::CalibrationWorkspace::instance().clear();
    pipe->requestStopAsync();
    isolatedRt.shutdownBlocking();
}

TEST(CtImagePipeline, DisplayPreparationCoalescesAndInteractivePreemptsBatch) {
    ct::imaging::ImageProcessingRuntime isolatedRt;
    const auto docInst = ct::imaging::ImageProcessingRuntime::allocateDocumentInstanceId();

    auto gateEntered = std::make_shared<std::atomic<bool>>(false);
    auto gateRelease = std::make_shared<std::atomic<bool>>(false);
    auto executionOrder = std::make_shared<std::vector<QString>>();
    std::mutex orderMu;
    QObject receiver;

    // Occupy the shared InteractiveAnalysis/BackgroundBatch worker with a gated job
    ct::imaging::JobSubmission gate;
    gate.lane = ct::imaging::JobLane::InteractiveAnalysis;
    gate.receiver = &receiver;
    gate.work = [gateEntered, gateRelease](const ct::imaging::JobExecutionContext &, ct::imaging::JobOutcome &o) {
        gateEntered->store(true);
        while (!gateRelease->load()) std::this_thread::sleep_for(1ms);
        o.ok = true;
    };
    ASSERT_TRUE(isolatedRt.submit(std::move(gate)).valid());
    ASSERT_TRUE(pumpUntil([gateEntered]() { return gateEntered->load(); }));

    // Enqueue 2 BackgroundBatch jobs FIRST
    auto batch1Started = std::make_shared<std::atomic<bool>>(false);
    for (int i = 1; i <= 2; ++i) {
        ct::imaging::JobSubmission b;
        b.lane = ct::imaging::JobLane::BackgroundBatch;
        b.receiver = &receiver;
        b.work = [i, executionOrder, &orderMu, batch1Started](const ct::imaging::JobExecutionContext &, ct::imaging::JobOutcome &o) {
            if (i == 1) batch1Started->store(true);
            std::lock_guard<std::mutex> lk(orderMu);
            executionOrder->push_back(QStringLiteral("batch-%1").arg(i));
            o.ok = true;
        };
        ASSERT_TRUE(isolatedRt.submit(std::move(b)).valid());
    }

    // Now enqueue 5 rapid DisplayMapping requests on the SAME document -> must coalesce to #5
    // AND execute BEFORE batch-1 and batch-2 on the shared worker!
    auto buf = ct::imaging::ImageBuffer::fromQImage(makeConstant16(64, 64, 15000));
    auto deliveredGens = std::make_shared<std::vector<std::uint64_t>>();
    auto interactiveRanBeforeBatch = std::make_shared<std::atomic<bool>>(false);
    // Also enqueue an InteractiveAnalysis probe to record exact worker execution order
    ct::imaging::JobSubmission probe;
    probe.lane = ct::imaging::JobLane::InteractiveAnalysis;
    probe.receiver = &receiver;
    probe.work = [executionOrder, &orderMu, batch1Started, interactiveRanBeforeBatch](
                     const ct::imaging::JobExecutionContext &, ct::imaging::JobOutcome &o) {
        interactiveRanBeforeBatch->store(!batch1Started->load());
        std::lock_guard<std::mutex> lk(orderMu);
        executionOrder->push_back(QStringLiteral("interactive-probe"));
        o.ok = true;
    };
    ASSERT_TRUE(isolatedRt.submit(std::move(probe)).valid());

    for (std::uint64_t g = 1; g <= 5; ++g) {
        ct::imaging::DisplayPreparationService::requestDisplayMapping(
            isolatedRt, docInst, 1, g, buf,
            {15000.0 + static_cast<double>(g) * 100.0, 20000.0, 1.0, false},
            &receiver,
            [deliveredGens](ct::imaging::PreparedDisplayResult r) {
                deliveredGens->push_back(r.mappingGeneration);
            });
    }

    gateRelease->store(true);
    ASSERT_TRUE(pumpUntil([&]() {
        std::lock_guard<std::mutex> lk(orderMu);
        return executionOrder->size() >= 3 && !deliveredGens->empty();
    }));

    ASSERT_EQ(deliveredGens->size(), 1u) << "Pending display mapping requests for same doc must coalesce";
    EXPECT_EQ((*deliveredGens)[0], 5u) << "Coalesced queue must keep only the latest mapping generation";
    EXPECT_TRUE(interactiveRanBeforeBatch->load()) << "InteractiveAnalysis lane must preempt queued BackgroundBatch";
    {
        std::lock_guard<std::mutex> lk(orderMu);
        ASSERT_EQ(executionOrder->size(), 3u);
        EXPECT_EQ((*executionOrder)[0], QStringLiteral("interactive-probe"));
        EXPECT_EQ((*executionOrder)[1], QStringLiteral("batch-1"));
        EXPECT_EQ((*executionOrder)[2], QStringLiteral("batch-2"));
    }
    isolatedRt.shutdownBlocking();
}

// ============================================================================
// Phase 4: Unified Scheduling, Thread Cap & Controlled Parallel Equivalence
// ============================================================================

TEST(CtImagePipeline, OperatorThreadCapFormulaAndOneTimeGlobalSetup) {
    using ct::imaging::ImageProcessingRuntime;
    EXPECT_EQ(ImageProcessingRuntime::computeOperatorThreadCap(1), 1);
    EXPECT_EQ(ImageProcessingRuntime::computeOperatorThreadCap(2), 1);
    EXPECT_EQ(ImageProcessingRuntime::computeOperatorThreadCap(4), 1);
    EXPECT_EQ(ImageProcessingRuntime::computeOperatorThreadCap(5), 1);
    EXPECT_EQ(ImageProcessingRuntime::computeOperatorThreadCap(8), 2);
    EXPECT_EQ(ImageProcessingRuntime::computeOperatorThreadCap(12), 3);
    EXPECT_EQ(ImageProcessingRuntime::computeOperatorThreadCap(16), 4);
    EXPECT_EQ(ImageProcessingRuntime::computeOperatorThreadCap(32), 10);

    const int expectedCap = ImageProcessingRuntime::computeOperatorThreadCap(
        std::max(1u, std::thread::hardware_concurrency()));
    EXPECT_EQ(ImageProcessingRuntime::configureGlobalOperatorThreadCapOnce(), expectedCap);
    EXPECT_EQ(cv::getNumThreads(), expectedCap);
}

TEST(CtImagePipeline, LargeKernelMedianParallelMatchesSingleThreadReferenceAndHonorsCancel) {
    cv::Mat src(96, 96, CV_16UC1);
    for (int y = 0; y < src.rows; ++y) {
        auto *row = src.ptr<std::uint16_t>(y);
        for (int x = 0; x < src.cols; ++x) {
            row[x] = static_cast<std::uint16_t>(((x * 257 + y * 509) ^ (x * y * 13)) & 0xFFFF);
        }
    }

    auto algo = ct::proc::ImageFilterRegistry::instance().find(QStringLiteral("denoise.median"));
    ASSERT_NE(algo, nullptr);
    const ct::proc::FilterParameterMap params{{QStringLiteral("radius"), 3}}; // 7x7 large kernel 16-bit

    // Parallel result under current OpenCV thread cap
    const auto parRes = algo->execute(src, params, {});
    ASSERT_TRUE(parRes.ok);
    ASSERT_EQ(parRes.outputMat.type(), CV_16UC1);

    // Exact scalar single-thread reference
    cv::Mat padded;
    cv::copyMakeBorder(src, padded, 3, 3, 3, 3, cv::BORDER_REFLECT_101);
    cv::Mat ref(src.size(), CV_16UC1);
    std::vector<std::uint16_t> win(49);
    for (int y = 0; y < src.rows; ++y) {
        auto *outRow = ref.ptr<std::uint16_t>(y);
        for (int x = 0; x < src.cols; ++x) {
            int k = 0;
            for (int dy = 0; dy < 7; ++dy) {
                const auto *p = padded.ptr<std::uint16_t>(y + dy) + x;
                for (int dx = 0; dx < 7; ++dx) win[static_cast<std::size_t>(k++)] = p[dx];
            }
            std::nth_element(win.begin(), win.begin() + 24, win.end());
            outRow[x] = win[24];
        }
    }
    EXPECT_DOUBLE_EQ(cv::norm(parRes.outputMat, ref, cv::NORM_INF), 0.0)
        << "Controlled parallel 7x7 16-bit median must match scalar reference bit-for-bit";

    // Pre-canceled context must abort cleanly
    std::atomic<bool> cancelFlag{true};
    ct::proc::FilterExecutionContext cctx;
    cctx.cancel = &cancelFlag;
    const auto canRes = algo->execute(src, params, cctx);
    EXPECT_TRUE(canRes.canceled);
    EXPECT_FALSE(canRes.ok);
}

TEST(CtImagePipeline, ParallelStatsLutAndFusedCalibMatchScalarReference) {
    cv::Mat src16(320, 320, CV_16UC1);
    cv::Mat dark32(320, 320, CV_32FC1);
    cv::Mat gain32(320, 320, CV_32FC1);
    for (int y = 0; y < src16.rows; ++y) {
        auto *sRow = src16.ptr<std::uint16_t>(y);
        auto *dRow = dark32.ptr<float>(y);
        auto *gRow = gain32.ptr<float>(y);
        for (int x = 0; x < src16.cols; ++x) {
            sRow[x] = static_cast<std::uint16_t>((x * 193 + y * 97) % 65536);
            dRow[x] = static_cast<float>((x + y) % 500);
            gRow[x] = 0.85f + 0.30f * static_cast<float>(x) / 320.0f;
        }
    }

    // 1. Fused parallel flat+dark calibration matches reference float pipeline within <= 1 ADU
    const cv::Mat fused = ct::proc::applyFlatCorrection(src16, dark32, gain32);
    cv::Mat ref32;
    src16.convertTo(ref32, CV_32F);
    ref32 -= dark32;
    cv::threshold(ref32, ref32, 0.0, 0.0, cv::THRESH_TOZERO);
    ref32 = ref32.mul(gain32);
    cv::threshold(ref32, ref32, 0.0, 0.0, cv::THRESH_TOZERO);
    cv::threshold(ref32, ref32, 65535.0, 65535.0, cv::THRESH_TRUNC);
    cv::Mat ref16;
    ref32.convertTo(ref16, CV_16U);
    EXPECT_LE(cv::norm(fused, ref16, cv::NORM_INF), 1.0);

    // 2. Parallel computeBufferStats matches exact scalar sum/min/max/histogram count
    auto buf = ct::imaging::ImageBuffer::fromCvMatCopy(src16, 16);
    const auto st = ct::imaging::computeBufferStats(buf, 256);
    ASSERT_TRUE(st.valid);
    std::uint64_t totalBinCount = 0;
    for (auto c : st.hist256) totalBinCount += c;
    EXPECT_EQ(totalBinCount, static_cast<std::uint64_t>(320 * 320));
    double scalarMin = 65535.0, scalarMax = 0.0, scalarSum = 0.0;
    for (int y = 0; y < 320; ++y) {
        const auto *r = src16.ptr<std::uint16_t>(y);
        for (int x = 0; x < 320; ++x) {
            scalarMin = std::min(scalarMin, static_cast<double>(r[x]));
            scalarMax = std::max(scalarMax, static_cast<double>(r[x]));
            scalarSum += r[x];
        }
    }
    EXPECT_DOUBLE_EQ(st.minVal, scalarMin);
    EXPECT_DOUBLE_EQ(st.maxVal, scalarMax);
    EXPECT_NEAR(st.meanVal, scalarSum / (320.0 * 320.0), 1e-6);

    // 3. Parallel renderDisplayImage matches scalar mapping bit-for-bit
    const ct::imaging::DisplayMappingParams mp{30000.0, 40000.0, 1.4, true};
    const QImage parDisp = ct::imaging::DisplayPreparationService::renderDisplayImage(buf, mp);
    ASSERT_EQ(parDisp.size(), QSize(320, 320));
    const double low = mp.center - mp.width * 0.5;
    const double invW = 1.0 / mp.width;
    const double invG = 1.0 / mp.gamma;
    for (int y = 0; y < 320; y += 17) {
        const auto *sRow = src16.ptr<std::uint16_t>(y);
        const auto *dRow = parDisp.constScanLine(y);
        for (int x = 0; x < 320; x += 19) {
            double m = (static_cast<double>(sRow[x]) - low) * invW;
            m = std::clamp(m, 0.0, 1.0);
            if (m > 0.0 && m < 1.0) m = std::pow(m, invG);
            m = 1.0 - m;
            const auto expected = static_cast<quint8>(m * 255.0 + 0.5);
            EXPECT_EQ(dRow[x], expected);
        }
    }
}

// ============================================================================
// Phase 5: Unsaved Protection, Atomic Lossless Save + Verify & Batch Close Guard
// ============================================================================

TEST(CtImagePipeline, LosslessSavePreservesWorkingPixelsDuringCompareRawAndProtectsSource) {
    QTemporaryDir dir;
    const QString origPath = dir.filePath(QStringLiteral("source_orig.png"));
    ASSERT_TRUE(makeConstant16(64, 64, 1500).save(origPath, "PNG"));

    ct::ImageWindow w(QStringLiteral("doc.save.verify"));
    QString err;
    ASSERT_TRUE(w.openFile(origPath, QStringLiteral("SourceOrig"), &err)) << err.toStdString();
    EXPECT_FALSE(w.isDirty());

    // Apply working pixel edit -> becomes dirty with ' *'
    w.commitExternalResultUndoable(makeConstant16(64, 64, 9200),
                                   QStringLiteral("Edit1"), QStringLiteral("Edit1"));
    EXPECT_TRUE(w.isDirty());
    EXPECT_TRUE(w.displayTitle().endsWith(QStringLiteral(" *")));

    // Toggle "原图对比" ON — save must STILL save WORKING pixels (9200), NEVER raw (1500)!
    w.setCompareRaw(true);
    ASSERT_TRUE(w.isComparingRaw());

    // 1. Overwriting original source file MUST be refused!
    QString overwriteErr;
    EXPECT_FALSE(w.saveWorkingLosslessSync(origPath, &overwriteErr));
    EXPECT_FALSE(overwriteErr.isEmpty());
    EXPECT_TRUE(w.isDirty());

    // 2. Lossy / DisplayedImage export MUST NOT clear working dirty flag!
    const QString jpgPath = dir.filePath(QStringLiteral("export_display.jpg"));
    ASSERT_TRUE(w.saveImageToPath(jpgPath, ct::ImageSaveContent::DisplayedImage, &err)) << err.toStdString();
    EXPECT_TRUE(w.isDirty()) << "Displayed/lossy export must never clear unsaved working state";

    // 3. Async lossless save to .tif via FileIo lane commits, read-back verifies, and clears dirty!
    const QString derivedPath = dir.filePath(QStringLiteral("source_processed.tif"));
    auto saveDone = std::make_shared<std::atomic<bool>>(false);
    auto saveOk = std::make_shared<std::atomic<bool>>(false);
    w.saveWorkingLosslessAsync(derivedPath, [saveDone, saveOk](bool ok, const QString &) {
        saveOk->store(ok);
        saveDone->store(true);
    });
    ASSERT_TRUE(pumpUntil([saveDone]() { return saveDone->load(); }));
    EXPECT_TRUE(saveOk->load());
    EXPECT_FALSE(w.isDirty());
    EXPECT_FALSE(w.displayTitle().endsWith(QStringLiteral(" *")));

    // Verify saved .tif on disk contains WORKING pixel value 9200 (unaffected by CompareRaw!)
    ct::io::LoadedCtImage readBack;
    ASSERT_TRUE(ct::io::loadCtImageFile(derivedPath, &readBack, &err)) << err.toStdString();
    ASSERT_EQ(readBack.image.format(), QImage::Format_Grayscale16);
    EXPECT_EQ(*reinterpret_cast<const quint16 *>(readBack.image.constScanLine(0)), 9200);

    // Original source file remains 100% untouched (1500)!
    ct::io::LoadedCtImage origReadBack;
    ASSERT_TRUE(ct::io::loadCtImageFile(origPath, &origReadBack, &err)) << err.toStdString();
    EXPECT_EQ(*reinterpret_cast<const quint16 *>(origReadBack.image.constScanLine(0)), 1500);
}

TEST(CtImagePipeline, BatchClosePartialSaveThenCancelPreservesSavedFileAndAbortsClose) {
    QTemporaryDir dir;
    workbench::ApplicationInfo appInfo;
    appInfo.organizationId = QStringLiteral("ctstudio-test");
    appInfo.applicationId = QStringLiteral("ctstudio-batch-close-test");
    appInfo.displayName = QStringLiteral("CTStudio-BatchClose");
    appInfo.version = QStringLiteral("1.0.0");
    workbench::WorkbenchShell shell(appInfo);
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(images));

    const QString id1 = images.openInMemoryResultImage(makeConstant16(32, 32, 3100), QStringLiteral("DocOne"));
    const QString id2 = images.openInMemoryResultImage(makeConstant16(32, 32, 4200), QStringLiteral("DocTwo"));
    auto *w1 = dynamic_cast<ct::ImageWindow *>(shell.documentWidget(id1));
    auto *w2 = dynamic_cast<ct::ImageWindow *>(shell.documentWidget(id2));
    ASSERT_NE(w1, nullptr);
    ASSERT_NE(w2, nullptr);
    ASSERT_TRUE(w1->isDirty());
    ASSERT_TRUE(w2->isDirty());

    const QString savedPath1 = dir.filePath(QStringLiteral("doc1_saved.tif"));

    // Select BOTH dirty docs to save; doc1 succeeds, doc2 cancels -> close MUST abort, doc1 file retained!
    images.onUnsavedPromptOverride = [&](const std::vector<ct::UnsavedDocumentEntry> &entries,
                                         workbench::DocumentCloseReason) {
        ct::UnsavedPromptResult r;
        r.action = ct::UnsavedPromptAction::SaveSelectedAndClose;
        for (const auto &e : entries) r.selectedIdsToSave.append(e.documentId);
        return r;
    };
    images.onSaveDocumentOverride = [&](ct::ImageWindow *win,
                                        std::function<void(bool, bool, const QString &)> cb) {
        if (win == w1) {
            win->saveWorkingLosslessAsync(savedPath1, [cb = std::move(cb)](bool ok, const QString &err) {
                cb(ok, false, err);
            });
        } else {
            // Simulate user canceling Save-As on the second document
            cb(false, true, QString());
        }
    };

    auto batchDone = std::make_shared<std::atomic<bool>>(false);
    auto batchClosed = std::make_shared<std::atomic<bool>>(true);
    shell.closeDocuments({id1, id2}, workbench::DocumentCloseReason::BatchDocuments,
                         [batchDone, batchClosed](bool closed) {
                             batchClosed->store(closed);
                             batchDone->store(true);
                         });
    ASSERT_TRUE(pumpUntil([batchDone]() { return batchDone->load(); }));

    EXPECT_FALSE(batchClosed->load()) << "Cancel on 2nd doc must abort entire batch close";
    EXPECT_EQ(shell.documentIds().size(), 2) << "No target document may be destroyed when batch close aborts";
    EXPECT_FALSE(w1->isDirty()) << "Already-saved 1st document stays clean";
    EXPECT_TRUE(w2->isDirty()) << "Canceled 2nd document stays dirty";
    EXPECT_TRUE(QFile::exists(savedPath1)) << "Previously saved file must be retained on disk";

    // Now test save failure (attempting to overwrite source / invalid ext) also aborts close!
    images.onSaveDocumentOverride = [&](ct::ImageWindow *win,
                                        std::function<void(bool, bool, const QString &)> cb) {
        win->saveWorkingLosslessAsync(dir.filePath(QStringLiteral("bad.jpg")),
                                      [cb = std::move(cb)](bool ok, const QString &err) {
                                          cb(ok, false, err);
                                      });
    };
    batchDone->store(false);
    batchClosed->store(true);
    shell.closeDocument(id2, [batchDone, batchClosed](bool closed) {
        batchClosed->store(closed);
        batchDone->store(true);
    });
    ASSERT_TRUE(pumpUntil([batchDone]() { return batchDone->load(); }));
    EXPECT_FALSE(batchClosed->load()) << "Save failure must abort close";
    EXPECT_NE(shell.documentWidget(id2), nullptr);
    EXPECT_TRUE(w2->isDirty());
}

TEST(CtImagePipeline, SavedMemoryDocRestoresViaFileWhileDiscardedTransientDoesNot) {
    QTemporaryDir dir;
    workbench::ApplicationInfo appInfo;
    appInfo.organizationId = QStringLiteral("ctstudio-test");
    appInfo.applicationId = QStringLiteral("ctstudio-restore-mem-test");
    appInfo.displayName = QStringLiteral("CTStudio-RestoreMem");
    appInfo.version = QStringLiteral("1.0.0");
    workbench::WorkbenchShell shell(appInfo);
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(images));

    const QString idSaved = images.openInMemoryResultImage(makeConstant16(32, 32, 7777), QStringLiteral("MemSaved"));
    const QString idTransient = images.openInMemoryResultImage(makeConstant16(32, 32, 8888), QStringLiteral("MemTemp"));
    auto *wSaved = dynamic_cast<ct::ImageWindow *>(shell.documentWidget(idSaved));
    ASSERT_NE(wSaved, nullptr);

    const QString outPath = dir.filePath(QStringLiteral("persisted_mem.tif"));
    QString err;
    ASSERT_TRUE(wSaved->saveWorkingLosslessSync(outPath, &err)) << err.toStdString();
    EXPECT_FALSE(wSaved->isDirty());
    EXPECT_EQ(wSaved->sourceKind(), ct::ImageWindow::SourceKind::File);

    // Discard transient memory docs during exit before saving layout
    images.discardTransientMemoryDocumentsForExit();
    EXPECT_EQ(shell.documentIds(), QStringList{idSaved});
    ASSERT_TRUE(shell.saveLayout(&err)) << err.toStdString();

    // Clear and restore layout -> saved memory doc restores from persisted .tif; discarded doc is gone!
    bool restored = false;
    shell.restoreLayout([&restored, &err](bool ok, const QString &e) { restored = ok; err = e; });
    ASSERT_TRUE(restored) << err.toStdString();
    EXPECT_EQ(shell.documentIds(), QStringList{idSaved});
    auto *wRestored = dynamic_cast<ct::ImageWindow *>(shell.documentWidget(idSaved));
    ASSERT_NE(wRestored, nullptr);
    EXPECT_TRUE(wRestored->hasImage());
    EXPECT_EQ(readPixel00(*wRestored), 7777);
    EXPECT_FALSE(wRestored->isDirty());
}

// ============================================================================
// Audit Review Regressions (R1 - R6 + ScratchBufferPool Production Reuse)
// ============================================================================

TEST(CtImagePipeline, R1_CloseGuardAbortsOnConcurrentSaveBatchAndPromptMutations) {
    QTemporaryDir dir;
    workbench::ApplicationInfo appInfo;
    appInfo.organizationId = QStringLiteral("ctstudio-test");
    appInfo.applicationId = QStringLiteral("ctstudio-r1-close-race");
    appInfo.displayName = QStringLiteral("CTStudio-R1");
    appInfo.version = QStringLiteral("1.0.0");
    workbench::WorkbenchShell shell(appInfo);
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(images));

    // --- R1a: Single document receives new pixels (9200) while async save (3100) is in flight ---
    const QString id1 = images.openInMemoryResultImage(makeConstant16(64, 64, 3100), QStringLiteral("R1Doc1"));
    auto *w1 = dynamic_cast<ct::ImageWindow *>(shell.documentWidget(id1));
    ASSERT_NE(w1, nullptr);
    ASSERT_TRUE(w1->isDirty());

    const QString out1 = dir.filePath(QStringLiteral("r1a_doc1.tif"));
    images.onUnsavedPromptOverride = [](const std::vector<ct::UnsavedDocumentEntry> &entries,
                                        workbench::DocumentCloseReason) {
        ct::UnsavedPromptResult r;
        r.action = ct::UnsavedPromptAction::SaveSelectedAndClose;
        for (const auto &e : entries) r.selectedIdsToSave.append(e.documentId);
        return r;
    };
    images.onSaveDocumentOverride = [out1](ct::ImageWindow *win,
                                           std::function<void(bool, bool, const QString &)> cb) {
        // Real async lossless save (captures workingBuffer 3100)
        win->saveWorkingLosslessAsync(out1, [cb = std::move(cb)](bool ok, const QString &err) {
            cb(ok, false, err);
        });
        // Immediately mutate pixels to 9200 while FileIo write is in flight!
        win->commitExternalResultUndoable(makeConstant16(64, 64, 9200),
                                          QStringLiteral("ConcurrentEdit"), QStringLiteral("9200"));
    };

    auto done = std::make_shared<std::atomic<bool>>(false);
    auto closed = std::make_shared<std::atomic<bool>>(true);
    shell.closeDocument(id1, [done, closed](bool ok) {
        closed->store(ok);
        done->store(true);
    });
    ASSERT_TRUE(pumpUntil([done]() { return done->load(); }));
    EXPECT_FALSE(closed->load()) << "R1a: Close MUST abort when new pixels arrive during async save!";
    ASSERT_NE(shell.documentWidget(id1), nullptr);
    EXPECT_EQ(readPixel00(*w1), 9200);
    EXPECT_TRUE(w1->isDirty());
    // Old 3100 file written to disk must be preserved intact
    ct::io::LoadedCtImage disk1;
    QString loadErr;
    ASSERT_TRUE(ct::io::loadCtImageFile(out1, &disk1, &loadErr)) << loadErr.toStdString();
    EXPECT_EQ(*reinterpret_cast<const quint16 *>(disk1.image.constScanLine(0)), 3100);

    // --- R1b: Batch close where Doc1 saves cleanly, then gets modified while Doc2 saves ---
    const QString id2 = images.openInMemoryResultImage(makeConstant16(64, 64, 4100), QStringLiteral("R1Doc2"));
    auto *w2 = dynamic_cast<ct::ImageWindow *>(shell.documentWidget(id2));
    ASSERT_NE(w2, nullptr);

    const QString out1b = dir.filePath(QStringLiteral("r1b_doc1.tif"));
    const QString out2b = dir.filePath(QStringLiteral("r1b_doc2.tif"));
    images.onSaveDocumentOverride = [w1, id1, out1b, out2b](
                                        ct::ImageWindow *win,
                                        std::function<void(bool, bool, const QString &)> cb) {
        if (win->id() == id1) {
            win->saveWorkingLosslessAsync(out1b, [cb = std::move(cb)](bool ok, const QString &err) {
                cb(ok, false, err);
            });
        } else {
            // While Doc2 is saving, mutate already-saved Doc1 again!
            win->saveWorkingLosslessAsync(out2b, [w1, cb = std::move(cb)](bool ok, const QString &err) {
                if (w1) {
                    w1->commitExternalResultUndoable(makeConstant16(64, 64, 7777),
                                                     QStringLiteral("LateBatchEdit"), QStringLiteral("7777"));
                }
                cb(ok, false, err);
            });
        }
    };

    done->store(false);
    closed->store(true);
    shell.closeDocuments({id1, id2}, workbench::DocumentCloseReason::BatchDocuments,
                         [done, closed](bool ok) {
                             closed->store(ok);
                             done->store(true);
                         });
    ASSERT_TRUE(pumpUntil([done]() { return done->load(); }));
    EXPECT_FALSE(closed->load()) << "R1b: Batch close MUST abort when an already-saved doc becomes dirty again!";
    EXPECT_NE(shell.documentWidget(id1), nullptr);
    EXPECT_NE(shell.documentWidget(id2), nullptr);
    EXPECT_EQ(readPixel00(*w1), 7777);
    EXPECT_TRUE(w1->isDirty());
    EXPECT_FALSE(w2->isDirty());
    EXPECT_TRUE(QFile::exists(out1b));
    EXPECT_TRUE(QFile::exists(out2b));

    // --- R1c: Mutation during modal prompt nested event loop aborts even DiscardAll ---
    images.onUnsavedPromptOverride = [w1](const std::vector<ct::UnsavedDocumentEntry> &,
                                          workbench::DocumentCloseReason) {
        w1->commitExternalResultUndoable(makeConstant16(64, 64, 8333),
                                         QStringLiteral("PromptLoopEdit"), QStringLiteral("8333"));
        ct::UnsavedPromptResult r;
        r.action = ct::UnsavedPromptAction::DiscardAll;
        return r;
    };
    images.onSaveDocumentOverride = nullptr;
    done->store(false);
    closed->store(true);
    shell.closeDocument(id1, [done, closed](bool ok) {
        closed->store(ok);
        done->store(true);
    });
    ASSERT_TRUE(pumpUntil([done]() { return done->load(); }));
    EXPECT_FALSE(closed->load()) << "R1c: Modification during modal prompt MUST abort close!";
    EXPECT_NE(shell.documentWidget(id1), nullptr);
    EXPECT_EQ(readPixel00(*w1), 8333);
}

TEST(CtImagePipeline, R2_StaleQueuedLiveCallbackNeverOverwritesStaticOrRebuiltWindow) {
    QTemporaryDir dir;
    const QString pngPath = dir.filePath(QStringLiteral("static_9000.png"));
    ASSERT_TRUE(makeConstant16(32, 32, 9000).save(pngPath, "PNG"));

    const QString rawPath = dir.filePath(QStringLiteral("static_7000.raw"));
    {
        QFile rf(rawPath);
        ASSERT_TRUE(rf.open(QIODevice::WriteOnly));
        std::vector<std::uint16_t> rawPixels(32 * 32, 7000);
        rf.write(reinterpret_cast<const char *>(rawPixels.data()),
                 static_cast<qint64>(rawPixels.size() * sizeof(std::uint16_t)));
    }

    auto makeLiveInput = [](std::uint16_t val, std::uint64_t seq) {
        auto vec = std::make_shared<std::vector<std::uint16_t>>(32 * 32, val);
        ct::imaging::LivePreviewInput in;
        in.rawBuffer = ct::imaging::ImageBuffer::wrapMono16Owner(32, 32, 16, vec);
        in.identity.runId = "r2-run";
        in.identity.pairId = 0;
        in.identity.epoch = 1;
        in.identity.sampleSequence = seq;
        in.streamTitle = QStringLiteral("LiveR2");
        return in;
    };

    // --- R2a: Queued live callback after openFile(PNG) MUST NOT overwrite 9000 ---
    {
        ct::ImageWindow w(QStringLiteral("r2.file"));
        w.submitLiveStreamPacket(makeLiveInput(1111, 1));
        // Wait for worker to finish WITHOUT pumping Qt events!
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (w.livePipelineStats().processedFrames < 1 &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
        }
        ASSERT_GE(w.livePipelineStats().processedFrames, 1u);

        QString err;
        ASSERT_TRUE(w.openFile(pngPath, QStringLiteral("Static9000"), &err)) << err.toStdString();
        EXPECT_FALSE(w.isLiveStream());
        EXPECT_EQ(readPixel00(w), 9000);

        // Now pump Qt events — stale live callback must be completely ignored!
        QApplication::processEvents();
        std::this_thread::sleep_for(15ms);
        QApplication::processEvents();

        EXPECT_FALSE(w.isLiveStream());
        EXPECT_EQ(readPixel00(w), 9000);
    }

    // --- R2b: Queued live callback after openInMemoryImage & openRawFile ---
    {
        ct::ImageWindow w(QStringLiteral("r2.mem"));
        w.submitLiveStreamPacket(makeLiveInput(2222, 1));
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (w.livePipelineStats().processedFrames < 1 &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
        }
        ASSERT_GE(w.livePipelineStats().processedFrames, 1u);

        w.openInMemoryImage(makeConstant16(32, 32, 8888), QStringLiteral("Mem8888"));
        QApplication::processEvents();
        std::this_thread::sleep_for(15ms);
        QApplication::processEvents();
        EXPECT_FALSE(w.isLiveStream());
        EXPECT_EQ(readPixel00(w), 8888);

        // Same for openRawFile
        w.submitLiveStreamPacket(makeLiveInput(3333, 2));
        const auto deadline2 = std::chrono::steady_clock::now() + 3s;
        while (w.livePipelineStats().processedFrames < 1 &&
               std::chrono::steady_clock::now() < deadline2) {
            std::this_thread::sleep_for(1ms);
        }
        ct::io::RawImportOptions opts;
        opts.width = 32;
        opts.height = 32;
        opts.pixelType = ct::io::RawPixelType::UInt16;
        opts.bigEndian = false;
        QString err;
        ASSERT_TRUE(w.openRawFile(rawPath, opts, QStringLiteral("Raw7000"), &err)) << err.toStdString();
        QApplication::processEvents();
        std::this_thread::sleep_for(15ms);
        QApplication::processEvents();
        EXPECT_FALSE(w.isLiveStream());
        EXPECT_EQ(readPixel00(w), 7000);
    }

    // --- R2c: Rebuilt pipeline session rejects old queued callback, accepts new session ---
    {
        ct::ImageWindow w(QStringLiteral("r2.rebuild"));
        w.submitLiveStreamPacket(makeLiveInput(1111, 1));
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (w.livePipelineStats().processedFrames < 1 &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
        }
        w.openInMemoryImage(makeConstant16(32, 32, 9000), QStringLiteral("StaticBetween"));
        // Rebuild a fresh LivePreviewPipeline immediately before draining old Qt events
        w.submitLiveStreamPacket(makeLiveInput(5555, 1));
        ASSERT_TRUE(pumpUntil([&]() { return w.isLiveStream() && readPixel00(w) == 5555; }));
        QApplication::processEvents();
        EXPECT_EQ(readPixel00(w), 5555);
    }
}

TEST(CtImagePipeline, R3_MultiDocumentHeavyQueueBoundsPendingToOnePerDocAndFreesBuffers) {
    ct::imaging::ImageProcessingRuntime rt;
    const std::uint64_t docA = ct::imaging::ImageProcessingRuntime::allocateDocumentInstanceId();
    const std::uint64_t docB = ct::imaging::ImageProcessingRuntime::allocateDocumentInstanceId();
    const std::uint64_t docC = ct::imaging::ImageProcessingRuntime::allocateDocumentInstanceId();

    std::promise<void> aStartedP, releaseAP;
    auto aStartedF = aStartedP.get_future();
    auto releaseAF = releaseAP.get_future().share();

    // Block HeavyOffline lane with Doc A
    {
        ct::imaging::JobSubmission subA;
        subA.lane = ct::imaging::JobLane::HeavyOffline;
        subA.documentInstanceId = docA;
        subA.work = [&aStartedP, releaseAF](const ct::imaging::JobExecutionContext &,
                                            ct::imaging::JobOutcome &out) {
            aStartedP.set_value();
            releaseAF.wait();
            out.ok = true;
        };
        ASSERT_TRUE(rt.submit(std::move(subA)).valid());
    }
    ASSERT_EQ(aStartedF.wait_for(3s), std::future_status::ready);

    // Submit 5 HeavyOffline requests for Doc B while Doc A occupies the heavy lane
    std::atomic<int> bExecuted{0};
    std::atomic<int> bLastExecutedIdx{0};
    std::atomic<int> bCanceledCallbacks{0};
    std::vector<std::weak_ptr<std::vector<std::uint16_t>>> bBufWeaks;

    for (int i = 1; i <= 5; ++i) {
        auto owner = std::make_shared<std::vector<std::uint16_t>>(16 * 16, static_cast<std::uint16_t>(i));
        bBufWeaks.push_back(owner);
        auto buf = ct::imaging::ImageBuffer::wrapMono16Owner(16, 16, 16, owner);

        ct::imaging::JobSubmission subB;
        subB.lane = ct::imaging::JobLane::HeavyOffline;
        subB.documentInstanceId = docB;
        subB.inputBuffer = buf;
        subB.work = [i, buf, &bExecuted, &bLastExecutedIdx](const ct::imaging::JobExecutionContext &,
                                                            ct::imaging::JobOutcome &out) {
            ++bExecuted;
            bLastExecutedIdx.store(i);
            out.ok = !buf.isNull();
        };
        subB.onCompleted = [&bCanceledCallbacks](const ct::imaging::JobOutcome &out) {
            if (out.canceled) ++bCanceledCallbacks;
        };
        ASSERT_TRUE(rt.submit(std::move(subB)).valid());
    }

    // Must have AT MOST 1 pending heavy job for Doc B, 4 canceled callbacks delivered immediately,
    // and all 4 replaced input buffers ALREADY released before Doc A even finishes!
    EXPECT_EQ(rt.diagnostics().pendingHeavyJobs, 1);
    EXPECT_EQ(bCanceledCallbacks.load(), 4);
    for (int i = 0; i < 4; ++i) {
        EXPECT_TRUE(bBufWeaks[static_cast<std::size_t>(i)].expired())
            << "Replaced pending input buffer #" << (i + 1) << " must be freed immediately";
    }
    EXPECT_FALSE(bBufWeaks[4].expired()) << "Latest pending input buffer #5 must stay alive";

    // Interleave Doc C submissions while Doc A is still blocked -> total pending = 2 (1 B + 1 C)
    std::atomic<int> cExecuted{0};
    std::atomic<int> cLastIdx{0};
    std::atomic<int> cDone{0};
    for (int i = 1; i <= 3; ++i) {
        ct::imaging::JobSubmission subC;
        subC.lane = ct::imaging::JobLane::HeavyOffline;
        subC.documentInstanceId = docC;
        subC.work = [i, &cExecuted, &cLastIdx](const ct::imaging::JobExecutionContext &,
                                               ct::imaging::JobOutcome &out) {
            ++cExecuted;
            cLastIdx.store(i);
            out.ok = true;
        };
        subC.onCompleted = [&cDone](const ct::imaging::JobOutcome &out) {
            if (out.ok && !out.canceled) ++cDone;
        };
        ASSERT_TRUE(rt.submit(std::move(subC)).valid());
    }
    EXPECT_EQ(rt.diagnostics().pendingHeavyJobs, 2);

    // Release Doc A -> Doc B executes ONCE (#5), Doc C executes ONCE (#3)!
    releaseAP.set_value();
    ASSERT_TRUE(pumpUntil([&]() { return cDone.load() == 1 && !rt.hasActiveJobs(); }));
    EXPECT_EQ(bExecuted.load(), 1);
    EXPECT_EQ(bLastExecutedIdx.load(), 5);
    EXPECT_EQ(cExecuted.load(), 1);
    EXPECT_EQ(cLastIdx.load(), 3);
    EXPECT_EQ(rt.diagnostics().pendingHeavyJobs, 0);
}

TEST(CtImagePipeline, R4_LiveDisplayMappingVersionPreventsStaleOverwriteAndAutoWlClobber) {
    // --- R4a: Pipeline displayMappingVersion increments independently without resetting temporal filters ---
    {
        auto pipe = ct::imaging::LivePreviewPipeline::create(nullptr);
        ct::imaging::LivePreviewConfig cfg;
        cfg.slidingAverageEnabled = true;
        cfg.slidingAverageWindow = 4;
        cfg.autoWindowInitialized = true;
        cfg.displayParams = {100.0, 100.0, 1.0, false};
        const std::uint64_t procVerBefore = pipe->updateConfig(cfg, true);
        const std::uint64_t mapVerBefore = pipe->currentDisplayMappingVersion();

        std::promise<void> enteredP, resumeP;
        auto enteredF = enteredP.get_future();
        auto resumeF = resumeP.get_future().share();
        pipe->setTestFrameHook([&enteredP, resumeF](const ct::imaging::LivePreviewInput &in) {
            if (in.identity.sampleSequence == 1) {
                enteredP.set_value();
                resumeF.wait();
            }
        });

        std::atomic<std::uint64_t> deliveredMapVer{0};
        std::atomic<double> deliveredCenter{0.0};
        pipe->setReceiver({}, [&](ct::imaging::LivePresentedPacket pkt) {
            deliveredMapVer.store(pkt.displayMappingVersion);
            deliveredCenter.store(pkt.appliedMapping.center);
        });

        auto vec = std::make_shared<std::vector<std::uint16_t>>(32 * 32, 1000);
        ct::imaging::LivePreviewInput in1;
        in1.rawBuffer = ct::imaging::ImageBuffer::wrapMono16Owner(32, 32, 16, vec);
        in1.identity.sampleSequence = 1;
        pipe->submitFrame(in1);
        ASSERT_EQ(enteredF.wait_for(3s), std::future_status::ready);

        // Update display mapping while frame 1 is blocked with center=100
        const std::uint64_t mapVerAfter = pipe->updateDisplayMapping({9000.0, 100.0, 1.0, false}, false, true);
        EXPECT_GT(mapVerAfter, mapVerBefore);
        EXPECT_EQ(pipe->currentConfigVersion(), procVerBefore)
            << "Window/Level change must NEVER bump processing configVersion or reset temporal filters";

        resumeP.set_value();
        ASSERT_TRUE(pumpUntil([&]() { return deliveredMapVer.load() != 0; }));
        EXPECT_EQ(deliveredMapVer.load(), mapVerBefore);
        EXPECT_LT(deliveredMapVer.load(), pipe->currentDisplayMappingVersion());
        EXPECT_DOUBLE_EQ(deliveredCenter.load(), 100.0);
        pipe->requestStopAsync();
        pipe->joinBlocking();
    }

    // --- R4b: Actual ImageWindow UI_MAPPING probe (center 100 -> frame2 queued -> center 9000 -> pump events) ---
    {
        ct::ImageWindow w(QStringLiteral("r4.window"));
        auto makeIn = [](std::uint16_t val, std::uint64_t seq) {
            auto v = std::make_shared<std::vector<std::uint16_t>>(64 * 64, val);
            ct::imaging::LivePreviewInput in;
            in.rawBuffer = ct::imaging::ImageBuffer::wrapMono16Owner(64, 64, 16, v);
            in.identity.runId = "r4-run";
            in.identity.sampleSequence = seq;
            return in;
        };

        // Frame 1 completes and presents
        w.submitLiveStreamPacket(makeIn(1000, 1));
        ASSERT_TRUE(pumpUntil([&]() { return w.isLiveStream() && readPixel00(w) == 1000; }));

        // Set center=100, width=100 -> pixel 1000 maps to display 255
        w.canvas()->applyWindowLevel(100.0, 100.0, 1.0, false);
        EXPECT_EQ(w.canvas()->displayImage().constScanLine(0)[0], 255);

        // Submit Frame 2 and wait for worker to finish WITHOUT pumping UI events
        w.submitLiveStreamPacket(makeIn(1000, 2));
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (w.livePipelineStats().processedFrames < 2 &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
        }
        ASSERT_GE(w.livePipelineStats().processedFrames, 2u);

        // Change window center to 9000 BEFORE consuming Frame 2's queued UI callback -> display is 0!
        w.canvas()->applyWindowLevel(9000.0, 100.0, 1.0, false);
        EXPECT_EQ(w.canvas()->displayImage().constScanLine(0)[0], 0);

        // Pump Qt events — Frame 2 MUST NOT overwrite display back to 255!
        QApplication::processEvents();
        std::this_thread::sleep_for(15ms);
        QApplication::processEvents();
        EXPECT_DOUBLE_EQ(w.canvas()->viewState().center, 9000.0);
        EXPECT_EQ(w.canvas()->displayImage().constScanLine(0)[0], 0)
            << "R4b: Queued live packet with old mapping must NEVER overwrite newer display mapping!";
    }

    // --- R4c: Initial auto-WL encountered manual W/L before first frame callback ran ---
    {
        ct::ImageWindow w(QStringLiteral("r4.autowl"));
        auto v = std::make_shared<std::vector<std::uint16_t>>(64 * 64, 1000);
        ct::imaging::LivePreviewInput in;
        in.rawBuffer = ct::imaging::ImageBuffer::wrapMono16Owner(64, 64, 16, v);
        in.identity.runId = "r4-auto";
        in.identity.sampleSequence = 1;
        w.submitLiveStreamPacket(in);
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (w.livePipelineStats().processedFrames < 1 &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
        }
        // User manually changes W/L & invert before Frame 1's auto-WL callback is processed
        w.canvas()->applyWindowLevel(9000.0, 200.0, 1.0, true);
        ASSERT_TRUE(pumpUntil([&]() { return w.isLiveStream() && readPixel00(w) == 1000; }));
        QApplication::processEvents();
        EXPECT_DOUBLE_EQ(w.canvas()->viewState().center, 9000.0);
        EXPECT_DOUBLE_EQ(w.canvas()->viewState().width, 200.0);
        EXPECT_TRUE(w.canvas()->viewState().invert);
        // Pixel 1000 below window [8900, 9100] with invert=true -> display pixel must be 255!
        EXPECT_EQ(w.canvas()->displayImage().constScanLine(0)[0], 255);
    }
}

TEST(CtImagePipeline, R5_LivePreviewOutputMailboxBoundsBacklogAndDropsCleanlyOnDetach) {
    QObject receiver;
    auto pipe = ct::imaging::LivePreviewPipeline::create(nullptr);
    std::atomic<int> presentedCount{0};
    std::atomic<std::uint64_t> lastSeq{0};
    pipe->setReceiver(&receiver, [&](ct::imaging::LivePresentedPacket pkt) {
        ++presentedCount;
        lastSeq.store(pkt.bundle.identity.sampleSequence);
    });

    // Feed 40 frames synchronously-waited on worker WITHOUT processing Qt events!
    for (std::uint64_t seq = 1; seq <= 40; ++seq) {
        auto v = std::make_shared<std::vector<std::uint16_t>>(32 * 32, static_cast<std::uint16_t>(seq));
        ct::imaging::LivePreviewInput in;
        in.rawBuffer = ct::imaging::ImageBuffer::wrapMono16Owner(32, 32, 16, v);
        in.identity.sampleSequence = seq;
        pipe->submitFrame(std::move(in));
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (pipe->stats().processedFrames < seq &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(500us);
        }
        ASSERT_GE(pipe->stats().processedFrames, seq);
    }

    const auto stBefore = pipe->stats();
    EXPECT_EQ(presentedCount.load(), 0);
    EXPECT_TRUE(stBefore.hasPendingOutput);
    EXPECT_EQ(stBefore.outputDroppedFrames, 39u) << "Mailbox must drop 39 superseded outputs and retain only latest";

    // Now process Qt events -> AT MOST 1 delivery, strictly frame #40 (latest)!
    QApplication::processEvents();
    EXPECT_EQ(presentedCount.load(), 1);
    EXPECT_EQ(lastSeq.load(), 40u);

    // Next: process 20 more frames without pumping UI, then detachReceiver() + stop -> ZERO callbacks!
    presentedCount.store(0);
    for (std::uint64_t seq = 41; seq <= 60; ++seq) {
        auto v = std::make_shared<std::vector<std::uint16_t>>(32 * 32, static_cast<std::uint16_t>(seq));
        ct::imaging::LivePreviewInput in;
        in.rawBuffer = ct::imaging::ImageBuffer::wrapMono16Owner(32, 32, 16, v);
        in.identity.sampleSequence = seq;
        pipe->submitFrame(std::move(in));
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (pipe->stats().processedFrames < seq &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(500us);
        }
    }
    pipe->detachReceiver();
    pipe->requestStopAsync();
    QApplication::processEvents();
    std::this_thread::sleep_for(15ms);
    QApplication::processEvents();
    EXPECT_EQ(presentedCount.load(), 0) << "Detached pipeline must deliver ZERO queued callbacks";
    pipe->joinBlocking();
}

TEST(CtImagePipeline, R6_LargeImageCommitUndoAndEdgeOptionsStayNonBlockingAndRejectLateAnalysis) {
    ct::ImageWindow w(QStringLiteral("r6.large"));
    // 4096x4096 16-bit image + 8 full-frame Rectangle ROIs (exact audit reproduction scale!)
    auto makeLargeBuf = [](std::uint16_t val) {
        auto v = std::make_shared<std::vector<std::uint16_t>>(4096ULL * 4096ULL, val);
        return ct::imaging::ImageBuffer::wrapMono16Owner(4096, 4096, 16, v);
    };
    const auto poolBefore = ct::imaging::ScratchBufferPool::instance().stats();
    w.openInMemoryBuffer(makeLargeBuf(1000), QStringLiteral("Large4K"));

    for (int i = 0; i < 8; ++i) {
        ct::proc::MeasurementItem roi;
        roi.id = w.canvas()->allocateMeasurementId();
        roi.kind = ct::proc::MeasurementKind::Rectangle;
        roi.points = {QPointF(0, 0), QPointF(4095, 4095)};
        w.document()->addMeasurementDirect(std::move(roi));
    }

    const auto buf2000 = makeLargeBuf(2000);
    const auto buf5000 = makeLargeBuf(5000);

    // Measure synchronous UI call time for commit, undo, redo, and edge options on 4K + 8 full ROIs
    QElapsedTimer commitTimer;
    commitTimer.start();
    w.commitExternalBufferUndoable(buf2000, QStringLiteral("CommitA"), QStringLiteral("2000"));
    const qint64 commitMs = commitTimer.elapsed();

    QElapsedTimer undoTimer;
    undoTimer.start();
    ASSERT_TRUE(w.undo());
    const qint64 undoMs = undoTimer.elapsed();

    QElapsedTimer redoTimer;
    redoTimer.start();
    ASSERT_TRUE(w.redo());
    const qint64 redoMs = redoTimer.elapsed();

    QElapsedTimer edgeTimer;
    edgeTimer.start();
    auto eo = w.document()->edgeDetectOptions();
    eo.bandWidthPx = 9;
    w.setEdgeDetectOptionsUndoable(eo);
    const qint64 edgeMs = edgeTimer.elapsed();

    // Must not synchronously scan 8 full-frame 4K masks + stats + LUT on the UI thread!
    EXPECT_LT(commitMs, 50) << "commitExternalBufferUndoable blocked UI for " << commitMs << " ms";
    EXPECT_LT(undoMs, 50) << "undo blocked UI for " << undoMs << " ms";
    EXPECT_LT(redoMs, 50) << "redo blocked UI for " << redoMs << " ms";
    EXPECT_LT(edgeMs, 50) << "setEdgeDetectOptionsUndoable blocked UI for " << edgeMs << " ms";

    // Late analysis rejection: immediately commit 5000 while 2000's analysis is in flight!
    w.commitExternalBufferUndoable(buf5000, QStringLiteral("CommitB"), QStringLiteral("5000"));
    // Verify UI event-loop heartbeat ticks smoothly while 4K background analysis completes!
    int heartbeatTicks = 0;
    QTimer hb;
    hb.setInterval(10);
    QObject::connect(&hb, &QTimer::timeout, &w, [&heartbeatTicks]() { ++heartbeatTicks; });
    hb.start();

    ASSERT_TRUE(pumpUntil([&]() {
        return !w.document()->measurements().empty() &&
               w.document()->measurements().front().roiStats.valid &&
               std::abs(w.document()->measurements().front().roiStats.meanVal - 5000.0) < 1.0 &&
               w.canvas()->displayedBufferId() == w.document()->workingBuffer().bufferId();
    }, 20000));
    hb.stop();

    EXPECT_GT(heartbeatTicks, 0) << "UI heartbeat must stay responsive during 4K background analysis";
    EXPECT_NEAR(w.document()->measurements().front().roiStats.meanVal, 5000.0, 1.0);
    EXPECT_EQ(w.document()->edgeDetectOptions().bandWidthPx, 9);

    // Confirm production ScratchBufferPool actually experienced real reuse hits!
    const auto poolAfter = ct::imaging::ScratchBufferPool::instance().stats();
    EXPECT_GT(poolAfter.hits, poolBefore.hits)
        << "Production display/stats paths must actively reuse ScratchBufferPool leases";
}

TEST(CtImagePipeline, F1_LivePreviewRefreshDoesNotBlockCloseGuardAndCancelKeepsLiveActive) {
    QTemporaryDir dir;
    workbench::ApplicationInfo appInfo;
    appInfo.organizationId = QStringLiteral("ctstudio-test");
    appInfo.applicationId = QStringLiteral("ctstudio-f1-live-close");
    appInfo.displayName = QStringLiteral("CTStudio-F1");
    appInfo.version = QStringLiteral("1.0.0");
    workbench::WorkbenchShell shell(appInfo);
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(images));

    auto makeLiveIn = [](std::uint16_t val, std::uint64_t seq) {
        auto vec = std::make_shared<std::vector<std::uint16_t>>(32 * 32, val);
        ct::imaging::LivePreviewInput in;
        in.rawBuffer = ct::imaging::ImageBuffer::wrapMono16Owner(32, 32, 16, vec);
        in.identity.runId = "f1-run";
        in.identity.pairId = 0;
        in.identity.epoch = 1;
        in.identity.sampleSequence = seq;
        in.streamTitle = QStringLiteral("实时采集");
        return in;
    };

    const QString staticId = images.openInMemoryResultImage(makeConstant16(32, 32, 3100), QStringLiteral("DirtyStatic"));
    const QString liveId = images.newImage();
    auto *staticWin = dynamic_cast<ct::ImageWindow *>(shell.documentWidget(staticId));
    auto *liveWin = dynamic_cast<ct::ImageWindow *>(shell.documentWidget(liveId));
    ASSERT_NE(staticWin, nullptr);
    ASSERT_NE(liveWin, nullptr);
    ASSERT_TRUE(staticWin->isDirty());

    liveWin->submitLiveStreamPacket(makeLiveIn(1111, 1));
    ASSERT_TRUE(pumpUntil([&]() { return liveWin->isLiveStream() && readPixel00(*liveWin) == 1111; }));
    ASSERT_FALSE(liveWin->isDirty());

    // 1. ApplicationExit precheck + DiscardAll while live preview refreshes during prompt MUST proceed!
    images.onUnsavedPromptOverride = [&](const std::vector<ct::UnsavedDocumentEntry> &entries,
                                         workbench::DocumentCloseReason) {
        EXPECT_EQ(entries.size(), 1u);
        const std::uint64_t verBefore = liveWin->contentVersion();
        liveWin->submitLiveStreamPacket(makeLiveIn(2222, 2));
        EXPECT_TRUE(pumpUntil([&]() { return liveWin->contentVersion() > verBefore && readPixel00(*liveWin) == 2222; }));
        ct::UnsavedPromptResult r;
        r.action = ct::UnsavedPromptAction::DiscardAll;
        return r;
    };
    auto done = std::make_shared<std::atomic<bool>>(false);
    auto proceed = std::make_shared<std::atomic<bool>>(false);
    shell.requestClosePrecheck({staticId, liveId}, workbench::DocumentCloseReason::ApplicationExit,
                               [done, proceed](bool ok) {
                                   proceed->store(ok);
                                   done->store(true);
                               });
    ASSERT_TRUE(pumpUntil([done]() { return done->load(); }));
    EXPECT_TRUE(proceed->load()) << "F1: Normal LiveStream frame refresh must NOT block exit precheck";
    EXPECT_FALSE(liveWin->isDirty());

    // 2. Cancel precheck MUST keep live preview uninterrupted and keep both docs open!
    images.onUnsavedPromptOverride = [](const std::vector<ct::UnsavedDocumentEntry> &,
                                        workbench::DocumentCloseReason) {
        ct::UnsavedPromptResult r;
        r.action = ct::UnsavedPromptAction::Cancel;
        return r;
    };
    done->store(false);
    proceed->store(true);
    shell.requestClosePrecheck({staticId, liveId}, workbench::DocumentCloseReason::ApplicationExit,
                               [done, proceed](bool ok) {
                                   proceed->store(ok);
                                   done->store(true);
                               });
    ASSERT_TRUE(pumpUntil([done]() { return done->load(); }));
    EXPECT_FALSE(proceed->load());
    liveWin->submitLiveStreamPacket(makeLiveIn(3333, 3));
    ASSERT_TRUE(pumpUntil([&]() { return liveWin->isLiveStream() && readPixel00(*liveWin) == 3333; }));

    // 3. Safety guard: a brand-new dirty snapshot opened during workspace-wide exit precheck MUST still abort!
    QString extraSnapId;
    images.onUnsavedPromptOverride = [&](const std::vector<ct::UnsavedDocumentEntry> &,
                                         workbench::DocumentCloseReason) {
        extraSnapId = images.openInMemoryResultImage(makeConstant16(32, 32, 4444), QStringLiteral("NewSnap"));
        ct::UnsavedPromptResult r;
        r.action = ct::UnsavedPromptAction::DiscardAll;
        return r;
    };
    done->store(false);
    proceed->store(true);
    shell.requestClosePrecheck({staticId, liveId}, workbench::DocumentCloseReason::ApplicationExit,
                               [done, proceed](bool ok) {
                                   proceed->store(ok);
                                   done->store(true);
                               });
    ASSERT_TRUE(pumpUntil([done]() { return done->load(); }));
    EXPECT_FALSE(proceed->load()) << "Unseen new dirty document during exit precheck must still abort";
    ASSERT_FALSE(extraSnapId.isEmpty());
    // Close the extra snapshot via discard so next test has clean 2-doc state
    images.onUnsavedPromptOverride = [](const std::vector<ct::UnsavedDocumentEntry> &,
                                        workbench::DocumentCloseReason) {
        ct::UnsavedPromptResult r;
        r.action = ct::UnsavedPromptAction::DiscardAll;
        return r;
    };
    done->store(false);
    shell.closeDocument(extraSnapId, [done](bool) { done->store(true); });
    ASSERT_TRUE(pumpUntil([done]() { return done->load(); }));

    // 4. Batch close with SaveSelected while live preview keeps refreshing during BOTH prompt AND async save!
    const QString outPath = dir.filePath(QStringLiteral("f1_static_saved.tif"));
    images.onUnsavedPromptOverride = [&](const std::vector<ct::UnsavedDocumentEntry> &entries,
                                         workbench::DocumentCloseReason) {
        liveWin->submitLiveStreamPacket(makeLiveIn(5555, 4));
        EXPECT_TRUE(pumpUntil([&]() { return readPixel00(*liveWin) == 5555; }));
        ct::UnsavedPromptResult r;
        r.action = ct::UnsavedPromptAction::SaveSelectedAndClose;
        for (const auto &e : entries) r.selectedIdsToSave.append(e.documentId);
        return r;
    };
    images.onSaveDocumentOverride = [outPath, liveWin, makeLiveIn](
                                        ct::ImageWindow *win,
                                        std::function<void(bool, bool, const QString &)> cb) {
        // Trigger another live refresh right while FileIo save is running
        if (liveWin) liveWin->submitLiveStreamPacket(makeLiveIn(6666, 5));
        win->saveWorkingLosslessAsync(outPath, [cb = std::move(cb)](bool ok, const QString &err) {
            cb(ok, false, err);
        });
    };

    done->store(false);
    proceed->store(false);
    shell.closeDocuments({staticId, liveId}, workbench::DocumentCloseReason::BatchDocuments,
                         [done, proceed](bool ok) {
                             proceed->store(ok);
                             done->store(true);
                         });
    ASSERT_TRUE(pumpUntil([done]() { return done->load(); }));
    EXPECT_TRUE(proceed->load()) << "F1: Batch SaveSelected + live refresh must succeed cleanly";
    EXPECT_TRUE(shell.documentIds().isEmpty());
    ct::io::LoadedCtImage rb;
    QString err;
    ASSERT_TRUE(ct::io::loadCtImageFile(outPath, &rb, &err)) << err.toStdString();
    EXPECT_EQ(*reinterpret_cast<const quint16 *>(rb.image.constScanLine(0)), 3100);
}

TEST(CtImagePipeline, F2_RebindOrDetachRebindNeverLetsStaleEpochClearNewReceiverMailbox) {
    ct::imaging::ImageProcessingRuntime rt;
    auto pipe = ct::imaging::LivePreviewPipeline::create(&rt);

    auto submitWaitProcessed = [&](std::uint16_t val, std::uint64_t seq) {
        auto vec = std::make_shared<std::vector<std::uint16_t>>(32 * 32, val);
        ct::imaging::LivePreviewInput in;
        in.rawBuffer = ct::imaging::ImageBuffer::wrapMono16Owner(32, 32, 16, vec);
        in.identity.runId = "f2-rebind";
        in.identity.sampleSequence = seq;
        pipe->submitFrame(std::move(in));
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (pipe->stats().processedFrames < seq &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(500us);
        }
        ASSERT_GE(pipe->stats().processedFrames, seq);
    };

    // Case 1: detachReceiver() + setReceiver(B) while Receiver A's queued notification is STILL pending
    QObject recvA;
    QObject recvB;
    int aCount = 0;
    int bCount = 0;
    std::uint64_t bLastSeq = 0;
    double bLastPixel = 0.0;

    pipe->setReceiver(&recvA, [&](ct::imaging::LivePresentedPacket) { ++aCount; });
    submitWaitProcessed(1000, 1); // Old epoch notification queued on recvA (events NOT pumped!)

    pipe->detachReceiver();
    pipe->setReceiver(&recvB, [&](ct::imaging::LivePresentedPacket pkt) {
        ++bCount;
        bLastSeq = pkt.bundle.identity.sampleSequence;
        pkt.bundle.workingBuffer().samplePixel(0, 0, &bLastPixel);
    });
    submitWaitProcessed(2000, 2); // New epoch notification queued on recvB AFTER recvA's stale one!

    // Pump Qt events: recvA's stale notification runs FIRST and MUST NOT wipe recvB's mailbox!
    QApplication::processEvents();
    std::this_thread::sleep_for(10ms);
    QApplication::processEvents();

    EXPECT_EQ(aCount, 0) << "Detached receiver A must receive 0 callbacks";
    EXPECT_EQ(bCount, 1) << "F2: Rebound receiver B must receive frame 2 (stale epoch must not wipe mailbox)";
    EXPECT_EQ(bLastSeq, 2u);
    EXPECT_DOUBLE_EQ(bLastPixel, 2000.0);
    EXPECT_FALSE(pipe->stats().hasPendingOutput);

    // Case 2: Direct setReceiver(C) rebind WITHOUT detachReceiver() while B's notification is pending
    QObject recvC;
    int cCount = 0;
    std::uint64_t cLastSeq = 0;
    double cLastPixel = 0.0;

    submitWaitProcessed(3000, 3); // Queued on recvB (events NOT pumped!)
    pipe->setReceiver(&recvC, [&](ct::imaging::LivePresentedPacket pkt) {
        ++cCount;
        cLastSeq = pkt.bundle.identity.sampleSequence;
        pkt.bundle.workingBuffer().samplePixel(0, 0, &cLastPixel);
    });
    submitWaitProcessed(4000, 4); // Queued on recvC AFTER recvB's stale notification!

    QApplication::processEvents();
    std::this_thread::sleep_for(10ms);
    QApplication::processEvents();

    EXPECT_EQ(bCount, 1) << "Superseded receiver B must receive 0 additional callbacks";
    EXPECT_EQ(cCount, 1) << "F2: Directly rebound receiver C must receive frame 4 cleanly";
    EXPECT_EQ(cLastSeq, 4u);
    EXPECT_DOUBLE_EQ(cLastPixel, 4000.0);
    EXPECT_FALSE(pipe->stats().hasPendingOutput);

    pipe->detachReceiver();
    pipe->requestStopAsync();
    rt.shutdownBlocking();
}

TEST(CtImagePipeline, P1_SaveCallbackRejectsStaleSourceEpochAfterImageReplacement) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString pathA = dir.filePath(QStringLiteral("src_a.tif"));
    const QString pathB = dir.filePath(QStringLiteral("src_b.tif"));
    const QString outA = dir.filePath(QStringLiteral("out_a.tif"));
    const QString outB = dir.filePath(QStringLiteral("out_b.tif"));

    QImage imgA(64, 64, QImage::Format_Grayscale16);
    imgA.fill(12000);
    QImage imgB(64, 64, QImage::Format_Grayscale16);
    imgB.fill(42000);
    QString err;
    ASSERT_TRUE(ct::io::saveLosslessTiffFile(pathA, imgA, {}, &err)) << err.toStdString();
    ASSERT_TRUE(ct::io::saveLosslessTiffFile(pathB, imgB, {}, &err)) << err.toStdString();

    ct::ImageWindow win(QStringLiteral("p1-epoch-win"));
    ASSERT_TRUE(win.openFile(pathA, QStringLiteral("A"), &err)) << err.toStdString();
    const std::uint64_t epochA = win.document()->sourceEpoch();

    // Block FileIo lane so A's async save stays in flight while we replace the window with B
    auto gateEntered = std::make_shared<std::atomic<bool>>(false);
    auto gateRelease = std::make_shared<std::atomic<bool>>(false);
    ct::imaging::JobSubmission blocker;
    blocker.lane = ct::imaging::JobLane::FileIo;
    blocker.documentId = QStringLiteral("p1-blocker");
    blocker.documentInstanceId = 999901ULL;
    blocker.work = [gateEntered, gateRelease](const ct::imaging::JobExecutionContext &,
                                              ct::imaging::JobOutcome &out) {
        gateEntered->store(true);
        while (!gateRelease->load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        out.ok = true;
    };
    ASSERT_TRUE(ct::imaging::ImageProcessingRuntime::instance().submit(std::move(blocker)).valid());
    ASSERT_TRUE(pumpUntil([gateEntered]() { return gateEntered->load(); }, 3000));

    auto saveADone = std::make_shared<std::atomic<bool>>(false);
    auto saveAOk = std::make_shared<std::atomic<bool>>(true);
    win.saveWorkingLosslessAsync(outA, [saveADone, saveAOk](bool ok, const QString &) {
        saveAOk->store(ok);
        saveADone->store(true);
    });

    // Replace image A with image B in the SAME ImageWindow before A's save callback runs!
    ASSERT_TRUE(win.openFile(pathB, QStringLiteral("B"), &err)) << err.toStdString();
    const std::uint64_t epochB = win.document()->sourceEpoch();
    EXPECT_GT(epochB, epochA) << "Replacing image must advance document sourceEpoch";

    gateRelease->store(true);
    ASSERT_TRUE(pumpUntil([saveADone]() { return saveADone->load(); }, 5000));

    EXPECT_FALSE(saveAOk->load()) << "Stale save callback for replaced image A must be rejected";
    EXPECT_TRUE(win.workingOutputPath().isEmpty())
        << "Stale save callback must NOT overwrite image B's workingOutputPath";
    EXPECT_EQ(QFileInfo(win.sourceDescriptor().value(QStringLiteral("path")).toString()).canonicalFilePath(),
              QFileInfo(pathB).canonicalFilePath())
        << "Layout sourceDescriptor must still point to image B, not A's output";
    EXPECT_FALSE(win.isDirty());

    // Conversely, an ordinary in-place edit on B keeps the SAME sourceEpoch and allows B's save callback!
    auto gate2Entered = std::make_shared<std::atomic<bool>>(false);
    auto gate2Release = std::make_shared<std::atomic<bool>>(false);
    ct::imaging::JobSubmission blocker2;
    blocker2.lane = ct::imaging::JobLane::FileIo;
    blocker2.documentId = QStringLiteral("p1-blocker-2");
    blocker2.documentInstanceId = 999902ULL;
    blocker2.work = [gate2Entered, gate2Release](const ct::imaging::JobExecutionContext &,
                                                 ct::imaging::JobOutcome &out) {
        gate2Entered->store(true);
        while (!gate2Release->load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        out.ok = true;
    };
    ASSERT_TRUE(ct::imaging::ImageProcessingRuntime::instance().submit(std::move(blocker2)).valid());
    ASSERT_TRUE(pumpUntil([gate2Entered]() { return gate2Entered->load(); }, 3000));

    auto saveBDone = std::make_shared<std::atomic<bool>>(false);
    auto saveBOk = std::make_shared<std::atomic<bool>>(false);
    win.saveWorkingLosslessAsync(outB, [saveBDone, saveBOk](bool ok, const QString &) {
        saveBOk->store(ok);
        saveBDone->store(true);
    });

    // Apply an ordinary edit (same sourceEpoch!) while B's save is in flight
    QImage editedB(64, 64, QImage::Format_Grayscale16);
    editedB.fill(48000);
    ASSERT_TRUE(win.document()->commitWorkingBufferUndoable(
        ct::imaging::ImageBuffer::fromQImage(editedB, 16),
        QStringLiteral("测试编辑"), QStringLiteral("编辑"), true));
    EXPECT_EQ(win.document()->sourceEpoch(), epochB) << "Ordinary edit must preserve sourceEpoch";

    gate2Release->store(true);
    ASSERT_TRUE(pumpUntil([saveBDone]() { return saveBDone->load(); }, 5000));
    EXPECT_TRUE(saveBOk->load()) << "Ordinary edit during save must still accept same-epoch save callback";
    EXPECT_EQ(QFileInfo(win.workingOutputPath()).canonicalFilePath(),
              QFileInfo(outB).canonicalFilePath());
    EXPECT_TRUE(win.isDirty()) << "Newer edit after saved buffer stays dirty";
    ASSERT_TRUE(win.undo());
    EXPECT_FALSE(win.isDirty()) << "Undoing back to the saved buffer restores clean state";
}

TEST(CtImagePipeline, P2_ExportDisplayedImageChecksDisplayMappingVersionWhenAnalysisBlocked) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString outPng = dir.filePath(QStringLiteral("displayed_wl.png"));
    const QString outTif = dir.filePath(QStringLiteral("displayed_wl.tif"));

    // Large image (>= 512x512 = 262144 px) triggers asynchronous display mapping on Analysis lane
    QImage large16(512, 512, QImage::Format_Grayscale16);
    large16.fill(32768);

    ct::ImageWindow win(QStringLiteral("p2-export-cache"));
    win.openInMemoryImage(large16, QStringLiteral("Large16"), QStringLiteral("Mono16"));
    ASSERT_TRUE(win.hasImage());
    ASSERT_NE(win.canvas(), nullptr);

    // Initial full-range W/L maps 32768 -> ~128
    win.canvas()->applyWindowLevel(32768.0, 65536.0, 1.0, false);
    ASSERT_TRUE(pumpUntil([&win]() { return win.canvas()->isDisplayMappingCurrent(); }, 3000));
    ASSERT_FALSE(win.canvas()->displayImage().isNull());
    EXPECT_NEAR(win.canvas()->displayImage().constScanLine(0)[0], 128, 2);

    // Block InteractiveAnalysis lane so the next async W/L mapping cannot complete yet
    auto gateEntered = std::make_shared<std::atomic<bool>>(false);
    auto gateRelease = std::make_shared<std::atomic<bool>>(false);
    ct::imaging::JobSubmission blocker;
    blocker.lane = ct::imaging::JobLane::InteractiveAnalysis;
    blocker.documentId = QStringLiteral("p2-analysis-blocker");
    blocker.documentInstanceId = 999903ULL;
    blocker.work = [gateEntered, gateRelease](const ct::imaging::JobExecutionContext &,
                                              ct::imaging::JobOutcome &out) {
        gateEntered->store(true);
        while (!gateRelease->load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        out.ok = true;
    };
    ASSERT_TRUE(ct::imaging::ImageProcessingRuntime::instance().submit(std::move(blocker)).valid());
    ASSERT_TRUE(pumpUntil([gateEntered]() { return gateEntered->load(); }, 3000));

    // Adjust W/L so 32768 is far below window low (60000 - 500 = 59500) -> MUST map to 0!
    win.canvas()->applyWindowLevel(60000.0, 1000.0, 1.0, false);
    EXPECT_FALSE(win.canvas()->isDisplayMappingCurrent())
        << "Cached display image must be marked stale immediately after W/L change";

    QString err;
    ASSERT_TRUE(win.saveImageToPath(outPng, ct::ImageSaveContent::DisplayedImage, &err))
        << err.toStdString();
    ASSERT_TRUE(win.saveImageToPath(outTif, ct::ImageSaveContent::DisplayedImage, &err))
        << err.toStdString();

    const QImage exportedPng(outPng);
    ASSERT_FALSE(exportedPng.isNull());
    EXPECT_EQ(qGray(exportedPng.pixel(0, 0)), 0)
        << "Exported PNG must reflect current W/L (0), NOT stale cached display (128)";

    ct::io::LoadedCtImage exportedTif;
    ASSERT_TRUE(ct::io::loadCtImageFile(outTif, &exportedTif, &err)) << err.toStdString();
    ASSERT_FALSE(exportedTif.image.isNull());
    EXPECT_EQ(exportedTif.image.constScanLine(0)[0], 0)
        << "Exported TIFF must reflect current W/L (0), NOT stale cached display (128)";

    gateRelease->store(true);
    ASSERT_TRUE(pumpUntil([&win]() { return win.canvas()->isDisplayMappingCurrent(); }, 3000));
    EXPECT_EQ(win.canvas()->displayImage().constScanLine(0)[0], 0);

    // Also verify invert + gamma while InteractiveAnalysis is blocked
    auto gate2Entered = std::make_shared<std::atomic<bool>>(false);
    auto gate2Release = std::make_shared<std::atomic<bool>>(false);
    ct::imaging::JobSubmission blocker2;
    blocker2.lane = ct::imaging::JobLane::InteractiveAnalysis;
    blocker2.documentId = QStringLiteral("p2-analysis-blocker-2");
    blocker2.documentInstanceId = 999904ULL;
    blocker2.work = [gate2Entered, gate2Release](const ct::imaging::JobExecutionContext &,
                                                 ct::imaging::JobOutcome &out) {
        gate2Entered->store(true);
        while (!gate2Release->load()) std::this_thread::sleep_for(5ms);
        out.ok = true;
    };
    ASSERT_TRUE(ct::imaging::ImageProcessingRuntime::instance().submit(std::move(blocker2)).valid());
    ASSERT_TRUE(pumpUntil([gate2Entered]() { return gate2Entered->load(); }, 3000));

    // Invert = true on value=0 mapped output MUST yield 255!
    win.canvas()->applyWindowLevel(60000.0, 1000.0, 1.8, true);
    EXPECT_FALSE(win.canvas()->isDisplayMappingCurrent());
    const QString outInvPng = dir.filePath(QStringLiteral("displayed_inv.png"));
    ASSERT_TRUE(win.saveImageToPath(outInvPng, ct::ImageSaveContent::DisplayedImage, &err))
        << err.toStdString();
    const QImage invPng(outInvPng);
    ASSERT_FALSE(invPng.isNull());
    EXPECT_EQ(qGray(invPng.pixel(0, 0)), 255)
        << "Inverted displayed export while analysis blocked must reflect invert=true (255)";

    gate2Release->store(true);
    ASSERT_TRUE(pumpUntil([&win]() { return win.canvas()->isDisplayMappingCurrent(); }, 3000));
    EXPECT_EQ(win.canvas()->displayImage().constScanLine(0)[0], 255);
}

namespace {

struct RawTiffEntry {
    quint16 tag = 0;
    quint16 type = 0;
    quint32 count = 0;
    quint32 valueOrOffset = 0;
};

QByteArray buildSyntheticTiff(bool bigEndian, const QVector<RawTiffEntry> &entries,
                              const QByteArray &payloadAfterIfd) {
    QByteArray out;
    auto pushU16 = [&](quint16 v) {
        if (bigEndian) {
            out.append(static_cast<char>((v >> 8) & 0xFF));
            out.append(static_cast<char>(v & 0xFF));
        } else {
            out.append(static_cast<char>(v & 0xFF));
            out.append(static_cast<char>((v >> 8) & 0xFF));
        }
    };
    auto pushU32 = [&](quint32 v) {
        if (bigEndian) {
            out.append(static_cast<char>((v >> 24) & 0xFF));
            out.append(static_cast<char>((v >> 16) & 0xFF));
            out.append(static_cast<char>((v >> 8) & 0xFF));
            out.append(static_cast<char>(v & 0xFF));
        } else {
            out.append(static_cast<char>(v & 0xFF));
            out.append(static_cast<char>((v >> 8) & 0xFF));
            out.append(static_cast<char>((v >> 16) & 0xFF));
            out.append(static_cast<char>((v >> 24) & 0xFF));
        }
    };
    out.append(bigEndian ? "MM" : "II", 2);
    pushU16(42);
    pushU32(8); // IFD starts at offset 8
    pushU16(static_cast<quint16>(entries.size()));
    for (const auto &e : entries) {
        pushU16(e.tag);
        pushU16(e.type);
        pushU32(e.count);
        if (bigEndian && e.type == 3 && e.count == 1) {
            pushU16(static_cast<quint16>(e.valueOrOffset & 0xFFFF));
            pushU16(0);
        } else {
            pushU32(e.valueOrOffset);
        }
    }
    pushU32(0); // next IFD = 0
    out.append(payloadAfterIfd);
    return out;
}

QByteArray buildGrayTiff(int w, int h, int bps, bool bigEndian, quint16 photometric,
                         quint16 orientation, const QByteArray &pixelBytes,
                         bool addBadDescOverflow = false,
                         bool addBadRationalOffset = false,
                         bool addUintMaxBoundary = false) {
    QVector<RawTiffEntry> entries;
    const int baseCount = 10 + (addBadDescOverflow ? 1 : 0)
                             + (addBadRationalOffset ? 1 : 0)
                             + (addUintMaxBoundary ? 1 : 0);
    const quint32 stripOffset = static_cast<quint32>(8 + 2 + baseCount * 12 + 4);
    entries.push_back({256, 4, 1, static_cast<quint32>(w)});
    entries.push_back({257, 4, 1, static_cast<quint32>(h)});
    entries.push_back({258, 3, 1, static_cast<quint32>(bps)});
    entries.push_back({259, 3, 1, 1}); // uncompressed
    entries.push_back({262, 3, 1, photometric});
    if (addBadDescOverflow) {
        entries.push_back({270, 2, 32, 0xfffffff0U}); // 32-bit wrap: 0xfffffff0 + 32 = 16!
    }
    if (addUintMaxBoundary) {
        entries.push_back({270, 2, 5, 0xffffffffU}); // integer boundary (>4 bytes => external offset!)
    }
    entries.push_back({273, 4, 1, stripOffset});
    entries.push_back({274, 3, 1, orientation});
    entries.push_back({277, 3, 1, 1});
    entries.push_back({278, 4, 1, static_cast<quint32>(h)});
    entries.push_back({279, 4, 1, static_cast<quint32>(pixelBytes.size())});
    if (addBadRationalOffset) {
        entries.push_back({282, 5, 1, 0xfffffffcU}); // XResolution rational wrap
    }
    std::sort(entries.begin(), entries.end(),
              [](const RawTiffEntry &a, const RawTiffEntry &b) { return a.tag < b.tag; });
    return buildSyntheticTiff(bigEndian, entries, pixelBytes);
}

} // namespace

TEST(CtImagePipeline, P1_CorruptTiffMetadataOverflowAndTruncationFailCleanlyWithoutCrash) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QByteArray px(4, '\x7f');

    const QByteArray badDesc = buildGrayTiff(2, 2, 8, false, 1, 1, px, true, false, false);
    const QByteArray badRat = buildGrayTiff(2, 2, 8, false, 1, 1, px, false, true, false);
    const QByteArray badBoundary = buildGrayTiff(2, 2, 8, false, 1, 1, px, false, false, true);
    QByteArray truncStrip = buildGrayTiff(2, 2, 8, false, 1, 1, px);
    truncStrip.chop(2);
    QByteArray truncIfd = badDesc.left(14);

    const QVector<QPair<QString, QByteArray>> cases = {
        {QStringLiteral("bad_desc_overflow.tif"), badDesc},
        {QStringLiteral("bad_rational_overflow.tif"), badRat},
        {QStringLiteral("bad_uintmax_boundary.tif"), badBoundary},
        {QStringLiteral("trunc_strip.tif"), truncStrip},
        {QStringLiteral("trunc_ifd.tif"), truncIfd},
    };
    for (const auto &c : cases) {
        const QString p = dir.filePath(c.first);
        QFile f(p);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write(c.second);
        f.close();

        ct::io::LoadedCtImage loaded;
        QString err;
        EXPECT_FALSE(ct::io::loadCtImageFile(p, &loaded, &err))
            << "Corrupt TIFF must fail explicitly: " << c.first.toStdString();
        EXPECT_FALSE(err.isEmpty())
            << "Corrupt TIFF must populate error message: " << c.first.toStdString();
    }

    // Isolated subprocess check confirming zero access violation (0xC0000005) on corrupt TIFF
    if (!qEnvironmentVariableIsSet("CTSTUDIO_SKIP_CORRUPT_TIFF_SUBPROCESS")) {
        QProcess proc;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("CTSTUDIO_SKIP_CORRUPT_TIFF_SUBPROCESS"), QStringLiteral("1"));
        proc.setProcessEnvironment(env);
        proc.start(QCoreApplication::applicationFilePath(),
                   {QStringLiteral("--gtest_filter=CtImagePipeline.P1_CorruptTiffMetadataOverflowAndTruncationFailCleanlyWithoutCrash")});
        ASSERT_TRUE(proc.waitForStarted(5000));
        ASSERT_TRUE(proc.waitForFinished(15000));
        EXPECT_EQ(proc.exitStatus(), QProcess::NormalExit);
        EXPECT_EQ(proc.exitCode(), 0) << proc.readAllStandardError().toStdString();
    }
}

TEST(CtImagePipeline, P2_TiffPhotometricPolarityAndOrientationMatchQtReference) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    // 1. WhiteIsZero vs BlackIsZero on 8-bit & 16-bit, LE & BE
    for (bool bigEndian : {false, true}) {
        const QByteArray px8 = QByteArray::fromHex("004080FF");
        for (quint16 photo : {quint16(0), quint16(1)}) {
            const QString p = dir.filePath(
                QStringLiteral("p8_%1_%2.tif").arg(bigEndian ? "be" : "le").arg(photo));
            QFile f(p);
            ASSERT_TRUE(f.open(QIODevice::WriteOnly));
            f.write(buildGrayTiff(2, 2, 8, bigEndian, photo, 1, px8));
            f.close();

            ct::io::LoadedCtImage loaded;
            QString err;
            ASSERT_TRUE(ct::io::loadCtImageFile(p, &loaded, &err)) << err.toStdString();
            ASSERT_EQ(loaded.image.size(), QSize(2, 2));
            const uchar p0 = loaded.image.constScanLine(0)[0];
            const uchar p3 = loaded.image.constScanLine(1)[1];
            EXPECT_EQ(p0, photo == 0 ? 255 : 0);
            EXPECT_EQ(p3, photo == 0 ? 0 : 255);
        }

        // 16-bit WhiteIsZero & BlackIsZero
        QByteArray px16;
        const quint16 vals[4] = {0, 1000, 40000, 65535};
        for (quint16 v : vals) {
            if (bigEndian) {
                px16.append(static_cast<char>((v >> 8) & 0xFF));
                px16.append(static_cast<char>(v & 0xFF));
            } else {
                px16.append(static_cast<char>(v & 0xFF));
                px16.append(static_cast<char>((v >> 8) & 0xFF));
            }
        }
        for (quint16 photo : {quint16(0), quint16(1)}) {
            const QString p = dir.filePath(
                QStringLiteral("p16_%1_%2.tif").arg(bigEndian ? "be" : "le").arg(photo));
            QFile f(p);
            ASSERT_TRUE(f.open(QIODevice::WriteOnly));
            f.write(buildGrayTiff(2, 2, 16, bigEndian, photo, 1, px16));
            f.close();

            ct::io::LoadedCtImage loaded;
            QString err;
            ASSERT_TRUE(ct::io::loadCtImageFile(p, &loaded, &err)) << err.toStdString();
            ASSERT_EQ(loaded.image.format(), QImage::Format_Grayscale16);
            const auto *r0 = reinterpret_cast<const quint16 *>(loaded.image.constScanLine(0));
            const auto *r1 = reinterpret_cast<const quint16 *>(loaded.image.constScanLine(1));
            EXPECT_EQ(r0[0], photo == 0 ? 65535 : 0);
            EXPECT_EQ(r0[1], photo == 0 ? 64535 : 1000);
            EXPECT_EQ(r1[1], photo == 0 ? 0 : 65535);
        }
    }

    // 2. All 8 TIFF Orientations (1..8) on asymmetric 2x3 image MUST match QImageReader::setAutoTransform(true)
    const QByteArray px2x3 = QByteArray::fromHex("0A141E28323C"); // [10,20; 30,40; 50,60]
    for (quint16 orient = 1; orient <= 8; ++orient) {
        const QString p = dir.filePath(QStringLiteral("orient_%1.tif").arg(orient));
        QFile f(p);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write(buildGrayTiff(2, 3, 8, false, 1, orient, px2x3));
        f.close();

        ct::io::LoadedCtImage loaded;
        QString err;
        ASSERT_TRUE(ct::io::loadCtImageFile(p, &loaded, &err)) << err.toStdString();

        const QSize expectedSize = (orient >= 5) ? QSize(3, 2) : QSize(2, 3);
        EXPECT_EQ(loaded.image.size(), expectedSize) << "Orientation=" << orient;

        QImageReader reader(p);
        reader.setAutoTransform(true);
        const QImage ref = reader.read();
        if (!ref.isNull()) {
            const QImage refGray = ref.convertToFormat(QImage::Format_Grayscale8);
            ASSERT_EQ(loaded.image.size(), refGray.size()) << "Orientation=" << orient;
            for (int y = 0; y < refGray.height(); ++y) {
                for (int x = 0; x < refGray.width(); ++x) {
                    EXPECT_EQ(loaded.image.constScanLine(y)[x], refGray.constScanLine(y)[x])
                        << "Orientation=" << orient << " at (" << x << "," << y << ")";
                }
            }
        }
    }
}

TEST(CtImagePipeline, P2_ClosingDocumentMidFilterAndMidSaveClearsGlobalTaskProgress) {
    workbench::ApplicationInfo appInfo{
        QStringLiteral("ct-pipeline-tests"), QStringLiteral("i07-task-cleanup"),
        QStringLiteral("CTStudio Test"), QStringLiteral("1.0"), {}, QStringLiteral("#3B82F6")};
    workbench::WorkbenchShell shell(appInfo);
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(images));

    QString docId;
    ASSERT_TRUE(images.openSample(0, &docId));
    shell.activateDocument(docId);
    QApplication::processEvents();

    auto *win = images.activeImage();
    ASSERT_NE(win, nullptr);

    auto gateEntered = std::make_shared<std::atomic<bool>>(false);
    auto gateRelease = std::make_shared<std::atomic<bool>>(false);
    win->applyCustomTaskAsync(
        [gateEntered, gateRelease](const cv::Mat &src, const ct::proc::FilterExecutionContext &) {
            gateEntered->store(true);
            while (!gateRelease->load()) std::this_thread::sleep_for(5ms);
            ct::proc::FilterExecutionResult res;
            res.ok = true;
            res.outputMat = src.clone();
            res.summary = QStringLiteral("耗时测试滤波");
            return res;
        },
        true, {}, {}, QStringLiteral("阻断重滤波"));

    ASSERT_TRUE(pumpUntil([gateEntered]() { return gateEntered->load(); }, 3000));
    EXPECT_EQ(shell.activeTaskCount(), 1) << "Running filter must register 1 active global task";

    // Queue a second filter behind it to also verify replaced/queued pending tasks clean up
    win->applyCustomTaskAsync(
        [](const cv::Mat &src, const ct::proc::FilterExecutionContext &) {
            ct::proc::FilterExecutionResult res;
            res.ok = true;
            res.outputMat = src.clone();
            res.summary = QStringLiteral("排队任务");
            return res;
        },
        true, {}, {}, QStringLiteral("排队重滤波"));
    QApplication::processEvents();

    // Close the document while the heavy job is still running!
    bool closed = false;
    shell.closeDocument(docId, [&closed](bool ok) { closed = ok; });
    ASSERT_TRUE(pumpUntil([&closed]() { return closed; }, 3000));
    QApplication::processEvents();

    EXPECT_EQ(shell.activeTaskCount(), 0)
        << "Closing document mid-filter MUST immediately finish/clear global task progress";

    gateRelease->store(true);
    ASSERT_TRUE(pumpUntil([]() {
        return !ct::imaging::ImageProcessingRuntime::instance().hasActiveJobs();
    }, 5000));
    EXPECT_EQ(shell.activeTaskCount(), 0);
}

TEST(CtImagePipeline, P2_LiveStreamFrozenSnapshotCancelTargetsSnapshotJobAndRejectsCommit) {
    workbench::ApplicationInfo appInfo{
        QStringLiteral("ct-pipeline-tests"), QStringLiteral("i08-live-snapshot-cancel"),
        QStringLiteral("CTStudio Test"), QStringLiteral("1.0"), {}, QStringLiteral("#3B82F6")};
    workbench::WorkbenchShell shell(appInfo);
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(images));

    QString liveId;
    ASSERT_TRUE(images.openSample(0, &liveId));
    shell.activateDocument(liveId);
    QApplication::processEvents();

    auto *liveWin = images.activeImage();
    ASSERT_NE(liveWin, nullptr);
    // Transition into LiveStream mode with deterministic 16-bit frame
    std::vector<std::uint16_t> livePixels(64u * 64u, 12345u);
    liveWin->updateLiveStreamFrame(64, 64, livePixels.data(), 16,
                                   QStringLiteral("Live-Det"), QStringLiteral("Mono16"));
    ASSERT_TRUE(liveWin->isLiveStream());
    QApplication::processEvents();

    // Launch uninterruptible custom task from liveWin -> forks frozen snapshot!
    auto workerEntered = std::make_shared<std::atomic<bool>>(false);
    auto workerRelease = std::make_shared<std::atomic<bool>>(false);
    auto cancelObserved = std::make_shared<std::atomic<bool>>(false);

    liveWin->applyCustomTaskAsync(
        [workerEntered, workerRelease, cancelObserved](const cv::Mat &src,
                                                       const ct::proc::FilterExecutionContext &ctx) {
            workerEntered->store(true);
            while (!workerRelease->load()) {
                if (ctx.isCanceled()) {
                    cancelObserved->store(true);
                }
                std::this_thread::sleep_for(5ms);
            }
            if (ctx.isCanceled()) {
                cancelObserved->store(true);
            }
            // Deliberately ignore cancelFlag and return ok=true with modified pixels (55555)
            // to verify the runtime REJECTS commit for canceled uninterruptible operators!
            ct::proc::FilterExecutionResult res;
            res.ok = true;
            res.outputMat = cv::Mat(src.size(), src.type(), cv::Scalar(55555));
            res.summary = QStringLiteral("冻结快照测试");
            return res;
        },
        true, {}, {}, QStringLiteral("不可中断测试算子"));

    ASSERT_TRUE(pumpUntil([workerEntered]() { return workerEntered->load(); }, 3000));
    QApplication::processEvents();

    // Verify a frozen snapshot document was forked and is active & busy
    const QString snapId = shell.activeDocumentId();
    ASSERT_NE(snapId, liveId) << "Offline task on LiveStream must fork a frozen snapshot document";
    auto *snapWin = dynamic_cast<ct::ImageWindow *>(shell.documentWidget(snapId));
    ASSERT_NE(snapWin, nullptr);
    EXPECT_TRUE(snapWin->isFilterRunning());
    EXPECT_EQ(shell.activeTaskCount(), 1);

    // Switch active document BACK to the original live window before cancelling!
    shell.activateDocument(liveId);
    QApplication::processEvents();
    EXPECT_EQ(shell.activeDocumentId(), liveId);

    // Cancel via the shell's unified progress bar (find active task ID by probing 1..256)
    bool cancelled = false;
    for (quint64 tid = 1; tid <= 256; ++tid) {
        if (shell.cancelTask(tid)) {
            cancelled = true;
            break;
        }
    }
    ASSERT_TRUE(cancelled) << "Unified progress bar must have an active cancelable task";

    ASSERT_TRUE(pumpUntil([cancelObserved]() { return cancelObserved->load(); }, 2000))
        << "Cancel callback MUST propagate to frozen snapshot's JobHandle even after switching back to live window";

    workerRelease->store(true);
    ASSERT_TRUE(pumpUntil([]() {
        return !ct::imaging::ImageProcessingRuntime::instance().hasActiveJobs();
    }, 5000));
    QApplication::processEvents();

    EXPECT_EQ(readPixel00(*snapWin), 12345u)
        << "Uninterruptible operator result MUST be rejected on commit after cancellation";
    EXPECT_EQ(shell.activeTaskCount(), 0);
}

namespace {

QImage previewImpulse() {
    QImage image = makeConstant16(65, 65, 0);
    reinterpret_cast<quint16 *>(image.scanLine(32))[32] = 60000;
    return image;
}

void pumpPreviewDebounce() {
    // Longer than the 220 ms debounce; process real timer and queued UI events.
    pumpUntil([]() { return false; }, 350);
}

class BlockingPreviewAlgorithm final : public ct::proc::IImageFilterAlgorithm {
public:
    QString algorithmId;
    mutable std::atomic<bool> entered{false}, release{false};
    explicit BlockingPreviewAlgorithm(QString id) : algorithmId(std::move(id)) {}
    QString id() const override { return algorithmId; }
    QString displayName() const override { return QStringLiteral("延迟预览测试"); }
    QString ribbonGroup() const override { return QStringLiteral("测试"); }
    QString iconName() const override { return QStringLiteral("filter"); }
    QString description() const override { return QStringLiteral("忽略取消的受控算子"); }
    std::vector<ct::proc::ParameterDescriptor> parameterSchema() const override {
        return {{QStringLiteral("value"), QStringLiteral("值"), {},
                 ct::proc::ParameterKind::Double, 1.0, 0.0, 10.0, 1.0, 1, {}, {}, {}}};
    }
    ct::proc::FilterExecutionResult execute(const cv::Mat &input,
        const ct::proc::FilterParameterMap &, const ct::proc::FilterExecutionContext &) const override {
        entered.store(true);
        while (!release.load()) std::this_thread::sleep_for(1ms);
        ct::proc::FilterExecutionResult result;
        result.ok = true;
        result.algorithmName = displayName();
        result.outputMat = cv::Mat(input.size(), input.type(), cv::Scalar(5000));
        return result;
    }
};

} // namespace

TEST(CtImagePipeline, FilterPreviewPreservesDocumentAndApplyCommitsExactlyOnce) {
    auto &settings = ct::AppSettings::instance();
    const bool oldPreview = settings.filterLivePreview(), oldRaw = settings.defaultApplyOnRaw();
    const auto restore = qScopeGuard([&]() {
        settings.setFilterLivePreview(oldPreview);
        settings.setDefaultApplyOnRaw(oldRaw);
    });
    settings.setFilterLivePreview(true);
    settings.setDefaultApplyOnRaw(false);
    ct::ImageWindow win(QStringLiteral("preview-once"));
    win.openInMemoryImage(previewImpulse(), QStringLiteral("Impulse"), {}, false);
    const auto workingId = win.document()->workingBuffer().bufferId();
    const auto rawId = win.document()->rawBuffer().bufferId();
    const auto version = win.contentVersion();
    const auto source = win.sourceDescriptor();
    ct::FilterParameterDialog panel([&]() { return &win; });
    panel.openForAlgorithm(QStringLiteral("denoise.gaussian"));
    auto *sigma = panel.findChild<QDoubleSpinBox *>();
    ASSERT_NE(sigma, nullptr);
    sigma->setValue(2.0);
    ASSERT_TRUE(pumpUntil([&]() { return win.canvas()->hasFilterPreview(); }));
    EXPECT_NE(win.canvas()->activeBuffer().bufferId(), workingId);
    EXPECT_EQ(win.document()->workingBuffer().bufferId(), workingId);
    EXPECT_EQ(win.document()->rawBuffer().bufferId(), rawId);
    EXPECT_EQ(win.contentVersion(), version);
    EXPECT_TRUE(win.sourceDescriptor() == source);
    EXPECT_FALSE(win.isDirty());
    EXPECT_EQ(win.history().undoCount(), 0u);
    EXPECT_EQ(win.history().redoCount(), 0u);

    // Every parameter change previews against the unchanged working input.
    sigma->setValue(3.0);
    ASSERT_TRUE(pumpUntil([&]() { return win.canvas()->hasFilterPreview(); }));
    sigma->setValue(2.0);
    ASSERT_TRUE(pumpUntil([&]() { return win.canvas()->hasFilterPreview(); }));
    cv::Mat expected;
    cv::GaussianBlur(win.document()->workingBuffer().readOnlyMatView(), expected,
                     cv::Size(0, 0), 2.0, 2.0, cv::BORDER_REFLECT_101);
    EXPECT_EQ(cv::norm(win.canvas()->activeBuffer().readOnlyMatView(), expected, cv::NORM_INF), 0.0);

    const QString captures = qEnvironmentVariable("CTSTUDIO_PREVIEW_CAPTURE_DIR");
    if (!captures.isEmpty()) {
        QDir().mkpath(captures);
        win.resize(800, 650);
        win.show();
        QApplication::processEvents();
        EXPECT_TRUE(win.grab().save(captures + QStringLiteral("/preview-window.png")));
        EXPECT_TRUE(panel.grab().save(captures + QStringLiteral("/preview-panel.png")));
    }
    QPushButton *apply = nullptr;
    for (auto *button : panel.findChildren<QPushButton *>()) {
        if (button->text().startsWith(QStringLiteral("执行 "))) apply = button;
    }
    ASSERT_NE(apply, nullptr);
    apply->click();
    ASSERT_TRUE(pumpUntil([&]() { return win.contentVersion() > version; }));
    ASSERT_TRUE(pumpUntil([]() { return !ct::imaging::ImageProcessingRuntime::instance().hasActiveJobs(); }));
    EXPECT_FALSE(win.canvas()->hasFilterPreview());
    EXPECT_EQ(cv::norm(win.document()->workingBuffer().readOnlyMatView(), expected, cv::NORM_INF), 0.0);
    EXPECT_EQ(win.history().undoCount(), 1u);
    EXPECT_TRUE(win.isDirty());
    ASSERT_TRUE(win.undo());
    EXPECT_EQ(win.document()->workingBuffer().bufferId(), workingId);
    EXPECT_FALSE(win.isDirty());
    ASSERT_TRUE(win.redo());
    EXPECT_EQ(cv::norm(win.document()->workingBuffer().readOnlyMatView(), expected, cv::NORM_INF), 0.0);
    ASSERT_TRUE(win.undo());
    // Explicit Apply also cancels a preview that has not reached its timer yet.
    sigma->setValue(3.0);
    apply->click();
    pumpPreviewDebounce();
    ASSERT_TRUE(pumpUntil([]() { return !ct::imaging::ImageProcessingRuntime::instance().hasActiveJobs(); }));
    cv::GaussianBlur(win.document()->rawBuffer().readOnlyMatView(), expected,
                     cv::Size(0, 0), 3.0, 3.0, cv::BORDER_REFLECT_101);
    EXPECT_EQ(cv::norm(win.document()->workingBuffer().readOnlyMatView(), expected, cv::NORM_INF), 0.0);
    EXPECT_EQ(win.history().undoCount(), 1u);
    EXPECT_FALSE(win.canvas()->hasFilterPreview());
}

TEST(CtImagePipeline, FilterPreviewDebounceIsInvalidatedByTargetHideCloseAndReplacement) {
    auto &settings = ct::AppSettings::instance();
    const bool oldPreview = settings.filterLivePreview();
    const auto restore = qScopeGuard([&]() { settings.setFilterLivePreview(oldPreview); });
    settings.setFilterLivePreview(true);
    for (int scenario = 0; scenario < 5; ++scenario) {
        SCOPED_TRACE(scenario);
        ct::ImageWindow a(QStringLiteral("preview-A")), b(QStringLiteral("preview-B"));
        a.openInMemoryImage(previewImpulse(), {}, {}, false);
        b.openInMemoryImage(previewImpulse(), {}, {}, false);
        ct::ImageWindow *active = &a;
        ct::FilterParameterDialog panel([&]() { return active; });
        panel.openForAlgorithm(QStringLiteral("denoise.gaussian"));
        panel.findChild<QDoubleSpinBox *>()->setValue(2.0);
        if (scenario == 0) { active = &b; panel.syncActiveWindow(); }
        if (scenario == 1) panel.hide();
        if (scenario == 2) panel.close();
        if (scenario == 3) a.openInMemoryImage(makeConstant16(65, 65, 12000), {}, {}, false);
        if (scenario == 4) {
            panel.findChild<QCheckBox *>(QStringLiteral("FilterLivePreviewCheck"))->setChecked(false);
        }
        pumpPreviewDebounce();
        ASSERT_TRUE(pumpUntil([]() { return !ct::imaging::ImageProcessingRuntime::instance().hasActiveJobs(); }));
        EXPECT_FALSE(a.canvas()->hasFilterPreview());
        EXPECT_FALSE(b.canvas()->hasFilterPreview());
        EXPECT_FALSE(a.isDirty());
        EXPECT_FALSE(b.isDirty());
        EXPECT_EQ(a.history().undoCount(), 0u);
        EXPECT_EQ(b.history().undoCount(), 0u);
        EXPECT_EQ(a.canvas()->workingImage(), scenario == 3 ? makeConstant16(65, 65, 12000) : previewImpulse());
        EXPECT_EQ(b.canvas()->workingImage(), previewImpulse());
    }
}

TEST(CtImagePipeline, FilterPreviewRejectsLateUninterruptibleResultsAndRestoresDisplay) {
    auto &settings = ct::AppSettings::instance();
    const bool oldPreview = settings.filterLivePreview();
    const auto restore = qScopeGuard([&]() { settings.setFilterLivePreview(oldPreview); });
    settings.setFilterLivePreview(true);
    for (int scenario = 0; scenario < 3; ++scenario) {
        SCOPED_TRACE(scenario);
        auto algo = std::make_shared<BlockingPreviewAlgorithm>(QStringLiteral("test.preview.late.%1").arg(scenario));
        ct::proc::ImageFilterRegistry::instance().registerAlgorithm(algo);
        const auto release = qScopeGuard([&]() { algo->release.store(true); });
        ct::ImageWindow a(QStringLiteral("late-A")), b(QStringLiteral("late-B"));
        a.openInMemoryImage(previewImpulse(), {}, {}, false);
        b.openInMemoryImage(previewImpulse(), {}, {}, false);
        ct::ImageWindow *active = &a;
        ct::FilterParameterDialog panel([&]() { return active; });
        panel.openForAlgorithm(algo->id());
        panel.findChild<QDoubleSpinBox *>()->setValue(2.0);
        ASSERT_TRUE(pumpUntil([&]() { return algo->entered.load(); }));
        if (scenario == 0) { active = &b; panel.syncActiveWindow(); }
        if (scenario == 1) panel.close();
        if (scenario == 2) a.openInMemoryImage(makeConstant16(65, 65, 12000), {}, {}, false);
        algo->release.store(true);
        ASSERT_TRUE(pumpUntil([]() { return !ct::imaging::ImageProcessingRuntime::instance().hasActiveJobs(); }));
        EXPECT_FALSE(a.canvas()->hasFilterPreview());
        EXPECT_FALSE(b.canvas()->hasFilterPreview());
        EXPECT_EQ(a.history().undoCount(), 0u);
        EXPECT_EQ(b.history().undoCount(), 0u);
        EXPECT_FALSE(a.isDirty());
        EXPECT_FALSE(b.isDirty());
        EXPECT_EQ(a.canvas()->activeBuffer().bufferId(), a.document()->workingBuffer().bufferId());
    }
    // Hiding a completed preview must restore the original mapped display too.
    ct::ImageWindow win(QStringLiteral("restore-preview"));
    win.openInMemoryImage(previewImpulse(), {}, {}, false);
    const QImage originalDisplay = win.canvas()->displayImage();
    ct::FilterParameterDialog panel([&]() { return &win; });
    panel.openForAlgorithm(QStringLiteral("denoise.gaussian"));
    panel.findChild<QDoubleSpinBox *>()->setValue(2.0);
    ASSERT_TRUE(pumpUntil([&]() { return win.canvas()->hasFilterPreview(); }));
    EXPECT_NE(win.canvas()->displayImage(), originalDisplay);
    panel.hide();
    EXPECT_FALSE(win.canvas()->hasFilterPreview());
    EXPECT_EQ(win.canvas()->displayImage(), originalDisplay);
    EXPECT_EQ(win.history().undoCount(), 0u);
}

TEST(CtImagePipeline, P0_P1_CodecSecurityLivePipelineAndRuntimeConcurrencyRegressions) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ct::io::LoadedCtImage loaded;
    QString err;

    // --- P0-03: NIfTI negative / NaN / oversized voxOffset rejected cleanly ---
    {
        const QString badNii = dir.filePath(QStringLiteral("bad_vox.nii"));
        QByteArray buf(512, '\0');
        auto *h = reinterpret_cast<std::uint8_t *>(buf.data());
        const std::int32_t hdrSz = 348;
        std::memcpy(h, &hdrSz, 4);
        const std::int16_t dims[4] = {2, 16, 16, 1};
        std::memcpy(h + 40, dims, 8);
        const std::int16_t dt = 4; // INT16
        std::memcpy(h + 70, &dt, 2);
        const float nanOff = std::numeric_limits<float>::quiet_NaN();
        std::memcpy(h + 108, &nanOff, 4);
        QFile f(badNii);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write(buf);
        f.close();
        EXPECT_FALSE(ct::io::loadCtImageFile(badNii, &loaded, &err));
        EXPECT_FALSE(err.isEmpty());
    }

    // --- P0-04: RAW dimension multiplication overflow / >256M pixels rejected cleanly ---
    {
        const QString tinyRaw = dir.filePath(QStringLiteral("tiny.raw"));
        QFile f(tinyRaw);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write(QByteArray(64, '\0'));
        f.close();
        ct::io::RawImportOptions badOpts;
        badOpts.width = 65536;
        badOpts.height = 65536; // 4 billion pixels -> exceeds 256M cap & 32-bit int!
        badOpts.pixelType = ct::io::RawPixelType::UInt16;
        EXPECT_FALSE(ct::io::loadRawBinaryImage(tinyRaw, badOpts, &loaded, &err));
        EXPECT_FALSE(err.isEmpty());
    }

    // --- P1-14(a): MetaImage (.mhd) ElementDataFile traversal & UNC paths rejected ---
    for (const char *badTarget : {"../outside.raw", "C:\\Windows\\win.ini", "\\\\server\\share\\x.raw"}) {
        const QString mhdPath = dir.filePath(QStringLiteral("bad_path.mhd"));
        QFile mf(mhdPath);
        ASSERT_TRUE(mf.open(QIODevice::WriteOnly | QIODevice::Truncate));
        mf.write("ObjectType = Image\nNDims = 2\nDimSize = 8 8\nElementType = MET_USHORT\nElementDataFile = ");
        mf.write(badTarget);
        mf.write("\n");
        mf.close();
        err.clear();
        EXPECT_FALSE(ct::io::loadCtImageFile(mhdPath, &loaded, &err)) << badTarget;
        EXPECT_FALSE(err.isEmpty()) << badTarget;
    }

    // --- P1-14(b): Tiny crafted TIFF claiming huge 32768x32768 pre-alloc bomb rejected ---
    {
        const QString bombTiff = dir.filePath(QStringLiteral("bomb.tif"));
        QByteArray tif;
        // Little-endian TIFF header: 'II', 42, IFD offset = 8
        const auto append16 = [&](quint16 v) { tif.append(reinterpret_cast<const char *>(&v), 2); };
        const auto append32 = [&](quint32 v) { tif.append(reinterpret_cast<const char *>(&v), 4); };
        const auto addEntry = [&](quint16 tag, quint16 type, quint32 count, quint32 val) {
            append16(tag); append16(type); append32(count); append32(val);
        };
        tif.append("II", 2);
        append16(42);
        append32(8);
        append16(7); // 7 IFD entries
        addEntry(256, 4, 1, 32768); // ImageWidth = 32768 (1G pixels > 256M!)
        addEntry(257, 4, 1, 32768); // ImageLength = 32768
        addEntry(258, 3, 1, 16);    // BitsPerSample = 16
        addEntry(259, 3, 1, 1);     // Compression = None
        addEntry(273, 4, 1, 128);   // StripOffsets = 128
        addEntry(277, 3, 1, 1);     // SamplesPerPixel = 1
        addEntry(279, 4, 1, 32);    // StripByteCounts = 32 (way short!)
        append32(0); // next IFD = 0
        tif.append(QByteArray(64, '\0'));
        QFile f(bombTiff);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write(tif);
        f.close();
        err.clear();
        EXPECT_FALSE(ct::io::loadCtImageFile(bombTiff, &loaded, &err));
    }

    // --- P1-15: LivePreviewPipeline drop without explicit stop + 8-bit filtered output ---
    {
        std::atomic<int> presented{0};
        std::atomic<int> lastFormat{0};
        QObject liveRecv;
        {
            auto pipe = ct::imaging::LivePreviewPipeline::create();
            pipe->setReceiver(&liveRecv, [&](ct::imaging::LivePresentedPacket pkt) {
                ++presented;
                lastFormat.store(static_cast<int>(pkt.bundle.workingBuffer().format()));
            });
            ct::imaging::LivePreviewConfig cfg;
            cfg.slidingAverageEnabled = true;
            cfg.slidingAverageWindow = 2;
            pipe->updateConfig(cfg, true);
            QImage g8(32, 32, QImage::Format_Grayscale8);
            g8.fill(120);
            ct::imaging::LivePreviewInput in;
            in.rawBuffer = ct::imaging::ImageBuffer::fromQImage(g8);
            in.streamTitle = QStringLiteral("8bit-live");
            pipe->submitFrame(in);
            ASSERT_TRUE(pumpUntil([&]() { return presented.load() >= 1; }));
            EXPECT_EQ(lastFormat.load(), static_cast<int>(ct::imaging::PixelFormat::Gray8));
            // Deliberately drop `pipe` WITHOUT calling requestStopAsync()/joinBlocking()
            // -> must not std::terminate or hang!
        }
    }

    // --- P1-16 & P1-17: Multi-thread reportProgress stress + unregisterDocument mid-analysis ---
    {
        ct::imaging::ImageProcessingRuntime rt;
        const auto docId = ct::imaging::ImageProcessingRuntime::allocateDocumentInstanceId();
        QObject receiver;

        // P1-16: Hammer ctx.reportProgress from 4 concurrent threads
        std::atomic<bool> progressDone{false};
        ct::imaging::JobSubmission sub;
        sub.lane = ct::imaging::JobLane::HeavyOffline;
        sub.documentInstanceId = docId;
        sub.receiver = &receiver;
        sub.onProgress = [](int) {};
        sub.work = [](const ct::imaging::JobExecutionContext &ctx, ct::imaging::JobOutcome &o) {
            std::vector<std::thread> threads;
            for (int t = 0; t < 4; ++t) {
                threads.emplace_back([&ctx, t]() {
                    for (int i = 0; i <= 100; ++i) ctx.reportProgress((i + t) % 101);
                });
            }
            for (auto &th : threads) th.join();
            o.ok = true;
        };
        sub.onCompleted = [&progressDone](const ct::imaging::JobOutcome &) {
            progressDone.store(true);
        };
        ASSERT_TRUE(rt.submit(std::move(sub)).valid());
        ASSERT_TRUE(pumpUntil([&]() { return progressDone.load(); }));

        // P1-17: Unregister document while InteractiveAnalysis job is actively running -> canceled & reclaimed!
        auto started = std::make_shared<std::atomic<bool>>(false);
        auto observedCancel = std::make_shared<std::atomic<bool>>(false);
        ct::imaging::JobSubmission aSub;
        aSub.lane = ct::imaging::JobLane::InteractiveAnalysis;
        aSub.documentInstanceId = docId;
        aSub.receiver = &receiver;
        aSub.work = [started, observedCancel](const ct::imaging::JobExecutionContext &ctx, ct::imaging::JobOutcome &o) {
            started->store(true);
            for (int i = 0; i < 400; ++i) {
                if (ctx.isCanceled()) {
                    observedCancel->store(true);
                    o.canceled = true;
                    return;
                }
                std::this_thread::sleep_for(1ms);
            }
            o.ok = true;
        };
        ASSERT_TRUE(rt.submit(std::move(aSub)).valid());
        ASSERT_TRUE(pumpUntil([&]() { return started->load(); }));
        rt.unregisterDocument(docId);
        ASSERT_TRUE(pumpUntil([&]() { return observedCancel->load(); }));
        rt.shutdownBlocking();
    }
}

TEST(CtImagePipeline, MetaImageRelativeAndAbsolutePathsMatchWithoutAllowingTraversal) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(QDir(dir.path()).mkpath(QStringLiteral("data")));
    QFile raw(dir.filePath(QStringLiteral("data/pixels.raw")));
    ASSERT_TRUE(raw.open(QIODevice::WriteOnly));
    ASSERT_EQ(raw.write(QByteArray::fromHex("0100020003000400")), 8);
    raw.close();
    const QString headerPath = dir.filePath(QStringLiteral("image.mhd"));
    auto writeHeader = [&](const QByteArray &dataPath) {
        QFile header(headerPath);
        if (!header.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
        const QByteArray bytes = "ObjectType = Image\nNDims = 2\nDimSize = 2 2\nElementType = MET_USHORT\nElementDataFile = " + dataPath + "\n";
        return header.write(bytes) == bytes.size();
    };
    ASSERT_TRUE(writeHeader("data/pixels.raw"));
    ct::io::LoadedCtImage absolute;
    QString error;
    ASSERT_TRUE(ct::io::loadCtImageFile(headerPath, &absolute, &error)) << error.toStdString();
    const QString originalCwd = QDir::currentPath();
    const auto restoreCwd = qScopeGuard([&]() { QDir::setCurrent(originalCwd); });
    ASSERT_TRUE(QDir::setCurrent(dir.path()));
    for (const QString &path : {QStringLiteral("image.mhd"), QStringLiteral("./image.mhd")}) {
        ct::io::LoadedCtImage relative;
        ASSERT_TRUE(ct::io::loadCtImageFile(path, &relative, &error)) << error.toStdString();
        EXPECT_EQ(relative.image, absolute.image);
        EXPECT_EQ(relative.validBits, absolute.validBits);
    }
    for (const QByteArray &bad : {QByteArray("../outside.raw"), QByteArray("C:/Windows/win.ini"),
                                 QByteArray("//server/share/raw"), QByteArray("data/pixels.raw:stream")}) {
        ASSERT_TRUE(writeHeader(bad));
        ct::io::LoadedCtImage invalid;
        EXPECT_FALSE(ct::io::loadCtImageFile(QStringLiteral("image.mhd"), &invalid, &error)) << bad.constData();
        EXPECT_FALSE(error.isEmpty());
    }
}

TEST(CtImagePipeline, ViewportGpuAndSoftwareRenderParityWithinOneLevel) {
    auto verifyFormat = [](ct::imaging::PixelFormat fmt, const QString &label) {
        const int size = 128;
        ct::imaging::ImageBuffer buf = ct::imaging::ImageBuffer::createFilled(
            size, size, fmt, fmt == ct::imaging::PixelFormat::Gray8 ? 8 : 16,
            ct::imaging::IntensitySemantics::NormalizedLinear,
            [&](cv::Mat &m) {
                for (int y = 0; y < size; ++y) {
                    for (int x = 0; x < size; ++x) {
                        const double t = static_cast<double>(x) / static_cast<double>(size - 1);
                        if (fmt == ct::imaging::PixelFormat::Gray8) {
                            m.at<quint8>(y, x) = static_cast<quint8>(std::lround(t * 255.0));
                        } else if (fmt == ct::imaging::PixelFormat::Gray16) {
                            m.at<quint16>(y, x) = static_cast<quint16>(std::lround(t * 65535.0));
                        } else {
                            m.at<float>(y, x) = static_cast<float>(t * 65535.0);
                        }
                    }
                }
            });
        ASSERT_FALSE(buf.isNull()) << label.toStdString();

        auto swDoc = std::make_unique<ct::imaging::ImageDocument>();
        swDoc->loadFromMemoryBuffer(buf, label, {}, {}, false);
        ct::ImageCanvas swCanvas;
        swCanvas.forceSoftwareBackendForCurrentCanvas();
        swCanvas.bindDocument(swDoc.get());
        swCanvas.resize(256, 256);
        swCanvas.show();
        swCanvas.syncFromDocument(true);
        swCanvas.actualSize();
        QApplication::processEvents();
        ASSERT_EQ(swCanvas.activeBackendKind(), ct::ui::ViewportBackendKind::Software);

        auto gpuDoc = std::make_unique<ct::imaging::ImageDocument>();
        gpuDoc->loadFromMemoryBuffer(buf, label, {}, {}, false);
        ct::ImageCanvas gpuCanvas;
        gpuCanvas.bindDocument(gpuDoc.get());
        gpuCanvas.resize(256, 256);
        gpuCanvas.show();
        gpuCanvas.syncFromDocument(true);
        gpuCanvas.actualSize();
        QApplication::processEvents();

        const bool usingGpu = gpuCanvas.isHardwareAccelerated();
        if (auto *renderer = gpuCanvas.viewportRenderer())
            RecordProperty("renderer", renderer->backendName().toStdString());
        auto checkParity = [&](double c, double w, double gamma, bool inv, ct::ui::PseudocolorLut lut, const char *caseTag) {
            swCanvas.setPseudocolorLut(lut);
            gpuCanvas.setPseudocolorLut(lut);
            swCanvas.applyWindowLevel(c, w, gamma, inv);
            gpuCanvas.applyWindowLevel(c, w, gamma, inv);
            QApplication::processEvents();

            const QImage swImg = swCanvas.captureRenderedViewport();
            const QImage gpuImg = gpuCanvas.captureRenderedViewport();
            ASSERT_FALSE(swImg.isNull()) << caseTag;
            ASSERT_EQ(swImg.size(), gpuImg.size()) << caseTag;

            const qreal dpr = gpuImg.devicePixelRatio();
            const QRectF imgRect = swCanvas.imageRect();
            const int x0 = static_cast<int>(std::ceil(imgRect.left() * dpr)) + 6;
            const int x1 = static_cast<int>(std::floor(imgRect.right() * dpr)) - 6;
            const int yMid = static_cast<int>(std::lround(imgRect.center().y() * dpr));
            ASSERT_LE(x0, x1);
            ASSERT_TRUE(swImg.rect().contains(x0, yMid));
            ASSERT_TRUE(swImg.rect().contains(x1, yMid));
            int maxDiff = 0;
            for (int x = x0; x <= x1; ++x) {
                const QRgb a = swImg.pixel(x, yMid);
                const QRgb b = gpuImg.pixel(x, yMid);
                maxDiff = std::max({maxDiff,
                                    std::abs(qRed(a) - qRed(b)),
                                    std::abs(qGreen(a) - qGreen(b)),
                                    std::abs(qBlue(a) - qBlue(b))});
            }
            const auto key = QStringLiteral("%1_%2_%3").arg(label, QString::fromLatin1(caseTag))
                                 .arg(qRound(swCanvas.viewState().zoom * 100));
            RecordProperty(key.toStdString(), maxDiff);
            EXPECT_LE(maxDiff, 1) << key.toStdString() << " DPR=" << dpr;
            if (usingGpu) EXPECT_TRUE(gpuCanvas.isHardwareAccelerated());
        };

        const double maxVal = (fmt == ct::imaging::PixelFormat::Gray8) ? 255.0 : 65535.0;
        const std::uint64_t uploadsBeforeWl =
            gpuCanvas.viewportRenderer() ? gpuCanvas.viewportRenderer()->textureUploadCount() : 0;
        checkParity(maxVal * 0.5, maxVal + 1.0, 1.0, false, ct::ui::PseudocolorLut::Grayscale, "default");
        checkParity(maxVal * 0.4, maxVal * 0.5, 1.8, true, ct::ui::PseudocolorLut::Grayscale, "narrow_gamma_inv");
        checkParity(maxVal * 0.5, maxVal + 1.0, 1.0, false, ct::ui::PseudocolorLut::HotIron, "hot_iron");
        // Exercise interpolation across the window boundary even on a 100% DPI desktop.
        for (auto *canvas : {&swCanvas, &gpuCanvas}) {
            auto state = canvas->viewState();
            state.zoom = 1.25;
            canvas->setViewState(state, false);
            ASSERT_DOUBLE_EQ(canvas->viewState().zoom, 1.25);
        }
        checkParity(maxVal * 0.4, maxVal * 0.5, 1.8, true, ct::ui::PseudocolorLut::Grayscale, "narrow_gamma_inv");
        checkParity(maxVal * 0.5, maxVal + 1.0, 1.0, false, ct::ui::PseudocolorLut::HotIron, "hot_iron");
        if (gpuCanvas.isHardwareAccelerated() && gpuCanvas.viewportRenderer()) {
            EXPECT_EQ(gpuCanvas.viewportRenderer()->textureUploadCount(), uploadsBeforeWl)
                << "W/L/Gamma/Invert/LUT changes must not re-upload GPU source texture";
        }
    };

    verifyFormat(ct::imaging::PixelFormat::Gray8, QStringLiteral("Parity8"));
    verifyFormat(ct::imaging::PixelFormat::Gray16, QStringLiteral("Parity16"));
    verifyFormat(ct::imaging::PixelFormat::Float32, QStringLiteral("Parity32F"));
}

TEST(CtImagePipeline, ViewportAdsFloatDockStressPreservesPixelsAndRecoversContext) {
    workbench::ApplicationInfo info;
    info.organizationId = QStringLiteral("ctstudio-stage3-test");
    info.applicationId = QStringLiteral("stage3-float-dock");
    info.displayName = QStringLiteral("Stage3FloatDock");
    workbench::WorkbenchShell shell(info);
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(images));
    shell.window()->resize(960, 680);
    shell.window()->show();
    QApplication::processEvents();

    QImage img(256, 256, QImage::Format_Grayscale16);
    for (int y = 0; y < img.height(); ++y) {
        auto *row = reinterpret_cast<quint16 *>(img.scanLine(y));
        for (int x = 0; x < img.width(); ++x) {
            row[x] = static_cast<quint16>((x * 256) ^ (y * 128));
        }
    }
    const QString docId = images.newImage();
    ASSERT_FALSE(docId.isEmpty());
    auto *win = dynamic_cast<ct::ImageWindow *>(shell.documentWidget(docId));
    ASSERT_NE(win, nullptr);
    win->openInMemoryImage(img, QStringLiteral("FloatStress16"), QStringLiteral("Mono16"));
    ASSERT_TRUE(win->hasImage());
    QApplication::processEvents();
    ASSERT_NE(win->canvas(), nullptr);
    const std::uint64_t expectedBufId = win->canvas()->activeBuffer().bufferId();
    ASSERT_NE(expectedBufId, 0u);

    for (int cycle = 0; cycle < 5; ++cycle) {
        ASSERT_TRUE(shell.floatDocument(docId));
        for (int i = 0; i < 4; ++i) QApplication::processEvents();
        ASSERT_TRUE(shell.dockDocument(docId));
        for (int i = 0; i < 4; ++i) QApplication::processEvents();
    }

    EXPECT_EQ(win->canvas()->activeBuffer().bufferId(), expectedBufId);
    const QImage frame = win->canvas()->captureRenderedViewport();
    ASSERT_FALSE(frame.isNull());
    if (win->canvas()->isHardwareAccelerated() && win->canvas()->viewportRenderer()) {
        EXPECT_EQ(win->canvas()->viewportRenderer()->uploadedBufferId(), expectedBufId);
    }

    const bool prevForce = ct::ui::ViewportRenderSettings::isForceSoftwareRender();
    const auto restoreForce = qScopeGuard([prevForce]() {
        ct::ui::ViewportRenderSettings::setForceSoftwareRender(prevForce);
    });
    ct::ui::ViewportRenderSettings::setForceSoftwareRender(true);
    ct::ImageCanvas swCanvas;
    EXPECT_EQ(swCanvas.activeBackendKind(), ct::ui::ViewportBackendKind::Software);
    EXPECT_FALSE(swCanvas.isHardwareAccelerated());
}

TEST(CtImagePipeline, ViewportHighRes3072WindowLevelAndLivePreviewBenchmark) {
    const int kDim = 3072;
    auto buildRamp = [&](quint16 offset) {
        return ct::imaging::ImageBuffer::createFilled(
            kDim, kDim, ct::imaging::PixelFormat::Gray16, 16,
            ct::imaging::IntensitySemantics::RawDetectorCounts,
            [offset](cv::Mat &m) {
                for (int y = 0; y < m.rows; ++y) {
                    auto *row = m.ptr<quint16>(y);
                    const quint16 base = static_cast<quint16>((y * 21 + offset) & 0xFFFF);
                    for (int x = 0; x < m.cols; ++x) {
                        row[x] = static_cast<quint16>((base + x * 21) & 0xFFFF);
                    }
                }
            });
    };

    auto doc = std::make_unique<ct::imaging::ImageDocument>();
    doc->loadFromMemoryBuffer(buildRamp(0), QStringLiteral("Bench3072"), {}, {}, false);
    ct::ImageCanvas canvas;
    canvas.bindDocument(doc.get());
    canvas.resize(800, 800);
    canvas.show();
    canvas.syncFromDocument(true);
    QApplication::processEvents();
    const QImage warmup = canvas.captureRenderedViewport();
    ASSERT_FALSE(warmup.isNull());

    const std::uint64_t uploadsBeforeWl =
        canvas.viewportRenderer() ? canvas.viewportRenderer()->textureUploadCount() : 0;

    QVector<double> wlTimesMs;
    wlTimesMs.reserve(60);
    QElapsedTimer timer;
    for (int i = 0; i < 60; ++i) {
        timer.restart();
        canvas.applyWindowLevel(20000.0 + i * 350.0, 24000.0 + i * 200.0, 1.0 + (i % 5) * 0.1, (i % 10) == 0);
        const QImage f = canvas.captureRenderedViewport();
        ASSERT_FALSE(f.isNull());
        wlTimesMs.append(static_cast<double>(timer.nsecsElapsed()) / 1e6);
    }
    if (canvas.isHardwareAccelerated() && canvas.viewportRenderer()) {
        EXPECT_EQ(canvas.viewportRenderer()->textureUploadCount(), uploadsBeforeWl);
    }

    std::vector<ct::imaging::ImageBuffer> liveFrames;
    liveFrames.reserve(30);
    for (int i = 0; i < 30; ++i) {
        liveFrames.push_back(buildRamp(static_cast<quint16>((i + 1) * 97)));
    }
    QVector<double> liveTimesMs;
    liveTimesMs.reserve(30);
    for (int i = 0; i < 30; ++i) {
        timer.restart();
        doc->loadFromMemoryBuffer(liveFrames[static_cast<std::size_t>(i)],
                                  QStringLiteral("BenchLive3072"), {}, {}, false);
        canvas.refreshPresentationFromDocument(true);
        const QImage f = canvas.captureRenderedViewport();
        ASSERT_FALSE(f.isNull());
        liveTimesMs.append(static_cast<double>(timer.nsecsElapsed()) / 1e6);
    }

    auto statsOf = [](QVector<double> v) {
        std::sort(v.begin(), v.end());
        const double sum = std::accumulate(v.begin(), v.end(), 0.0);
        const double mean = sum / std::max<qsizetype>(1, v.size());
        const double p50 = v[v.size() / 2];
        const double p95 = v[std::min(v.size() - 1, static_cast<qsizetype>(v.size() * 95 / 100))];
        return std::tuple{mean, p50, p95, mean > 0.0 ? 1000.0 / mean : 0.0};
    };
    const auto [wlMean, wlP50, wlP95, wlFps] = statsOf(wlTimesMs);
    const auto [liveMean, liveP50, liveP95, liveFps] = statsOf(liveTimesMs);
    const QString backend = canvas.viewportRenderer() ? canvas.viewportRenderer()->backendName()
                                                      : QStringLiteral("Unknown");
    const QByteArray benchDirEnv = qgetenv("CTSTUDIO_BENCH_OUT");
    if (!benchDirEnv.isEmpty()) {
        const QString outDir = QString::fromLocal8Bit(benchDirEnv);
        QDir().mkpath(outDir);
        QFile f(QDir(outDir).filePath(QStringLiteral("benchmark_report.md")));
        if (f.open(QIODevice::WriteOnly | QIODevice::Text | QIODevice::Truncate)) {
            const QString md = QStringLiteral(
                "# Stage 3 Viewport Benchmark (3072x3072 Mono16)\n\n"
                "- Backend: `%1` (accelerated=%2)\n"
                "- Continuous W/L drags (60 frames): p50=%3 ms, p95=%4 ms, mean=%5 ms (~%6 FPS)\n"
                "- Live frame upload + render (30 frames): p50=%7 ms, p95=%8 ms, mean=%9 ms (~%10 FPS)\n")
                .arg(backend)
                .arg(canvas.isHardwareAccelerated() ? QStringLiteral("true") : QStringLiteral("false"))
                .arg(wlP50, 0, 'f', 2)
                .arg(wlP95, 0, 'f', 2)
                .arg(wlMean, 0, 'f', 2)
                .arg(wlFps, 0, 'f', 1)
                .arg(liveP50, 0, 'f', 2)
                .arg(liveP95, 0, 'f', 2)
                .arg(liveMean, 0, 'f', 2)
                .arg(liveFps, 0, 'f', 1);
            f.write(md.toUtf8());
        }
    }
    EXPECT_GT(wlFps, 1.0);
    EXPECT_GT(liveFps, 1.0);
}

TEST(CtImagePipeline, ViewportVramLruEvictionPreservesActiveContextAndFirstFramePixels) {
    const std::size_t prevBudget = ct::ui::ViewportRenderSettings::vramBudgetBytes();
    const auto restoreBudget = qScopeGuard([prevBudget]() {
        ct::ui::ViewportRenderSettings::setVramBudgetBytes(prevBudget);
    });
    ct::ui::ViewportRenderSettings::setVramBudgetBytes(16ULL * 1024ULL * 1024ULL);

    // 1. Load a 3072x3072 Mono16 texture (~18 MiB) on viewport 1, then hide it so it is LRU-evictable.
    auto doc1 = std::make_unique<ct::imaging::ImageDocument>();
    auto buf1 = ct::imaging::ImageBuffer::createFilled(
        3072, 3072, ct::imaging::PixelFormat::Gray16, 16,
        ct::imaging::IntensitySemantics::RawDetectorCounts,
        [](cv::Mat &m) { m.setTo(cv::Scalar(12000)); });
    doc1->loadFromMemoryBuffer(std::move(buf1), QStringLiteral("LruHidden3072"), {}, {}, false);
    ct::ImageCanvas canvas1;
    canvas1.bindDocument(doc1.get());
    canvas1.resize(256, 256);
    canvas1.show();
    canvas1.syncFromDocument(true);
    QApplication::processEvents();
    const QImage first1 = canvas1.captureRenderedViewport();
    ASSERT_FALSE(first1.isNull());
    canvas1.hide();
    QApplication::processEvents();

    // 2. Load bright uniform Mono16 texture on viewport 2, verify GL context preservation and first-frame pixels.
    auto doc2 = std::make_unique<ct::imaging::ImageDocument>();
    auto buf2 = ct::imaging::ImageBuffer::createFilled(
        512, 512, ct::imaging::PixelFormat::Gray16, 16,
        ct::imaging::IntensitySemantics::RawDetectorCounts,
        [](cv::Mat &m) { m.setTo(cv::Scalar(60000)); });
    doc2->loadFromMemoryBuffer(std::move(buf2), QStringLiteral("LruActive512"), {}, {}, false);
    ct::ImageCanvas canvas2;
    canvas2.bindDocument(doc2.get());
    canvas2.resize(320, 320);
    canvas2.show();
    canvas2.syncFromDocument(true);
    QApplication::processEvents();

    const QImage first2 = canvas2.captureRenderedViewport();
    ASSERT_FALSE(first2.isNull());
    const QColor center = first2.pixelColor(first2.width() / 2, first2.height() / 2);
    EXPECT_GE(center.red(), 190);
    EXPECT_GE(center.green(), 190);
    EXPECT_GE(center.blue(), 190);

    if (canvas2.isHardwareAccelerated() && canvas2.viewportRenderer()) {
        // Explicit mid-context check: crossing VRAM budget while caller GL context is current must NOT clear it!
        auto *glWidget = qobject_cast<QOpenGLWidget *>(canvas2.viewportRenderer()->surfaceWidget());
        if (glWidget && glWidget->context()) {
            glWidget->makeCurrent();
            QOpenGLContext *before = QOpenGLContext::currentContext();
            ASSERT_EQ(before, glWidget->context());
            if (auto *r1 = canvas1.viewportRenderer()) {
                ct::ui::ViewportRenderSettings::notifyViewportTextureBytes(
                    r1, 18ULL * 1024ULL * 1024ULL, false);
                ct::ui::ViewportRenderSettings::notifyViewportTextureBytes(
                    canvas2.viewportRenderer(), 1ULL * 1024ULL * 1024ULL, true);
            }
            EXPECT_EQ(QOpenGLContext::currentContext(), before);
            glWidget->doneCurrent();
        }
    }
}

TEST(CtImagePipeline, SoftwareCaptureUsesCanvasSizeBeforeFirstLayout) {
    QWidget parent;
    ct::ui::SoftwareImageViewport surface(&parent);
    surface.resize(100, 30);
    ct::ui::ViewportRenderParams params;
    params.viewportSize = QSize(560, 465);
    surface.setRenderParams(params);
    QSize overlaySize;
    surface.setOverlayPainter([&](QPainter &, const QSize &size) { overlaySize = size; });
    const QImage first = surface.captureRenderedFrame();
    ASSERT_FALSE(first.isNull());
    EXPECT_EQ(first.size(), params.viewportSize * surface.devicePixelRatioF());
    EXPECT_EQ(overlaySize, params.viewportSize);
}

TEST(CtImagePipeline, MeasurementCommitUndoRedoAndAsyncMetrologyRefreshOverlay) {
    auto countDiffPixels = [](const QImage &a, const QImage &b) -> int {
        if (a.size() != b.size() || a.isNull() || b.isNull()) return -1;
        const QImage ca = a.convertToFormat(QImage::Format_RGBA8888);
        const QImage cb = b.convertToFormat(QImage::Format_RGBA8888);
        int diff = 0;
        for (int y = 0; y < ca.height(); ++y) {
            const auto *pa = ca.constScanLine(y);
            const auto *pb = cb.constScanLine(y);
            for (int x = 0; x < ca.width(); ++x) {
                const int i = x * 4;
                if (std::abs(int(pa[i]) - int(pb[i])) +
                        std::abs(int(pa[i + 1]) - int(pb[i + 1])) +
                        std::abs(int(pa[i + 2]) - int(pb[i + 2])) >
                    12) {
                    ++diff;
                }
            }
        }
        return diff;
    };

    ct::ImageWindow win(QStringLiteral("doc.metrology.refresh"));
    auto *probe = win.findChild<QLabel *>(QStringLiteral("ImageProbe"));
    ASSERT_NE(probe, nullptr);
    // Exercise wide font metrics even on hosts whose default fonts fit.
    auto probeFont = probe->font();
    probeFont.setStretch(QFont::ExtraExpanded);
    probe->setFont(probeFont);
    auto buf = ct::imaging::ImageBuffer::createFilled(
        256, 256, ct::imaging::PixelFormat::Gray16, 16,
        ct::imaging::IntensitySemantics::RawDetectorCounts, [](cv::Mat &m) {
            m.setTo(cv::Scalar(2000));
            m.colRange(96, 160).setTo(cv::Scalar(60000));
        });
    win.openInMemoryBuffer(std::move(buf), QStringLiteral("EdgePhantom"),
                           QStringLiteral("Mono16"), QString(), false);
    auto *canvas = win.canvas();
    ASSERT_NE(canvas, nullptr);

    ct::proc::EdgeDetectOptions eo{};
    eo.enabled = false;
    eo.bandWidthPx = 9;
    eo.smoothSigma = 1.0;
    eo.gradientThresholdRatio = 0.25;
    win.setPixelSpacingUndoable(0.0);
    win.setEdgeDetectOptionsUndoable(eo);
    win.history().clear();

    win.resize(560, 520);
    win.show();
    canvas->fitToWindow();
    QApplication::processEvents();

    const QImage baselineFrame = canvas->captureRenderedViewport();
    ASSERT_FALSE(baselineFrame.isNull());
    ASSERT_EQ(baselineFrame.size(), canvas->size() * canvas->devicePixelRatioF());

    canvas->setToolMode(ct::ImageCanvas::ToolMode::Line);
    const QPointF p1(canvas->width() * 0.5 - 70.0, canvas->height() * 0.5);
    const QPointF p2(canvas->width() * 0.5 + 70.0, canvas->height() * 0.5);

    QMouseEvent press(QEvent::MouseButtonPress, p1, canvas->mapToGlobal(p1),
                      Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QCoreApplication::sendEvent(canvas, &press);
    QMouseEvent move(QEvent::MouseMove, p2, canvas->mapToGlobal(p2),
                     Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
    QCoreApplication::sendEvent(canvas, &move);
    QApplication::processEvents();

    const QImage draftFrame = canvas->captureRenderedViewport();
    ASSERT_FALSE(draftFrame.isNull());
    ASSERT_EQ(draftFrame.size(), baselineFrame.size())
        << "Changing the pixel readout must not resize the viewport";
    EXPECT_GT(countDiffPixels(draftFrame, baselineFrame), 20);

    QMouseEvent release(QEvent::MouseButtonRelease, p2, canvas->mapToGlobal(p2),
                        Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QCoreApplication::sendEvent(canvas, &release);
    QApplication::processEvents();

    ASSERT_EQ(canvas->measurements().size(), 1u);
    EXPECT_FALSE(canvas->measurements().front().edgeDetected);
    const QImage committedNoEdgeFrame = canvas->captureRenderedViewport();
    EXPECT_GT(countDiffPixels(committedNoEdgeFrame, draftFrame), 10);

    eo.enabled = true;
    win.setEdgeDetectOptionsUndoable(eo);
    QElapsedTimer waitTimer;
    waitTimer.start();
    while (!canvas->measurements().front().edgeDetected && waitTimer.elapsed() < 3000) {
        QApplication::processEvents();
        QThread::msleep(15);
    }
    ASSERT_TRUE(canvas->measurements().front().edgeDetected);
    QApplication::processEvents();

    const QImage edgeFrame = canvas->captureRenderedViewport();
    EXPECT_GT(countDiffPixels(edgeFrame, committedNoEdgeFrame), 10);

    win.setPixelSpacingUndoable(0.05);
    QApplication::processEvents();
    const QImage calibratedFrame = canvas->captureRenderedViewport();
    EXPECT_GT(countDiffPixels(calibratedFrame, edgeFrame), 10);

    EXPECT_TRUE(win.undo()); // Undo spacing change
    QApplication::processEvents();
    EXPECT_TRUE(win.undo()); // Undo auto-edge toggle
    QApplication::processEvents();
    EXPECT_TRUE(win.undo()); // Undo committed line
    QApplication::processEvents();
    ASSERT_TRUE(canvas->measurements().empty());
    const QImage undoneFrame = canvas->captureRenderedViewport();
    EXPECT_EQ(countDiffPixels(undoneFrame, baselineFrame), 0);

    EXPECT_TRUE(win.redo()); // Redo committed line
    QApplication::processEvents();
    ASSERT_EQ(canvas->measurements().size(), 1u);
    const QImage redoneFrame = canvas->captureRenderedViewport();
    EXPECT_GT(countDiffPixels(redoneFrame, baselineFrame), 20);
}

TEST(CtImagePipeline, LineHandleDragAutoEdgeZeroFlicker) {
    // 1. Unit check: pure-geometry recompute (src.empty()) must preserve edge state while enabled,
    //    and clear it only when auto-edge is disabled.
    ct::proc::MeasurementItem unitItem;
    unitItem.kind = ct::proc::MeasurementKind::Line;
    unitItem.autoEdgeEnabled = true;
    unitItem.edgeDetected = true;
    unitItem.edgePoint1 = QPointF(96.0, 128.0);
    unitItem.edgePoint2 = QPointF(160.0, 128.0);
    unitItem.edgeDistancePx = 64.0;
    unitItem.points = {QPointF(60.0, 128.0), QPointF(200.0, 128.0)};

    ct::proc::EdgeDetectOptions eo{};
    eo.enabled = true;
    eo.mode = ct::proc::EdgeDetectorMode::Caliper1D;
    eo.bandWidthPx = 9;
    eo.smoothSigma = 1.0;
    eo.gradientThresholdRatio = 0.25;

    ct::proc::recomputeMeasurement(unitItem, cv::Mat(), eo);
    EXPECT_TRUE(unitItem.edgeDetected);
    EXPECT_DOUBLE_EQ(unitItem.edgeDistancePx, 64.0);
    EXPECT_NEAR(unitItem.fullLengthPx, 140.0, 1e-6);

    eo.enabled = false;
    ct::proc::recomputeMeasurement(unitItem, cv::Mat(), eo);
    EXPECT_FALSE(unitItem.edgeDetected);
    EXPECT_NEAR(unitItem.edgeDistancePx, 140.0, 1e-6);

    // 2. End-to-end handle drag on an edge phantom: auto-edge must stay true on every MouseMove.
    ct::ImageWindow win(QStringLiteral("doc.metrology.zero.flicker"));
    auto buf = ct::imaging::ImageBuffer::createFilled(
        256, 256, ct::imaging::PixelFormat::Gray16, 16,
        ct::imaging::IntensitySemantics::RawDetectorCounts, [](cv::Mat &m) {
            m.setTo(cv::Scalar(2000));
            m.colRange(96, 160).setTo(cv::Scalar(60000));
        });
    win.openInMemoryBuffer(std::move(buf), QStringLiteral("EdgePhantomZeroFlicker"),
                           QStringLiteral("Mono16"), QString(), false);
    auto *canvas = win.canvas();
    ASSERT_NE(canvas, nullptr);

    eo.enabled = true;
    win.setPixelSpacingUndoable(0.0);
    win.setEdgeDetectOptionsUndoable(eo);
    win.history().clear();

    win.resize(560, 520);
    win.show();
    canvas->fitToWindow();
    QApplication::processEvents();

    const QPointF p1(canvas->width() * 0.5 - 85.0, canvas->height() * 0.5);
    const QPointF p2(canvas->width() * 0.5 + 85.0, canvas->height() * 0.5);
    canvas->setToolMode(ct::ImageCanvas::ToolMode::Line);
    QMouseEvent pressDraw(QEvent::MouseButtonPress, p1, canvas->mapToGlobal(p1),
                          Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QCoreApplication::sendEvent(canvas, &pressDraw);
    QMouseEvent moveDraw(QEvent::MouseMove, p2, canvas->mapToGlobal(p2),
                         Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
    QCoreApplication::sendEvent(canvas, &moveDraw);
    QMouseEvent releaseDraw(QEvent::MouseButtonRelease, p2, canvas->mapToGlobal(p2),
                            Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QCoreApplication::sendEvent(canvas, &releaseDraw);
    QApplication::processEvents();

    ASSERT_EQ(canvas->measurements().size(), 1u);
    ASSERT_TRUE(canvas->measurements().front().edgeDetected);

    // Grab handle 1 and drag across 5 consecutive MouseMove events
    canvas->setToolMode(ct::ImageCanvas::ToolMode::Pan);
    QMouseEvent pressHandle(QEvent::MouseButtonPress, p2, canvas->mapToGlobal(p2),
                            Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QCoreApplication::sendEvent(canvas, &pressHandle);

    const std::array<QPointF, 5> dragDeltas = {
        QPointF(4.0, 3.0), QPointF(8.0, 6.0), QPointF(10.0, -4.0),
        QPointF(12.0, -8.0), QPointF(16.0, 0.0)
    };
    QImage firstDragFrame;
    QImage lastDragFrame;
    for (std::size_t i = 0; i < dragDeltas.size(); ++i) {
        const QPointF wp = p2 + dragDeltas[i];
        QMouseEvent dragMove(QEvent::MouseMove, wp, canvas->mapToGlobal(wp),
                             Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(canvas, &dragMove);
        QApplication::processEvents();
        ASSERT_TRUE(canvas->measurements().front().edgeDetected)
            << "Auto-edge dropped during handle drag step " << i;
        EXPECT_NEAR(canvas->measurements().front().edgeDistancePx, 64.0, 2.5);
        if (i == 0) firstDragFrame = canvas->captureRenderedViewport();
        if (i + 1 == dragDeltas.size()) lastDragFrame = canvas->captureRenderedViewport();
    }

    const QPointF finalWp = p2 + dragDeltas.back();
    QMouseEvent releaseHandle(QEvent::MouseButtonRelease, finalWp, canvas->mapToGlobal(finalWp),
                              Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QCoreApplication::sendEvent(canvas, &releaseHandle);
    QApplication::processEvents();
    ASSERT_TRUE(canvas->measurements().front().edgeDetected);
    EXPECT_NE(firstDragFrame, lastDragFrame);
}

int main(int argc, char **argv) {
    QGuiApplication::setAttribute(Qt::AA_DontCreateNativeWidgetSiblings);
    ct::ui::ViewportRenderSettings::configureApplicationOpenGL(argc, argv);
    QApplication app(argc, argv);
    app.setOrganizationName(QStringLiteral("ctstudio-pipeline-test"));
    app.setApplicationName(QStringLiteral("CtImagePipelineTest"));
    QStandardPaths::setTestModeEnabled(true);
    ct::i18n::installTranslators(app, QStringLiteral("zh_CN"));
    QTemporaryDir logDir;
    ct::logging::initialize(std::filesystem::path(logDir.path().toStdWString()),
                            "pipeline-test", false);
    ::testing::InitGoogleTest(&argc, argv);
    const int rc = RUN_ALL_TESTS();
    ct::imaging::ImageProcessingRuntime::instance().shutdownBlocking();
    ct::logging::shutdown();
    return rc;
}
