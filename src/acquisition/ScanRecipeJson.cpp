#include "AcquisitionDatabase.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QString>

#include <cmath>
#include <limits>

namespace ct::acq {
namespace {

bool nearEq(double a, double b) noexcept {
    return std::isfinite(a) && std::isfinite(b) && std::abs(a - b) <= 1e-6;
}

bool vecNearEq(const std::vector<double> &a, const std::vector<double> &b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (!nearEq(a[i], b[i])) return false;
    }
    return true;
}

bool prePosMatch(const PreScanPositioning &a, const PreScanPositioning &b) {
    if (a.enabled != b.enabled) return false;
    if (!a.enabled) return true;
    if (a.axisTargets.size() != b.axisTargets.size()) return false;
    for (std::size_t i = 0; i < a.axisTargets.size(); ++i) {
        if (a.axisTargets[i].axis != b.axisTargets[i].axis ||
            !nearEq(a.axisTargets[i].targetPos, b.axisTargets[i].targetPos) ||
            !nearEq(a.axisTargets[i].speed, b.axisTargets[i].speed)) {
            return false;
        }
    }
    return true;
}

bool parsePairJson(const QString &s, PairId *out) {
    if (s == QStringLiteral("P600_AREA")) { *out = PairId::P600_AREA; return true; }
    if (s == QStringLiteral("P600_LINE")) { *out = PairId::P600_LINE; return true; }
    if (s == QStringLiteral("P300_AREA")) { *out = PairId::P300_AREA; return true; }
    if (s == QStringLiteral("P300_LINE")) { *out = PairId::P300_LINE; return true; }
    return false;
}

bool parseScanKindJson(const QString &s, ScanKind *out) {
    if (s == QStringLiteral("AreaPreview")) { *out = ScanKind::AreaPreview; return true; }
    if (s == QStringLiteral("AreaDR")) { *out = ScanKind::AreaDR; return true; }
    if (s == QStringLiteral("LineDR")) { *out = ScanKind::LineDR; return true; }
    if (s == QStringLiteral("AreaStepCT")) { *out = ScanKind::AreaStepCT; return true; }
    if (s == QStringLiteral("AreaContinuousCT")) { *out = ScanKind::AreaContinuousCT; return true; }
    if (s == QStringLiteral("LineCT")) { *out = ScanKind::LineCT; return true; }
    return false;
}

bool parseScanPatternJson(const QString &s, CtScanPattern *out) {
    if (s == QStringLiteral("StandardCircular")) { *out = CtScanPattern::StandardCircular; return true; }
    if (s == QStringLiteral("TxOffset")) { *out = CtScanPattern::TxOffset; return true; }
    if (s == QStringLiteral("OffsetDetector")) { *out = CtScanPattern::OffsetDetector; return true; }
    if (s == QStringLiteral("MultiSegment")) { *out = CtScanPattern::MultiSegment; return true; }
    if (s == QStringLiteral("Helical")) { *out = CtScanPattern::Helical; return true; }
    if (s == QStringLiteral("MultiExposure")) { *out = CtScanPattern::MultiExposure; return true; }
    if (s == QStringLiteral("CustomAngles")) { *out = CtScanPattern::CustomAngles; return true; }
    return false;
}

bool parseFocalSpotJson(const QString &s, FocalSpot *out) {
    if (s == QStringLiteral("Small")) { *out = FocalSpot::Small; return true; }
    if (s == QStringLiteral("Large")) { *out = FocalSpot::Large; return true; }
    return false;
}

const char *triggerModeToJson(TriggerMode mode) noexcept {
    switch (mode) {
    case TriggerMode::FreeRunning: return "FreeRunning";
    case TriggerMode::SoftwareHandshake: return "SoftwareHandshake";
    case TriggerMode::ExternalHardware: return "ExternalHardware";
    }
    return "FreeRunning";
}

bool parseTriggerModeJson(const QString &s, TriggerMode *out) {
    if (s == QStringLiteral("FreeRunning")) { *out = TriggerMode::FreeRunning; return true; }
    if (s == QStringLiteral("SoftwareHandshake")) { *out = TriggerMode::SoftwareHandshake; return true; }
    if (s == QStringLiteral("ExternalHardware")) { *out = TriggerMode::ExternalHardware; return true; }
    return false;
}

bool parseAxisIdJson(const QString &s, AxisId *out) {
    for (const auto ax : kManualAxes) {
        if (s == QLatin1String(toString(ax))) {
            *out = ax;
            return true;
        }
    }
    return false;
}

} // namespace

std::string canonicalApprovedId(PairId pair, ScanKind kind) {
    return std::string("approved.") + toString(pair) + "." + toString(kind);
}

bool recipeParametersMatch(const ScanRecipe &cand, const ScanRecipe &ref) {
    return cand.recipeId == ref.recipeId &&
           cand.recipeVersion > 0 &&
           cand.recipeVersion == ref.recipeVersion &&
           cand.name == ref.name &&
           cand.pair == ref.pair &&
           cand.kind == ref.kind &&
           cand.scanPattern == ref.scanPattern && cand.trajectory == ref.trajectory &&
           nearEq(cand.tubeKv, ref.tubeKv) &&
           nearEq(cand.tubeMicroAmp, ref.tubeMicroAmp) &&
           cand.focalSpot == ref.focalSpot &&
           cand.filterSlot == ref.filterSlot &&
           nearEq(cand.collimatorHorizMm, ref.collimatorHorizMm) &&
           nearEq(cand.collimatorVertMm, ref.collimatorVertMm) &&
           cand.detectorModeId == ref.detectorModeId &&
           nearEq(cand.rateHz, ref.rateHz) &&
           cand.trigger == ref.trigger &&
           cand.freeRunningTiming == ref.freeRunningTiming &&
           cand.areaRoi == ref.areaRoi &&
           prePosMatch(cand.prePositioning, ref.prePositioning) &&
           cand.frameCount == ref.frameCount &&
           cand.averageFrames == ref.averageFrames &&
           cand.savePreviewData == ref.savePreviewData &&
           cand.lineTrajectory.trajectoryVersion == ref.lineTrajectory.trajectoryVersion &&
           nearEq(cand.lineTrajectory.szStartMm, ref.lineTrajectory.szStartMm) &&
           nearEq(cand.lineTrajectory.szEndMm, ref.lineTrajectory.szEndMm) &&
           nearEq(cand.lineTrajectory.dzStartMm, ref.lineTrajectory.dzStartMm) &&
           nearEq(cand.lineTrajectory.dzEndMm, ref.lineTrajectory.dzEndMm) &&
           nearEq(cand.lineTrajectory.validSzStartMm, ref.lineTrajectory.validSzStartMm) &&
           nearEq(cand.lineTrajectory.validSzEndMm, ref.lineTrajectory.validSzEndMm) &&
           nearEq(cand.lineTrajectory.velocityMmPerSec, ref.lineTrajectory.velocityMmPerSec) &&
           nearEq(cand.lineTrajectory.accelerationMmPerSec2, ref.lineTrajectory.accelerationMmPerSec2) &&
           nearEq(cand.lineTrajectory.maxSyncErrorMm, ref.lineTrajectory.maxSyncErrorMm) &&
           nearEq(cand.lineTrajectory.triggerPitchMm, ref.lineTrajectory.triggerPitchMm) &&
           nearEq(cand.objectSamplePitchMm, ref.objectSamplePitchMm) &&
           cand.stitchReverseDirection == ref.stitchReverseDirection &&
           nearEq(cand.startAngleDeg, ref.startAngleDeg) &&
           nearEq(cand.scanSpanDeg, ref.scanSpanDeg) &&
           cand.projectionCount == ref.projectionCount &&
           cand.rotationDirection == ref.rotationDirection &&
           cand.framesPerProjection == ref.framesPerProjection &&
           cand.settleTimeMs == ref.settleTimeMs &&
           cand.discardFrames == ref.discardFrames &&
           nearEq(cand.detectorOffsetXMm, ref.detectorOffsetXMm) &&
           cand.keepXRayOnBetweenSteps == ref.keepXRayOnBetweenSteps &&
           nearEq(cand.continuousAngularVelDegPerSec, ref.continuousAngularVelDegPerSec) &&
           vecNearEq(cand.explicitAnglesDeg, ref.explicitAnglesDeg) &&
           vecNearEq(cand.slicePositionsMm, ref.slicePositionsMm) &&
           cand.linesPerAngle == ref.linesPerAngle &&
           (cand.projectRoot.empty() || cand.projectRoot == ref.projectRoot);
}

QJsonObject recipeToJson(const ScanRecipe &r, bool includeFormatVersion) {
    QJsonArray explicitAnglesArr;
    for (double a : r.explicitAnglesDeg) explicitAnglesArr.append(a);
    QJsonArray slicePosArr;
    for (double z : r.slicePositionsMm) slicePosArr.append(z);
    QJsonObject lineTrajObj{
        {QStringLiteral("trajectoryVersion"), QString::fromStdString(r.lineTrajectory.trajectoryVersion)},
        {QStringLiteral("szStartMm"), r.lineTrajectory.szStartMm},
        {QStringLiteral("szEndMm"), r.lineTrajectory.szEndMm},
        {QStringLiteral("dzStartMm"), r.lineTrajectory.dzStartMm},
        {QStringLiteral("dzEndMm"), r.lineTrajectory.dzEndMm},
        {QStringLiteral("validSzStartMm"), r.lineTrajectory.validSzStartMm},
        {QStringLiteral("validSzEndMm"), r.lineTrajectory.validSzEndMm},
        {QStringLiteral("velocityMmPerSec"), r.lineTrajectory.velocityMmPerSec},
        {QStringLiteral("accelerationMmPerSec2"), r.lineTrajectory.accelerationMmPerSec2},
        {QStringLiteral("maxSyncErrorMm"), r.lineTrajectory.maxSyncErrorMm},
        {QStringLiteral("triggerPitchMm"), r.lineTrajectory.triggerPitchMm}};
    QJsonObject areaRoiObj{
        {QStringLiteral("enabled"), r.areaRoi.enabled},
        {QStringLiteral("x"), r.areaRoi.x},
        {QStringLiteral("y"), r.areaRoi.y},
        {QStringLiteral("width"), r.areaRoi.width},
        {QStringLiteral("height"), r.areaRoi.height}};
    QJsonArray axisTargetsArr;
    for (const auto &t : r.prePositioning.axisTargets) {
        axisTargetsArr.append(QJsonObject{
            {QStringLiteral("axis"), QString::fromLatin1(toString(t.axis))},
            {QStringLiteral("targetPos"), t.targetPos},
            {QStringLiteral("speed"), t.speed}});
    }
    QJsonObject prePosObj{
        {QStringLiteral("enabled"), r.prePositioning.enabled},
        {QStringLiteral("axisTargets"), axisTargetsArr}};

    QJsonObject obj{
        {QStringLiteral("recipeId"), QString::fromStdString(r.recipeId)},
        {QStringLiteral("recipeVersion"), static_cast<qint64>(r.recipeVersion)},
        {QStringLiteral("approvedBy"), QString::fromStdString(r.approvedBy)},
        {QStringLiteral("name"), QString::fromStdString(r.name)},
        {QStringLiteral("pair"), QString::fromLatin1(toString(r.pair))},
        {QStringLiteral("kind"), QString::fromLatin1(toString(r.kind))},
        {QStringLiteral("scanPattern"), QString::fromLatin1(toString(r.scanPattern))},
        {QStringLiteral("tubeKv"), r.tubeKv},
        {QStringLiteral("tubeMicroAmp"), r.tubeMicroAmp},
        {QStringLiteral("focalSpot"), QString::fromLatin1(toString(r.focalSpot))},
        {QStringLiteral("filterSlot"), r.filterSlot},
        {QStringLiteral("collimatorHorizMm"), r.collimatorHorizMm},
        {QStringLiteral("collimatorVertMm"), r.collimatorVertMm},
        {QStringLiteral("detectorModeId"), r.detectorModeId},
        {QStringLiteral("rateHz"), r.rateHz},
        {QStringLiteral("trigger"), QString::fromLatin1(triggerModeToJson(r.trigger))},
        {QStringLiteral("areaRoi"), areaRoiObj},
        {QStringLiteral("prePositioning"), prePosObj},
        {QStringLiteral("frameCount"), static_cast<qint64>(r.frameCount)},
        {QStringLiteral("averageFrames"), static_cast<qint64>(r.averageFrames)},
        {QStringLiteral("savePreviewData"), r.savePreviewData},
        {QStringLiteral("lineTrajectory"), lineTrajObj},
        {QStringLiteral("objectSamplePitchMm"), r.objectSamplePitchMm},
        {QStringLiteral("stitchReverseDirection"), r.stitchReverseDirection},
        {QStringLiteral("startAngleDeg"), r.startAngleDeg},
        {QStringLiteral("scanSpanDeg"), r.scanSpanDeg},
        {QStringLiteral("projectionCount"), static_cast<qint64>(r.projectionCount)},
        {QStringLiteral("rotationDirection"), r.rotationDirection},
        {QStringLiteral("framesPerProjection"), static_cast<qint64>(r.framesPerProjection)},
        {QStringLiteral("settleTimeMs"), r.settleTimeMs},
        {QStringLiteral("discardFrames"), static_cast<qint64>(r.discardFrames)},
        {QStringLiteral("detectorOffsetXMm"), r.detectorOffsetXMm},
        {QStringLiteral("keepXRayOnBetweenSteps"), r.keepXRayOnBetweenSteps},
        {QStringLiteral("continuousAngularVelDegPerSec"), r.continuousAngularVelDegPerSec},
        {QStringLiteral("explicitAnglesDeg"), explicitAnglesArr},
        {QStringLiteral("slicePositionsMm"), slicePosArr},
        {QStringLiteral("linesPerAngle"), static_cast<qint64>(r.linesPerAngle)},
        {QStringLiteral("templateCategory"), QString::fromStdString(r.templateCategory)},
        {QStringLiteral("notes"), QString::fromStdString(r.notes)},
        {QStringLiteral("projectRoot"), QString::fromStdWString(r.projectRoot.wstring())}};
    obj.insert(QStringLiteral("areaTrajectory"), QJsonObject{
        {"version",1}, {"pitchMm",r.trajectory.pitchMm},
        {"liftSpeedMmPerSec",r.trajectory.liftSpeedMmPerSec},
        {"txOffsetMm",r.trajectory.txOffsetMm}, {"txCenterMm",AreaTrajectory::txCenterMm}});
    if (r.freeRunningTiming) {
        const auto &t = *r.freeRunningTiming;
        obj.insert("freeRunningTiming", QJsonObject{
            {"version",1}, {"modeId",r.detectorModeId}, {"latencyNs",qint64(t.latencyNs)},
            {"maxGapNs",qint64(t.maxGapNs)}, {"angleToleranceDeg",t.angleToleranceDeg},
            {"liftToleranceMm",t.liftToleranceMm}});
    }
    if (includeFormatVersion) {
        obj.insert(QStringLiteral("formatVersion"), 2);
    }
    return obj;
}

bool recipeFromJson(const QJsonObject &obj,
                    ScanRecipe *out,
                    std::string *errOut,
                    bool requireApprovedFields) {
    auto fail = [&](const char *msg) {
        if (errOut) *errOut = msg;
        return false;
    };
    auto reqString = [&](const QJsonObject &o, const char *key, QString *dst, bool allowEmpty = false) {
        const auto v = o.value(QLatin1String(key));
        if (!v.isString()) return false;
        *dst = v.toString();
        return allowEmpty || !dst->trimmed().isEmpty();
    };
    auto reqDouble = [&](const QJsonObject &o, const char *key, double *dst) {
        const auto v = o.value(QLatin1String(key));
        if (!v.isDouble()) return false;
        const double d = v.toDouble();
        if (!std::isfinite(d)) return false;
        *dst = d;
        return true;
    };
    auto reqInt = [&](const QJsonObject &o, const char *key, int *dst) {
        const auto v = o.value(QLatin1String(key));
        if (!v.isDouble()) return false;
        const double d = v.toDouble();
        if (!std::isfinite(d) || std::floor(d) != d ||
            d < static_cast<double>(std::numeric_limits<int>::min()) ||
            d > static_cast<double>(std::numeric_limits<int>::max())) {
            return false;
        }
        *dst = static_cast<int>(d);
        return true;
    };
    auto reqU32 = [&](const QJsonObject &o, const char *key, std::uint32_t *dst) {
        const auto v = o.value(QLatin1String(key));
        if (!v.isDouble()) return false;
        const double d = v.toDouble();
        if (!std::isfinite(d) || std::floor(d) != d || d < 0.0 ||
            d > static_cast<double>(std::numeric_limits<std::uint32_t>::max())) {
            return false;
        }
        *dst = static_cast<std::uint32_t>(d);
        return true;
    };
    auto reqBool = [&](const QJsonObject &o, const char *key, bool *dst) {
        const auto v = o.value(QLatin1String(key));
        if (!v.isBool()) return false;
        *dst = v.toBool();
        return true;
    };
    auto reqDoubleArray = [&](const QJsonObject &o, const char *key, std::vector<double> *dst) {
        const auto v = o.value(QLatin1String(key));
        if (!v.isArray()) return false;
        dst->clear();
        for (const auto &elem : v.toArray()) {
            if (!elem.isDouble() || !std::isfinite(elem.toDouble())) return false;
            dst->push_back(elem.toDouble());
        }
        return true;
    };

    ScanRecipe r;
    QString recipeIdQ;
    QString approvedByQ;
    QString nameQ;
    QString pairQ;
    QString kindQ;
    QString focalQ;
    QString trigQ;
    QString projRootQ;
    if (!reqString(obj, "recipeId", &recipeIdQ, !requireApprovedFields) ||
        !reqU32(obj, "recipeVersion", &r.recipeVersion) ||
        (requireApprovedFields && r.recipeVersion == 0) ||
        !reqString(obj, "approvedBy", &approvedByQ, !requireApprovedFields) ||
        !reqString(obj, "name", &nameQ) ||
        !reqString(obj, "pair", &pairQ) || !parsePairJson(pairQ, &r.pair) ||
        !reqString(obj, "kind", &kindQ) || !parseScanKindJson(kindQ, &r.kind) ||
        !reqDouble(obj, "tubeKv", &r.tubeKv) || r.tubeKv <= 0.0 ||
        !reqDouble(obj, "tubeMicroAmp", &r.tubeMicroAmp) || r.tubeMicroAmp <= 0.0 ||
        !reqString(obj, "focalSpot", &focalQ) || !parseFocalSpotJson(focalQ, &r.focalSpot) ||
        !reqInt(obj, "filterSlot", &r.filterSlot) ||
        !reqDouble(obj, "collimatorHorizMm", &r.collimatorHorizMm) ||
        !reqDouble(obj, "collimatorVertMm", &r.collimatorVertMm) ||
        !reqInt(obj, "detectorModeId", &r.detectorModeId) ||
        !reqDouble(obj, "rateHz", &r.rateHz) || r.rateHz <= 0.0 ||
        !reqString(obj, "trigger", &trigQ) || !parseTriggerModeJson(trigQ, &r.trigger) ||
        !reqU32(obj, "frameCount", &r.frameCount) ||
        !reqU32(obj, "averageFrames", &r.averageFrames) ||
        !reqBool(obj, "savePreviewData", &r.savePreviewData) ||
        !reqDouble(obj, "objectSamplePitchMm", &r.objectSamplePitchMm) ||
        !reqBool(obj, "stitchReverseDirection", &r.stitchReverseDirection) ||
        !reqDouble(obj, "startAngleDeg", &r.startAngleDeg) ||
        !reqDouble(obj, "scanSpanDeg", &r.scanSpanDeg) ||
        !reqU32(obj, "projectionCount", &r.projectionCount) ||
        !reqInt(obj, "rotationDirection", &r.rotationDirection) ||
        !reqU32(obj, "framesPerProjection", &r.framesPerProjection) ||
        !reqInt(obj, "settleTimeMs", &r.settleTimeMs) ||
        !reqU32(obj, "discardFrames", &r.discardFrames) ||
        !reqDouble(obj, "detectorOffsetXMm", &r.detectorOffsetXMm) ||
        !reqBool(obj, "keepXRayOnBetweenSteps", &r.keepXRayOnBetweenSteps) ||
        !reqDouble(obj, "continuousAngularVelDegPerSec", &r.continuousAngularVelDegPerSec) ||
        !reqDoubleArray(obj, "explicitAnglesDeg", &r.explicitAnglesDeg) ||
        !reqDoubleArray(obj, "slicePositionsMm", &r.slicePositionsMm) ||
        !reqU32(obj, "linesPerAngle", &r.linesPerAngle) ||
        !reqString(obj, "projectRoot", &projRootQ, true)) {
        return fail("已批准配方目录条目字段缺失、类型错误或参数越界");
    }

    // Optional layered extensions (default safely when loading legacy v1 JSON)
    if (obj.contains("freeRunningTiming")) {
        const auto t = obj.value("freeRunningTiming").toObject();
        ContinuousTiming timing{t.value("latencyNs").toInteger(-1),t.value("maxGapNs").toInteger(-1)};
        if (r.kind != ScanKind::AreaContinuousCT || r.trigger != TriggerMode::FreeRunning ||
            t.value("version").toInt() != 1 || t.value("modeId").toInt(-1) != r.detectorModeId ||
            timing.latencyNs < 0 || timing.maxGapNs <= 0 ||
            !reqDouble(t,"angleToleranceDeg",&timing.angleToleranceDeg) || timing.angleToleranceDeg <= 0 ||
            !reqDouble(t,"liftToleranceMm",&timing.liftToleranceMm) || timing.liftToleranceMm <= 0)
            return fail("Invalid free-running timing or detector mode");
        r.freeRunningTiming = timing;
    }
    if (obj.contains(QStringLiteral("scanPattern"))) {
        QString patQ;
        if (!reqString(obj, "scanPattern", &patQ) || !parseScanPatternJson(patQ, &r.scanPattern)) {
            return fail("配方 scanPattern 字段无效");
        }
    }
    if (obj.contains("areaTrajectory")) {
        const auto t = obj.value("areaTrajectory").toObject();
        double center = 0;
        if (t.value("version").toInt() != 1 || !reqDouble(t,"pitchMm",&r.trajectory.pitchMm) ||
            !reqDouble(t,"liftSpeedMmPerSec",&r.trajectory.liftSpeedMmPerSec) ||
            !reqDouble(t,"txOffsetMm",&r.trajectory.txOffsetMm) ||
            !reqDouble(t,"txCenterMm",&center) || !nearEq(center,AreaTrajectory::txCenterMm))
            return fail("Invalid area trajectory or TX calibration");
    } else if (r.scanPattern == CtScanPattern::TxOffset) return fail("Missing TX trajectory");
    if (obj.contains(QStringLiteral("areaRoi"))) {
        const auto roiVal = obj.value(QStringLiteral("areaRoi"));
        if (!roiVal.isObject()) return fail("配方 areaRoi 字段必须为对象");
        const auto ro = roiVal.toObject();
        if (!reqBool(ro, "enabled", &r.areaRoi.enabled) ||
            !reqInt(ro, "x", &r.areaRoi.x) ||
            !reqInt(ro, "y", &r.areaRoi.y) ||
            !reqInt(ro, "width", &r.areaRoi.width) ||
            !reqInt(ro, "height", &r.areaRoi.height) ||
            (r.areaRoi.enabled && !r.areaRoi.isValid())) {
            return fail("配方 areaRoi 参数类型错误或区域无效");
        }
    }
    if (obj.contains(QStringLiteral("prePositioning"))) {
        const auto ppVal = obj.value(QStringLiteral("prePositioning"));
        if (!ppVal.isObject()) return fail("配方 prePositioning 字段必须为对象");
        const auto ppo = ppVal.toObject();
        if (!reqBool(ppo, "enabled", &r.prePositioning.enabled) ||
            !ppo.value(QStringLiteral("axisTargets")).isArray()) {
            return fail("配方 prePositioning 参数无效");
        }
        r.prePositioning.axisTargets.clear();
        for (const auto &elem : ppo.value(QStringLiteral("axisTargets")).toArray()) {
            if (!elem.isObject()) return fail("配方 prePositioning 轴目标项格式无效");
            const auto to = elem.toObject();
            QString axQ;
            PreScanAxisTarget t;
            if (!reqString(to, "axis", &axQ) || !parseAxisIdJson(axQ, &t.axis) ||
                !reqDouble(to, "targetPos", &t.targetPos) ||
                !reqDouble(to, "speed", &t.speed) || t.speed <= 0.0) {
                return fail("配方 prePositioning 轴目标参数无效");
            }
            r.prePositioning.axisTargets.push_back(t);
        }
    }
    if (obj.contains(QStringLiteral("templateCategory")) &&
        obj.value(QStringLiteral("templateCategory")).isString()) {
        r.templateCategory = obj.value(QStringLiteral("templateCategory")).toString().toStdString();
    }
    if (obj.contains(QStringLiteral("notes")) &&
        obj.value(QStringLiteral("notes")).isString()) {
        r.notes = obj.value(QStringLiteral("notes")).toString().toStdString();
    }

    const bool linePair = isLinePair(r.pair);
    const bool lineScan = (r.kind == ScanKind::LineDR || r.kind == ScanKind::LineCT);
    if (linePair != lineScan) {
        return fail("已批准配方条目扫描类型与源探组合不匹配");
    }

    const auto trajVal = obj.value(QStringLiteral("lineTrajectory"));
    if (!trajVal.isObject()) {
        return fail("已批准配方条目缺少 lineTrajectory 对象");
    }
    const QJsonObject trajObj = trajVal.toObject();
    QString trajVerQ;
    if (!reqString(trajObj, "trajectoryVersion", &trajVerQ) ||
        !reqDouble(trajObj, "szStartMm", &r.lineTrajectory.szStartMm) ||
        !reqDouble(trajObj, "szEndMm", &r.lineTrajectory.szEndMm) ||
        !reqDouble(trajObj, "dzStartMm", &r.lineTrajectory.dzStartMm) ||
        !reqDouble(trajObj, "dzEndMm", &r.lineTrajectory.dzEndMm) ||
        !reqDouble(trajObj, "validSzStartMm", &r.lineTrajectory.validSzStartMm) ||
        !reqDouble(trajObj, "validSzEndMm", &r.lineTrajectory.validSzEndMm) ||
        !reqDouble(trajObj, "velocityMmPerSec", &r.lineTrajectory.velocityMmPerSec) ||
        r.lineTrajectory.velocityMmPerSec <= 0.0 ||
        !reqDouble(trajObj, "accelerationMmPerSec2", &r.lineTrajectory.accelerationMmPerSec2) ||
        r.lineTrajectory.accelerationMmPerSec2 <= 0.0 ||
        !reqDouble(trajObj, "maxSyncErrorMm", &r.lineTrajectory.maxSyncErrorMm) ||
        r.lineTrajectory.maxSyncErrorMm <= 0.0 ||
        !reqDouble(trajObj, "triggerPitchMm", &r.lineTrajectory.triggerPitchMm) ||
        r.lineTrajectory.triggerPitchMm <= 0.0) {
        return fail("已批准配方条目 lineTrajectory 轨迹参数无效");
    }

    r.recipeId = recipeIdQ.toStdString();
    r.approvedBy = approvedByQ.toStdString();
    r.name = nameQ.toStdString();
    r.lineTrajectory.trajectoryVersion = trajVerQ.toStdString();
    if (!projRootQ.trimmed().isEmpty()) {
        r.projectRoot = std::filesystem::path(projRootQ.toStdWString());
    }
    *out = std::move(r);
    return true;
}

} // namespace ct::acq
