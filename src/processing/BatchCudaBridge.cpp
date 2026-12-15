#include "BatchExecutionInternal.h"
#include "processing/CalibrationAlgorithms.h"
#ifdef CT_CUDA_BATCH
#include "BatchCuda.h"
#endif

#include <QFileInfo>
#include <algorithm>
#include <cmath>
#include <cstring>

namespace ct::proc {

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

#ifdef CT_CUDA_BATCH
namespace detail {
using namespace io;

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
                         bool roiAlreadyApplied,
                         const QRect &appliedRoi) {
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

} // namespace detail
#endif

} // namespace ct::proc
