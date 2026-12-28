#include "ContinuousReplay.h"
#include "ContinuousTrajectory.h"
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSaveFile>

namespace ct::acq {
QJsonObject replayContinuous(const QJsonObject &trace) {
    QJsonObject report{{"schemaVersion",1},{"publishable",false},{"timeSource","HostReceiptOnly"},
                       {"validReplay",false},{"pattern",trace["pattern"]},{"modeId",trace["modeId"]}};
    const auto fail=[&](const QString &reason,int row=0){
        report["reason"]=reason;
        report["row"]=row;
        return report;
    };
    const auto frames = trace["frames"].toArray();
    const auto samples = trace["feedback"].toArray();
    const int count = trace["count"].toInt();
    if (trace["schemaVersion"].toInt() != 1 || count < 1 || frames.size() != count ||
        samples.size() < 2 || !trace["startDeg"].isDouble() ||
        !trace["pitchMm"].isDouble() || !trace["txOffsetMm"].isDouble())
        return fail("InvalidPlan");

    ScanRecipe recipe;
    recipe.kind = ScanKind::AreaContinuousCT;
    recipe.detectorModeId = trace["modeId"].toInt(-1);
    recipe.projectionCount = count;
    recipe.rotationDirection = trace["direction"].toInt();
    recipe.startAngleDeg = trace["startDeg"].toDouble();
    recipe.scanSpanDeg = trace["spanDeg"].toDouble();
    recipe.trajectory.pitchMm = trace["pitchMm"].toDouble();
    recipe.trajectory.txOffsetMm = trace["txOffsetMm"].toDouble();
    const auto pattern = trace["pattern"].toString();
    if (pattern == toString(CtScanPattern::Helical)) recipe.scanPattern = CtScanPattern::Helical;
    else if (pattern == toString(CtScanPattern::TxOffset)) recipe.scanPattern = CtScanPattern::TxOffset;
    else if (pattern != toString(CtScanPattern::StandardCircular)) return fail("InvalidPlan");

    const auto epoch = trace["epoch"].toInteger();
    if (epoch <= 0) return fail("InvalidEpoch");
    ContinuousTrajectory path(recipe, {trace["latencyNs"].toInteger(-1), trace["maxGapNs"].toInteger(),
        trace["angleToleranceDeg"].toDouble(), trace["liftToleranceMm"].toDouble()}, epoch);
    if (path.status() != PoseStatus::Accepted) return fail(poseFailureName(path.status()));

    QJsonArray poses;
    qsizetype next = 0;
    for (int i = 0; i < count; ++i) {
        const auto frame = frames[i].toObject();
        const auto seq = frame["sequence"].toInteger();
        const auto frameEpoch = frame["epoch"].toInteger();
        if (seq <= 0 || frameEpoch <= 0) return fail("FrameIdentityChanged", i+1);
        const ReceiptStamp stamp{frame["modeId"].toInt(-1), std::uint64_t(frameEpoch),
                                 std::uint64_t(seq), frame["hostReceiptNs"].toInteger()};
        auto estimate = path.match(stamp);
        while (estimate.status == PoseStatus::WaitingForFeedback && next < samples.size()) {
            const auto row = samples[next++].toArray();
            if (row.size() != 5 || row[0].toInteger() <= 0) return fail("InvalidFeedback",int(next));
            for (const auto &v : row) if (!v.isDouble()) return fail("InvalidFeedback",int(next));
            const auto status = path.push({row[0].toInteger(),row[1].toDouble(),row[2].toDouble(),
                                           row[3].toDouble(),row[4].toDouble()});
            if (status != PoseStatus::Accepted) return fail(poseFailureName(status),int(next));
            estimate = path.match(stamp);
        }
        if (!estimate.sample) return fail(poseFailureName(estimate.status),i+1);
        const auto &p = *estimate.sample;
        poses.append(QJsonObject{{"sequence",seq},{"estimatedNs",qint64(p.timeNs)},{"angleDeg",p.trDeg},
                     {"szMm",p.szMm},{"dzMm",p.dzMm},{"txMm",p.txMm},{"poseTrusted",false}});
    }
    if (path.finish() != PoseStatus::Complete) return fail("IncompleteScan");
    report["validReplay"]=true;
    report["poses"]=poses;
    report["maxAngleErrorDeg"]=path.maxAngleErrorDeg();
    report["maxLiftErrorMm"]=path.maxLiftErrorMm();
    return report;
}

int runContinuousReplay(const QString &file) {
    QFile input(file);
    if (!input.open(QIODevice::ReadOnly) || input.size()>64*1024*1024) return 2;
    const auto trace=QJsonDocument::fromJson(input.readAll()).object();
    if (trace.isEmpty() || input.error()!=QFileDevice::NoError) return 2;
    const auto report=replayContinuous(trace);
    const auto bytes=QJsonDocument(report).toJson(QJsonDocument::Compact);
    QSaveFile output(file+".replay.json");
    if (!output.open(QIODevice::WriteOnly) || output.write(bytes)!=bytes.size() || !output.commit()) return 3;
    return report["validReplay"].toBool()?0:4;
}
} // namespace ct::acq
