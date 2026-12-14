#include "BatchProcessing.h"
#include "FrequencyAndMultiImage.h"
#include "ItkAlgorithms.h"
#include <QCollator>
#include <QDir>
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSemaphore>
#include <QStorageInfo>
#include <QTemporaryDir>
#include <QThread>
#include <QUuid>
#include <opencv2/imgproc.hpp>
#include <thread>
#ifdef _WIN32
#include <qt_windows.h>
#endif

namespace ct::proc {
using namespace io;
using Type = RawPixelType;
static QJsonArray rectJson(QRect r) {
    return {r.x(), r.y(), r.width(), r.height()};
}
static QRect rectFromJson(QJsonArray r) {
    return {r.at(0).toInt(), r.at(1).toInt(), r.at(2).toInt(), r.at(3).toInt()};
}
QJsonObject BatchProcessingPlan::toJson() const {
    QJsonObject labels, regions;
    for (auto i = groups.begin(); i != groups.end(); ++i)
        labels.insert(i.key(), i.value());
    for (auto i = groupRegions.begin(); i != groupRegions.end(); ++i)
        regions.insert(i.key(), rectJson(i.value()));
    QJsonArray weights;
    for (double d : exposures)
        weights.append(d);
    return {{"version", 1},
            {"inputs", QJsonArray::fromStringList(inputs)},
            {"directory", directory},
            {"extension", extension},
            {"prefix", prefix},
            {"suffix", suffix},
            {"target", target},
            {"mapping", int(mapping)},
            {"backend", int(backend)},
            {"workers", workers},
            {"quality", quality},
            {"groupSize", groupSize},
            {"groups", labels},
            {"groupPattern", groupPattern},
            {"groupRegions", regions},
            {"combine", int(combine)},
            {"split", split},
            {"firstZ", firstZ},
            {"lastZ", lastZ},
            {"low", low},
            {"high", high},
            {"roi", rectJson(roi)},
            {"clip", clip},
            {"base", QJsonArray{proportionalBase.width(), proportionalBase.height()}},
            {"cropLast", cropLast},
            {"bigEndian", bigEndian},
            {"manualGeometry", manualGeometry},
            {"spacing", QJsonArray{spacing[0], spacing[1], spacing[2]}},
            {"raw", QJsonArray{raw.width, raw.height, int(raw.pixelType), raw.bigEndian, raw.headerBytes}},
            {"exposures", weights},
            {"stitchMode", stitchMode},
            {"columns", columns},
            {"window", window},
            {"recipe", ProcessingPresetStore::recipeToJson(recipe)}};
}
BatchProcessingPlan BatchProcessingPlan::fromJson(const QJsonObject &o) {
    BatchProcessingPlan p;
    for (auto v : o["inputs"].toArray())
        p.inputs << v.toString();
    p.directory = o["directory"].toString();
    p.extension = o["extension"].toString("tif");
    p.prefix = o["prefix"].toString();
    p.suffix = o["suffix"].toString();
    p.target = o["target"].toInt(-1);
    p.mapping = Mapping(o["mapping"].toInt());
    p.backend = ProcessingBackend(o["backend"].toInt());
    p.workers = o["workers"].toInt();
    p.quality = o["quality"].toInt(95);
    p.groupSize = o["groupSize"].toInt();
    p.combine = Combine(o["combine"].toInt());
    p.split = o["split"].toBool();
    p.firstZ = o["firstZ"].toInt();
    p.lastZ = o["lastZ"].toInt(-1);
    p.low = o["low"].toDouble();
    p.high = o["high"].toDouble(65535);
    p.roi = rectFromJson(o["roi"].toArray());
    p.clip = o["clip"].toBool();
    p.cropLast = o["cropLast"].toBool();
    p.bigEndian = o["bigEndian"].toBool();
    p.manualGeometry = o["manualGeometry"].toBool();
    auto b = o["base"].toArray();
    p.proportionalBase = {b.at(0).toInt(), b.at(1).toInt()};
    auto sp = o["spacing"].toArray();
    for (int i = 0; i < 3; ++i)
        p.spacing[i] = sp.at(i).toDouble(1);
    auto r = o["raw"].toArray();
    p.raw = {r.at(0).toInt(), r.at(1).toInt(), Type(r.at(2).toInt()), r.at(3).toBool(), r.at(4).toInt()};
    p.groupPattern = o["groupPattern"].toString();
    auto names = o["groups"].toObject(), regions = o["groupRegions"].toObject();
    for (auto i = names.begin(); i != names.end(); ++i)
        p.groups[i.key()] = i.value().toString();
    for (auto i = regions.begin(); i != regions.end(); ++i)
        p.groupRegions[i.key()] = rectFromJson(i.value().toArray());
    for (auto v : o["exposures"].toArray())
        p.exposures.push_back(v.toDouble());
    p.stitchMode = o["stitchMode"].toInt();
    p.columns = o["columns"].toInt(2);
    p.window = o["window"].toInt(4);
    if (!o["recipe"].toObject()["steps"].toArray().isEmpty() &&
        !ProcessingPresetStore::recipeFromJson(o["recipe"].toObject(), &p.recipe))
        throw QString("Invalid recipe");
    // Standalone recipe imports mint user IDs. Embedded jobs must round-trip
    // their own identifiers, including an absent ID and an empty step list.
    const auto original = o["recipe"].toObject();
    p.recipe.id = original["id"].toString();
    p.recipe.name = original["name"].toString();
    p.recipe.description = original["description"].toString();
    return p;
}
namespace {
void require(bool ok, QString error) {
    if (!ok)
        throw error.isEmpty() ? QString("Invalid image data") : error;
}
struct Frame {
    QString path, group, cache, error;
    int z = 0, ordinal = 0;
    ImageDataDescriptor g;
    Type source{};
    qint64 invalid = 0, clipped = 0;
    bool mapped = false;
    double low = 0, high = 0;
    QString backend = "CPU";
    qint64 elapsed = 0;
};
LoadedCtImage decode(QString path, const BatchProcessingPlan &p, int z) {
    LoadedCtImage img;
    QString error;
    auto raw = p.raw;
    raw.sliceIndex = z;
    bool ok = isRawBinaryPath(path) ? loadRawBinaryImage(path, raw, &img, &error)
                                    : loadCtImageFile(path, &img, &error, z);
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
    require(bool(img.native), "Expected a supported monochrome image");
    require(z < img.sliceCount, "Slice out of bounds");
    return img;
}
cv::Mat prepare(Frame &f, const BatchProcessingPlan &p, const LoadedCtImage &image, BatchControl &control) {
    const auto &d = *image.native;
    auto &g = f.g;
    g = d;
    g.storage.clear();
    g.counts = {};
    f.source = d.type;
    if (p.manualGeometry) {
        g.spacing = p.spacing;
        g.positioned = true;
        g.origin = {0, 0, 0};
        g.axes = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    }
    if (f.z && (p.manualGeometry || isRawBinaryPath(f.path)))
        g.shift(0, 0, f.z);
    QRect bounds(0, 0, d.width, d.height);
    QRect roi = p.groupRegions.value(f.group, p.roi);
    if (roi.isNull())
        roi = bounds;
    else if (!p.proportionalBase.isEmpty()) {
        const double sx = double(d.width) / p.proportionalBase.width(),
                     sy = double(d.height) / p.proportionalBase.height();
        roi = {qRound(roi.x() * sx), qRound(roi.y() * sy), qRound(roi.width() * sx),
               qRound(roi.height() * sy)};
    }
    if (p.clip)
        roi = roi.intersected(bounds);
    require(roi.isValid() && bounds.contains(roi), "ROI outside source");
    cv::Mat m;
    if (!d.counts.isNull()) {
        m = cv::Mat(d.height, d.width, d.type == Type::UInt8 ? CV_8U : CV_16U,
                    const_cast<uchar *>(d.counts.constBits()), d.counts.bytesPerLine());
    } else {
        m.create(d.height, d.width, CV_64F);
        for (int y = 0; y < d.height; ++y) {
            auto *row = m.ptr<double>(y);
            for (int x = 0; x < d.width; ++x)
                row[x] = d.value(x, y);
        }
    }
    const cv::Rect r(roi.x(), roi.y(), roi.width(), roi.height());
    auto crop = [&] {
        require(r.x + r.width <= m.cols && r.y + r.height <= m.rows, "ROI outside result");
        // Isolate the crop so OpenCV border interpolation cannot read its parent.
        m = m(r).clone();
        g.shift(r.x, r.y, 0);
    };
    // Full-frame calibration maps must see the matching source geometry.
    bool deferCrop =
        !p.cropLast && std::any_of(p.recipe.steps.begin(), p.recipe.steps.end(), [](const auto &step) {
            return step.enabled && step.algorithmId.startsWith("calib.");
        });
    if (!p.cropLast && !deferCrop)
        crop();
    FilterExecutionContext ctx;
    ctx.cancel = &control.cancel;
    ctx.skipQImageCopy = true;
    for (const auto &step : p.recipe.steps)
        if (step.enabled) {
            if (deferCrop && !step.algorithmId.startsWith("calib.")) {
                crop();
                deferCrop = false;
            }
            if (step.algorithmId == "rotate90") {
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
            auto alg = ImageFilterRegistry::instance().find(step.algorithmId);
            require(bool(alg), "Unknown filter: " + step.algorithmId);
            if (m.depth() == CV_64F) {
                require(d.type == Type::Float32,
                        "Filter requires UInt8, UInt16 or Float32. Convert explicitly first.");
                m.convertTo(m, CV_32F);
            }
            auto result = alg->execute(alg->isInputReadOnly() ? m : m.clone(), step.params, ctx);
            require(result.ok && !result.outputMat.empty(), result.errorMessage);
            m = result.outputMat;
            require(m.type() == CV_16U || m.type() == CV_8U || m.type() == CV_32F,
                    "Unsupported filter result");
            g.type = m.type() == CV_16U ? Type::UInt16 : m.type() == CV_8U ? Type::UInt8 : Type::Float32;
            g.bits = pixelInfo(g.type).bytes * 8;
            g.slope = 1;
            g.intercept = 0;
        }
    if (p.cropLast || deferCrop)
        crop();
    g.width = m.cols;
    g.height = m.rows;
    return m.u && m.isContinuous() ? m : m.clone();
}
cv::Mat doubles(const cv::Mat &m) {
    if (m.type() == CV_64F)
        return m;
    cv::Mat out;
    m.convertTo(out, CV_64F);
    return out;
}
void range(Frame &f, const cv::Mat &m) {
    auto &g = f.g;
    g.low = g.high = 0;
    g.invalid = g.finite = 0;
    auto data = doubles(m);
    for (int y = 0; y < data.rows; ++y) {
        auto *p = data.ptr<double>(y);
        for (int x = 0; x < data.cols; ++x)
            g.observe(p[x]);
    }
    f.invalid = g.invalid;
}
void check(BatchControl &c) {
    while (c.pause && !c.cancel)
        QThread::msleep(30);
    require(!c.cancel, "Canceled");
}
void save(const QString &path, const QByteArray &bytes) {
    QSaveFile f(path);
    require(f.open(QIODevice::WriteOnly) && f.write(bytes) == bytes.size() && f.commit(),
            "Write failed: " + path);
}
QString reason() {
    try {
        throw;
    } catch (const QString &s) {
        return s;
    } catch (const std::exception &e) {
        return QString::fromUtf8(e.what());
    } catch (...) {
        return "Unexpected failure";
    }
}
qint64 budget() {
#ifdef _WIN32
    MEMORYSTATUSEX state{};
    state.dwLength = sizeof(state);
    if (GlobalMemoryStatusEx(&state))
        return qMin(state.ullTotalPhys * 2 / 5, state.ullAvailPhys * 2 / 3);
#endif
    return 1024LL * 1024 * 1024;
}
template <class Work> void parallel(int count, int threads, BatchControl &control, Work fn) {
    control.total = count;
    control.completed = 0;
    std::atomic_int next{};
    std::vector<std::jthread> workers;
    for (int i = 0; i < qMin(count, threads); ++i)
        workers.emplace_back([&] {
            while (!control.cancel) {
                int j = next++;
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
} // namespace

namespace {
Type targetType(const BatchProcessingPlan &p, const Frame &f) {
    auto type = p.target == -1 ? f.g.type : Type(p.target);
    if (p.target == -1 && pixelInfo(type).bytes == 3 && !isRawBinaryPath("out." + p.extension))
        type = type == Type::Int24 ? Type::Int32 : Type::UInt32;
    require(ImageCodecRegistry::supports(p.extension, type),
            "Incompatible pixel type: " + QString(pixelInfo(type).name));
    return type;
}
#ifdef CT_CUDA_BATCH
extern "C" int ctCudaMap(const double *, unsigned short *, size_t, double, double);
#endif
QByteArray convert(Frame &f, const BatchProcessingPlan &p, const cv::Mat &source, double low, double high) {
    const auto t = targetType(p, f);
    const auto info = pixelInfo(t);
    const bool mapped = p.mapping != Mapping::Preserve && t != Type::Float32 &&
                        (p.mapping == Mapping::Custom ||
                         (f.g.type != t && !(pixelInfo(f.g.type).bytes == 3 && info.bytes == 4 &&
                                             pixelInfo(f.g.type).negative == info.negative)));
    if (p.mapping == Mapping::PerSlice) {
        low = f.g.low;
        high = f.g.high;
    }
    if (p.mapping == Mapping::Custom) {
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
    const auto data = doubles(source);
    QByteArray out(qsizetype(data.total()) * info.bytes, Qt::Uninitialized);
    auto *dst = out.data();
    for (int y = 0; y < data.rows; ++y) {
        auto *row = data.ptr<double>(y);
        for (int x = 0; x < data.cols; ++x) {
            double v = row[x];
            quint32 u;
            if (t == Type::Float32)
                u = std::bit_cast<quint32>(float(v));
            else {
                if (!std::isfinite(v))
                    v = 0;
                else if (mapped) {
                    f.clipped += v < low || v > high;
                    v = high > low ? mn + std::clamp((v - low) / (high - low), 0., 1.) * (mx - mn) : 0.;
                } else
                    f.clipped += v < mn || v > mx;
                u = quint32(qint64(std::round(std::clamp(v, mn, mx))));
            }
            for (int k = 0; k < info.bytes; ++k)
                *dst++ = char(u >> (k * 8));
        }
    }
    if (p.backend != ProcessingBackend::Cpu) {
        f.backend = p.backend == ProcessingBackend::Auto
                        ? "CPU (automatic, verified CUDA path slower in benchmark)"
                        : "CPU (no validated CUDA kernel for this step)";
#ifdef CT_CUDA_BATCH
        if (mapped && t == Type::UInt16 && high > low && data.isContinuous() &&
            (p.backend == ProcessingBackend::PreferCuda)) {
            static QSemaphore streams(2);
            streams.acquire();
            QSemaphoreReleaser release(&streams);
            QByteArray gpu(out.size(), Qt::Uninitialized);
            const int status = ctCudaMap(data.ptr<double>(), reinterpret_cast<ushort *>(gpu.data()),
                                         data.total(), low, high);
            if (status)
                f.backend = QString("CPU (CUDA error %1)").arg(status);
            else if (out != gpu)
                f.backend = "CPU (CUDA mismatch)";
            else {
                f.backend = "CUDA + CPU verification";
                return gpu;
            }
        }
#else
        f.backend = "CPU (CUDA not built)";
#endif
    }
    return out;
}
void verify(const QString &path, const EncodedImage &a, const BatchProcessingPlan &p, BatchControl &c) {
    const auto &g = a.geometry;
    require(QFileInfo(path).size() > 0, "Empty result");
    auto opts = p;
    opts.raw = {g.width, g.height, g.type, a.bigEndian, 0};
    const auto stride = qsizetype(g.width) * g.height * pixelInfo(g.type).bytes;
    for (int z = 0; z < a.depth; ++z) {
        check(c);
        auto loaded = decode(path, opts, z);
        auto d = loaded.native;
        require(d->width == g.width && d->height == g.height && loaded.sliceCount == a.depth,
                "Output geometry mismatch");
        if (p.extension == "jpg" || p.extension == "jpeg")
            continue;
        require(d->type == g.type, "Output pixel type mismatch");
        if (g.positioned &&
            (p.extension.startsWith("tif") || p.extension.startsWith("nii") || p.extension.startsWith("mh") ||
             p.extension == "dcm" || p.extension == "ima" || p.extension == "dicom")) {
            auto expected = g;
            expected.shift(0, 0, z);
            auto matches = [](double x, double y) { return std::abs(x - y) <= 1e-5 * qMax(1., std::abs(x)); };
            require(d->positioned, "Missing spatial metadata");
            for (int k = 0; k < 3; ++k) {
                require(matches(expected.origin[k], d->origin[k]), "Origin mismatch");
                if (k < 2 || a.depth > 1)
                    require(matches(g.spacing[k], d->spacing[k]), "Spacing mismatch");
            }
            for (int k = 0; k < 9; ++k)
                require(matches(g.axes[k], d->axes[k]), "Orientation mismatch");
        }
        auto ref = unpack(reinterpret_cast<const uchar *>(a.bytes.constData() + stride * z), g.width,
                          g.height, g.type, false);
        require(ref && ref->storage == d->storage && ref->counts == d->counts, "Pixel verification failed");
    }
}
QJsonArray triple(const std::array<double, 3> &v) {
    return {v[0], v[1], v[2]};
}
double position(const Frame &f) {
    double s = 0;
    for (int i = 0; i < 3; ++i)
        s += f.g.axes[6 + i] * f.g.origin[i];
    return s;
}
struct Unit {
    std::vector<Frame> frames;
    QString error, output;
    QJsonArray details;
};
void process(Unit &unit, const BatchProcessingPlan &p, BatchControl &control, QSemaphore &reads,
             QSemaphore &writes, qint64 limit) {
    auto &frames = unit.frames;
    FilterExecutionContext ctx;
    ctx.cancel = &control.cancel;
    ctx.skipQImageCopy = true;
    LiveSlidingAverageFilter sliding;
    sliding.setWindowSize(p.window);
    TemporalRecursiveFilter recursive;
    std::vector<cv::Mat> stack;
    cv::Mat fixed, sum;
    const bool reduce =
        p.combine == Combine::Average || p.combine == Combine::Hdr || p.combine == Combine::Stitch;
    qint64 retained = 0;
    for (auto &f : frames) {
        check(control);
        QElapsedTimer timer;
        timer.start();
        LoadedCtImage img;
        {
            reads.acquire();
            QSemaphoreReleaser release(&reads);
            img = decode(f.path, p, f.z);
        }
        require(img.sliceCount <= 1 || p.split || p.combine == Combine::Volume || p.lastZ >= 0 ||
                    p.firstZ > 0,
                "Multi-slice source: select Read all slices, a Z range or Merge volume");
        require(qint64(img.image.width()) * img.image.height() * 40 < limit,
                "Frame exceeds worker memory budget");
        auto m = prepare(f, p, img, control);
        if (p.manualGeometry && p.combine == Combine::Separate && f.z == 0 && p.inputs.size() > 1)
            f.g.shift(0, 0, f.ordinal);
        if (p.combine != Combine::Separate && p.combine != Combine::Volume)
            require(m.type() == CV_8U || m.type() == CV_16U, "Multi-frame filter requires UInt8/UInt16");
        if (&f != &frames.front()) {
            auto &a = frames.front().g;
            require(f.g.width == a.width && f.g.height == a.height && f.g.type == a.type &&
                        f.g.bits == a.bits,
                    "Mismatched frames");
            if (p.combine == Combine::Volume)
                require(f.g.axes == a.axes && f.g.spacing[0] == a.spacing[0] &&
                            f.g.spacing[1] == a.spacing[1] && f.g.slope == a.slope &&
                            f.g.intercept == a.intercept,
                        "Inconsistent volume geometry or calibration");
        }
        switch (p.combine) {
        case Combine::Average:
            if (sum.empty())
                sum = cv::Mat::zeros(m.size(), CV_64F);
            cv::accumulate(m, sum);
            if (&f != &frames.back())
                continue;
            sum.convertTo(m, m.type(), 1. / frames.size());
            break;
        case Combine::Sliding:
            m = sliding.pushFrame(m);
            break;
        case Combine::Recursive:
            m = recursive.pushFrame(m);
            break;
        case Combine::Register:
            if (fixed.empty())
                fixed = m;
            else {
                auto result = registerImagesItk(fixed, m, {}, ctx);
                require(result.ok, result.errorMessage);
                m = result.alignedMat;
                f.g = frames.front().g;
            }
            break;
        case Combine::Stitch:
        case Combine::Hdr: {
            retained += qint64(m.total() * m.elemSize());
            require(retained < limit / 5, "Stack exceeds memory budget");
            stack.push_back(m);
            if (&f != &frames.back())
                continue;
            FilterExecutionResult result;
            if (p.combine == Combine::Stitch) {
                StitchOptions opts;
                opts.mode = StitchMode(p.stitchMode);
                opts.gridCols = p.columns;
                result = stitchImages(stack, opts, ctx);
            } else {
                require(p.exposures.size() == frames.size() &&
                            std::all_of(p.exposures.begin(), p.exposures.end(),
                                        [](double v) { return std::isfinite(v) && v > 0; }),
                        "Enter one positive exposure per frame");
                HdrFusionOptions opts;
                opts.exposureWeights = p.exposures;
                result = fuseHdrImages(stack, opts, ctx);
            }
            require(result.ok, result.errorMessage);
            m = result.outputMat;
            f.g.width = m.cols;
            f.g.height = m.rows;
            f.g.positioned = false;
            f.g.type = m.type() == CV_8U ? Type::UInt8 : Type::UInt16;
            f.g.bits = pixelInfo(f.g.type).bytes * 8;
            break;
        }
        default:
            break;
        }
        targetType(p, f);
        range(f, m);
        auto cache = doubles(m);
        writes.acquire();
        QSemaphoreReleaser release(&writes);
        save(f.cache, QByteArray::fromRawData(reinterpret_cast<const char *>(cache.data),
                                              qsizetype(cache.total()) * 8));
        f.elapsed = timer.elapsed();
    }
    if (reduce)
        frames.erase(frames.begin(), frames.end() - 1);
    if (p.combine == Combine::Volume && !p.manualGeometry)
        for (auto &f : frames)
            require(f.g.positioned, "Provide explicit geometry for unpositioned slices");
    if (p.combine == Combine::Volume && frames.size() > 1 && !p.manualGeometry) {
        std::stable_sort(frames.begin(), frames.end(),
                         [](const auto &a, const auto &b) { return position(a) < position(b); });
        const double dz = position(frames[1]) - position(frames[0]);
        require(dz > 1.e-8, "Duplicate slice positions");
        for (size_t k = 1; k < frames.size(); ++k) {
            const auto delta = position(frames[k]) - position(frames[k - 1]);
            require(std::abs(delta - dz) <= qMax(1.e-5, dz * 1.e-4), "Missing or irregular slices");
        }
        frames.front().g.spacing[2] = dz;
    }
}
} // namespace

BatchJobReport BatchProcessingEngine::run(const BatchProcessingPlan &p, BatchControl &control) {
    BatchJobReport report;
    QElapsedTimer clock;
    clock.start();
    std::vector<Unit> units;
    try {
        require(!p.inputs.isEmpty() && !p.directory.isEmpty(), "Select inputs and an output directory");
        require(p.target >= -1 && p.target <= 8 && unsigned(p.raw.pixelType) <= 8 &&
                    unsigned(p.mapping) <= 3 && unsigned(p.combine) <= 7 && p.groupSize >= 0 &&
                    p.firstZ >= 0 && p.window > 0 && p.window <= 256 && p.stitchMode >= 0 &&
                    p.stitchMode <= 4 && p.columns > 0,
                "Invalid plan parameters");
        require(ImageCodecRegistry::extensions().contains(p.extension), "Unsupported extension");
        require(!p.prefix.contains(QRegularExpression(R"([\\/:*?"<>|])")) &&
                    !p.suffix.contains(QRegularExpression(R"([\\/:*?"<>|])")),
                "Invalid file name");
        require(p.mapping != Mapping::Custom || (p.low < p.high && std::isfinite(p.high - p.low)),
                "Invalid mapping interval");
        QDir dir(p.directory);
        auto protectedPath = QDir::cleanPath(QStringLiteral("F:/CT/电路板-2/DCIM")).toCaseFolded();
        auto dest = QDir::cleanPath(dir.absolutePath()).toCaseFolded();
        require(dest != protectedPath && !dest.startsWith(protectedPath + "/"), "Read-only source directory");
        require(dir.mkpath("."), "Cannot create output directory");
        dest = dir.canonicalPath().toCaseFolded();
        require(!dest.isEmpty() && dest != protectedPath && !dest.startsWith(protectedPath + "/"),
                "Invalid destination");
        for (auto &path : p.inputs)
            require(QFileInfo(path).canonicalPath().toCaseFolded() != dest,
                    "Choose a separate results directory");
        QTemporaryDir session(dir.filePath("CTStudio-XXXXXX"));
        require(session.isValid(), "Cannot create job folder");
        session.setAutoRemove(false);
        report.folder = session.path();
        QTemporaryDir cache(session.filePath(".cache-XXXXXX"));
        require(cache.isValid(), "Cannot create workspace");
        if (!p.recoverFrom.isEmpty()) {
            QFile saved(QDir(p.recoverFrom).filePath("plan.json"));
            require(saved.open(QIODevice::ReadOnly) &&
                        QJsonDocument::fromJson(saved.readAll()).object() == p.toJson(),
                    "Previous job has a different plan");
        }
        save(session.filePath("plan.json"), QJsonDocument(p.toJson()).toJson());
        QCollator collator;
        collator.setNumericMode(true);
        collator.setCaseSensitivity(Qt::CaseInsensitive);
        auto paths = p.inputs;
        paths.removeDuplicates();
        std::stable_sort(paths.begin(), paths.end(),
                         [&](auto &a, auto &b) { return collator.compare(a, b) < 0; });
        const auto mem = budget();
        int threads = qBound(1, p.workers > 0 ? p.workers : QThread::idealThreadCount() - 2, 10);
        if (!p.recipe.steps.empty() || p.combine != Combine::Separate)
            threads = 1;
        threads = qMin(threads, int(qMax<qint64>(1, mem / (256LL << 20))));
        QHash<QString, int> index;
        int number = 0;
        control.stage = 1;
        control.completed = 0;
        control.total = int(paths.size());
        const bool inspect = p.split || p.combine == Combine::Volume || p.firstZ > 0 || p.lastZ >= 0;
        QRegularExpression rule(p.groupPattern);
        require(rule.isValid(), "Invalid group pattern");
        qint64 estimate = 0;
        qint64 firstPlaneBytes = 0;
        for (auto &path : paths) {
            check(control);
            try {
                int count = 1;
                QString series;
                if (inspect || !firstPlaneBytes ||
                    (p.combine != Combine::Separate && p.groupSize == 0 && !p.groups.contains(path))) {
                    auto first = decode(path, p, 0);
                    if (!firstPlaneBytes) {
                        const qint64 pixels = qint64(first.native->width) * first.native->height;
                        firstPlaneBytes =
                            pixels * 12; // float64 cache plus up to four bytes per target sample
                        threads = qMin(threads, int(qMax<qint64>(1, mem / (40 * pixels))));
                    }
                    count = first.sliceCount;
                    series = first.native->series;
                    require(p.firstZ < count && (p.lastZ < 0 || (p.lastZ >= p.firstZ && p.lastZ < count)),
                            "Invalid Z interval");
                }
                for (int z = p.firstZ; z <= (p.lastZ < 0 ? count - 1 : p.lastZ); ++z) {
                    QString group = p.groups.value(path);
                    if (group.isEmpty() && !p.groupPattern.isEmpty()) {
                        auto match = rule.match(QFileInfo(path).completeBaseName());
                        require(match.hasMatch(), "Filename does not match grouping rule");
                        group = match.captured(rule.captureCount() ? 1 : 0);
                    }
                    if (group.isEmpty())
                        group = p.groupSize         ? QString::number(number / p.groupSize)
                                : !series.isEmpty() ? series
                                                    : QFileInfo(path).absolutePath();
                    QString key = p.combine == Combine::Separate ? QString::number(number) : group;
                    if (!index.contains(key)) {
                        index.insert(key, int(units.size()));
                        units.emplace_back();
                    }
                    Frame f;
                    f.group = group;
                    f.path = path;
                    f.z = z;
                    f.ordinal = number;
                    f.cache = cache.filePath(QString::number(number++));
                    units[index.value(key)].frames.push_back(std::move(f));
                }
                const auto planes = (p.lastZ < 0 ? count : p.lastZ + 1) - p.firstZ;
                const qint64 cropped =
                    p.roi.isValid() && p.proportionalBase.isEmpty() && p.groupRegions.isEmpty()
                        ? qMin(firstPlaneBytes, qint64(p.roi.width()) * p.roi.height() * 12)
                        : firstPlaneBytes;
                estimate += planes * cropped;
            } catch (...) {
                Unit u;
                Frame f;
                f.path = path;
                u.frames.push_back(f);
                u.error = reason();
                units.push_back(std::move(u));
            }
            ++control.completed;
        }
        auto space = QStorageInfo(session.path()).bytesAvailable();
        require(space < 0 || space > estimate, "Insufficient disk space");
        QSemaphore reads(2), writes(2);
        control.stage = 2;
        parallel(int(units.size()), threads, control, [&](int i) {
            auto &u = units[i];
            if (!u.error.isEmpty())
                return;
            try {
                process(u, p, control, reads, writes, mem / threads);
            } catch (...) {
                u.error = reason();
            }
        });
        check(control);
        double low = 0, high = 0;
        bool any = false;
        for (auto &u : units)
            if (u.error.isEmpty())
                for (auto &f : u.frames)
                    if (f.g.finite) {
                        low = any ? qMin(low, f.g.low) : f.g.low;
                        high = any ? qMax(high, f.g.high) : f.g.high;
                        any = true;
                    }
        if (p.combine == Combine::Volume &&
            std::any_of(units.cbegin(), units.cend(), [](const Unit &u) { return !u.error.isEmpty(); }))
            throw QString("Cannot safely merge an incomplete volume");
        auto study = ImageCodecRegistry::uid();
        QHash<QString, QString> seriesMap;
        for (auto &u : units)
            if (!seriesMap.contains(u.frames.front().group))
                seriesMap.insert(u.frames.front().group, ImageCodecRegistry::uid());
        control.stage = 3;
        parallel(int(units.size()), threads, control, [&](int i) {
            auto &u = units[i];
            if (!u.error.isEmpty())
                return;
            try {
                QTemporaryDir stage(session.filePath(".writing-XXXXXX"));
                require(stage.isValid(), "Cannot create staging directory");
                int part = 0;
                const auto name = QString("%1").arg(i + 1, 6, 10, QChar('0'));
                EncodedImage a;
                a.studyUid = study;
                a.seriesUid = std::as_const(seriesMap).value(u.frames.front().group);
                a.bigEndian = p.bigEndian;
                a.quality = p.quality;
                const bool volume = p.combine == Combine::Volume;
                for (auto &f : u.frames) {
                    check(control);
                    QElapsedTimer timer;
                    timer.start();
                    QByteArray data;
                    {
                        reads.acquire();
                        QSemaphoreReleaser release(&reads);
                        QFile file(f.cache);
                        require(file.open(QIODevice::ReadOnly), "Missing intermediate");
                        data = file.readAll();
                    }
                    require(data.size() == qsizetype(f.g.width) * f.g.height * 8, "Damaged intermediate");
                    cv::Mat m(f.g.height, f.g.width, CV_64F, data.data());
                    require(a.bytes.size() + data.size() * 3 < mem / threads, "Volume exceeds memory budget");
                    auto bytes = convert(f, p, m, low, high);
                    if (volume && part > 0)
                        require(f.g.type == a.geometry.type && f.g.slope == a.geometry.slope &&
                                    f.g.intercept == a.geometry.intercept,
                                "Volume requires a single calibration. Use shared mapping.");
                    if (!volume || !part)
                        a.geometry = f.g;
                    a.bytes.append(bytes);
                    ++part;
                    const QString fileName =
                        p.prefix + name + "_" + QString::number(volume ? 1 : part) + "_" +
                        QFileInfo(volume ? u.frames.front().path : f.path).completeBaseName() + p.suffix +
                        "." + p.extension;
                    QString recovered;
                    if (!volume || &f == &u.frames.back()) {
                        a.depth = volume ? part : 1;
                        a.instance = volume || u.frames.size() == 1 ? i + 1 : part;
                        auto file = stage.filePath(fileName);
                        writes.acquire();
                        QSemaphoreReleaser release(&writes);
                        QString error;
                        // Recheck prior lossless files against freshly computed samples and
                        // the current shared range. Never edit an earlier job in place.
                        if (!p.recoverFrom.isEmpty() && (isRawBinaryPath(file) || p.extension == "png" ||
                                                         p.extension == "tif" || p.extension == "tiff")) {
                            const auto prior = QDir(p.recoverFrom).filePath(name + "/" + fileName);
                            if (QFileInfo(prior).isFile() && !QFileInfo(prior).isSymLink()) {
                                try {
                                    verify(prior, a, p, control);
                                    if (QFile::copy(prior, file))
                                        recovered = prior;
                                } catch (...) {
                                    check(control);
                                }
                            }
                        }
                        if (recovered.isEmpty()) {
                            const bool ok = ImageCodecRegistry::write(file, a, error);
                            require(ok, error);
                        }
                        verify(file, a, p, control);
                        a.bytes.clear();
                    }
                    u.details.append(QJsonObject{{"input", f.path},
                                                 {"slice", f.z},
                                                 {"output", name + "/" + fileName},
                                                 {"recoveredFrom", recovered},
                                                 {"source", pixelInfo(f.source).name},
                                                 {"target", pixelInfo(f.g.type).name},
                                                 {"validBits", f.g.bits},
                                                 {"measuredMin", f.g.low},
                                                 {"measuredMax", f.g.high},
                                                 {"mapped", f.mapped},
                                                 {"constant", f.g.finite && f.g.low == f.g.high},
                                                 {"low", f.low},
                                                 {"high", f.high},
                                                 {"invalid", f.invalid},
                                                 {"clipped", f.clipped},
                                                 {"origin", triple(f.g.origin)},
                                                 {"spacing", triple(f.g.spacing)},
                                                 {"slope", f.g.slope},
                                                 {"intercept", f.g.intercept},
                                                 {"backend", f.backend},
                                                 {"ms", f.elapsed + timer.elapsed()}});
                }
                check(control);
                save(stage.filePath("mapping.json"), QJsonDocument(u.details).toJson());
                require(QDir().rename(stage.path(), session.filePath(name)), "Commit failed");
                stage.setAutoRemove(false);
                u.output = name;
            } catch (...) {
                u.error = reason();
            }
        });
    } catch (...) {
        report.error = reason();
    }
    report.canceled = control.cancel;
    QByteArray csv = "input,output,backend,low,high,invalid,clipped,ms,error\r\n";
    for (auto &u : units) {
        if (u.output.isEmpty()) {
            ++report.failed;
            u.details = {};
            for (auto &f : u.frames)
                u.details.append(QJsonObject{
                    {"input", f.path},
                    {"error", u.error.isEmpty() ? (report.canceled ? "Canceled" : report.error) : u.error}});
        } else
            report.written += p.combine == Combine::Volume ? 1 : int(u.details.size());
        for (auto d : u.details) {
            report.entries.append(d);
            QStringList cells;
            for (auto key :
                 {"input", "output", "backend", "low", "high", "invalid", "clipped", "ms", "error"}) {
                QString cell = d.toObject()[key].toVariant().toString();
                cells << ("\"" + cell.replace("\"", "\"\"") + "\"");
            }
            csv += cells.join(',').toUtf8() + "\r\n";
        }
    }
    report.ms = clock.elapsed();
    if (!report.folder.isEmpty())
        try {
            save(report.folder + "/report.csv", csv);
            save(report.folder + "/report.json", QJsonDocument(QJsonObject{{"entries", report.entries},
                                                                           {"ms", report.ms},
                                                                           {"canceled", report.canceled},
                                                                           {"error", report.error},
                                                                           {"written", report.written},
                                                                           {"failed", report.failed}})
                                                     .toJson());
        } catch (...) {
            report.error = reason();
        }
    control.stage = 4;
    return report;
}

QImage BatchProcessingEngine::preview(const BatchProcessingPlan &p, const QString &path, QString &error,
                                      bool result) {
    try {
        auto img = decode(path, p, p.firstZ);
        BatchControl c;
        Frame f;
        f.path = path;
        f.group = p.groups.value(path);
        auto m = prepare(f, result ? p : BatchProcessingPlan{}, img, c);
        range(f, m);
        auto data = doubles(m);
        QImage preview(m.cols, m.rows, QImage::Format_Grayscale8);
        require(!preview.isNull(), "Insufficient memory");
        double l = f.g.low, h = f.g.high;
        if (result && p.mapping == Mapping::Custom) {
            l = p.low;
            h = p.high;
        }
        for (int y = 0; y < data.rows; ++y) {
            auto *row = preview.scanLine(y);
            auto *v = data.ptr<double>(y);
            for (int x = 0; x < data.cols; ++x)
                row[x] = h > l && std::isfinite(v[x])
                             ? uchar(std::clamp((v[x] - l) / (h - l), 0., 1.) * 255 + .5)
                             : 0;
        }
        error = QString("%1 × %2   %3   [%4 … %5]")
                    .arg(m.cols)
                    .arg(m.rows)
                    .arg(pixelInfo(f.g.type).name)
                    .arg(f.g.low, 0, 'g', 12)
                    .arg(f.g.high, 0, 'g', 12);
        return preview;
    } catch (...) {
        error = reason();
        return {};
    }
}
} // namespace ct::proc
