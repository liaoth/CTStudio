#include "processing/recon/ReconBatchQueue.h"

#include "Logging.h"

#include <QCollator>
#include <QDir>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>
#include <cmath>
#include <vector>

namespace ct::recon {
namespace {

bool isCalibrationArtifactFilename(const QString &fileName) {
    const QString lower = fileName.toLower();
    if (lower.startsWith(QStringLiteral("slice_"))) return true;
    // Token-boundary match prevents false positives on legitimate scan names like
    // `aircraft_0001.tif`, `chair_0001.tif`, `repair_0001.tif`, or `flatpack_0001.tif`.
    static const QRegularExpression kCalibTokenRe(
        QStringLiteral(R"((^|[_\-\s.])(dark|flat|air|gain)([_\-\s.]|$))"),
        QRegularExpression::CaseInsensitiveOption);
    return kCalibTokenRe.match(lower).hasMatch();
}

bool dirHasDirectProjections(const QString &dirPath) {
    const QDir d(dirPath);
    if (!d.exists()) return false;
    const QStringList filters = {
        QStringLiteral("*.rvct"), QStringLiteral("*.tif"),  QStringLiteral("*.tiff"),
        QStringLiteral("*.raw"),  QStringLiteral("*.bin"),  QStringLiteral("*.img"),
        QStringLiteral("*.dat"),  QStringLiteral("*.proj"), QStringLiteral("*.his")};
    const QFileInfoList files = d.entryInfoList(filters, QDir::Files | QDir::Readable);
    int projCount = 0;
    for (const auto &fi : files) {
        if (isCalibrationArtifactFilename(fi.fileName())) continue;
        ++projCount;
        if (projCount >= 8) return true;
    }
    return false;
}

bool isScanRootDir(const QString &dirPath) {
    const QDir d(dirPath);
    if (!d.exists()) return false;
    if (d.exists(QStringLiteral("recon_metadata.json")) && !d.exists(QStringLiteral("output-geometry.json")) &&
        !d.exists(QStringLiteral("geometry.json"))) {
        // Likely an exported slice directory rather than raw projection input
        return false;
    }
    if (dirHasDirectProjections(dirPath)) return true;
    for (const QString &sub : {QStringLiteral("Projection Data"), QStringLiteral("Projections"),
                               QStringLiteral("projections"), QStringLiteral("projection_data"),
                               QStringLiteral("Raw"), QStringLiteral("raw")}) {
        const QString subPath = d.filePath(sub);
        if (QDir(subPath).exists() && dirHasDirectProjections(subPath)) return true;
    }
    return false;
}

void collectScanDirsRecursive(const QString &dirPath,
                              int depth,
                              int maxDepth,
                              QSet<QString> *visitedCanonical,
                              QStringList *out) {
    if (depth > maxDepth) return;
    const QString clean = QDir::cleanPath(dirPath);
    const QFileInfo rootFi(clean);
    if (!rootFi.exists() || !rootFi.isDir()) return;
    const QString canon = rootFi.canonicalFilePath().toLower();
    if (!canon.isEmpty()) {
        if (visitedCanonical->contains(canon)) return;
        visitedCanonical->insert(canon);
    }

    if (isScanRootDir(clean)) {
        out->push_back(clean);
        // Do not descend into Projection Data / Projections children of a discovered scan root
        return;
    }
    if (depth == maxDepth) return;
    const QDir d(clean);
    const QFileInfoList subdirs = d.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::Readable);
    for (const auto &sd : subdirs) {
        if (sd.isSymLink()) continue; // Guard against symlink/junction loops
        const QString name = sd.fileName();
        if (name.startsWith(QLatin1Char('.')) || name.endsWith(QStringLiteral("_recon"), Qt::CaseInsensitive)) {
            continue;
        }
        collectScanDirsRecursive(sd.absoluteFilePath(), depth + 1, maxDepth, visitedCanonical, out);
    }
}

std::vector<float> buildAlignedMaxEnvelope(const std::vector<float> &primary,
                                           const std::vector<float> &opposite,
                                           int w,
                                           int h,
                                           float shiftA,
                                           float shiftB) {
    std::vector<float> env(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0.0f);
    const std::size_t needed = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    const bool hasPri = (w > 1 && h > 0 && primary.size() >= needed);
    const bool hasOpp = (w > 1 && h > 0 && opposite.size() >= needed);
    if (!hasPri && !hasOpp) return env;
    const float safeShiftA = std::isfinite(shiftA) ? shiftA : 0.0f;
    const float safeShiftB = std::isfinite(shiftB) ? shiftB : 0.0f;

    auto sampleRow = [&](const float *row, float xf) -> float {
        if (!std::isfinite(xf) || xf < 0.0f || xf > static_cast<float>(w - 1)) return 0.0f;
        const int x0 = std::clamp(static_cast<int>(std::floor(xf)), 0, w - 2);
        const float fr = xf - static_cast<float>(x0);
        const float v = row[x0] * (1.0f - fr) + row[x0 + 1] * fr;
        return std::isfinite(v) ? v : 0.0f;
    };

    for (int y = 0; y < h; ++y) {
        const float *rA = hasPri ? (primary.data() + static_cast<std::size_t>(y) * w) : nullptr;
        const float *rB = hasOpp ? (opposite.data() + static_cast<std::size_t>(y) * w) : nullptr;
        float *dst = env.data() + static_cast<std::size_t>(y) * w;
        for (int x = 0; x < w; ++x) {
            const float vA = rA ? sampleRow(rA, static_cast<float>(x) + safeShiftA) : 0.0f;
            const float vB = rB ? sampleRow(rB, static_cast<float>(x) + safeShiftB) : 0.0f;
            dst[x] = (rA && rB) ? std::max(vA, vB) : (rA ? vA : vB);
        }
    }
    return env;
}

float estimateEnvelopeThreshold(const std::vector<float> &envA,
                                const std::vector<float> &envB,
                                int w,
                                int h,
                                bool *lowContrastOut) {
    if (lowContrastOut) *lowContrastOut = false;
    std::vector<float> borderVals;
    std::vector<float> allSample;
    const int bw = std::max(2, w / 24);
    borderVals.reserve(static_cast<std::size_t>(h) * bw * 4);
    allSample.reserve(16384);

    auto collect = [&](const std::vector<float> &img) {
        if (img.size() < static_cast<std::size_t>(w) * h) return;
        for (int y = 0; y < h; ++y) {
            const float *row = img.data() + static_cast<std::size_t>(y) * w;
            for (int x = 0; x < bw; ++x) {
                if (std::isfinite(row[x])) borderVals.push_back(row[x]);
                if (std::isfinite(row[w - 1 - x])) borderVals.push_back(row[w - 1 - x]);
            }
            if (y % std::max(1, h / 128) == 0) {
                for (int x = 0; x < w; x += std::max(1, w / 64)) {
                    if (std::isfinite(row[x])) allSample.push_back(row[x]);
                }
            }
        }
    };
    collect(envA);
    collect(envB);
    if (allSample.empty()) return 0.05f;

    std::sort(allSample.begin(), allSample.end());
    const float p10 = allSample[static_cast<std::size_t>(allSample.size() * 10 / 100)];
    const float p99 = allSample[std::min(allSample.size() - 1, static_cast<std::size_t>(allSample.size() * 99 / 100))];

    float bgMed = p10;
    float sigma = 0.005f;
    if (!borderVals.empty()) {
        std::sort(borderVals.begin(), borderVals.end());
        bgMed = borderVals[borderVals.size() / 2];
        std::vector<float> absDev(borderVals.size());
        for (std::size_t i = 0; i < borderVals.size(); ++i) {
            absDev[i] = std::abs(borderVals[i] - bgMed);
        }
        std::sort(absDev.begin(), absDev.end());
        sigma = std::max(0.003f, 1.4826f * absDev[absDev.size() / 2]);
    }
    const float baseFloor = std::max(0.0f, std::min(bgMed, p10));
    const float dynSpan = std::max(0.0f, p99 - baseFloor);
    if (dynSpan < 0.04f) {
        if (lowContrastOut) *lowContrastOut = true;
        return 1e9f; // Empty / ultra-low-contrast scout -> caller falls back to expanded full ROI
    }
    return std::max({baseFloor + 4.5f * sigma, baseFloor + 0.06f * dynSpan, 0.03f});
}

ReconRoiBox expandRoiBounds(const ReconRoiBox &base,
                            double expandXYFrac,
                            double expandZFrac,
                            double uMinMm,
                            double uMaxMm,
                            double zMinLimitMm,
                            double zMaxLimitMm,
                            double minPadUMm,
                            double minPadZMm) {
    ReconRoiBox out = base;
    const double dx = std::max(minPadUMm, base.widthMm() * std::max(0.0, expandXYFrac));
    const double dy = std::max(minPadUMm, base.heightMm() * std::max(0.0, expandXYFrac));
    const double dzTop = std::max(minPadZMm, base.depthMm() * std::max(0.0, expandZFrac));
    // Give the bottom-platform interface an extra 35% cushion on top of expandZFrac
    // so tapered/low-attenuation part bases resting on the turntable are never clipped.
    const double dzBottom = std::max(minPadZMm * 1.35, base.depthMm() * std::max(0.0, expandZFrac) * 1.35);

    out.xMinMm = std::clamp(base.xMinMm - dx, uMinMm, uMaxMm);
    out.xMaxMm = std::clamp(base.xMaxMm + dx, uMinMm, uMaxMm);
    out.yMinMm = std::clamp(base.yMinMm - dy, uMinMm, uMaxMm);
    out.yMaxMm = std::clamp(base.yMaxMm + dy, uMinMm, uMaxMm);
    out.zMinMm = std::clamp(base.zMinMm - dzBottom, zMinLimitMm, zMaxLimitMm);
    out.zMaxMm = std::clamp(base.zMaxMm + dzTop, zMinLimitMm, zMaxLimitMm);
    const double minSpanU = std::max(1e-3, minPadUMm);
    const double minSpanZ = std::max(1e-3, minPadZMm);
    if (out.xMaxMm <= out.xMinMm + minSpanU) {
        out.xMinMm = uMinMm;
        out.xMaxMm = uMaxMm;
    }
    if (out.yMaxMm <= out.yMinMm + minSpanU) {
        out.yMinMm = uMinMm;
        out.yMaxMm = uMaxMm;
    }
    if (out.zMaxMm <= out.zMinMm + minSpanZ) {
        out.zMinMm = zMinLimitMm;
        out.zMaxMm = zMaxLimitMm;
    }
    return out;
}

} // namespace

QString batchQueueItemStateCode(BatchQueueItemState state) {
    switch (state) {
        case BatchQueueItemState::Pending: return QStringLiteral("Pending");
        case BatchQueueItemState::Scanning: return QStringLiteral("Scanning");
        case BatchQueueItemState::CalibratingCor: return QStringLiteral("CalibratingCor");
        case BatchQueueItemState::Reconstructing: return QStringLiteral("Reconstructing");
        case BatchQueueItemState::Completed: return QStringLiteral("Completed");
        case BatchQueueItemState::Skipped: return QStringLiteral("Skipped");
        case BatchQueueItemState::Failed: return QStringLiteral("Failed");
        case BatchQueueItemState::Canceled: return QStringLiteral("Canceled");
    }
    return QStringLiteral("Pending");
}

QStringList discoverScanDirectories(const QString &rootDir, int maxDepth) {
    QStringList discovered;
    if (rootDir.trimmed().isEmpty() || !QDir(rootDir).exists()) return discovered;
    QSet<QString> visitedCanonical;
    collectScanDirsRecursive(rootDir.trimmed(), 0, std::clamp(maxDepth, 0, 5), &visitedCanonical, &discovered);

    QCollator coll;
    coll.setNumericMode(true);
    std::sort(discovered.begin(), discovered.end(), [&](const QString &a, const QString &b) {
        return coll.compare(a, b) < 0;
    });

    // Case-insensitive deduplication (critical on Windows)
    QStringList unique;
    QSet<QString> seenLower;
    for (const QString &p : discovered) {
        const QString key = QDir::cleanPath(p).toLower();
        if (!seenLower.contains(key)) {
            seenLower.insert(key);
            unique.push_back(QDir::cleanPath(p));
        }
    }
    return unique;
}

QString friendlyScanBaseName(const QString &inputDir) {
    const QFileInfo fi(QDir::cleanPath(inputDir));
    QString baseName = fi.fileName();
    const QString lower = baseName.toLower();
    if (lower == QStringLiteral("projection data") || lower == QStringLiteral("projections") ||
        lower == QStringLiteral("projection_data") || lower == QStringLiteral("raw")) {
        const QString parentName = fi.dir().dirName();
        if (!parentName.isEmpty() && parentName != QStringLiteral(".") && !parentName.endsWith(QLatin1Char(':'))) {
            baseName = parentName;
        }
    }
    return baseName.isEmpty() ? QStringLiteral("scan") : baseName;
}

QString resolveBatchItemOutputDir(const QString &inputDir,
                                  BatchQueueOutputMode mode,
                                  const QString &unifiedOutputRoot,
                                  QStringList *usedLowerPaths) {
    const QFileInfo fi(QDir::cleanPath(inputDir));
    const QString baseName = friendlyScanBaseName(inputDir);
    const QString lowerLeaf = fi.fileName().toLower();
    const bool leafIsProjSub = (lowerLeaf == QStringLiteral("projection data") ||
                                lowerLeaf == QStringLiteral("projections") ||
                                lowerLeaf == QStringLiteral("projection_data") ||
                                lowerLeaf == QStringLiteral("raw"));
    QDir parentDir = fi.dir();
    if (leafIsProjSub) parentDir.cdUp();

    QString candidate;
    if (mode == BatchQueueOutputMode::SiblingDirectory) {
        candidate = parentDir.filePath(baseName + QStringLiteral("_recon"));
    } else {
        const QString root = unifiedOutputRoot.trimmed().isEmpty()
                                 ? parentDir.absolutePath()
                                 : QDir::cleanPath(unifiedOutputRoot.trimmed());
        candidate = QDir(root).filePath(baseName);
    }

    if (!usedLowerPaths) return QDir::cleanPath(candidate);

    QString unique = QDir::cleanPath(candidate);
    int suffix = 2;
    while (usedLowerPaths->contains(unique.toLower())) {
        unique = QDir::cleanPath(QStringLiteral("%1_%2").arg(candidate).arg(suffix));
        ++suffix;
    }
    usedLowerPaths->push_back(unique.toLower());
    return unique;
}

ReconRoiBox computeExpandedFourAngleRoi(const OrthogonalScoutResult &scouts,
                                        const ReconRoiBox &fallbackRoi,
                                        double corPx,
                                        double expandXYFrac,
                                        double expandZFrac,
                                        double *bestCorZMmOut,
                                        const ReconGeometry *geomHint) {
    const double zLimitLo = scouts.ok ? scouts.zMinMm : fallbackRoi.zMinMm;
    const double zLimitHi = scouts.ok ? scouts.zMaxMm : fallbackRoi.zMaxMm;
    const bool hasExplicitValidZ = (scouts.ok && scouts.validZMaxMm > scouts.validZMinMm + 1e-3);
    double validZLo = hasExplicitValidZ ? scouts.validZMinMm : zLimitLo;
    double validZHi = hasExplicitValidZ ? scouts.validZMaxMm : zLimitHi;
    const double physZSpan = std::max(0.0, zLimitHi - zLimitLo);
    // Allow modest physical Z extension below/above conservative validZ so object-platform
    // boundaries sitting near the bottom of the scan are never hard-clamped off.
    double zClampLo = hasExplicitValidZ ? std::max(zLimitLo, validZLo - 0.05 * physZSpan) : zLimitLo;
    double zClampHi = hasExplicitValidZ ? std::min(zLimitHi, validZHi + 0.025 * physZSpan) : zLimitHi;

    if (bestCorZMmOut) {
        *bestCorZMmOut = 0.5 * (validZLo + validZHi);
    }

    const double safeCorPx = std::isfinite(corPx) ? corPx : scouts.baseCorPx;

    const std::size_t need = (scouts.width > 0 && scouts.height > 0)
                                 ? static_cast<std::size_t>(scouts.width) * static_cast<std::size_t>(scouts.height)
                                 : 0;
    const bool hasYZ = (need > 0) &&
                       (scouts.front0Deg.size() >= need || scouts.back180Deg.size() >= need);
    const bool hasXZ = (need > 0) &&
                       (scouts.side90Deg.size() >= need || scouts.side270Deg.size() >= need);
    if (!scouts.ok || scouts.width < 8 || scouts.height < 8 || !hasYZ || !hasXZ) {
        if (scouts.ok && (!hasYZ || !hasXZ)) {
            ct::logging::warn("recon.batch_queue",
                              "Orthogonal scout axis missing (hasYZ={} hasXZ={}); disabling pseudo-orthogonal auto-ROI and falling back to expanded ROI",
                              hasYZ, hasXZ);
        }
        const double fallbackPadU = std::min(1.5, std::max(0.05, 0.05 * fallbackRoi.widthMm()));
        const double fallbackPadZ = std::min(1.5, std::max(0.05, 0.05 * fallbackRoi.depthMm()));
        return expandRoiBounds(fallbackRoi, expandXYFrac, expandZFrac,
                               scouts.ok ? scouts.uMinMm : fallbackRoi.xMinMm * 1.2,
                               scouts.ok ? scouts.uMaxMm : fallbackRoi.xMaxMm * 1.2,
                               zClampLo, zClampHi, fallbackPadU, fallbackPadZ);
    }

    const int w = scouts.width;
    const int h = scouts.height;
    const double mmPerPxU = (scouts.uMaxMm - scouts.uMinMm) / static_cast<double>(w);
    const double mmPerPxZ = (scouts.zMaxMm - scouts.zMinMm) / static_cast<double>(h);
    const double minPadU = std::max(2.0 * std::max(1e-4, mmPerPxU), std::min(1.5, 0.02 * (scouts.uMaxMm - scouts.uMinMm)));
    const double minPadZ = std::max(2.0 * std::max(1e-4, mmPerPxZ), std::min(1.5, 0.02 * (validZHi - validZLo)));

    const double dIsoMm = (safeCorPx - scouts.baseCorPx) * scouts.isoMmPerDetPx;
    // Always use explicit per-view shift signs (CBCT/Fan follow LEAP's -90 deg convention, unlike Helical CW/CCW).
    const double s0 = scouts.effectiveShiftSignFront();
    const double s180 = scouts.effectiveShiftSignBack();
    const double s90 = scouts.effectiveShiftSignSidePrimary();
    const double s270 = scouts.effectiveShiftSignSideOpposite();
    const float sh0 = (mmPerPxU > 1e-9) ? static_cast<float>((s0 * dIsoMm) / mmPerPxU) : 0.0f;
    const float sh180 = (mmPerPxU > 1e-9) ? static_cast<float>((s180 * dIsoMm) / mmPerPxU) : 0.0f;
    const float sh90 = (mmPerPxU > 1e-9) ? static_cast<float>((s90 * dIsoMm) / mmPerPxU) : 0.0f;
    const float sh270 = (mmPerPxU > 1e-9) ? static_cast<float>((s270 * dIsoMm) / mmPerPxU) : 0.0f;

    const std::vector<float> yzEnv = buildAlignedMaxEnvelope(scouts.front0Deg, scouts.back180Deg, w, h, sh0, sh180);
    const std::vector<float> xzEnv = buildAlignedMaxEnvelope(scouts.side90Deg, scouts.side270Deg, w, h, sh90, sh270);
    bool lowContrast = false;
    const float thresh = estimateEnvelopeThreshold(yzEnv, xzEnv, w, h, &lowContrast);
    if (lowContrast) {
        ct::logging::warn("recon.batch_queue",
                          "4-angle scout has very low contrast; falling back to expanded full-FOV ROI");
    }

    const int rowValidTop = std::clamp(static_cast<int>(std::floor((scouts.zMaxMm - validZHi) / std::max(1e-9, mmPerPxZ))),
                                       0, h - 1);
    const int rowValidBot = std::clamp(static_cast<int>(std::ceil((scouts.zMaxMm - validZLo) / std::max(1e-9, mmPerPxZ))),
                                       rowValidTop, h - 1);
    const int validRowCount = std::max(1, rowValidBot - rowValidTop + 1);

    // Find best high-detail Z row strictly inside valid Z interior (excluding outer border seams)
    if (bestCorZMmOut && validRowCount >= 3) {
        const int pad = validRowCount / 10;
        const int rLo = std::min(rowValidBot, rowValidTop + pad);
        const int rHi = std::max(rLo, rowValidBot - pad);
        const int colMargin = std::clamp(w / 25, 2, std::max(2, w / 4));
        const double midRow = 0.5 * static_cast<double>(rLo + rHi);
        const double halfSpan = std::max(1.0, 0.5 * static_cast<double>(rHi - rLo));
        double bestScore = -1.0;
        int bestRow = static_cast<int>(std::llround(midRow));
        for (int iy = rLo; iy <= rHi; ++iy) {
            const float *ryz = yzEnv.data() + static_cast<std::size_t>(iy) * w;
            const float *rxz = xzEnv.data() + static_cast<std::size_t>(iy) * w;
            double gradE = 0.0;
            for (int ix = colMargin; ix + colMargin < w; ++ix) {
                const double gy = static_cast<double>(ryz[ix + 1]) - static_cast<double>(ryz[ix - 1]);
                const double gx = static_cast<double>(rxz[ix + 1]) - static_cast<double>(rxz[ix - 1]);
                gradE += gy * gy + gx * gx;
            }
            const double normDist = (static_cast<double>(iy) - midRow) / halfSpan;
            const double centerBias = std::exp(-0.35 * normDist * normDist);
            const double sc = gradE * centerBias;
            if (sc > bestScore) {
                bestScore = sc;
                bestRow = iy;
            }
        }
        *bestCorZMmOut = std::clamp(scouts.zMaxMm - (static_cast<double>(bestRow) + 0.5) * mmPerPxZ,
                                    validZLo, validZHi);
    }

    // Detect outermost silhouette bounds across 4-angle overlapped Max-Envelope views
    const int minColHits = std::max(2, validRowCount / 80);
    const int minRowHits = std::max(2, w / 120);

    auto findHorizontalSpan = [&](const std::vector<float> &env, double *loMm, double *hiMm) -> bool {
        int cLo = w, cHi = -1;
        for (int ix = 0; ix < w; ++ix) {
            int hits = 0;
            for (int iy = rowValidTop; iy <= rowValidBot; ++iy) {
                if (env[static_cast<std::size_t>(iy) * w + ix] > thresh) {
                    ++hits;
                    if (hits >= minColHits) break;
                }
            }
            if (hits >= minColHits) {
                cLo = std::min(cLo, ix);
                cHi = std::max(cHi, ix);
            }
        }
        if (cHi <= cLo + 2) return false;
        *loMm = scouts.uMinMm + static_cast<double>(cLo) * mmPerPxU;
        *hiMm = scouts.uMinMm + static_cast<double>(cHi + 1) * mmPerPxU;
        return true;
    };

    ReconRoiBox detected = fallbackRoi;
    double y0 = 0.0, y1 = 0.0, x0 = 0.0, x1 = 0.0;
    if (findHorizontalSpan(yzEnv, &y0, &y1)) {
        detected.yMinMm = y0;
        detected.yMaxMm = y1;
    }
    if (findHorizontalSpan(xzEnv, &x0, &x1)) {
        detected.xMinMm = x0;
        detected.xMaxMm = x1;
    }

    // For helical scans, tighten PI-margin from the hardcoded 34 mm / +20-frame heuristic to the
    // actual detected object radius so slender or centered workpieces recover full exact Z height.
    if (geomHint && geomHint->modality == ReconModality::Helical &&
        geomHint->pitchMmPerTurn > 1e-6 && geomHint->sodMm > 1.0 && physZSpan > 1e-3) {
        const double expX = std::max(minPadU, detected.widthMm() * std::max(0.0, expandXYFrac));
        const double expY = std::max(minPadU, detected.heightMm() * std::max(0.0, expandXYFrac));
        const double maxAbsX = std::max(std::abs(detected.xMinMm - expX), std::abs(detected.xMaxMm + expX));
        const double maxAbsY = std::max(std::abs(detected.yMinMm - expY), std::abs(detected.yMaxMm + expY));
        const double partRadiusMm = std::max(1.0, std::hypot(maxAbsX, maxAbsY));
        const double halfFanRad = std::asin(std::clamp(partRadiusMm / geomHint->sodMm, 0.0, 0.92));
        constexpr double kPi = 3.14159265358979323846;
        const double exactPiMarginMm =
            std::min(0.42 * physZSpan, ((0.5 * kPi + halfFanRad) / (2.0 * kPi)) * geomHint->pitchMmPerTurn);
        validZLo = std::min(validZLo, zLimitLo + exactPiMarginMm);
        validZHi = std::max(validZHi, zLimitHi - exactPiMarginMm);
        zClampLo = std::max(zLimitLo, validZLo - 0.05 * physZSpan);
        zClampHi = std::min(zLimitHi, validZHi + 0.025 * physZSpan);
    }

    const int rowClampTop = std::clamp(static_cast<int>(std::floor((scouts.zMaxMm - zClampHi) / std::max(1e-9, mmPerPxZ))),
                                       0, h - 1);
    const int rowClampBot = std::clamp(static_cast<int>(std::ceil((scouts.zMaxMm - zClampLo) / std::max(1e-9, mmPerPxZ))),
                                       rowClampTop, h - 1);

    int rTop = h, rBot = -1;
    for (int iy = rowClampTop; iy <= rowClampBot; ++iy) {
        const float *ryz = yzEnv.data() + static_cast<std::size_t>(iy) * w;
        const float *rxz = xzEnv.data() + static_cast<std::size_t>(iy) * w;
        int hits = 0;
        for (int ix = 0; ix < w; ++ix) {
            if (ryz[ix] > thresh || rxz[ix] > thresh) {
                ++hits;
                if (hits >= minRowHits) break;
            }
        }
        if (hits >= minRowHits) {
            rTop = std::min(rTop, iy);
            rBot = std::max(rBot, iy);
        }
    }
    if (rBot > rTop + 2) {
        const double detZHi = scouts.zMaxMm - static_cast<double>(rTop) * mmPerPxZ;
        const double detZLo = scouts.zMaxMm - static_cast<double>(rBot + 1) * mmPerPxZ;
        detected.zMinMm = std::max(zClampLo, detZLo);
        detected.zMaxMm = std::min(zClampHi, detZHi);
        if (detected.zMaxMm <= detected.zMinMm + minPadZ) {
            detected.zMinMm = zClampLo;
            detected.zMaxMm = zClampHi;
        }
    }

    // Apply X/Y expansion and Z expansion (+ extra bottom platform cushion), clamped to scan bounds!
    return expandRoiBounds(detected, expandXYFrac, expandZFrac,
                           scouts.uMinMm, scouts.uMaxMm, zClampLo, zClampHi, minPadU, minPadZ);
}

} // namespace ct::recon
