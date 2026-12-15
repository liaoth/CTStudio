#include "BatchProcessing.h"
#include "CalibrationAlgorithms.h"
#include "FrequencyAndMultiImage.h"
#include "ItkAlgorithms.h"
#ifdef CT_CUDA_BATCH
#include "BatchCuda.h"
#endif

#include <QCollator>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSemaphore>
#include <QSet>
#include <QStorageInfo>
#include <QTemporaryDir>
#include <QThread>
#include <QUuid>
#include <algorithm>
#include <bit>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <limits>
#include <opencv2/imgproc.hpp>
#include <thread>
#ifdef _WIN32
#include <qt_windows.h>
#include <winioctl.h>
#endif

namespace ct::proc {
using namespace io;
using Type = RawPixelType;

namespace {

QJsonArray rectJson(QRect r) {
    return {r.x(), r.y(), r.width(), r.height()};
}
QRect rectFromJson(QJsonArray r) {
    return {r.at(0).toInt(), r.at(1).toInt(), r.at(2).toInt(), r.at(3).toInt()};
}

struct ScopedOpenCvThreads {
    bool active = false;
    static std::mutex &mutex() {
        static std::mutex m;
        return m;
    }
    static int &refCount() {
        static int c = 0;
        return c;
    }
    static int &savedThreads() {
        static int s = 0;
        return s;
    }
    explicit ScopedOpenCvThreads(int n) {
        if (n > 0) {
            std::lock_guard<std::mutex> lock(mutex());
            if (refCount() == 0) {
                savedThreads() = cv::getNumThreads();
                cv::setNumThreads(n);
            }
            ++refCount();
            active = true;
        }
    }
    ~ScopedOpenCvThreads() {
        if (active) {
            std::lock_guard<std::mutex> lock(mutex());
            if (refCount() > 0 && --refCount() == 0) {
                cv::setNumThreads(savedThreads());
            }
        }
    }
};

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

qint64 memoryBudgetBytes(int budgetPercent = 75) {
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

enum class StorageKind { Ssd, Hdd, Unknown };

QString volumeKeyForPath(const QString &path) {
    const QString abs = QDir::cleanPath(QFileInfo(path).absoluteFilePath());
#ifdef _WIN32
    if (abs.startsWith(QStringLiteral("//")) || abs.startsWith(QStringLiteral("\\\\")))
        return QStringLiteral("UNC");
    if (abs.size() >= 2 && abs[1] == QLatin1Char(':'))
        return abs.left(2).toUpper();
#endif
    return QStorageInfo(abs).device();
}

StorageKind detectStorageKind(const QString &path) {
#ifdef _WIN32
    const QString abs = QDir::cleanPath(QFileInfo(path).absoluteFilePath());
    if (abs.startsWith(QStringLiteral("//")) || abs.startsWith(QStringLiteral("\\\\")))
        return StorageKind::Unknown;
    if (abs.size() < 2 || abs[1] != QLatin1Char(':'))
        return StorageKind::Unknown;
    const wchar_t driveLetter = abs[0].toUpper().unicode();
    const wchar_t rootPath[4] = {driveLetter, L':', L'\\', L'\0'};
    const UINT dtype = GetDriveTypeW(rootPath);
    if (dtype == DRIVE_REMOTE || dtype == DRIVE_CDROM || dtype == DRIVE_UNKNOWN || dtype == DRIVE_NO_ROOT_DIR)
        return StorageKind::Unknown;
    const wchar_t volPath[7] = {L'\\', L'\\', L'.', L'\\', driveLetter, L':', L'\0'};
    HANDLE h = CreateFileW(volPath, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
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
                          qint64 maxBufferBytes)
        : control_(control),
          maxBytes_(qMax<qint64>(32LL << 20, maxBufferBytes)) {
        const qint64 maxSingleFile = qMax<qint64>(16LL << 20, maxBytes_ / 2);
        producer_ = std::jthread([this, unitPaths, unitHasError, plan, maxSingleFile] {
            for (int i = 0; i < unitPaths.size(); ++i) {
                while (control_.pause && !control_.cancel && !stopped_)
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                if (control_.cancel || stopped_)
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
                while (!stopped_ && !control_.cancel &&
                       !queue_.empty() && queuedBytes_ + data.size() > maxBytes_) {
                    notFull_.wait_for(lock, std::chrono::milliseconds(25));
                }
                if (stopped_ || control_.cancel)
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

    ~BoundedFilePrefetcher() { stop(); }

    void stop() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            stopped_ = true;
            queue_.clear();
            queuedBytes_ = 0;
        }
        notFull_.notify_all();
        notEmpty_.notify_all();
        if (producer_.joinable())
            producer_.join();
    }

    bool pop(Item *out) {
        std::unique_lock<std::mutex> lock(mu_);
        while (queue_.empty() && !done_ && !stopped_ && !control_.cancel) {
            notEmpty_.wait_for(lock, std::chrono::milliseconds(25));
        }
        if (queue_.empty() || control_.cancel || stopped_)
            return false;
        *out = std::move(queue_.front());
        queue_.pop_front();
        queuedBytes_ = qMax<qint64>(0, queuedBytes_ - out->bytes.size());
        notFull_.notify_one();
        return true;
    }

private:
    BatchControl &control_;
    qint64 maxBytes_ = 0;
    std::mutex mu_;
    std::condition_variable notFull_;
    std::condition_variable notEmpty_;
    std::deque<Item> queue_;
    qint64 queuedBytes_ = 0;
    bool done_ = false;
    bool stopped_ = false;
    std::jthread producer_;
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

bool isUnsignedOnlyAlgorithm(const QString &id) {
    return id == QStringLiteral("enhance.hist_eq") ||
           id == QStringLiteral("enhance.clahe") ||
           id == QStringLiteral("denoise.bm3d");
}

bool isRgbSupportedExtension(const QString &ext) {
    const QString e = ext.toLower();
    return e == QStringLiteral("png") || e == QStringLiteral("tif") || e == QStringLiteral("tiff") ||
           e == QStringLiteral("bmp") || e == QStringLiteral("jpg") || e == QStringLiteral("jpeg") ||
           e == QStringLiteral("webp");
}

int opencvColormapFromName(const QString &name) {
    const QString n = name.trimmed().toLower();
    if (n == QStringLiteral("hot")) return cv::COLORMAP_HOT;
    if (n == QStringLiteral("jet")) return cv::COLORMAP_JET;
    if (n == QStringLiteral("bone")) return cv::COLORMAP_BONE;
    if (n == QStringLiteral("viridis")) return cv::COLORMAP_VIRIDIS;
    if (n == QStringLiteral("inferno")) return cv::COLORMAP_INFERNO;
    if (n == QStringLiteral("turbo")) return cv::COLORMAP_TURBO;
    if (n == QStringLiteral("plasma")) return cv::COLORMAP_PLASMA;
    if (n == QStringLiteral("magma")) return cv::COLORMAP_MAGMA;
    if (n == QStringLiteral("cool")) return cv::COLORMAP_COOL;
    return -1;
}

cv::Mat doubles(const cv::Mat &m) {
    if (m.type() == CV_64FC1)
        return m;
    cv::Mat out;
    m.convertTo(out, CV_64F);
    return out;
}

QJsonArray triple(const std::array<double, 3> &v) {
    return {v[0], v[1], v[2]};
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

struct Frame {
    QString path, group, cache, error, relOutput, notes;
    int z = 0, ordinal = 0, sliceCount = 1;
    ImageDataDescriptor g;
    Type source{};
    qint64 invalid = 0, clipped = 0;
    bool mapped = false;
    bool skipped = false;
    bool isRgb24 = false;
    bool cacheIsF32 = false;
    double low = 0, high = 0;
    QString backend = QStringLiteral("CPU");
    qint64 elapsed = 0;
    cv::Mat residentMat; // Optional in-memory two-stage buffer (avoids .cache disk I/O & re-decode)
};

struct Unit {
    std::vector<Frame> frames;
    QString error;
    int writtenCount = 0;
    QJsonArray details;
};

QRect safePartialDecodeRoi(const Frame &f, const BatchProcessingPlan &p) {
    if (p.cropLast || !p.proportionalBase.isEmpty())
        return {};
    const bool hasCalib = std::any_of(p.recipe.steps.begin(), p.recipe.steps.end(), [](const auto &s) {
        return s.enabled && s.algorithmId.startsWith(QStringLiteral("calib."));
    });
    if (hasCalib)
        return {};
    const QRect roi = p.groupRegions.value(f.group, p.roi);
    return roi.isValid() && !roi.isEmpty() ? roi : QRect{};
}

LoadedCtImage decodeImageForBatch(const QString &path,
                                  const BatchProcessingPlan &p,
                                  int z,
                                  const QRect &partialRoi,
                                  const QByteArray *prefetchedBytes,
                                  bool *outRoiApplied) {
    if (outRoiApplied) *outRoiApplied = false;
    LoadedCtImage img;
    QString error;
    auto raw = p.raw;
    raw.sliceIndex = z;
    BatchDecodeOptions opts;
    opts.buildDisplayImage = false;
    opts.computeStats = false;
    opts.roi = partialRoi;
    const bool asRaw = BatchProcessingEngine::isCustomRawPath(path, p);
    const bool ok = asRaw ? loadRawBinaryForBatch(path, raw, &img, &error, opts, outRoiApplied, prefetchedBytes)
                          : loadCtImageForBatch(path, &img, &error, z, opts, outRoiApplied, prefetchedBytes);
    require(ok, error);
    if (!img.native && img.image.isGrayscale()) {
        auto d = std::make_shared<ImageDataDescriptor>();
        d->counts = img.image.convertToFormat(QImage::Format_Grayscale8);
        d->width = d->counts.width();
        d->height = d->counts.height();
        d->type = Type::UInt8;
        d->bits = 8;
        img.native = d;
    }
    require(bool(img.native), QStringLiteral("Expected a supported monochrome image"));
    require(z >= 0 && z < img.sliceCount, QStringLiteral("Slice out of bounds"));
    return img;
}

LoadedCtImage decodeImage(const QString &path, const BatchProcessingPlan &p, int z) {
    return decodeImageForBatch(path, p, z, {}, nullptr, nullptr);
}

bool computeEffectiveRoi(const Frame &f,
                         const BatchProcessingPlan &p,
                         int width,
                         int height,
                         QRect *outRoi,
                         bool *outSkipped,
                         QString *outError) {
    const QRect bounds(0, 0, width, height);
    QRect roi = p.groupRegions.value(f.group, p.roi);
    if (roi.isNull()) {
        *outRoi = bounds;
        *outSkipped = false;
        return true;
    }
    if (!p.proportionalBase.isEmpty() && p.proportionalBase.width() > 0 && p.proportionalBase.height() > 0) {
        const double sx = double(width) / p.proportionalBase.width();
        const double sy = double(height) / p.proportionalBase.height();
        roi = QRect(qRound(roi.x() * sx), qRound(roi.y() * sy),
                    qRound(roi.width() * sx), qRound(roi.height() * sy));
    }
    if (roi.isValid() && bounds.contains(roi)) {
        *outRoi = roi;
        *outSkipped = false;
        return true;
    }
    const auto mode = p.effectiveOutOfBoundsMode();
    if (mode == OutOfBoundsMode::Clip) {
        const QRect clipped = roi.intersected(bounds);
        if (clipped.isValid() && !clipped.isEmpty()) {
            *outRoi = clipped;
            *outSkipped = false;
            return true;
        }
    }
    if (mode == OutOfBoundsMode::Skip) {
        *outRoi = roi;
        *outSkipped = true;
        return true;
    }
    if (outError)
        *outError = QStringLiteral("ROI outside source");
    return false;
}

cv::Mat descriptorToMat(const ImageDataDescriptor &d) {
    if (!d.counts.isNull()) {
        return cv::Mat(d.height, d.width, d.type == Type::UInt8 ? CV_8U : CV_16U,
                       const_cast<uchar *>(d.counts.constBits()), d.counts.bytesPerLine());
    }
    if (d.type == Type::Float32 && !d.storage.isEmpty()) {
        return cv::Mat(d.height, d.width, CV_32F,
                       const_cast<char *>(d.storage.constData())).clone();
    }
    cv::Mat m(d.height, d.width, CV_64F);
    for (int y = 0; y < d.height; ++y) {
        auto *row = m.ptr<double>(y);
        for (int x = 0; x < d.width; ++x)
            row[x] = d.value(x, y);
    }
    return m;
}

void computeRangeCpu(Frame &f, const cv::Mat &m) {
    auto &g = f.g;
    g.low = g.high = 0;
    g.invalid = g.finite = 0;
    if (m.channels() == 3) {
        g.low = 0.0;
        g.high = 255.0;
        g.finite = static_cast<qint64>(m.total());
        g.invalid = 0;
        f.invalid = 0;
        return;
    }
    if (m.type() == CV_8U) {
        const qint64 n = static_cast<qint64>(m.rows) * m.cols;
        g.finite = n;
        if (n > 0) {
            uchar mn = 255, mx = 0;
            for (int y = 0; y < m.rows; ++y) {
                const auto *p = m.ptr<uchar>(y);
                for (int x = 0; x < m.cols; ++x) {
                    const uchar v = p[x];
                    if (v < mn) mn = v;
                    if (v > mx) mx = v;
                }
            }
            g.low = static_cast<double>(mn);
            g.high = static_cast<double>(mx);
        }
    } else if (m.type() == CV_16U) {
        const qint64 n = static_cast<qint64>(m.rows) * m.cols;
        g.finite = n;
        if (n > 0) {
            quint16 mn = 65535, mx = 0;
            for (int y = 0; y < m.rows; ++y) {
                const auto *p = m.ptr<quint16>(y);
                for (int x = 0; x < m.cols; ++x) {
                    const quint16 v = p[x];
                    if (v < mn) mn = v;
                    if (v > mx) mx = v;
                }
            }
            g.low = static_cast<double>(mn);
            g.high = static_cast<double>(mx);
        }
    } else if (m.type() == CV_32F) {
        for (int y = 0; y < m.rows; ++y) {
            const auto *p = m.ptr<float>(y);
            for (int x = 0; x < m.cols; ++x)
                g.observe(static_cast<double>(p[x]));
        }
    } else {
        const auto data = doubles(m);
        for (int y = 0; y < data.rows; ++y) {
            const auto *p = data.ptr<double>(y);
            for (int x = 0; x < data.cols; ++x)
                g.observe(p[x]);
        }
    }
    f.invalid = g.invalid;
}

cv::Mat applyDisplayMappingStep(const cv::Mat &src,
                                const FilterParameterMap &params,
                                bool *outIsRgb24) {
    const bool autoRange = params.value(QStringLiteral("autoRange"), true).toBool();
    double wc = params.value(QStringLiteral("windowCenter"), 32768.0).toDouble();
    double ww = params.value(QStringLiteral("windowWidth"), 65535.0).toDouble();
    const double gamma = std::clamp(params.value(QStringLiteral("gamma"), 1.0).toDouble(), 0.1, 5.0);
    const bool invert = params.value(QStringLiteral("invert"), false).toBool();
    const QString pseudo = params.value(QStringLiteral("pseudocolor"), QStringLiteral("none")).toString();

    const cv::Mat data = doubles(src);
    double low = wc - ww * 0.5;
    double high = wc + ww * 0.5;
    if (autoRange || !(high > low) || !std::isfinite(low) || !std::isfinite(high)) {
        double mn = std::numeric_limits<double>::infinity();
        double mx = -std::numeric_limits<double>::infinity();
        for (int y = 0; y < data.rows; ++y) {
            const auto *row = data.ptr<double>(y);
            for (int x = 0; x < data.cols; ++x) {
                if (std::isfinite(row[x])) {
                    mn = std::min(mn, row[x]);
                    mx = std::max(mx, row[x]);
                }
            }
        }
        if (std::isfinite(mn) && std::isfinite(mx)) {
            low = mn;
            high = mx;
        } else {
            low = 0.0;
            high = 1.0;
        }
    }

    cv::Mat gray8(data.rows, data.cols, CV_8UC1);
    const double span = high - low;
    const double invGamma = (std::abs(gamma - 1.0) > 1e-6) ? (1.0 / gamma) : 1.0;
    for (int y = 0; y < data.rows; ++y) {
        const auto *s = data.ptr<double>(y);
        auto *d = gray8.ptr<uchar>(y);
        for (int x = 0; x < data.cols; ++x) {
            double norm = 0.0;
            if (std::isfinite(s[x]) && span > 0.0)
                norm = std::clamp((s[x] - low) / span, 0.0, 1.0);
            if (invGamma != 1.0)
                norm = std::pow(norm, invGamma);
            if (invert)
                norm = 1.0 - norm;
            d[x] = static_cast<uchar>(std::clamp(std::round(norm * 255.0), 0.0, 255.0));
        }
    }

    const int cmap = opencvColormapFromName(pseudo);
    if (cmap >= 0) {
        cv::Mat bgr, rgb;
        cv::applyColorMap(gray8, bgr, cmap);
        cv::cvtColor(bgr, rgb, cv::COLOR_BGR2RGB);
        if (outIsRgb24)
            *outIsRgb24 = true;
        return rgb;
    }
    if (outIsRgb24)
        *outIsRgb24 = false;
    return gray8;
}

Type targetTypeForFrame(const BatchProcessingPlan &p, const Frame &f) {
    if (f.isRgb24) {
        require(isRgbSupportedExtension(p.extension),
                QStringLiteral("Pseudocolor RGB export requires PNG, TIFF, BMP, JPEG or WebP"));
        return Type::UInt8;
    }
    auto type = p.target == -1 ? f.g.type : Type(p.target);
    if (p.target == -1 && pixelInfo(type).bytes == 3 && !isRawBinaryPath(QStringLiteral("out.") + p.extension))
        type = type == Type::Int24 ? Type::Int32 : Type::UInt32;
    require(ImageCodecRegistry::supports(p.extension, type),
            QStringLiteral("Incompatible pixel type: ") + QString::fromLatin1(pixelInfo(type).name));
    return type;
}

bool willApplyBitDepthMapping(const BatchProcessingPlan &p, Type srcType, Type dstType) {
    const auto info = pixelInfo(dstType);
    return p.mapping != Mapping::Preserve && dstType != Type::Float32 &&
           (p.mapping == Mapping::Custom ||
            (srcType != dstType &&
             !(pixelInfo(srcType).bytes == 3 && info.bytes == 4 &&
               pixelInfo(srcType).negative == info.negative)));
}

#ifdef CT_CUDA_BATCH
bool isCudaSupportedStep(const ProcessingRecipeStep &step) {
    if (!step.enabled)
        return true;
    const QString &id = step.algorithmId;
    if (id == QStringLiteral("denoise.mean") ||
        id == QStringLiteral("denoise.gaussian") ||
        id == QStringLiteral("denoise.bilateral") ||
        id == QStringLiteral("morph.ops") ||
        id == QStringLiteral("enhance.invert") ||
        id == QStringLiteral("enhance.usm") ||
        id == QStringLiteral("freq.fft"))
        return true;
    if (id == QStringLiteral("restore.deconv")) {
        const QString m = step.params.value(QStringLiteral("method"), QStringLiteral("rl")).toString();
        const QString pk = step.params.value(QStringLiteral("psfKind"), QStringLiteral("gaussian")).toString();
        return pk == QStringLiteral("gaussian") && (m == QStringLiteral("wiener") || m == QStringLiteral("rl"));
    }
    if (id == QStringLiteral("calib.dark") || id == QStringLiteral("calib.flat"))
        return true;
    if (id == QStringLiteral("calib.defect"))
        return step.params.value(QStringLiteral("repairMode"), QStringLiteral("line_aware")).toString() ==
               QStringLiteral("median3");
    return false;
}

int countCudaEligibleSteps(const ProcessingRecipePreset &recipe) {
    int count = 0;
    for (const auto &s : recipe.steps) {
        if (s.enabled && isCudaSupportedStep(s))
            ++count;
    }
    return count;
}

bool hasHeavyCudaStep(const ProcessingRecipePreset &recipe) {
    for (const auto &s : recipe.steps) {
        if (!s.enabled)
            continue;
        if (s.algorithmId == QStringLiteral("denoise.bilateral") ||
            s.algorithmId == QStringLiteral("freq.fft") ||
            s.algorithmId == QStringLiteral("restore.deconv"))
            return true;
        if (s.algorithmId == QStringLiteral("morph.ops") &&
            s.params.value(QStringLiteral("kernelSize"), 5).toInt() >= 7)
            return true;
    }
    return false;
}

bool applyCudaRecipeStep(cuda::ResidentSession &session,
                         const ProcessingRecipeStep &step,
                         Type currentType,
                         QString *failReason) {
    const QString &id = step.algorithmId;
    int rc = 0;
    if (id == QStringLiteral("denoise.mean")) {
        const int r = std::clamp(step.params.value(QStringLiteral("radius"), 2).toInt(), 1, 15);
        rc = session.boxFilter(r);
    } else if (id == QStringLiteral("denoise.gaussian")) {
        const float sigma = static_cast<float>(
            std::clamp(step.params.value(QStringLiteral("sigma"), 1.5).toDouble(), 0.3, 15.0));
        const int radius = std::max(1, static_cast<int>(std::ceil(sigma * 3.0f)));
        rc = session.gaussianFilter(radius, sigma);
    } else if (id == QStringLiteral("denoise.bilateral")) {
        const int d = std::clamp(step.params.value(QStringLiteral("diameter"), 9).toInt(), 3, 25);
        const float sigmaSpace = static_cast<float>(
            std::clamp(step.params.value(QStringLiteral("sigmaSpace"), 3.0).toDouble(), 0.5, 20.0));
        const double sigmaColorNorm =
            std::clamp(step.params.value(QStringLiteral("sigmaColorNorm"), 0.08).toDouble(), 0.005, 0.5);
        const double span = (currentType == Type::UInt8) ? 255.0
                            : (currentType == Type::UInt16) ? 65535.0
                                                            : 1.0;
        const float sigmaColor = static_cast<float>(std::max(1e-3, sigmaColorNorm * span));
        rc = session.bilateralFilter(std::max(1, d / 2), sigmaColor, sigmaSpace);
    } else if (id == QStringLiteral("morph.ops")) {
        cuda::MorphParams mp;
        const QString opStr = step.params.value(QStringLiteral("op"), QStringLiteral("open")).toString();
        if (opStr == QStringLiteral("erode")) mp.op = 0;
        else if (opStr == QStringLiteral("dilate")) mp.op = 1;
        else if (opStr == QStringLiteral("open")) mp.op = 2;
        else if (opStr == QStringLiteral("close")) mp.op = 3;
        else if (opStr == QStringLiteral("gradient")) mp.op = 4;
        else if (opStr == QStringLiteral("tophat")) mp.op = 5;
        else if (opStr == QStringLiteral("blackhat")) mp.op = 6;
        const QString shapeStr = step.params.value(QStringLiteral("shape"), QStringLiteral("ellipse")).toString();
        if (shapeStr == QStringLiteral("rect")) mp.shape = 0;
        else if (shapeStr == QStringLiteral("ellipse")) mp.shape = 1;
        else if (shapeStr == QStringLiteral("cross")) mp.shape = 2;
        const int ksize = std::clamp(step.params.value(QStringLiteral("kernelSize"), 5).toInt(), 3, 61);
        const int iters = std::clamp(step.params.value(QStringLiteral("iterations"), 1).toInt(), 1, 10);
        mp.radius = std::max(1, ksize / 2);
        for (int it = 0; it < iters && rc == 0; ++it)
            rc = session.morphology(mp);
    } else if (id == QStringLiteral("enhance.invert")) {
        const float maxVal = (currentType == Type::UInt8) ? 255.0f
                             : (currentType == Type::UInt16) ? 65535.0f
                                                             : 0.0f;
        if (maxVal <= 0.0f) {
            cuda::RangeStats rs;
            rc = session.computeRange(&rs);
            if (rc == 0)
                rc = session.invert(static_cast<float>(rs.maxVal + rs.minVal));
        } else {
            rc = session.invert(maxVal);
        }
    } else if (id == QStringLiteral("enhance.usm")) {
        const float sigma = static_cast<float>(
            std::clamp(step.params.value(QStringLiteral("sigma"), 1.5).toDouble(), 0.3, 15.0));
        const float amount = static_cast<float>(
            std::clamp(step.params.value(QStringLiteral("amount"), 1.2).toDouble(), 0.1, 5.0));
        const double threshNorm =
            std::clamp(step.params.value(QStringLiteral("thresholdNorm"), 0.01).toDouble(), 0.0, 0.20);
        const double span = (currentType == Type::UInt8) ? 255.0 : 65535.0;
        const int radius = std::max(1, static_cast<int>(std::ceil(sigma * 3.0f)));
        rc = session.usmSharpen(radius, sigma, amount, static_cast<float>(threshNorm * span));
    } else if (id == QStringLiteral("enhance.bg_subtract")) {
        const int radius = std::clamp(step.params.value(QStringLiteral("radius"), 31).toInt(), 5, 151);
        const float strength = static_cast<float>(
            std::clamp(step.params.value(QStringLiteral("strength"), 1.0).toDouble(), 0.1, 1.0));
        const float sigma = static_cast<float>(std::max(3, radius));
        rc = session.backgroundSubtract(radius, sigma, strength);
    } else if (id == QStringLiteral("freq.fft")) {
        cuda::FftFilterParams fp;
        const QString t = step.params.value(QStringLiteral("type"), QStringLiteral("lowpass")).toString();
        if (t == QStringLiteral("lowpass")) fp.mode = 0;
        else if (t == QStringLiteral("highpass")) fp.mode = 1;
        else if (t == QStringLiteral("bandpass")) fp.mode = 2;
        else if (t == QStringLiteral("bandstop")) fp.mode = 3;
        else if (t == QStringLiteral("notch")) fp.mode = 4;
        const QString pr = step.params.value(QStringLiteral("profile"), QStringLiteral("butterworth")).toString();
        if (pr == QStringLiteral("ideal")) fp.profile = 0;
        else if (pr == QStringLiteral("butterworth")) fp.profile = 1;
        else fp.profile = 2;
        fp.cutoffLow = step.params.value(QStringLiteral("d0Norm"), 0.25).toDouble();
        fp.cutoffHigh = step.params.value(QStringLiteral("d1Norm"), 0.45).toDouble();
        fp.order = step.params.value(QStringLiteral("order"), 2).toInt();
        fp.notchU = step.params.value(QStringLiteral("notchU"), 0.0).toDouble();
        fp.notchV = step.params.value(QStringLiteral("notchV"), 0.0).toDouble();
        fp.notchRadius = step.params.value(QStringLiteral("notchRadius"), 0.05).toDouble();
        fp.preserveDc = step.params.value(QStringLiteral("preserveDc"), true).toBool();
        rc = session.fftFilter(fp);
    } else if (id == QStringLiteral("restore.deconv")) {
        cuda::DeconvParams dp;
        const QString m = step.params.value(QStringLiteral("method"), QStringLiteral("rl")).toString();
        dp.method = (m == QStringLiteral("wiener")) ? 0 : 1;
        dp.psfSigma = step.params.value(QStringLiteral("psfSigma"), 1.6).toDouble();
        dp.noiseToSignal = step.params.value(QStringLiteral("noiseVariance"), 0.005).toDouble();
        dp.iterations = step.params.value(QStringLiteral("rlIterations"), 12).toInt();
        rc = session.deconvolve(dp);
    } else if (id == QStringLiteral("calib.dark") || id == QStringLiteral("calib.flat")) {
        const QString darkPath = step.params.value(QStringLiteral("darkPath")).toString().trimmed();
        const QString flatPath = step.params.value(QStringLiteral("flatPath")).toString().trimmed();
        const double targetMean = step.params.value(QStringLiteral("targetMean"), 0.0).toDouble();
        CalibrationMapSet local;
        if (id == QStringLiteral("calib.dark")) {
            if (!darkPath.isEmpty()) {
                LoadedCtImage dimg;
                QString err;
                if (!loadCtImageFile(darkPath, &dimg, &err) || !dimg.native) {
                    if (failReason) *failReason = QStringLiteral("dark map load failed");
                    return false;
                }
                descriptorToMat(*dimg.native).convertTo(local.darkMap32F, CV_32F);
            } else {
                auto snap = CalibrationWorkspace::instance().snapshot();
                if (!snap.valid() || !snap.maps->hasDark()) {
                    if (failReason) *failReason = QStringLiteral("no dark map in workspace");
                    return false;
                }
                local.darkMap32F = snap.maps->darkMap32F;
            }
            if (local.darkMap32F.cols != session.width() || local.darkMap32F.rows != session.height()) {
                if (failReason) *failReason = QStringLiteral("dark map size mismatch");
                return false;
            }
            cv::Mat darkCont = local.darkMap32F.isContinuous() ? local.darkMap32F : local.darkMap32F.clone();
            const bool clampUnsigned = !pixelInfo(currentType).negative;
            rc = session.calibrate(darkCont.ptr<float>(), nullptr, nullptr, 0.0f, clampUnsigned);
        } else {
            if (!flatPath.isEmpty()) {
                LoadedCtImage fimg;
                QString err;
                if (!loadCtImageFile(flatPath, &fimg, &err) || !fimg.native) {
                    if (failReason) *failReason = QStringLiteral("flat map load failed");
                    return false;
                }
                descriptorToMat(*fimg.native).convertTo(local.flatMap32F, CV_32F);
                if (!darkPath.isEmpty()) {
                    LoadedCtImage dimg;
                    if (loadCtImageFile(darkPath, &dimg, &err) && dimg.native)
                        descriptorToMat(*dimg.native).convertTo(local.darkMap32F, CV_32F);
                }
                local.rebuildGainMap(targetMean);
            } else {
                auto snap = CalibrationWorkspace::instance().snapshot();
                if (!snap.valid() || !snap.maps->hasFlat()) {
                    if (failReason) *failReason = QStringLiteral("no flat map in workspace");
                    return false;
                }
                local = *snap.maps;
                if (targetMean > 1.0)
                    local.rebuildGainMap(targetMean);
            }
            if (local.gainMap32F.cols != session.width() || local.gainMap32F.rows != session.height()) {
                if (failReason) *failReason = QStringLiteral("flat map size mismatch");
                return false;
            }
            cv::Mat darkCont = local.hasDark() && local.darkMap32F.size() == local.gainMap32F.size()
                                   ? (local.darkMap32F.isContinuous() ? local.darkMap32F : local.darkMap32F.clone())
                                   : cv::Mat();
            cv::Mat gainCont = local.gainMap32F.isContinuous() ? local.gainMap32F : local.gainMap32F.clone();
            const bool clampUnsigned = !pixelInfo(currentType).negative;
            rc = session.calibrate(darkCont.empty() ? nullptr : darkCont.ptr<float>(),
                                   gainCont.ptr<float>(), nullptr, 0.0f, clampUnsigned);
        }
    } else if (id == QStringLiteral("calib.defect")) {
        const QString maskPath = step.params.value(QStringLiteral("maskPath")).toString().trimmed();
        cv::Mat mask;
        if (!maskPath.isEmpty()) {
            QString err;
            if (!loadDefectMaskFile(maskPath, &mask, &err)) {
                if (failReason) *failReason = QStringLiteral("defect mask load failed");
                return false;
            }
        } else {
            auto snap = CalibrationWorkspace::instance().snapshot();
            if (snap.valid() && snap.maps->hasDefectMap())
                mask = snap.maps->defectMask8U;
        }
        if (mask.empty() || mask.cols != session.width() || mask.rows != session.height()) {
            if (failReason) *failReason = QStringLiteral("defect mask unavailable");
            return false;
        }
        cv::Mat maskCont = mask.isContinuous() ? mask : mask.clone();
        rc = session.calibrate(nullptr, nullptr, maskCont.ptr<std::uint8_t>(), 0.0f);
    } else {
        if (failReason) *failReason = QStringLiteral("unsupported step");
        return false;
    }

    if (rc != 0) {
        if (failReason) *failReason = QStringLiteral("CUDA error %1").arg(rc);
        return false;
    }
    return true;
}

bool shouldUseCudaForFrame(const BatchProcessingPlan &p,
                           int width,
                           int height,
                           bool willMap,
                           QString *reasonOut) {
    if (p.backend == ProcessingBackend::Cpu) {
        if (reasonOut) *reasonOut = QStringLiteral("CPU");
        return false;
    }
    cuda::DeviceInfo info;
    if (!cuda::queryDeviceInfo(&info) || !info.available) {
        if (reasonOut) *reasonOut = QStringLiteral("CPU (CUDA device unavailable)");
        return false;
    }
    const std::uint64_t pixels = static_cast<std::uint64_t>(std::max(1, width)) *
                                 static_cast<std::uint64_t>(std::max(1, height));
    const std::uint64_t estVram = pixels * 32ULL + (hasHeavyCudaStep(p.recipe) ? pixels * 24ULL : 0ULL);
    if (estVram > info.budgetVramBytes) {
        if (reasonOut) *reasonOut = QStringLiteral("CPU (CUDA fallback: VRAM budget exceeded)");
        return false;
    }
    const int gpuSteps = countCudaEligibleSteps(p.recipe);
    if (p.backend == ProcessingBackend::PreferCuda) {
        if (gpuSteps > 0 || willMap || pixels >= 65536ULL) {
            if (reasonOut) *reasonOut = QStringLiteral("CUDA (%1)").arg(QString::fromUtf8(info.name));
            return true;
        }
        if (reasonOut) *reasonOut = QStringLiteral("CPU (no validated CUDA kernel for this step)");
        return false;
    }
    // Auto mode: dispatch to CUDA when compute workload overcomes PCIe transfer overhead
    const bool heavyFilter = hasHeavyCudaStep(p.recipe);
    const bool multiFilter = gpuSteps >= 2 && pixels >= 65536ULL;
    const bool mediumFilter = gpuSteps >= 1 && pixels >= 262144ULL;
    const bool largeMapping = willMap && pixels >= 1000000ULL;
    if (heavyFilter || multiFilter || mediumFilter || largeMapping) {
        if (reasonOut) *reasonOut = QStringLiteral("CUDA Auto (%1)").arg(QString::fromUtf8(info.name));
        return true;
    }
    if (reasonOut) *reasonOut = QStringLiteral("CPU (auto: lightweight workload)");
    return false;
}
#endif

cv::Mat prepareCpu(Frame &f,
                   const BatchProcessingPlan &p,
                   const LoadedCtImage &image,
                   BatchControl &control,
                   bool roiAlreadyApplied = false,
                   const QRect &appliedRoi = {}) {
    const auto &d = *image.native;
    auto &g = f.g;
    g = d;
    g.storage.clear();
    g.counts = {};
    f.source = d.type;
    f.isRgb24 = false;
    f.skipped = false;
    if (p.manualGeometry) {
        g.spacing = p.spacing;
        g.positioned = true;
        g.origin = {0, 0, 0};
        g.axes = {1, 0, 0, 0, 1, 0, 0, 0, 1};
        if (roiAlreadyApplied && appliedRoi.isValid())
            g.shift(appliedRoi.x(), appliedRoi.y(), 0);
    }
    if (f.z && (p.manualGeometry || BatchProcessingEngine::isCustomRawPath(f.path, p)))
        g.shift(0, 0, f.z);

    QRect roi;
    bool skipped = false;
    QString roiErr;
    if (roiAlreadyApplied) {
        roi = QRect(0, 0, d.width, d.height);
    } else {
        require(computeEffectiveRoi(f, p, d.width, d.height, &roi, &skipped, &roiErr), roiErr);
        if (skipped) {
            f.skipped = true;
            return {};
        }
    }

    cv::Mat m = descriptorToMat(d);
    const cv::Rect r(roi.x(), roi.y(), roi.width(), roi.height());
    auto crop = [&] {
        require(r.x + r.width <= m.cols && r.y + r.height <= m.rows, QStringLiteral("ROI outside result"));
        m = m(r).clone();
        g.shift(r.x, r.y, 0);
    };

    bool deferCrop =
        !roiAlreadyApplied && !p.cropLast &&
        std::any_of(p.recipe.steps.begin(), p.recipe.steps.end(), [](const auto &step) {
            return step.enabled && step.algorithmId.startsWith(QStringLiteral("calib."));
        });
    if (!roiAlreadyApplied && !p.cropLast && !deferCrop &&
        (r.x != 0 || r.y != 0 || r.width != m.cols || r.height != m.rows))
        crop();

    FilterExecutionContext ctx;
    ctx.cancel = &control.cancel;
    ctx.skipQImageCopy = true;

    for (const auto &step : p.recipe.steps) {
        if (!step.enabled)
            continue;
        check(control);
        if (deferCrop && !step.algorithmId.startsWith(QStringLiteral("calib."))) {
            crop();
            deferCrop = false;
        }
        if (step.algorithmId == QStringLiteral("rotate90")) {
            m = m.clone();
            cv::rotate(m, m, cv::ROTATE_90_CLOCKWISE);
            g.shift(0, m.cols - 1, 0);
            for (int j = 0; j < 3; ++j) {
                std::swap(g.axes[j], g.axes[3 + j]);
                g.axes[j] *= -1;
            }
            std::swap(g.spacing[0], g.spacing[1]);
            continue;
        }
        if (step.algorithmId == QStringLiteral("display.map")) {
            bool rgb = false;
            m = applyDisplayMappingStep(m, step.params, &rgb);
            f.isRgb24 = rgb;
            g.type = Type::UInt8;
            g.bits = 8;
            g.slope = 1.0;
            g.intercept = 0.0;
            continue;
        }
        require(!f.isRgb24, QStringLiteral("Monochrome filter cannot follow pseudocolor display mapping"));
        auto alg = ImageFilterRegistry::instance().find(step.algorithmId);
        require(bool(alg), QStringLiteral("Unknown filter: ") + step.algorithmId);

        // Signed & wide integer policy (Q6 Option 1)
        if (isUnsignedOnlyAlgorithm(step.algorithmId)) {
            require(g.type == Type::UInt8 || g.type == Type::UInt16,
                    QStringLiteral("Algorithm %1 requires unsigned 8/16-bit input (got %2). Convert bit depth explicitly first.")
                        .arg(step.algorithmId, QString::fromLatin1(pixelInfo(g.type).name)));
        }
        if (m.depth() == CV_64F) {
            if (g.type == Type::Int32 || g.type == Type::UInt32) {
                f.notes = QStringLiteral("32-bit integer promoted to Float32 for filtering");
            }
            m.convertTo(m, CV_32F);
        }

        auto result = alg->execute(alg->isInputReadOnly() ? m : m.clone(), step.params, ctx);
        require(result.ok && !result.outputMat.empty(), result.errorMessage);
        m = result.outputMat;
        require(m.type() == CV_16U || m.type() == CV_8U || m.type() == CV_32F,
                QStringLiteral("Unsupported filter result"));
        g.type = m.type() == CV_16U ? Type::UInt16 : m.type() == CV_8U ? Type::UInt8 : Type::Float32;
        g.bits = pixelInfo(g.type).bytes * 8;
        g.slope = 1.0;
        g.intercept = 0.0;
    }

    if (p.cropLast || deferCrop) {
        if (r.x != 0 || r.y != 0 || r.width != m.cols || r.height != m.rows)
            crop();
    }
    g.width = m.cols;
    g.height = m.rows;
    return m.u && m.isContinuous() ? m : m.clone();
}

QByteArray convertCpu(Frame &f,
                      const BatchProcessingPlan &p,
                      const cv::Mat &source,
                      double low,
                      double high) {
    if (f.isRgb24) {
        f.mapped = true;
        f.low = 0.0;
        f.high = 255.0;
        cv::Mat cont = source.isContinuous() ? source : source.clone();
        return QByteArray(reinterpret_cast<const char *>(cont.data),
                          static_cast<qsizetype>(cont.total() * cont.elemSize()));
    }
    const auto t = targetTypeForFrame(p, f);
    const auto info = pixelInfo(t);
    const bool mapped = willApplyBitDepthMapping(p, f.g.type, t);
    if (p.mapping == Mapping::PerSlice) {
        low = f.g.low;
        high = f.g.high;
    } else if (p.mapping == Mapping::Custom) {
        low = p.low;
        high = p.high;
    }
    if (!mapped) {
        low = f.g.low;
        high = f.g.high;
    }
    f.low = low;
    f.high = high;
    auto &g = f.g;
    if (g.type != t || mapped) {
        g.bits = info.bytes * 8;
        g.type = t;
    }
    f.mapped = mapped;
    const double mn = g.minimum(), mx = g.maximum();
    if (mapped && high > low) {
        const double scale = (high - low) / (mx - mn);
        g.intercept += g.slope * (low - scale * mn);
        g.slope *= scale;
    }

    // Fast path for unmapped native copy (UInt8 -> UInt8, UInt16 -> UInt16, Float32 -> Float32)
    if (!mapped && ((t == Type::UInt8 && source.type() == CV_8U) ||
                    (t == Type::UInt16 && source.type() == CV_16U) ||
                    (t == Type::Float32 && source.type() == CV_32F))) {
        cv::Mat cont = source.isContinuous() ? source : source.clone();
        return QByteArray(reinterpret_cast<const char *>(cont.data),
                          static_cast<qsizetype>(cont.total() * info.bytes));
    }

    // Vectorizable direct fast path for Float32 -> UInt16 / UInt8 linear mapping (avoids CV_64F temp & byte shifts)
    if (mapped && source.type() == CV_32F && high > low &&
        (t == Type::UInt16 || t == Type::UInt8)) {
        const qsizetype nPix = static_cast<qsizetype>(source.rows) * source.cols;
        QByteArray out(nPix * info.bytes, Qt::Uninitialized);
        const double span = high - low;
        qint64 clipped = 0;
        if (t == Type::UInt16) {
            auto *dst16 = reinterpret_cast<quint16 *>(out.data());
            for (int y = 0; y < source.rows; ++y) {
                const float *row = source.ptr<float>(y);
                quint16 *drow = dst16 + static_cast<qsizetype>(y) * source.cols;
                for (int x = 0; x < source.cols; ++x) {
                    const double v = static_cast<double>(row[x]);
                    if (!std::isfinite(v)) {
                        drow[x] = 0;
                    } else {
                        if (v < low || v > high) ++clipped;
                        const double norm = std::clamp((v - low) / span, 0.0, 1.0);
                        drow[x] = static_cast<quint16>(std::round(norm * 65535.0));
                    }
                }
            }
        } else {
            auto *dst8 = reinterpret_cast<uchar *>(out.data());
            for (int y = 0; y < source.rows; ++y) {
                const float *row = source.ptr<float>(y);
                uchar *drow = dst8 + static_cast<qsizetype>(y) * source.cols;
                for (int x = 0; x < source.cols; ++x) {
                    const double v = static_cast<double>(row[x]);
                    if (!std::isfinite(v)) {
                        drow[x] = 0;
                    } else {
                        if (v < low || v > high) ++clipped;
                        const double norm = std::clamp((v - low) / span, 0.0, 1.0);
                        drow[x] = static_cast<uchar>(std::round(norm * 255.0));
                    }
                }
            }
        }
        f.clipped = clipped;
        return out;
    }

    const auto data = doubles(source);
    QByteArray out(static_cast<qsizetype>(data.total()) * info.bytes, Qt::Uninitialized);
    auto *dst = out.data();
    qint64 clipped = 0;
    for (int y = 0; y < data.rows; ++y) {
        const auto *row = data.ptr<double>(y);
        for (int x = 0; x < data.cols; ++x) {
            double v = row[x];
            quint32 u = 0;
            if (t == Type::Float32) {
                u = std::bit_cast<quint32>(float(v));
            } else {
                if (!std::isfinite(v)) {
                    v = 0.0;
                } else if (mapped) {
                    if (v < low || v > high)
                        ++clipped;
                    v = high > low ? mn + std::clamp((v - low) / (high - low), 0.0, 1.0) * (mx - mn) : 0.0;
                } else {
                    if (v < mn || v > mx)
                        ++clipped;
                }
                u = static_cast<quint32>(static_cast<qint64>(std::round(std::clamp(v, mn, mx))));
            }
            for (int k = 0; k < info.bytes; ++k)
                *dst++ = static_cast<char>(u >> (k * 8));
        }
    }
    f.clipped = clipped;
    return out;
}

// Zero-copy direct pass-through for pure format conversion & ROI cropping (no recipe steps,
// no bit-depth mapping, same pixel type, non-24-bit). Bypasses cv::Mat & CV_64F completely.
bool tryDirectNativeConvert(Frame &f,
                            const BatchProcessingPlan &p,
                            const LoadedCtImage &image,
                            bool roiAlreadyApplied,
                            const QRect &appliedRoi,
                            QByteArray *outBytes) {
    if (!outBytes || !image.native)
        return false;
    const auto &d = *image.native;
    const auto dstType = p.target == -1
                             ? (pixelInfo(d.type).bytes == 3 && !isRawBinaryPath(QStringLiteral("out.") + p.extension)
                                    ? (d.type == Type::Int24 ? Type::Int32 : Type::UInt32)
                                    : d.type)
                             : Type(p.target);
    if (dstType != d.type || willApplyBitDepthMapping(p, d.type, dstType))
        return false;
    const auto info = pixelInfo(d.type);
    if (info.bytes == 3)
        return false;
    require(ImageCodecRegistry::supports(p.extension, dstType),
            QStringLiteral("Incompatible pixel type: ") + QString::fromLatin1(info.name));

    auto &g = f.g;
    g = d;
    g.storage.clear();
    g.counts = {};
    f.source = d.type;
    f.isRgb24 = false;
    f.skipped = false;
    if (p.manualGeometry) {
        g.spacing = p.spacing;
        g.positioned = true;
        g.origin = {0, 0, 0};
        g.axes = {1, 0, 0, 0, 1, 0, 0, 0, 1};
        if (roiAlreadyApplied && appliedRoi.isValid())
            g.shift(appliedRoi.x(), appliedRoi.y(), 0);
    }
    if (f.z && (p.manualGeometry || BatchProcessingEngine::isCustomRawPath(f.path, p)))
        g.shift(0, 0, f.z);

    QRect roi;
    bool skipped = false;
    QString roiErr;
    if (roiAlreadyApplied) {
        roi = QRect(0, 0, d.width, d.height);
    } else {
        require(computeEffectiveRoi(f, p, d.width, d.height, &roi, &skipped, &roiErr), roiErr);
        if (skipped) {
            f.skipped = true;
            return true;
        }
        if (roi.x() != 0 || roi.y() != 0)
            g.shift(roi.x(), roi.y(), 0);
    }

    const int outW = roi.width();
    const int outH = roi.height();
    const qsizetype dstRowBytes = qsizetype(outW) * info.bytes;
    QByteArray out(dstRowBytes * outH, Qt::Uninitialized);
    if (!d.counts.isNull()) {
        const qsizetype xOff = qsizetype(roi.x()) * info.bytes;
        for (int y = 0; y < outH; ++y) {
            const uchar *srcRow = d.counts.constScanLine(roi.y() + y) + xOff;
            std::memcpy(out.data() + qsizetype(y) * dstRowBytes, srcRow, static_cast<std::size_t>(dstRowBytes));
        }
    } else {
        const qsizetype srcRowBytes = qsizetype(d.width) * d.stride();
        const qsizetype xOff = qsizetype(roi.x()) * d.stride();
        if (roi.x() == 0 && outW == d.width && d.stride() == info.bytes) {
            std::memcpy(out.data(),
                        d.storage.constData() + qsizetype(roi.y()) * srcRowBytes,
                        static_cast<std::size_t>(dstRowBytes * outH));
        } else {
            for (int y = 0; y < outH; ++y) {
                const char *srcRow = d.storage.constData() + qsizetype(roi.y() + y) * srcRowBytes + xOff;
                std::memcpy(out.data() + qsizetype(y) * dstRowBytes, srcRow, static_cast<std::size_t>(dstRowBytes));
            }
        }
    }

    g.width = outW;
    g.height = outH;
    g.low = g.high = 0.0;
    g.finite = g.invalid = 0;
    const qint64 nPix = qint64(outW) * outH;
    if (nPix > 0) {
        if (d.type == Type::UInt16) {
            const auto *s = reinterpret_cast<const quint16 *>(out.constData());
            quint16 mn = s[0], mx = s[0];
            for (qint64 i = 1; i < nPix; ++i) { if (s[i] < mn) mn = s[i]; if (s[i] > mx) mx = s[i]; }
            g.finite = nPix; g.low = double(mn); g.high = double(mx);
        } else if (d.type == Type::UInt8) {
            const auto *s = reinterpret_cast<const uchar *>(out.constData());
            uchar mn = s[0], mx = s[0];
            for (qint64 i = 1; i < nPix; ++i) { if (s[i] < mn) mn = s[i]; if (s[i] > mx) mx = s[i]; }
            g.finite = nPix; g.low = double(mn); g.high = double(mx);
        } else if (d.type == Type::Float32) {
            const auto *s = reinterpret_cast<const float *>(out.constData());
            double mn = 0.0, mx = 0.0;
            qint64 fin = 0, inv = 0;
            for (qint64 i = 0; i < nPix; ++i) {
                if (std::isfinite(s[i])) {
                    const double dv = double(s[i]);
                    if (fin++ == 0) { mn = mx = dv; }
                    else { if (dv < mn) mn = dv; if (dv > mx) mx = dv; }
                } else { ++inv; }
            }
            g.finite = fin; g.invalid = inv; g.low = mn; g.high = mx;
        } else if (d.type == Type::Int8) {
            const auto *s = reinterpret_cast<const qint8 *>(out.constData());
            qint8 mn = s[0], mx = s[0];
            for (qint64 i = 1; i < nPix; ++i) { if (s[i] < mn) mn = s[i]; if (s[i] > mx) mx = s[i]; }
            g.finite = nPix; g.low = double(mn); g.high = double(mx);
        } else if (d.type == Type::Int16) {
            const auto *s = reinterpret_cast<const qint16 *>(out.constData());
            qint16 mn = s[0], mx = s[0];
            for (qint64 i = 1; i < nPix; ++i) { if (s[i] < mn) mn = s[i]; if (s[i] > mx) mx = s[i]; }
            g.finite = nPix; g.low = double(mn); g.high = double(mx);
        } else if (d.type == Type::Int32) {
            const auto *s = reinterpret_cast<const qint32 *>(out.constData());
            qint32 mn = s[0], mx = s[0];
            for (qint64 i = 1; i < nPix; ++i) { if (s[i] < mn) mn = s[i]; if (s[i] > mx) mx = s[i]; }
            g.finite = nPix; g.low = double(mn); g.high = double(mx);
        } else if (d.type == Type::UInt32) {
            const auto *s = reinterpret_cast<const quint32 *>(out.constData());
            quint32 mn = s[0], mx = s[0];
            for (qint64 i = 1; i < nPix; ++i) { if (s[i] < mn) mn = s[i]; if (s[i] > mx) mx = s[i]; }
            g.finite = nPix; g.low = double(mn); g.high = double(mx);
        }
    }
    f.low = g.low;
    f.high = g.high;
    f.invalid = g.invalid;
    f.clipped = 0;
    f.mapped = false;
    f.backend = QStringLiteral("CPU (zero-copy)");
    *outBytes = std::move(out);
    return true;
}

#ifdef CT_CUDA_BATCH
// Attempt to execute an entire single-frame pipeline device-resident in VRAM.
// Returns true if CUDA handled the frame (producing encoded bytes when singleStage==true,
// or processed Mat when singleStage==false); returns false if caller should run CPU.
bool tryProcessFrameCuda(Frame &f,
                         const BatchProcessingPlan &p,
                         const LoadedCtImage &image,
                         bool singleStage,
                         double sharedLow,
                         double sharedHigh,
                         QByteArray *outBytesSingleStage,
                         cv::Mat *outMatTwoStage,
                         BatchControl &control,
                         bool roiAlreadyApplied = false,
                         const QRect &appliedRoi = {}) {
    const auto &d = *image.native;
    // Check if any enabled step is incompatible with device-resident execution
    for (const auto &s : p.recipe.steps) {
        if (!s.enabled)
            continue;
        if (s.algorithmId == QStringLiteral("display.map") ||
            s.algorithmId == QStringLiteral("rotate90") ||
            !isCudaSupportedStep(s))
            return false;
    }

    // Prepare geometry & ROI first
    auto g = d;
    g.storage.clear();
    g.counts = {};
    if (p.manualGeometry) {
        g.spacing = p.spacing;
        g.positioned = true;
        g.origin = {0, 0, 0};
        g.axes = {1, 0, 0, 0, 1, 0, 0, 0, 1};
        if (roiAlreadyApplied && appliedRoi.isValid())
            g.shift(appliedRoi.x(), appliedRoi.y(), 0);
    }
    if (f.z && (p.manualGeometry || BatchProcessingEngine::isCustomRawPath(f.path, p)))
        g.shift(0, 0, f.z);

    QRect roi;
    bool skipped = false;
    QString roiErr;
    if (roiAlreadyApplied) {
        roi = QRect(0, 0, d.width, d.height);
    } else {
        require(computeEffectiveRoi(f, p, d.width, d.height, &roi, &skipped, &roiErr), roiErr);
        if (skipped) {
            f.g = g;
            f.source = d.type;
            f.skipped = true;
            return true;
        }
    }

    const Type previewTarget = p.target == -1
                                   ? (pixelInfo(d.type).bytes == 3 && !isRawBinaryPath(QStringLiteral("out.") + p.extension)
                                          ? (d.type == Type::Int24 ? Type::Int32 : Type::UInt32)
                                          : d.type)
                                   : Type(p.target);
    const bool willMap = willApplyBitDepthMapping(p, d.type, previewTarget);
    QString cudaLabel;
    if (!shouldUseCudaForFrame(p, d.width, d.height, willMap, &cudaLabel)) {
        f.backend = cudaLabel;
        return false;
    }

    // Acquire one of 2 bounded CUDA execution streams (Spec §4.2)
    sharedCudaSlots().acquire();
    QSemaphoreReleaser slotRelease(&sharedCudaSlots());

    check(control);
    cuda::ResidentSession session;

    // Upload in double precision for wide/exact conversion or float32 when running filters
    const bool hasEnabledSteps = std::any_of(p.recipe.steps.begin(), p.recipe.steps.end(),
                                             [](const auto &s) { return s.enabled; });
    int rc = 0;
    if (!hasEnabledSteps) {
        cv::Mat m64 = doubles(descriptorToMat(d));
        if (!m64.isContinuous())
            m64 = m64.clone();
        rc = session.uploadF64(m64.ptr<double>(), m64.cols, m64.rows);
    } else {
        cv::Mat m32;
        descriptorToMat(d).convertTo(m32, CV_32F);
        if (!m32.isContinuous())
            m32 = m32.clone();
        rc = session.uploadF32(m32.ptr<float>(), m32.cols, m32.rows);
    }
    if (rc != 0) {
        f.backend = QStringLiteral("CPU (CUDA upload error %1)").arg(rc);
        return false;
    }

    bool deferCrop =
        !p.cropLast && std::any_of(p.recipe.steps.begin(), p.recipe.steps.end(), [](const auto &step) {
            return step.enabled && step.algorithmId.startsWith(QStringLiteral("calib."));
        });
    const bool needCrop = (roi.x() != 0 || roi.y() != 0 || roi.width() != d.width || roi.height() != d.height);
    if (!p.cropLast && !deferCrop && needCrop) {
        rc = session.crop(roi.x(), roi.y(), roi.width(), roi.height());
        if (rc != 0) {
            f.backend = QStringLiteral("CPU (CUDA crop error %1)").arg(rc);
            return false;
        }
        g.shift(roi.x(), roi.y(), 0);
    }

    Type activeType = d.type;
    for (const auto &step : p.recipe.steps) {
        if (!step.enabled)
            continue;
        check(control);
        if (deferCrop && !step.algorithmId.startsWith(QStringLiteral("calib."))) {
            if (needCrop) {
                rc = session.crop(roi.x(), roi.y(), roi.width(), roi.height());
                if (rc != 0) {
                    f.backend = QStringLiteral("CPU (CUDA crop error %1)").arg(rc);
                    return false;
                }
                g.shift(roi.x(), roi.y(), 0);
            }
            deferCrop = false;
        }
        QString stepFail;
        if (!applyCudaRecipeStep(session, step, activeType, &stepFail)) {
            f.backend = QStringLiteral("CPU (CUDA fallback: %1)").arg(stepFail);
            return false;
        }
        // Keep logical type consistent with CPU filter semantics
        if (activeType != Type::UInt8 && activeType != Type::UInt16)
            activeType = Type::Float32;
        g.type = activeType;
        g.bits = pixelInfo(g.type).bytes * 8;
        g.slope = 1.0;
        g.intercept = 0.0;
    }

    if ((p.cropLast || deferCrop) && needCrop) {
        rc = session.crop(roi.x(), roi.y(), roi.width(), roi.height());
        if (rc != 0) {
            f.backend = QStringLiteral("CPU (CUDA crop error %1)").arg(rc);
            return false;
        }
        g.shift(roi.x(), roi.y(), 0);
    }

    g.width = session.width();
    g.height = session.height();

    cuda::RangeStats rs{};
    rc = session.computeRange(&rs);
    if (rc != 0) {
        f.backend = QStringLiteral("CPU (CUDA range error %1)").arg(rc);
        return false;
    }
    g.low = rs.minVal;
    g.high = rs.maxVal;
    g.finite = static_cast<qint64>(rs.finiteCount);
    g.invalid = static_cast<qint64>(rs.invalidCount);
    f.g = g;
    f.source = d.type;
    f.invalid = g.invalid;

    if (singleStage && outBytesSingleStage) {
        const auto t = targetTypeForFrame(p, f);
        const auto info = pixelInfo(t);
        const bool mapped = willApplyBitDepthMapping(p, f.g.type, t);
        double low = sharedLow;
        double high = sharedHigh;
        if (p.mapping == Mapping::PerSlice) {
            low = f.g.low;
            high = f.g.high;
        } else if (p.mapping == Mapping::Custom) {
            low = p.low;
            high = p.high;
        } else if (mapped && !(high > low)) {
            // Guard against uninitialized shared range on mixed-type fast-path frames
            low = f.g.low;
            high = f.g.high;
        }
        if (!mapped) {
            low = f.g.low;
            high = f.g.high;
        }
        f.low = low;
        f.high = high;
        if (f.g.type != t || mapped) {
            f.g.bits = info.bytes * 8;
            f.g.type = t;
        }
        f.mapped = mapped;
        const double mn = f.g.minimum(), mx = f.g.maximum();
        if (mapped && high > low) {
            const double scale = (high - low) / (mx - mn);
            f.g.intercept += f.g.slope * (low - scale * mn);
            f.g.slope *= scale;
        }

        const qsizetype totalBytes = static_cast<qsizetype>(f.g.width) * f.g.height * info.bytes;
        QByteArray gpuOut(totalBytes, Qt::Uninitialized);
        std::uint64_t clippedCount = 0;
        rc = session.mapAndDownload(static_cast<int>(t), f.g.bits, mapped, low, high,
                                    gpuOut.data(), &clippedCount);
        if (rc != 0) {
            f.backend = QStringLiteral("CPU (CUDA map error %1)").arg(rc);
            return false;
        }
        f.clipped = static_cast<qint64>(clippedCount);

        // Optional strict audit verification (off by default for full production throughput)
        if (p.strictCudaVerify) {
            Frame cpuCheck = f;
            cv::Mat cpuMat = prepareCpu(cpuCheck, p, image, control, roiAlreadyApplied, appliedRoi);
            computeRangeCpu(cpuCheck, cpuMat);
            const QByteArray cpuBytes = convertCpu(cpuCheck, p, cpuMat, sharedLow, sharedHigh);
            if (!hasEnabledSteps && cpuBytes != gpuOut) {
                f = cpuCheck;
                f.backend = QStringLiteral("CPU (CUDA strict verify mismatch)");
                *outBytesSingleStage = cpuBytes;
                return true;
            }
        }
        f.backend = cudaLabel + QStringLiteral(" [resident]");
        *outBytesSingleStage = std::move(gpuOut);
        return true;
    }

    if (!singleStage && outMatTwoStage) {
        if (session.isDoubleDomain()) {
            cv::Mat out(session.height(), session.width(), CV_64F);
            rc = session.downloadF64(out.ptr<double>());
            if (rc != 0) {
                f.backend = QStringLiteral("CPU (CUDA download error %1)").arg(rc);
                return false;
            }
            *outMatTwoStage = std::move(out);
        } else {
            cv::Mat out(session.height(), session.width(), CV_32F);
            rc = session.downloadF32(out.ptr<float>());
            if (rc != 0) {
                f.backend = QStringLiteral("CPU (CUDA download error %1)").arg(rc);
                return false;
            }
            *outMatTwoStage = std::move(out);
        }
        f.backend = cudaLabel + QStringLiteral(" [resident]");
        return true;
    }
    return false;
}

// Fast Stage-3 CUDA mapping directly from an in-memory residentMat (zero re-read, zero re-decode).
bool tryMapResidentMatCuda(Frame &f,
                           const BatchProcessingPlan &p,
                           const cv::Mat &srcMat,
                           double sharedLow,
                           double sharedHigh,
                           QByteArray *outBytes,
                           BatchControl &control) {
    if (!outBytes || srcMat.empty() || f.isRgb24 || p.backend == ProcessingBackend::Cpu)
        return false;
    const auto t = targetTypeForFrame(p, f);
    const bool mapped = willApplyBitDepthMapping(p, f.g.type, t);
    QString cudaLabel;
    if (!shouldUseCudaForFrame(p, srcMat.cols, srcMat.rows, mapped, &cudaLabel))
        return false;

    sharedCudaSlots().acquire();
    QSemaphoreReleaser slotRelease(&sharedCudaSlots());
    check(control);

    cuda::ResidentSession session;
    int rc = 0;
    if (srcMat.type() == CV_32F) {
        cv::Mat cont = srcMat.isContinuous() ? srcMat : srcMat.clone();
        rc = session.uploadF32(cont.ptr<float>(), cont.cols, cont.rows);
    } else if (srcMat.type() == CV_64F) {
        cv::Mat cont = srcMat.isContinuous() ? srcMat : srcMat.clone();
        rc = session.uploadF64(cont.ptr<double>(), cont.cols, cont.rows);
    } else {
        cv::Mat d64 = doubles(srcMat);
        if (!d64.isContinuous()) d64 = d64.clone();
        rc = session.uploadF64(d64.ptr<double>(), d64.cols, d64.rows);
    }
    if (rc != 0)
        return false;

    const auto info = pixelInfo(t);
    double low = sharedLow, high = sharedHigh;
    if (p.mapping == Mapping::PerSlice) {
        low = f.g.low;
        high = f.g.high;
    } else if (p.mapping == Mapping::Custom) {
        low = p.low;
        high = p.high;
    }
    if (!mapped) {
        low = f.g.low;
        high = f.g.high;
    }
    Frame outFrame = f;
    outFrame.low = low;
    outFrame.high = high;
    if (outFrame.g.type != t || mapped) {
        outFrame.g.bits = info.bytes * 8;
        outFrame.g.type = t;
    }
    outFrame.mapped = mapped;
    const double mn = outFrame.g.minimum(), mx = outFrame.g.maximum();
    if (mapped && high > low) {
        const double scale = (high - low) / (mx - mn);
        outFrame.g.intercept += outFrame.g.slope * (low - scale * mn);
        outFrame.g.slope *= scale;
    }

    const qsizetype totalBytes = static_cast<qsizetype>(srcMat.cols) * srcMat.rows * info.bytes;
    QByteArray gpuOut(totalBytes, Qt::Uninitialized);
    std::uint64_t clippedCount = 0;
    rc = session.mapAndDownload(static_cast<int>(t), outFrame.g.bits, mapped, low, high,
                                gpuOut.data(), &clippedCount);
    if (rc != 0)
        return false;
    outFrame.clipped = static_cast<qint64>(clippedCount);
    if (p.strictCudaVerify) {
        Frame cpuCheck = f;
        const QByteArray cpuBytes = convertCpu(cpuCheck, p, srcMat, sharedLow, sharedHigh);
        if (cpuBytes != gpuOut) {
            f = std::move(cpuCheck);
            f.backend = QStringLiteral("CPU (CUDA strict verify mismatch)");
            *outBytes = cpuBytes;
            return true;
        }
    }
    outFrame.backend = cudaLabel + QStringLiteral(" [resident]");
    f = std::move(outFrame);
    *outBytes = std::move(gpuOut);
    return true;
}
#endif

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
        auto loaded = decodeImage(path, opts, z);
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

    // Optional recovery check against prior run
    if (!p.recoverFrom.isEmpty() && !isRgb24 &&
        (isRawBinaryPath(finalPath) || p.extension == QStringLiteral("png") ||
         p.extension == QStringLiteral("tif") || p.extension == QStringLiteral("tiff"))) {
        const QString relFromFolder = QDir(fi.dir().path()).relativeFilePath(finalPath);
        Q_UNUSED(relFromFolder);
    }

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
        if (!QFile::copy(priorPath, tmpPath))
            return false;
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

double slicePosition(const Frame &f) {
    double s = 0.0;
    for (int i = 0; i < 3; ++i)
        s += f.g.axes[6 + i] * f.g.origin[i];
    return s;
}

QJsonObject buildFrameDetailJson(const Frame &f, const QString &recoveredFrom, qint64 totalMs) {
    QJsonObject obj{
        {QStringLiteral("input"), f.path},
        {QStringLiteral("slice"), f.z},
        {QStringLiteral("output"), f.skipped ? QString() : f.relOutput},
        {QStringLiteral("recoveredFrom"), recoveredFrom},
        {QStringLiteral("source"), QString::fromLatin1(pixelInfo(f.source).name)},
        {QStringLiteral("target"), f.isRgb24 ? QStringLiteral("RGB24") : QString::fromLatin1(pixelInfo(f.g.type).name)},
        {QStringLiteral("validBits"), f.g.bits},
        {QStringLiteral("measuredMin"), f.g.low},
        {QStringLiteral("measuredMax"), f.g.high},
        {QStringLiteral("mapped"), f.mapped},
        {QStringLiteral("skipped"), f.skipped},
        {QStringLiteral("constant"), f.g.finite && f.g.low == f.g.high},
        {QStringLiteral("low"), f.low},
        {QStringLiteral("high"), f.high},
        {QStringLiteral("invalid"), f.invalid},
        {QStringLiteral("clipped"), f.clipped},
        {QStringLiteral("origin"), triple(f.g.origin)},
        {QStringLiteral("spacing"), triple(f.g.spacing)},
        {QStringLiteral("slope"), f.g.slope},
        {QStringLiteral("intercept"), f.g.intercept},
        {QStringLiteral("backend"), f.backend},
        {QStringLiteral("ms"), totalMs}
    };
    if (!f.notes.isEmpty())
        obj.insert(QStringLiteral("notes"), f.notes);
    if (f.skipped)
        obj.insert(QStringLiteral("error"), QStringLiteral("ROI outside source (skipped)"));
    return obj;
}

void processUnitTwoStage(Unit &unit,
                         const BatchProcessingPlan &p,
                         BatchControl &control,
                         QSemaphore &reads,
                         QSemaphore &writes,
                         qint64 limit,
                         bool writeCacheToDisk,
                         bool keepInMemory = false,
                         const QByteArray *prefetchedSingle = nullptr) {
    auto &frames = unit.frames;
    FilterExecutionContext ctx;
    ctx.cancel = &control.cancel;
    ctx.skipQImageCopy = true;
    LiveSlidingAverageFilter sliding;
    sliding.setWindowSize(p.window);
    TemporalRecursiveFilter recursive;
    std::vector<cv::Mat> stack;
    std::vector<size_t> stackOrigIndices;
    bool stackNeedsGroupNorm = false;
    cv::Mat fixed, sum;
    int avgCount = 0;
    int lastValidType = CV_16U;
    const bool reduce =
        p.combine == Combine::Average || p.combine == Combine::Hdr || p.combine == Combine::Stitch;
    qint64 retained = 0;
    const Frame *firstValid = nullptr;
    Frame *lastValid = nullptr;
    double multiNormMin = 0.0, multiNormMax = 0.0;
    bool multiNormInit = false;

#ifdef CT_CUDA_BATCH
    std::unique_ptr<cuda::FrameAccumulator> gpuAccum;
    bool useGpuAccum = false;
    bool gpuAccumActive = false;
    if ((p.combine == Combine::Average || p.combine == Combine::Recursive) &&
        p.backend != ProcessingBackend::Cpu && frames.size() >= 4) {
        cuda::DeviceInfo info;
        if (cuda::queryDeviceInfo(&info) && info.available) {
            gpuAccum = std::make_unique<cuda::FrameAccumulator>();
            useGpuAccum = true;
        }
    }
    auto replayGroupOnCpuUpTo = [&](size_t upToIdx) {
        sum.release();
        avgCount = 0;
        recursive.reset();
        for (size_t ri = 0; ri < upToIdx; ++ri) {
            if (frames[ri].skipped) continue;
            Frame rfCopy = frames[ri];
            LoadedCtImage rimg;
            {
                reads.acquire();
                QSemaphoreReleaser release(&reads);
                rimg = decodeImage(rfCopy.path, p, rfCopy.z);
            }
            cv::Mat rm = prepareCpu(rfCopy, p, rimg, control);
            if (rfCopy.skipped) continue;
            if (p.combine == Combine::Average) {
                if (sum.empty()) sum = cv::Mat::zeros(rm.size(), CV_64F);
                cv::accumulate(rm, sum);
                ++avgCount;
                lastValidType = rm.type();
            } else if (p.combine == Combine::Recursive) {
                if (rm.type() != CV_8U && rm.type() != CV_16U && multiNormInit) {
                    const cv::Mat d64 = doubles(rm);
                    cv::Mat norm16(d64.rows, d64.cols, CV_16UC1);
                    const double span = (multiNormMax > multiNormMin) ? (multiNormMax - multiNormMin) : 1.0;
                    for (int yy = 0; yy < d64.rows; ++yy) {
                        const auto *src = d64.ptr<double>(yy);
                        auto *dst = norm16.ptr<quint16>(yy);
                        for (int xx = 0; xx < d64.cols; ++xx) {
                            const double v = std::isfinite(src[xx]) ? std::clamp((src[xx] - multiNormMin) / span, 0.0, 1.0) : 0.0;
                            dst[xx] = static_cast<quint16>(std::round(v * 65535.0));
                        }
                    }
                    rm = std::move(norm16);
                }
                (void)recursive.pushFrame(rm);
            }
        }
    };
#endif

    auto finiteMinMax = [](const cv::Mat &mat, double &mnOut, double &mxOut) {
        const cv::Mat d64 = doubles(mat);
        double mn = std::numeric_limits<double>::infinity();
        double mx = -std::numeric_limits<double>::infinity();
        for (int yy = 0; yy < d64.rows; ++yy) {
            const auto *row = d64.ptr<double>(yy);
            for (int xx = 0; xx < d64.cols; ++xx) {
                if (std::isfinite(row[xx])) {
                    mn = std::min(mn, row[xx]);
                    mx = std::max(mx, row[xx]);
                }
            }
        }
        mnOut = std::isfinite(mn) ? mn : 0.0;
        mxOut = std::isfinite(mx) ? mx : 0.0;
    };

    auto normalizeWithRange16 = [](const cv::Mat &mat, double mn, double mx) -> cv::Mat {
        const cv::Mat d64 = doubles(mat);
        cv::Mat norm16(d64.rows, d64.cols, CV_16UC1);
        const double span = (std::isfinite(mn) && std::isfinite(mx) && mx > mn) ? (mx - mn) : 1.0;
        for (int yy = 0; yy < d64.rows; ++yy) {
            const auto *src = d64.ptr<double>(yy);
            auto *dst = norm16.ptr<quint16>(yy);
            for (int xx = 0; xx < d64.cols; ++xx) {
                const double v = std::isfinite(src[xx]) ? std::clamp((src[xx] - mn) / span, 0.0, 1.0) : 0.0;
                dst[xx] = static_cast<quint16>(std::round(v * 65535.0));
            }
        }
        return norm16;
    };

    const bool hasEnabledStepsTwoStage = std::any_of(p.recipe.steps.begin(), p.recipe.steps.end(),
                                                     [](const auto &s) { return s.enabled; });
    for (size_t fi = 0; fi < frames.size(); ++fi) {
        auto &f = frames[fi];
        check(control);
        QElapsedTimer timer;
        timer.start();
        const QRect partialRoi = safePartialDecodeRoi(f, p);
        bool roiAlreadyApplied = false;
        LoadedCtImage img;
        const QByteArray *memBytes = (fi == 0 && prefetchedSingle && !prefetchedSingle->isEmpty())
                                         ? prefetchedSingle
                                         : nullptr;
        if (memBytes) {
            img = decodeImageForBatch(f.path, p, f.z, partialRoi, memBytes, &roiAlreadyApplied);
        } else {
            reads.acquire();
            QSemaphoreReleaser release(&reads);
            img = decodeImageForBatch(f.path, p, f.z, partialRoi, nullptr, &roiAlreadyApplied);
        }
        require(img.sliceCount <= 1 || p.split || p.combine == Combine::Volume || p.lastZ >= 0 || p.firstZ > 0,
                QStringLiteral("Multi-slice source: select Read all slices, a Z range or Merge volume"));
        require(static_cast<qint64>(img.native->width) * img.native->height * 40 < limit,
                QStringLiteral("Frame exceeds worker memory budget"));

        cv::Mat m;
        bool handledByCuda = false;
#ifdef CT_CUDA_BATCH
        // When keeping pure-conversion frames in RAM without filters, skip redundant Stage-2 GPU
        // round-trip; Stage 3 will run CUDA directly on residentMat with 1 upload + 1 download.
        if (p.backend != ProcessingBackend::Cpu && p.combine == Combine::Separate &&
            !(keepInMemory && !hasEnabledStepsTwoStage)) {
            handledByCuda = tryProcessFrameCuda(f, p, img, false, 0.0, 0.0, nullptr, &m, control,
                                                roiAlreadyApplied, partialRoi);
        }
#endif
        if (!handledByCuda) {
            m = prepareCpu(f, p, img, control, roiAlreadyApplied, partialRoi);
        }
        if (f.skipped) {
            ++control.skipped;
            f.elapsed = timer.elapsed();
            continue;
        }

        if (p.manualGeometry && p.combine == Combine::Separate && f.z == 0 && p.inputs.size() > 1)
            f.g.shift(0, 0, f.ordinal);
        if (p.combine != Combine::Separate && p.combine != Combine::Volume) {
            const bool isStackCombine = (p.combine == Combine::Stitch || p.combine == Combine::Hdr);
            if (m.type() != CV_8U && m.type() != CV_16U &&
                !(p.combine == Combine::Average && (m.type() == CV_32F || m.type() == CV_64F))) {
                if (isStackCombine) {
                    // Defer normalization until full group stack is gathered so inter-frame radiometry is preserved
                    stackNeedsGroupNorm = true;
                } else {
                    // Anchor group normalization to the first frame's range (keeps consistent scale across frames)
                    if (!multiNormInit) {
                        finiteMinMax(m, multiNormMin, multiNormMax);
                        multiNormInit = true;
                    }
                    m = normalizeWithRange16(m, multiNormMin, multiNormMax);
                    f.g.type = Type::UInt16;
                    f.g.bits = 16;
                    f.notes = QStringLiteral("Normalized with consistent group range to UInt16");
                }
            }
        }
        if (firstValid) {
            const auto &a = firstValid->g;
            require(f.g.width == a.width && f.g.height == a.height && f.g.type == a.type && f.g.bits == a.bits,
                    QStringLiteral("Mismatched frames"));
            if (p.combine == Combine::Volume) {
                require(f.g.axes == a.axes && f.g.spacing[0] == a.spacing[0] &&
                            f.g.spacing[1] == a.spacing[1] && f.g.slope == a.slope &&
                            f.g.intercept == a.intercept,
                        QStringLiteral("Inconsistent volume geometry or calibration"));
            }
        } else {
            firstValid = &f;
        }
        lastValid = &f;

        switch (p.combine) {
        case Combine::Average: {
            lastValidType = m.type();
#ifdef CT_CUDA_BATCH
            if (useGpuAccum && gpuAccum) {
                bool gpuOk = false;
                {
                    sharedCudaSlots().acquire();
                    QSemaphoreReleaser slotRel(&sharedCudaSlots());
                    if (!gpuAccumActive) {
                        if (gpuAccum->reset(m.cols, m.rows) == 0)
                            gpuAccumActive = true;
                        else
                            useGpuAccum = false;
                    }
                    if (useGpuAccum) {
                        cv::Mat d64 = doubles(m);
                        if (!d64.isContinuous()) d64 = d64.clone();
                        if (gpuAccum->addFrameF64(d64.ptr<double>()) == 0) {
                            gpuOk = true;
                        } else {
                            useGpuAccum = false;
                            gpuAccumActive = false;
                            gpuAccum.reset();
                        }
                    }
                }
                if (gpuOk) {
                    ++avgCount;
                    f.elapsed = timer.elapsed();
                    continue;
                }
                // Mid-group GPU failure: release VRAM & slot first, then replay frames 0..fi-1 on CPU
                replayGroupOnCpuUpTo(fi);
            }
#endif
            if (sum.empty())
                sum = cv::Mat::zeros(m.size(), CV_64F);
            cv::accumulate(m, sum);
            ++avgCount;
            f.elapsed = timer.elapsed();
            continue;
        }
        case Combine::Sliding:
            m = sliding.pushFrame(m);
            break;
        case Combine::Recursive: {
#ifdef CT_CUDA_BATCH
            if (useGpuAccum && gpuAccum && p.backend == ProcessingBackend::PreferCuda) {
                bool gpuOk = false;
                {
                    sharedCudaSlots().acquire();
                    QSemaphoreReleaser slotRel(&sharedCudaSlots());
                    if (!gpuAccumActive) {
                        if (gpuAccum->reset(m.cols, m.rows) == 0)
                            gpuAccumActive = true;
                        else
                            useGpuAccum = false;
                    }
                    if (useGpuAccum) {
                        cv::Mat d64 = doubles(m);
                        if (!d64.isContinuous()) d64 = d64.clone();
                        cv::Mat out64(m.rows, m.cols, CV_64F);
                        const double dynRange = (m.type() == CV_8U) ? 255.0 : (m.type() == CV_16U ? 65535.0 : 1.0);
                        if (gpuAccum->pushRecursiveF64(d64.ptr<double>(), 0.25, true,
                                                       0.05 * dynRange, 3.0, out64.ptr<double>()) == 0) {
                            out64.convertTo(m, m.type());
                            f.backend = QStringLiteral("CUDA (TemporalRecursive)");
                            gpuOk = true;
                        } else {
                            useGpuAccum = false;
                            gpuAccumActive = false;
                            gpuAccum.reset();
                        }
                    }
                }
                if (gpuOk) break;
                replayGroupOnCpuUpTo(fi);
            }
#endif
            m = recursive.pushFrame(m);
            break;
        }
        case Combine::Register: {
            if (fixed.empty() && !p.fixedReferencePath.isEmpty()) {
                LoadedCtImage refImg;
                {
                    reads.acquire();
                    QSemaphoreReleaser release(&reads);
                    refImg = decodeImage(p.fixedReferencePath, p, 0);
                }
                Frame refFrame;
                refFrame.path = p.fixedReferencePath;
                refFrame.group = f.group;
                fixed = prepareCpu(refFrame, p, refImg, control);
                require(!refFrame.skipped && !fixed.empty(),
                        QStringLiteral("Fixed registration reference is out of ROI bounds or invalid"));
                if (fixed.type() != CV_8U && fixed.type() != CV_16U) {
                    double mn = 0.0, mx = 0.0;
                    finiteMinMax(fixed, mn, mx);
                    fixed = normalizeWithRange16(fixed, mn, mx);
                }
            }
            if (fixed.empty()) {
                fixed = m.clone();
                f.notes = QStringLiteral("Group fixed reference");
            } else {
                RegistrationOptions ropts;
                ropts.transform = RegistrationTransformKind(std::clamp(p.regTransform, 0, 3));
                ropts.metric = RegistrationMetricKind(std::clamp(p.regMetric, 0, 1));
                ropts.maxIterations = std::clamp(p.regMaxIterations, 10, 1000);
                ropts.pyramidLevels = std::clamp(p.regPyramidLevels, 1, 5);
                auto result = registerImagesItk(fixed, m, ropts, ctx);
                require(result.ok, result.errorMessage);
                f.notes = result.transformSummary.isEmpty() ? result.summary : result.transformSummary;
                if (p.regOutputMode == 0) {
                    m = result.alignedMat;
                } else {
                    const QImage cmpImg = buildRegistrationComparison(
                        fixed, result.alignedMat,
                        RegistrationComparisonKind(std::clamp(p.regOutputMode, 0, 3)));
                    require(!cmpImg.isNull(), QStringLiteral("Failed to build registration comparison image"));
                    if (p.regOutputMode == int(RegistrationComparisonKind::RedCyanOverlay)) {
                        QImage rgb = cmpImg.convertToFormat(QImage::Format_RGB888);
                        m = cv::Mat(rgb.height(), rgb.width(), CV_8UC3);
                        for (int yy = 0; yy < rgb.height(); ++yy)
                            std::memcpy(m.ptr<uchar>(yy), rgb.constScanLine(yy), static_cast<std::size_t>(rgb.width()) * 3);
                        f.isRgb24 = true;
                        f.g.type = Type::UInt8;
                        f.g.bits = 8;
                    } else {
                        QImage g8 = cmpImg.convertToFormat(QImage::Format_Grayscale8);
                        m = cv::Mat(g8.height(), g8.width(), CV_8UC1);
                        for (int yy = 0; yy < g8.height(); ++yy)
                            std::memcpy(m.ptr<uchar>(yy), g8.constScanLine(yy), static_cast<std::size_t>(g8.width()));
                        f.g.type = Type::UInt8;
                        f.g.bits = 8;
                    }
                }
                f.g.width = m.cols;
                f.g.height = m.rows;
                if (p.fixedReferencePath.isEmpty() && firstValid)
                    f.g.origin = firstValid->g.origin;
            }
            break;
        }
        case Combine::Stitch:
        case Combine::Hdr: {
            retained += static_cast<qint64>(m.total() * m.elemSize());
            require(retained < limit / 5, QStringLiteral("Stack exceeds memory budget"));
            stack.push_back(m);
            stackOrigIndices.push_back(fi);
            f.elapsed = timer.elapsed();
            continue;
        }
        default:
            break;
        }

        targetTypeForFrame(p, f);
        if (!handledByCuda)
            computeRangeCpu(f, m);

        if (keepInMemory) {
            f.residentMat = m.isContinuous() ? m : m.clone();
        } else if (writeCacheToDisk) {
            if (f.isRgb24 && m.type() == CV_8UC3) {
                cv::Mat cont = m.isContinuous() ? m : m.clone();
                f.cacheIsF32 = false;
                writes.acquire();
                QSemaphoreReleaser release(&writes);
                saveBytesAtomic(f.cache, QByteArray::fromRawData(reinterpret_cast<const char *>(cont.data),
                                                                 static_cast<qsizetype>(cont.total() * 3)));
            } else {
                const bool canUseF32 = (m.type() == CV_32F || m.type() == CV_16U || m.type() == CV_8U);
                cv::Mat cacheMat;
                if (canUseF32) {
                    if (m.type() == CV_32F)
                        cacheMat = m.isContinuous() ? m : m.clone();
                    else
                        m.convertTo(cacheMat, CV_32F);
                    f.cacheIsF32 = true;
                } else {
                    cacheMat = doubles(m);
                    if (!cacheMat.isContinuous())
                        cacheMat = cacheMat.clone();
                    f.cacheIsF32 = false;
                }
                const qsizetype elemBytes = f.cacheIsF32 ? 4 : 8;
                writes.acquire();
                QSemaphoreReleaser release(&writes);
                saveBytesAtomic(f.cache, QByteArray::fromRawData(reinterpret_cast<const char *>(cacheMat.data),
                                                                 static_cast<qsizetype>(cacheMat.total()) * elemBytes));
            }
        }
        f.elapsed = timer.elapsed();
    }

    // Finalize multi-frame reductions (Average / Stitch / Hdr) cleanly after skipping any OOB frames
    if (reduce) {
        if (!lastValid) {
            // Every frame in this group was skipped
            return;
        }
        cv::Mat reducedMat;
        if (p.combine == Combine::Average) {
            require(avgCount > 0, QStringLiteral("No valid frames to average"));
            bool doneOnGpu = false;
#ifdef CT_CUDA_BATCH
            if (useGpuAccum && gpuAccum && gpuAccumActive) {
                {
                    sharedCudaSlots().acquire();
                    QSemaphoreReleaser slotRel(&sharedCudaSlots());
                    cv::Mat avg64(lastValid->g.height, lastValid->g.width, CV_64F);
                    if (gpuAccum->finalizeAverageF64(avg64.ptr<double>()) == 0) {
                        avg64.convertTo(reducedMat, lastValidType);
                        lastValid->backend = QStringLiteral("CUDA (FrameAccumulator)");
                        doneOnGpu = true;
                    } else {
                        useGpuAccum = false;
                        gpuAccumActive = false;
                        gpuAccum.reset();
                    }
                }
                if (!doneOnGpu) {
                    replayGroupOnCpuUpTo(frames.size());
                }
            }
#endif
            if (!doneOnGpu) {
                require(!sum.empty() && avgCount > 0, QStringLiteral("No valid frames accumulated"));
                sum.convertTo(reducedMat, lastValidType, 1.0 / double(avgCount));
            }
        } else {
            require(stack.size() >= 2, QStringLiteral("At least 2 valid frames are required for Stitch/HDR"));
            if (stackNeedsGroupNorm) {
                double gMin = std::numeric_limits<double>::infinity();
                double gMax = -std::numeric_limits<double>::infinity();
                for (const auto &sm : stack) {
                    double mn = 0.0, mx = 0.0;
                    finiteMinMax(sm, mn, mx);
                    gMin = std::min(gMin, mn);
                    gMax = std::max(gMax, mx);
                }
                for (auto &sm : stack) {
                    if (sm.type() != CV_8U && sm.type() != CV_16U)
                        sm = normalizeWithRange16(sm, gMin, gMax);
                }
            }
            FilterExecutionResult result;
            if (p.combine == Combine::Stitch) {
                StitchOptions opts;
                opts.mode = StitchMode(std::clamp(p.stitchMode, 0, 4));
                opts.blendMode = StitchBlendMode(std::clamp(p.stitchBlendMode, 0, 1));
                opts.gridCols = std::max(1, p.columns);
                opts.overlapHintRatio = std::clamp(p.stitchOverlapRatio, 0.05, 0.80);
                opts.gainCompensation = p.stitchGainComp;
                opts.useManualStep = p.stitchUseManualStep;
                opts.manualStepX = p.stitchManualStepX;
                opts.manualStepY = p.stitchManualStepY;
                result = stitchImages(stack, opts, ctx);
            } else {
                HdrFusionOptions opts;
                opts.mode = HdrFusionMode(std::clamp(p.hdrMode, 0, 1));
                opts.toneCurve = HdrToneCurve(std::clamp(p.hdrToneCurve, 0, 3));
                opts.darkFloorNorm = std::clamp(p.hdrDarkFloor, 0.0, 0.5);
                opts.saturationCeilNorm = std::clamp(p.hdrSatCeil, 0.5, 1.0);
                opts.toneGamma = std::clamp(p.hdrToneGamma, 0.2, 4.0);
                if (!p.exposures.empty()) {
                    require(p.exposures.size() == frames.size() &&
                                std::all_of(p.exposures.begin(), p.exposures.end(),
                                            [](double v) { return std::isfinite(v) && v > 0.0; }),
                            QStringLiteral("Enter one positive exposure per frame"));
                    opts.exposureWeights.reserve(stackOrigIndices.size());
                    for (size_t origIdx : stackOrigIndices)
                        opts.exposureWeights.push_back(p.exposures[origIdx]);
                } else if (opts.mode == HdrFusionMode::IndustrialLinear16Bit) {
                    opts.exposureWeights.resize(stack.size());
                    for (size_t ei = 0; ei < stack.size(); ++ei)
                        opts.exposureWeights[ei] = std::pow(2.0, double(ei));
                    lastValid->notes = QStringLiteral("Auto geometric exposure weights (1, 2, 4...)");
                }
                result = fuseHdrImages(stack, opts, ctx);
            }
            require(result.ok, result.errorMessage);
            reducedMat = result.outputMat;
            lastValid->g.width = reducedMat.cols;
            lastValid->g.height = reducedMat.rows;
            lastValid->g.positioned = false;
            lastValid->g.type = reducedMat.type() == CV_8U ? Type::UInt8 : Type::UInt16;
            lastValid->g.bits = pixelInfo(lastValid->g.type).bytes * 8;
        }

        targetTypeForFrame(p, *lastValid);
        computeRangeCpu(*lastValid, reducedMat);
        if (keepInMemory) {
            lastValid->residentMat = reducedMat.isContinuous() ? reducedMat : reducedMat.clone();
        } else if (writeCacheToDisk) {
            const bool canUseF32 = (reducedMat.type() == CV_32F || reducedMat.type() == CV_16U || reducedMat.type() == CV_8U);
            cv::Mat cacheMat;
            if (canUseF32) {
                if (reducedMat.type() == CV_32F)
                    cacheMat = reducedMat.isContinuous() ? reducedMat : reducedMat.clone();
                else
                    reducedMat.convertTo(cacheMat, CV_32F);
                lastValid->cacheIsF32 = true;
            } else {
                cacheMat = doubles(reducedMat);
                if (!cacheMat.isContinuous())
                    cacheMat = cacheMat.clone();
                lastValid->cacheIsF32 = false;
            }
            const qsizetype elemBytes = lastValid->cacheIsF32 ? 4 : 8;
            writes.acquire();
            QSemaphoreReleaser release(&writes);
            saveBytesAtomic(lastValid->cache, QByteArray::fromRawData(reinterpret_cast<const char *>(cacheMat.data),
                                                                      static_cast<qsizetype>(cacheMat.total()) * elemBytes));
        }

        Frame kept = std::move(*lastValid);
        frames.clear();
        frames.push_back(std::move(kept));
    }
    if (p.combine == Combine::Volume) {
        frames.erase(std::remove_if(frames.begin(), frames.end(), [](const Frame &fr) { return fr.skipped; }),
                     frames.end());
        require(!frames.empty(), QStringLiteral("All volume slices were skipped"));
    }
    if (p.combine == Combine::Volume && !p.manualGeometry) {
        for (auto &f : frames)
            require(f.g.positioned, QStringLiteral("Provide explicit geometry for unpositioned slices"));
    }
    if (p.combine == Combine::Volume && frames.size() > 1 && !p.manualGeometry) {
        std::stable_sort(frames.begin(), frames.end(),
                         [](const auto &a, const auto &b) { return slicePosition(a) < slicePosition(b); });
        const double dz = slicePosition(frames[1]) - slicePosition(frames[0]);
        require(dz > 1.e-8, QStringLiteral("Duplicate slice positions"));
        for (size_t k = 1; k < frames.size(); ++k) {
            const double delta = slicePosition(frames[k]) - slicePosition(frames[k - 1]);
            require(std::abs(delta - dz) <= qMax(1.e-5, dz * 1.e-4), QStringLiteral("Missing or irregular slices"));
        }
        frames.front().g.spacing[2] = dz;
    }
}

} // namespace

// ============================================================================
// BatchProcessingPlan JSON Serialization
// ============================================================================

QJsonObject BatchProcessingPlan::toJson() const {
    QJsonObject labels, regions;
    for (auto i = groups.begin(); i != groups.end(); ++i)
        labels.insert(i.key(), i.value());
    for (auto i = groupRegions.begin(); i != groupRegions.end(); ++i)
        regions.insert(i.key(), rectJson(i.value()));
    QJsonArray weights;
    for (double d : exposures)
        weights.append(d);
    const auto effOob = effectiveOutOfBoundsMode();
    return {
        {QStringLiteral("version"), 2},
        {QStringLiteral("inputs"), QJsonArray::fromStringList(inputs)},
        {QStringLiteral("directory"), directory},
        {QStringLiteral("extension"), extension},
        {QStringLiteral("prefix"), prefix},
        {QStringLiteral("suffix"), suffix},
        {QStringLiteral("commonInputRoot"), commonInputRoot},
        {QStringLiteral("target"), target},
        {QStringLiteral("mapping"), int(mapping)},
        {QStringLiteral("backend"), int(backend)},
        {QStringLiteral("workers"), workers},
        {QStringLiteral("memoryBudgetPercent"), std::clamp(memoryBudgetPercent, 10, 90)},
        {QStringLiteral("quality"), quality},
        {QStringLiteral("groupSize"), groupSize},
        {QStringLiteral("groups"), labels},
        {QStringLiteral("groupPattern"), groupPattern},
        {QStringLiteral("groupRegions"), regions},
        {QStringLiteral("combine"), int(combine)},
        {QStringLiteral("split"), split},
        {QStringLiteral("firstZ"), firstZ},
        {QStringLiteral("lastZ"), lastZ},
        {QStringLiteral("low"), low},
        {QStringLiteral("high"), high},
        {QStringLiteral("roi"), rectJson(roi)},
        {QStringLiteral("clip"), effOob == OutOfBoundsMode::Clip},
        {QStringLiteral("outOfBounds"), int(effOob)},
        {QStringLiteral("base"), QJsonArray{proportionalBase.width(), proportionalBase.height()}},
        {QStringLiteral("cropLast"), cropLast},
        {QStringLiteral("bigEndian"), bigEndian},
        {QStringLiteral("manualGeometry"), manualGeometry},
        {QStringLiteral("forceRawInput"), forceRawInput},
        {QStringLiteral("createJobFolder"), createJobFolder},
        {QStringLiteral("preserveDirectoryStructure"), preserveDirectoryStructure},
        {QStringLiteral("addSequenceNumber"), addSequenceNumber},
        {QStringLiteral("deidentifyDicom"), deidentifyDicom},
        {QStringLiteral("strictCudaVerify"), strictCudaVerify},
        {QStringLiteral("verifyPixels"), verifyPixels},
        {QStringLiteral("spacing"), QJsonArray{spacing[0], spacing[1], spacing[2]}},
        {QStringLiteral("raw"), QJsonArray{raw.width, raw.height, int(raw.pixelType), raw.bigEndian, raw.headerBytes}},
        {QStringLiteral("exposures"), weights},
        {QStringLiteral("stitchMode"), stitchMode},
        {QStringLiteral("columns"), columns},
        {QStringLiteral("window"), window},
        {QStringLiteral("fixedReferencePath"), fixedReferencePath},
        {QStringLiteral("regTransform"), regTransform},
        {QStringLiteral("regMetric"), regMetric},
        {QStringLiteral("regMaxIterations"), regMaxIterations},
        {QStringLiteral("regPyramidLevels"), regPyramidLevels},
        {QStringLiteral("regOutputMode"), regOutputMode},
        {QStringLiteral("stitchBlendMode"), stitchBlendMode},
        {QStringLiteral("stitchOverlapRatio"), stitchOverlapRatio},
        {QStringLiteral("stitchGainComp"), stitchGainComp},
        {QStringLiteral("stitchUseManualStep"), stitchUseManualStep},
        {QStringLiteral("stitchManualStepX"), stitchManualStepX},
        {QStringLiteral("stitchManualStepY"), stitchManualStepY},
        {QStringLiteral("hdrMode"), hdrMode},
        {QStringLiteral("hdrToneCurve"), hdrToneCurve},
        {QStringLiteral("hdrDarkFloor"), hdrDarkFloor},
        {QStringLiteral("hdrSatCeil"), hdrSatCeil},
        {QStringLiteral("hdrToneGamma"), hdrToneGamma},
        {QStringLiteral("recipe"), ProcessingPresetStore::recipeToJson(recipe)}
    };
}

BatchProcessingPlan BatchProcessingPlan::fromJson(const QJsonObject &o) {
    BatchProcessingPlan p;
    for (const auto &v : o[QStringLiteral("inputs")].toArray())
        p.inputs << v.toString();
    p.directory = o[QStringLiteral("directory")].toString();
    p.extension = o[QStringLiteral("extension")].toString(QStringLiteral("tif"));
    p.prefix = o[QStringLiteral("prefix")].toString();
    p.suffix = o[QStringLiteral("suffix")].toString();
    p.commonInputRoot = o[QStringLiteral("commonInputRoot")].toString();
    p.target = o[QStringLiteral("target")].toInt(-1);
    p.mapping = Mapping(o[QStringLiteral("mapping")].toInt());
    p.backend = ProcessingBackend(o[QStringLiteral("backend")].toInt());
    p.workers = o[QStringLiteral("workers")].toInt();
    p.memoryBudgetPercent = std::clamp(o[QStringLiteral("memoryBudgetPercent")].toInt(75), 10, 90);
    p.quality = o[QStringLiteral("quality")].toInt(95);
    p.groupSize = o[QStringLiteral("groupSize")].toInt();
    p.combine = Combine(o[QStringLiteral("combine")].toInt());
    p.split = o[QStringLiteral("split")].toBool();
    p.firstZ = o[QStringLiteral("firstZ")].toInt();
    p.lastZ = o[QStringLiteral("lastZ")].toInt(-1);
    p.low = o[QStringLiteral("low")].toDouble();
    p.high = o[QStringLiteral("high")].toDouble(65535);
    p.roi = rectFromJson(o[QStringLiteral("roi")].toArray());
    p.clip = o[QStringLiteral("clip")].toBool();
    if (o.contains(QStringLiteral("outOfBounds"))) {
        p.outOfBounds = OutOfBoundsMode(o[QStringLiteral("outOfBounds")].toInt(0));
        p.clip = (p.outOfBounds == OutOfBoundsMode::Clip);
    } else if (p.clip) {
        p.outOfBounds = OutOfBoundsMode::Clip;
    }
    p.cropLast = o[QStringLiteral("cropLast")].toBool();
    p.bigEndian = o[QStringLiteral("bigEndian")].toBool();
    p.manualGeometry = o[QStringLiteral("manualGeometry")].toBool();
    p.forceRawInput = o[QStringLiteral("forceRawInput")].toBool(false);
    p.createJobFolder = o[QStringLiteral("createJobFolder")].toBool(true);
    p.preserveDirectoryStructure = o[QStringLiteral("preserveDirectoryStructure")].toBool(false);
    p.addSequenceNumber = o[QStringLiteral("addSequenceNumber")].toBool(false);
    p.deidentifyDicom = o[QStringLiteral("deidentifyDicom")].toBool(false);
    p.strictCudaVerify = o[QStringLiteral("strictCudaVerify")].toBool(false);
    p.verifyPixels = o[QStringLiteral("verifyPixels")].toBool(false);
    auto b = o[QStringLiteral("base")].toArray();
    p.proportionalBase = {b.at(0).toInt(), b.at(1).toInt()};
    auto sp = o[QStringLiteral("spacing")].toArray();
    for (int i = 0; i < 3; ++i)
        p.spacing[i] = sp.at(i).toDouble(1);
    auto r = o[QStringLiteral("raw")].toArray();
    p.raw = {r.at(0).toInt(), r.at(1).toInt(), Type(r.at(2).toInt()), r.at(3).toBool(), r.at(4).toInt()};
    p.groupPattern = o[QStringLiteral("groupPattern")].toString();
    auto names = o[QStringLiteral("groups")].toObject();
    auto regions = o[QStringLiteral("groupRegions")].toObject();
    for (auto i = names.begin(); i != names.end(); ++i)
        p.groups[i.key()] = i.value().toString();
    for (auto i = regions.begin(); i != regions.end(); ++i)
        p.groupRegions[i.key()] = rectFromJson(i.value().toArray());
    for (const auto &v : o[QStringLiteral("exposures")].toArray())
        p.exposures.push_back(v.toDouble());
    p.stitchMode = o[QStringLiteral("stitchMode")].toInt();
    p.columns = o[QStringLiteral("columns")].toInt(2);
    p.window = o[QStringLiteral("window")].toInt(4);
    p.fixedReferencePath = o[QStringLiteral("fixedReferencePath")].toString();
    p.regTransform = o[QStringLiteral("regTransform")].toInt(1);
    p.regMetric = o[QStringLiteral("regMetric")].toInt(0);
    p.regMaxIterations = o[QStringLiteral("regMaxIterations")].toInt(120);
    p.regPyramidLevels = o[QStringLiteral("regPyramidLevels")].toInt(3);
    p.regOutputMode = o[QStringLiteral("regOutputMode")].toInt(0);
    p.stitchBlendMode = o[QStringLiteral("stitchBlendMode")].toInt(1);
    p.stitchOverlapRatio = o[QStringLiteral("stitchOverlapRatio")].toDouble(0.25);
    p.stitchGainComp = o[QStringLiteral("stitchGainComp")].toBool(true);
    p.stitchUseManualStep = o[QStringLiteral("stitchUseManualStep")].toBool(false);
    p.stitchManualStepX = o[QStringLiteral("stitchManualStepX")].toInt(0);
    p.stitchManualStepY = o[QStringLiteral("stitchManualStepY")].toInt(0);
    p.hdrMode = o[QStringLiteral("hdrMode")].toInt(0);
    p.hdrToneCurve = o[QStringLiteral("hdrToneCurve")].toInt(1);
    p.hdrDarkFloor = o[QStringLiteral("hdrDarkFloor")].toDouble(0.02);
    p.hdrSatCeil = o[QStringLiteral("hdrSatCeil")].toDouble(0.96);
    p.hdrToneGamma = o[QStringLiteral("hdrToneGamma")].toDouble(1.0);
    if (o.contains(QStringLiteral("recipe")) && !o[QStringLiteral("recipe")].isNull()) {
        require(o[QStringLiteral("recipe")].isObject(), QStringLiteral("Invalid recipe"));
        const auto original = o[QStringLiteral("recipe")].toObject();
        if (!original[QStringLiteral("steps")].toArray().isEmpty() &&
            !ProcessingPresetStore::recipeFromJson(original, &p.recipe))
            throw QStringLiteral("Invalid recipe");
        p.recipe.id = original[QStringLiteral("id")].toString();
        p.recipe.name = original[QStringLiteral("name")].toString();
        p.recipe.description = original[QStringLiteral("description")].toString();
    }
    return p;
}

// ============================================================================
// BatchProcessingEngine Public API
// ============================================================================

bool BatchProcessingEngine::isCustomRawPath(const QString &path, const BatchProcessingPlan &plan) {
    return plan.forceRawInput || isRawBinaryPath(path);
}

CudaDeviceSummary BatchProcessingEngine::queryCudaDevice() {
    CudaDeviceSummary out;
#ifdef CT_CUDA_BATCH
    cuda::DeviceInfo info{};
    if (cuda::queryDeviceInfo(&info) && info.available) {
        out.available = true;
        out.name = QString::fromUtf8(info.name);
        out.totalVramBytes = info.totalVramBytes;
        out.freeVramBytes = info.freeVramBytes;
        out.budgetVramBytes = info.budgetVramBytes;
        out.computeMajor = info.computeMajor;
        out.computeMinor = info.computeMinor;
    }
#endif
    return out;
}

BatchJobReport BatchProcessingEngine::run(const BatchProcessingPlan &p, BatchControl &control) {
    BatchJobReport report;
    QElapsedTimer clock;
    clock.start();
    std::vector<Unit> units;
    control.skipped = 0;
    control.bytesProcessed = 0;

    try {
        require(!p.inputs.isEmpty() && !p.directory.isEmpty(),
                QStringLiteral("Select inputs and an output directory"));
        require(p.target >= -1 && p.target <= 8 && unsigned(p.raw.pixelType) <= 8 &&
                    unsigned(p.mapping) <= 3 && unsigned(p.combine) <= 7 &&
                    unsigned(p.effectiveOutOfBoundsMode()) <= 2 && p.groupSize >= 0 &&
                    p.firstZ >= 0 && p.window > 0 && p.window <= 256 && p.stitchMode >= 0 &&
                    p.stitchMode <= 4 && p.columns > 0 &&
                    p.memoryBudgetPercent >= 10 && p.memoryBudgetPercent <= 90,
                QStringLiteral("Invalid plan parameters"));
        require(ImageCodecRegistry::extensions().contains(p.extension),
                QStringLiteral("Unsupported extension"));
        require(!p.prefix.contains(QRegularExpression(R"([\\/:*?"<>|])")) &&
                    !p.suffix.contains(QRegularExpression(R"([\\/:*?"<>|])")),
                QStringLiteral("Invalid file name"));
        require(p.mapping != Mapping::Custom || (p.low < p.high && std::isfinite(p.high - p.low)),
                QStringLiteral("Invalid mapping interval"));

        QDir dir(p.directory);
        const QStringList protectedDirs = {
            QDir::cleanPath(QStringLiteral("F:/CT/电路板-2/DCIM")).toCaseFolded(),
            QDir::cleanPath(QStringLiteral("F:/CT/elcb/Projection Data")).toCaseFolded(),
            QDir::cleanPath(QStringLiteral("F:/CT/切割件铝/Projection Data")).toCaseFolded()
        };
        auto checkNotProtected = [&](const QString &candidateFolded) {
            for (const auto &prot : protectedDirs) {
                require(candidateFolded != prot && !candidateFolded.startsWith(prot + QLatin1Char('/')),
                        QStringLiteral("Read-only source directory"));
            }
        };
        checkNotProtected(QDir::cleanPath(dir.absolutePath()).toCaseFolded());
        require(dir.mkpath(QStringLiteral(".")), QStringLiteral("Cannot create output directory"));
        const QString destCanonical = dir.canonicalPath().toCaseFolded();
        require(!destCanonical.isEmpty(), QStringLiteral("Invalid destination"));
        checkNotProtected(destCanonical);

        for (const auto &path : p.inputs) {
            const QString srcDir = QFileInfo(path).canonicalPath().toCaseFolded();
            if (!srcDir.isEmpty())
                require(srcDir != destCanonical, QStringLiteral("Choose a separate results directory"));
        }

        // Create readable job folder (or use direct output directory)
        if (p.createJobFolder) {
            report.folder = createReadableJobFolder(dir);
        } else {
            report.folder = dir.canonicalPath();
        }
        QDir jobDir(report.folder);

        if (!p.recoverFrom.isEmpty()) {
            QFile saved(QDir(p.recoverFrom).filePath(QStringLiteral("plan.json")));
            require(saved.open(QIODevice::ReadOnly) &&
                        QJsonDocument::fromJson(saved.readAll()).object() == p.toJson(),
                    QStringLiteral("Previous job has a different plan"));
        }
        saveBytesAtomic(jobDir.filePath(QStringLiteral("plan.json")), QJsonDocument(p.toJson()).toJson());

        QCollator collator;
        collator.setNumericMode(true);
        collator.setCaseSensitivity(Qt::CaseInsensitive);
        QStringList paths = p.retryOnlyInputs.isEmpty() ? p.inputs : p.retryOnlyInputs;
        paths.removeDuplicates();
        std::stable_sort(paths.begin(), paths.end(),
                         [&](const QString &a, const QString &b) { return collator.compare(a, b) < 0; });

        const QString rootDir = p.commonInputRoot.isEmpty()
                                    ? computeCommonRoot(paths)
                                    : QDir::cleanPath(p.commonInputRoot);
        const qint64 mem = memoryBudgetBytes(p.memoryBudgetPercent);
        const int idealThreads = qMax(1, QThread::idealThreadCount());
        const int defaultThreads = qMax(1, idealThreads - 2);
        int threads = p.workers > 0 ? qBound(1, p.workers, idealThreads) : defaultThreads;
        if (p.combine != Combine::Separate && p.combine != Combine::Volume)
            threads = qMin(threads, 4);
        threads = qMin(threads, int(qMax<qint64>(1, mem / (256LL << 20))));

        QHash<QString, int> index;
        int number = 0;
        control.stage = 1;
        control.completed = 0;
        control.total = int(paths.size());
        const bool inspect = p.split || p.combine == Combine::Volume || p.firstZ > 0 || p.lastZ >= 0;
        QRegularExpression rule(p.groupPattern);
        require(rule.isValid(), QStringLiteral("Invalid group pattern"));

        qint64 estimate = 0;
        qint64 firstPlaneBytes = 0;
        Type firstSourceType = Type::UInt16;
        bool hasFirstSource = false;

        // Temporary workspace for .cache files (only created/populated if two-stage cache is truly needed)
        std::unique_ptr<QTemporaryDir> cacheDir;

        for (const auto &path : paths) {
            check(control);
            try {
                int count = 1;
                QString series;
                if (inspect || !hasFirstSource ||
                    (p.combine != Combine::Separate && p.groupSize == 0 && !p.groups.contains(path))) {
                    auto first = decodeImage(path, p, 0);
                    if (!hasFirstSource) {
                        hasFirstSource = true;
                        firstSourceType = first.native->type;
                        const qint64 pixels = static_cast<qint64>(first.native->width) * first.native->height;
                        firstPlaneBytes = pixels * 4;
                        threads = qMin(threads, int(qMax<qint64>(1, mem / qMax<qint64>(1, 40 * pixels))));
                    }
                    count = first.sliceCount;
                    series = first.native->series;
                    require(p.firstZ < count && (p.lastZ < 0 || (p.lastZ >= p.firstZ && p.lastZ < count)),
                            QStringLiteral("Invalid Z interval"));
                }
                const int endZ = (p.lastZ < 0 ? count - 1 : p.lastZ);
                for (int z = p.firstZ; z <= endZ; ++z) {
                    QString group = p.groups.value(path);
                    if (group.isEmpty() && !p.groupPattern.isEmpty()) {
                        auto match = rule.match(QFileInfo(path).completeBaseName());
                        require(match.hasMatch(), QStringLiteral("Filename does not match grouping rule"));
                        group = match.captured(rule.captureCount() ? 1 : 0);
                    }
                    if (group.isEmpty()) {
                        group = p.groupSize         ? QString::number(number / p.groupSize)
                                : !series.isEmpty() ? series
                                                    : QFileInfo(path).absolutePath();
                    }
                    const QString key =
                        (p.combine == Combine::Separate ||
                         (p.combine == Combine::Register && !p.fixedReferencePath.isEmpty()))
                            ? QString::number(number)
                            : group;
                    if (!index.contains(key)) {
                        index.insert(key, int(units.size()));
                        units.emplace_back();
                    }
                    Frame f;
                    f.group = group;
                    f.path = path;
                    f.z = z;
                    f.sliceCount = count;
                    f.ordinal = number++;
                    units[index.value(key)].frames.push_back(std::move(f));
                }
                const int planes = endZ - p.firstZ + 1;
                const qint64 cropped =
                    p.roi.isValid() && p.proportionalBase.isEmpty() && p.groupRegions.isEmpty()
                        ? qMin(firstPlaneBytes, static_cast<qint64>(p.roi.width()) * p.roi.height() * 4)
                        : firstPlaneBytes;
                estimate += planes * cropped;
            } catch (...) {
                Unit u;
                Frame f;
                f.path = path;
                u.frames.push_back(std::move(f));
                u.error = reason();
                units.push_back(std::move(u));
            }
            ++control.completed;
        }

        // Assign clean, collision-free relative output paths (no 000001/ per-file folders!)
        QSet<QString> usedRelPaths;
        int seqCounter = 1;
        for (size_t ui = 0; ui < units.size(); ++ui) {
            auto &u = units[ui];
            if (!u.error.isEmpty() || u.frames.empty())
                continue;
            const bool volume = (p.combine == Combine::Volume);
            const bool reduce = (p.combine == Combine::Average || p.combine == Combine::Hdr || p.combine == Combine::Stitch);
            auto makeRelPath = [&](const Frame &f, int seqNum) -> QString {
                QFileInfo fi(f.path);
                QString subDir;
                if (p.preserveDirectoryStructure && !rootDir.isEmpty()) {
                    const QString relDir = QDir::cleanPath(QDir(rootDir).relativeFilePath(fi.absolutePath()));
                    if (!relDir.isEmpty() && relDir != QStringLiteral(".") &&
                        !QFileInfo(relDir).isAbsolute() &&
                        !relDir.contains(QLatin1Char(':')) &&
                        !relDir.startsWith(QLatin1Char('/')) &&
                        !relDir.startsWith(QLatin1Char('\\')) &&
                        !relDir.startsWith(QStringLiteral("..")))
                        subDir = relDir + QLatin1Char('/');
                }
                const QString numPrefix = p.addSequenceNumber
                                              ? QStringLiteral("%1_").arg(seqNum, 6, 10, QLatin1Char('0'))
                                              : QString();
                const QString zSuffix = (!volume && (f.sliceCount > 1 || p.split || p.firstZ > 0 || p.lastZ >= 0))
                                            ? QStringLiteral("_z%1").arg(f.z, 4, 10, QLatin1Char('0'))
                                            : QString();
                QString baseName = p.prefix + numPrefix + fi.completeBaseName() + zSuffix + p.suffix;
                QString candidate = subDir + baseName + QLatin1Char('.') + p.extension;
                int collisionIdx = seqNum;
                while (usedRelPaths.contains(candidate.toCaseFolded())) {
                    candidate = subDir + p.prefix + fi.completeBaseName() + zSuffix +
                                QStringLiteral("_%1").arg(collisionIdx++, 6, 10, QLatin1Char('0')) +
                                p.suffix + QLatin1Char('.') + p.extension;
                }
                usedRelPaths.insert(candidate.toCaseFolded());
                return candidate;
            };
            if (volume) {
                const QString volRel = makeRelPath(u.frames.front(), seqCounter++);
                for (auto &f : u.frames)
                    f.relOutput = volRel;
            } else if (reduce) {
                const QString redRel = makeRelPath(u.frames.back(), seqCounter++);
                for (auto &f : u.frames)
                    f.relOutput = redRel;
            } else {
                for (auto &f : u.frames)
                    f.relOutput = makeRelPath(f, seqCounter++);
            }
        }

        // If writing directly into p.directory without a job folder, verify no filename conflicts exist
        if (!p.createJobFolder) {
            for (const auto &u : units) {
                for (const auto &f : u.frames) {
                    if (!f.relOutput.isEmpty()) {
                        const QString targetPath = safeJobOutputPath(jobDir, f.relOutput);
                        require(!QFileInfo::exists(targetPath),
                                QStringLiteral("Output file already exists (refusing to overwrite): ") + f.relOutput);
                    }
                }
            }
        }

        // Determine execution strategy:
        // 1) Single-stage zero-cache fast path (no shared range needed, Combine::Separate)
        // 2) Two-stage in-memory resident path (fits <= 75% of RAM budget -> 1 read, 0 .cache disk I/O!)
        // 3) Two-stage range-only no-cache path (exceeds RAM budget, NO enabled steps -> zero .cache)
        // 4) Two-stage disk-cached path (exceeds RAM budget + enabled steps, OR Volume/multi-frame combine)
        const bool hasEnabledSteps = std::any_of(p.recipe.steps.begin(), p.recipe.steps.end(),
                                                 [](const auto &s) { return s.enabled; });
        const bool hasRgbDisplayMapStep = std::any_of(p.recipe.steps.begin(), p.recipe.steps.end(), [](const auto &s) {
            if (!s.enabled || s.algorithmId != QStringLiteral("display.map")) return false;
            const QString lut = s.params.value(QStringLiteral("pseudocolor"), QStringLiteral("none")).toString().trimmed().toLower();
            return !lut.isEmpty() && lut != QStringLiteral("none") && lut != QStringLiteral("grayscale");
        });
        const bool guaranteedHomogeneous = [&]() {
            if (p.forceRawInput) return true;
            if (paths.isEmpty()) return false;
            const QString ext0 = QFileInfo(paths.first()).suffix().toLower();
            const bool fixed8Bit = (ext0 == QStringLiteral("bmp") || ext0 == QStringLiteral("jpg") ||
                                    ext0 == QStringLiteral("jpeg") || ext0 == QStringLiteral("webp") ||
                                    ext0 == QStringLiteral("pgm"));
            if (!fixed8Bit) return false;
            return std::all_of(paths.cbegin(), paths.cend(), [&](const QString &s) {
                return QFileInfo(s).suffix().toLower() == ext0;
            });
        }();
        const bool mightMap =
            !hasRgbDisplayMapStep && p.mapping == Mapping::Batch && p.target != -1 &&
            Type(p.target) != Type::Float32 &&
            (hasEnabledSteps || !hasFirstSource ||
             willApplyBitDepthMapping(p, firstSourceType, Type(p.target)) ||
             (!guaranteedHomogeneous && units.size() > 1));

        const bool singleStageFastPath = (p.combine == Combine::Separate) && !mightMap;
        const bool canKeepTwoStageInRam =
            !singleStageFastPath &&
            (p.combine == Combine::Separate || p.combine == Combine::Volume) &&
            estimate > 0 &&
            (hasEnabledSteps ? (estimate * 2 <= (mem * 3) / 4) : (estimate <= (mem * 3) / 4));
        const bool twoStageNoCachePath =
            (p.combine == Combine::Separate) && mightMap && !hasEnabledSteps && !canKeepTwoStageInRam;
        const bool needDiskCache = !singleStageFastPath && !canKeepTwoStageInRam && !twoStageNoCachePath;

        const qint64 diskEstimate = needDiskCache ? estimate * 3 : estimate;
        const auto space = QStorageInfo(report.folder).bytesAvailable();
        require(space < 0 || space > diskEstimate, QStringLiteral("Insufficient disk space"));

        // Dynamically partition OpenCV internal threads across active workers so small batches
        // saturate available cores while large batches avoid outer * inner oversubscription.
        const int actualWorkers = qMax(1, qMin(int(units.size()), threads));
        const int cvThreadsPerWorker = qMax(1, threads / actualWorkers);
        ScopedOpenCvThreads cvGuard(actualWorkers > 1 ? cvThreadsPerWorker : threads);

        // Adaptive HDD vs SSD storage scheduling:
        // - HDD source: 1 sequential prefetch thread into bounded RAM queue (mem * 50%, no hard 8 GiB cap)
        // - SSD source: up to 12 concurrent reads (qBound(4, threads, 12))
        // - SSD dest:   up to 12 concurrent writes (qBound(4, threads, 12))
        // - HDD dest:   2 concurrent writes (1 if same physical HDD as source)
        const StorageKind srcKind = paths.isEmpty() ? StorageKind::Unknown : detectStorageKind(paths.first());
        const StorageKind dstKind = detectStorageKind(report.folder);
        const bool samePhysicalHdd =
            srcKind == StorageKind::Hdd && dstKind == StorageKind::Hdd &&
            !paths.isEmpty() && volumeKeyForPath(paths.first()) == volumeKeyForPath(report.folder);
        const int readSlots = srcKind == StorageKind::Ssd ? qBound(4, threads, 12)
                              : srcKind == StorageKind::Hdd ? 1
                                                            : qBound(2, threads, 4);
        const int writeSlots = dstKind == StorageKind::Ssd ? qBound(4, threads, 12)
                               : dstKind == StorageKind::Hdd ? (samePhysicalHdd ? 1 : 2)
                                                             : qBound(2, threads, 4);
        const qint64 prefetchBudgetBytes = qMax<qint64>(64LL << 20, mem / 2);
        QSemaphore reads(readSlots), writes(writeSlots);
        const auto studyUid = ImageCodecRegistry::uid();
        QHash<QString, QString> seriesMap;
        for (const auto &u : units) {
            if (!u.frames.empty() && !seriesMap.contains(u.frames.front().group))
                seriesMap.insert(u.frames.front().group, ImageCodecRegistry::uid());
        }

        auto runUnitsWithOptionalHddPrefetch = [&](auto &&workFn) {
            const bool useHddPrefetch =
                (srcKind == StorageKind::Hdd) && (units.size() > 1) && (p.combine == Combine::Separate);
            if (!useHddPrefetch) {
                runParallel(int(units.size()), threads, control, [&](int i) { workFn(i, nullptr); });
                return;
            }
            control.total = int(units.size());
            control.completed = 0;
            QStringList unitPaths;
            unitPaths.reserve(int(units.size()));
            std::vector<bool> unitErrs;
            unitErrs.reserve(units.size());
            for (const auto &u : units) {
                unitPaths.append(u.frames.empty() ? QString() : u.frames.front().path);
                unitErrs.push_back(!u.error.isEmpty());
            }
            BoundedFilePrefetcher prefetcher(unitPaths, unitErrs, p, control, prefetchBudgetBytes);
            const int nWorkers = qMax(1, qMin(int(units.size()), threads));
            std::vector<std::jthread> workers;
            workers.reserve(static_cast<std::size_t>(nWorkers));
            for (int wi = 0; wi < nWorkers; ++wi) {
                workers.emplace_back([&] {
                    BoundedFilePrefetcher::Item item;
                    while (!control.cancel && prefetcher.pop(&item)) {
                        while (control.pause && !control.cancel)
                            QThread::msleep(30);
                        if (control.cancel)
                            return;
                        const QByteArray *memPtr = item.bytes.isEmpty() ? nullptr : &item.bytes;
                        workFn(item.unitIndex, memPtr);
                        item.bytes.clear();
                        ++control.completed;
                    }
                });
            }
        };

        if (singleStageFastPath) {
            // =================================================================
            // FAST PATH 1: Single-stage streaming (zero intermediate disk cache)
            // =================================================================
            control.stage = 2;
            runUnitsWithOptionalHddPrefetch([&](int i, const QByteArray *prefetchedBytes) {
                auto &u = units[i];
                if (!u.error.isEmpty())
                    return;
                try {
                    auto &f = u.frames.front();
                    check(control);
                    QElapsedTimer timer;
                    timer.start();
                    const QRect partialRoi = safePartialDecodeRoi(f, p);
                    bool roiAlreadyApplied = false;
                    LoadedCtImage img;
                    if (prefetchedBytes) {
                        img = decodeImageForBatch(f.path, p, f.z, partialRoi, prefetchedBytes, &roiAlreadyApplied);
                    } else {
                        reads.acquire();
                        QSemaphoreReleaser release(&reads);
                        img = decodeImageForBatch(f.path, p, f.z, partialRoi, nullptr, &roiAlreadyApplied);
                    }
                    require(img.sliceCount <= 1 || p.split || p.lastZ >= 0 || p.firstZ > 0,
                            QStringLiteral("Multi-slice source: select Read all slices or a Z range"));
                    require(static_cast<qint64>(img.native->width) * img.native->height * 24 < mem / threads,
                            QStringLiteral("Frame exceeds worker memory budget"));

                    QByteArray encodedBytes;
                    bool handledDirectly = false;
                    if (!hasEnabledSteps && p.backend != ProcessingBackend::PreferCuda) {
                        handledDirectly = tryDirectNativeConvert(
                            f, p, img, roiAlreadyApplied, partialRoi, &encodedBytes);
                    }
                    bool handledByCuda = false;
#ifdef CT_CUDA_BATCH
                    if (!handledDirectly && p.backend != ProcessingBackend::Cpu) {
                        handledByCuda = tryProcessFrameCuda(f, p, img, true, 0.0, 0.0, &encodedBytes, nullptr,
                                                            control, roiAlreadyApplied, partialRoi);
                    }
#endif
                    if (!handledDirectly && !handledByCuda) {
                        cv::Mat m = prepareCpu(f, p, img, control, roiAlreadyApplied, partialRoi);
                        if (f.skipped) {
                            ++control.skipped;
                            u.details.append(buildFrameDetailJson(f, {}, timer.elapsed()));
                            return;
                        }
                        computeRangeCpu(f, m);
                        encodedBytes = convertCpu(f, p, m, f.g.low, f.g.high);
                    } else if (f.skipped) {
                        ++control.skipped;
                        u.details.append(buildFrameDetailJson(f, {}, timer.elapsed()));
                        return;
                    }
                    if (p.manualGeometry && f.z == 0 && p.inputs.size() > 1)
                        f.g.shift(0, 0, f.ordinal);

                    EncodedImage a;
                    a.geometry = f.g;
                    a.bytes = std::move(encodedBytes);
                    a.depth = 1;
                    a.quality = p.quality;
                    a.bigEndian = p.bigEndian;
                    a.deidentify = p.deidentifyDicom;
                    a.hasWindowPreset = img.hasWindowPreset && !f.mapped;
                    a.windowCenter = img.windowCenter;
                    a.windowWidth = img.windowWidth;
                    a.studyUid = studyUid;
                    a.seriesUid = std::as_const(seriesMap).value(f.group);
                    a.instance = i + 1;

                    const QString finalPath = safeJobOutputPath(jobDir, f.relOutput);
                    QString recovered;
                    if (!p.recoverFrom.isEmpty() && !f.isRgb24) {
                        const QString prior = QDir(p.recoverFrom).filePath(f.relOutput);
                        if (tryRecoverFile(prior, finalPath, a, p, control, writes))
                            recovered = prior;
                    }
                    if (recovered.isEmpty()) {
                        writeEncodedAtomically(finalPath, a, f.isRgb24, p, control, writes, nullptr);
                    }
                    control.bytesProcessed += a.bytes.size();
                    u.writtenCount = 1;
                    u.details.append(buildFrameDetailJson(f, recovered, timer.elapsed()));
                } catch (...) {
                    u.error = reason();
                }
            });
            check(control);
            control.stage = 3;
        } else {
            // =================================================================
            // PATH 2 & 3: Two-stage (in-memory resident / no-cache / disk-cached)
            // =================================================================
            if (needDiskCache) {
                cacheDir = std::make_unique<QTemporaryDir>(jobDir.filePath(QStringLiteral(".cache-XXXXXX")));
                require(cacheDir->isValid(), QStringLiteral("Cannot create workspace"));
                for (auto &u : units) {
                    for (auto &f : u.frames)
                        f.cache = cacheDir->filePath(QString::number(f.ordinal));
                }
            }

            control.stage = 2;
            runUnitsWithOptionalHddPrefetch([&](int i, const QByteArray *prefetchedBytes) {
                auto &u = units[i];
                if (!u.error.isEmpty())
                    return;
                try {
                    processUnitTwoStage(u, p, control, reads, writes, mem / threads,
                                        needDiskCache, canKeepTwoStageInRam, prefetchedBytes);
                } catch (...) {
                    u.error = reason();
                }
            });
            check(control);

            double sharedLow = 0.0, sharedHigh = 0.0;
            bool anyFinite = false;
            for (const auto &u : units) {
                if (!u.error.isEmpty())
                    continue;
                for (const auto &f : u.frames) {
                    if (!f.skipped && f.g.finite) {
                        sharedLow = anyFinite ? qMin(sharedLow, f.g.low) : f.g.low;
                        sharedHigh = anyFinite ? qMax(sharedHigh, f.g.high) : f.g.high;
                        anyFinite = true;
                    }
                }
            }

            if (p.combine == Combine::Volume &&
                std::any_of(units.cbegin(), units.cend(), [](const Unit &u) { return !u.error.isEmpty(); }))
                throw QStringLiteral("Cannot safely merge an incomplete volume");

            control.stage = 3;
            runParallel(int(units.size()), threads, control, [&](int i) {
                auto &u = units[i];
                if (!u.error.isEmpty())
                    return;
                try {
                    int part = 0;
                    EncodedImage a;
                    a.studyUid = studyUid;
                    a.seriesUid = std::as_const(seriesMap).value(u.frames.front().group);
                    a.bigEndian = p.bigEndian;
                    a.quality = p.quality;
                    a.deidentify = p.deidentifyDicom;
                    const bool volume = (p.combine == Combine::Volume);

                    for (auto &f : u.frames) {
                        check(control);
                        if (f.skipped) {
                            u.details.append(buildFrameDetailJson(f, {}, f.elapsed));
                            continue;
                        }
                        QElapsedTimer timer;
                        timer.start();
                        QByteArray bytes;

                        if (canKeepTwoStageInRam && !f.residentMat.empty()) {
                            // Zero-re-read, zero-re-decode conversion directly from RAM residentMat
                            bool handledByCuda = false;
#ifdef CT_CUDA_BATCH
                            if (p.backend != ProcessingBackend::Cpu) {
                                handledByCuda = tryMapResidentMatCuda(
                                    f, p, f.residentMat, sharedLow, sharedHigh, &bytes, control);
                            }
#endif
                            if (!handledByCuda) {
                                bytes = convertCpu(f, p, f.residentMat, sharedLow, sharedHigh);
                            }
                            f.residentMat.release();
                        } else if (twoStageNoCachePath) {
                            // Re-decode directly and convert with sharedLow/sharedHigh (CUDA or CPU)
                            const QRect partialRoi = safePartialDecodeRoi(f, p);
                            bool roiAlreadyApplied = false;
                            LoadedCtImage img;
                            {
                                reads.acquire();
                                QSemaphoreReleaser release(&reads);
                                img = decodeImageForBatch(f.path, p, f.z, partialRoi, nullptr, &roiAlreadyApplied);
                            }
                            bool handledByCuda = false;
#ifdef CT_CUDA_BATCH
                            if (p.backend != ProcessingBackend::Cpu) {
                                handledByCuda = tryProcessFrameCuda(
                                    f, p, img, true, sharedLow, sharedHigh, &bytes, nullptr,
                                    control, roiAlreadyApplied, partialRoi);
                            }
#endif
                            if (!handledByCuda) {
                                cv::Mat m = prepareCpu(f, p, img, control, roiAlreadyApplied, partialRoi);
                                computeRangeCpu(f, m);
                                bytes = convertCpu(f, p, m, sharedLow, sharedHigh);
                            }
                            if (p.manualGeometry && f.z == 0 && p.inputs.size() > 1)
                                f.g.shift(0, 0, f.ordinal);
                        } else {
                            // Read lossless intermediate from .cache
                            QByteArray data;
                            {
                                reads.acquire();
                                QSemaphoreReleaser release(&reads);
                                QFile file(f.cache);
                                require(file.open(QIODevice::ReadOnly), QStringLiteral("Missing intermediate"));
                                data = file.readAll();
                            }
                            const qsizetype expectedSize =
                                static_cast<qsizetype>(f.g.width) * f.g.height *
                                (f.isRgb24 ? 3 : (f.cacheIsF32 ? 4 : 8));
                            require(data.size() == expectedSize, QStringLiteral("Damaged intermediate"));
                            cv::Mat m(f.g.height, f.g.width,
                                      f.isRgb24 ? CV_8UC3 : (f.cacheIsF32 ? CV_32F : CV_64F), data.data());
                            require(a.bytes.size() + data.size() * 3 < mem / threads,
                                    QStringLiteral("Volume exceeds memory budget"));
                            bytes = convertCpu(f, p, m, sharedLow, sharedHigh);
                        }

                        if (volume && part > 0) {
                            require(f.g.type == a.geometry.type && f.g.slope == a.geometry.slope &&
                                        f.g.intercept == a.geometry.intercept,
                                    QStringLiteral("Volume requires a single calibration. Use shared mapping."));
                        }
                        if (!volume || part == 0)
                            a.geometry = f.g;
                        a.bytes.append(bytes);
                        ++part;

                        QString recovered;
                        if (!volume || &f == &u.frames.back()) {
                            a.depth = volume ? part : 1;
                            a.instance = (volume || u.frames.size() == 1) ? (i + 1) : part;
                            const QString finalPath = safeJobOutputPath(jobDir, f.relOutput);
                            if (!p.recoverFrom.isEmpty() && !f.isRgb24) {
                                const QString prior = QDir(p.recoverFrom).filePath(f.relOutput);
                                if (tryRecoverFile(prior, finalPath, a, p, control, writes))
                                    recovered = prior;
                            }
                            if (recovered.isEmpty()) {
                                writeEncodedAtomically(finalPath, a, f.isRgb24, p, control, writes, nullptr);
                            }
                            control.bytesProcessed += a.bytes.size();
                            ++u.writtenCount;
                            a.bytes.clear();
                        }
                        u.details.append(buildFrameDetailJson(f, recovered, f.elapsed + timer.elapsed()));
                    }
                } catch (...) {
                    u.error = reason();
                }
            });
        }
    } catch (...) {
        report.error = reason();
    }

    report.canceled = control.cancel;
    QByteArray csv = "input,output,backend,low,high,invalid,clipped,ms,error\r\n";
    for (auto &u : units) {
        if (!u.error.isEmpty()) {
            ++report.failed;
            u.details = {};
            for (const auto &f : u.frames) {
                u.details.append(QJsonObject{
                    {QStringLiteral("input"), f.path},
                    {QStringLiteral("error"), u.error}
                });
            }
        } else if (u.writtenCount == 0 && u.details.isEmpty()) {
            ++report.failed;
            for (const auto &f : u.frames) {
                u.details.append(QJsonObject{
                    {QStringLiteral("input"), f.path},
                    {QStringLiteral("error"), report.canceled ? QStringLiteral("Canceled") : report.error}
                });
            }
        } else {
            report.written += u.writtenCount;
            for (const auto &f : u.frames) {
                if (f.skipped)
                    ++report.skipped;
            }
        }

        for (const auto &d : u.details) {
            report.entries.append(d);
            QStringList cells;
            for (const char *key : {"input", "output", "backend", "low", "high", "invalid", "clipped", "ms", "error"}) {
                QString cell = d.toObject()[QLatin1String(key)].toVariant().toString();
                cells << (QLatin1Char('"') + cell.replace(QLatin1Char('"'), QStringLiteral("\"\"")) + QLatin1Char('"'));
            }
            csv += cells.join(QLatin1Char(',')).toUtf8() + "\r\n";
        }
    }

    report.ms = clock.elapsed();
    if (!report.folder.isEmpty()) {
        try {
            saveBytesAtomic(report.folder + QStringLiteral("/mapping.json"), QJsonDocument(report.entries).toJson());
            saveBytesAtomic(report.folder + QStringLiteral("/report.csv"), csv);
            saveBytesAtomic(report.folder + QStringLiteral("/report.json"),
                            QJsonDocument(QJsonObject{
                                {QStringLiteral("entries"), report.entries},
                                {QStringLiteral("ms"), report.ms},
                                {QStringLiteral("canceled"), report.canceled},
                                {QStringLiteral("error"), report.error},
                                {QStringLiteral("written"), report.written},
                                {QStringLiteral("skipped"), report.skipped},
                                {QStringLiteral("failed"), report.failed}
                            }).toJson());
        } catch (...) {
            report.error = reason();
        }
    }
    control.stage = 4;
    return report;
}

QImage BatchProcessingEngine::preview(const BatchProcessingPlan &p,
                                      const QString &path,
                                      QString &error,
                                      bool result) {
    io::LoadedCtImage loaded;
    if (!previewBuffer(p, path, &loaded, error, result))
        return {};
    if (!loaded.image.isNull() && loaded.image.format() == QImage::Format_RGB888)
        return loaded.image;
    if (!loaded.native)
        return loaded.image;
    const auto &d = *loaded.native;
    QImage out(d.width, d.height, QImage::Format_Grayscale8);
    if (out.isNull())
        return {};
    double l = d.low, h = d.high;
    if (result && p.mapping == Mapping::Custom) {
        l = p.low;
        h = p.high;
    }
    for (int y = 0; y < d.height; ++y) {
        auto *row = out.scanLine(y);
        for (int x = 0; x < d.width; ++x) {
            const double v = d.value(x, y);
            row[x] = (h > l && std::isfinite(v))
                         ? static_cast<uchar>(std::clamp((v - l) / (h - l), 0.0, 1.0) * 255.0 + 0.5)
                         : 0;
        }
    }
    return out;
}

static void populateLoadedFromMat(const Frame &f, const cv::Mat &m, io::LoadedCtImage *out) {
    *out = {};
    out->sliceCount = 1;
    out->sliceIndex = 0;
    if (f.isRgb24 && m.type() == CV_8UC3) {
        QImage rgb(m.cols, m.rows, QImage::Format_RGB888);
        for (int y = 0; y < m.rows; ++y)
            std::memcpy(rgb.scanLine(y), m.ptr<uchar>(y), static_cast<std::size_t>(m.cols) * 3);
        out->image = std::move(rgb);
        out->formatDescription = QStringLiteral("RGB24 (Display Mapped)");
        out->validBits = 8;
        return;
    }
    auto desc = std::make_shared<ImageDataDescriptor>(f.g);
    desc->width = m.cols;
    desc->height = m.rows;
    if (m.type() == CV_8U) {
        QImage g8(m.cols, m.rows, QImage::Format_Grayscale8);
        for (int y = 0; y < m.rows; ++y)
            std::memcpy(g8.scanLine(y), m.ptr<uchar>(y), static_cast<std::size_t>(m.cols));
        desc->type = Type::UInt8;
        desc->bits = 8;
        desc->counts = g8;
        out->image = g8;
    } else if (m.type() == CV_16U) {
        QImage g16(m.cols, m.rows, QImage::Format_Grayscale16);
        for (int y = 0; y < m.rows; ++y)
            std::memcpy(g16.scanLine(y), m.ptr<uchar>(y), static_cast<std::size_t>(m.cols) * 2);
        desc->type = Type::UInt16;
        if (desc->bits <= 0 || desc->bits > 16) desc->bits = 16;
        desc->counts = g16;
        out->image = g16;
    } else if (m.type() == CV_32F) {
        desc->type = Type::Float32;
        desc->bits = 32;
        cv::Mat cont = m.isContinuous() ? m : m.clone();
        desc->storage = QByteArray(reinterpret_cast<const char *>(cont.data),
                                   static_cast<qsizetype>(cont.total() * 4));
        out->image = desc->display();
    } else {
        // Pack exact native storage from CV_64F into desc->type
        const int bpp = desc->stride();
        desc->storage.resize(static_cast<qsizetype>(m.total()) * bpp);
        const cv::Mat d64 = doubles(m);
        for (int y = 0; y < d64.rows; ++y) {
            const auto *row = d64.ptr<double>(y);
            char *dstRow = desc->storage.data() + static_cast<qsizetype>(y) * d64.cols * bpp;
            for (int x = 0; x < d64.cols; ++x) {
                const double raw = row[x];
                const double v = std::isfinite(raw) ? raw : 0.0;
                if (desc->type == Type::Int8) {
                    reinterpret_cast<qint8 *>(dstRow)[x] = static_cast<qint8>(std::round(std::clamp(v, -128.0, 127.0)));
                } else if (desc->type == Type::Int16) {
                    reinterpret_cast<qint16 *>(dstRow)[x] = static_cast<qint16>(std::round(std::clamp(v, -32768.0, 32767.0)));
                } else if (desc->type == Type::UInt24) {
                    reinterpret_cast<quint32 *>(dstRow)[x] = static_cast<quint32>(std::round(std::clamp(v, 0.0, 16777215.0)));
                } else if (desc->type == Type::Int24) {
                    reinterpret_cast<qint32 *>(dstRow)[x] = static_cast<qint32>(std::round(std::clamp(v, -8388608.0, 8388607.0)));
                } else if (desc->type == Type::UInt32) {
                    reinterpret_cast<quint32 *>(dstRow)[x] = static_cast<quint32>(std::round(std::clamp(v, 0.0, 4294967295.0)));
                } else {
                    reinterpret_cast<qint32 *>(dstRow)[x] = static_cast<qint32>(std::round(std::clamp(v, -2147483648.0, 2147483647.0)));
                }
            }
        }
        out->image = desc->display();
    }
    out->native = desc;
    out->validBits = desc->bits;
    out->pixelSpacingMm = desc->spacing[0];
    out->formatDescription = QString::fromLatin1(pixelInfo(desc->type).name);
}

bool BatchProcessingEngine::previewBuffer(const BatchProcessingPlan &p,
                                          const QString &path,
                                          io::LoadedCtImage *out,
                                          QString &error,
                                          bool result) {
    if (!out) return false;
    try {
        auto img = decodeImage(path, p, p.firstZ);
        if (!result) {
            *out = img;
            if (img.native) {
                error = QStringLiteral("%1 × %2   %3   [%4 … %5]")
                            .arg(img.native->width).arg(img.native->height)
                            .arg(QString::fromLatin1(pixelInfo(img.native->type).name))
                            .arg(img.native->low, 0, 'g', 12)
                            .arg(img.native->high, 0, 'g', 12);
            }
            return true;
        }
        BatchControl c;
        Frame f;
        f.path = path;
        f.group = p.groups.value(path);
        auto m = prepareCpu(f, p, img, c);
        if (f.skipped) {
            error = QStringLiteral("ROI outside source (skipped)");
            return false;
        }
        computeRangeCpu(f, m);
        populateLoadedFromMat(f, m, out);
        if (p.mapping == Mapping::Custom && p.high > p.low) {
            out->hasWindowPreset = true;
            out->windowCenter = (p.low + p.high) * 0.5;
            out->windowWidth = (p.high - p.low);
        }
        error = f.isRgb24
                    ? QStringLiteral("%1 × %2   RGB24 (Display Mapped)").arg(m.cols).arg(m.rows)
                    : QStringLiteral("%1 × %2   %3   [%4 … %5]")
                          .arg(m.cols).arg(m.rows)
                          .arg(QString::fromLatin1(pixelInfo(f.g.type).name))
                          .arg(f.g.low, 0, 'g', 12)
                          .arg(f.g.high, 0, 'g', 12);
        return true;
    } catch (...) {
        error = reason();
        return false;
    }
}

bool BatchProcessingEngine::previewGroupBuffer(const BatchProcessingPlan &p,
                                               const QStringList &groupPaths,
                                               io::LoadedCtImage *out,
                                               QString &error) {
    if (!out || groupPaths.isEmpty()) {
        error = QStringLiteral("Select at least one input image");
        return false;
    }
    if (p.combine == Combine::Separate || p.combine == Combine::Volume) {
        return previewBuffer(p, groupPaths.first(), out, error, true);
    }
    try {
        BatchControl c;
        QSemaphore reads(2), writes(2);
        Unit u;
        for (int idx = 0; idx < groupPaths.size(); ++idx) {
            Frame f;
            f.path = groupPaths[idx];
            f.group = QStringLiteral("preview");
            f.z = p.firstZ;
            f.ordinal = idx;
            u.frames.push_back(std::move(f));
        }
        // Run group combine in-memory via temporary cache in memory-backed temp dir
        QTemporaryDir tmp;
        require(tmp.isValid(), QStringLiteral("Cannot create preview workspace"));
        for (size_t i = 0; i < u.frames.size(); ++i)
            u.frames[i].cache = tmp.filePath(QString::number(i));
        processUnitTwoStage(u, p, c, reads, writes, memoryBudgetBytes(p.memoryBudgetPercent), /*writeCacheToDisk=*/true);
        const Frame *chosen = nullptr;
        for (auto it = u.frames.rbegin(); it != u.frames.rend(); ++it) {
            if (!it->skipped) {
                chosen = &(*it);
                break;
            }
        }
        require(chosen != nullptr, QStringLiteral("No valid preview frame produced"));
        const Frame &lastF = *chosen;
        QFile cf(lastF.cache);
        require(cf.open(QIODevice::ReadOnly), QStringLiteral("Missing preview result"));
        QByteArray data = cf.readAll();
        const qsizetype expectedSize =
            static_cast<qsizetype>(lastF.g.width) * lastF.g.height *
            (lastF.isRgb24 ? 3 : (lastF.cacheIsF32 ? 4 : 8));
        require(expectedSize > 0 && data.size() == expectedSize, QStringLiteral("Damaged preview result"));
        cv::Mat m(lastF.g.height, lastF.g.width,
                  lastF.isRgb24 ? CV_8UC3 : (lastF.cacheIsF32 ? CV_32F : CV_64F), data.data());
        cv::Mat mOut = m.clone();
        if (!lastF.isRgb24) {
            if (lastF.g.type == Type::UInt8) mOut.convertTo(mOut, CV_8U);
            else if (lastF.g.type == Type::UInt16) mOut.convertTo(mOut, CV_16U);
        }
        populateLoadedFromMat(lastF, mOut, out);
        error = QStringLiteral("%1 × %2   %3   (%4 frames)%5")
                    .arg(mOut.cols).arg(mOut.rows)
                    .arg(lastF.isRgb24 ? QStringLiteral("RGB24") : QString::fromLatin1(pixelInfo(lastF.g.type).name))
                    .arg(groupPaths.size())
                    .arg(lastF.notes.isEmpty() ? QString() : (QStringLiteral(" · ") + lastF.notes));
        return true;
    } catch (...) {
        error = reason();
        return false;
    }
}

ConversionPreviewStats BatchProcessingEngine::analyzeConversionPreview(const BatchProcessingPlan &p,
                                                                       const QString &samplePath) {
    ConversionPreviewStats stats;
    try {
        require(!samplePath.isEmpty(), QStringLiteral("No sample image selected"));
        auto img = decodeImage(samplePath, p, p.firstZ);
        BatchControl c;
        Frame f;
        f.path = samplePath;
        f.group = p.groups.value(samplePath);
        auto m = prepareCpu(f, p, img, c);
        if (f.skipped) {
            stats.error = QStringLiteral("ROI outside source (skipped)");
            return stats;
        }
        computeRangeCpu(f, m);
        stats.sourceTypeName = QString::fromLatin1(pixelInfo(f.g.type).name);
        const Type dstType = targetTypeForFrame(p, f);
        stats.targetTypeName = f.isRgb24 ? QStringLiteral("RGB24") : QString::fromLatin1(pixelInfo(dstType).name);
        stats.minVal = f.g.low;
        stats.maxVal = f.g.high;
        stats.totalPixels = static_cast<qint64>(m.total());
        stats.finitePixels = f.g.finite;
        stats.invalidPixels = f.g.invalid;

        const bool mapped = !f.isRgb24 && willApplyBitDepthMapping(p, f.g.type, dstType);
        stats.mapped = mapped;
        double low = f.g.low, high = f.g.high;
        if (p.mapping == Mapping::Custom) {
            low = p.low;
            high = p.high;
        }
        stats.low = low;
        stats.high = high;

        if (f.isRgb24 && m.type() == CV_8UC3) {
            stats.previewImage = QImage(m.cols, m.rows, QImage::Format_RGB888);
            for (int y = 0; y < m.rows; ++y)
                std::memcpy(stats.previewImage.scanLine(y), m.ptr<uchar>(y), static_cast<std::size_t>(m.cols) * 3);
            stats.ok = true;
            return stats;
        }

        const auto data = doubles(m);
        ImageDataDescriptor dstDesc;
        dstDesc.type = dstType;
        dstDesc.bits = pixelInfo(dstType).bytes * 8;
        const double dstMin = dstDesc.minimum();
        const double dstMax = dstDesc.maximum();
        const double dstSpan = dstMax - dstMin;
        const double srcSpan = high - low;
        const double histSpan = f.g.high - f.g.low;

        double sqErrSum = 0.0;
        double maxErr = 0.0;
        qint64 errCount = 0;
        QImage prev(data.cols, data.rows, QImage::Format_Grayscale8);

        for (int y = 0; y < data.rows; ++y) {
            const auto *row = data.ptr<double>(y);
            auto *pRow = prev.scanLine(y);
            for (int x = 0; x < data.cols; ++x) {
                const double v = row[x];
                if (!std::isfinite(v)) {
                    pRow[x] = 0;
                    continue;
                }
                if (histSpan > 0.0) {
                    const int bin = std::clamp(int((v - f.g.low) / histSpan * 255.0), 0, 255);
                    ++stats.histogram[static_cast<std::size_t>(bin)];
                } else {
                    ++stats.histogram[0];
                }
                double reconstructed = v;
                if (dstType == Type::Float32) {
                    reconstructed = static_cast<double>(static_cast<float>(v));
                } else if (mapped) {
                    if (v < low) ++stats.clippedLow;
                    else if (v > high) ++stats.clippedHigh;
                    const double norm = (srcSpan > 0.0) ? std::clamp((v - low) / srcSpan, 0.0, 1.0) : 0.0;
                    const double q = std::round(std::clamp(dstMin + norm * dstSpan, dstMin, dstMax));
                    reconstructed = (dstSpan > 0.0) ? (low + ((q - dstMin) / dstSpan) * srcSpan) : low;
                    pRow[x] = static_cast<uchar>(std::clamp(norm * 255.0 + 0.5, 0.0, 255.0));
                } else {
                    if (v < dstMin) ++stats.clippedLow;
                    else if (v > dstMax) ++stats.clippedHigh;
                    reconstructed = std::round(std::clamp(v, dstMin, dstMax));
                    const double norm = (histSpan > 0.0) ? std::clamp((reconstructed - f.g.low) / histSpan, 0.0, 1.0) : 0.0;
                    pRow[x] = static_cast<uchar>(std::clamp(norm * 255.0 + 0.5, 0.0, 255.0));
                }
                if (dstType == Type::Float32) {
                    const double norm = (histSpan > 0.0) ? std::clamp((v - f.g.low) / histSpan, 0.0, 1.0) : 0.0;
                    pRow[x] = static_cast<uchar>(std::clamp(norm * 255.0 + 0.5, 0.0, 255.0));
                }
                const double err = std::abs(reconstructed - v);
                sqErrSum += err * err;
                maxErr = std::max(maxErr, err);
                ++errCount;
            }
        }
        stats.clippedPercent = stats.finitePixels > 0
                                   ? (100.0 * double(stats.clippedLow + stats.clippedHigh) / double(stats.finitePixels))
                                   : 0.0;
        stats.rmsQuantError = errCount > 0 ? std::sqrt(sqErrSum / double(errCount)) : 0.0;
        stats.maxQuantError = maxErr;
        stats.previewImage = std::move(prev);
        stats.ok = true;
    } catch (...) {
        stats.error = reason();
    }
    return stats;
}

std::vector<OutOfBoundsCheckItem> BatchProcessingEngine::inspectOutOfBounds(const BatchProcessingPlan &p) {
    std::vector<OutOfBoundsCheckItem> items;
    items.reserve(static_cast<std::size_t>(p.inputs.size()));
    const bool hasRoi = !p.roi.isNull() || !p.groupRegions.isEmpty();
    if (!hasRoi)
        return items;

    for (const auto &path : p.inputs) {
        OutOfBoundsCheckItem item;
        item.path = path;
        int w = 0, h = 0;
        if (isCustomRawPath(path, p)) {
            w = p.raw.width;
            h = p.raw.height;
        } else {
            QImageReader reader(path);
            const QSize sz = reader.size();
            if (sz.isValid()) {
                w = sz.width();
                h = sz.height();
            } else {
                try {
                    auto img = decodeImage(path, p, 0);
                    w = img.native->width;
                    h = img.native->height;
                } catch (...) {
                    item.outOfBounds = true;
                    item.reason = reason();
                    items.push_back(std::move(item));
                    continue;
                }
            }
        }
        item.width = w;
        item.height = h;
        QRect roi = p.groupRegions.value(p.groups.value(path), p.roi);
        if (!roi.isNull() && !p.proportionalBase.isEmpty() &&
            p.proportionalBase.width() > 0 && p.proportionalBase.height() > 0) {
            const double sx = double(w) / p.proportionalBase.width();
            const double sy = double(h) / p.proportionalBase.height();
            roi = QRect(qRound(roi.x() * sx), qRound(roi.y() * sy),
                        qRound(roi.width() * sx), qRound(roi.height() * sy));
        }
        item.requestedRoi = roi;
        const QRect bounds(0, 0, w, h);
        if (!roi.isNull() && (!roi.isValid() || !bounds.contains(roi))) {
            item.outOfBounds = true;
            item.reason = QStringLiteral("ROI (%1,%2 %3×%4) exceeds %5×%6")
                              .arg(roi.x()).arg(roi.y()).arg(roi.width()).arg(roi.height())
                              .arg(w).arg(h);
        }
        items.push_back(std::move(item));
    }
    return items;
}

} // namespace ct::proc
