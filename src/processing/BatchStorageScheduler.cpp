#include "BatchExecutionInternal.h"
#include "Logging.h"

#include <QDateTime>
#include <mutex>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QSaveFile>
#include <QStorageInfo>
#include <QTemporaryDir>
#include <QUuid>
#include <algorithm>
#include <chrono>
#include <cwctype>
#include <opencv2/core.hpp>
#ifdef _WIN32
#include <qt_windows.h>
#include <winioctl.h>
#endif

namespace ct::proc::detail {
using namespace io;

namespace {
std::mutex &cvThreadMutex() {
    static std::mutex m;
    return m;
}
int &cvThreadRefCount() {
    static int c = 0;
    return c;
}
int &cvThreadSaved() {
    static int s = 0;
    return s;
}
} // namespace

ScopedOpenCvThreads::ScopedOpenCvThreads(int n) {
    if (n > 0) {
        std::lock_guard<std::mutex> lock(cvThreadMutex());
        if (cvThreadRefCount() == 0) {
            cvThreadSaved() = cv::getNumThreads();
            cv::setNumThreads(n);
        }
        ++cvThreadRefCount();
        active = true;
    }
}

ScopedOpenCvThreads::~ScopedOpenCvThreads() {
    if (active) {
        std::lock_guard<std::mutex> lock(cvThreadMutex());
        if (cvThreadRefCount() > 0 && --cvThreadRefCount() == 0) {
            cv::setNumThreads(cvThreadSaved());
        }
    }
}

BoundedFilePrefetcher::BoundedFilePrefetcher(const QStringList &unitPaths,
                                             const std::vector<bool> &unitHasError,
                                             const BatchProcessingPlan &plan,
                                             BatchControl &control,
                                             qint64 maxBufferBytes)
    : control_(control),
      maxBytes_(qMax<qint64>(32LL << 20, maxBufferBytes)) {
    const qint64 maxSingleFile = qMax<qint64>(16LL << 20, maxBytes_ / 2);
    producer_ = std::jthread([this, unitPaths, unitHasError, plan, maxSingleFile] {
        for (int i = 0; i < unitPaths.size(); ++i) {
            {
                std::unique_lock<std::mutex> lock(mu_);
                while (control_.pause && !control_.cancel && !stopped_.load(std::memory_order_acquire))
                    notFull_.wait_for(lock, std::chrono::milliseconds(20));
            }
            if (control_.cancel || stopped_.load(std::memory_order_acquire))
                break;

            QByteArray data;
            const QString &path = unitPaths[i];
            if (!unitHasError[static_cast<std::size_t>(i)] && isRawMemoryPrefetchable(path, plan)) {
                QFile f(path);
                const qint64 sz = f.size();
                if (sz > 0 && sz <= maxSingleFile && f.open(QIODevice::ReadOnly)) {
                    data = f.readAll();
                }
            }

            std::unique_lock<std::mutex> lock(mu_);
            while (!stopped_.load(std::memory_order_acquire) && !control_.cancel &&
                   !queue_.empty() && queuedBytes_ + data.size() > maxBytes_) {
                notFull_.wait_for(lock, std::chrono::milliseconds(25));
            }
            if (stopped_.load(std::memory_order_acquire) || control_.cancel)
                break;
            queuedBytes_ += data.size();
            queue_.push_back(Item{i, std::move(data)});
            notEmpty_.notify_one();
        }
        {
            std::lock_guard<std::mutex> lock(mu_);
            done_ = true;
        }
        notEmpty_.notify_all();
    });
}

BoundedFilePrefetcher::~BoundedFilePrefetcher() { stop(); }

void BoundedFilePrefetcher::stop() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        stopped_.store(true, std::memory_order_release);
        queue_.clear();
        queuedBytes_ = 0;
    }
    notFull_.notify_all();
    notEmpty_.notify_all();
    if (producer_.joinable())
        producer_.join();
}

bool BoundedFilePrefetcher::pop(Item *out) {
    std::unique_lock<std::mutex> lock(mu_);
    while (queue_.empty() && !done_ && !stopped_.load(std::memory_order_acquire) && !control_.cancel) {
        notEmpty_.wait_for(lock, std::chrono::milliseconds(25));
    }
    if (queue_.empty() || control_.cancel || stopped_.load(std::memory_order_acquire))
        return false;
    *out = std::move(queue_.front());
    queue_.pop_front();
    queuedBytes_ = qMax<qint64>(0, queuedBytes_ - out->bytes.size());
    notFull_.notify_one();
    return true;
}

QSemaphore &sharedCudaSlots() {
    static QSemaphore sem(2);
    return sem;
}

void require(bool ok, QString error) {
    if (!ok)
        throw error.isEmpty() ? QStringLiteral("Invalid image data") : error;
}

QString safeJobOutputPath(const QDir &jobDir, const QString &relOutput) {
    require(!relOutput.isEmpty() && !QFileInfo(relOutput).isAbsolute(),
            QStringLiteral("Refusing non-relative batch output path"));
    const QString root = QDir::cleanPath(jobDir.absolutePath());
    const QString full = QDir::cleanPath(jobDir.absoluteFilePath(relOutput));
    const QString rootPrefix = root.endsWith(QLatin1Char('/')) ? root : (root + QLatin1Char('/'));
    require(full.startsWith(rootPrefix, Qt::CaseInsensitive),
            QStringLiteral("Refusing output path escaping job directory: ") + relOutput);
    return full;
}

QString reason() {
    try {
        throw;
    } catch (const QString &s) {
        return s;
    } catch (const std::exception &e) {
        return QString::fromUtf8(e.what());
    } catch (...) {
        return QStringLiteral("Unexpected failure");
    }
}

void check(BatchControl &c) {
    while (c.pause && !c.cancel)
        QThread::msleep(30);
    require(!c.cancel, QStringLiteral("Canceled"));
}

void saveBytesAtomic(const QString &path, const QByteArray &bytes) {
    QFileInfo fi(path);
    if (!fi.dir().exists())
        require(fi.dir().mkpath(QStringLiteral(".")), QStringLiteral("Cannot create output directory: ") + fi.absolutePath());
    QSaveFile f(path);
    require(f.open(QIODevice::WriteOnly) && f.write(bytes) == bytes.size() && f.commit(),
            QStringLiteral("Write failed: ") + path);
}

qint64 memoryBudgetBytes(int budgetPercent) {
    const int pct = std::clamp(budgetPercent, 10, 90);
#ifdef _WIN32
    MEMORYSTATUSEX state{};
    state.dwLength = sizeof(state);
    if (GlobalMemoryStatusEx(&state)) {
        const qint64 totalLimit = static_cast<qint64>(
            (static_cast<double>(state.ullTotalPhys) * static_cast<double>(pct)) / 100.0);
        const qint64 availLimit = static_cast<qint64>(
            (static_cast<double>(state.ullAvailPhys) * static_cast<double>(std::clamp(pct + 5, 50, 95))) / 100.0);
        return qMax<qint64>(256LL << 20, qMin(totalLimit, availLimit));
    }
#endif
    return 1024LL * 1024 * 1024;
}


#ifdef _WIN32
static HANDLE openVolumeHandleForPath(const QString &path, QString *outMountRoot = nullptr) {
    const QString nativePath = QDir::toNativeSeparators(QDir::cleanPath(QFileInfo(path).absoluteFilePath()));
    if (nativePath.startsWith(QStringLiteral("\\\\")))
        return INVALID_HANDLE_VALUE;
    wchar_t mountRoot[MAX_PATH] = {};
    const std::wstring wpath = nativePath.toStdWString();
    if (!GetVolumePathNameW(wpath.c_str(), mountRoot, MAX_PATH))
        return INVALID_HANDLE_VALUE;
    if (outMountRoot)
        *outMountRoot = QString::fromWCharArray(mountRoot);
    const UINT dtype = GetDriveTypeW(mountRoot);
    if (dtype == DRIVE_REMOTE || dtype == DRIVE_CDROM || dtype == DRIVE_UNKNOWN || dtype == DRIVE_NO_ROOT_DIR)
        return INVALID_HANDLE_VALUE;
    wchar_t volGuid[MAX_PATH] = {};
    if (GetVolumeNameForVolumeMountPointW(mountRoot, volGuid, MAX_PATH)) {
        std::wstring devicePath(volGuid);
        while (!devicePath.empty() && devicePath.back() == L'\\')
            devicePath.pop_back();
        HANDLE h = CreateFileW(devicePath.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE)
            return h;
    }
    if (wcslen(mountRoot) >= 2 && mountRoot[1] == L':') {
        const wchar_t driveDev[7] = {L'\\', L'\\', L'.', L'\\', static_cast<wchar_t>(std::towupper(mountRoot[0])), L':', L'\0'};
        return CreateFileW(driveDev, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    }
    return INVALID_HANDLE_VALUE;
}
#endif

QString volumeKeyForPath(const QString &path) {
    const QString abs = QDir::cleanPath(QFileInfo(path).absoluteFilePath());
#ifdef _WIN32
    if (abs.startsWith(QStringLiteral("//")) || abs.startsWith(QStringLiteral("\\\\")))
        return QStringLiteral("UNC");
    QString mountRoot;
    HANDLE h = openVolumeHandleForPath(abs, &mountRoot);
    if (h != INVALID_HANDLE_VALUE) {
        STORAGE_DEVICE_NUMBER sdn{};
        DWORD returned = 0;
        const BOOL ok = DeviceIoControl(h, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0,
                                        &sdn, sizeof(sdn), &returned, nullptr);
        CloseHandle(h);
        if (ok && returned >= sizeof(STORAGE_DEVICE_NUMBER))
            return QStringLiteral("DISK#%1_%2").arg(sdn.DeviceType).arg(sdn.DeviceNumber);
    }
    if (!mountRoot.isEmpty())
        return mountRoot.toUpper();
    if (abs.size() >= 2 && abs[1] == QLatin1Char(':'))
        return abs.left(2).toUpper();
#endif
    return QStorageInfo(abs).device();
}

StorageKind detectStorageKind(const QString &path) {
#ifdef _WIN32
    HANDLE h = openVolumeHandleForPath(path);
    if (h == INVALID_HANDLE_VALUE)
        return StorageKind::Unknown;
    STORAGE_PROPERTY_QUERY query{};
    query.PropertyId = StorageDeviceSeekPenaltyProperty;
    query.QueryType = PropertyStandardQuery;
    DEVICE_SEEK_PENALTY_DESCRIPTOR desc{};
    DWORD returned = 0;
    const BOOL ok = DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY,
                                    &query, sizeof(query),
                                    &desc, sizeof(desc),
                                    &returned, nullptr);
    CloseHandle(h);
    if (ok && returned >= sizeof(DEVICE_SEEK_PENALTY_DESCRIPTOR))
        return desc.IncursSeekPenalty ? StorageKind::Hdd : StorageKind::Ssd;
#else
    Q_UNUSED(path);
#endif
    return StorageKind::Unknown;
}

bool isRawMemoryPrefetchable(const QString &path, const BatchProcessingPlan &p) {
    if (BatchProcessingEngine::isCustomRawPath(path, p))
        return true;
    const QString suffix = QFileInfo(path).suffix().toLower();
    return suffix == QStringLiteral("dcm") || suffix == QStringLiteral("dicom") ||
           suffix == QStringLiteral("ima") || suffix == QStringLiteral("tif") ||
           suffix == QStringLiteral("tiff");
}


BatchIoSchedule computeIoSchedule(const QString &sampleInputPath,
                                  const QString &outputDirPath,
                                  int threads,
                                  qint64 memBudgetBytes) {
    BatchIoSchedule s;
    s.srcKind = sampleInputPath.isEmpty() ? StorageKind::Unknown : detectStorageKind(sampleInputPath);
    s.dstKind = outputDirPath.isEmpty() ? StorageKind::Unknown : detectStorageKind(outputDirPath);
    s.samePhysicalHdd =
        s.srcKind == StorageKind::Hdd && s.dstKind == StorageKind::Hdd &&
        !sampleInputPath.isEmpty() && !outputDirPath.isEmpty() &&
        volumeKeyForPath(sampleInputPath) == volumeKeyForPath(outputDirPath);
    s.readSlots = s.srcKind == StorageKind::Ssd ? qBound(4, threads, 64)
                  : s.srcKind == StorageKind::Hdd ? 1
                                                  : qBound(2, threads, 4);
    s.writeSlots = s.dstKind == StorageKind::Ssd ? qBound(4, threads, 64)
                   : s.dstKind == StorageKind::Hdd ? (s.samePhysicalHdd ? 1 : 2)
                                                   : qBound(2, threads, 4);
    s.prefetchBudgetBytes = qMax<qint64>(64LL << 20, memBudgetBytes / 2);
    return s;
}

QString computeCommonRoot(const QStringList &paths) {
    if (paths.isEmpty())
        return {};
    QStringList common = QDir::cleanPath(QFileInfo(paths.first()).absolutePath()).split(QLatin1Char('/'));
    for (int i = 1; i < paths.size(); ++i) {
        const QStringList parts = QDir::cleanPath(QFileInfo(paths[i]).absolutePath()).split(QLatin1Char('/'));
        int match = 0;
        const int lim = qMin(common.size(), parts.size());
        while (match < lim && common[match].compare(parts[match], Qt::CaseInsensitive) == 0)
            ++match;
        common = common.mid(0, match);
        if (common.isEmpty())
            break;
    }
    return common.join(QLatin1Char('/'));
}

QString createReadableJobFolder(const QDir &parentDir) {
    const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss"));
    const QString base = QStringLiteral("CTStudio_") + stamp;
    for (int suffix = 0; suffix < 1000; ++suffix) {
        const QString candidate = suffix == 0
                                      ? base
                                      : QStringLiteral("%1_%2").arg(base).arg(suffix, 2, 10, QLatin1Char('0'));
        const QString full = parentDir.filePath(candidate);
        if (!QFileInfo::exists(full) && parentDir.mkdir(candidate))
            return full;
    }
    QTemporaryDir fallback(parentDir.filePath(QStringLiteral("CTStudio-XXXXXX")));
    require(fallback.isValid(), QStringLiteral("Cannot create job folder"));
    fallback.setAutoRemove(false);
    return fallback.path();
}

void verifyWrittenFile(const QString &path,
                       const EncodedImage &a,
                       const BatchProcessingPlan &p,
                       BatchControl &c) {
    const auto &g = a.geometry;
    require(QFileInfo(path).size() > 0, QStringLiteral("Empty result"));
    auto opts = p;
    opts.forceRawInput = isRawBinaryPath(path);
    opts.raw = {g.width, g.height, g.type, a.bigEndian, 0};
    const auto stride = static_cast<qsizetype>(g.width) * g.height * pixelInfo(g.type).bytes;
    for (int z = 0; z < a.depth; ++z) {
        check(c);
        auto loaded = decodeImageForBatch(path, opts, z, {}, nullptr, nullptr);
        auto d = loaded.native;
        require(d->width == g.width && d->height == g.height && loaded.sliceCount == a.depth,
                QStringLiteral("Output geometry mismatch"));
        if (p.extension == QStringLiteral("jpg") || p.extension == QStringLiteral("jpeg"))
            continue;
        require(d->type == g.type, QStringLiteral("Output pixel type mismatch"));
        if (g.positioned &&
            (p.extension.startsWith(QStringLiteral("tif")) || p.extension.startsWith(QStringLiteral("nii")) ||
             p.extension.startsWith(QStringLiteral("mh")) || p.extension == QStringLiteral("dcm") ||
             p.extension == QStringLiteral("ima") || p.extension == QStringLiteral("dicom"))) {
            auto expected = g;
            expected.shift(0, 0, z);
            auto matches = [](double x, double y) { return std::abs(x - y) <= 1e-5 * qMax(1.0, std::abs(x)); };
            require(d->positioned, QStringLiteral("Missing spatial metadata"));
            for (int k = 0; k < 3; ++k) {
                require(matches(expected.origin[k], d->origin[k]), QStringLiteral("Origin mismatch"));
                if (k < 2 || a.depth > 1)
                    require(matches(g.spacing[k], d->spacing[k]), QStringLiteral("Spacing mismatch"));
            }
            for (int k = 0; k < 9; ++k)
                require(matches(g.axes[k], d->axes[k]), QStringLiteral("Orientation mismatch"));
        }
        auto ref = unpack(reinterpret_cast<const uchar *>(a.bytes.constData() + stride * z),
                          g.width, g.height, g.type, false);
        require(ref && ref->storage == d->storage && ref->counts == d->counts,
                QStringLiteral("Pixel verification failed"));
    }
}

void verifyWrittenFileFast(const QString &path,
                           const EncodedImage &a,
                           BatchControl &c) {
    check(c);
    QString err;
    require(ImageCodecRegistry::verifyHeader(path, a, err), err);
}

void writeEncodedAtomically(const QString &finalPath,
                            const EncodedImage &encoded,
                            bool isRgb24,
                            const BatchProcessingPlan &p,
                            BatchControl &control,
                            QSemaphore &writes,
                            QString *recoveredOut) {
    QFileInfo fi(finalPath);
    require(fi.dir().mkpath(QStringLiteral(".")),
            QStringLiteral("Cannot create output directory: ") + fi.absolutePath());

    const QString tmpName = QStringLiteral(".ct_tmp_%1.%2")
                                .arg(QUuid::createUuid().toString(QUuid::Id128).left(12), p.extension);
    const QString tmpPath = fi.dir().filePath(tmpName);
    auto cleanupTmp = [&]() {
        if (QFile::exists(tmpPath))
            QFile::remove(tmpPath);
    };

    try {
        {
            writes.acquire();
            QSemaphoreReleaser release(&writes);
            if (isRgb24) {
                QImage rgbImg(reinterpret_cast<const uchar *>(encoded.bytes.constData()),
                              encoded.geometry.width, encoded.geometry.height,
                              encoded.geometry.width * 3, QImage::Format_RGB888);
                const bool saved = rgbImg.save(tmpPath, nullptr, p.quality);
                require(saved && QFileInfo(tmpPath).size() > 0,
                        QStringLiteral("Failed to write RGB display image: ") + tmpPath);
            } else {
                QString error;
                const bool ok = ImageCodecRegistry::write(tmpPath, encoded, error);
                require(ok, error);
            }
        }
        // Run post-write verification outside the write semaphore so workers verify concurrently.
        if (!isRgb24) {
            if (p.verifyPixels) {
                verifyWrittenFile(tmpPath, encoded, p, control);
            } else {
                verifyWrittenFileFast(tmpPath, encoded, control);
            }
        }
        if (QFile::exists(finalPath))
            require(QFile::remove(finalPath), QStringLiteral("Cannot replace target file: ") + finalPath);
        require(QFile::rename(tmpPath, finalPath), QStringLiteral("Atomic commit failed: ") + finalPath);
        if (recoveredOut)
            recoveredOut->clear();
    } catch (...) {
        cleanupTmp();
        throw;
    }
}

bool tryRecoverFile(const QString &priorPath,
                    const QString &finalPath,
                    const EncodedImage &encoded,
                    const BatchProcessingPlan &p,
                    BatchControl &control,
                    QSemaphore &writes) {
    if (priorPath.isEmpty())
        return false;
    QFileInfo priorInfo(priorPath);
    if (!priorInfo.isFile() || priorInfo.isSymLink())
        return false;
    try {
        verifyWrittenFile(priorPath, encoded, p, control);
        QFileInfo fi(finalPath);
        if (!fi.dir().mkpath(QStringLiteral(".")))
            return false;
        const QString tmpPath = fi.dir().filePath(
            QStringLiteral(".ct_rec_%1.%2").arg(QUuid::createUuid().toString(QUuid::Id128).left(12), p.extension));
        writes.acquire();
        QSemaphoreReleaser release(&writes);
        if (!QFile::copy(priorPath, tmpPath)) {
            QFile::remove(tmpPath);
            return false;
        }
        if (QFile::exists(finalPath))
            QFile::remove(finalPath);
        if (!QFile::rename(tmpPath, finalPath)) {
            QFile::remove(tmpPath);
            return false;
        }
        return true;
    } catch (...) {
        check(control);
        return false;
    }
}

namespace {
std::mutex g_batchDiagMutex;
BatchJobDiagnosticSummary g_lastBatchDiag;
} // namespace

void logBatchJobStart(const BatchProcessingPlan &p) {
    logging::info(
        "batch.engine",
        "Starting batch job: inputs={}, ext={}, combine={}, backend={}, memBudgetPct={}",
        p.inputs.size(),
        p.extension.toStdString(),
        static_cast<int>(p.combine),
        static_cast<int>(p.backend),
        p.memoryBudgetPercent);
}

void recordBatchJobDiagnostic(const BatchProcessingPlan &p, const BatchJobReport &report) {
    {
        std::lock_guard<std::mutex> lock(g_batchDiagMutex);
        g_lastBatchDiag.hasRun = true;
        g_lastBatchDiag.inputCount = static_cast<int>(p.inputs.size());
        g_lastBatchDiag.written = report.written;
        g_lastBatchDiag.failed = report.failed;
        g_lastBatchDiag.skipped = report.skipped;
        g_lastBatchDiag.canceled = report.canceled;
        g_lastBatchDiag.elapsedMs = report.ms;
        g_lastBatchDiag.backendMode = static_cast<int>(p.backend);
        g_lastBatchDiag.combineMode = static_cast<int>(p.combine);
        g_lastBatchDiag.outputExtension = p.extension;
        g_lastBatchDiag.errorSummary = report.error;
        g_lastBatchDiag.finishedAtUtc = QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
    }
    if (report.canceled) {
        logging::warn("batch.engine", "Batch job canceled after {} ms (written={}, skipped={}, failed={})",
                      report.ms, report.written, report.skipped, report.failed);
    } else if (!report.error.isEmpty() || report.failed > 0) {
        logging::error("batch.engine", "Batch job completed with errors in {} ms (written={}, skipped={}, failed={}, error={})",
                       report.ms, report.written, report.skipped, report.failed, report.error.toStdString());
    } else {
        logging::info("batch.engine", "Batch job succeeded in {} ms (written={}, skipped={})",
                      report.ms, report.written, report.skipped);
    }
}

} // namespace ct::proc::detail

namespace ct::proc {

BatchJobDiagnosticSummary BatchProcessingEngine::lastJobDiagnosticSummary() {
    std::lock_guard<std::mutex> lock(detail::g_batchDiagMutex);
    return detail::g_lastBatchDiag;
}

} // namespace ct::proc
