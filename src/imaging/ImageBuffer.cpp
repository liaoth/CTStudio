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
    case PixelFormat::Float32: return 16;
    case PixelFormat::Invalid: return 0;
    }
    return 0;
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
        return CV_64FC1;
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
        return 8;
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
    case CV_16UC1: return PixelFormat::Gray16;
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

double ImageBuffer::dynamicRangeMax() const noexcept {
    if (!storage_) return 255.0;
    if (storage_->format == PixelFormat::Gray8) return 255.0;
    if (storage_->format == PixelFormat::Gray16) {
        const int bits = std::clamp(storage_->validBits, 8, 16);
        return static_cast<double>((1U << bits) - 1U);
    }
    return 65535.0;
}

cv::Mat ImageBuffer::analysisMat() const {
    if (!native || !native->counts.isNull())
        return readOnlyMatView();
    cv::Mat values(height(), width(), CV_64F);
    for (int y = 0; y < height(); ++y) {
        auto *row = values.ptr<double>(y);
        for (int x = 0; x < width(); ++x)
            row[x] = native->value(x, y);
    }
    return values;
}

cv::Mat ImageBuffer::readOnlyMatView() const {
    if (isNull()) return {};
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
        // Retain shared_ptr<const Storage> inside QImage cleanup so QImage stays safe
        // even after this ImageBuffer handle is destroyed; Qt CoW detaches if mutated.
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
    // Float32: convert explicitly with clamping to 16-bit grayscale (never silent 8-bit saturation!)
    const cv::Mat f32 = readOnlyMatView();
    double mn = 0.0, mx = 0.0;
    cv::minMaxLoc(f32, &mn, &mx);
    cv::Mat u16;
    if (mx <= 1.0001 && mn >= -0.0001) {
        cv::Mat clamped;
        cv::threshold(f32, clamped, 0.0, 0.0, cv::THRESH_TOZERO);
        cv::threshold(clamped, clamped, 1.0, 1.0, cv::THRESH_TRUNC);
        clamped.convertTo(u16, CV_16U, 65535.0);
    } else {
        cv::Mat clamped;
        cv::threshold(f32, clamped, 0.0, 0.0, cv::THRESH_TOZERO);
        cv::threshold(clamped, clamped, 65535.0, 65535.0, cv::THRESH_TRUNC);
        clamped.convertTo(u16, CV_16U);
    }
    return proc::cvMatToQImageCopy(u16);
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
        v = reinterpret_cast<const qint8 *>(row)[x];
        break;
    case PixelFormat::Int16:
        v = reinterpret_cast<const qint16 *>(row)[x];
        break;
    case PixelFormat::Int24:
    case PixelFormat::UInt24:
    case PixelFormat::Int32:
        v = reinterpret_cast<const qint32 *>(row)[x];
        break;
    case PixelFormat::UInt32:
        v = reinterpret_cast<const double *>(row)[x];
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
    st->validBits = validBits > 0 ? validBits : defaultValidBitsForFormat(format);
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
