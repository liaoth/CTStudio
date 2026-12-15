#pragma once

// Widget-free background display mapping, histogram, 1D line profile, 2D FFT
// spectrum preview, and metrology recomputation service for CTStudio.
// All async requests execute on ImageProcessingRuntime's InteractiveAnalysis
// lane (preempting BackgroundBatch) with per-target coalescing so pan/zoom
// reuse cached display images and W/L/Gamma drags coalesce cleanly without
// recomputing unrelated statistics.
// Strictly Qt6::Core / Qt6::Gui / OpenCV only — NO QWidget, ADS, or SDK headers!

#include "imaging/ImageBuffer.h"
#include "imaging/ImageDocument.h"
#include "imaging/ImageProcessingRuntime.h"
#include "processing/FrequencyAndMultiImage.h"
#include "processing/MetrologyFramework.h"

#include <QImage>
#include <QObject>
#include <QPointF>
#include <QPointer>
#include <QString>

#include <cstdint>
#include <functional>
#include <optional>
#include <vector>

namespace ct::imaging {

struct DisplayMappingParams {
    double center = 32768.0;
    double width = 65536.0;
    double gamma = 1.0;
    bool invert = false;

    bool operator==(const DisplayMappingParams &o) const noexcept;
    bool operator!=(const DisplayMappingParams &o) const noexcept { return !(*this == o); }
};

struct PreparedDisplayResult {
    std::uint64_t bufferId = 0;
    std::uint64_t contentVersion = 0;
    std::uint64_t mappingGeneration = 0;
    DisplayMappingParams mapping;
    QImage displayImage;
    CachedBufferStats stats;
    bool hasStats = false;
    bool ok = false;
};

struct PreparedMetrologyResult {
    std::uint64_t bufferId = 0;
    std::uint64_t metrologyInputVersion = 0;
    std::uint64_t metrologyGeneration = 0;
    std::vector<proc::MeasurementItem> items;
    bool ok = false;
};

struct PreparedHistogramResult {
    std::uint64_t bufferId = 0;
    std::uint64_t requestGeneration = 0;
    bool valid = false;
    bool usingRoi = false;
    QString scopeLabel;
    double rangeMin = 0.0;
    double rangeMax = 65535.0;
    double minVal = 0.0;
    double maxVal = 0.0;
    double meanVal = 0.0;
    double stdDev = 0.0;
    double medianVal = 0.0;
    double p05Val = 0.0;
    double p95Val = 0.0;
    double saturatedRatio = 0.0;
    std::vector<std::uint32_t> bins;
};

struct PreparedProfileResult {
    std::uint64_t bufferId = 0;
    std::uint64_t requestGeneration = 0;
    proc::LineProfileData profile;
};

struct PreparedFftSpectrumResult {
    std::uint64_t bufferId = 0;
    std::uint64_t requestGeneration = 0;
    proc::FftSpectrumPreview preview;
};

class DisplayPreparationService final {
public:
    // Pure thread-safe CPU helpers (usable on LivePreviewPipeline & worker threads)
    static QImage renderDisplayImage(const ImageBuffer &buffer,
                                     const DisplayMappingParams &params);

    // Compute auto window/level (percentile clipping) on an immutable ImageBuffer
    static DisplayMappingParams computeAutoWindowLevel(const ImageBuffer &buffer,
                                                       double lowPct = 0.005,
                                                       double highPct = 0.995,
                                                       double gamma = 1.0,
                                                       bool invert = false);

    // Compute all measurements + CNR against an immutable ImageBuffer
    static std::vector<proc::MeasurementItem> computeMeasurementsSync(
        const ImageBuffer &buffer,
        std::vector<proc::MeasurementItem> items,
        const proc::EdgeDetectOptions &edgeOpts,
        std::uint64_t cnrReferenceId);

    // Compute detailed full-image or ROI histogram on an immutable ImageBuffer
    static PreparedHistogramResult computeDetailedHistogramSync(
        const ImageBuffer &buffer,
        int numBins,
        const std::optional<proc::MeasurementItem> &roi,
        const CachedBufferStats *cachedFullStats = nullptr);

    // Async coalesced requests dispatched on ImageProcessingRuntime (InteractiveAnalysis lane)
    static JobHandle requestDisplayMapping(
        ImageProcessingRuntime &runtime,
        std::uint64_t documentInstanceId,
        std::uint64_t contentVersion,
        std::uint64_t mappingGeneration,
        ImageBuffer buffer,
        DisplayMappingParams params,
        QPointer<QObject> receiver,
        std::function<void(PreparedDisplayResult)> onReady,
        bool computeStats = false);

    static JobHandle requestMetrologyRecompute(
        ImageProcessingRuntime &runtime,
        std::uint64_t documentInstanceId,
        std::uint64_t metrologyGeneration,
        ImageBuffer buffer,
        std::vector<proc::MeasurementItem> items,
        proc::EdgeDetectOptions edgeOpts,
        std::uint64_t cnrReferenceId,
        QPointer<QObject> receiver,
        std::function<void(PreparedMetrologyResult)> onReady,
        std::uint64_t metrologyInputVersion = 0);

    static JobHandle requestDetailedHistogram(
        ImageProcessingRuntime &runtime,
        std::uint64_t documentInstanceId,
        std::uint64_t requestGeneration,
        ImageBuffer buffer,
        int numBins,
        std::optional<proc::MeasurementItem> roi,
        QPointer<QObject> receiver,
        std::function<void(PreparedHistogramResult)> onReady);

    static JobHandle requestLineProfile(
        ImageProcessingRuntime &runtime,
        std::uint64_t documentInstanceId,
        std::uint64_t requestGeneration,
        ImageBuffer buffer,
        QPointF p1,
        QPointF p2,
        int bandWidthPx,
        double pixelSpacingMm,
        QPointer<QObject> receiver,
        std::function<void(PreparedProfileResult)> onReady);

    static JobHandle requestFftSpectrumPreview(
        ImageProcessingRuntime &runtime,
        std::uint64_t documentInstanceId,
        std::uint64_t requestGeneration,
        ImageBuffer buffer,
        QPointer<QObject> receiver,
        std::function<void(PreparedFftSpectrumResult)> onReady,
        bool logScale = true);
};

} // namespace ct::imaging
