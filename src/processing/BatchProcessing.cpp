#include "BatchExecutionInternal.h"

#include <QCollator>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSet>
#include <QStorageInfo>
#include <QTemporaryDir>
#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>

namespace ct::proc {
using namespace io;
using namespace detail;

namespace {
QJsonArray rectJson(QRect r) {
    return {r.x(), r.y(), r.width(), r.height()};
}
QRect rectFromJson(QJsonArray r) {
    return {r.at(0).toInt(), r.at(1).toInt(), r.at(2).toInt(), r.at(3).toInt()};
}
} // namespace

QJsonObject BatchProcessingPlan::toJson() const {
    QJsonObject labels, regions;
    for (auto i = groups.begin(); i != groups.end(); ++i)
        labels.insert(i.key(), i.value());
    for (auto i = groupRegions.begin(); i != groupRegions.end(); ++i)
        regions.insert(i.key(), rectJson(i.value()));
    QJsonArray weights;
    for (double d : exposures)
        weights.append(d);
    const auto effOob = effectiveOutOfBoundsMode();
    return {
        {QStringLiteral("version"), 2},
        {QStringLiteral("inputs"), QJsonArray::fromStringList(inputs)},
        {QStringLiteral("directory"), directory},
        {QStringLiteral("extension"), extension},
        {QStringLiteral("prefix"), prefix},
        {QStringLiteral("suffix"), suffix},
        {QStringLiteral("commonInputRoot"), commonInputRoot},
        {QStringLiteral("target"), target},
        {QStringLiteral("mapping"), int(mapping)},
        {QStringLiteral("backend"), int(backend)},
        {QStringLiteral("workers"), workers},
        {QStringLiteral("memoryBudgetPercent"), std::clamp(memoryBudgetPercent, 10, 90)},
        {QStringLiteral("quality"), quality},
        {QStringLiteral("groupSize"), groupSize},
        {QStringLiteral("groups"), labels},
        {QStringLiteral("groupPattern"), groupPattern},
        {QStringLiteral("groupRegions"), regions},
        {QStringLiteral("combine"), int(combine)},
        {QStringLiteral("split"), split},
        {QStringLiteral("firstZ"), firstZ},
        {QStringLiteral("lastZ"), lastZ},
        {QStringLiteral("low"), low},
        {QStringLiteral("high"), high},
        {QStringLiteral("roi"), rectJson(roi)},
        {QStringLiteral("clip"), effOob == OutOfBoundsMode::Clip},
        {QStringLiteral("outOfBounds"), int(effOob)},
        {QStringLiteral("base"), QJsonArray{proportionalBase.width(), proportionalBase.height()}},
        {QStringLiteral("cropLast"), cropLast},
        {QStringLiteral("bigEndian"), bigEndian},
        {QStringLiteral("manualGeometry"), manualGeometry},
        {QStringLiteral("forceRawInput"), forceRawInput},
        {QStringLiteral("createJobFolder"), createJobFolder},
        {QStringLiteral("preserveDirectoryStructure"), preserveDirectoryStructure},
        {QStringLiteral("addSequenceNumber"), addSequenceNumber},
        {QStringLiteral("deidentifyDicom"), deidentifyDicom},
        {QStringLiteral("strictCudaVerify"), strictCudaVerify},
        {QStringLiteral("verifyPixels"), verifyPixels},
        {QStringLiteral("spacing"), QJsonArray{spacing[0], spacing[1], spacing[2]}},
        {QStringLiteral("raw"), QJsonArray{raw.width, raw.height, int(raw.pixelType), raw.bigEndian, raw.headerBytes}},
        {QStringLiteral("exposures"), weights},
        {QStringLiteral("stitchMode"), stitchMode},
        {QStringLiteral("columns"), columns},
        {QStringLiteral("window"), window},
        {QStringLiteral("fixedReferencePath"), fixedReferencePath},
        {QStringLiteral("regTransform"), regTransform},
        {QStringLiteral("regMetric"), regMetric},
        {QStringLiteral("regMaxIterations"), regMaxIterations},
        {QStringLiteral("regPyramidLevels"), regPyramidLevels},
        {QStringLiteral("regOutputMode"), regOutputMode},
        {QStringLiteral("stitchBlendMode"), stitchBlendMode},
        {QStringLiteral("stitchOverlapRatio"), stitchOverlapRatio},
        {QStringLiteral("stitchGainComp"), stitchGainComp},
        {QStringLiteral("stitchUseManualStep"), stitchUseManualStep},
        {QStringLiteral("stitchManualStepX"), stitchManualStepX},
        {QStringLiteral("stitchManualStepY"), stitchManualStepY},
        {QStringLiteral("hdrMode"), hdrMode},
        {QStringLiteral("hdrToneCurve"), hdrToneCurve},
        {QStringLiteral("hdrDarkFloor"), hdrDarkFloor},
        {QStringLiteral("hdrSatCeil"), hdrSatCeil},
        {QStringLiteral("hdrToneGamma"), hdrToneGamma},
        {QStringLiteral("recipe"), ProcessingPresetStore::recipeToJson(recipe)}
    };
}

BatchProcessingPlan BatchProcessingPlan::fromJson(const QJsonObject &o) {
    BatchProcessingPlan p;
    for (const auto &v : o[QStringLiteral("inputs")].toArray())
        p.inputs << v.toString();
    p.directory = o[QStringLiteral("directory")].toString();
    p.extension = o[QStringLiteral("extension")].toString(QStringLiteral("tif"));
    p.prefix = o[QStringLiteral("prefix")].toString();
    p.suffix = o[QStringLiteral("suffix")].toString();
    p.commonInputRoot = o[QStringLiteral("commonInputRoot")].toString();
    p.target = o[QStringLiteral("target")].toInt(-1);
    p.mapping = Mapping(o[QStringLiteral("mapping")].toInt());
    p.backend = ProcessingBackend(o[QStringLiteral("backend")].toInt());
    p.workers = o[QStringLiteral("workers")].toInt();
    p.memoryBudgetPercent = std::clamp(o[QStringLiteral("memoryBudgetPercent")].toInt(75), 10, 90);
    p.quality = o[QStringLiteral("quality")].toInt(95);
    p.groupSize = o[QStringLiteral("groupSize")].toInt();
    p.combine = Combine(o[QStringLiteral("combine")].toInt());
    p.split = o[QStringLiteral("split")].toBool();
    p.firstZ = o[QStringLiteral("firstZ")].toInt();
    p.lastZ = o[QStringLiteral("lastZ")].toInt(-1);
    p.low = o[QStringLiteral("low")].toDouble();
    p.high = o[QStringLiteral("high")].toDouble(65535);
    p.roi = rectFromJson(o[QStringLiteral("roi")].toArray());
    p.clip = o[QStringLiteral("clip")].toBool();
    if (o.contains(QStringLiteral("outOfBounds"))) {
        p.outOfBounds = OutOfBoundsMode(o[QStringLiteral("outOfBounds")].toInt(0));
        p.clip = (p.outOfBounds == OutOfBoundsMode::Clip);
    } else if (p.clip) {
        p.outOfBounds = OutOfBoundsMode::Clip;
    }
    p.cropLast = o[QStringLiteral("cropLast")].toBool();
    p.bigEndian = o[QStringLiteral("bigEndian")].toBool();
    p.manualGeometry = o[QStringLiteral("manualGeometry")].toBool();
    p.forceRawInput = o[QStringLiteral("forceRawInput")].toBool(false);
    p.createJobFolder = o[QStringLiteral("createJobFolder")].toBool(true);
    p.preserveDirectoryStructure = o[QStringLiteral("preserveDirectoryStructure")].toBool(false);
    p.addSequenceNumber = o[QStringLiteral("addSequenceNumber")].toBool(false);
    p.deidentifyDicom = o[QStringLiteral("deidentifyDicom")].toBool(false);
    p.strictCudaVerify = o[QStringLiteral("strictCudaVerify")].toBool(false);
    p.verifyPixels = o[QStringLiteral("verifyPixels")].toBool(false);
    auto b = o[QStringLiteral("base")].toArray();
    p.proportionalBase = {b.at(0).toInt(), b.at(1).toInt()};
    auto sp = o[QStringLiteral("spacing")].toArray();
    for (int i = 0; i < 3; ++i)
        p.spacing[i] = sp.at(i).toDouble(1);
    auto r = o[QStringLiteral("raw")].toArray();
    p.raw = {r.at(0).toInt(), r.at(1).toInt(), Type(r.at(2).toInt()), r.at(3).toBool(), r.at(4).toInt()};
    p.groupPattern = o[QStringLiteral("groupPattern")].toString();
    auto names = o[QStringLiteral("groups")].toObject();
    auto regions = o[QStringLiteral("groupRegions")].toObject();
    for (auto i = names.begin(); i != names.end(); ++i)
        p.groups[i.key()] = i.value().toString();
    for (auto i = regions.begin(); i != regions.end(); ++i)
        p.groupRegions[i.key()] = rectFromJson(i.value().toArray());
    for (const auto &v : o[QStringLiteral("exposures")].toArray())
        p.exposures.push_back(v.toDouble());
    p.stitchMode = o[QStringLiteral("stitchMode")].toInt();
    p.columns = o[QStringLiteral("columns")].toInt(2);
    p.window = o[QStringLiteral("window")].toInt(4);
    p.fixedReferencePath = o[QStringLiteral("fixedReferencePath")].toString();
    p.regTransform = o[QStringLiteral("regTransform")].toInt(1);
    p.regMetric = o[QStringLiteral("regMetric")].toInt(0);
    p.regMaxIterations = o[QStringLiteral("regMaxIterations")].toInt(120);
    p.regPyramidLevels = o[QStringLiteral("regPyramidLevels")].toInt(3);
    p.regOutputMode = o[QStringLiteral("regOutputMode")].toInt(0);
    p.stitchBlendMode = o[QStringLiteral("stitchBlendMode")].toInt(1);
    p.stitchOverlapRatio = o[QStringLiteral("stitchOverlapRatio")].toDouble(0.25);
    p.stitchGainComp = o[QStringLiteral("stitchGainComp")].toBool(true);
    p.stitchUseManualStep = o[QStringLiteral("stitchUseManualStep")].toBool(false);
    p.stitchManualStepX = o[QStringLiteral("stitchManualStepX")].toInt(0);
    p.stitchManualStepY = o[QStringLiteral("stitchManualStepY")].toInt(0);
    p.hdrMode = o[QStringLiteral("hdrMode")].toInt(0);
    p.hdrToneCurve = o[QStringLiteral("hdrToneCurve")].toInt(1);
    p.hdrDarkFloor = o[QStringLiteral("hdrDarkFloor")].toDouble(0.02);
    p.hdrSatCeil = o[QStringLiteral("hdrSatCeil")].toDouble(0.96);
    p.hdrToneGamma = o[QStringLiteral("hdrToneGamma")].toDouble(1.0);
    if (o.contains(QStringLiteral("recipe")) && !o[QStringLiteral("recipe")].isNull()) {
        require(o[QStringLiteral("recipe")].isObject(), QStringLiteral("Invalid recipe"));
        const auto original = o[QStringLiteral("recipe")].toObject();
        if (!original[QStringLiteral("steps")].toArray().isEmpty() &&
            !ProcessingPresetStore::recipeFromJson(original, &p.recipe))
            throw QStringLiteral("Invalid recipe");
        p.recipe.id = original[QStringLiteral("id")].toString();
        p.recipe.name = original[QStringLiteral("name")].toString();
        p.recipe.description = original[QStringLiteral("description")].toString();
    }
    return p;
}

// ============================================================================
// BatchProcessingEngine Public API
// ============================================================================

bool BatchProcessingEngine::isCustomRawPath(const QString &path, const BatchProcessingPlan &plan) {
    return plan.forceRawInput || isRawBinaryPath(path);
}


BatchJobReport BatchProcessingEngine::run(const BatchProcessingPlan &p, BatchControl &control) {
    BatchJobReport report;
    QElapsedTimer clock;
    clock.start();
    std::vector<Unit> units;
    control.skipped = 0;
    control.bytesProcessed = 0;

    try {
        require(!p.inputs.isEmpty() && !p.directory.isEmpty(),
                QStringLiteral("Select inputs and an output directory"));
        require(p.target >= -1 && p.target <= 8 && unsigned(p.raw.pixelType) <= 8 &&
                    unsigned(p.mapping) <= 3 && unsigned(p.combine) <= 7 &&
                    unsigned(p.effectiveOutOfBoundsMode()) <= 2 && p.groupSize >= 0 &&
                    p.firstZ >= 0 && p.window > 0 && p.window <= 256 && p.stitchMode >= 0 &&
                    p.stitchMode <= 4 && p.columns > 0 &&
                    p.memoryBudgetPercent >= 10 && p.memoryBudgetPercent <= 90,
                QStringLiteral("Invalid plan parameters"));
        require(ImageCodecRegistry::extensions().contains(p.extension),
                QStringLiteral("Unsupported extension"));
        require(!p.prefix.contains(QRegularExpression(R"([\\/:*?"<>|])")) &&
                    !p.suffix.contains(QRegularExpression(R"([\\/:*?"<>|])")),
                QStringLiteral("Invalid file name"));
        require(p.mapping != Mapping::Custom || (p.low < p.high && std::isfinite(p.high - p.low)),
                QStringLiteral("Invalid mapping interval"));

        QDir dir(p.directory);
        const QStringList protectedDirs = {
            QDir::cleanPath(QStringLiteral("F:/CT/电路板-2/DCIM")).toCaseFolded(),
            QDir::cleanPath(QStringLiteral("F:/CT/elcb/Projection Data")).toCaseFolded(),
            QDir::cleanPath(QStringLiteral("F:/CT/切割件铝/Projection Data")).toCaseFolded()
        };
        auto checkNotProtected = [&](const QString &candidateFolded) {
            for (const auto &prot : protectedDirs) {
                require(candidateFolded != prot && !candidateFolded.startsWith(prot + QLatin1Char('/')),
                        QStringLiteral("Read-only source directory"));
            }
        };
        checkNotProtected(QDir::cleanPath(dir.absolutePath()).toCaseFolded());
        require(dir.mkpath(QStringLiteral(".")), QStringLiteral("Cannot create output directory"));
        const QString destCanonical = dir.canonicalPath().toCaseFolded();
        require(!destCanonical.isEmpty(), QStringLiteral("Invalid destination"));
        checkNotProtected(destCanonical);

        for (const auto &path : p.inputs) {
            const QString srcDir = QFileInfo(path).canonicalPath().toCaseFolded();
            if (!srcDir.isEmpty())
                require(srcDir != destCanonical, QStringLiteral("Choose a separate results directory"));
        }

        // Create readable job folder (or use direct output directory)
        if (p.createJobFolder) {
            report.folder = createReadableJobFolder(dir);
        } else {
            report.folder = dir.canonicalPath();
        }
        QDir jobDir(report.folder);

        if (!p.recoverFrom.isEmpty()) {
            QFile saved(QDir(p.recoverFrom).filePath(QStringLiteral("plan.json")));
            require(saved.open(QIODevice::ReadOnly) &&
                        QJsonDocument::fromJson(saved.readAll()).object() == p.toJson(),
                    QStringLiteral("Previous job has a different plan"));
        }
        saveBytesAtomic(jobDir.filePath(QStringLiteral("plan.json")), QJsonDocument(p.toJson()).toJson());

        QCollator collator;
        collator.setNumericMode(true);
        collator.setCaseSensitivity(Qt::CaseInsensitive);
        QStringList paths = p.retryOnlyInputs.isEmpty() ? p.inputs : p.retryOnlyInputs;
        paths.removeDuplicates();
        std::stable_sort(paths.begin(), paths.end(),
                         [&](const QString &a, const QString &b) { return collator.compare(a, b) < 0; });

        const QString rootDir = p.commonInputRoot.isEmpty()
                                    ? computeCommonRoot(paths)
                                    : QDir::cleanPath(p.commonInputRoot);
        const qint64 mem = memoryBudgetBytes(p.memoryBudgetPercent);
        const int idealThreads = qMax(1, QThread::idealThreadCount());
        const int defaultThreads = qMax(1, idealThreads - 2);
        int threads = p.workers > 0 ? qBound(1, p.workers, idealThreads) : defaultThreads;
        if (p.combine != Combine::Separate && p.combine != Combine::Volume)
            threads = qMin(threads, 4);
        threads = qMin(threads, int(qMax<qint64>(1, mem / (256LL << 20))));

        QHash<QString, int> index;
        int number = 0;
        control.stage = 1;
        control.completed = 0;
        control.total = int(paths.size());
        const bool inspect = p.split || p.combine == Combine::Volume || p.firstZ > 0 || p.lastZ >= 0;
        QRegularExpression rule(p.groupPattern);
        require(rule.isValid(), QStringLiteral("Invalid group pattern"));

        const bool hasEnabledSteps = std::any_of(p.recipe.steps.begin(), p.recipe.steps.end(),
                                                 [](const auto &s) { return s.enabled; });
        auto residentBytesPerPixel = [&](Type srcType) -> qint64 {
            if (srcType == Type::UInt8) return hasEnabledSteps ? 4 : 1;
            if (srcType == Type::UInt16) return hasEnabledSteps ? 4 : 2;
            if (srcType == Type::Float32) return 4;
            // Int8/Int16/UInt24/Int24/UInt32/Int32 are promoted to CV_64F in descriptorToMat when unfiltered.
            return hasEnabledSteps ? 4 : 8;
        };

        qint64 estimate = 0;
        qint64 firstPlaneBytes = 0;
        qint64 firstBpp = 4;
        Type firstSourceType = Type::UInt16;
        bool hasFirstSource = false;

        // Temporary workspace for .cache files (only created/populated if two-stage cache or spill is needed)
        std::unique_ptr<QTemporaryDir> cacheDir;

        for (const auto &path : paths) {
            check(control);
            try {
                int count = 1;
                QString series;
                if (inspect || !hasFirstSource ||
                    (p.combine != Combine::Separate && p.groupSize == 0 && !p.groups.contains(path))) {
                    auto first = decodeImageForBatch(path, p, 0, {}, nullptr, nullptr);
                    if (!hasFirstSource) {
                        hasFirstSource = true;
                        firstSourceType = first.native->type;
                        firstBpp = residentBytesPerPixel(firstSourceType);
                        const qint64 pixels = static_cast<qint64>(first.native->width) * first.native->height;
                        firstPlaneBytes = pixels * firstBpp;
                        threads = qMin(threads, int(qMax<qint64>(1, mem / qMax<qint64>(1, 40 * pixels))));
                    }
                    count = first.sliceCount;
                    series = first.native->series;
                    require(p.firstZ < count && (p.lastZ < 0 || (p.lastZ >= p.firstZ && p.lastZ < count)),
                            QStringLiteral("Invalid Z interval"));
                }
                const int endZ = (p.lastZ < 0 ? count - 1 : p.lastZ);
                for (int z = p.firstZ; z <= endZ; ++z) {
                    QString group = p.groups.value(path);
                    if (group.isEmpty() && !p.groupPattern.isEmpty()) {
                        auto match = rule.match(QFileInfo(path).completeBaseName());
                        require(match.hasMatch(), QStringLiteral("Filename does not match grouping rule"));
                        group = match.captured(rule.captureCount() ? 1 : 0);
                    }
                    if (group.isEmpty()) {
                        group = p.groupSize         ? QString::number(number / p.groupSize)
                                : !series.isEmpty() ? series
                                                    : QFileInfo(path).absolutePath();
                    }
                    const QString key =
                        (p.combine == Combine::Separate ||
                         (p.combine == Combine::Register && !p.fixedReferencePath.isEmpty()))
                            ? QString::number(number)
                            : group;
                    if (!index.contains(key)) {
                        index.insert(key, int(units.size()));
                        units.emplace_back();
                    }
                    Frame f;
                    f.group = group;
                    f.path = path;
                    f.z = z;
                    f.sliceCount = count;
                    f.ordinal = number++;
                    units[index.value(key)].frames.push_back(std::move(f));
                }
                const int planes = endZ - p.firstZ + 1;
                const qint64 cropped =
                    p.roi.isValid() && p.proportionalBase.isEmpty() && p.groupRegions.isEmpty()
                        ? qMin(firstPlaneBytes, static_cast<qint64>(p.roi.width()) * p.roi.height() * firstBpp)
                        : firstPlaneBytes;
                estimate += planes * cropped;
            } catch (...) {
                Unit u;
                Frame f;
                f.path = path;
                u.frames.push_back(std::move(f));
                u.error = reason();
                units.push_back(std::move(u));
            }
            ++control.completed;
        }

        // Assign clean, collision-free relative output paths (no 000001/ per-file folders!)
        QSet<QString> usedRelPaths;
        int seqCounter = 1;
        for (size_t ui = 0; ui < units.size(); ++ui) {
            auto &u = units[ui];
            if (!u.error.isEmpty() || u.frames.empty())
                continue;
            const bool volume = (p.combine == Combine::Volume);
            const bool reduce = (p.combine == Combine::Average || p.combine == Combine::Hdr || p.combine == Combine::Stitch);
            auto makeRelPath = [&](const Frame &f, int seqNum) -> QString {
                QFileInfo fi(f.path);
                QString subDir;
                if (p.preserveDirectoryStructure && !rootDir.isEmpty()) {
                    const QString relDir = QDir::cleanPath(QDir(rootDir).relativeFilePath(fi.absolutePath()));
                    if (!relDir.isEmpty() && relDir != QStringLiteral(".") &&
                        !QFileInfo(relDir).isAbsolute() &&
                        !relDir.contains(QLatin1Char(':')) &&
                        !relDir.startsWith(QLatin1Char('/')) &&
                        !relDir.startsWith(QLatin1Char('\\')) &&
                        !relDir.startsWith(QStringLiteral("..")))
                        subDir = relDir + QLatin1Char('/');
                }
                const QString numPrefix = p.addSequenceNumber
                                              ? QStringLiteral("%1_").arg(seqNum, 6, 10, QLatin1Char('0'))
                                              : QString();
                const QString zSuffix = (!volume && (f.sliceCount > 1 || p.split || p.firstZ > 0 || p.lastZ >= 0))
                                            ? QStringLiteral("_z%1").arg(f.z, 4, 10, QLatin1Char('0'))
                                            : QString();
                QString baseName = p.prefix + numPrefix + fi.completeBaseName() + zSuffix + p.suffix;
                QString candidate = subDir + baseName + QLatin1Char('.') + p.extension;
                int collisionIdx = seqNum;
                while (usedRelPaths.contains(candidate.toCaseFolded())) {
                    candidate = subDir + p.prefix + fi.completeBaseName() + zSuffix +
                                QStringLiteral("_%1").arg(collisionIdx++, 6, 10, QLatin1Char('0')) +
                                p.suffix + QLatin1Char('.') + p.extension;
                }
                usedRelPaths.insert(candidate.toCaseFolded());
                return candidate;
            };
            if (volume) {
                const QString volRel = makeRelPath(u.frames.front(), seqCounter++);
                for (auto &f : u.frames)
                    f.relOutput = volRel;
            } else if (reduce) {
                const QString redRel = makeRelPath(u.frames.back(), seqCounter++);
                for (auto &f : u.frames)
                    f.relOutput = redRel;
            } else {
                for (auto &f : u.frames)
                    f.relOutput = makeRelPath(f, seqCounter++);
            }
        }

        // If writing directly into p.directory without a job folder, verify no filename conflicts exist
        if (!p.createJobFolder) {
            for (const auto &u : units) {
                for (const auto &f : u.frames) {
                    if (!f.relOutput.isEmpty()) {
                        const QString targetPath = safeJobOutputPath(jobDir, f.relOutput);
                        require(!QFileInfo::exists(targetPath),
                                QStringLiteral("Output file already exists (refusing to overwrite): ") + f.relOutput);
                    }
                }
            }
        }

        // Adaptive HDD vs SSD storage scheduling:
        // - HDD source: 1 sequential prefetch thread into bounded RAM queue
        // - SSD source: up to 64 concurrent reads (qBound(4, threads, 64))
        // - SSD dest:   up to 64 concurrent writes (qBound(4, threads, 64))
        // - HDD dest:   2 concurrent writes (1 if same physical HDD as source)
        const BatchIoSchedule ioSchedule =
            computeIoSchedule(paths.isEmpty() ? QString() : paths.first(), report.folder, threads, mem);
        const StorageKind srcKind = ioSchedule.srcKind;

        // Determine execution strategy:
        // 1) Single-stage zero-cache fast path (no shared range needed, Combine::Separate)
        // 2) Two-stage in-memory resident path (fits within shared RAM ceiling -> 1 read, 0 .cache disk I/O, auto-spills if exceeded!)
        // 3) Two-stage range-only no-cache path (exceeds RAM budget, NO enabled steps -> zero .cache)
        // 4) Two-stage disk-cached path (exceeds RAM budget + enabled steps, OR Volume/multi-frame combine)
        const bool hasRgbDisplayMapStep = std::any_of(p.recipe.steps.begin(), p.recipe.steps.end(), [](const auto &s) {
            if (!s.enabled || s.algorithmId != QStringLiteral("display.map")) return false;
            const QString lut = s.params.value(QStringLiteral("pseudocolor"), QStringLiteral("none")).toString().trimmed().toLower();
            return opencvColormapFromName(lut) >= 0;
        });
        const bool guaranteedHomogeneous = [&]() {
            if (p.forceRawInput) return true;
            if (paths.isEmpty()) return false;
            const QString ext0 = QFileInfo(paths.first()).suffix().toLower();
            const bool fixed8Bit = (ext0 == QStringLiteral("bmp") || ext0 == QStringLiteral("jpg") ||
                                    ext0 == QStringLiteral("jpeg") || ext0 == QStringLiteral("webp"));
            if (!fixed8Bit) return false;
            return std::all_of(paths.cbegin(), paths.cend(), [&](const QString &s) {
                return QFileInfo(s).suffix().toLower() == ext0;
            });
        }();
        const bool mightMap =
            !hasRgbDisplayMapStep && p.mapping == Mapping::Batch && p.target != -1 &&
            Type(p.target) != Type::Float32 &&
            (hasEnabledSteps || !hasFirstSource ||
             willApplyBitDepthMapping(p, firstSourceType, Type(p.target)) ||
             (!guaranteedHomogeneous && units.size() > 1));

        const bool singleStageFastPath = (p.combine == Combine::Separate) && !mightMap;
        // Never stack HDD prefetch RAM + two-stage resident RAM beyond 75% of memBudget!
        const bool hddPrefetchCandidate =
            (srcKind == StorageKind::Hdd) && (units.size() > 1) && (p.combine == Combine::Separate);
        const qint64 inRamCeilingBytes = hddPrefetchCandidate ? ((mem * 11) / 20) : ((mem * 3) / 4);
        const bool canKeepTwoStageInRam =
            !singleStageFastPath &&
            (p.combine == Combine::Separate || p.combine == Combine::Volume) &&
            estimate > 0 &&
            (hasEnabledSteps ? (estimate * 2 <= inRamCeilingBytes) : (estimate <= inRamCeilingBytes));
        const bool twoStageNoCachePath =
            (p.combine == Combine::Separate) && mightMap && !hasEnabledSteps && !canKeepTwoStageInRam;
        const bool needDiskCache = !singleStageFastPath && !canKeepTwoStageInRam && !twoStageNoCachePath;

        const qint64 diskEstimate = needDiskCache ? estimate * 3 : estimate;
        const auto space = QStorageInfo(report.folder).bytesAvailable();
        require(space < 0 || space > diskEstimate, QStringLiteral("Insufficient disk space"));

        // Dynamically partition OpenCV internal threads across active workers so small batches
        // saturate available cores while large batches avoid outer * inner oversubscription.
        const int actualWorkers = qMax(1, qMin(int(units.size()), threads));
        const int cvThreadsPerWorker = qMax(1, threads / actualWorkers);
        ScopedOpenCvThreads cvGuard(actualWorkers > 1 ? cvThreadsPerWorker : threads);

        const qint64 prefetchBudgetBytes =
            (hddPrefetchCandidate && canKeepTwoStageInRam)
                ? qMax<qint64>(32LL << 20, mem / 5)
                : ioSchedule.prefetchBudgetBytes;
        QSemaphore reads(ioSchedule.readSlots), writes(ioSchedule.writeSlots);
        const auto studyUid = ImageCodecRegistry::uid();
        QHash<QString, QString> seriesMap;
        for (const auto &u : units) {
            if (!u.frames.empty() && !seriesMap.contains(u.frames.front().group))
                seriesMap.insert(u.frames.front().group, ImageCodecRegistry::uid());
        }

        auto runUnitsWithOptionalHddPrefetch = [&](auto &&workFn) {
            bool hasDuplicateUnitPaths = false;
            if (hddPrefetchCandidate) {
                QSet<QString> seenPaths;
                seenPaths.reserve(int(units.size()));
                for (const auto &u : units) {
                    if (u.frames.empty()) continue;
                    const QString &up = u.frames.front().path;
                    if (u.frames.front().sliceCount > 1 || seenPaths.contains(up)) {
                        hasDuplicateUnitPaths = true;
                        break;
                    }
                    seenPaths.insert(up);
                }
            }
            const bool useHddPrefetch = hddPrefetchCandidate && !hasDuplicateUnitPaths;
            if (!useHddPrefetch) {
                runParallel(int(units.size()), threads, control, [&](int i) { workFn(i, nullptr); });
                return;
            }
            control.total = int(units.size());
            control.completed = 0;
            QStringList unitPaths;
            unitPaths.reserve(int(units.size()));
            std::vector<bool> unitErrs;
            unitErrs.reserve(units.size());
            for (const auto &u : units) {
                unitPaths.append(u.frames.empty() ? QString() : u.frames.front().path);
                unitErrs.push_back(!u.error.isEmpty());
            }
            BoundedFilePrefetcher prefetcher(unitPaths, unitErrs, p, control, prefetchBudgetBytes);
            const int nWorkers = qMax(1, qMin(int(units.size()), threads));
            std::vector<std::jthread> workers;
            workers.reserve(static_cast<std::size_t>(nWorkers));
            for (int wi = 0; wi < nWorkers; ++wi) {
                workers.emplace_back([&] {
                    BoundedFilePrefetcher::Item item;
                    while (!control.cancel && prefetcher.pop(&item)) {
                        while (control.pause && !control.cancel)
                            QThread::msleep(30);
                        if (control.cancel)
                            return;
                        const QByteArray *memPtr = item.bytes.isEmpty() ? nullptr : &item.bytes;
                        workFn(item.unitIndex, memPtr);
                        item.bytes.clear();
                        ++control.completed;
                    }
                });
            }
        };

        if (singleStageFastPath) {
            // =================================================================
            // FAST PATH 1: Single-stage streaming (zero intermediate disk cache)
            // =================================================================
            control.stage = 2;
            runUnitsWithOptionalHddPrefetch([&](int i, const QByteArray *prefetchedBytes) {
                auto &u = units[i];
                if (!u.error.isEmpty())
                    return;
                try {
                    auto &f = u.frames.front();
                    check(control);
                    QElapsedTimer timer;
                    timer.start();
                    const QRect partialRoi = safePartialDecodeRoi(f, p);
                    bool roiAlreadyApplied = false;
                    LoadedCtImage img;
                    if (prefetchedBytes) {
                        img = decodeImageForBatch(f.path, p, f.z, partialRoi, prefetchedBytes, &roiAlreadyApplied);
                    } else {
                        reads.acquire();
                        QSemaphoreReleaser release(&reads);
                        img = decodeImageForBatch(f.path, p, f.z, partialRoi, nullptr, &roiAlreadyApplied);
                    }
                    require(img.sliceCount <= 1 || p.split || p.lastZ >= 0 || p.firstZ > 0,
                            QStringLiteral("Multi-slice source: select Read all slices or a Z range"));
                    require(static_cast<qint64>(img.native->width) * img.native->height * 24 < mem / threads,
                            QStringLiteral("Frame exceeds worker memory budget"));

                    QByteArray encodedBytes;
                    bool handledDirectly = false;
                    if (!hasEnabledSteps && p.backend != ProcessingBackend::PreferCuda) {
                        handledDirectly = tryDirectNativeConvert(
                            f, p, img, roiAlreadyApplied, partialRoi, &encodedBytes);
                    }
                    bool handledByCuda = false;
#ifdef CT_CUDA_BATCH
                    if (!handledDirectly && p.backend != ProcessingBackend::Cpu) {
                        handledByCuda = tryProcessFrameCuda(f, p, img, true, 0.0, 0.0, &encodedBytes, nullptr,
                                                            control, roiAlreadyApplied, partialRoi);
                    }
#endif
                    if (!handledDirectly && !handledByCuda) {
                        cv::Mat m = prepareCpu(f, p, img, control, roiAlreadyApplied, partialRoi);
                        if (f.skipped) {
                            ++control.skipped;
                            u.details.append(buildFrameDetailJson(f, {}, timer.elapsed()));
                            return;
                        }
                        computeRangeCpu(f, m);
                        encodedBytes = convertCpu(f, p, m, f.g.low, f.g.high);
                    } else if (f.skipped) {
                        ++control.skipped;
                        u.details.append(buildFrameDetailJson(f, {}, timer.elapsed()));
                        return;
                    }
                    if (p.manualGeometry && f.z == 0 && p.inputs.size() > 1)
                        f.g.shift(0, 0, f.ordinal);

                    EncodedImage a;
                    a.geometry = f.g;
                    a.bytes = std::move(encodedBytes);
                    a.depth = 1;
                    a.quality = p.quality;
                    a.bigEndian = p.bigEndian;
                    a.deidentify = p.deidentifyDicom;
                    a.hasWindowPreset = img.hasWindowPreset && !f.mapped;
                    a.windowCenter = img.windowCenter;
                    a.windowWidth = img.windowWidth;
                    a.studyUid = studyUid;
                    a.seriesUid = std::as_const(seriesMap).value(f.group);
                    a.instance = i + 1;

                    const QString finalPath = safeJobOutputPath(jobDir, f.relOutput);
                    QString recovered;
                    if (!p.recoverFrom.isEmpty() && !f.isRgb24) {
                        const QString prior = QDir(p.recoverFrom).filePath(f.relOutput);
                        if (tryRecoverFile(prior, finalPath, a, p, control, writes))
                            recovered = prior;
                    }
                    if (recovered.isEmpty()) {
                        writeEncodedAtomically(finalPath, a, f.isRgb24, p, control, writes, nullptr);
                    }
                    control.bytesProcessed += a.bytes.size();
                    u.writtenCount = 1;
                    u.details.append(buildFrameDetailJson(f, recovered, timer.elapsed()));
                } catch (...) {
                    u.error = reason();
                }
            });
            check(control);
            control.stage = 3;
        } else {
            // =================================================================
            // PATH 2 & 3: Two-stage (in-memory resident / no-cache / disk-cached)
            // =================================================================
            if (needDiskCache) {
                cacheDir = std::make_unique<QTemporaryDir>(jobDir.filePath(QStringLiteral(".cache-XXXXXX")));
                require(cacheDir->isValid(), QStringLiteral("Cannot create workspace"));
                for (auto &u : units) {
                    for (auto &f : u.frames)
                        f.cache = cacheDir->filePath(QString::number(f.ordinal));
                }
            }

            InMemorySpillTracker spillTracker;
            spillTracker.maxBytes = inRamCeilingBytes;
            spillTracker.cacheDir = &cacheDir;
            spillTracker.jobDir = jobDir;

            control.stage = 2;
            runUnitsWithOptionalHddPrefetch([&](int i, const QByteArray *prefetchedBytes) {
                auto &u = units[i];
                if (!u.error.isEmpty())
                    return;
                try {
                    processUnitTwoStage(u, p, control, reads, writes, mem / threads,
                                        needDiskCache, canKeepTwoStageInRam, prefetchedBytes,
                                        canKeepTwoStageInRam ? &spillTracker : nullptr);
                } catch (...) {
                    u.error = reason();
                }
            });
            check(control);

            double sharedLow = 0.0, sharedHigh = 0.0;
            bool anyFinite = false;
            for (const auto &u : units) {
                if (!u.error.isEmpty())
                    continue;
                for (const auto &f : u.frames) {
                    if (!f.skipped && f.g.finite) {
                        sharedLow = anyFinite ? qMin(sharedLow, f.g.low) : f.g.low;
                        sharedHigh = anyFinite ? qMax(sharedHigh, f.g.high) : f.g.high;
                        anyFinite = true;
                    }
                }
            }

            if (p.combine == Combine::Volume &&
                std::any_of(units.cbegin(), units.cend(), [](const Unit &u) { return !u.error.isEmpty(); }))
                throw QStringLiteral("Cannot safely merge an incomplete volume");

            control.stage = 3;
            runParallel(int(units.size()), threads, control, [&](int i) {
                auto &u = units[i];
                if (!u.error.isEmpty())
                    return;
                try {
                    int part = 0;
                    EncodedImage a;
                    a.studyUid = studyUid;
                    a.seriesUid = std::as_const(seriesMap).value(u.frames.front().group);
                    a.bigEndian = p.bigEndian;
                    a.quality = p.quality;
                    a.deidentify = p.deidentifyDicom;
                    const bool volume = (p.combine == Combine::Volume);

                    for (auto &f : u.frames) {
                        check(control);
                        if (f.skipped) {
                            u.details.append(buildFrameDetailJson(f, {}, f.elapsed));
                            continue;
                        }
                        QElapsedTimer timer;
                        timer.start();
                        QByteArray bytes;

                        if (canKeepTwoStageInRam && !f.residentMat.empty()) {
                            // Zero-re-read, zero-re-decode conversion directly from RAM residentMat
                            if (volume) {
                                const qint64 matBytes =
                                    static_cast<qint64>(f.residentMat.total() * f.residentMat.elemSize());
                                require(a.bytes.size() + matBytes * 2 < mem / qMax(1, actualWorkers),
                                        QStringLiteral("Volume exceeds memory budget"));
                            }
                            bool handledByCuda = false;
#ifdef CT_CUDA_BATCH
                            if (p.backend != ProcessingBackend::Cpu) {
                                handledByCuda = tryMapResidentMatCuda(
                                    f, p, f.residentMat, sharedLow, sharedHigh, &bytes, control);
                            }
#endif
                            if (!handledByCuda) {
                                bytes = convertCpu(f, p, f.residentMat, sharedLow, sharedHigh);
                            }
                            f.residentMat.release();
                        } else if (!f.cache.isEmpty()) {
                            // Read lossless intermediate from .cache (either disk-cached path or runtime RAM spill)
                            QByteArray data;
                            {
                                reads.acquire();
                                QSemaphoreReleaser release(&reads);
                                QFile file(f.cache);
                                require(file.open(QIODevice::ReadOnly), QStringLiteral("Missing intermediate"));
                                data = file.readAll();
                            }
                            const qsizetype expectedSize =
                                static_cast<qsizetype>(f.g.width) * f.g.height *
                                (f.isRgb24 ? 3 : (f.cacheIsF32 ? 4 : 8));
                            require(data.size() == expectedSize, QStringLiteral("Damaged intermediate"));
                            cv::Mat m(f.g.height, f.g.width,
                                      f.isRgb24 ? CV_8UC3 : (f.cacheIsF32 ? CV_32F : CV_64F), data.data());
                            if (volume) {
                                require(a.bytes.size() + data.size() * 3 < mem / qMax(1, actualWorkers),
                                        QStringLiteral("Volume exceeds memory budget"));
                            }
                            bytes = convertCpu(f, p, m, sharedLow, sharedHigh);
                        } else {
                            // Re-decode directly and convert with sharedLow/sharedHigh (CUDA or CPU)
                            const QRect partialRoi = safePartialDecodeRoi(f, p);
                            bool roiAlreadyApplied = false;
                            LoadedCtImage img;
                            {
                                reads.acquire();
                                QSemaphoreReleaser release(&reads);
                                img = decodeImageForBatch(f.path, p, f.z, partialRoi, nullptr, &roiAlreadyApplied);
                            }
                            bool handledByCuda = false;
#ifdef CT_CUDA_BATCH
                            if (p.backend != ProcessingBackend::Cpu) {
                                handledByCuda = tryProcessFrameCuda(
                                    f, p, img, true, sharedLow, sharedHigh, &bytes, nullptr,
                                    control, roiAlreadyApplied, partialRoi);
                            }
#endif
                            if (!handledByCuda) {
                                cv::Mat m = prepareCpu(f, p, img, control, roiAlreadyApplied, partialRoi);
                                computeRangeCpu(f, m);
                                bytes = convertCpu(f, p, m, sharedLow, sharedHigh);
                            }
                            if (p.manualGeometry && f.z == 0 && p.inputs.size() > 1)
                                f.g.shift(0, 0, f.ordinal);
                        }

                        if (volume && part > 0) {
                            require(f.g.type == a.geometry.type && f.g.slope == a.geometry.slope &&
                                        f.g.intercept == a.geometry.intercept,
                                    QStringLiteral("Volume requires a single calibration. Use shared mapping."));
                        }
                        if (!volume || part == 0)
                            a.geometry = f.g;
                        a.bytes.append(bytes);
                        ++part;

                        QString recovered;
                        if (!volume || &f == &u.frames.back()) {
                            a.depth = volume ? part : 1;
                            a.instance = (volume || u.frames.size() == 1) ? (i + 1) : part;
                            const QString finalPath = safeJobOutputPath(jobDir, f.relOutput);
                            if (!p.recoverFrom.isEmpty() && !f.isRgb24) {
                                const QString prior = QDir(p.recoverFrom).filePath(f.relOutput);
                                if (tryRecoverFile(prior, finalPath, a, p, control, writes))
                                    recovered = prior;
                            }
                            if (recovered.isEmpty()) {
                                writeEncodedAtomically(finalPath, a, f.isRgb24, p, control, writes, nullptr);
                            }
                            control.bytesProcessed += a.bytes.size();
                            ++u.writtenCount;
                            a.bytes.clear();
                        }
                        u.details.append(buildFrameDetailJson(f, recovered, f.elapsed + timer.elapsed()));
                    }
                } catch (...) {
                    u.error = reason();
                }
            });
        }
    } catch (...) {
        report.error = reason();
    }

    report.canceled = control.cancel;
    QByteArray csv = "input,output,backend,low,high,invalid,clipped,ms,error\r\n";
    for (auto &u : units) {
        if (!u.error.isEmpty()) {
            ++report.failed;
            u.details = {};
            for (const auto &f : u.frames) {
                u.details.append(QJsonObject{
                    {QStringLiteral("input"), f.path},
                    {QStringLiteral("error"), u.error}
                });
            }
        } else if (u.writtenCount == 0 && u.details.isEmpty()) {
            ++report.failed;
            for (const auto &f : u.frames) {
                u.details.append(QJsonObject{
                    {QStringLiteral("input"), f.path},
                    {QStringLiteral("error"), report.canceled ? QStringLiteral("Canceled") : report.error}
                });
            }
        } else {
            report.written += u.writtenCount;
            for (const auto &f : u.frames) {
                if (f.skipped)
                    ++report.skipped;
            }
        }

        for (const auto &d : u.details) {
            report.entries.append(d);
            QStringList cells;
            for (const char *key : {"input", "output", "backend", "low", "high", "invalid", "clipped", "ms", "error"}) {
                QString cell = d.toObject()[QLatin1String(key)].toVariant().toString();
                cells << (QLatin1Char('"') + cell.replace(QLatin1Char('"'), QStringLiteral("\"\"")) + QLatin1Char('"'));
            }
            csv += cells.join(QLatin1Char(',')).toUtf8() + "\r\n";
        }
    }

    report.ms = clock.elapsed();
    if (!report.folder.isEmpty()) {
        try {
            saveBytesAtomic(report.folder + QStringLiteral("/mapping.json"), QJsonDocument(report.entries).toJson());
            saveBytesAtomic(report.folder + QStringLiteral("/report.csv"), csv);
            saveBytesAtomic(report.folder + QStringLiteral("/report.json"),
                            QJsonDocument(QJsonObject{
                                {QStringLiteral("entries"), report.entries},
                                {QStringLiteral("ms"), report.ms},
                                {QStringLiteral("canceled"), report.canceled},
                                {QStringLiteral("error"), report.error},
                                {QStringLiteral("written"), report.written},
                                {QStringLiteral("skipped"), report.skipped},
                                {QStringLiteral("failed"), report.failed}
                            }).toJson());
        } catch (...) {
            report.error = reason();
        }
    }
    control.stage = 4;
    return report;
}

QImage BatchProcessingEngine::preview(const BatchProcessingPlan &p,
                                      const QString &path,
                                      QString &error,
                                      bool result) {
    io::LoadedCtImage loaded;
    if (!previewBuffer(p, path, &loaded, error, result))
        return {};
    if (!loaded.image.isNull() && loaded.image.format() == QImage::Format_RGB888)
        return loaded.image;
    if (!loaded.native)
        return loaded.image;
    const auto &d = *loaded.native;
    QImage out(d.width, d.height, QImage::Format_Grayscale8);
    if (out.isNull())
        return {};
    double l = d.low, h = d.high;
    if (result && p.mapping == Mapping::Custom) {
        l = p.low;
        h = p.high;
    }
    for (int y = 0; y < d.height; ++y) {
        auto *row = out.scanLine(y);
        for (int x = 0; x < d.width; ++x) {
            const double v = d.value(x, y);
            row[x] = (h > l && std::isfinite(v))
                         ? static_cast<uchar>(std::clamp((v - l) / (h - l), 0.0, 1.0) * 255.0 + 0.5)
                         : 0;
        }
    }
    return out;
}

static void populateLoadedFromMat(const Frame &f, const cv::Mat &m, io::LoadedCtImage *out) {
    *out = {};
    out->sliceCount = 1;
    out->sliceIndex = 0;
    if (f.isRgb24 && m.type() == CV_8UC3) {
        QImage rgb(m.cols, m.rows, QImage::Format_RGB888);
        for (int y = 0; y < m.rows; ++y)
            std::memcpy(rgb.scanLine(y), m.ptr<uchar>(y), static_cast<std::size_t>(m.cols) * 3);
        out->image = std::move(rgb);
        out->formatDescription = QStringLiteral("RGB24 (Display Mapped)");
        out->validBits = 8;
        return;
    }
    auto desc = std::make_shared<ImageDataDescriptor>(f.g);
    desc->width = m.cols;
    desc->height = m.rows;
    if (m.type() == CV_8U) {
        QImage g8(m.cols, m.rows, QImage::Format_Grayscale8);
        for (int y = 0; y < m.rows; ++y)
            std::memcpy(g8.scanLine(y), m.ptr<uchar>(y), static_cast<std::size_t>(m.cols));
        desc->type = Type::UInt8;
        desc->bits = 8;
        desc->counts = g8;
        out->image = g8;
    } else if (m.type() == CV_16U) {
        QImage g16(m.cols, m.rows, QImage::Format_Grayscale16);
        for (int y = 0; y < m.rows; ++y)
            std::memcpy(g16.scanLine(y), m.ptr<uchar>(y), static_cast<std::size_t>(m.cols) * 2);
        desc->type = Type::UInt16;
        if (desc->bits <= 0 || desc->bits > 16) desc->bits = 16;
        desc->counts = g16;
        out->image = g16;
    } else if (m.type() == CV_32F) {
        desc->type = Type::Float32;
        desc->bits = 32;
        cv::Mat cont = m.isContinuous() ? m : m.clone();
        desc->storage = QByteArray(reinterpret_cast<const char *>(cont.data),
                                   static_cast<qsizetype>(cont.total() * 4));
        out->image = desc->display();
    } else {
        // Pack exact native storage from CV_64F into desc->type
        const int bpp = desc->stride();
        desc->storage.resize(static_cast<qsizetype>(m.total()) * bpp);
        const cv::Mat d64 = doubles(m);
        for (int y = 0; y < d64.rows; ++y) {
            const auto *row = d64.ptr<double>(y);
            char *dstRow = desc->storage.data() + static_cast<qsizetype>(y) * d64.cols * bpp;
            for (int x = 0; x < d64.cols; ++x) {
                const double raw = row[x];
                const double v = std::isfinite(raw) ? raw : 0.0;
                if (desc->type == Type::Int8) {
                    reinterpret_cast<qint8 *>(dstRow)[x] = static_cast<qint8>(std::round(std::clamp(v, -128.0, 127.0)));
                } else if (desc->type == Type::Int16) {
                    reinterpret_cast<qint16 *>(dstRow)[x] = static_cast<qint16>(std::round(std::clamp(v, -32768.0, 32767.0)));
                } else if (desc->type == Type::UInt24) {
                    reinterpret_cast<quint32 *>(dstRow)[x] = static_cast<quint32>(std::round(std::clamp(v, 0.0, 16777215.0)));
                } else if (desc->type == Type::Int24) {
                    reinterpret_cast<qint32 *>(dstRow)[x] = static_cast<qint32>(std::round(std::clamp(v, -8388608.0, 8388607.0)));
                } else if (desc->type == Type::UInt32) {
                    reinterpret_cast<quint32 *>(dstRow)[x] = static_cast<quint32>(std::round(std::clamp(v, 0.0, 4294967295.0)));
                } else {
                    reinterpret_cast<qint32 *>(dstRow)[x] = static_cast<qint32>(std::round(std::clamp(v, -2147483648.0, 2147483647.0)));
                }
            }
        }
        out->image = desc->display();
    }
    out->native = desc;
    out->validBits = desc->bits;
    out->pixelSpacingMm = desc->spacing[0];
    out->formatDescription = QString::fromLatin1(pixelInfo(desc->type).name);
}

bool BatchProcessingEngine::previewBuffer(const BatchProcessingPlan &p,
                                          const QString &path,
                                          io::LoadedCtImage *out,
                                          QString &error,
                                          bool result) {
    if (!out) return false;
    try {
        auto img = decodeImage(path, p, p.firstZ);
        if (!result) {
            *out = img;
            if (img.native) {
                error = QStringLiteral("%1 × %2   %3   [%4 … %5]")
                            .arg(img.native->width).arg(img.native->height)
                            .arg(QString::fromLatin1(pixelInfo(img.native->type).name))
                            .arg(img.native->low, 0, 'g', 12)
                            .arg(img.native->high, 0, 'g', 12);
            }
            return true;
        }
        BatchControl c;
        Frame f;
        f.path = path;
        f.group = p.groups.value(path);
        auto m = prepareCpu(f, p, img, c);
        if (f.skipped) {
            error = QStringLiteral("ROI outside source (skipped)");
            return false;
        }
        computeRangeCpu(f, m);
        populateLoadedFromMat(f, m, out);
        if (p.mapping == Mapping::Custom && p.high > p.low) {
            out->hasWindowPreset = true;
            out->windowCenter = (p.low + p.high) * 0.5;
            out->windowWidth = (p.high - p.low);
        }
        error = f.isRgb24
                    ? QStringLiteral("%1 × %2   RGB24 (Display Mapped)").arg(m.cols).arg(m.rows)
                    : QStringLiteral("%1 × %2   %3   [%4 … %5]")
                          .arg(m.cols).arg(m.rows)
                          .arg(QString::fromLatin1(pixelInfo(f.g.type).name))
                          .arg(f.g.low, 0, 'g', 12)
                          .arg(f.g.high, 0, 'g', 12);
        return true;
    } catch (...) {
        error = reason();
        return false;
    }
}

bool BatchProcessingEngine::previewGroupBuffer(const BatchProcessingPlan &p,
                                               const QStringList &groupPaths,
                                               io::LoadedCtImage *out,
                                               QString &error) {
    if (!out || groupPaths.isEmpty()) {
        error = QStringLiteral("Select at least one input image");
        return false;
    }
    if (p.combine == Combine::Separate || p.combine == Combine::Volume) {
        return previewBuffer(p, groupPaths.first(), out, error, true);
    }
    try {
        BatchControl c;
        const qint64 previewMem = memoryBudgetBytes(p.memoryBudgetPercent);
        const auto previewIo = computeIoSchedule(groupPaths.first(), QDir::tempPath(), 4, previewMem);
        QSemaphore reads(previewIo.readSlots), writes(previewIo.writeSlots);
        Unit u;
        for (int idx = 0; idx < groupPaths.size(); ++idx) {
            Frame f;
            f.path = groupPaths[idx];
            f.group = QStringLiteral("preview");
            f.z = p.firstZ;
            f.ordinal = idx;
            u.frames.push_back(std::move(f));
        }
        // Run group combine in-memory via temporary cache in memory-backed temp dir
        QTemporaryDir tmp;
        require(tmp.isValid(), QStringLiteral("Cannot create preview workspace"));
        for (size_t i = 0; i < u.frames.size(); ++i)
            u.frames[i].cache = tmp.filePath(QString::number(i));
        processUnitTwoStage(u, p, c, reads, writes, memoryBudgetBytes(p.memoryBudgetPercent), /*writeCacheToDisk=*/true);
        const Frame *chosen = nullptr;
        for (auto it = u.frames.rbegin(); it != u.frames.rend(); ++it) {
            if (!it->skipped) {
                chosen = &(*it);
                break;
            }
        }
        require(chosen != nullptr, QStringLiteral("No valid preview frame produced"));
        const Frame &lastF = *chosen;
        QFile cf(lastF.cache);
        require(cf.open(QIODevice::ReadOnly), QStringLiteral("Missing preview result"));
        QByteArray data = cf.readAll();
        const qsizetype expectedSize =
            static_cast<qsizetype>(lastF.g.width) * lastF.g.height *
            (lastF.isRgb24 ? 3 : (lastF.cacheIsF32 ? 4 : 8));
        require(expectedSize > 0 && data.size() == expectedSize, QStringLiteral("Damaged preview result"));
        cv::Mat m(lastF.g.height, lastF.g.width,
                  lastF.isRgb24 ? CV_8UC3 : (lastF.cacheIsF32 ? CV_32F : CV_64F), data.data());
        cv::Mat mOut = m.clone();
        if (!lastF.isRgb24) {
            if (lastF.g.type == Type::UInt8) mOut.convertTo(mOut, CV_8U);
            else if (lastF.g.type == Type::UInt16) mOut.convertTo(mOut, CV_16U);
        }
        populateLoadedFromMat(lastF, mOut, out);
        error = QStringLiteral("%1 × %2   %3   (%4 frames)%5")
                    .arg(mOut.cols).arg(mOut.rows)
                    .arg(lastF.isRgb24 ? QStringLiteral("RGB24") : QString::fromLatin1(pixelInfo(lastF.g.type).name))
                    .arg(groupPaths.size())
                    .arg(lastF.notes.isEmpty() ? QString() : (QStringLiteral(" · ") + lastF.notes));
        return true;
    } catch (...) {
        error = reason();
        return false;
    }
}

ConversionPreviewStats BatchProcessingEngine::analyzeConversionPreview(const BatchProcessingPlan &p,
                                                                       const QString &samplePath) {
    ConversionPreviewStats stats;
    try {
        require(!samplePath.isEmpty(), QStringLiteral("No sample image selected"));
        auto img = decodeImage(samplePath, p, p.firstZ);
        BatchControl c;
        Frame f;
        f.path = samplePath;
        f.group = p.groups.value(samplePath);
        auto m = prepareCpu(f, p, img, c);
        if (f.skipped) {
            stats.error = QStringLiteral("ROI outside source (skipped)");
            return stats;
        }
        computeRangeCpu(f, m);
        stats.sourceTypeName = QString::fromLatin1(pixelInfo(f.g.type).name);
        const Type dstType = targetTypeForFrame(p, f);
        stats.targetTypeName = f.isRgb24 ? QStringLiteral("RGB24") : QString::fromLatin1(pixelInfo(dstType).name);
        stats.minVal = f.g.low;
        stats.maxVal = f.g.high;
        stats.totalPixels = static_cast<qint64>(m.total());
        stats.finitePixels = f.g.finite;
        stats.invalidPixels = f.g.invalid;

        const bool mapped = !f.isRgb24 && willApplyBitDepthMapping(p, f.g.type, dstType);
        stats.mapped = mapped;
        double low = f.g.low, high = f.g.high;
        if (p.mapping == Mapping::Custom) {
            low = p.low;
            high = p.high;
        }
        stats.low = low;
        stats.high = high;

        if (f.isRgb24 && m.type() == CV_8UC3) {
            stats.previewImage = QImage(m.cols, m.rows, QImage::Format_RGB888);
            for (int y = 0; y < m.rows; ++y)
                std::memcpy(stats.previewImage.scanLine(y), m.ptr<uchar>(y), static_cast<std::size_t>(m.cols) * 3);
            stats.ok = true;
            return stats;
        }

        const auto data = doubles(m);
        ImageDataDescriptor dstDesc;
        dstDesc.type = dstType;
        dstDesc.bits = pixelInfo(dstType).bytes * 8;
        const double dstMin = dstDesc.minimum();
        const double dstMax = dstDesc.maximum();
        const double dstSpan = dstMax - dstMin;
        const double srcSpan = high - low;
        const double histSpan = f.g.high - f.g.low;

        double sqErrSum = 0.0;
        double maxErr = 0.0;
        qint64 errCount = 0;
        QImage prev(data.cols, data.rows, QImage::Format_Grayscale8);

        for (int y = 0; y < data.rows; ++y) {
            const auto *row = data.ptr<double>(y);
            auto *pRow = prev.scanLine(y);
            for (int x = 0; x < data.cols; ++x) {
                const double v = row[x];
                if (!std::isfinite(v)) {
                    pRow[x] = 0;
                    continue;
                }
                if (histSpan > 0.0) {
                    const int bin = std::clamp(int((v - f.g.low) / histSpan * 255.0), 0, 255);
                    ++stats.histogram[static_cast<std::size_t>(bin)];
                } else {
                    ++stats.histogram[0];
                }
                double reconstructed = v;
                if (dstType == Type::Float32) {
                    reconstructed = static_cast<double>(static_cast<float>(v));
                } else if (mapped) {
                    if (v < low) ++stats.clippedLow;
                    else if (v > high) ++stats.clippedHigh;
                    const double norm = (srcSpan > 0.0) ? std::clamp((v - low) / srcSpan, 0.0, 1.0) : 0.0;
                    const double q = std::round(std::clamp(dstMin + norm * dstSpan, dstMin, dstMax));
                    reconstructed = (dstSpan > 0.0) ? (low + ((q - dstMin) / dstSpan) * srcSpan) : low;
                    pRow[x] = static_cast<uchar>(std::clamp(norm * 255.0 + 0.5, 0.0, 255.0));
                } else {
                    if (v < dstMin) ++stats.clippedLow;
                    else if (v > dstMax) ++stats.clippedHigh;
                    reconstructed = std::round(std::clamp(v, dstMin, dstMax));
                    const double norm = (histSpan > 0.0) ? std::clamp((reconstructed - f.g.low) / histSpan, 0.0, 1.0) : 0.0;
                    pRow[x] = static_cast<uchar>(std::clamp(norm * 255.0 + 0.5, 0.0, 255.0));
                }
                if (dstType == Type::Float32) {
                    const double norm = (histSpan > 0.0) ? std::clamp((v - f.g.low) / histSpan, 0.0, 1.0) : 0.0;
                    pRow[x] = static_cast<uchar>(std::clamp(norm * 255.0 + 0.5, 0.0, 255.0));
                }
                const double err = std::abs(reconstructed - v);
                sqErrSum += err * err;
                maxErr = std::max(maxErr, err);
                ++errCount;
            }
        }
        stats.clippedPercent = stats.finitePixels > 0
                                   ? (100.0 * double(stats.clippedLow + stats.clippedHigh) / double(stats.finitePixels))
                                   : 0.0;
        stats.rmsQuantError = errCount > 0 ? std::sqrt(sqErrSum / double(errCount)) : 0.0;
        stats.maxQuantError = maxErr;
        stats.previewImage = std::move(prev);
        stats.ok = true;
    } catch (...) {
        stats.error = reason();
    }
    return stats;
}

std::vector<OutOfBoundsCheckItem> BatchProcessingEngine::inspectOutOfBounds(const BatchProcessingPlan &p) {
    std::vector<OutOfBoundsCheckItem> items;
    items.reserve(static_cast<std::size_t>(p.inputs.size()));
    const bool hasRoi = !p.roi.isNull() || !p.groupRegions.isEmpty();
    if (!hasRoi)
        return items;

    for (const auto &path : p.inputs) {
        OutOfBoundsCheckItem item;
        item.path = path;
        int w = 0, h = 0;
        if (isCustomRawPath(path, p)) {
            w = p.raw.width;
            h = p.raw.height;
        } else {
            QImageReader reader(path);
            const QSize sz = reader.size();
            if (sz.isValid()) {
                w = sz.width();
                h = sz.height();
            } else {
                try {
                    auto img = decodeImage(path, p, 0);
                    w = img.native->width;
                    h = img.native->height;
                } catch (...) {
                    item.outOfBounds = true;
                    item.reason = reason();
                    items.push_back(std::move(item));
                    continue;
                }
            }
        }
        item.width = w;
        item.height = h;
        QRect roi = p.groupRegions.value(p.groups.value(path), p.roi);
        if (!roi.isNull() && !p.proportionalBase.isEmpty() &&
            p.proportionalBase.width() > 0 && p.proportionalBase.height() > 0) {
            const double sx = double(w) / p.proportionalBase.width();
            const double sy = double(h) / p.proportionalBase.height();
            roi = QRect(qRound(roi.x() * sx), qRound(roi.y() * sy),
                        qRound(roi.width() * sx), qRound(roi.height() * sy));
        }
        item.requestedRoi = roi;
        const QRect bounds(0, 0, w, h);
        if (!roi.isNull() && (!roi.isValid() || !bounds.contains(roi))) {
            item.outOfBounds = true;
            item.reason = QStringLiteral("ROI (%1,%2 %3×%4) exceeds %5×%6")
                              .arg(roi.x()).arg(roi.y()).arg(roi.width()).arg(roi.height())
                              .arg(w).arg(h);
        }
        items.push_back(std::move(item));
    }
    return items;
}

} // namespace ct::proc
