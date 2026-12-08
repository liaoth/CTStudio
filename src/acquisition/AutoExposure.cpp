#include "AutoExposure.h"
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSaveFile>
#include <QtEndian>
#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <map>
#include <numeric>
#include <set>

namespace ct::acq::aeos {
namespace {
constexpr std::size_t maxPixels = 32ULL * 1024 * 1024;
bool positive(double n) { return std::isfinite(n) && n > 0; }
bool finite(double n) { return std::isfinite(n); }
bool fail(QString *e, const QString &m) { if (e) *e = m; return false; }
bool inside(const Rect &r, int w, int h) {
    return r.x >= 0 && r.y >= 0 && r.width > 0 && r.height > 0 &&
        r.x <= w - r.width && r.y <= h - r.height;
}
bool overlaps(const Rect &a, const Rect &b) {
    return a.x < b.x + b.width && b.x < a.x + a.width &&
           a.y < b.y + b.height && b.y < a.y + a.height;
}
QJsonObject rectJson(const Rect &r) { return {{"x",r.x},{"y",r.y},{"width",r.width},{"height",r.height}}; }
QJsonObject regionsJson(const Regions &r) {
    return {{"air",rectJson(r.air)},{"object",rectJson(r.object)},
        {"frameEpoch",QString::number(r.frameEpoch)}, {"version",QString::number(r.version)},
        {"stationaryConfirmed",r.userConfirmedStationary}};
}
Metrics quality(Metrics m, const Profile &p) {
    m.qualityPassed = false;m.assessmentConclusive=false;
    m.predictedCtSnrLower=m.predictedCtCnrLower=m.predictedContrastLower=0;
    m.resolutionUmUpper=m.focalSpotUmUpper=0;
    m.minTransmissionLower=m.minTransmission*(1-p.modelRelativeTolerance);
    if(!positive(m.voltageKv)||!positive(m.currentMicroAmp)||!finite(m.minTransmission)||
       !finite(m.maxTransmission)||!finite(m.minSignal)||!finite(m.maxRaw)||!finite(m.powerW)) {
        m.measurable=false;m.reason=QStringLiteral("测量含非有限数值或缺失曝光反馈");return m;
    }
    if (!m.measurable) return m;
    if (m.saturatedPixels || m.maxRaw > std::min(p.linearLimit,p.saturationLevel*0.90))
        m.reason=QStringLiteral("原始信号超过线性/饱和约束");
    else if (m.minTransmissionLower < p.minTransmission) m.reason=QStringLiteral("含标定不确定度裕量的穿透下界不足");
    else if (m.minTransmission>=p.maxObjectTransmission) {m.reason=QStringLiteral("工件区与空气无法区分或超出目标工况");return m;}
    else if (m.minSignal < p.minMeasurableSignal) m.reason=QStringLiteral("信号低于可靠测量下限");
    else if (m.powerW > p.maxTargetPowerW) m.reason=QStringLiteral("超过档案靶功率上限");
    else m.reason.clear();
    if(!m.reason.isEmpty()){m.assessmentConclusive=true;return m;}
    const double i=m.currentMicroAmp;
    const double upper=std::min(1.,std::max(m.minTransmission,m.maxTransmission)*(1+p.modelRelativeTolerance));
    std::vector<const QualityNode *> nodes;
    for(const auto &n:p.nodes)if(std::abs(n.kv-m.voltageKv)<=p.voltageToleranceKv&&
        n.minTransmission<=upper&&n.maxTransmission>=m.minTransmissionLower)nodes.push_back(&n);
    std::sort(nodes.begin(),nodes.end(),[](auto a,auto b){return a->minTransmission<b->minTransmission;});
    double covered=m.minTransmissionLower;
    bool validCoverage=true;
    m.predictedCtSnrLower=m.predictedCtCnrLower=m.predictedContrastLower=std::numeric_limits<double>::infinity();
    for(const auto *n:nodes) {
        if(n->minTransmission>covered+1e-12||i<n->minCurrentMicroAmp||i>n->maxCurrentMicroAmp){validCoverage=false;break;}
        const double variance=(n->noiseA/i+n->noiseB/(i*i)+n->noiseFloor)*n->varianceFactor;
        if(!positive(variance)){validCoverage=false;break;}
        m.predictedCtSnrLower=std::min(m.predictedCtSnrLower,n->meanAttenuationLower/std::sqrt(variance));
        m.predictedCtCnrLower=std::min(m.predictedCtCnrLower,n->contrastDeltaLower/std::sqrt(variance));
        m.predictedContrastLower=std::min(m.predictedContrastLower,n->contrastRatioLower);
        m.resolutionUmUpper=std::max(m.resolutionUmUpper,n->resolutionUmUpper);
        m.focalSpotUmUpper=std::max(m.focalSpotUmUpper,n->focalSpotUmUpper);
        covered=std::max(covered,n->maxTransmission);
    }
    if(!validCoverage||nodes.empty()||covered<upper-1e-12||!finite(m.predictedCtSnrLower)||!finite(m.predictedCtCnrLower)) {
        m.predictedCtSnrLower=m.predictedCtCnrLower=m.predictedContrastLower=0;
        m.reason=QStringLiteral("局部透射范围及不确定度未被当前电压/电流模型完整覆盖");return m;
    }
    m.assessmentConclusive=true;
    if (m.predictedCtSnrLower < p.minSnr) m.reason=QStringLiteral("CT SNR 预测下界不足");
    else if (m.predictedCtCnrLower < p.minCnr) m.reason=QStringLiteral("目标 CNR 预测下界不足");
    else if (m.predictedContrastLower < p.minContrast) m.reason=QStringLiteral("目标对比度不足");
    else if (m.resolutionUmUpper > p.maxResolutionUm) m.reason=QStringLiteral("分辨率约束不满足");
    else { m.qualityPassed=true; m.reason=QStringLiteral("投影复核通过；CT 指标为档案预测下界"); }
    return m;
}
QJsonObject profileJson(const Profile &p) {
    QJsonObject o{{"schemaVersion",1},{"id",p.id},{"version",p.version},
        {"simulationOnly",p.simulationOnly},{"pair",QString::fromLatin1(toString(p.pair))},
        {"sourceSerial",p.sourceSerial},{"detectorSerial",p.detectorSerial},
        {"geometryVersion",p.geometryVersion},{"validationEvidence",p.validationEvidence},
        {"approvedBy",p.approvedBy},{"expiresUtc",p.expiresUtc},
        {"reconstructionProtocol",p.reconstructionProtocol},
        {"focalSpot",p.focalSpot==FocalSpot::Small?"Small":"Large"}};
#define NUM(k) o.insert(#k,p.k)
    NUM(detectorModeId); NUM(filterSlot); NUM(averageFrames); NUM(rateHz);
    NUM(projectionCount);NUM(scanSpanDeg);
    NUM(collimatorHorizMm); NUM(collimatorVertMm); NUM(minSnr); NUM(minCnr);
    NUM(minContrast); NUM(maxResolutionUm); NUM(minTransmission); NUM(saturationLevel);
    NUM(linearLimit); NUM(maxObjectTransmission); NUM(minMeasurableSignal); NUM(maxTargetPowerW); NUM(currentStepMicroAmp);
    NUM(currentToleranceMicroAmp); NUM(voltageToleranceKv); NUM(airConsistencyTolerance);
    NUM(maxAirVariationRatio); NUM(modelRelativeTolerance); NUM(localWindow); NUM(minRoiPixels);
    NUM(minLowSignalAreaPixels);
    NUM(sampleFrames); NUM(discardFrames); NUM(stableTimeMs); NUM(frameTimeoutMs);
    NUM(commandTimeoutMs); NUM(angleStepDeg); NUM(motionSpeedDegPerSec);
#undef NUM
    o.insert("allowFlatWithoutAir",p.allowFlatWithoutAir);
    o.insert("certifiedStationaryWithoutEncoder",p.certifiedStationaryWithoutEncoder);
    QJsonArray nodes;
    for(const auto &n:p.nodes) {
        QJsonObject a{{"referenceFile",n.referenceFile},{"referenceSha256",n.referenceSha256}};
#define NUM(k) a.insert(#k,n.k)
        NUM(kv); NUM(minTransmission); NUM(maxTransmission); NUM(minCurrentMicroAmp);
        NUM(maxCurrentMicroAmp); NUM(meanAttenuationLower); NUM(contrastDeltaLower);
        NUM(contrastRatioLower); NUM(noiseA); NUM(noiseB); NUM(noiseFloor); NUM(varianceFactor);
        NUM(resolutionUmUpper); NUM(focalSpotUmUpper); NUM(referenceCurrentMicroAmp);
#undef NUM
        nodes.append(a);
    }
    o.insert("nodes",nodes); return o;
}
QJsonObject metricsJson(const Metrics &m) {
    QJsonObject o{{"measurable",m.measurable},{"measured",m.measured},
        {"assessmentConclusive",m.assessmentConclusive},
        {"validStatistics",m.validStatistics},
        {"qualityPassed",m.qualityPassed},{"reason",m.reason},
        {"saturatedPixels",QString::number(m.saturatedPixels)},
        {"validObjectPixels",QString::number(m.validObjectPixels)}};
#define NUM(k) o.insert(#k,m.k)
    NUM(voltageKv); NUM(currentMicroAmp); NUM(powerW); NUM(minTransmission); NUM(minSignal);
    NUM(maxRaw); NUM(maxTransmission); NUM(minTransmissionLower); NUM(temporalSnr); NUM(predictedCtSnrLower); NUM(predictedCtCnrLower);
    NUM(predictedContrastLower); NUM(resolutionUmUpper); NUM(focalSpotUmUpper);
#undef NUM
    return o;
}
QJsonObject candidateJson(const Candidate &c) {
    QJsonArray a; for(const auto &s:c.verifiedPositions) a.append(s);
    return {{"voltageKv",c.voltageKv},{"currentMicroAmp",c.currentMicroAmp},
        {"targetPowerW",c.powerW},{"verified",c.verified},{"verifiedPositions",a}};
}
} // namespace

QString stateText(State s) {
    switch(s) {
    case State::Idle:return QStringLiteral("待机");
    case State::Preparing:return QStringLiteral("准备 / 采集参考");
    case State::Ready:return QStringLiteral("位置和 ROI 准备");
    case State::Searching:return QStringLiteral("自动联调电压与电流");
    case State::NeedsRegions:return QStringLiteral("需要重新准备 ROI");
    case State::NeedsReview:return QStringLiteral("需要人工逐位置复核");
    case State::Completed:return QStringLiteral("已完成指定范围验证");
    case State::Indeterminate:return QStringLiteral("未确定");
    case State::Cancelled:return QStringLiteral("已取消");
    case State::Fault:return QStringLiteral("故障");
    case State::Unavailable:return QStringLiteral("不可用");
    case State::NoSolution:return QStringLiteral("配置网格内无解");
    } return {};
}

QString validateProfile(const Profile &p) {
    if (p.id.isEmpty() || p.version.isEmpty() || p.sourceSerial.isEmpty() ||
        p.detectorSerial.isEmpty() || p.geometryVersion.isEmpty() ||
        p.validationEvidence.isEmpty() || p.approvedBy.isEmpty() || p.reconstructionProtocol.isEmpty())
        return QStringLiteral("档案缺少身份、工艺签发或独立验证证据");
    const auto expiry=QDateTime::fromString(p.expiresUtc,Qt::ISODate);
    if (!expiry.isValid() || expiry<=QDateTime::currentDateTimeUtc()) return QStringLiteral("档案已过期或有效期非法");
    for(double v:{p.rateHz,p.minSnr,p.minCnr,p.minContrast,p.maxResolutionUm,
        p.saturationLevel,p.linearLimit,p.minMeasurableSignal,p.maxTargetPowerW,
        p.currentStepMicroAmp,p.currentToleranceMicroAmp,p.voltageToleranceKv,
        p.airConsistencyTolerance,p.maxAirVariationRatio,p.modelRelativeTolerance,
        p.angleStepDeg,p.motionSpeedDegPerSec,p.collimatorHorizMm,p.collimatorVertMm})
        if(!positive(v)) return QStringLiteral("档案含缺失、非有限或非正参数");
    if(p.minTransmission<0.10 || p.minTransmission>=1 || !finite(p.minTransmission) ||
       p.linearLimit>p.saturationLevel || p.minContrast>1 || p.angleStepDeg>180 ||
       !finite(p.maxObjectTransmission)||p.maxObjectTransmission<=p.minTransmission||p.maxObjectTransmission>=1||p.modelRelativeTolerance>=1||
       p.localWindow<1 || p.localWindow>101 || p.localWindow%2==0 || p.minRoiPixels<4 ||
       p.minLowSignalAreaPixels<1||p.minLowSignalAreaPixels>p.minRoiPixels||
       p.sampleFrames<2 || p.sampleFrames>32 || p.averageFrames<1 || p.averageFrames>1024 ||
       p.projectionCount<1||p.projectionCount>3600||!positive(p.scanSpanDeg)||p.scanSpanDeg>720||
       p.discardFrames<0 || p.discardFrames>1024 || p.stableTimeMs<0 || p.stableTimeMs>60000 ||
       p.frameTimeoutMs<1 || p.frameTimeoutMs>60000 || p.commandTimeoutMs<1 ||
       p.commandTimeoutMs>120000 || p.nodes.empty() || p.nodes.size()>512)
        return QStringLiteral("档案范围、采样预算或节点数量非法");
    std::set<std::pair<double,double>> keys;
    for(const auto &n:p.nodes) {
        for(double v:{n.kv,n.minCurrentMicroAmp,n.maxCurrentMicroAmp,n.meanAttenuationLower,
            n.contrastDeltaLower,n.contrastRatioLower,n.resolutionUmUpper,n.focalSpotUmUpper,
            n.referenceCurrentMicroAmp,n.varianceFactor})
            if(!positive(v)) return QStringLiteral("质量节点缺少有效实测模型参数");
        if(!finite(n.noiseA)||!finite(n.noiseB)||!finite(n.noiseFloor)||n.noiseA<0||n.noiseB<0||
           n.noiseFloor<0||n.noiseA+n.noiseB+n.noiseFloor<=0||n.varianceFactor<1||
           !finite(n.minTransmission)||!finite(n.maxTransmission)||n.minTransmission<0||
           n.maxTransmission>1.05||n.minTransmission>=n.maxTransmission||
           n.minCurrentMicroAmp>n.maxCurrentMicroAmp||
           (n.maxCurrentMicroAmp-n.minCurrentMicroAmp)/p.currentStepMicroAmp>10000 ||
           !keys.insert({n.kv,n.minTransmission}).second)
            return QStringLiteral("质量节点范围或噪声模型非法 / 重复");
        if(!p.simulationOnly && (n.referenceFile.isEmpty() || n.referenceSha256.size()!=64))
            return QStringLiteral("真实档案必须提供带 SHA-256 的暗平场参考");
    }
    // Ambiguous overlapping attenuation bins are rejected instead of depending on file order.
    for(std::size_t i=0;i<p.nodes.size();++i) for(std::size_t j=i+1;j<p.nodes.size();++j) {
        const auto &a=p.nodes[i]; const auto &b=p.nodes[j];
        if(a.kv==b.kv && std::max(a.minTransmission,b.minTransmission)<
                         std::min(a.maxTransmission,b.maxTransmission))
            return QStringLiteral("同电压质量模型区间重叠");
        if(a.kv==b.kv&&(a.referenceFile!=b.referenceFile||a.referenceSha256!=b.referenceSha256||a.referenceCurrentMicroAmp!=b.referenceCurrentMicroAmp))
            return QStringLiteral("同电压的暗平场身份或参考电流不一致");
        if(a.kv!=b.kv&&std::abs(a.kv-b.kv)<=2*p.voltageToleranceKv)
            return QStringLiteral("电压容差覆盖了多个标定电压，模型身份不唯一");
    }
    return {};
}

bool saveProfile(const QString &path,const Profile &p,QString *e) {
    const auto err=validateProfile(p); if(!err.isEmpty()) return fail(e,err);
    auto exported=p;
    for(auto &n:exported.nodes) if(!p.simulationOnly) {
        const QFileInfo input(n.referenceFile);
        if(input.isAbsolute()&&input.canonicalPath()!=QFileInfo(path).absoluteDir().canonicalPath())
            return fail(e,QStringLiteral("输出与参考必须同目录"));
        n.referenceFile=input.fileName();
    }
    QSaveFile f(path);
    if(!f.open(QIODevice::WriteOnly)) return fail(e,f.errorString());
    const auto bytes=QJsonDocument(profileJson(exported)).toJson(QJsonDocument::Indented);
    if(f.write(bytes)!=bytes.size()||!f.commit()) return fail(e,f.errorString()); return true;
}
bool loadProfile(const QString &path,Profile *out,QString *e) {
    if(!out) return fail(e,QStringLiteral("输出为空"));
    QFile f(path); if(!f.open(QIODevice::ReadOnly)||f.size()>4*1024*1024) return fail(e,QStringLiteral("档案不可读或超过4MiB"));
    const auto bytes=f.readAll(); QJsonParseError pe;
    const auto doc=QJsonDocument::fromJson(bytes,&pe); const auto o=doc.object();
    if(pe.error!=QJsonParseError::NoError||!doc.isObject()||o.value("schemaVersion").toInt()!=1)
        return fail(e,QStringLiteral("不支持的档案格式或版本"));
    Profile p;
#define STR(k) p.k=o.value(#k).toString()
    STR(id);STR(version);STR(sourceSerial);STR(detectorSerial);STR(geometryVersion);
    STR(validationEvidence);STR(approvedBy);STR(expiresUtc);STR(reconstructionProtocol);
#undef STR
    if(!o.value("simulationOnly").isBool()) return fail(e,QStringLiteral("缺少模拟/实机身份"));
    p.simulationOnly=o.value("simulationOnly").toBool();
    const auto pair=o.value("pair").toString(); bool pairFound=false;
    for(auto v:kAllPairs) if(pair==QString::fromLatin1(toString(v))) {p.pair=v;pairFound=true;}
    if(!pairFound) return fail(e,QStringLiteral("非法设备组合"));
    const auto focus=o.value("focalSpot").toString();
    if(focus!="Small"&&focus!="Large") return fail(e,QStringLiteral("非法焦点模式"));
    p.focalSpot=focus=="Small"?FocalSpot::Small:FocalSpot::Large;
#define NUM(k) if(!o.value(#k).isDouble()) return fail(e,QStringLiteral("缺少数值字段：")+#k); p.k=o.value(#k).toDouble()
    NUM(rateHz);NUM(collimatorHorizMm);NUM(collimatorVertMm);NUM(minSnr);NUM(minCnr);
    NUM(minContrast);NUM(maxResolutionUm);NUM(minTransmission);NUM(saturationLevel);
    NUM(linearLimit);NUM(maxObjectTransmission);NUM(minMeasurableSignal);NUM(maxTargetPowerW);NUM(currentStepMicroAmp);
    NUM(currentToleranceMicroAmp);NUM(voltageToleranceKv);NUM(airConsistencyTolerance);
    NUM(maxAirVariationRatio);NUM(modelRelativeTolerance);NUM(angleStepDeg);NUM(motionSpeedDegPerSec);
    NUM(scanSpanDeg);
#undef NUM
#define INT(k) if(!o.value(#k).isDouble()||o.value(#k).toDouble()!=o.value(#k).toInt(-999999)) return fail(e,QStringLiteral("非法整数：")+#k); p.k=o.value(#k).toInt()
    INT(detectorModeId);INT(filterSlot);INT(averageFrames);INT(localWindow);INT(minRoiPixels);
    INT(sampleFrames);INT(discardFrames);INT(stableTimeMs);INT(frameTimeoutMs);INT(commandTimeoutMs);
    INT(projectionCount);
    if(o.contains("minLowSignalAreaPixels")){INT(minLowSignalAreaPixels);}
#undef INT
    p.allowFlatWithoutAir=o.value("allowFlatWithoutAir").toBool(false);
    p.certifiedStationaryWithoutEncoder=o.value("certifiedStationaryWithoutEncoder").toBool(false);
    const auto arr=o.value("nodes").toArray(); if(arr.size()>512) return fail(e,QStringLiteral("节点数量超限"));
    const QDir base=QFileInfo(path).absoluteDir();
    for(const auto &v:arr) {
        if(!v.isObject()) return fail(e,QStringLiteral("节点不是对象"));
        const auto a=v.toObject(); QualityNode n;
#define NUM(k) if(!a.value(#k).isDouble()) return fail(e,QStringLiteral("缺少节点数值：")+#k); n.k=a.value(#k).toDouble()
        NUM(kv);NUM(minTransmission);NUM(maxTransmission);NUM(minCurrentMicroAmp);NUM(maxCurrentMicroAmp);
        NUM(meanAttenuationLower);NUM(contrastDeltaLower);NUM(contrastRatioLower);NUM(noiseA);NUM(noiseB);
        NUM(noiseFloor);NUM(varianceFactor);NUM(resolutionUmUpper);NUM(focalSpotUmUpper);NUM(referenceCurrentMicroAmp);
#undef NUM
        n.referenceFile=a.value("referenceFile").toString();n.referenceSha256=a.value("referenceSha256").toString();
        if(!p.simulationOnly) {
            // References are sibling files, never arbitrary paths from imported JSON.
            if(n.referenceFile!=QFileInfo(n.referenceFile).fileName()||n.referenceFile.contains(':')||
               n.referenceFile.contains('\\')||n.referenceFile=="..") return fail(e,QStringLiteral("参考文件必须是同目录文件名"));
            const QFileInfo fi(base.filePath(n.referenceFile));
            if(fi.isSymLink()||!fi.isFile()||fi.canonicalPath()!=base.canonicalPath())
                return fail(e,QStringLiteral("参考文件缺失或越出档案目录"));
            n.referenceFile=fi.canonicalFilePath();
        }
        p.nodes.push_back(n);
    }
    const auto err=validateProfile(p);if(!err.isEmpty()) return fail(e,err);
    p.digest=QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex());
    *out=std::move(p);return true;
}

bool saveReference(const QString &path,const Reference &r,QString *e) {
    const auto n=static_cast<std::size_t>(std::max(0,r.width))*static_cast<std::size_t>(std::max(0,r.height));
    if(!n||n>maxPixels||r.dark.size()!=n||r.flat.size()!=n||r.bad.size()!=n)
        return fail(e,QStringLiteral("暗平场尺寸或像素数非法"));
    QByteArray bytes("AEOSREF1",8); bytes.resize(16+static_cast<qsizetype>(n*9));
    qToLittleEndian<quint32>(static_cast<quint32>(r.width),bytes.data()+8);
    qToLittleEndian<quint32>(static_cast<quint32>(r.height),bytes.data()+12);
    for(std::size_t i=0;i<n;++i) {
        if(!finite(r.dark[i])||!finite(r.flat[i])||r.bad[i]>1) return fail(e,QStringLiteral("非有限参考像素或非法坏点标记"));
        qToLittleEndian<quint32>(std::bit_cast<quint32>(r.dark[i]),bytes.data()+16+i*4);
        qToLittleEndian<quint32>(std::bit_cast<quint32>(r.flat[i]),bytes.data()+16+n*4+i*4);
        bytes[16+static_cast<qsizetype>(n*8+i)]=static_cast<char>(r.bad[i]);
    }
    QSaveFile f(path);if(!f.open(QIODevice::WriteOnly)||f.write(bytes)!=bytes.size()||!f.commit()) return fail(e,f.errorString());return true;
}
bool loadReference(const QString &path,double current,const QString &sha,Reference *out,QString *e) {
    QFile f(path);if(!out||!positive(current)||!f.open(QIODevice::ReadOnly)||f.size()<16||
        f.size()>static_cast<qint64>(16+maxPixels*9)) return fail(e,QStringLiteral("参考不可读或大小非法"));
    const auto bytes=f.readAll();
    if(bytes.left(8)!="AEOSREF1"||QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex())!=sha.toLower())
        return fail(e,QStringLiteral("暗平场格式或 SHA-256 校验失败"));
    const auto w=qFromLittleEndian<quint32>(bytes.constData()+8), h=qFromLittleEndian<quint32>(bytes.constData()+12);
    const auto n=static_cast<std::uint64_t>(w)*h;
    if(!w||!h||w>65536||h>65536||n>maxPixels||bytes.size()!=static_cast<qint64>(16+n*9))
        return fail(e,QStringLiteral("暗平场长度或尺寸错误"));
    Reference r;r.width=static_cast<int>(w);r.height=static_cast<int>(h);r.currentMicroAmp=current;
    r.dark.resize(n);r.flat.resize(n);r.bad.resize(n);
    for(std::size_t i=0;i<n;++i) {
        r.dark[i]=std::bit_cast<float>(qFromLittleEndian<quint32>(bytes.constData()+16+i*4));
        r.flat[i]=std::bit_cast<float>(qFromLittleEndian<quint32>(bytes.constData()+16+n*4+i*4));
        r.bad[i]=static_cast<std::uint8_t>(bytes[16+static_cast<qsizetype>(n*8+i)]);
        if(!finite(r.dark[i])||!finite(r.flat[i])||r.bad[i]>1) return fail(e,QStringLiteral("无效暗平场像素"));
    }
    *out=std::move(r);return true;
}

Profile simulationProfile(const PairProfile &pair) {
    Profile p;p.id="simulation-aeos";p.version="1";p.pair=pair.pair;
    p.sourceSerial=QString::fromStdString(pair.expectedSourceSerial);p.detectorSerial=QString::fromStdString(pair.expectedDetectorSerial);
    p.geometryVersion=QString::fromStdString(pair.geometryVersion);p.filterSlot=pair.filterSlot;
    p.focalSpot=pair.focalSpot;p.detectorModeId=pair.detectorModeId;
    p.validationEvidence="SYNTHETIC MODEL ONLY - NOT A REAL PROCESS QUALIFICATION";
    p.approvedBy="Simulation fixture";p.expiresUtc="2099-01-01T00:00:00Z";
    p.reconstructionProtocol="synthetic-v1";p.rateHz=pair.defaultRateHz;
    p.minSnr=30;p.minCnr=4;p.minContrast=0.04;p.maxResolutionUm=80;
    p.minMeasurableSignal=30;p.maxTargetPowerW=90;p.currentStepMicroAmp=25;
    p.currentToleranceMicroAmp=5;p.voltageToleranceKv=0.5;p.airConsistencyTolerance=0.15;
    p.maxAirVariationRatio=0.10;p.modelRelativeTolerance=0.20;p.sampleFrames=4;
    p.certifiedStationaryWithoutEncoder=true;
    for(double u:{160.,180.,200.,220.,240.,260.,280.,300.})
        for(const auto bin:{std::pair{0.1,0.15},std::pair{0.15,0.25},std::pair{0.25,0.5},std::pair{0.5,1.01}}) {
            QualityNode n;n.kv=u;n.minTransmission=bin.first;n.maxTransmission=bin.second;
            n.minCurrentMicroAmp=50;n.maxCurrentMicroAmp=800;n.referenceCurrentMicroAmp=200;
            n.meanAttenuationLower=1;n.contrastDeltaLower=0.08*std::pow(200/u,1.3);
            n.contrastRatioLower=n.contrastDeltaLower;n.noiseA=0.004/(std::pow(u/200,4)*bin.first);
            n.noiseB=0.02;n.noiseFloor=0.000001;n.varianceFactor=1.1;
            n.resolutionUmUpper=65;n.focalSpotUmUpper=50;p.nodes.push_back(n);
        }
    p.digest=QString::fromLatin1(QCryptographicHash::hash(QJsonDocument(profileJson(p)).toJson(QJsonDocument::Compact),QCryptographicHash::Sha256).toHex());
    return p;
}
Reference simulationReference(int w,int h,double kv,double current) {
    Reference r;r.width=w;r.height=h;r.currentMicroAmp=current;
    const auto n=static_cast<std::size_t>(w)*h;if(w<=0||h<=0||n>maxPixels) return {};
    r.dark.assign(n,600);r.flat.resize(n);r.bad.assign(n,0);
    for(int y=0;y<h;++y) for(int x=0;x<w;++x)
        r.flat[static_cast<std::size_t>(y)*w+x]=static_cast<float>(600+30000*(current/200)*std::pow(kv/200,2)*(0.85+0.15*x/w));
    return r;
}
std::vector<std::uint16_t> simulateProjection(int w,int h,double kv,double current,double angle,std::uint64_t seq) {
    auto r=simulationReference(w,h,kv,current);if(r.flat.empty()) return {};
    std::vector<std::uint16_t> pixels(r.flat.size());
    const double a=angle*3.14159265358979323846/180;
    for(int y=0;y<h;++y) for(int x=0;x<w;++x) {
        const auto j=static_cast<std::size_t>(y)*w+x;
        const double nx=(x-w*.53)/(w*.32),ny=(y-h*.5)/(h*.35);
        const double radius=nx*nx+ny*ny;
        const double thickness=radius<1 ? (1.4+0.8*std::sqrt(1-radius))*(0.80+0.20*std::abs(std::sin(a))) : 0;
        const double signal=(r.flat[j]-600)*std::exp(-thickness*std::pow(200/kv,2.6));
        std::uint64_t z=(j+1)*0x9e3779b97f4a7c15ULL+(seq+1)*0xbf58476d1ce4e5b9ULL;
        z=(z^(z>>30))*0xbf58476d1ce4e5b9ULL;z=(z^(z>>27))*0x94d049bb133111ebULL;z^=z>>31;
        const double uniform=static_cast<double>(z&0xffff)/65535.0-0.5;
        const double value=600+signal+uniform*std::sqrt(12*(signal*.5+36));
        pixels[j]=static_cast<std::uint16_t>(std::lround(std::clamp(value,0.,65535.)));
    }
    return pixels;
}

QString validateRegions(const Regions &r,int w,int h,const Profile &p) {
    if(w<=0||h<=0)return QStringLiteral("图像尺寸无效");
    if(!inside(r.object,w,h)||(!inside(r.air,w,h)&&!(p.allowFlatWithoutAir&&r.air.width==0&&r.air.height==0)))
        return QStringLiteral("ROI 越界、为空或缺少空气直射区");
    if(overlaps(r.air,r.object)) return QStringLiteral("空气与工件 ROI 不得重叠");
    if(static_cast<std::int64_t>(r.object.width)*r.object.height<p.minRoiPixels||
       (r.air.width>0&&static_cast<std::int64_t>(r.air.width)*r.air.height<p.minRoiPixels)||
       r.object.width<p.localWindow||r.object.height<p.localWindow)
        return QStringLiteral("ROI 有效尺寸不足以进行目标尺度统计");
    if(!r.userConfirmedStationary||!r.frameEpoch||!r.version) return QStringLiteral("请冻结参考帧并确认位置稳定");
    return {};
}
std::optional<Regions> detectRegions(const ImageFrame &f,const Reference &r,const Profile &p,QString *e) {
    if(!f.valid||!f.pixels||f.width<=0||f.height<=0||f.width!=r.width||f.height!=r.height||
        static_cast<std::size_t>(f.width)*f.height>maxPixels||static_cast<std::size_t>(f.width)*f.height!=f.pixels->size()||
        r.flat.size()!=f.pixels->size()||r.dark.size()!=f.pixels->size()||r.bad.size()!=f.pixels->size()||
        !positive(f.context.actualMicroAmp)||!positive(r.currentMicroAmp)) {
        fail(e,QStringLiteral("参考尺寸不匹配"));return {};
    }
    const int block=std::max(p.localWindow,static_cast<int>(std::ceil(std::sqrt(p.minRoiPixels))));
    Regions out;out.frameEpoch=f.identity.acquisitionEpoch;out.version=1;out.userConfirmedStationary=true;
    double darkest=2,brightest=0;
    struct Block {Rect rect;double transmission;};std::vector<Block> blocks;
    int objectLeft=f.width,objectTop=f.height,objectRight=0,objectBottom=0;
    const double scale=f.context.actualMicroAmp/r.currentMicroAmp;
    for(int y=0;y+block<=f.height;y+=block) for(int x=0;x+block<=f.width;x+=block) {
        double sum=0;int count=0;
        for(int yy=y;yy<y+block;++yy) for(int xx=x;xx<x+block;++xx) {
            const auto j=static_cast<std::size_t>(yy)*f.width+xx;
            const double den=(r.flat[j]-r.dark[j])*scale;
            if(!r.bad[j]&&den>p.minMeasurableSignal) {sum+=((*f.pixels)[j]-r.dark[j])/den;++count;}
        }
        if(count<block*block*9/10) continue;
        const double t=sum/count;
        if(!finite(t))continue;
        blocks.push_back({{x,y,block,block},t});
        darkest=std::min(darkest,t);
        if(t<p.maxObjectTransmission){objectLeft=std::min(objectLeft,x);objectTop=std::min(objectTop,y);
            objectRight=std::max(objectRight,x+block);objectBottom=std::max(objectBottom,y+block);}
    }
    out.object={objectLeft,objectTop,objectRight-objectLeft,objectBottom-objectTop};
    for(const auto &b:blocks)if(!overlaps(b.rect,out.object)&&b.transmission>brightest&&std::abs(b.transmission-1)<=p.airConsistencyTolerance){
        brightest=b.transmission;out.air=b.rect;}
    if(darkest>=p.maxObjectTransmission || (brightest==0&&!p.allowFlatWithoutAir)) {
        fail(e,QStringLiteral("无法可靠识别工件/空气区域，请切换半自动重新准备"));return {};
    }
    const auto err=validateRegions(out,f.width,f.height,p);
    if(!err.isEmpty()) {fail(e,err);return {};}
    return out;
}

Metrics analyze(const std::vector<ImageFrame> &frames,const Reference &r,const Regions &regions,const Profile &p) {
    Metrics m;
    const auto stop=[&](const QString &s){m.reason=s;return m;};
    if(frames.size()<2||!frames.front().pixels) return stop(QStringLiteral("至少需要两帧原始投影"));
    const auto &f=frames.front();const int w=f.width,h=f.height;
    const auto count=static_cast<std::size_t>(std::max(0,w))*static_cast<std::size_t>(std::max(0,h));
    if(!count||count>maxPixels||count!=r.dark.size()||count!=r.flat.size()||count!=r.bad.size()||w!=r.width||h!=r.height)
        return stop(QStringLiteral("原始帧和标定尺寸不匹配"));
    if(f.format!=PixelFormat::Mono16LittleEndian||f.validBits<1||f.validBits>16||p.saturationLevel>static_cast<double>((1u<<f.validBits)-1u))
        return stop(QStringLiteral("像素格式、有效位数或饱和阈值与原始探测器数据不匹配"));
    const auto regionError=validateRegions(regions,w,h,p);if(!regionError.isEmpty()) return stop(regionError);
    m.voltageKv=f.context.actualKv;m.currentMicroAmp=f.context.actualMicroAmp;
    m.powerW=m.voltageKv*m.currentMicroAmp/1000;
    if(!positive(m.voltageKv)||!positive(m.currentMicroAmp)||!positive(r.currentMicroAmp)) return stop(QStringLiteral("缺少实际曝光反馈"));
    std::vector<double> mean(count,0),variance(count,0);
    std::uint64_t previous=0;
    for(std::size_t k=0;k<frames.size();++k) {
        const auto &v=frames[k];
        if(!v.valid||!v.pixels||v.width!=w||v.height!=h||v.pixels->size()!=count||v.strideBytes!=static_cast<std::size_t>(w)*2||
           v.validBits!=f.validBits||v.format!=f.format||v.identity.acquisitionEpoch!=f.identity.acquisitionEpoch||v.identity.sequence<=previous||
           v.identity.runId!=f.identity.runId||v.identity.pairId!=f.identity.pairId||v.identity.detectorId!=f.identity.detectorId||
           v.context.geometryVersion!=f.context.geometryVersion||v.context.calibrationVersion!=f.context.calibrationVersion||
           v.context.focalSpot!=f.context.focalSpot||v.context.filterSlot!=f.context.filterSlot||
           !v.corrections.rawUncorrected||!v.context.xrayReadyThroughout||
           !positive(v.context.actualKv)||!positive(v.context.actualMicroAmp)||
           std::abs(v.context.actualKv-m.voltageKv)>p.voltageToleranceKv||
           std::abs(v.context.actualMicroAmp-m.currentMicroAmp)>p.currentToleranceMicroAmp)
            return stop(QStringLiteral("非原始、过期、无效帧或曝光参数不稳定"));
        previous=v.identity.sequence;
        for(std::size_t j=0;j<count;++j) {
            const double raw=(*v.pixels)[j];
            if(!finite(r.dark[j])||!finite(r.flat[j])) return stop(QStringLiteral("标定像素非有限"));
            if(!p.simulationOnly&&!r.bad[j]&&(r.flat[j]>=std::min(p.linearLimit,p.saturationLevel*.90)||r.flat[j]<=r.dark[j]))
                return stop(QStringLiteral("真实暗平场参考包含饱和、非线性或无效像素"));
            if(!r.bad[j]) {m.maxRaw=std::max(m.maxRaw,raw);if(raw>=p.saturationLevel) ++m.saturatedPixels;}
            const double delta=raw-mean[j];mean[j]+=delta/static_cast<double>(k+1);variance[j]+=delta*(raw-mean[j]);
        }
    }
    const double scale=m.currentMicroAmp/r.currentMicroAmp;
    double air=0,airSq=0;std::size_t airCount=0;
    for(int y=regions.air.y;y<regions.air.y+regions.air.height;++y) for(int x=regions.air.x;x<regions.air.x+regions.air.width;++x) {
        const auto j=static_cast<std::size_t>(y)*w+x;const double den=r.flat[j]-r.dark[j];
        if(r.bad[j]||den<=p.minMeasurableSignal) continue;
        const double v=(mean[j]-r.dark[j])/den;air+=v;airSq+=v*v;++airCount;
    }
    double outputScale=scale;
    if(regions.air.width>0) {
        if(airCount<static_cast<std::size_t>(p.minRoiPixels)) return stop(QStringLiteral("空气区有效像素不足"));
        air/=airCount;airSq=std::max(0.,airSq/airCount-air*air);
        if(!positive(air)||std::abs(air/scale-1)>p.airConsistencyTolerance||std::sqrt(airSq)/air>p.maxAirVariationRatio)
            return stop(QStringLiteral("空气区被遮挡、不均匀或与空场不一致"));
        outputScale=air;
    }
    const auto &o=regions.object;const int iw=o.width+1;
    const auto ni=static_cast<std::size_t>(iw)*(o.height+1);
    std::vector<double> it(ni,0),ig(ni,0),iv(ni,0);std::vector<int> valid(ni,0);
    for(int y=0;y<o.height;++y) for(int x=0;x<o.width;++x) {
        const auto j=static_cast<std::size_t>(y+o.y)*w+x+o.x;
        const auto k=static_cast<std::size_t>(y+1)*iw+x+1;
        const double den=(r.flat[j]-r.dark[j])*outputScale;
        const bool ok=!r.bad[j]&&den>p.minMeasurableSignal;
        const double g=mean[j]-r.dark[j];const double t=ok?g/den:0;
        it[k]=it[k-1]+it[k-iw]-it[k-iw-1]+t;
        ig[k]=ig[k-1]+ig[k-iw]-ig[k-iw-1]+(ok?g:0);
        iv[k]=iv[k-1]+iv[k-iw]-iv[k-iw-1]+(ok?variance[j]/static_cast<double>(frames.size()-1):0);
        valid[k]=valid[k-1]+valid[k-iw]-valid[k-iw-1]+(ok?1:0);
        if(ok) ++m.validObjectPixels;
    }
    if(m.validObjectPixels<static_cast<std::uint64_t>(p.minRoiPixels)) return stop(QStringLiteral("工件区有效像素不足"));
    auto sum=[iw](const auto &a,int x,int y,int side) {
        const auto tl=static_cast<std::size_t>(y)*iw+x;
        const auto br=static_cast<std::size_t>(y+side)*iw+x+side;
        return a[br]-a[br-side]-a[tl+side]+a[tl];
    };
    m.minTransmission=std::numeric_limits<double>::infinity();m.minSignal=m.minTransmission;m.temporalSnr=m.minTransmission;
    for(int y=0;y+p.localWindow<=o.height;++y) for(int x=0;x+p.localWindow<=o.width;++x) {
        const int n=sum(valid,x,y,p.localWindow);if(n<p.localWindow*p.localWindow*9/10) continue;
        const double signal=sum(ig,x,y,p.localWindow)/n;
        const double transmission=sum(it,x,y,p.localWindow)/n;
        m.minTransmission=std::min(m.minTransmission,transmission);
        if(transmission<p.maxObjectTransmission)m.maxTransmission=std::max(m.maxTransmission,transmission);
        m.minSignal=std::min(m.minSignal,signal);
        const double var=sum(iv,x,y,p.localWindow)/n;
        if(var>0) m.temporalSnr=std::min(m.temporalSnr,signal/std::sqrt(var));
    }
    // Preserve coherent photon-starved patches smaller than the averaging window.
    // Bad pixels remain excluded; the calibrated minimum area rejects isolated outliers.
    std::vector<std::uint8_t> low(static_cast<std::size_t>(o.width)*o.height,0);
    const double critical=p.minTransmission/(1-p.modelRelativeTolerance);
    for(int y=0;y<o.height;++y)for(int x=0;x<o.width;++x){const auto j=static_cast<std::size_t>(y+o.y)*w+x+o.x;
        const double den=(r.flat[j]-r.dark[j])*outputScale;
        if(!r.bad[j]&&den>p.minMeasurableSignal&&(mean[j]-r.dark[j])/den<critical)low[static_cast<std::size_t>(y)*o.width+x]=1;}
    std::vector<std::size_t> queue;
    for(std::size_t seed=0;seed<low.size();++seed)if(low[seed]){
        queue.clear();queue.push_back(seed);low[seed]=0;double t=0,g=0,var=0;
        for(std::size_t head=0;head<queue.size();++head){const auto q=queue[head];const int x=static_cast<int>(q%o.width),y=static_cast<int>(q/o.width);
            const auto j=static_cast<std::size_t>(y+o.y)*w+x+o.x;const double signal=mean[j]-r.dark[j];
            t+=signal/((r.flat[j]-r.dark[j])*outputScale);g+=signal;var+=variance[j]/static_cast<double>(frames.size()-1);
            auto visit=[&](std::size_t next){if(low[next]){low[next]=0;queue.push_back(next);}};
            if(x>0)visit(q-1);if(x+1<o.width)visit(q+1);if(y>0)visit(q-o.width);if(y+1<o.height)visit(q+o.width);
        }
        if(queue.size()>=static_cast<std::size_t>(p.minLowSignalAreaPixels)){
            const double n=static_cast<double>(queue.size());m.minTransmission=std::min(m.minTransmission,t/n);m.minSignal=std::min(m.minSignal,g/n);
            if(var>0)m.temporalSnr=std::min(m.temporalSnr,(g/n)/std::sqrt(var/n));
        }
    }
    if(!finite(m.minTransmission)) return stop(QStringLiteral("缺少有效局部信号测量"));
    m.validStatistics=true;
    if(!finite(m.temporalSnr)){m.temporalSnr=0;return stop(QStringLiteral("时间噪声不可测，本曝光点未确定"));}
    m.measurable=m.minSignal>=p.minMeasurableSignal;
    if(!m.measurable) return stop(QStringLiteral("信号低于可靠测量下限"));
    return quality(m,p);
}
Metrics predictAtCurrent(const Metrics &probe,double current,const Profile &p) {
    auto m=probe;m.measured=false;
    if(!positive(current)||!positive(probe.currentMicroAmp)) {m.measurable=false;return m;}
    const double ratio=current/probe.currentMicroAmp;m.currentMicroAmp=current;
    m.powerW=m.voltageKv*current/1000;m.minSignal*=ratio;m.maxRaw*=ratio;
    // Saturation is always rechecked against the next raw acquisition.
    if(ratio<1) m.saturatedPixels=0;
    return quality(m,p);
}
std::vector<double> legalCurrents(const Profile &p,double kv) {
    std::set<double> vals;
    if(!positive(p.currentStepMicroAmp)||!positive(kv)||!positive(p.maxTargetPowerW))return {};
    for(const auto &n:p.nodes) if(n.kv==kv) {
        const double lo=std::ceil(n.minCurrentMicroAmp/p.currentStepMicroAmp);
        const double hi=std::floor(std::min(n.maxCurrentMicroAmp,p.maxTargetPowerW/kv*1000)/p.currentStepMicroAmp);
        if(!finite(lo)||!finite(hi)||lo<1||lo>9e15||hi>9e15||hi-lo>10000)return {};
        if(lo>hi)continue;
        const auto first=static_cast<long long>(lo),last=static_cast<long long>(hi);
        for(auto i=first;;++i){vals.insert(i*p.currentStepMicroAmp);if(i==last)break;}
    }
    return {vals.begin(),vals.end()};
}
std::vector<double> voltageOrder(const Profile &p,const Request &r) {
    std::set<double> unique;for(const auto &n:p.nodes)
        if((!r.minVoltageKv||n.kv>=*r.minVoltageKv)&&(!r.maxVoltageKv||n.kv<=*r.maxVoltageKv)) unique.insert(n.kv);
    std::vector<double> v(unique.begin(),unique.end());
    // Near seed first, alternating both sides; neither feasibility nor power is assumed monotone.
    std::stable_sort(v.begin(),v.end(),[&](double a,double b){return std::abs(a-r.initialVoltageKv)<std::abs(b-r.initialVoltageKv);});
    if(v.size()>5) {
        // Seed and its two neighbours first, then both range ends for coarse
        // coverage. Remaining calibrated points refine this discrete coverage.
        const auto ordered=v;v.clear();
        auto add=[&](double u){if(std::find(v.begin(),v.end(),u)==v.end())v.push_back(u);};
        add(ordered[0]);add(ordered[1]);add(ordered[2]);add(*unique.begin());add(*unique.rbegin());
        for(double u:ordered)add(u);
    }
    return v;
}
QString profileDigest(const Profile &p) {
    return QString::fromLatin1(QCryptographicHash::hash(QJsonDocument(profileJson(p)).toJson(QJsonDocument::Compact),QCryptographicHash::Sha256).toHex());
}
QJsonObject profileDocument(const Profile &p) {return profileJson(p);}
Result search(const Profile &p,const Request &r,const std::vector<Position> &positions,
    const Measure &measure,const std::function<bool()> &cancelled,
    const std::function<void(int,const QString &)> &progress,const std::vector<Measurement> &seeds) {
    Result out;out.mode=r.mode;out.search=r.search;out.budgetMs=r.budget.count();out.profileId=p.id;out.profileDigest=p.digest;out.simulationOnly=p.simulationOnly;out.positions=positions;
    const auto error=validateProfile(p);
    if(!error.isEmpty()||positions.empty()||!positive(r.initialVoltageKv)||r.budget.count()<=0) {
        out.state=State::Unavailable;out.reason=error.isEmpty()?QStringLiteral("位置、初始值或预算无效"):error;return out;
    }
    const auto volts=voltageOrder(p,r);const auto started=SteadyClock::now();const auto deadline=started+r.budget;
    bool exhausted=true,invalid=false;
    for(std::size_t vi=0;vi<volts.size();++vi) {
        if(cancelled()) {out.state=State::Cancelled;return out;}
        if(SteadyClock::now()>=deadline) {exhausted=false;break;}
        const auto currents=legalCurrents(p,volts[vi]);if(currents.empty()) {invalid=true;continue;}
        std::map<QString,Metrics> probes;
        for(const auto &seed:seeds)if(seed.metrics.measured&&seed.metrics.measurable&&
            std::abs(seed.metrics.voltageKv-volts[vi])<=p.voltageToleranceKv)
            for(const auto &pos:positions)if(pos.id==seed.positionId&&pos.regions.version==seed.regions.version)
                probes[pos.id]=seed.metrics;
        bool stopped=false;
        for(double current:currents) {
            if(cancelled()) {out.state=State::Cancelled;return out;}
            if(SteadyClock::now()>=deadline) {exhausted=false;stopped=true;break;}
            // Once a lower-current feasible point exists at this voltage, all later
            // currents have greater power. Across voltages, continue searching.
            bool passes=true,verified=true;Candidate c;c.voltageKv=volts[vi];c.currentMicroAmp=current;c.powerW=c.voltageKv*current/1000;
            for(const auto &pos:positions) {
                if(SteadyClock::now()>=deadline){exhausted=false;stopped=true;passes=false;break;}
                auto it=probes.find(pos.id);
                // Extrapolated raw peaks/transmission are a quick-search heuristic,
                // never proof that a lower-power point cannot qualify.
                if(r.search==Search::Quick&&it!=probes.end()&&!it->second.saturatedPixels) {
                    const auto predicted=predictAtCurrent(it->second,current,p);
                    if(!predicted.qualityPassed) {if(!predicted.assessmentConclusive)invalid=true;passes=false;break;}
                }
                auto actual=measure(volts[vi],current,pos.id);
                if(!actual) {invalid=true;passes=false;break;}
                if(!probes.contains(pos.id)&&actual->measurable) probes.emplace(pos.id,*actual);
                Measurement rec;rec.positionId=pos.id;rec.actualAngleDeg=pos.actualAngleDeg;rec.regions=pos.regions;rec.metrics=*actual;
                out.measurements.push_back(rec);
                if(!actual->measurable) {invalid=true;passes=false;}
                else if(!actual->qualityPassed) passes=false;
                if(!actual->assessmentConclusive)invalid=true;
                if(!actual->measured)invalid=true; // manual-position predictions are not grid-exclusion evidence
                if(actual->measured&&actual->qualityPassed) c.verifiedPositions.push_back(pos.id);else verified=false;
                if(!passes)break;
            }
            if(stopped) break;
            if(!passes) continue;
            c.verified=verified;
            if(!out.recommended||c.powerW<out.recommended->powerW||
                (c.powerW==out.recommended->powerW&&c.voltageKv<out.recommended->voltageKv)) out.recommended=c;
            if(!out.minimumVoltage||c.voltageKv<out.minimumVoltage->voltageKv) out.minimumVoltage=c;
            break;
        }
        if(stopped) {exhausted=false;break;}
        out.searchedVoltages.push_back(volts[vi]);
        if(progress) progress(static_cast<int>((vi+1)*100/std::max<std::size_t>(1,volts.size())),QStringLiteral("已搜索 %1 kV").arg(volts[vi]));
    }
    const bool complete=r.search==Search::Complete&&exhausted&&!invalid&&!volts.empty();
    out.gridCovered=exhausted&&!volts.empty();out.budgetExhausted=!exhausted;
    out.elapsedMs=std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now()-started).count();
    if(out.recommended) {
        out.state=out.recommended->verified?State::Completed:State::NeedsReview;
        out.powerProof=!out.recommended->verified?Proof::NotEstablished:(complete?Proof::ExhaustiveOnConfiguredGrid:Proof::LowestVerified);
        out.voltageProof=!out.minimumVoltage->verified?Proof::NotEstablished:(complete?Proof::ExhaustiveOnConfiguredGrid:Proof::LowestVerified);
        out.reason=QStringLiteral("结论限于档案模型、配置离散网格和已验证位置；不是连续全域最优证明");
    } else {
        out.state=complete?State::NoSolution:State::Indeterminate;
        out.reason=complete?QStringLiteral("配置离散范围内无满足全部质量约束的组合"):QStringLiteral("预算耗尽、测量无效或证据不足，未确定");
    }
    return out;
}

QJsonObject resultJson(const Result &r) {
    QJsonObject o{{"schemaVersion",1},{"sessionId",r.sessionId},{"profileId",r.profileId},
        {"mode",r.mode==Mode::Automatic?"Automatic":"SemiAutomatic"},
        {"searchStrategy",r.search==Search::Quick?"Quick":"Complete"},{"budgetMs",r.budgetMs},{"elapsedMs",r.elapsedMs},
        {"configuredVoltageGridCovered",r.gridCovered},{"budgetExhausted",r.budgetExhausted},
        {"profileDigest",r.profileDigest},{"simulationOnly",r.simulationOnly},
        {"state",static_cast<int>(r.state)},{"reason",r.reason},{"scope",r.scope},
        {"powerProof",static_cast<int>(r.powerProof)},{"voltageProof",static_cast<int>(r.voltageProof)},
        {"ctQualityEvidence","validated-profile prediction bounds; NOT direct CT defect measurements"},
        {"writtenUtc",QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs)}};
    if(r.recommended) o.insert("recommended",candidateJson(*r.recommended));
    if(r.minimumVoltage) o.insert("minimumEffectiveVoltage",candidateJson(*r.minimumVoltage));
    QJsonArray positions,measurements,voltages;
    QJsonArray runs;for(const auto &v:r.evidenceRuns) runs.append(v);o.insert("evidenceRuns",runs);
    std::set<double> actualAngles;
    for(const auto &p:r.positions) {
        if(p.actualAngleDeg)actualAngles.insert(*p.actualAngleDeg);
        QJsonObject v{{"id",p.id},{"regions",regionsJson(p.regions)},{"userDeclared",p.userDeclared},{"verified",p.verified}};
        if(p.actualAngleDeg) v.insert("actualAngleDeg",*p.actualAngleDeg);else v.insert("actualAngleDeg",QJsonValue());
        positions.append(v);
    }
    QJsonArray gaps;std::optional<double> previousAngle;
    for(double angle:actualAngles){if(previousAngle)gaps.append(angle-*previousAngle);previousAngle=angle;}
    o.insert("actualMeasuredAngleCount",static_cast<int>(actualAngles.size()));o.insert("actualAngleGapsDeg",gaps);
    for(const auto &m:r.measurements) {
        QJsonObject v{{"positionId",m.positionId},{"parameterGeneration",QString::number(m.parameterGeneration)},
            {"purpose",m.purpose},
            {"detectorContextRevision",QString::number(m.detectorContextRevision)},
            {"rawRunId",m.rawRunId},{"firstSampleSequence",QString::number(m.firstSampleSequence)},{"frameCount",m.frameCount},
            {"regions",regionsJson(m.regions)},{"metrics",metricsJson(m.metrics)}};
        if(m.actualAngleDeg) v.insert("actualAngleDeg",*m.actualAngleDeg);measurements.append(v);
    }
    for(double v:r.searchedVoltages) voltages.append(v);
    o.insert("positions",positions);o.insert("measurements",measurements);o.insert("searchedVoltagesKv",voltages);return o;
}

bool buildProfile(const QString &manifestPath,const QString &outputPath,QString *e) {
    // Metadata uses the same strict profile schema. CT statistics are exported from
    // the approved reconstruction tool; fitting is independent of runtime images.
    Profile p;if(!loadProfile(manifestPath,&p,e)) return false;
    if(!p.simulationOnly)for(const auto &n:p.nodes){Reference ref;if(!loadReference(n.referenceFile,n.referenceCurrentMicroAmp,n.referenceSha256,&ref,e))return false;}
    QFile f(manifestPath);if(!f.open(QIODevice::ReadOnly)) return fail(e,f.errorString());
    const auto manifest=f.readAll();const auto doc=QJsonDocument::fromJson(manifest).object();
    const auto groups=doc.value("calibrationGroups").toArray();
    if(groups.size()!=static_cast<qsizetype>(p.nodes.size())) return fail(e,QStringLiteral("每个节点必须提供独立拟合和验证样本"));
    for(qsizetype index=0;index<groups.size();++index) {
        auto &n=p.nodes[static_cast<std::size_t>(index)];const auto g=groups[index].toObject();
        const auto fit=g.value("fit").toArray(),validation=g.value("validation").toArray();
        if(fit.size()<3||validation.size()<2) return fail(e,QStringLiteral("每节点至少3个拟合电流和2个独立验证样本"));
        double a[3][4]{};std::set<double> currents;
        double sampledMin=std::numeric_limits<double>::infinity(),sampledMax=0;
        auto stats=[&](const QJsonObject &s,double *i,double *v)->bool {
            *i=s.value("currentMicroAmp").toDouble(-1);const double sd=s.value("ctNoiseStd").toDouble(-1);
            if(!positive(*i)||!positive(sd)||*i<n.minCurrentMicroAmp||*i>n.maxCurrentMicroAmp) return false;
            *v=sd*sd;
            sampledMin=std::min(sampledMin,*i);sampledMax=std::max(sampledMax,*i);
            for(const char *key:{"meanAttenuation","contrastDelta","contrastRatio","resolutionUm","focalSpotUm"})
                if(!positive(s.value(key).toDouble(-1))) return false;
            n.meanAttenuationLower=std::min(n.meanAttenuationLower,s.value("meanAttenuation").toDouble());
            n.contrastDeltaLower=std::min(n.contrastDeltaLower,s.value("contrastDelta").toDouble());
            n.contrastRatioLower=std::min(n.contrastRatioLower,s.value("contrastRatio").toDouble());
            n.resolutionUmUpper=std::max(n.resolutionUmUpper,s.value("resolutionUm").toDouble());
            n.focalSpotUmUpper=std::max(n.focalSpotUmUpper,s.value("focalSpotUm").toDouble());return true;
        };
        for(const auto &v:fit) {
            double i=0,var=0;if(!stats(v.toObject(),&i,&var)||!currents.insert(i).second) return fail(e,QStringLiteral("拟合样本无效或电流重复"));
            const double x[3]={1/i,1/(i*i),1};
            for(int row=0;row<3;++row) {for(int col=0;col<3;++col) a[row][col]+=x[row]*x[col];a[row][3]+=x[row]*var;}
        }
        for(int k=0;k<3;++k) {
            int pivot=k;for(int j=k+1;j<3;++j) if(std::abs(a[j][k])>std::abs(a[pivot][k])) pivot=j;
            if(std::abs(a[pivot][k])<1e-20) return fail(e,QStringLiteral("噪声拟合矩阵奇异"));
            for(int col=k;col<4;++col) std::swap(a[k][col],a[pivot][col]);
            const double d=a[k][k];for(int col=k;col<4;++col) a[k][col]/=d;
            for(int row=0;row<3;++row) if(row!=k) {const double z=a[row][k];for(int col=k;col<4;++col) a[row][col]-=z*a[k][col];}
        }
        n.noiseA=a[0][3];n.noiseB=a[1][3];n.noiseFloor=a[2][3];
        if(n.noiseA<0||n.noiseB<0||n.noiseFloor<0) return fail(e,QStringLiteral("拟合得到非物理噪声系数，请增加标定数据"));
        for(const auto &v:validation) {
            double i=0,var=0;if(!stats(v.toObject(),&i,&var)||currents.contains(i)) return fail(e,QStringLiteral("验证样本无效，或与拟合电流不独立"));
            const double predicted=n.noiseA/i+n.noiseB/(i*i)+n.noiseFloor;
            if(!positive(predicted)||var>predicted*n.varianceFactor) return fail(e,QStringLiteral("独立验证超出档案保守噪声界，禁止发布"));
        }
        if(n.minCurrentMicroAmp<sampledMin||n.maxCurrentMicroAmp>sampledMax)
            return fail(e,QStringLiteral("声明电流范围超出标定采样范围，不能外推焦点与分辨率合格结论"));
    }
    // Build only in the same directory: reference names remain sibling-bound.
    if(QFileInfo(manifestPath).absolutePath()!=QFileInfo(outputPath).absolutePath())
        return fail(e,QStringLiteral("输出应与标定清单同目录，防止参考路径失效"));
    for(auto &n:p.nodes) n.referenceFile=QFileInfo(n.referenceFile).fileName();
    p.validationEvidence=QStringLiteral("independent-CT-calibration SHA256:")+QString::fromLatin1(QCryptographicHash::hash(manifest,QCryptographicHash::Sha256).toHex());
    return saveProfile(outputPath,p,e);
}
} // namespace ct::acq::aeos
