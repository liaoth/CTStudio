#include "imaging/ImageBuffer.h"

#include "processing/CvQtBridge.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace ct::imaging {

namespace {

std::atomic<std::uint64_t> gNextBufferId{1};

int defaultValidBitsForFormat(PixelFormat fmt) noexcept {
    switch (fmt) {
    case PixelFormat::Gray8: return 8;
    case PixelFormat::Gray16: return 16;
    case PixelFormat::Int8:
        return 8;
    case PixelFormat::Int16:
        return 16;
    case PixelFormat::Int24:
    case PixelFormat::UInt24:
        return 24;
    case PixelFormat::UInt32:
    case PixelFormat::Int32:
        return 32;
    case PixelFormat::Float32: return 32;
    case PixelFormat::Invalid: return 0;
    }
    return 0;
}

int clampValidBitsForFormat(PixelFormat fmt, int validBits) noexcept {
    const int defBits = defaultValidBitsForFormat(fmt);
    if (defBits <= 0) return 0;
    if (fmt == PixelFormat::Float32) return 32;
    if (validBits <= 0) return defBits;
    switch (fmt) {
    case PixelFormat::Gray8:  return std::clamp(validBits, 1, 8);
    case PixelFormat::Int8:   return std::clamp(validBits, 2, 8);
    case PixelFormat::Gray16: return std::clamp(validBits, 1, 16);
    case PixelFormat::Int16:  return std::clamp(validBits, 2, 16);
    case PixelFormat::UInt24: return std::clamp(validBits, 1, 24);
    case PixelFormat::Int24:  return std::clamp(validBits, 2, 24);
    case PixelFormat::UInt32: return std::clamp(validBits, 1, 32);
    case PixelFormat::Int32:  return std::clamp(validBits, 2, 32);
    default:                  return defBits;
    }
}

} // namespace

int pixelFormatCvType(PixelFormat fmt) noexcept {
    switch (fmt) {
    case PixelFormat::Gray8: return CV_8UC1;
    case PixelFormat::Gray16: return CV_16UC1;
    case PixelFormat::Int8:
        return CV_8SC1;
    case PixelFormat::Int16:
        return CV_16SC1;
    case PixelFormat::Int24:
    case PixelFormat::UInt24:
    case PixelFormat::Int32:
        return CV_32SC1;
    case PixelFormat::UInt32:
        return CV_32SC1;
    case PixelFormat::Float32: return CV_32FC1;
    case PixelFormat::Invalid: return -1;
    }
    return -1;
}

int pixelFormatBytesPerPixel(PixelFormat fmt) noexcept {
    switch (fmt) {
    case PixelFormat::Gray8: return 1;
    case PixelFormat::Gray16: return 2;
    case PixelFormat::Int8:
        return 1;
    case PixelFormat::Int16:
        return 2;
    case PixelFormat::UInt32:
    case PixelFormat::Int24:
    case PixelFormat::UInt24:
    case PixelFormat::Int32:
        return 4;
    case PixelFormat::Float32: return 4;
    case PixelFormat::Invalid: return 0;
    }
    return 0;
}

PixelFormat pixelFormatFromCvType(int cvType) noexcept {
    switch (cvType) {
    case CV_8UC1: return PixelFormat::Gray8;
    case CV_8SC1: return PixelFormat::Int8;
    case CV_16UC1: return PixelFormat::Gray16;
    case CV_16SC1: return PixelFormat::Int16;
    case CV_32SC1: return PixelFormat::Int32;
    case CV_32FC1: return PixelFormat::Float32;
    default: return PixelFormat::Invalid;
    }
}

PixelFormat pixelFormatFromQImage(QImage::Format fmt) noexcept {
    switch (fmt) {
    case QImage::Format_Grayscale8: return PixelFormat::Gray8;
    case QImage::Format_Grayscale16: return PixelFormat::Gray16;
    default: return PixelFormat::Invalid;
    }
}

std::uint64_t ImageBuffer::allocateBufferId() noexcept {
    return gNextBufferId.fetch_add(1, std::memory_order_relaxed);
}

bool ImageBuffer::isSignedFormat() const noexcept {
    if (!storage_) return false;
    switch (storage_->format) {
    case PixelFormat::Int8:
    case PixelFormat::Int16:
    case PixelFormat::Int24:
    case PixelFormat::Int32:
    case PixelFormat::Float32:
        return true;
    default:
        return false;
    }
}

io::RawPixelType ImageBuffer::toRawPixelType(PixelFormat fmt) noexcept {
    switch (fmt) {
    case PixelFormat::Gray8: return io::RawPixelType::UInt8;
    case PixelFormat::Int8: return io::RawPixelType::Int8;
    case PixelFormat::Gray16: return io::RawPixelType::UInt16;
    case PixelFormat::Int16: return io::RawPixelType::Int16;
    case PixelFormat::UInt24: return io::RawPixelType::UInt24;
    case PixelFormat::Int24: return io::RawPixelType::Int24;
    case PixelFormat::UInt32: return io::RawPixelType::UInt32;
    case PixelFormat::Int32: return io::RawPixelType::Int32;
    case PixelFormat::Float32: return io::RawPixelType::Float32;
    case PixelFormat::Invalid:
    default: return io::RawPixelType::UInt16;
    }
}

PixelFormat ImageBuffer::fromRawPixelType(io::RawPixelType t) noexcept {
    switch (t) {
    case io::RawPixelType::UInt8: return PixelFormat::Gray8;
    case io::RawPixelType::Int8: return PixelFormat::Int8;
    case io::RawPixelType::UInt16: return PixelFormat::Gray16;
    case io::RawPixelType::Int16: return PixelFormat::Int16;
    case io::RawPixelType::UInt24: return PixelFormat::UInt24;
    case io::RawPixelType::Int24: return PixelFormat::Int24;
    case io::RawPixelType::UInt32: return PixelFormat::UInt32;
    case io::RawPixelType::Int32: return PixelFormat::Int32;
    case io::RawPixelType::Float32: return PixelFormat::Float32;
    }
    return PixelFormat::Invalid;
}

double ImageBuffer::dynamicRangeMin() const noexcept {
    if (!storage_) return 0.0;
    if (native) return native->minimum();
    const int bits = clampValidBitsForFormat(storage_->format, storage_->validBits);
    switch (storage_->format) {
    case PixelFormat::Float32:
        return -static_cast<double>(std::numeric_limits<float>::max());
    case PixelFormat::Int8:
    case PixelFormat::Int16:
    case PixelFormat::Int24:
    case PixelFormat::Int32:
        return -std::ldexp(1.0, bits - 1);
    default:
        return 0.0;
    }
}

double ImageBuffer::dynamicRangeMax() const noexcept {
    if (!storage_) return 255.0;
    if (native) return native->maximum();
    const int bits = clampValidBitsForFormat(storage_->format, storage_->validBits);
    switch (storage_->format) {
    case PixelFormat::Gray8:
    case PixelFormat::Gray16:
    case PixelFormat::UInt24:
    case PixelFormat::UInt32:
        return std::ldexp(1.0, bits) - 1.0;
    case PixelFormat::Int8:
    case PixelFormat::Int16:
    case PixelFormat::Int24:
    case PixelFormat::Int32:
        return std::ldexp(1.0, bits - 1) - 1.0;
    case PixelFormat::Float32:
        return static_cast<double>(std::numeric_limits<float>::max());
    case PixelFormat::Invalid:
    default:
        return 65535.0;
    }
}

ImageBuffer ImageBuffer::fromNativePlane(io::NativePlane plane, IntensitySemantics semantics) {
    if (!plane || plane->width <= 0 || plane->height <= 0) return {};
    const PixelFormat fmt = fromRawPixelType(plane->type);
    const void *ptr = plane->nativeDataPtr();
    const std::size_t stride = plane->nativeRowStrideBytes();
    if (!ptr || fmt == PixelFormat::Invalid) return {};
    ImageBuffer buf = wrapExternalOwner(
        plane->width, plane->height, stride, fmt, plane->bits, semantics, ptr, plane);
    buf.native = std::move(plane);
    return buf;
}

ImageBuffer ImageBuffer::withNativeMetadata(const io::ImageDataDescriptor *templateMeta) const {
    if (isNull()) return {};
    ImageBuffer copy = *this;
    auto desc = std::make_shared<io::ImageDataDescriptor>();
    if (templateMeta) {
        desc->spacing = templateMeta->spacing;
        desc->origin = templateMeta->origin;
        desc->axes = templateMeta->axes;
        desc->positioned = templateMeta->positioned;
        desc->series = templateMeta->series;
        desc->unit = templateMeta->unit;
    }
    desc->type = toRawPixelType(format());
    desc->width = width();
    desc->height = height();
    desc->bits = clampValidBitsForFormat(format(), validBits());
    if (format() == PixelFormat::Gray8 || format() == PixelFormat::Gray16) {
        desc->counts = toQImage();
    } else if (static_cast<std::int64_t>(width()) * height() <= 16LL * 1024 * 1024) {
        const std::size_t rowBytes = static_cast<std::size_t>(width()) * static_cast<std::size_t>(desc->stride());
        desc->storage.resize(static_cast<qsizetype>(rowBytes * static_cast<std::size_t>(height())));
        for (int y = 0; y < height(); ++y) {
            std::memcpy(desc->storage.data() + static_cast<qsizetype>(static_cast<std::size_t>(y) * rowBytes),
                        constRowPtr(y), rowBytes);
        }
    } else {
        // Do not attach a NativePlane without valid pixel backing (avoids OOB value() reads on >16M px images)
        copy.native.reset();
        return copy;
    }
    // Keep commit/load O(1) on the UI thread for large images; ImageDocument computes
    // exact double-precision range/statistics asynchronously in the background.
    if (static_cast<std::int64_t>(width()) * height() <= 65536) {
        for (int y = 0; y < height(); ++y) {
            for (int x = 0; x < width(); ++x) {
                double v = 0.0;
                if (samplePixel(x, y, &v)) desc->observe(v);
            }
        }
    }
    copy.native = std::move(desc);
    return copy;
}

cv::Mat ImageBuffer::analysisMat() const {
    if (isNull()) return {};
    const PixelFormat fmt = format();
    if (fmt == PixelFormat::Gray8 || fmt == PixelFormat::Gray16 ||
        fmt == PixelFormat::Int8 || fmt == PixelFormat::Int16 ||
        fmt == PixelFormat::Int24 || fmt == PixelFormat::UInt24 ||
        fmt == PixelFormat::Int32 || fmt == PixelFormat::Float32) {
        return readOnlyMatView();
    }
    // UInt32 cannot fit in signed CV_32SC1 without wrapping values >= 2^31; use exact CV_64FC1!
    cv::Mat values(height(), width(), CV_64FC1);
    for (int y = 0; y < height(); ++y) {
        auto *dst = values.ptr<double>(y);
        const auto *src = reinterpret_cast<const std::uint32_t *>(constRowPtr(y));
        for (int x = 0; x < width(); ++x) {
            dst[x] = static_cast<double>(src[x]);
        }
    }
    return values;
}

cv::Mat ImageBuffer::readOnlyMatView() const {
    if (isNull()) return {};
    if (storage_->format == PixelFormat::UInt32) {
        return analysisMat();
    }
    return cv::Mat(storage_->height, storage_->width,
                   pixelFormatCvType(storage_->format),
                   const_cast<std::uint8_t *>(storage_->data),
                   storage_->strideBytes);
}

cv::Mat ImageBuffer::cloneToCvMat() const {
    if (isNull()) return {};
    return readOnlyMatView().clone();
}

QImage ImageBuffer::toQImage() const {
    if (isNull()) return {};
    if (storage_->format == PixelFormat::Gray8 || storage_->format == PixelFormat::Gray16) {
        const QImage::Format qFmt = (storage_->format == PixelFormat::Gray16)
                                        ? QImage::Format_Grayscale16
                                        : QImage::Format_Grayscale8;
        auto *holder = new std::shared_ptr<const Storage>(storage_);
        return QImage(
            storage_->data,
            storage_->width,
            storage_->height,
            static_cast<qsizetype>(storage_->strideBytes),
            qFmt,
            [](void *p) { delete static_cast<std::shared_ptr<const Storage> *>(p); },
            holder);
    }
    if (native && native->hasPixelData() && native->finite > 0) {
        return native->display();
    }
    // Map finite native range to 16-bit grayscale QImage for legacy QImage consumers
    const int w = storage_->width;
    const int h = storage_->height;
    double mn = std::numeric_limits<double>::infinity();
    double mx = -std::numeric_limits<double>::infinity();
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            double v = 0.0;
            if (samplePixel(x, y, &v) && std::isfinite(v)) {
                if (v < mn) mn = v;
                if (v > mx) mx = v;
            }
        }
    }
    QImage out(w, h, QImage::Format_Grayscale16);
    if (out.isNull()) return {};
    if (!std::isfinite(mn) || !std::isfinite(mx)) {
        out.fill(0);
        return out;
    }
    const bool unitFloat = (storage_->format == PixelFormat::Float32 && mx <= 1.0001 && mn >= -0.0001);
    const double lo = unitFloat ? 0.0 : mn;
    const double hi = unitFloat ? 1.0 : mx;
    const double span = (hi > lo) ? (hi - lo) : 1.0;
    const double invSpan = 65535.0 / span;
    for (int y = 0; y < h; ++y) {
        auto *dst = reinterpret_cast<quint16 *>(out.scanLine(y));
        for (int x = 0; x < w; ++x) {
            double v = 0.0;
            samplePixel(x, y, &v);
            if (!std::isfinite(v) || hi <= lo) {
                dst[x] = 0;
            } else {
                dst[x] = static_cast<quint16>(std::clamp((v - lo) * invSpan, 0.0, 65535.0) + 0.5);
            }
        }
    }
    return out;
}

bool ImageBuffer::samplePixel(int x, int y, double *outValue) const noexcept {
    if (isNull() || x < 0 || y < 0 || x >= storage_->width || y >= storage_->height) {
        return false;
    }
    const std::uint8_t *row = storage_->data + static_cast<std::size_t>(y) * storage_->strideBytes;
    double v = 0.0;
    switch (storage_->format) {
    case PixelFormat::Gray8:
        v = static_cast<double>(row[x]);
        break;
    case PixelFormat::Gray16:
        v = static_cast<double>(reinterpret_cast<const std::uint16_t *>(row)[x]);
        break;
    case PixelFormat::Float32:
        v = static_cast<double>(reinterpret_cast<const float *>(row)[x]);
        break;
    case PixelFormat::Int8:
        v = static_cast<double>(reinterpret_cast<const std::int8_t *>(row)[x]);
        break;
    case PixelFormat::Int16:
        v = static_cast<double>(reinterpret_cast<const std::int16_t *>(row)[x]);
        break;
    case PixelFormat::Int24:
    case PixelFormat::Int32:
        v = static_cast<double>(reinterpret_cast<const std::int32_t *>(row)[x]);
        break;
    case PixelFormat::UInt24:
    case PixelFormat::UInt32:
        v = static_cast<double>(reinterpret_cast<const std::uint32_t *>(row)[x]);
        break;
    case PixelFormat::Invalid:
        return false;
    }
    if (outValue) *outValue = v;
    return true;
}

ImageBuffer ImageBuffer::fromCvMatCopy(const cv::Mat &mat,
                                       int validBits,
                                       IntensitySemantics semantics) {
    if (mat.empty()) return {};
    cv::Mat mono = mat;
    if (mono.channels() != 1) {
        cv::cvtColor(mono, mono, cv::COLOR_BGR2GRAY);
    }
    PixelFormat fmt = pixelFormatFromCvType(mono.type());
    if (fmt == PixelFormat::Invalid) {
        cv::Mat tmp;
        if (mono.depth() == CV_16S || mono.depth() == CV_32S) {
            mono.convertTo(tmp, CV_16U);
            fmt = PixelFormat::Gray16;
        } else if (mono.depth() == CV_64F) {
            mono.convertTo(tmp, CV_32F);
            fmt = PixelFormat::Float32;
        } else {
            mono.convertTo(tmp, CV_8U);
            fmt = PixelFormat::Gray8;
        }
        mono = std::move(tmp);
    }
    auto owned = std::make_shared<cv::Mat>(mono.clone());
    const int cols = owned->cols;
    const int rows = owned->rows;
    const std::size_t stride = owned->step[0];
    const void *data = owned->data;
    const int bits = validBits > 0 ? validBits : defaultValidBitsForFormat(fmt);
    return wrapExternalOwner(cols, rows, stride, fmt, bits, semantics,
                             data, std::move(owned));
}

ImageBuffer ImageBuffer::fromCvMatMove(cv::Mat &&mat,
                                       int validBits,
                                       IntensitySemantics semantics) {
    if (mat.empty()) return {};
    const PixelFormat fmt = pixelFormatFromCvType(mat.type());
    if (fmt == PixelFormat::Invalid || mat.u == nullptr || mat.u->refcount != 1) {
        return fromCvMatCopy(mat, validBits, semantics);
    }
    auto owned = std::make_shared<cv::Mat>(std::move(mat));
    const int cols = owned->cols;
    const int rows = owned->rows;
    const std::size_t stride = owned->step[0];
    const void *data = owned->data;
    const int bits = validBits > 0 ? validBits : defaultValidBitsForFormat(fmt);
    return wrapExternalOwner(cols, rows, stride, fmt, bits, semantics,
                             data, std::move(owned));
}

ImageBuffer ImageBuffer::fromQImage(const QImage &image,
                                    int validBits,
                                    IntensitySemantics semantics) {
    if (image.isNull()) return {};
    QImage normalized = image;
    PixelFormat fmt = pixelFormatFromQImage(normalized.format());
    if (fmt == PixelFormat::Invalid) {
        normalized = normalized.convertToFormat(QImage::Format_Grayscale8);
        fmt = PixelFormat::Gray8;
    }
    // Own a detached QImage handle (copy-on-write refcount keeps buffer immutable)
    auto owned = std::make_shared<QImage>(std::move(normalized));
    const int w = owned->width();
    const int h = owned->height();
    const std::size_t stride = static_cast<std::size_t>(owned->bytesPerLine());
    const void *data = owned->constBits();
    const int bits = validBits > 0 ? validBits : defaultValidBitsForFormat(fmt);
    return wrapExternalOwner(w, h, stride, fmt, bits, semantics, data, std::move(owned));
}

ImageBuffer ImageBuffer::wrapExternalOwner(int width,
                                           int height,
                                           std::size_t strideBytes,
                                           PixelFormat format,
                                           int validBits,
                                           IntensitySemantics semantics,
                                           const void *data,
                                           std::shared_ptr<const void> owner) {
    if (width <= 0 || height <= 0 || !data || !owner || format == PixelFormat::Invalid) {
        return {};
    }
    const std::size_t minStride =
        static_cast<std::size_t>(width) * static_cast<std::size_t>(pixelFormatBytesPerPixel(format));
    if (strideBytes < minStride) {
        return {};
    }
    auto st = std::make_shared<Storage>();
    st->id = allocateBufferId();
    st->width = width;
    st->height = height;
    st->strideBytes = strideBytes;
    st->format = format;
    st->validBits = clampValidBitsForFormat(format, validBits);
    st->semantics = semantics;
    st->data = static_cast<const std::uint8_t *>(data);
    st->owner = std::move(owner);
    return ImageBuffer(std::move(st));
}

ImageBuffer ImageBuffer::wrapMono16Owner(int width,
                                         int height,
                                         int validBits,
                                         std::shared_ptr<const std::vector<std::uint16_t>> pixels,
                                         IntensitySemantics semantics) {
    if (!pixels || width <= 0 || height <= 0) return {};
    const std::size_t needed = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    if (pixels->size() < needed) return {};
    const void *ptr = pixels->data();
    return wrapExternalOwner(width, height,
                             static_cast<std::size_t>(width) * sizeof(std::uint16_t),
                             PixelFormat::Gray16,
                             std::clamp(validBits, 8, 16),
                             semantics,
                             ptr,
                             std::move(pixels));
}

// ============================================================================
// ScratchBufferPool
// ============================================================================

ScratchBufferPool::Lease::Lease(Lease &&other) noexcept
    : pool_(other.pool_), mat_(std::move(other.mat_)), bytes_(other.bytes_) {
    other.pool_ = nullptr;
    other.bytes_ = 0;
}

ScratchBufferPool::Lease &ScratchBufferPool::Lease::operator=(Lease &&other) noexcept {
    if (this != &other) {
        reset();
        pool_ = other.pool_;
        mat_ = std::move(other.mat_);
        bytes_ = other.bytes_;
        other.pool_ = nullptr;
        other.bytes_ = 0;
    }
    return *this;
}

ScratchBufferPool::Lease::~Lease() {
    reset();
}

ImageBuffer ScratchBufferPool::Lease::releaseToImageBuffer(int validBits,
                                                           IntensitySemantics semantics) {
    if (pool_) {
        pool_->accountDetached(bytes_);
        pool_ = nullptr;
    }
    bytes_ = 0;
    if (mat_.empty()) return {};
    return ImageBuffer::fromCvMatMove(std::move(mat_), validBits, semantics);
}

void ScratchBufferPool::Lease::reset() {
    if (pool_) {
        if (!mat_.empty()) {
            pool_->recycle(std::move(mat_), bytes_);
        } else {
            pool_->accountDetached(bytes_);
        }
    } else {
        mat_.release();
    }
    pool_ = nullptr;
    bytes_ = 0;
}

ScratchBufferPool &ScratchBufferPool::instance() {
    static ScratchBufferPool pool;
    return pool;
}

ScratchBufferPool::ScratchBufferPool(std::size_t maxIdleBytes,
                                     std::size_t maxSinglePooledBytes)
    : maxIdleBytes_(maxIdleBytes),
      maxSinglePooledBytes_(maxSinglePooledBytes) {}

ScratchBufferPool::Lease ScratchBufferPool::acquire(int rows, int cols, int cvType) {
    if (rows <= 0 || cols <= 0) return {};
    const std::size_t elemSize = static_cast<std::size_t>(CV_ELEM_SIZE(cvType));
    const std::size_t bytes =
        static_cast<std::size_t>(rows) * static_cast<std::size_t>(cols) * elemSize;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = idle_.begin(); it != idle_.end(); ++it) {
            if (it->rows == rows && it->cols == cols && it->cvType == cvType) {
                cv::Mat reused = std::move(it->mat);
                idleBytes_ -= it->bytes;
                idle_.erase(it);
                activeBytes_ += bytes;
                ++activeCount_;
                ++hits_;
                return Lease(this, std::move(reused), bytes);
            }
        }
        ++misses_;
    }

    cv::Mat fresh(rows, cols, cvType);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        activeBytes_ += bytes;
        ++activeCount_;
    }
    return Lease(this, std::move(fresh), bytes);
}

void ScratchBufferPool::recycle(cv::Mat mat, std::size_t bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (activeBytes_ >= bytes) activeBytes_ -= bytes;
    else activeBytes_ = 0;
    if (activeCount_ > 0) --activeCount_;

    const std::size_t actualBytes =
        (!mat.empty() && mat.rows > 0 && mat.cols > 0)
            ? static_cast<std::size_t>(mat.rows) * static_cast<std::size_t>(mat.cols) *
                  static_cast<std::size_t>(mat.elemSize())
            : 0;
    // Oversized, non-contiguous, or externally-shared buffers are released immediately
    const bool uniqueOwner = (mat.u != nullptr && mat.u->refcount == 1 && mat.isContinuous());
    if (!uniqueOwner || actualBytes == 0 || actualBytes > maxSinglePooledBytes_ ||
        actualBytes > maxIdleBytes_) {
        ++oversizedReleases_;
        return; // mat destroyed outside idle pool
    }

    idle_.push_back({mat.rows, mat.cols, mat.type(), actualBytes, std::move(mat)});
    idleBytes_ += actualBytes;
    trimLocked();
}

void ScratchBufferPool::accountDetached(std::size_t bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (activeBytes_ >= bytes) activeBytes_ -= bytes;
    else activeBytes_ = 0;
    if (activeCount_ > 0) --activeCount_;
}

void ScratchBufferPool::trimLocked() {
    while (idleBytes_ > maxIdleBytes_ && !idle_.empty()) {
        idleBytes_ -= idle_.front().bytes;
        idle_.erase(idle_.begin());
    }
}

void ScratchBufferPool::clearIdle() {
    std::lock_guard<std::mutex> lock(mutex_);
    idle_.clear();
    idleBytes_ = 0;
}

void ScratchBufferPool::setMaxIdleBytes(std::size_t maxIdleBytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    maxIdleBytes_ = maxIdleBytes;
    trimLocked();
}

std::size_t ScratchBufferPool::maxIdleBytes() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return maxIdleBytes_;
}

ScratchBufferPool::Stats ScratchBufferPool::stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return {idleBytes_, activeBytes_, idle_.size(), activeCount_, hits_, misses_, oversizedReleases_};
}

} // namespace ct::imaging
