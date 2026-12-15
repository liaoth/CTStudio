#pragma once

// Reference-counted immutable pixel buffer owner & bounded scratch pool for
// CTStudio's widget-free CPU imaging pipeline (ct_image_pipeline).
// Strictly Qt6::Core / Qt6::Gui / OpenCV only — NO QWidget, ADS, or SDK headers!

#include <QImage>
#include "io/ImageDataDescriptor.h"
#include <QSize>
#include <QString>

#include <opencv2/core.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace ct::imaging {

enum class PixelFormat : int {
    Invalid = 0,
    Gray8 = 1,  // CV_8UC1
    Gray16 = 2, // CV_16UC1
    Float32 = 3,
    Int8,
    Int16,
    UInt24,
    Int24,
    UInt32,
    Int32
};

enum class IntensitySemantics : int {
    RawDetectorCounts = 0, // Uncalibrated detector ADU / raw integer counts
    NormalizedLinear = 1,  // Calibrated / processed linear grayscale
    AttenuationLog = 2,    // Log-attenuation / HDR compressed
    DisplayQuantized = 3   // 8-bit display-mapped luminance
};

int pixelFormatCvType(PixelFormat fmt) noexcept;
int pixelFormatBytesPerPixel(PixelFormat fmt) noexcept;
PixelFormat pixelFormatFromCvType(int cvType) noexcept;
PixelFormat pixelFormatFromQImage(QImage::Format fmt) noexcept;

// ============================================================================
// ImageBuffer — Immutable Reference-Counted Pixel Owner
// ============================================================================
// Multiple ImageDocument snapshots, undo commands, background jobs, and live
// preview bundles can share the same underlying pixel allocation safely without
// deep copies. External acquisition buffers (e.g., std::shared_ptr<const
// std::vector<std::uint16_t>>) can be wrapped zero-copy by retaining their owner.
class ImageBuffer final {
public:
    ImageBuffer() = default;
    io::NativePlane native;
    PixelFormat sourceFormat() const noexcept {
        if (!native)
            return format();
        constexpr PixelFormat formats[] = {PixelFormat::Gray8,   PixelFormat::Gray16, PixelFormat::Int16,
                                           PixelFormat::Float32, PixelFormat::Int8,   PixelFormat::UInt24,
                                           PixelFormat::Int24,   PixelFormat::UInt32, PixelFormat::Int32};
        return formats[int(native->type)];
    }
    cv::Mat analysisMat() const;
    bool sampleOriginal(int x, int y, double *v) const {
        if (!native)
            return samplePixel(x, y, v);
        if (x < 0 || y < 0 || x >= width() || y >= height())
            return false;
        if (v)
            *v = native->value(x, y);
        return true;
    }

    bool isNull() const noexcept { return !storage_ || storage_->data == nullptr || storage_->width <= 0 || storage_->height <= 0; }
    explicit operator bool() const noexcept { return !isNull(); }

    std::uint64_t bufferId() const noexcept { return storage_ ? storage_->id : 0; }
    int width() const noexcept { return storage_ ? storage_->width : 0; }
    int height() const noexcept { return storage_ ? storage_->height : 0; }
    QSize size() const noexcept { return QSize(width(), height()); }
    std::size_t strideBytes() const noexcept { return storage_ ? storage_->strideBytes : 0; }
    PixelFormat format() const noexcept { return storage_ ? storage_->format : PixelFormat::Invalid; }
    int cvType() const noexcept { return pixelFormatCvType(format()); }
    int validBits() const noexcept { return storage_ ? storage_->validBits : 0; }
    IntensitySemantics semantics() const noexcept {
        return storage_ ? storage_->semantics : IntensitySemantics::RawDetectorCounts;
    }
    std::size_t byteCount() const noexcept {
        return storage_ ? storage_->strideBytes * static_cast<std::size_t>(storage_->height) : 0;
    }
    double dynamicRangeMin() const noexcept;
    double dynamicRangeMax() const noexcept;
    bool isSignedFormat() const noexcept;
    bool isFloatFormat() const noexcept { return format() == PixelFormat::Float32; }
    static io::RawPixelType toRawPixelType(PixelFormat fmt) noexcept;
    static PixelFormat fromRawPixelType(io::RawPixelType t) noexcept;
    static ImageBuffer fromNativePlane(
        io::NativePlane plane,
        IntensitySemantics semantics = IntensitySemantics::RawDetectorCounts);
    ImageBuffer withNativeMetadata(const io::ImageDataDescriptor *templateMeta = nullptr) const;

    const std::uint8_t *rawBytes() const noexcept { return storage_ ? storage_->data : nullptr; }
    const std::uint8_t *constRowPtr(int y) const noexcept {
        if (!storage_ || y < 0 || y >= storage_->height) return nullptr;
        return storage_->data + static_cast<std::size_t>(y) * storage_->strideBytes;
    }

    // Zero-copy read-only cv::Mat view (caller MUST NOT write through this view!).
    // Keeps a non-owning header; caller must ensure this ImageBuffer outlives the Mat
    // (or hold a copy of ImageBuffer alongside the Mat).
    cv::Mat readOnlyMatView() const;

    // Deep-copied writable cv::Mat (safe for algorithms that mutate input or require Mat ownership).
    cv::Mat cloneToCvMat() const;

    // Zero-copy QImage view for Gray8 / Gray16 that keeps storage_ alive inside QImage cleanup.
    // For Float32, converts with explicit range scaling to Gray16.
    QImage toQImage() const;

    // Read single pixel intensity in native domain (returns false if out of bounds).
    bool samplePixel(int x, int y, double *outValue) const noexcept;

    // Factories:
    // 1. Copy from cv::Mat (supports CV_8UC1, CV_16UC1, CV_32FC1).
    static ImageBuffer fromCvMatCopy(
        const cv::Mat &mat,
        int validBits = 0,
        IntensitySemantics semantics = IntensitySemantics::NormalizedLinear);

    // 2. Adopt owned cv::Mat without copy if single-channel 8U/16U/32F and refcounted.
    static ImageBuffer fromCvMatMove(
        cv::Mat &&mat,
        int validBits = 0,
        IntensitySemantics semantics = IntensitySemantics::NormalizedLinear);

    // 3. Wrap QImage (Grayscale8 / Grayscale16 zero-copy via QImage refcount; others normalized).
    static ImageBuffer fromQImage(
        const QImage &image,
        int validBits = 0,
        IntensitySemantics semantics = IntensitySemantics::RawDetectorCounts);

    // 4. Zero-copy external owner wrap (e.g., acquisition PreviewImagePacket shared_ptr<const vector<uint16_t>>).
    static ImageBuffer wrapExternalOwner(
        int width,
        int height,
        std::size_t strideBytes,
        PixelFormat format,
        int validBits,
        IntensitySemantics semantics,
        const void *data,
        std::shared_ptr<const void> owner);

    // Convenience overload for mono16 acquisition frame vectors.
    static ImageBuffer wrapMono16Owner(
        int width,
        int height,
        int validBits,
        std::shared_ptr<const std::vector<std::uint16_t>> pixels,
        IntensitySemantics semantics = IntensitySemantics::RawDetectorCounts);

    // Allocate freshly owned writable buffer, fill via callback, and seal as immutable ImageBuffer.
    template <typename FillFn>
    static ImageBuffer createFilled(int width,
                                    int height,
                                    PixelFormat format,
                                    int validBits,
                                    IntensitySemantics semantics,
                                    FillFn &&fillFn) {
        if (width <= 0 || height <= 0 || format == PixelFormat::Invalid) return {};
        const int bpp = pixelFormatBytesPerPixel(format);
        const std::size_t stride = static_cast<std::size_t>(width) * static_cast<std::size_t>(bpp);
        auto owned = std::make_shared<std::vector<std::uint8_t>>(stride * static_cast<std::size_t>(height));
        cv::Mat writable(height, width, pixelFormatCvType(format), owned->data(), stride);
        fillFn(writable);
        const void *ptr = owned->data();
        return wrapExternalOwner(width, height, stride, format, validBits, semantics,
                                 ptr, std::move(owned));
    }

private:
    struct Storage {
        std::uint64_t id = 0;
        int width = 0;
        int height = 0;
        std::size_t strideBytes = 0;
        PixelFormat format = PixelFormat::Invalid;
        int validBits = 16;
        IntensitySemantics semantics = IntensitySemantics::RawDetectorCounts;
        const std::uint8_t *data = nullptr;
        std::shared_ptr<const void> owner;
    };

    explicit ImageBuffer(std::shared_ptr<const Storage> storage)
        : storage_(std::move(storage)) {}

    static std::uint64_t allocateBufferId() noexcept;
    std::shared_ptr<const Storage> storage_;
};

// ============================================================================
// ScratchBufferPool — Bounded Global Idle Scratch Pool (Default Cap: 256 MiB)
// ============================================================================
// Active job scratch memory and document history memory are accounted separately.
// Oversized allocations (> maxSinglePooledBytes) are released immediately on
// handle destruction instead of hogging idle pool space.
class ScratchBufferPool final {
public:
    static constexpr std::size_t kDefaultMaxIdleBytes = 256ULL * 1024ULL * 1024ULL;
    static constexpr std::size_t kDefaultMaxSinglePooledBytes = 64ULL * 1024ULL * 1024ULL;

    struct Stats {
        std::size_t idleBytes = 0;
        std::size_t activeBytes = 0;
        std::size_t idleBuffers = 0;
        std::size_t activeBuffers = 0;
        std::uint64_t hits = 0;
        std::uint64_t misses = 0;
        std::uint64_t oversizedReleases = 0;
    };

    class Lease final {
    public:
        Lease() = default;
        Lease(Lease &&other) noexcept;
        Lease &operator=(Lease &&other) noexcept;
        Lease(const Lease &) = delete;
        Lease &operator=(const Lease &) = delete;
        ~Lease();

        bool valid() const noexcept { return !mat_.empty(); }
        cv::Mat &mat() noexcept { return mat_; }
        const cv::Mat &mat() const noexcept { return mat_; }
        std::size_t bytes() const noexcept { return bytes_; }

        // Detach the Mat from the pool so it becomes an immutable ImageBuffer
        // without copying (pool activeBytes is decremented; buffer is not recycled).
        ImageBuffer releaseToImageBuffer(int validBits = 0,
                                         IntensitySemantics semantics = IntensitySemantics::NormalizedLinear);

        void reset();

    private:
        friend class ScratchBufferPool;
        Lease(ScratchBufferPool *pool, cv::Mat mat, std::size_t bytes) noexcept
            : pool_(pool), mat_(std::move(mat)), bytes_(bytes) {}

        ScratchBufferPool *pool_ = nullptr;
        cv::Mat mat_;
        std::size_t bytes_ = 0;
    };

    static ScratchBufferPool &instance();

    explicit ScratchBufferPool(std::size_t maxIdleBytes = kDefaultMaxIdleBytes,
                               std::size_t maxSinglePooledBytes = kDefaultMaxSinglePooledBytes);

    Lease acquire(int rows, int cols, int cvType);
    void clearIdle();
    void setMaxIdleBytes(std::size_t maxIdleBytes);
    std::size_t maxIdleBytes() const noexcept;
    Stats stats() const;

private:
    void recycle(cv::Mat mat, std::size_t bytes);
    void accountDetached(std::size_t bytes);
    void trimLocked();

    struct Entry {
        int rows = 0;
        int cols = 0;
        int cvType = 0;
        std::size_t bytes = 0;
        cv::Mat mat;
    };

    mutable std::mutex mutex_;
    std::size_t maxIdleBytes_ = kDefaultMaxIdleBytes;
    std::size_t maxSinglePooledBytes_ = kDefaultMaxSinglePooledBytes;
    std::size_t idleBytes_ = 0;
    std::size_t activeBytes_ = 0;
    std::size_t activeCount_ = 0;
    std::uint64_t hits_ = 0;
    std::uint64_t misses_ = 0;
    std::uint64_t oversizedReleases_ = 0;
    std::vector<Entry> idle_;
};

} // namespace ct::imaging
