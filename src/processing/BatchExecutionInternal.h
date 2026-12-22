#pragma once

#include "BatchProcessing.h"
#include "io/CtImageCodec.h"
#include "io/ImageCodecRegistry.h"

#include <QByteArray>
#include <QDir>
#include <QJsonArray>
#include <QJsonObject>
#include <QRect>
#include <QSemaphore>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QThread>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <opencv2/core.hpp>

namespace ct::proc::detail {

using Type = io::RawPixelType;

struct Frame {
    QString path, group, cache, error, relOutput, notes;
    int z = 0, ordinal = 0, sliceCount = 1;
    io::ImageDataDescriptor g;
    Type source{};
    qint64 invalid = 0, clipped = 0;
    bool mapped = false;
    bool skipped = false;
    bool isRgb24 = false;
    bool cacheIsF32 = false;
    double low = 0.0, high = 0.0;
    QString backend = QStringLiteral("CPU");
    qint64 elapsed = 0;
    cv::Mat residentMat; // Optional in-memory two-stage buffer (zero .cache disk I/O & re-decode)
};

struct Unit {
    std::vector<Frame> frames;
    QString error;
    int writtenCount = 0;
    QJsonArray details;
};

enum class StorageKind { Ssd, Hdd, Unknown };

struct BatchIoSchedule {
    StorageKind srcKind = StorageKind::Unknown;
    StorageKind dstKind = StorageKind::Unknown;
    bool samePhysicalHdd = false;
    int readSlots = 4;
    int writeSlots = 4;
    qint64 prefetchBudgetBytes = 64LL << 20;
};

struct ScopedOpenCvThreads {
    bool active = false;
    explicit ScopedOpenCvThreads(int n);
    ~ScopedOpenCvThreads();
    ScopedOpenCvThreads(const ScopedOpenCvThreads &) = delete;
    ScopedOpenCvThreads &operator=(const ScopedOpenCvThreads &) = delete;
};

// Single-thread sequential file prefetcher with bounded RAM budget (used for HDD sources
// to eliminate multi-thread seek thrashing while keeping all worker cores saturated).
class BoundedFilePrefetcher {
public:
    struct Item {
        int unitIndex = -1;
        QByteArray bytes; // Empty => worker decodes by file path directly
    };

    BoundedFilePrefetcher(const QStringList &unitPaths,
                          const std::vector<bool> &unitHasError,
                          const BatchProcessingPlan &plan,
                          BatchControl &control,
                          qint64 maxBufferBytes);
    ~BoundedFilePrefetcher();
    BoundedFilePrefetcher(const BoundedFilePrefetcher &) = delete;
    BoundedFilePrefetcher &operator=(const BoundedFilePrefetcher &) = delete;

    void stop();
    bool pop(Item *out);

private:
    BatchControl &control_;
    qint64 maxBytes_ = 0;
    std::mutex mu_;
    std::condition_variable notFull_;
    std::condition_variable notEmpty_;
    std::deque<Item> queue_;
    qint64 queuedBytes_ = 0;
    bool done_ = false;
    std::atomic_bool stopped_{false};
    std::jthread producer_;
};

// Coordinates bounded two-stage in-RAM residency with automatic disk .cache spill if runtime bytes exceed ceiling.
void require(bool ok, QString error = {});

struct InMemorySpillTracker {
    std::atomic<qint64> usedBytes{0};
    qint64 maxBytes = 0;
    std::mutex cacheMutex;
    std::unique_ptr<QTemporaryDir> *cacheDir = nullptr;
    QDir jobDir;

    bool tryReserve(qint64 bytes) {
        if (bytes <= 0)
            return true;
        qint64 cur = usedBytes.load(std::memory_order_relaxed);
        while (cur + bytes <= maxBytes) {
            if (usedBytes.compare_exchange_weak(cur, cur + bytes, std::memory_order_acq_rel,
                                                std::memory_order_relaxed))
                return true;
        }
        return false;
    }

    QString ensureSpillPath(int ordinal) {
        std::lock_guard<std::mutex> lock(cacheMutex);
        if (!cacheDir)
            return {};
        if (!*cacheDir) {
            *cacheDir = std::make_unique<QTemporaryDir>(jobDir.filePath(QStringLiteral(".cache-XXXXXX")));
            require((*cacheDir)->isValid(), QStringLiteral("Cannot create workspace"));
        }
        return (*cacheDir)->filePath(QString::number(ordinal));
    }
};

template <class Work>
void runParallel(int count, int threads, BatchControl &control, Work fn) {
    control.total = count;
    control.completed = 0;
    if (count <= 0)
        return;
    const int nWorkers = qMax(1, qMin(count, threads));
    if (nWorkers == 1) {
        for (int j = 0; j < count; ++j) {
            if (control.cancel)
                return;
            while (control.pause && !control.cancel)
                QThread::msleep(30);
            if (control.cancel)
                return;
            fn(j);
            ++control.completed;
        }
        return;
    }
    std::atomic_int next{};
    std::vector<std::jthread> workers;
    workers.reserve(static_cast<std::size_t>(nWorkers));
    for (int i = 0; i < nWorkers; ++i) {
        workers.emplace_back([&] {
            while (!control.cancel) {
                const int j = next++;
                if (j >= count)
                    return;
                while (control.pause && !control.cancel)
                    QThread::msleep(30);
                if (control.cancel)
                    return;
                fn(j);
                ++control.completed;
            }
        });
    }
}

// ---- BatchStorageScheduler.cpp ----
QSemaphore &sharedCudaSlots();
void require(bool ok, QString error);
QString safeJobOutputPath(const QDir &jobDir, const QString &relOutput);
QString reason();
void check(BatchControl &c);
void saveBytesAtomic(const QString &path, const QByteArray &bytes);
qint64 memoryBudgetBytes(int budgetPercent = 75);
QString volumeKeyForPath(const QString &path);
StorageKind detectStorageKind(const QString &path);
BatchIoSchedule computeIoSchedule(const QString &sampleInputPath,
                                  const QString &outputDirPath,
                                  int threads,
                                  qint64 memBudgetBytes);
bool isRawMemoryPrefetchable(const QString &path, const BatchProcessingPlan &p);
QString computeCommonRoot(const QStringList &paths);
QString createReadableJobFolder(const QDir &parentDir);
void verifyWrittenFile(const QString &path,
                       const io::EncodedImage &a,
                       const BatchProcessingPlan &p,
                       BatchControl &c);
void verifyWrittenFileFast(const QString &path,
                           const io::EncodedImage &a,
                           BatchControl &c);
void writeEncodedAtomically(const QString &finalPath,
                            const io::EncodedImage &encoded,
                            bool isRgb24,
                            const BatchProcessingPlan &p,
                            BatchControl &control,
                            QSemaphore &writes,
                            QString *recoveredOut);
bool tryRecoverFile(const QString &priorPath,
                    const QString &finalPath,
                    const io::EncodedImage &encoded,
                    const BatchProcessingPlan &p,
                    BatchControl &control,
                    QSemaphore &writes);
void logBatchJobStart(const BatchProcessingPlan &p);
void recordBatchJobDiagnostic(const BatchProcessingPlan &p, const BatchJobReport &report);

// ---- BatchFramePipeline.cpp ----
bool isUnsignedOnlyAlgorithm(const QString &id);
bool isRgbSupportedExtension(const QString &ext);
int opencvColormapFromName(const QString &name);
cv::Mat doubles(const cv::Mat &m);
QJsonArray triple(const std::array<double, 3> &v);
QRect safePartialDecodeRoi(const Frame &f, const BatchProcessingPlan &p);
io::LoadedCtImage decodeImageForBatch(const QString &path,
                                      const BatchProcessingPlan &p,
                                      int z,
                                      const QRect &partialRoi,
                                      const QByteArray *prefetchedBytes,
                                      bool *outRoiApplied);
io::LoadedCtImage decodeImage(const QString &path, const BatchProcessingPlan &p, int z);
bool computeEffectiveRoi(const Frame &f,
                         const BatchProcessingPlan &p,
                         int width,
                         int height,
                         QRect *outRoi,
                         bool *outSkipped,
                         QString *outError);
bool prepareFrameGeometryAndRoi(Frame &f,
                                const BatchProcessingPlan &p,
                                const io::ImageDataDescriptor &d,
                                bool roiAlreadyApplied,
                                const QRect &appliedRoi,
                                io::ImageDataDescriptor *outGeom,
                                QRect *outRoi);
cv::Mat descriptorToMat(const io::ImageDataDescriptor &d);
void computeRangeCpu(Frame &f, const cv::Mat &m);
cv::Mat applyDisplayMappingStep(const cv::Mat &src,
                                const FilterParameterMap &params,
                                bool *outIsRgb24);
Type targetTypeForFrame(const BatchProcessingPlan &p, const Frame &f);
bool willApplyBitDepthMapping(const BatchProcessingPlan &p, Type srcType, Type dstType);
cv::Mat prepareCpu(Frame &f,
                   const BatchProcessingPlan &p,
                   const io::LoadedCtImage &image,
                   BatchControl &control,
                   bool roiAlreadyApplied = false,
                   const QRect &appliedRoi = {});
QByteArray convertCpu(Frame &f,
                      const BatchProcessingPlan &p,
                      const cv::Mat &source,
                      double low,
                      double high);
bool tryDirectNativeConvert(Frame &f,
                            const BatchProcessingPlan &p,
                            const io::LoadedCtImage &image,
                            bool roiAlreadyApplied,
                            const QRect &appliedRoi,
                            QByteArray *outBytes);
double slicePosition(const Frame &f);
QJsonObject buildFrameDetailJson(const Frame &f, const QString &recoveredFrom, qint64 totalMs);
void processUnitTwoStage(Unit &unit,
                         const BatchProcessingPlan &p,
                         BatchControl &control,
                         QSemaphore &reads,
                         QSemaphore &writes,
                         qint64 limit,
                         bool writeCacheToDisk,
                         bool keepInMemory = false,
                         const QByteArray *prefetchedSingle = nullptr,
                         InMemorySpillTracker *spillTracker = nullptr);

// ---- BatchCudaBridge.cpp ----
#ifdef CT_CUDA_BATCH
bool isCudaSupportedStep(const ProcessingRecipeStep &step);
int countCudaEligibleSteps(const ProcessingRecipePreset &recipe);
bool hasHeavyCudaStep(const ProcessingRecipePreset &recipe);
bool shouldUseCudaForFrame(const BatchProcessingPlan &p,
                           int width,
                           int height,
                           bool willMap,
                           QString *reasonOut);
bool tryProcessFrameCuda(Frame &f,
                         const BatchProcessingPlan &p,
                         const io::LoadedCtImage &image,
                         bool singleStage,
                         double sharedLow,
                         double sharedHigh,
                         QByteArray *outBytesSingleStage,
                         cv::Mat *outMatTwoStage,
                         BatchControl &control,
                         bool roiAlreadyApplied = false,
                         const QRect &appliedRoi = {});
bool tryMapResidentMatCuda(Frame &f,
                           const BatchProcessingPlan &p,
                           const cv::Mat &srcMat,
                           double sharedLow,
                           double sharedHigh,
                           QByteArray *outBytes,
                           BatchControl &control);
#endif

} // namespace ct::proc::detail
