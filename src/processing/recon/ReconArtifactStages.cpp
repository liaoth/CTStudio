#include "processing/recon/ReconArtifactStages.h"
#include "processing/recon/ReconPhase2Helpers.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <vector>

namespace ct::recon {
namespace {

constexpr double kPi = 3.14159265358979323846;

void fftRadix2(std::vector<std::complex<double>> &buf, bool inverse) {
    const std::size_t n = buf.size();
    for (std::size_t i = 1, j = 0; i < n; ++i) {
        std::size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap(buf[i], buf[j]);
    }
    const double sign = inverse ? 1.0 : -1.0;
    for (std::size_t len = 2; len <= n; len <<= 1) {
        const double ang = sign * 2.0 * kPi / static_cast<double>(len);
        const std::complex<double> wlen(std::cos(ang), std::sin(ang));
        for (std::size_t i = 0; i < n; i += len) {
            std::complex<double> w(1.0, 0.0);
            const std::size_t half = len >> 1;
            for (std::size_t j = 0; j < half; ++j) {
                const auto u = buf[i + j];
                const auto v = buf[i + j + half] * w;
                buf[i + j] = u + v;
                buf[i + j + half] = u - v;
                w *= wlen;
            }
        }
    }
    if (inverse && n > 0) {
        const double inv = 1.0 / static_cast<double>(n);
        for (auto &c : buf) c *= inv;
    }
}

void applyProjectionStripeMedian(float *projBlock,
                                 int numViews,
                                 int slabRows,
                                 int detCols,
                                 double strength,
                                 int radiusPx) {
    if (!projBlock || numViews <= 1 || slabRows <= 0 || detCols < 3) return;
    const double alpha = std::clamp(strength, 0.0, 1.0);
    if (alpha <= 1e-6) return;
    const int halfW = std::clamp(radiusPx / 2, 1, std::max(1, detCols / 4));
    const std::size_t viewStride = static_cast<std::size_t>(slabRows) * static_cast<std::size_t>(detCols);

    std::vector<double> meanRow(static_cast<std::size_t>(detCols), 0.0);
    std::vector<double> stripeCorr(static_cast<std::size_t>(detCols), 0.0);
    std::vector<double> win;
    win.reserve(static_cast<std::size_t>(2 * halfW + 1));

    for (int r = 0; r < slabRows; ++r) {
        std::fill(meanRow.begin(), meanRow.end(), 0.0);
        const std::size_t rowOff = static_cast<std::size_t>(r) * static_cast<std::size_t>(detCols);
        for (int v = 0; v < numViews; ++v) {
            const float *rowPtr = projBlock + static_cast<std::size_t>(v) * viewStride + rowOff;
            for (int c = 0; c < detCols; ++c) {
                meanRow[static_cast<std::size_t>(c)] += static_cast<double>(rowPtr[c]);
            }
        }
        const double invViews = 1.0 / static_cast<double>(numViews);
        for (int c = 0; c < detCols; ++c) {
            meanRow[static_cast<std::size_t>(c)] *= invViews;
        }

        // Median filter along detector columns extracts smooth anatomy; residual is fixed-pattern ring stripe.
        for (int c = 0; c < detCols; ++c) {
            win.clear();
            const int c0 = std::max(0, c - halfW);
            const int c1 = std::min(detCols - 1, c + halfW);
            for (int k = c0; k <= c1; ++k) {
                win.push_back(meanRow[static_cast<std::size_t>(k)]);
            }
            const std::size_t mid = win.size() / 2;
            std::nth_element(win.begin(), win.begin() + static_cast<std::ptrdiff_t>(mid), win.end());
            const double med = win[mid];
            stripeCorr[static_cast<std::size_t>(c)] = alpha * (meanRow[static_cast<std::size_t>(c)] - med);
        }

        for (int v = 0; v < numViews; ++v) {
            float *rowPtr = projBlock + static_cast<std::size_t>(v) * viewStride + rowOff;
            for (int c = 0; c < detCols; ++c) {
                rowPtr[c] = std::max(0.0f, rowPtr[c] - static_cast<float>(stripeCorr[static_cast<std::size_t>(c)]));
            }
        }
    }
}

} // namespace

bool validateArtifactPipelineOptions(const ArtifactPipelineOptions &opts, QString *error) {
    if (opts.ring.enabled && opts.ring.method == RingRemovalMethod::VoMultiScaleReserved) {
        if (error) {
            *error = QStringLiteral("Unavailable: Vo multi-scale ring removal is not yet implemented.");
        }
        return false;
    }
    return true;
}

bool validateArtifactPipelineOptionsForModality(ReconModality modality,
                                                const ArtifactPipelineOptions &opts,
                                                QString *error) {
    if (!validateArtifactPipelineOptions(opts, error)) return false;
    if (modality == ReconModality::Helical) {
        if (opts.ring.enabled && opts.ring.method == RingRemovalMethod::LeapFastRing) {
            if (error) {
                *error = QStringLiteral("Unavailable: LEAP Huber-TV ring removal is supported for CBCT/Fan/CL; use Projection Stripe Median for Helical.");
            }
            return false;
        }
        if (opts.bhc.enabled && opts.bhc.method == BeamHardeningMethod::DualMaterialIterative) {
            if (error) {
                *error = QStringLiteral("Unavailable: Dual-material iterative iBHC requires LEAP forward projection (supported for CBCT/Fan/CL).");
            }
            return false;
        }
        if (opts.mar.enabled && opts.mar.method != MetalArtifactMethod::None) {
            if (error) {
                *error = QStringLiteral("Unavailable: Metal artifact reduction (FS-MAR/NMAR) requires LEAP forward projection (supported for CBCT/Fan/CL).");
            }
            return false;
        }
    }
    return true;
}

void convertRawFrameToAttenuationSlab(const float *rawFrame,
                                      const float *darkField,
                                      const float *airField,
                                      int detRows,
                                      int detCols,
                                      int rowStart,
                                      int rowEnd,
                                      bool verticalFlip,
                                      bool perViewAirDriftNorm,
                                      int airBorderWidthPx,
                                      float *outSlabView) {
    if (!rawFrame || !airField || !outSlabView || detRows <= 0 || detCols <= 0) return;
    const int r0 = std::clamp(rowStart, 0, detRows - 1);
    const int r1 = std::clamp(rowEnd, r0, detRows - 1);

    // Optional per-view air drift factor computed over left/right border strips of the active rows.
    double driftScale = 1.0;
    if (perViewAirDriftNorm && airBorderWidthPx > 0 && detCols > 2 * airBorderWidthPx) {
        const int bw = std::min(airBorderWidthPx, detCols / 8);
        double sumRaw = 0.0;
        double sumAir = 0.0;
        std::size_t count = 0;
        const int rStep = std::max(1, (r1 - r0 + 1) / 32);
        for (int r = r0; r <= r1; r += rStep) {
            const int srcRow = verticalFlip ? (detRows - 1 - r) : r;
            const std::size_t rowOff = static_cast<std::size_t>(srcRow) * static_cast<std::size_t>(detCols);
            for (int c = 0; c < bw; ++c) {
                const double d = darkField ? static_cast<double>(darkField[rowOff + c]) : 0.0;
                const double rv = static_cast<double>(rawFrame[rowOff + c]) - d;
                const double av = static_cast<double>(airField[rowOff + c]) - d;
                if (rv > 1.0 && av > 1.0) {
                    sumRaw += rv;
                    sumAir += av;
                    ++count;
                }
            }
            for (int c = detCols - bw; c < detCols; ++c) {
                const double d = darkField ? static_cast<double>(darkField[rowOff + c]) : 0.0;
                const double rv = static_cast<double>(rawFrame[rowOff + c]) - d;
                const double av = static_cast<double>(airField[rowOff + c]) - d;
                if (rv > 1.0 && av > 1.0) {
                    sumRaw += rv;
                    sumAir += av;
                    ++count;
                }
            }
        }
        if (count >= 16 && sumAir > 1.0 && sumRaw > 1.0) {
            const double ratio = sumRaw / sumAir;
            if (std::isfinite(ratio) && ratio > 0.25 && ratio < 4.0) {
                driftScale = ratio;
            }
        }
    }

    for (int r = r0; r <= r1; ++r) {
        const int srcRow = verticalFlip ? (detRows - 1 - r) : r;
        const std::size_t srcOff = static_cast<std::size_t>(srcRow) * static_cast<std::size_t>(detCols);
        float *dst = outSlabView + static_cast<std::size_t>(r - r0) * static_cast<std::size_t>(detCols);
        for (int c = 0; c < detCols; ++c) {
            const double d = darkField ? static_cast<double>(darkField[srcOff + c]) : 0.0;
            const double i0 = std::max(1e-3, (static_cast<double>(airField[srcOff + c]) - d) * driftScale);
            const double iv = std::max(1e-3, static_cast<double>(rawFrame[srcOff + c]) - d);
            const double att = -std::log(iv / i0);
            dst[c] = (std::isfinite(att) && att > 0.0) ? static_cast<float>(att) : 0.0f;
        }
    }
}

bool applyRingRemovalToSlab(float *projBlock,
                            int numViews,
                            int slabRows,
                            int detCols,
                            const RingRemovalConfig &cfg,
                            QString *error) {
    if (!cfg.enabled || cfg.method == RingRemovalMethod::None) return true;
    if (cfg.method == RingRemovalMethod::VoMultiScaleReserved) {
        if (error) *error = QStringLiteral("Unavailable: Vo multi-scale ring removal is reserved for Phase 2.");
        return false;
    }
    if (!projBlock || numViews <= 0 || slabRows <= 0 || detCols <= 0) return true;

    if (cfg.method == RingRemovalMethod::ProjectionStripeMedian) {
        applyProjectionStripeMedian(projBlock, numViews, slabRows, detCols, cfg.strength, cfg.radiusPx);
        return true;
    }
    if (cfg.method == RingRemovalMethod::LeapFastRing) {
        return runLeapFastRingRemovalBridge(projBlock, numViews, slabRows, detCols,
                                            cfg.strength, cfg.iterations, error);
    }
    return true;
}

void computeHorizontalStripeDeltaFromSumImage(const std::vector<double> &sumImage,
                                              int numViews,
                                              int rows,
                                              int cols,
                                              int radiusPx,
                                              double strength,
                                              std::vector<float> *outStripeDelta) {
    if (!outStripeDelta) return;
    const std::size_t frameN = (rows > 0 && cols > 0)
                                   ? static_cast<std::size_t>(rows) * static_cast<std::size_t>(cols)
                                   : 0;
    outStripeDelta->assign(frameN, 0.0f);
    if (frameN == 0 || sumImage.size() != frameN || numViews <= 0) return;

    const double invN = 1.0 / static_cast<double>(std::max(1, numViews));
    const int rad = std::clamp(radiusPx, 1, 32);
    const float str = static_cast<float>(std::clamp(strength, 0.0, 1.0));
    std::vector<float> win;
    win.reserve(static_cast<std::size_t>(2 * rad + 1));
    for (int r = 0; r < rows; ++r) {
        const std::size_t rowOff = static_cast<std::size_t>(r) * static_cast<std::size_t>(cols);
        for (int c = 0; c < cols; ++c) {
            win.clear();
            const int c0 = std::max(0, c - rad);
            const int c1 = std::min(cols - 1, c + rad);
            for (int k = c0; k <= c1; ++k) {
                win.push_back(static_cast<float>(sumImage[rowOff + static_cast<std::size_t>(k)] * invN));
            }
            const std::size_t mid = win.size() / 2;
            std::nth_element(win.begin(), win.begin() + static_cast<std::ptrdiff_t>(mid), win.end());
            const float curMean = static_cast<float>(sumImage[rowOff + static_cast<std::size_t>(c)] * invN);
            (*outStripeDelta)[rowOff + static_cast<std::size_t>(c)] = str * (curMean - win[mid]);
        }
    }
}

bool applyBeamHardeningToSlab(float *projBlock,
                              int numViews,
                              int slabRows,
                              int detCols,
                              const BeamHardeningConfig &cfg,
                              QString *error) {
    Q_UNUSED(error);
    if (!cfg.enabled || cfg.method == BeamHardeningMethod::None) return true;
    // DualMaterialIterative performs projection-domain pre-linearization if strengthPct/polyCoeffs are set,
    // followed by volumetric two-material iterative correction inside the LEAP reconstruction pipeline.
    if (!projBlock || numViews <= 0 || slabRows <= 0 || detCols <= 0) return true;

    double coeffs[3] = {1.0, 0.0, 0.0};
    resolveEffectiveBhcPolyCoeffs(cfg, coeffs);
    const double c0 = coeffs[0];
    const double c1 = coeffs[1];
    const double c2 = coeffs[2];
    if (std::abs(c0 - 1.0) <= 1e-9 && std::abs(c1) <= 1e-9 && std::abs(c2) <= 1e-9) {
        return true;
    }

    const std::size_t total = static_cast<std::size_t>(numViews) *
                              static_cast<std::size_t>(slabRows) *
                              static_cast<std::size_t>(detCols);
    for (std::size_t i = 0; i < total; ++i) {
        const double p = static_cast<double>(projBlock[i]);
        if (p <= 0.0 || !std::isfinite(p)) {
            projBlock[i] = 0.0f;
            continue;
        }
        const double p2 = p * p;
        const double out = c0 * p + c1 * p2 + c2 * (p2 * p);
        projBlock[i] = (std::isfinite(out) && out > 0.0) ? static_cast<float>(out) : 0.0f;
    }
    return true;
}

void applyApodizationWindowToSlab(float *projBlock,
                                  int numViews,
                                  int slabRows,
                                  int detCols,
                                  FdkFilterKernel kernel) {
    if (kernel != FdkFilterKernel::Hamming && kernel != FdkFilterKernel::Hann) return;
    if (!projBlock || numViews <= 0 || slabRows <= 0 || detCols < 4) return;

    std::size_t nFft = 1;
    while (nFft < static_cast<std::size_t>(detCols * 2)) nFft <<= 1;

    std::vector<double> win(nFft, 1.0);
    const double a = (kernel == FdkFilterKernel::Hamming) ? 0.54 : 0.50;
    const double b = 1.0 - a;
    const std::size_t half = nFft / 2;
    for (std::size_t k = 0; k <= half; ++k) {
        const double normFreq = static_cast<double>(k) / static_cast<double>(half); // [0, 1]
        const double w = a + b * std::cos(kPi * normFreq);
        win[k] = w;
        if (k > 0 && k < half) win[nFft - k] = w;
    }

    const std::size_t totalRows = static_cast<std::size_t>(numViews) * static_cast<std::size_t>(slabRows);
    std::vector<std::complex<double>> buf(nFft);
    for (std::size_t r = 0; r < totalRows; ++r) {
        float *row = projBlock + r * static_cast<std::size_t>(detCols);
        for (int c = 0; c < detCols; ++c) {
            buf[static_cast<std::size_t>(c)] = std::complex<double>(static_cast<double>(row[c]), 0.0);
        }
        // Mirror-pad slightly to prevent edge ringing before zero-padding
        const float rightEdge = row[detCols - 1];
        for (std::size_t c = static_cast<std::size_t>(detCols); c < nFft; ++c) {
            buf[c] = (c < static_cast<std::size_t>(detCols) + 8)
                         ? std::complex<double>(static_cast<double>(rightEdge), 0.0)
                         : std::complex<double>(0.0, 0.0);
        }
        fftRadix2(buf, false);
        for (std::size_t k = 0; k < nFft; ++k) {
            buf[k] *= win[k];
        }
        fftRadix2(buf, true);
        for (int c = 0; c < detCols; ++c) {
            row[c] = static_cast<float>(buf[static_cast<std::size_t>(c)].real());
        }
    }
}

bool prepareOffsetScanPaddedSlab(const float *srcProj,
                                 int numViews,
                                 int slabRows,
                                 int detCols,
                                 const ReconGeometry &geom,
                                 std::vector<float> *outPadded,
                                 int *outNewCols,
                                 double *outNewCenterCol) {
    if (!srcProj || !outPadded || !outNewCols || !outNewCenterCol) return false;
    if (numViews <= 0 || slabRows <= 0 || detCols < 8 || geom.sddMm <= 1e-6 || geom.sodMm <= 1e-6) {
        return false;
    }

    const double tau = geom.txOffset.effectiveTauMm();
    auto colToSignedRayMm = [&](double col) {
        const double u = (col - geom.uCorPx) * geom.pixelWidthMm / geom.sddMm;
        return (geom.sodMm * u - tau) / std::sqrt(1.0 + u * u);
    };
    const double sMin = colToSignedRayMm(0.0);
    const double sMax = colToSignedRayMm(static_cast<double>(detCols - 1));
    if (!(sMin < 0.0 && sMax > 0.0)) return false;

    const double absMin = std::abs(sMin);
    const double absMax = std::abs(sMax);
    const double asymThresh = 1.5 * geom.pixelWidthMm * (geom.sodMm / geom.sddMm);
    if (std::abs(absMax - absMin) <= asymThresh) return false;

    const bool padOnLeft = (absMin < absMax);
    const double delta = std::min(absMin, absMax);
    const double axisCol = geom.uCorPx + (geom.sddMm / geom.sodMm) * tau / geom.pixelWidthMm;
    const double leftCols = axisCol;
    const double rightCols = static_cast<double>(detCols - 1) - axisCol;
    const int nAdd = padOnLeft ? std::max(0, static_cast<int>(std::ceil(rightCols - leftCols)))
                               : std::max(0, static_cast<int>(std::ceil(leftCols - rightCols)));
    if (nAdd <= 0) return false;

    const int newCols = detCols + nAdd;
    const double newCenterCol = padOnLeft ? (geom.uCorPx + static_cast<double>(nAdd)) : geom.uCorPx;

    std::vector<float> colWeights(static_cast<std::size_t>(detCols), 1.0f);
    for (int c = 0; c < detCols; ++c) {
        const double s = colToSignedRayMm(static_cast<double>(c));
        double w = 1.0;
        if (std::abs(s) <= delta) {
            if (delta <= 1e-9) {
                w = 0.5;
            } else {
                const double t = (s + delta) / (2.0 * delta); // [0, 1] from -delta to +delta
                const double sn = std::sin(0.5 * kPi * std::clamp(t, 0.0, 1.0));
                w = sn * sn;
            }
        } else if (s < -delta) {
            w = 0.0;
        } else {
            w = 1.0;
        }
        if (!padOnLeft) {
            w = 1.0 - w;
        }
        colWeights[static_cast<std::size_t>(c)] = static_cast<float>(2.0 * w);
    }

    const std::size_t totalRows = static_cast<std::size_t>(numViews) * static_cast<std::size_t>(slabRows);
    outPadded->assign(totalRows * static_cast<std::size_t>(newCols), 0.0f);
    const int dstOffset = padOnLeft ? nAdd : 0;
    for (std::size_t r = 0; r < totalRows; ++r) {
        const float *srcRow = srcProj + r * static_cast<std::size_t>(detCols);
        float *dstRow = outPadded->data() + r * static_cast<std::size_t>(newCols) + dstOffset;
        for (int c = 0; c < detCols; ++c) {
            dstRow[c] = srcRow[c] * colWeights[static_cast<std::size_t>(c)];
        }
    }

    *outNewCols = newCols;
    *outNewCenterCol = newCenterCol;
    return true;
}

} // namespace ct::recon
