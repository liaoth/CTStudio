#include "processing/recon/ReconPhase2Helpers.h"
#include "io/CtImageCodec.h"
#include "processing/helical/HelicalDatasetIO.h"
#include "processing/recon/ReconArtifactStages.h"
#include "processing/recon/ReconDatasetIO.h"

#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QTextStream>

#include <algorithm>
#include <cmath>
#include <numeric>

namespace ct::recon {
namespace {

constexpr double kPi = 3.14159265358979323846;

void normalize3(float v[3]) {
    const double n = std::sqrt(static_cast<double>(v[0]) * v[0] +
                               static_cast<double>(v[1]) * v[1] +
                               static_cast<double>(v[2]) * v[2]);
    if (n > 1e-9) {
        v[0] = static_cast<float>(v[0] / n);
        v[1] = static_cast<float>(v[1] / n);
        v[2] = static_cast<float>(v[2] / n);
    }
}

} // namespace

double bhcPresetDefaultStrengthPct(BhcMaterialPreset preset) noexcept {
    switch (preset) {
        case BhcMaterialPreset::None: return 0.0;
        case BhcMaterialPreset::PlasticComposite: return 25.0;
        case BhcMaterialPreset::AluminumAlloy: return 50.0;
        case BhcMaterialPreset::SteelCopper: return 80.0;
        case BhcMaterialPreset::Custom: return 40.0;
    }
    return 0.0;
}

void bhcStrengthToPolyCoeffs(double strengthPct, double outCoeffs[3]) noexcept {
    const double s = std::clamp(strengthPct, 0.0, 100.0) * 0.01;
    outCoeffs[0] = 1.0;
    // Physically monotonic hardening compensation: p' = p + c1*p^2 + c2*p^3
    outCoeffs[1] = 0.25 * s;
    outCoeffs[2] = 0.03 * s * s;
}

double bhcPolyCoeffsToStrengthPct(const double coeffs[3]) noexcept {
    const double c1 = std::max(0.0, coeffs[1]);
    return std::clamp((c1 / 0.25) * 100.0, 0.0, 100.0);
}

void applyBhcMaterialPreset(BeamHardeningConfig *cfg, BhcMaterialPreset preset) noexcept {
    if (!cfg) return;
    cfg->preset = preset;
    if (preset == BhcMaterialPreset::Custom) return;
    cfg->strengthPct = bhcPresetDefaultStrengthPct(preset);
    bhcStrengthToPolyCoeffs(cfg->strengthPct, cfg->polyCoeffs);
}

void resolveEffectiveBhcPolyCoeffs(const BeamHardeningConfig &cfg, double outCoeffs[3]) noexcept {
    if (!cfg.enabled) {
        outCoeffs[0] = 1.0;
        outCoeffs[1] = 0.0;
        outCoeffs[2] = 0.0;
        return;
    }
    const bool polyNonIdentity =
        std::abs(cfg.polyCoeffs[0] - 1.0) > 1e-7 ||
        std::abs(cfg.polyCoeffs[1]) > 1e-7 ||
        std::abs(cfg.polyCoeffs[2]) > 1e-7;
    if (cfg.preset == BhcMaterialPreset::Custom || (polyNonIdentity && cfg.strengthPct <= 1e-6)) {
        outCoeffs[0] = cfg.polyCoeffs[0];
        outCoeffs[1] = cfg.polyCoeffs[1];
        outCoeffs[2] = cfg.polyCoeffs[2];
        return;
    }
    // Preset is an initialization helper, never an override for an explicit 0% strength setting.
    bhcStrengthToPolyCoeffs(cfg.strengthPct, outCoeffs);
}

void resolveLegacyDisabledBhcPolyCoeffs(const BeamHardeningConfig &cfg, double outCoeffs[3]) noexcept {
    const bool polyNonIdentity = std::abs(cfg.polyCoeffs[0] - 1.0) > 1e-7 ||
                                 std::abs(cfg.polyCoeffs[1]) > 1e-7 || std::abs(cfg.polyCoeffs[2]) > 1e-7;
    if (cfg.preset == BhcMaterialPreset::Custom || (polyNonIdentity && cfg.strengthPct <= 1e-6)) {
        for (int i = 0; i < 3; ++i) outCoeffs[i] = cfg.polyCoeffs[i];
    } else if (cfg.strengthPct > 1e-6) {
        bhcStrengthToPolyCoeffs(cfg.strengthPct, outCoeffs);
    } else if (cfg.preset != BhcMaterialPreset::None) {
        bhcStrengthToPolyCoeffs(bhcPresetDefaultStrengthPct(cfg.preset), outCoeffs);
    } else {
        for (int i = 0; i < 3; ++i) outCoeffs[i] = cfg.polyCoeffs[i];
    }
}

double evaluateSliceCuppingMetric(const std::vector<float> &slice, int w, int h,
                                  double *signedRimMinusCoreOut) {
    if (signedRimMinusCoreOut) *signedRimMinusCoreOut = 0.0;
    if (w < 8 || h < 8 || static_cast<int>(slice.size()) < w * h) return 1e9;

    // Collect positive foreground sample to find object threshold and centroid/radius
    std::vector<float> pos;
    pos.reserve(static_cast<std::size_t>(w * h / 4));
    for (int y = 2; y < h - 2; ++y) {
        for (int x = 2; x < w - 2; ++x) {
            const float v = slice[static_cast<std::size_t>(y) * w + x];
            if (std::isfinite(v) && v > 1e-5f) pos.push_back(v);
        }
    }
    if (pos.size() < 64) return 1e9;
    std::sort(pos.begin(), pos.end());
    const float p90 = pos[static_cast<std::size_t>(pos.size() * 90 / 100)];
    const float fgThresh = p90 * 0.35f;
    if (fgThresh <= 1e-5f) return 1e9;

    double sumX = 0.0, sumY = 0.0;
    std::size_t fgCnt = 0;
    for (int y = 2; y < h - 2; ++y) {
        for (int x = 2; x < w - 2; ++x) {
            if (slice[static_cast<std::size_t>(y) * w + x] >= fgThresh) {
                sumX += static_cast<double>(x);
                sumY += static_cast<double>(y);
                ++fgCnt;
            }
        }
    }
    if (fgCnt < 64) return 1e9;
    const double cx = sumX / static_cast<double>(fgCnt);
    const double cy = sumY / static_cast<double>(fgCnt);

    // Estimate effective outer radius of object from 92nd percentile of foreground radial distances
    std::vector<double> radii;
    radii.reserve(fgCnt);
    for (int y = 2; y < h - 2; ++y) {
        for (int x = 2; x < w - 2; ++x) {
            if (slice[static_cast<std::size_t>(y) * w + x] >= fgThresh) {
                radii.push_back(std::hypot(static_cast<double>(x) - cx, static_cast<double>(y) - cy));
            }
        }
    }
    std::sort(radii.begin(), radii.end());
    const double rOuter = radii[static_cast<std::size_t>(radii.size() * 92 / 100)];
    if (rOuter < 4.0) return 1e9;

    // Compare inner core (r <= 0.40 * rOuter) vs outer rim (0.65..0.90 * rOuter)
    // Trim top 5% of each region so any metal insert doesn't distort uniform matrix cupping score.
    std::vector<float> coreVals, rimVals;
    coreVals.reserve(fgCnt / 3);
    rimVals.reserve(fgCnt / 2);
    for (int y = 2; y < h - 2; ++y) {
        for (int x = 2; x < w - 2; ++x) {
            const float v = slice[static_cast<std::size_t>(y) * w + x];
            if (v < fgThresh) continue;
            const double r = std::hypot(static_cast<double>(x) - cx, static_cast<double>(y) - cy);
            if (r <= 0.40 * rOuter) {
                coreVals.push_back(v);
            } else if (r >= 0.65 * rOuter && r <= 0.90 * rOuter) {
                rimVals.push_back(v);
            }
        }
    }
    if (coreVals.size() < 16 || rimVals.size() < 16) return 1e9;

    auto trimmedMean = [](std::vector<float> &v) -> double {
        std::sort(v.begin(), v.end());
        const std::size_t lo = v.size() / 10;
        const std::size_t hi = v.size() - std::max<std::size_t>(1, v.size() / 10);
        double s = 0.0;
        for (std::size_t i = lo; i < hi; ++i) s += static_cast<double>(v[i]);
        return s / static_cast<double>(std::max<std::size_t>(1, hi - lo));
    };
    const double coreMean = trimmedMean(coreVals);
    const double rimMean = trimmedMean(rimVals);
    const double denom = std::max(1e-6, 0.5 * (coreMean + rimMean));
    const double signedDiff = (rimMean - coreMean) / denom;
    if (signedRimMinusCoreOut) *signedRimMinusCoreOut = signedDiff;
    return std::abs(signedDiff);
}

bool estimateAutoMetalThreshold(const std::vector<float> &vol, float *outThreshold) {
    if (!outThreshold) return false;
    *outThreshold = 0.08f;
    if (vol.empty()) return false;

    std::vector<float> pos;
    const std::size_t step = std::max<std::size_t>(1, vol.size() / 131072);
    pos.reserve(vol.size() / step + 1);
    float maxVal = 0.0f;
    for (std::size_t i = 0; i < vol.size(); i += step) {
        const float v = vol[i];
        if (std::isfinite(v) && v > 1e-4f) {
            pos.push_back(v);
            if (v > maxVal) maxVal = v;
        }
    }
    if (pos.size() < 32 || maxVal <= 1e-4f) return false;

    std::sort(pos.begin(), pos.end());
    const float p50 = pos[pos.size() * 50 / 100];
    const float p90 = pos[pos.size() * 90 / 100];
    const float p995 = pos[std::min(pos.size() - 1, pos.size() * 995 / 1000)];
    const float p999 = pos[std::min(pos.size() - 1, pos.size() * 999 / 1000)];

    // A metallic/high-density insert stands out significantly above the bulk matrix (p50..p90).
    const float matrixRef = std::max(p90, p50 * 1.5f);
    const float loBound = matrixRef * 1.65f;
    const float hiBound = p999 * 0.85f;
    if (p999 <= matrixRef * 1.75f || loBound >= hiBound) {
        // Fallback conservative threshold when no strong metallic tail exists or clamp bounds invert
        *outThreshold = std::max(matrixRef * 2.0f, p995 * 1.15f);
        return false;
    }
    // Midpoint between bulk matrix upper envelope and metallic core plateau
    const float thresh = std::clamp(0.45f * matrixRef + 0.55f * p999, loBound, hiBound);
    *outThreshold = thresh;
    return true;
}

std::vector<ModularViewPose> generateLaminographyPoses(const ReconGeometry &geom) {
    if (geom.clTrajectoryMode == ClTrajectoryMode::CustomModularPoses && !geom.modularPoses.empty()) {
        return geom.modularPoses;
    }

    const std::vector<double> anglesDeg = geom.effectiveAnglesDeg();
    std::vector<ModularViewPose> poses;
    poses.reserve(anglesDeg.size());

    const double sod = std::max(1.0, geom.sodMm);
    const double odd = std::max(1.0, geom.sddMm - geom.sodMm);
    const double thetaRad = std::clamp(geom.clTiltAngleDeg, 5.0, 89.5) * kPi / 180.0;
    const double sinT = std::sin(thetaRad);
    const double cosT = std::cos(thetaRad);
    const double tanT = std::tan(std::min(thetaRad, 80.0 * kPi / 180.0));

    // Incorporate sub-pixel principal point (uCorPx, vCenterPx) shift into moduleCenters
    const double uShiftMm = (0.5 * static_cast<double>(std::max(1, geom.detCols) - 1) - geom.uCorPx) * geom.pixelWidthMm;
    const double vShiftMm = (0.5 * static_cast<double>(std::max(1, geom.detRows) - 1) - geom.vCenterPx) * geom.pixelHeightMm;

    for (double aDeg : anglesDeg) {
        const double phi = aDeg * kPi / 180.0;
        const double cPhi = std::cos(phi);
        const double sPhi = std::sin(phi);

        ModularViewPose p;
        if (geom.clTrajectoryMode == ClTrajectoryMode::PlanarCircular) {
            // Source orbits circle of radius sod*tan(theta) at z=+sod; detector orbits opposite at z=-odd,
            // with detector plane strictly parallel to sample XY plane.
            const double rSrc = sod * tanT;
            const double rDet = odd * tanT;
            p.srcMm[0] = static_cast<float>(rSrc * cPhi);
            p.srcMm[1] = static_cast<float>(rSrc * sPhi);
            p.srcMm[2] = static_cast<float>(sod);

            p.uVecMm[0] = static_cast<float>(-sPhi);
            p.uVecMm[1] = static_cast<float>(cPhi);
            p.uVecMm[2] = 0.0f;

            p.vVecMm[0] = static_cast<float>(-cPhi);
            p.vVecMm[1] = static_cast<float>(-sPhi);
            p.vVecMm[2] = 0.0f;

            p.detCenterMm[0] = static_cast<float>(-rDet * cPhi + uShiftMm * p.uVecMm[0] + vShiftMm * p.vVecMm[0]);
            p.detCenterMm[1] = static_cast<float>(-rDet * sPhi + uShiftMm * p.uVecMm[1] + vShiftMm * p.vVecMm[1]);
            p.detCenterMm[2] = static_cast<float>(-odd);
        } else {
            // RotaryTilted CL: optical axis tilted theta from +Z; reduces identically to LEAP CONE at theta = 90 deg.
            p.srcMm[0] = static_cast<float>(sod * sinT * cPhi);
            p.srcMm[1] = static_cast<float>(sod * sinT * sPhi);
            p.srcMm[2] = static_cast<float>(sod * cosT);

            p.uVecMm[0] = static_cast<float>(-sPhi);
            p.uVecMm[1] = static_cast<float>(cPhi);
            p.uVecMm[2] = 0.0f;

            p.vVecMm[0] = static_cast<float>(-cosT * cPhi);
            p.vVecMm[1] = static_cast<float>(-cosT * sPhi);
            p.vVecMm[2] = static_cast<float>(sinT);

            p.detCenterMm[0] = static_cast<float>(-odd * sinT * cPhi + uShiftMm * p.uVecMm[0] + vShiftMm * p.vVecMm[0]);
            p.detCenterMm[1] = static_cast<float>(-odd * sinT * sPhi + uShiftMm * p.uVecMm[1] + vShiftMm * p.vVecMm[1]);
            p.detCenterMm[2] = static_cast<float>(-odd * cosT + uShiftMm * p.uVecMm[2] + vShiftMm * p.vVecMm[2]);
        }
        normalize3(p.uVecMm);
        normalize3(p.vVecMm);
        poses.push_back(p);
    }
    return poses;
}

bool loadModularPosesCsv(const QString &csvPath,
                         std::vector<ModularViewPose> *outPoses,
                         QString *error) {
    if (!outPoses) return false;
    outPoses->clear();
    QFile f(csvPath);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) {
        if (error) *error = QStringLiteral("Failed to open modular poses CSV: %1").arg(csvPath);
        return false;
    }
    QTextStream ts(&f);
    while (!ts.atEnd()) {
        const QString line = ts.readLine().trimmed();
        if (line.isEmpty() || line.startsWith(QLatin1Char('#'))) continue;
        const QStringList cols = line.split(QRegularExpression(QStringLiteral("[,;\t ]+")), Qt::SkipEmptyParts);
        if (cols.size() < 12) continue;
        double vals[12] = {};
        bool allOk = true;
        const int off = (cols.size() >= 13) ? 1 : 0; // Allow optional leading view index column
        for (int i = 0; i < 12; ++i) {
            bool ok = false;
            vals[i] = cols[off + i].toDouble(&ok);
            if (!ok || !std::isfinite(vals[i])) {
                allOk = false;
                break;
            }
        }
        if (!allOk) continue;
        ModularViewPose p;
        for (int k = 0; k < 3; ++k) {
            p.srcMm[k] = static_cast<float>(vals[k]);
            p.detCenterMm[k] = static_cast<float>(vals[3 + k]);
            p.uVecMm[k] = static_cast<float>(vals[6 + k]);
            p.vVecMm[k] = static_cast<float>(vals[9 + k]);
        }
        normalize3(p.uVecMm);
        normalize3(p.vVecMm);
        outPoses->push_back(p);
    }
    if (outPoses->size() < 2) {
        if (error) *error = QStringLiteral("Modular poses CSV must contain at least 2 valid 12-column rows: %1").arg(csvPath);
        outPoses->clear();
        return false;
    }
    return true;
}

ReconDatasetInfo scanSingleSinogram2DFile(const QString &filePath, bool forceRawBinary) {
    ReconDatasetInfo out;
    const QFileInfo inputFi(filePath);
    const QString lo = inputFi.fileName().toLower();
    out.valid = true;
    out.directory = inputFi.absolutePath();
    out.framePaths = {inputFi.absoluteFilePath()};
    out.inferredModality = ReconModality::FanBeam;
    ReconGeometry g;
    g.modality = ReconModality::FanBeam;
    g.fanInputLayout = FanInputLayout::SingleSinogram2D;
    g.detRows = 1;
    g.forceRawBinary = forceRawBinary;
    if (!forceRawBinary && (lo.endsWith(QStringLiteral(".tif")) || lo.endsWith(QStringLiteral(".tiff")))) {
        io::LoadedCtImage probe;
        QString loadErr;
        if (!io::loadCtImageFile(inputFi.absoluteFilePath(), &probe, &loadErr, -1,
                                 io::ImageDecodeOptions::forBatch()) ||
            !probe.native || !probe.native->hasPixelData()) {
            out.valid = false;
            out.errorText = QStringLiteral("Failed to probe 2D sinogram TIFF: %1").arg(loadErr);
            return out;
        }
        out.format = (probe.native->type == io::RawPixelType::Float32) ? ProjectionFormat::TiffFloat32
                                                                       : ProjectionFormat::TiffUInt16;
        g.detCols = probe.native->width;
        g.totalFrames = std::max(2, probe.native->height);
        g.uCorPx = 0.5 * static_cast<double>(g.detCols - 1);
        out.metadataSourceSummary =
            QStringLiteral("2D Sinogram TIFF (%1 angles x %2 cols)").arg(g.totalFrames).arg(g.detCols);
    } else {
        out.format = ProjectionFormat::RawBinary;
        out.metadataSourceSummary = QStringLiteral("2D Sinogram RAW (%1)").arg(inputFi.fileName());
    }
    g.vCenterPx = 0.0;
    g.projsPerTurn = g.totalFrames;
    const double mag = std::max(1e-6, g.magnification());
    const double halfXY = 0.45 * static_cast<double>(g.detCols) * g.pixelWidthMm / mag;
    out.detectedGeometry = g;
    out.suggestedRoi = {-halfXY, +halfXY, -halfXY, +halfXY, -0.5 * g.voxelHeightMm, +0.5 * g.voxelHeightMm};
    return out;
}

bool loadSingleSinogram2DAttenuation(const ReconDatasetInfo &info,
                                     const ReconGeometry &geom,
                                     const std::vector<float> &darkField,
                                     const std::vector<float> &airField,
                                     std::vector<float> *outAttenuation,
                                     QString *error) {
    if (!outAttenuation || !info.valid || info.framePaths.isEmpty()) {
        if (error) *error = QStringLiteral("Invalid 2D sinogram dataset");
        return false;
    }
    const int numAngles = std::max(2, geom.totalFrames);
    const int detCols = std::max(4, geom.detCols);

    // Load the 2D sinogram image where image rows = numAngles and image cols = detCols
    helical::DatasetScanInfo sinoInfo = info.toHelicalScanInfo();
    sinoInfo.framePaths = {info.framePaths.first()};
    helical::HelicalGeometryParams hp = geom.toHelicalParams();
    hp.detRows = numAngles;
    hp.detCols = detCols;

    std::vector<float> raw2d;
    if (!helical::loadProjectionFloat32(sinoInfo, hp, 0, &raw2d, error)) {
        return false;
    }
    const std::size_t total = static_cast<std::size_t>(numAngles) * static_cast<std::size_t>(detCols);
    if (raw2d.size() < total) {
        if (error) *error = QStringLiteral("2D sinogram size mismatch");
        return false;
    }

    // Determine whether values are post-log attenuation (e.g. Float32 in [0..16]) or transmission counts
    float maxV = 0.0f;
    for (float v : raw2d) {
        if (std::isfinite(v) && v > maxV) maxV = v;
    }
    const bool alreadyAttenuation = (maxV <= 20.0f &&
                                     geom.darkFlat.airMode == AirFieldMode::AutoPureAirPlane &&
                                     geom.darkFlat.darkMode == DarkFieldMode::None);
    outAttenuation->assign(total, 0.0f);
    if (alreadyAttenuation) {
        for (std::size_t i = 0; i < total; ++i) {
            const float v = raw2d[i];
            (*outAttenuation)[i] = (std::isfinite(v) && v > 0.0f) ? v : 0.0f;
        }
        return true;
    }

    // Convert transmission counts -> Beer-Lambert attenuation using border/fixed air I0 & dark
    const double darkScalar = (geom.darkFlat.darkMode == DarkFieldMode::FixedScalar)
                                  ? geom.darkFlat.darkFixedValue
                                  : (!darkField.empty() ? static_cast<double>(darkField[0]) : 0.0);
    double defaultI0 = std::max<double>(1.0, static_cast<double>(maxV));
    if (geom.darkFlat.airMode == AirFieldMode::FixedScalar && geom.darkFlat.airFixedValue > 1.0) {
        defaultI0 = geom.darkFlat.airFixedValue;
    } else if (airField.size() >= static_cast<std::size_t>(detCols)) {
        double sum = 0.0;
        for (int c = 0; c < detCols; ++c) sum += airField[static_cast<std::size_t>(c)];
        if (sum > detCols) defaultI0 = sum / static_cast<double>(detCols);
    }

    for (int v = 0; v < numAngles; ++v) {
        const float *src = raw2d.data() + static_cast<std::size_t>(v) * detCols;
        float *dst = outAttenuation->data() + static_cast<std::size_t>(v) * detCols;
        // Estimate per-row border air if auto drift is enabled
        double rowI0 = defaultI0;
        if (geom.darkFlat.airMode == AirFieldMode::AutoPureAirPlane && detCols >= 16) {
            const int bw = std::clamp(geom.darkFlat.airBorderWidthPx, 2, detCols / 8);
            double s = 0.0;
            int n = 0;
            for (int c = 0; c < bw; ++c) {
                s += static_cast<double>(src[c]) + static_cast<double>(src[detCols - 1 - c]);
                n += 2;
            }
            if (n > 0 && s / n > darkScalar + 1.0) rowI0 = s / static_cast<double>(n);
        }
        for (int c = 0; c < detCols; ++c) {
            const double i0 = (airField.size() >= static_cast<std::size_t>(detCols) &&
                               geom.darkFlat.airMode == AirFieldMode::ExternalFile)
                                  ? static_cast<double>(airField[static_cast<std::size_t>(c)])
                                  : rowI0;
            const double iv = std::max(1e-3, static_cast<double>(src[c]) - darkScalar);
            const double denom = std::max(1e-3, i0 - darkScalar);
            const double att = -std::log(iv / denom);
            dst[c] = (std::isfinite(att) && att > 0.0) ? static_cast<float>(att) : 0.0f;
        }
    }
    return true;
}

bool parsePhoenixPcaGeometry(const QString &pcaPath,
                             ReconGeometry *geom,
                             ReconRoiBox *suggestedRoiOut,
                             bool *isLaminographyOut,
                             QString *summaryOut) {
    if (!geom || !QFileInfo::exists(pcaPath)) return false;
    QFile f(pcaPath);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) return false;

    double fod = 0.0, fdd = 0.0, cx = -1.0, cy = -1.0, calibVal = 0.0, tilt = 0.0, oblique = 0.0;
    double pxX = 0.0, pxY = 0.0, rotSector = 360.0, freeRay = 0.0, objHeight = 0.0;
    double roiLoH = 0.0, roiHiH = 0.0, roiW = 0.0, roiH = 0.0;
    int dimX = 0, dimY = 0;
    bool hasPlanarSection = false;
    bool hasRoiBounds = false;

    QString section;
    QTextStream ts(&f);
    while (!ts.atEnd()) {
        const QString line = ts.readLine().trimmed();
        if (line.isEmpty() || line.startsWith(QLatin1Char(';')) || line.startsWith(QLatin1Char('#'))) continue;
        if (line.startsWith(QLatin1Char('[')) && line.endsWith(QLatin1Char(']'))) {
            section = line.mid(1, line.size() - 2).trimmed();
            if (section.compare(QStringLiteral("PlanarCTReco"), Qt::CaseInsensitive) == 0) {
                hasPlanarSection = true;
            }
            continue;
        }
        const int eq = line.indexOf(QLatin1Char('='));
        if (eq <= 0) continue;
        const QString key = line.left(eq).trimmed();
        const QString valStr = line.mid(eq + 1).trimmed();
        bool ok = false;
        const double v = valStr.toDouble(&ok);
        if (!ok || !std::isfinite(v)) continue;

        if (section.compare(QStringLiteral("Geometry"), Qt::CaseInsensitive) == 0) {
            if (key == QStringLiteral("FOD")) fod = v;
            else if (key == QStringLiteral("FDD")) fdd = v;
            else if (key == QStringLiteral("cx")) cx = v;
            else if (key == QStringLiteral("cy")) cy = v;
            else if (key == QStringLiteral("CalibValue")) calibVal = v;
            else if (key == QStringLiteral("Tilt")) tilt = v;
            else if (key == QStringLiteral("Oblique")) oblique = v;
        } else if (section.compare(QStringLiteral("CT"), Qt::CaseInsensitive) == 0) {
            if (key == QStringLiteral("RotationSector") && v > 1.0) rotSector = v;
        } else if (section.compare(QStringLiteral("Trajectory"), Qt::CaseInsensitive) == 0) {
            if (key == QStringLiteral("PlanarCTObjHeight")) objHeight = v;
        } else if (section.compare(QStringLiteral("PlanarCTReco"), Qt::CaseInsensitive) == 0) {
            if (key == QStringLiteral("ROILowerHeight")) { roiLoH = v; hasRoiBounds = true; }
            else if (key == QStringLiteral("ROIUpperHeight")) { roiHiH = v; hasRoiBounds = true; }
            else if (key == QStringLiteral("ROIWidthX")) roiW = v;
            else if (key == QStringLiteral("ROIWidthY")) roiH = v;
        } else if (section.compare(QStringLiteral("Image"), Qt::CaseInsensitive) == 0) {
            if (key == QStringLiteral("DimX")) dimX = static_cast<int>(std::lround(v));
            else if (key == QStringLiteral("DimY")) dimY = static_cast<int>(std::lround(v));
            else if (key == QStringLiteral("FreeRay")) freeRay = v;
        } else if (section.compare(QStringLiteral("Detector"), Qt::CaseInsensitive) == 0) {
            if (key == QStringLiteral("PixelsizeX")) pxX = v;
            else if (key == QStringLiteral("PixelsizeY")) pxY = v;
        }
    }

    if (fod <= 1.0 || fdd <= fod) return false;
    geom->sodMm = fod;
    geom->sddMm = fdd;
    if (dimX > 0) geom->detCols = dimX;
    if (dimY > 0) geom->detRows = dimY;
    if (pxX > 1e-5) geom->pixelWidthMm = pxX;
    if (pxY > 1e-5) geom->pixelHeightMm = pxY;
    const double effCx = (cx >= 0.0) ? (cx + calibVal) : -1.0;
    geom->angularSpanDeg = rotSector;
    geom->verticalFlip = true;
    geom->rotationDir = RotationDirection::Clockwise;
    if (effCx >= 0.0 && effCx < static_cast<double>(std::max(1, geom->detCols))) geom->uCorPx = effCx;
    if (cy >= 0.0 && cy < static_cast<double>(std::max(1, geom->detRows))) {
        geom->vCenterPx = geom->verticalFlip ? (static_cast<double>(std::max(1, geom->detRows) - 1) - cy) : cy;
    }
    const double nomVox = geom->pixelWidthMm / std::max(1e-6, geom->magnification());
    geom->voxelWidthMm = nomVox;
    geom->voxelHeightMm = nomVox;
    if (freeRay > 10.0) {
        geom->darkFlat.darkMode = DarkFieldMode::None;
        geom->darkFlat.airMode = AirFieldMode::FixedScalar;
        geom->darkFlat.airFixedValue = freeRay;
        geom->darkFlat.perViewAirDriftNorm = false;
    }

    const double effTilt = (std::abs(tilt) > 1.0) ? std::abs(tilt) : std::abs(oblique);
    const bool isCl = (effTilt > 1.0) || hasPlanarSection;
    if (isCl) {
        geom->modality = ReconModality::Laminography;
        geom->clTrajectoryMode = ClTrajectoryMode::RotaryTilted;
        geom->clTiltAngleDeg = std::clamp(effTilt > 1.0 ? effTilt : 45.0, 5.0, 89.0);
    }
    if (isLaminographyOut) *isLaminographyOut = isCl;

    if (suggestedRoiOut && isCl) {
        const double halfX = (roiW > 16.0) ? (0.5 * roiW * nomVox)
                                           : (0.35 * static_cast<double>(geom->detCols) * nomVox);
        const double halfY = (roiH > 16.0) ? (0.5 * roiH * nomVox)
                                           : (0.35 * static_cast<double>(geom->detRows) * nomVox);
        suggestedRoiOut->xMinMm = -halfX;
        suggestedRoiOut->xMaxMm = +halfX;
        suggestedRoiOut->yMinMm = -halfY;
        suggestedRoiOut->yMaxMm = +halfY;
        if (hasRoiBounds && roiHiH > roiLoH) {
            suggestedRoiOut->zMinMm = objHeight + roiLoH * nomVox;
            suggestedRoiOut->zMaxMm = objHeight + roiHiH * nomVox;
        } else {
            suggestedRoiOut->zMinMm = objHeight - 2.5;
            suggestedRoiOut->zMaxMm = objHeight + 2.5;
        }
    }
    if (summaryOut) {
        if (!summaryOut->isEmpty()) *summaryOut += QStringLiteral(" + ");
        *summaryOut += QFileInfo(pcaPath).fileName();
    }
    return true;
}

namespace {

int findNearestAngleFrameWithErr(const std::vector<double> &anglesDeg, double targetMod360, double *outErrDeg) {
    if (anglesDeg.empty()) {
        if (outErrDeg) *outErrDeg = 180.0;
        return 0;
    }
    int bestIdx = 0;
    double bestErr = 1e9;
    for (std::size_t i = 0; i < anglesDeg.size(); ++i) {
        double a = std::fmod(anglesDeg[i], 360.0);
        if (a < 0.0) a += 360.0;
        double d = std::abs(a - targetMod360);
        if (d > 180.0) d = 360.0 - d;
        if (d < bestErr) {
            bestErr = d;
            bestIdx = static_cast<int>(i);
        }
    }
    if (outErrDeg) *outErrDeg = bestErr;
    return bestIdx;
}

} // namespace

OrthogonalScoutResult buildCbctOrthogonalScouts(const ReconDatasetInfo &info,
                                                const ReconGeometry &geom,
                                                const std::vector<float> &darkField,
                                                const std::vector<float> &airField,
                                                const std::atomic<bool> *cancelFlag) {
    OrthogonalScoutResult res;
    if (!info.valid || geom.detRows <= 0 || geom.detCols <= 0 || info.framePaths.isEmpty()) {
        res.errorText = QStringLiteral("Invalid CBCT dataset or geometry parameters");
        return res;
    }
    if (!validateDarkFlatFields(geom, darkField, airField, &res.errorText)) {
        return res;
    }

    // CRITICAL COORDINATE-SYSTEM INVARIANT (do NOT break without re-verifying LEAP parameters.cpp!):
    //   OrthogonalScoutResult contract requires:
    //     - front0Deg / back180Deg  -> left Y-Z canvas  (horizontal = +Y mm, vertical = +Z mm)
    //     - side90Deg / side270Deg  -> right X-Z canvas (horizontal = +X mm, vertical = +Z mm)
    //
    //   1) LEAP CONE & FAN (`set_conebeam` / `set_fanbeam` -> `parameters::set_angles()`):
    //      LEAP internally shifts every input angle by -90 deg: phi_internal = phi_deg - 90 deg!
    //      Substituting phi_internal into LEAP's backprojector gives:
    //        u_ind = (sdd / pw) * (tau + x*cos(phi_deg) + y*sin(phi_deg)) / L + uCorPx
    //        v_ind = (sdd / ph) * (+z) / L + vCenterPx
    //      Therefore, in LEAP CONE/FAN world coordinates:
    //        - phi_deg =  90 deg -> u = +Y (uSign = +1, unmirrored)  [Y-Z primary]
    //        - phi_deg = 270 deg -> u = -Y (uSign = -1, mirrored)    [Y-Z opposite]
    //        - phi_deg =   0 deg -> u = +X (uSign = +1, unmirrored)  [X-Z primary]
    //        - phi_deg = 180 deg -> u = -X (uSign = -1, mirrored)    [X-Z opposite]
    //      Forgetting LEAP's -90 deg shift swaps X<->Y and negates Y, causing off-center / asymmetric
    //      workpieces framed tightly in the 4-angle overlay to be clipped during reconstruction!
    //
    //   2) LEAP MODULAR Laminography (`generateLaminographyPoses`, NO -90 deg shift):
    //      uVec = (-sin(phi_deg), +cos(phi_deg), 0) -> u = -x*sin(phi_deg) + y*cos(phi_deg):
    //        - phi_deg =   0 deg -> u = +Y (uSign = +1),  180 deg -> u = -Y (uSign = -1)
    //        - phi_deg =  90 deg -> u = -X (uSign = -1),  270 deg -> u = +X (uSign = +1)
    const bool usesLeapMinus90 = (geom.modality == ReconModality::ConeBeam || geom.modality == ReconModality::FanBeam);
    const int frontPriDeg = usesLeapMinus90 ? 90 : 0;
    const int frontOppDeg = usesLeapMinus90 ? 270 : 180;
    const double frontPriSign = +1.0;
    const double frontOppSign = -1.0;

    const int sidePriDeg = usesLeapMinus90 ? 0 : 90;
    const int sideOppDeg = usesLeapMinus90 ? 180 : 270;
    const double sidePriSign = usesLeapMinus90 ? +1.0 : -1.0;
    const double sideOppSign = -sidePriSign;

    const auto angles = geom.effectiveAnglesDeg();
    double errFP = 0.0, errFO = 0.0, errSP = 0.0, errSO = 0.0;
    const int idxFP = findNearestAngleFrameWithErr(angles, static_cast<double>(frontPriDeg), &errFP);
    const int idxFO = findNearestAngleFrameWithErr(angles, static_cast<double>(frontOppDeg), &errFO);
    const int idxSP = findNearestAngleFrameWithErr(angles, static_cast<double>(sidePriDeg), &errSP);
    const int idxSO = findNearestAngleFrameWithErr(angles, static_cast<double>(sideOppDeg), &errSO);

    const double mag = std::max(1e-6, geom.magnification());
    const double isoU = geom.pixelWidthMm / mag;
    const double isoZ = geom.pixelHeightMm / mag;
    const double detWidthIso = static_cast<double>(geom.detCols) * isoU;
    // Account for object-side TX offset (LEAP tau): u_ind = (tau + uSign*uIso)/isoU + uCorPx.
    const double tauMm = usesLeapMinus90 ? geom.txOffset.effectiveTauMm() : 0.0;
    const double leftReachIso = std::abs((-0.5 - geom.uCorPx) * isoU - tauMm);
    const double rightReachIso = std::abs((static_cast<double>(geom.detCols) - 0.5 - geom.uCorPx) * isoU - tauMm);
    const double halfU = std::max(0.5 * detWidthIso, std::max(leftReachIso, rightReachIso));
    // Honor geom.vCenterPx directly so vertical Z ROI coordinates match LEAP v_ind = z/isoZ + vCenterPx exactly.
    const double zMinIso = (-0.5 - geom.vCenterPx) * isoZ;
    const double zMaxIso = (static_cast<double>(geom.detRows) - 0.5 - geom.vCenterPx) * isoZ;

    const int targetW = std::min(512, geom.detCols);
    const int targetH = std::max(64, static_cast<int>(std::llround(
        static_cast<double>(targetW) * (zMaxIso - zMinIso) / std::max(1e-6, 2.0 * halfU))));
    res.width = targetW;
    res.height = targetH;
    res.uMinMm = -halfU;
    res.uMaxMm = +halfU;
    res.zMinMm = zMinIso;
    res.zMaxMm = zMaxIso;
    res.validZMinMm = zMinIso;
    res.validZMaxMm = zMaxIso;
    res.mmPerPxU = (res.uMaxMm - res.uMinMm) / static_cast<double>(targetW);
    res.mmPerPxZ = (res.zMaxMm - res.zMinMm) / static_cast<double>(targetH);
    res.baseCorPx = geom.uCorPx;
    res.isoMmPerDetPx = isoU;
    res.rotationCcw = false;
    res.shiftSignFront = frontPriSign;
    res.shiftSignBack = frontOppSign;
    res.shiftSignSidePrimary = sidePriSign;
    res.shiftSignSideOpposite = sideOppSign;
    res.frontPrimaryAngleDeg = frontPriDeg;
    res.frontOppositeAngleDeg = frontOppDeg;
    res.sidePrimaryAngleDeg = sidePriDeg;
    res.sideOppositeAngleDeg = sideOppDeg;

    const auto hInfo = info.toHelicalScanInfo();
    const auto hParams = geom.toHelicalParams();
    const float *darkPtr = darkField.empty() ? nullptr : darkField.data();
    const double maxCol = static_cast<double>(std::max(0, geom.detCols - 1));
    const double maxRow = static_cast<double>(std::max(0, geom.detRows - 1));

    auto sampleView = [&](int frameIdx, double uSign, std::vector<float> *dst) -> bool {
        if (cancelFlag && cancelFlag->load()) return false;
        std::vector<float> raw;
        QString err;
        if (!helical::loadProjectionFloat32(hInfo, hParams, frameIdx, &raw, &err)) {
            res.errorText = err;
            return false;
        }
        std::vector<float> att(static_cast<std::size_t>(geom.detRows) * geom.detCols, 0.0f);
        convertRawFrameToAttenuationSlab(raw.data(), darkPtr, airField.data(),
                                         geom.detRows, geom.detCols, 0, geom.detRows - 1,
                                         geom.verticalFlip, geom.darkFlat.perViewAirDriftNorm,
                                         geom.darkFlat.airBorderWidthPx, att.data());

        dst->assign(static_cast<std::size_t>(targetW) * targetH, 0.0f);
        const bool singleRowFan = (geom.detRows == 1);
        for (int r = 0; r < targetH; ++r) {
            int r0 = 0;
            int r1 = 0;
            float rf = 0.0f;
            if (!singleRowFan) {
                // Canvas row 0 is +Z (zMaxMm); in att, row index increases with +Z matching LEAP v_ind = z/isoZ + vCenterPx.
                const double zMm = res.zMaxMm - (static_cast<double>(r) + 0.5) * res.mmPerPxZ;
                const double rowF = zMm / std::max(1e-9, isoZ) + geom.vCenterPx;
                if (rowF < 0.0 || rowF > maxRow) continue;
                r0 = std::clamp(static_cast<int>(std::floor(rowF)), 0, geom.detRows - 2);
                r1 = std::min(geom.detRows - 1, r0 + 1);
                rf = static_cast<float>(std::clamp(rowF - r0, 0.0, 1.0));
            }
            const float *srcRow0 = att.data() + static_cast<std::size_t>(r0) * geom.detCols;
            const float *srcRow1 = att.data() + static_cast<std::size_t>(r1) * geom.detCols;
            float *dstRow = dst->data() + static_cast<std::size_t>(r) * targetW;
            for (int c = 0; c < targetW; ++c) {
                const double uIsoMm = res.uMinMm + (static_cast<double>(c) + 0.5) * res.mmPerPxU;
                // Direct raw detector column: rawColF = (tauMm + uSign * uIsoMm) / isoU + uCorPx.
                // Increasing uCorPx by +d shifts uIso -> uIso - uSign*d*isoU, matching shiftSign = uSign.
                const double rawColF = (tauMm + uSign * uIsoMm) / std::max(1e-9, isoU) + geom.uCorPx;
                if (rawColF < 0.0 || rawColF > maxCol) continue;
                if (geom.detCols < 2) {
                    dstRow[c] = srcRow0[0] * (1.0f - rf) + srcRow1[0] * rf;
                } else {
                    const int c0 = std::clamp(static_cast<int>(std::floor(rawColF)), 0, geom.detCols - 2);
                    const float cf = static_cast<float>(std::clamp(rawColF - c0, 0.0, 1.0));
                    const float v0 = srcRow0[c0] * (1.0f - cf) + srcRow0[c0 + 1] * cf;
                    const float v1 = srcRow1[c0] * (1.0f - cf) + srcRow1[c0 + 1] * cf;
                    dstRow[c] = v0 * (1.0f - rf) + v1 * rf;
                }
            }
        }
        return true;
    };

    // Guard short-scan and limited-angle datasets (e.g. CW/CCW 210 deg, non-zero start, irregular angles):
    // apply the circular angular error threshold uniformly to ALL FOUR cardinal directions so an oblique
    // projection is never mislabeled as a primary or opposite orthogonal scout or fed into auto-ROI.
    constexpr double kMaxOrthoAngleErrDeg = 15.0;
    const bool hasFrontPri = (errFP <= kMaxOrthoAngleErrDeg);
    const bool hasFrontOpp = (errFO <= kMaxOrthoAngleErrDeg);
    const bool hasSidePri = (errSP <= kMaxOrthoAngleErrDeg);
    const bool hasSideOpp = (errSO <= kMaxOrthoAngleErrDeg);

    if (!hasFrontPri && !hasFrontOpp && !hasSidePri && !hasSideOpp) {
        res.errorText = QStringLiteral(
            "No near-orthogonal projections within %1 deg of cardinal axes; orthogonal scouts and auto-ROI unavailable.")
                            .arg(kMaxOrthoAngleErrDeg, 0, 'f', 1);
        return res;
    }

    if ((hasFrontPri && !sampleView(idxFP, frontPriSign, &res.front0Deg)) ||
        (hasFrontOpp && !sampleView(idxFO, frontOppSign, &res.back180Deg)) ||
        (hasSidePri && !sampleView(idxSP, sidePriSign, &res.side90Deg)) ||
        (hasSideOpp && !sampleView(idxSO, sideOppSign, &res.side270Deg))) {
        if (res.errorText.isEmpty()) res.errorText = QStringLiteral("Canceled");
        return res;
    }

    res.ok = true;
    return res;
}

} // namespace ct::recon
