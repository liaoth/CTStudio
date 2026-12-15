#include "imaging/DisplayPreparationService.h"

#include <opencv2/core.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace ct::imaging {

bool DisplayMappingParams::operator==(const DisplayMappingParams &o) const noexcept {
    return std::abs(center - o.center) < 1e-9 &&
           std::abs(width - o.width) < 1e-9 &&
           std::abs(gamma - o.gamma) < 1e-9 &&
           invert == o.invert;
}

QImage DisplayPreparationService::renderDisplayImage(const ImageBuffer &buffer,
                                                     const DisplayMappingParams &params) {
    if (buffer.isNull()) return {};

    const PixelFormat fmt = buffer.format();
    const bool isLutFormat = (fmt == PixelFormat::Gray8 || fmt == PixelFormat::Gray16);
    if (fmt == PixelFormat::Gray8 && !params.invert && std::abs(params.gamma - 1.0) < 1e-9 &&
        std::abs(params.center - 127.5) < 1e-6 &&
        std::abs(params.width - 256.0) < 1e-6) {
        return buffer.toQImage();
    }

    const int w = buffer.width();
    const int h = buffer.height();
    QImage out(w, h, QImage::Format_Grayscale8);
    if (out.isNull()) return {};

    uchar *outBase = out.bits();
    const std::ptrdiff_t outStride = out.bytesPerLine();
    const int numStripes = (w * h >= 65536) ? std::max(1, std::min(h, cv::getNumThreads() * 2)) : 1;
    const int rowsPerStripe = (h + numStripes - 1) / numStripes;
    const double invGamma = 1.0 / std::max(0.05, params.gamma);
    const bool unitGamma = std::abs(params.gamma - 1.0) < 1e-9;

    if (isLutFormat) {
        const int maximum = (fmt == PixelFormat::Gray16) ? 65535 : 255;
        auto lutScratch = ScratchBufferPool::instance().acquire(1, maximum + 1, CV_8UC1);
        const double safeWidth = std::max(1.0, params.width);
        const double low = params.center - safeWidth * 0.5;
        const double invWidth = 1.0 / safeWidth;

        quint8 *lutPtr = lutScratch.mat().ptr<quint8>(0);
        for (int value = 0; value <= maximum; ++value) {
            double mapped = (static_cast<double>(value) - low) * invWidth;
            if (mapped <= 0.0) {
                mapped = 0.0;
            } else if (mapped >= 1.0) {
                mapped = 1.0;
            } else if (!unitGamma) {
                mapped = std::pow(mapped, invGamma);
            }
            if (params.invert) {
                mapped = 1.0 - mapped;
            }
            lutPtr[value] = static_cast<quint8>(mapped * 255.0 + 0.5);
        }

        const quint8 *lutRead = lutPtr;
        auto processLutStripe = [&](int y0, int y1) {
            for (int y = y0; y < y1; ++y) {
                quint8 *dst = outBase + static_cast<std::ptrdiff_t>(y) * outStride;
                const std::uint8_t *srcRaw = buffer.constRowPtr(y);
                if (fmt == PixelFormat::Gray16) {
                    const auto *in = reinterpret_cast<const std::uint16_t *>(srcRaw);
                    for (int x = 0; x < w; ++x) dst[x] = lutRead[in[x]];
                } else {
                    for (int x = 0; x < w; ++x) dst[x] = lutRead[srcRaw[x]];
                }
            }
        };

        if (numStripes <= 1) {
            processLutStripe(0, h);
        } else {
            cv::parallel_for_(cv::Range(0, numStripes), [&](const cv::Range &range) {
                for (int s = range.start; s < range.end; ++s) {
                    const int y0 = s * rowsPerStripe;
                    const int y1 = std::min(h, y0 + rowsPerStripe);
                    if (y0 < y1) processLutStripe(y0, y1);
                }
            });
        }
        return out;
    }

    // Direct native double-precision mapping for Int8, Int16, Int24, UInt24, Int32, UInt32, Float32
    const double safeWidth = std::max(fmt == PixelFormat::Float32 ? 1e-9 : 1.0, params.width);
    const double low = params.center - safeWidth * 0.5;
    const double invWidth = 1.0 / safeWidth;
    const quint8 invalidByte = params.invert ? 255 : 0;

    auto mapVal = [=](double v) noexcept -> quint8 {
        if (!std::isfinite(v)) return invalidByte;
        double mapped = (v - low) * invWidth;
        if (mapped <= 0.0) {
            mapped = 0.0;
        } else if (mapped >= 1.0) {
            mapped = 1.0;
        } else if (!unitGamma) {
            mapped = std::pow(mapped, invGamma);
        }
        if (params.invert) mapped = 1.0 - mapped;
        return static_cast<quint8>(mapped * 255.0 + 0.5);
    };

    auto processNativeStripe = [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            quint8 *dst = outBase + static_cast<std::ptrdiff_t>(y) * outStride;
            const std::uint8_t *srcRaw = buffer.constRowPtr(y);
            switch (fmt) {
            case PixelFormat::Int8: {
                const auto *in = reinterpret_cast<const std::int8_t *>(srcRaw);
                for (int x = 0; x < w; ++x) dst[x] = mapVal(static_cast<double>(in[x]));
                break;
            }
            case PixelFormat::Int16: {
                const auto *in = reinterpret_cast<const std::int16_t *>(srcRaw);
                for (int x = 0; x < w; ++x) dst[x] = mapVal(static_cast<double>(in[x]));
                break;
            }
            case PixelFormat::Int24:
            case PixelFormat::Int32: {
                const auto *in = reinterpret_cast<const std::int32_t *>(srcRaw);
                for (int x = 0; x < w; ++x) dst[x] = mapVal(static_cast<double>(in[x]));
                break;
            }
            case PixelFormat::UInt24:
            case PixelFormat::UInt32: {
                const auto *in = reinterpret_cast<const std::uint32_t *>(srcRaw);
                for (int x = 0; x < w; ++x) dst[x] = mapVal(static_cast<double>(in[x]));
                break;
            }
            case PixelFormat::Float32: {
                const auto *in = reinterpret_cast<const float *>(srcRaw);
                for (int x = 0; x < w; ++x) dst[x] = mapVal(static_cast<double>(in[x]));
                break;
            }
            default:
                break;
            }
        }
    };

    if (numStripes <= 1) {
        processNativeStripe(0, h);
    } else {
        cv::parallel_for_(cv::Range(0, numStripes), [&](const cv::Range &range) {
            for (int s = range.start; s < range.end; ++s) {
                const int y0 = s * rowsPerStripe;
                const int y1 = std::min(h, y0 + rowsPerStripe);
                if (y0 < y1) processNativeStripe(y0, y1);
            }
        });
    }
    return out;
}

DisplayMappingParams DisplayPreparationService::computeAutoWindowLevel(
    const ImageBuffer &buffer,
    double lowPct,
    double highPct,
    double gamma,
    bool invert) {
    DisplayMappingParams out;
    out.gamma = std::clamp(gamma, 0.05, 10.0);
    out.invert = invert;
    if (buffer.isNull()) return out;

    const PixelFormat fmt = buffer.format();
    const double lp = std::clamp(lowPct, 0.0, 0.45);
    const double hp = std::clamp(highPct, lp + 0.01, 1.0);
    const int w = buffer.width();
    const int h = buffer.height();
    const std::uint64_t total = static_cast<std::uint64_t>(w) * static_cast<std::uint64_t>(h);
    if (total == 0) return out;

    if (fmt != PixelFormat::Gray8 && fmt != PixelFormat::Gray16) {
        std::vector<double> values;
        values.reserve(static_cast<std::size_t>(total));
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                double v = 0.0;
                if (buffer.samplePixel(x, y, &v) && std::isfinite(v)) {
                    values.push_back(v);
                }
            }
        }
        if (values.empty()) return out;
        auto nthVal = [&](double q) -> double {
            const std::size_t idx = static_cast<std::size_t>(std::clamp(q, 0.0, 1.0) *
                                                             static_cast<double>(values.size() - 1));
            std::nth_element(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(idx), values.end());
            return values[idx];
        };
        const double lo = nthVal(lp);
        const double hi = nthVal(hp);
        const double minSpan = (fmt == PixelFormat::Float32) ? 1e-6 : 1.0;
        const double span = std::max(minSpan, hi - lo + (fmt == PixelFormat::Float32 ? 0.0 : 1.0));
        out.center = lo + (hi - lo) * 0.5;
        out.width = span;
        return out;
    }

    const bool is16 = (fmt == PixelFormat::Gray16);
    const int nBins = is16 ? 65536 : 256;

    // Parallel stripe local-accumulate + reduce histogram backed by bounded ScratchBufferPool
    const int numStripes = (total >= 65536) ? std::max(1, std::min(h, cv::getNumThreads() * 2)) : 1;
    auto histScratch = ScratchBufferPool::instance().acquire(numStripes, nBins, CV_32SC1);
    cv::Mat &localHists = histScratch.mat();
    localHists.setTo(0);
    const int rowsPerStripe = (h + numStripes - 1) / numStripes;

    std::vector<std::uint64_t> stripeTotals(static_cast<std::size_t>(numStripes), 0ULL);
    auto accumStripe = [&](int s) {
        const int y0 = s * rowsPerStripe;
        const int y1 = std::min(h, y0 + rowsPerStripe);
        if (y0 >= y1) return;
        auto *hist = reinterpret_cast<std::uint32_t *>(localHists.ptr<std::int32_t>(s));
        std::uint64_t localCount = 0;
        for (int y = y0; y < y1; ++y) {
            const auto *row = buffer.constRowPtr(y);
            if (fmt == PixelFormat::Gray16) {
                const auto *p16 = reinterpret_cast<const std::uint16_t *>(row);
                for (int x = 0; x < w; ++x) ++hist[p16[x]];
                localCount += static_cast<std::uint64_t>(w);
            } else if (fmt == PixelFormat::Gray8) {
                for (int x = 0; x < w; ++x) ++hist[row[x]];
                localCount += static_cast<std::uint64_t>(w);
            } else {
                const auto *pf = reinterpret_cast<const float *>(row);
                for (int x = 0; x < w; ++x) {
                    const float fv = pf[x];
                    if (!std::isfinite(fv)) continue;
                    const double clamped = std::clamp(static_cast<double>(fv), 0.0, 65535.0);
                    ++hist[static_cast<std::size_t>(static_cast<int>(clamped + 0.5))];
                    ++localCount;
                }
            }
        }
        stripeTotals[static_cast<std::size_t>(s)] = localCount;
    };

    if (numStripes <= 1) {
        accumStripe(0);
    } else {
        cv::parallel_for_(cv::Range(0, numStripes), [&](const cv::Range &range) {
            for (int s = range.start; s < range.end; ++s) accumStripe(s);
        });
    }

    std::uint64_t validTotal = 0;
    std::vector<std::uint64_t> hist(static_cast<std::size_t>(nBins), 0ULL);
    for (int s = 0; s < numStripes; ++s) {
        validTotal += stripeTotals[static_cast<std::size_t>(s)];
        const auto *lh = reinterpret_cast<const std::uint32_t *>(localHists.ptr<std::int32_t>(s));
        for (int i = 0; i < nBins; ++i) {
            hist[static_cast<std::size_t>(i)] += lh[i];
        }
    }
    if (validTotal == 0) return out;

    auto findQuantile = [&](double q) -> double {
        const std::uint64_t target = static_cast<std::uint64_t>(q * static_cast<double>(validTotal - 1));
        std::uint64_t acc = 0;
        for (int i = 0; i < nBins; ++i) {
            acc += hist[static_cast<std::size_t>(i)];
            if (acc > target) return static_cast<double>(i);
        }
        return static_cast<double>(nBins - 1);
    };

    const double lo = findQuantile(lp);
    const double hi = findQuantile(hp);
    const double span = std::max(16.0, hi - lo);
    out.center = std::clamp(lo + span * 0.5, 0.0, static_cast<double>(nBins - 1));
    out.width = span;
    return out;
}

std::vector<proc::MeasurementItem> DisplayPreparationService::computeMeasurementsSync(
    const ImageBuffer &buffer,
    std::vector<proc::MeasurementItem> items,
    const proc::EdgeDetectOptions &edgeOpts,
    std::uint64_t cnrReferenceId) {
    if (buffer.isNull() || items.empty()) return items;
    const cv::Mat mat = buffer.analysisMat();
    for (auto &m : items) {
        if (m.kind == proc::MeasurementKind::Line) {
            m.autoEdgeEnabled = edgeOpts.enabled;
        }
        proc::recomputeMeasurement(m, mat, edgeOpts);
    }
    const proc::RoiPixelStats *refStats = nullptr;
    if (cnrReferenceId != 0) {
        for (const auto &m : items) {
            if (m.id == cnrReferenceId && m.roiStats.valid) {
                refStats = &m.roiStats;
                break;
            }
        }
    }
    for (auto &m : items) {
        if (refStats && m.id != cnrReferenceId && m.roiStats.valid &&
            m.kind != proc::MeasurementKind::Profile) {
            m.roiStats.cnr = proc::computeRoiCnr(m.roiStats, *refStats);
        } else {
            m.roiStats.cnr = 0.0;
        }
    }
    return items;
}

PreparedHistogramResult DisplayPreparationService::computeDetailedHistogramSync(
    const ImageBuffer &buffer,
    int numBins,
    const std::optional<proc::MeasurementItem> &roi,
    const CachedBufferStats *cachedFullStats) {
    PreparedHistogramResult out;
    if (buffer.isNull()) return out;
    out.bufferId = buffer.bufferId();
    const int bins = std::clamp(numBins, 32, 1024);

    if (auto d = buffer.native) {
        cv::Mat mask;
        if (roi)
            mask = proc::buildMeasurementMask(*roi, cv::Size(d->width, d->height));
        out.usingRoi = !mask.empty() && cv::countNonZero(mask) > 0;
        out.scopeLabel =
            out.usingRoi ? QString("ROI #%1").arg(roi->id) : QString("%1 × %2").arg(d->width).arg(d->height);
        out.bins.assign(static_cast<std::size_t>(bins), 0U);
        std::vector<double> values;
        values.reserve(static_cast<std::size_t>(d->width) * static_cast<std::size_t>(d->height));
        double mean = 0.0, m2 = 0.0;
        size_t saturated = 0;
        const bool simpleUnsigned = (d->type == io::RawPixelType::UInt8 || d->type == io::RawPixelType::UInt16);
        const double satThresh = d->isFloat() ? std::numeric_limits<double>::infinity() : d->maximum() * 0.995;
        for (int y = 0; y < d->height; ++y) {
            const auto *mRow = out.usingRoi ? mask.ptr<uchar>(y) : nullptr;
            for (int x = 0; x < d->width; ++x) {
                if (mRow && !mRow[x]) continue;
                const double v = d->value(x, y);
                if (!std::isfinite(v)) continue;
                values.push_back(v);
                const double delta = v - mean;
                mean += delta / static_cast<double>(values.size());
                m2 += delta * (v - mean);
                if (v >= satThresh) ++saturated;
            }
        }
        if (values.empty()) return out;
        std::sort(values.begin(), values.end());
        auto percentile = [&](double q) {
            return values[static_cast<std::size_t>(q * static_cast<double>(values.size() - 1))];
        };
        out.minVal = values.front();
        out.maxVal = values.back();
        out.rangeMin = simpleUnsigned ? 0.0 : out.minVal;
        out.rangeMax = simpleUnsigned ? d->maximum() : out.maxVal;
        if (!simpleUnsigned && !(out.rangeMax > out.rangeMin)) {
            out.rangeMin = out.minVal - 0.5;
            out.rangeMax = out.maxVal + 0.5;
        }
        const double rawSpan = out.rangeMax - out.rangeMin;
        const bool useHalf = !std::isfinite(rawSpan);
        const double halfLo = out.rangeMin * 0.5;
        const double span = useHalf ? std::max(1e-12, out.rangeMax * 0.5 - halfLo) : std::max(1e-12, rawSpan);
        const double invSpan = 1.0 / span;
        for (double v : values) {
            const double norm = useHalf ? ((v * 0.5 - halfLo) * invSpan) : ((v - out.rangeMin) * invSpan);
            const int idx = std::clamp(static_cast<int>(norm * (bins - 1)), 0, bins - 1);
            ++out.bins[static_cast<std::size_t>(idx)];
        }
        out.meanVal = mean;
        out.stdDev = std::sqrt(std::max(0.0, m2 / static_cast<double>(values.size())));
        out.medianVal = percentile(0.50);
        out.p05Val = percentile(0.05);
        out.p95Val = percentile(0.95);
        out.saturatedRatio = static_cast<double>(saturated) / static_cast<double>(values.size());
        out.valid = true;
        return out;
    }
    if (!roi.has_value() && bins == 256 && cachedFullStats &&
        cachedFullStats->valid && cachedFullStats->bufferId == buffer.bufferId() &&
        static_cast<int>(cachedFullStats->hist256.size()) == 256) {
        out.valid = true;
        out.usingRoi = false;
        out.scopeLabel = QStringLiteral("全图 (%1×%2)").arg(buffer.width()).arg(buffer.height());
        out.rangeMin = cachedFullStats->rangeMin;
        out.rangeMax = cachedFullStats->rangeMax;
        out.minVal = cachedFullStats->minVal;
        out.maxVal = cachedFullStats->maxVal;
        out.meanVal = cachedFullStats->meanVal;
        out.stdDev = cachedFullStats->stdDev;
        out.medianVal = cachedFullStats->medianVal;
        out.p05Val = cachedFullStats->p05Val;
        out.p95Val = cachedFullStats->p95Val;
        out.saturatedRatio = cachedFullStats->saturatedRatio;
        out.bins = cachedFullStats->hist256;
        return out;
    }

    const cv::Size imgSize(buffer.width(), buffer.height());
    cv::Mat mask;
    if (roi.has_value()) {
        mask = proc::buildMeasurementMask(*roi, imgSize);
        if (!mask.empty() && cv::countNonZero(mask) > 0) {
            out.usingRoi = true;
            out.scopeLabel = QStringLiteral("ROI #%1 (%2)")
                                 .arg(roi->id)
                                 .arg(proc::measurementKindName(roi->kind));
        }
    }
    if (!out.usingRoi) {
        out.scopeLabel = QStringLiteral("全图 (%1×%2)").arg(imgSize.width).arg(imgSize.height);
        if (bins == 256) {
            const auto st = computeBufferStats(buffer, 256);
            if (st.valid) {
                out.valid = true;
                out.rangeMin = st.rangeMin;
                out.rangeMax = st.rangeMax;
                out.minVal = st.minVal;
                out.maxVal = st.maxVal;
                out.meanVal = st.meanVal;
                out.stdDev = st.stdDev;
                out.medianVal = st.medianVal;
                out.p05Val = st.p05Val;
                out.p95Val = st.p95Val;
                out.saturatedRatio = st.saturatedRatio;
                out.bins = st.hist256;
                return out;
            }
        }
    }

    out.bins.assign(static_cast<std::size_t>(bins), 0U);
    if (buffer.format() != PixelFormat::Gray8 && buffer.format() != PixelFormat::Gray16) {
        // Exact double-precision path for Int8/Int16/Int24/UInt24/Int32/UInt32/Float32 without native descriptor
        std::vector<double> values;
        values.reserve(static_cast<std::size_t>(imgSize.height) * static_cast<std::size_t>(imgSize.width) / (out.usingRoi ? 4 : 1));
        const double typeHi = buffer.dynamicRangeMax();
        const double satThresh = buffer.format() == PixelFormat::Float32
                                     ? std::numeric_limits<double>::infinity()
                                     : typeHi * 0.995;
        double mean = 0.0;
        double m2 = 0.0;
        std::uint64_t saturated = 0;
        for (int y = 0; y < imgSize.height; ++y) {
            const auto *mRow = out.usingRoi ? mask.ptr<std::uint8_t>(y) : nullptr;
            for (int x = 0; x < imgSize.width; ++x) {
                if (mRow && !mRow[x]) continue;
                double v = 0.0;
                if (!buffer.samplePixel(x, y, &v) || !std::isfinite(v)) continue;
                values.push_back(v);
                const double n = static_cast<double>(values.size());
                const double delta = v - mean;
                mean += delta / n;
                m2 += delta * (v - mean);
                if (v >= satThresh) ++saturated;
            }
        }
        if (values.empty()) return out;
        std::sort(values.begin(), values.end());
        auto percentile = [&](double q) {
            const double pos = q * static_cast<double>(values.size() - 1);
            const auto lo = static_cast<std::size_t>(std::floor(pos));
            const auto hi = static_cast<std::size_t>(std::ceil(pos));
            const double frac = pos - static_cast<double>(lo);
            return values[lo] * (1.0 - frac) + values[hi] * frac;
        };
        out.minVal = values.front();
        out.maxVal = values.back();
        out.rangeMin = out.minVal;
        out.rangeMax = out.maxVal;
        if (!(out.rangeMax > out.rangeMin)) {
            out.rangeMin = out.minVal - 0.5;
            out.rangeMax = out.maxVal + 0.5;
        }
        const double rawSpan = out.rangeMax - out.rangeMin;
        const bool useHalf = !std::isfinite(rawSpan);
        const double halfLo = out.rangeMin * 0.5;
        const double span = useHalf ? std::max(1e-12, out.rangeMax * 0.5 - halfLo) : std::max(1e-12, rawSpan);
        const double invSpan = 1.0 / span;
        for (double v : values) {
            const double norm = useHalf ? ((v * 0.5 - halfLo) * invSpan) : ((v - out.rangeMin) * invSpan);
            const int idx = std::clamp(static_cast<int>(norm * (bins - 1)), 0, bins - 1);
            ++out.bins[static_cast<std::size_t>(idx)];
        }
        out.meanVal = mean;
        out.stdDev = std::sqrt(std::max(0.0, m2 / static_cast<double>(values.size())));
        out.medianVal = percentile(0.50);
        out.p05Val = percentile(0.05);
        out.p95Val = percentile(0.95);
        out.saturatedRatio = static_cast<double>(saturated) / static_cast<double>(values.size());
        out.valid = true;
        return out;
    }
    const cv::Mat mat = buffer.readOnlyMatView();
    const bool is16 = (mat.depth() != CV_8U);
    out.rangeMin = 0.0;
    out.rangeMax = is16 ? 65535.0 : 255.0;
    const int fullLevels = is16 ? 65536 : 256;
    std::vector<std::uint64_t> fullHist(static_cast<std::size_t>(fullLevels), 0ULL);
    std::uint64_t total = 0;
    double sum = 0.0;
    double sumSq = 0.0;
    std::uint64_t satCount = 0;
    const double satThresh = out.rangeMax * 0.995;
    double minV = out.rangeMax;
    double maxV = 0.0;

    for (int y = 0; y < mat.rows; ++y) {
        const auto *mRow = out.usingRoi ? mask.ptr<std::uint8_t>(y) : nullptr;
        if (mat.depth() == CV_16U) {
            const auto *sRow = mat.ptr<std::uint16_t>(y);
            for (int x = 0; x < mat.cols; ++x) {
                if (mRow && !mRow[x]) continue;
                const std::uint16_t v = sRow[x];
                ++fullHist[v];
                const int b = std::min(bins - 1, static_cast<int>((static_cast<std::uint64_t>(v) * bins) / 65536ULL));
                ++out.bins[static_cast<std::size_t>(b)];
                if (v < minV) minV = v;
                if (v > maxV) maxV = v;
                sum += v;
                sumSq += static_cast<double>(v) * static_cast<double>(v);
                if (v >= satThresh) ++satCount;
                ++total;
            }
        } else if (mat.depth() == CV_8U) {
            const auto *sRow = mat.ptr<std::uint8_t>(y);
            for (int x = 0; x < mat.cols; ++x) {
                if (mRow && !mRow[x]) continue;
                const std::uint8_t v = sRow[x];
                ++fullHist[v];
                const int b = std::min(bins - 1, (static_cast<int>(v) * bins) / 256);
                ++out.bins[static_cast<std::size_t>(b)];
                if (v < minV) minV = v;
                if (v > maxV) maxV = v;
                sum += v;
                sumSq += static_cast<double>(v) * static_cast<double>(v);
                if (v >= satThresh) ++satCount;
                ++total;
            }
        } else {
            const auto *sRow = mat.ptr<float>(y);
            for (int x = 0; x < mat.cols; ++x) {
                if (mRow && !mRow[x]) continue;
                const float fv = sRow[x];
                if (!std::isfinite(fv)) continue;
                const double dv = static_cast<double>(fv);
                const int v = static_cast<int>(std::clamp(dv, 0.0, 65535.0) + 0.5);
                ++fullHist[static_cast<std::size_t>(v)];
                const int b = std::min(bins - 1, static_cast<int>((static_cast<std::uint64_t>(v) * bins) / 65536ULL));
                ++out.bins[static_cast<std::size_t>(b)];
                if (dv < minV) minV = dv;
                if (dv > maxV) maxV = dv;
                sum += dv;
                sumSq += dv * dv;
                if (dv >= satThresh) ++satCount;
                ++total;
            }
        }
    }
    if (total == 0) return out;
    auto findQ = [&](double q) -> double {
        const std::uint64_t target = static_cast<std::uint64_t>(q * static_cast<double>(total - 1));
        std::uint64_t acc = 0;
        for (int i = 0; i < fullLevels; ++i) {
            acc += fullHist[static_cast<std::size_t>(i)];
            if (acc > target) return static_cast<double>(i);
        }
        return static_cast<double>(fullLevels - 1);
    };

    out.valid = true;
    out.minVal = minV;
    out.maxVal = maxV;
    out.meanVal = sum / static_cast<double>(total);
    out.stdDev = std::sqrt(std::max(0.0, sumSq / static_cast<double>(total) - out.meanVal * out.meanVal));
    out.p05Val = findQ(0.05);
    out.medianVal = findQ(0.50);
    out.p95Val = findQ(0.95);
    out.saturatedRatio = static_cast<double>(satCount) / static_cast<double>(total);
    return out;
}

JobHandle DisplayPreparationService::requestDisplayMapping(
    ImageProcessingRuntime &runtime,
    std::uint64_t documentInstanceId,
    std::uint64_t contentVersion,
    std::uint64_t mappingGeneration,
    ImageBuffer buffer,
    DisplayMappingParams params,
    QPointer<QObject> receiver,
    std::function<void(PreparedDisplayResult)> onReady,
    bool computeStats) {
    if (buffer.isNull() || !onReady) return {};

    const std::uint64_t bufId = buffer.bufferId();
    JobSubmission sub;
    sub.lane = JobLane::InteractiveAnalysis;
    sub.documentInstanceId = documentInstanceId;
    sub.inputContentVersion = contentVersion;
    sub.configVersion = mappingGeneration;
    sub.coalesceKey = QStringLiteral("display:%1").arg(documentInstanceId);
    sub.inputBuffer = buffer;
    sub.receiver = receiver;
    sub.work = [buffer, params, bufId, contentVersion, mappingGeneration, computeStats](
                   const JobExecutionContext &ctx, JobOutcome &out) {
        if (ctx.isCanceled()) {
            out.canceled = true;
            out.errorKind = JobErrorKind::Canceled;
            return;
        }
        auto res = std::make_shared<PreparedDisplayResult>();
        res->bufferId = bufId;
        res->contentVersion = contentVersion;
        res->mappingGeneration = mappingGeneration;
        res->mapping = params;
        if (computeStats) {
            res->stats = computeBufferStats(buffer, 256);
            res->hasStats = res->stats.valid;
            if (ctx.isCanceled()) {
                out.canceled = true;
                out.errorKind = JobErrorKind::Canceled;
                return;
            }
        }
        res->displayImage = renderDisplayImage(buffer, params);
        res->ok = !res->displayImage.isNull() && !ctx.isCanceled();
        out.ok = res->ok;
        out.payload = std::move(res);
    };
    sub.onCompleted = [onReady = std::move(onReady)](const JobOutcome &out) {
        if (!out.ok || out.canceled || !out.payload) return;
        auto res = std::static_pointer_cast<PreparedDisplayResult>(out.payload);
        onReady(std::move(*res));
    };
    return runtime.submit(std::move(sub));
}

JobHandle DisplayPreparationService::requestMetrologyRecompute(
    ImageProcessingRuntime &runtime,
    std::uint64_t documentInstanceId,
    std::uint64_t metrologyGeneration,
    ImageBuffer buffer,
    std::vector<proc::MeasurementItem> items,
    proc::EdgeDetectOptions edgeOpts,
    std::uint64_t cnrReferenceId,
    QPointer<QObject> receiver,
    std::function<void(PreparedMetrologyResult)> onReady,
    std::uint64_t metrologyInputVersion) {
    if (buffer.isNull() || !onReady) return {};

    const std::uint64_t bufId = buffer.bufferId();
    JobSubmission sub;
    sub.lane = JobLane::InteractiveAnalysis;
    sub.documentInstanceId = documentInstanceId;
    sub.configVersion = metrologyGeneration;
    sub.coalesceKey = QStringLiteral("metrology:%1").arg(documentInstanceId);
    sub.inputBuffer = buffer;
    sub.receiver = receiver;
    sub.work = [buffer, items = std::move(items), edgeOpts, cnrReferenceId, bufId,
                metrologyGeneration, metrologyInputVersion](
                   const JobExecutionContext &ctx, JobOutcome &out) mutable {
        if (ctx.isCanceled()) {
            out.canceled = true;
            out.errorKind = JobErrorKind::Canceled;
            return;
        }
        auto res = std::make_shared<PreparedMetrologyResult>();
        res->bufferId = bufId;
        res->metrologyInputVersion = metrologyInputVersion;
        res->metrologyGeneration = metrologyGeneration;
        res->items = computeMeasurementsSync(buffer, std::move(items), edgeOpts, cnrReferenceId);
        res->ok = !ctx.isCanceled();
        out.ok = res->ok;
        out.payload = std::move(res);
    };
    sub.onCompleted = [onReady = std::move(onReady)](const JobOutcome &out) {
        if (!out.ok || out.canceled || !out.payload) return;
        auto res = std::static_pointer_cast<PreparedMetrologyResult>(out.payload);
        onReady(std::move(*res));
    };
    return runtime.submit(std::move(sub));
}

JobHandle DisplayPreparationService::requestDetailedHistogram(
    ImageProcessingRuntime &runtime,
    std::uint64_t documentInstanceId,
    std::uint64_t requestGeneration,
    ImageBuffer buffer,
    int numBins,
    std::optional<proc::MeasurementItem> roi,
    QPointer<QObject> receiver,
    std::function<void(PreparedHistogramResult)> onReady) {
    if (buffer.isNull() || !onReady) return {};

    JobSubmission sub;
    sub.lane = JobLane::InteractiveAnalysis;
    sub.documentInstanceId = documentInstanceId;
    sub.configVersion = requestGeneration;
    sub.coalesceKey = QStringLiteral("hist:%1").arg(documentInstanceId);
    sub.inputBuffer = buffer;
    sub.receiver = receiver;
    sub.work = [buffer, numBins, roi = std::move(roi), requestGeneration](
                   const JobExecutionContext &ctx, JobOutcome &out) {
        if (ctx.isCanceled()) {
            out.canceled = true;
            out.errorKind = JobErrorKind::Canceled;
            return;
        }
        auto res = std::make_shared<PreparedHistogramResult>(
            computeDetailedHistogramSync(buffer, numBins, roi, nullptr));
        res->requestGeneration = requestGeneration;
        out.ok = res->valid && !ctx.isCanceled();
        out.payload = std::move(res);
    };
    sub.onCompleted = [onReady = std::move(onReady)](const JobOutcome &out) {
        if (!out.ok || out.canceled || !out.payload) return;
        auto res = std::static_pointer_cast<PreparedHistogramResult>(out.payload);
        onReady(std::move(*res));
    };
    return runtime.submit(std::move(sub));
}

JobHandle DisplayPreparationService::requestLineProfile(
    ImageProcessingRuntime &runtime,
    std::uint64_t documentInstanceId,
    std::uint64_t requestGeneration,
    ImageBuffer buffer,
    QPointF p1,
    QPointF p2,
    int bandWidthPx,
    double pixelSpacingMm,
    QPointer<QObject> receiver,
    std::function<void(PreparedProfileResult)> onReady) {
    if (buffer.isNull() || !onReady) return {};

    const std::uint64_t bufId = buffer.bufferId();
    JobSubmission sub;
    sub.lane = JobLane::InteractiveAnalysis;
    sub.documentInstanceId = documentInstanceId;
    sub.configVersion = requestGeneration;
    sub.coalesceKey = QStringLiteral("profile:%1").arg(documentInstanceId);
    sub.inputBuffer = buffer;
    sub.receiver = receiver;
    sub.work = [buffer, p1, p2, bandWidthPx, pixelSpacingMm, bufId, requestGeneration](
                   const JobExecutionContext &ctx, JobOutcome &out) {
        if (ctx.isCanceled()) {
            out.canceled = true;
            out.errorKind = JobErrorKind::Canceled;
            return;
        }
        auto res = std::make_shared<PreparedProfileResult>();
        res->bufferId = bufId;
        res->requestGeneration = requestGeneration;
        res->profile =
            proc::extractLineProfile(buffer.analysisMat(), p1, p2, std::max(1, bandWidthPx), pixelSpacingMm);
        out.ok = !ctx.isCanceled();
        out.payload = std::move(res);
    };
    sub.onCompleted = [onReady = std::move(onReady)](const JobOutcome &out) {
        if (!out.ok || out.canceled || !out.payload) return;
        auto res = std::static_pointer_cast<PreparedProfileResult>(out.payload);
        onReady(std::move(*res));
    };
    return runtime.submit(std::move(sub));
}

JobHandle DisplayPreparationService::requestFftSpectrumPreview(
    ImageProcessingRuntime &runtime,
    std::uint64_t documentInstanceId,
    std::uint64_t requestGeneration,
    ImageBuffer buffer,
    QPointer<QObject> receiver,
    std::function<void(PreparedFftSpectrumResult)> onReady,
    bool logScale) {
    if (buffer.isNull() || !onReady) return {};

    const std::uint64_t bufId = buffer.bufferId();
    JobSubmission sub;
    sub.lane = JobLane::InteractiveAnalysis;
    sub.documentInstanceId = documentInstanceId;
    sub.configVersion = requestGeneration;
    sub.coalesceKey = QStringLiteral("fft:%1").arg(documentInstanceId);
    sub.inputBuffer = buffer;
    sub.receiver = receiver;
    sub.work = [buffer, bufId, requestGeneration, logScale](const JobExecutionContext &ctx, JobOutcome &out) {
        if (ctx.isCanceled()) {
            out.canceled = true;
            out.errorKind = JobErrorKind::Canceled;
            return;
        }
        auto res = std::make_shared<PreparedFftSpectrumResult>();
        res->bufferId = bufId;
        res->requestGeneration = requestGeneration;
        res->preview = proc::computeFftSpectrumPreview(buffer.readOnlyMatView(), logScale);
        out.ok = !res->preview.magnitudeImage.isNull() && !ctx.isCanceled();
        out.payload = std::move(res);
    };
    sub.onCompleted = [onReady = std::move(onReady)](const JobOutcome &out) {
        if (!out.ok || out.canceled || !out.payload) return;
        auto res = std::static_pointer_cast<PreparedFftSpectrumResult>(out.payload);
        onReady(std::move(*res));
    };
    return runtime.submit(std::move(sub));
}

} // namespace ct::imaging
