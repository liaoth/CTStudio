#include "CalibrationCatalog.h"

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>

#include <cmath>
#include <map>
#include <mutex>
#include <set>

namespace ct::acq {
namespace {

std::size_t pairIdx(PairId p) noexcept {
    switch (p) {
    case PairId::P600_AREA: return 0;
    case PairId::P600_LINE: return 1;
    case PairId::P300_AREA: return 2;
    case PairId::P300_LINE: return 3;
    }
    return 0;
}

bool parsePairId(const QString &s, PairId *out) {
    if (s == QStringLiteral("P600_AREA")) { *out = PairId::P600_AREA; return true; }
    if (s == QStringLiteral("P600_LINE")) { *out = PairId::P600_LINE; return true; }
    if (s == QStringLiteral("P300_AREA")) { *out = PairId::P300_AREA; return true; }
    if (s == QStringLiteral("P300_LINE")) { *out = PairId::P300_LINE; return true; }
    return false;
}

} // namespace

struct CalibrationCatalog::Impl {
    mutable std::mutex mutex;
    std::array<PairProfile, 4> profiles{};
    std::map<std::pair<PairId, std::string>, GeometryConfig> geometries;
    std::map<std::pair<PairId, std::string>, CalibrationRecord> calibrations;
    std::set<std::pair<PairId, std::string>> syntheticCalibrations;
    std::filesystem::path persistencePath;
    std::map<QString, aeos::Profile> autoExposureProfiles;
};

CalibrationCatalog::CalibrationCatalog()
    : impl_(std::make_unique<Impl>()) {
    initializeSimulationDefaults();
}

CalibrationCatalog::~CalibrationCatalog() = default;

void CalibrationCatalog::initializeSimulationDefaults(
    const std::string &s600Serial,
    const std::string &s300Serial,
    const std::string &d4343Serial,
    const std::string &dlineSerial) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->geometries.clear();
    impl_->calibrations.clear();
    impl_->syntheticCalibrations.clear();
    impl_->autoExposureProfiles.clear();

    auto setup = [&](PairId pair, const std::string &srcSn,
                     const std::string &detSn, double kv, double ua,
                     FocalSpot focus, int filter, double colMm, double sod,
                     double sdd, double pitch, double rateHz) {
        PairProfile prof;
        prof.pair = pair;
        prof.profileVersion = std::string(toString(pair)) + "-prof-v1";
        prof.expectedSourceSerial = srcSn;
        prof.expectedDetectorSerial = detSn;
        prof.defaultKv = kv;
        prof.defaultMicroAmp = ua;
        prof.focalSpot = focus;
        prof.filterSlot = filter;
        prof.collimatorHorizMm = colMm;
        prof.collimatorVertMm = colMm;
        prof.detectorModeId = 0;
        prof.defaultRateHz = rateHz;
        prof.geometryVersion = std::string(toString(pair)) + "-geom-v1";
        prof.calibrationVersion = std::string(toString(pair)) + "-cal-v1";
        impl_->profiles[pairIdx(pair)] = prof;

        GeometryConfig geom;
        geom.version = prof.geometryVersion;
        geom.pair = pair;
        geom.sodMm = sod;
        geom.sddMm = sdd;
        geom.pixelPitchHorizMm = pitch;
        geom.pixelPitchVertMm = pitch;
        geom.calibratedAndVerified = true;
        impl_->geometries[{pair, geom.version}] = geom;

        CalibrationRecord cal;
        cal.version = prof.calibrationVersion;
        cal.pair = pair;
        cal.sourceSerial = srcSn;
        cal.detectorSerial = detSn;
        cal.detectorModeId = 0;
        cal.focalSpot = focus;
        cal.filterSlot = filter;
        cal.collimatorHorizMm = colMm;
        cal.collimatorVertMm = colMm;
        cal.referenceKv = kv;
        cal.kvTolerance = 500.0;
        cal.hasDarkReference = true;
        cal.hasFlatReference = true;
        cal.valid = true;
        cal.createdAt = SystemClock::now();
        impl_->calibrations[{pair, cal.version}] = cal;
        impl_->syntheticCalibrations.insert({pair, cal.version});
    };

    setup(PairId::P600_AREA, s600Serial, d4343Serial, 350.0, 1000.0,
          FocalSpot::Large, 0, 100.0, 350.0, 1100.0, 0.150, 10.0);
    setup(PairId::P600_LINE, s600Serial, dlineSerial, 420.0, 1500.0,
          FocalSpot::Large, 0, 100.0, 350.0, 1100.0, 0.200, 200.0);
    setup(PairId::P300_AREA, s300Serial, d4343Serial, 120.0, 150.0,
          FocalSpot::Small, 1, 100.0, 200.0, 800.0, 0.150, 10.0);
    setup(PairId::P300_LINE, s300Serial, dlineSerial, 160.0, 200.0,
          FocalSpot::Small, 1, 100.0, 200.0, 800.0, 0.200, 200.0);
    auto demo=aeos::simulationProfile(impl_->profiles[pairIdx(PairId::P300_AREA)]);
    impl_->autoExposureProfiles[demo.id]=std::move(demo);
}

void CalibrationCatalog::updateExpectedSourceSerial(SourceId source,
                                                    const std::string &serial) {
    if (serial.empty()) return;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    for (auto &prof : impl_->profiles) {
        if (pairSource(prof.pair) != source) continue;
        prof.expectedSourceSerial = serial;
        const auto key = std::make_pair(prof.pair, prof.calibrationVersion);
        if (impl_->syntheticCalibrations.count(key) > 0) {
            auto it = impl_->calibrations.find(key);
            if (it != impl_->calibrations.end()) {
                it->second.sourceSerial = serial;
            }
        }
        for (auto &[id, ap] : impl_->autoExposureProfiles) {
            (void)id;
            if (ap.simulationOnly && ap.pair == prof.pair) {
                ap.sourceSerial = QString::fromStdString(serial);
                ap.digest = aeos::profileDigest(ap);
            }
        }
    }
}

void CalibrationCatalog::updateExpectedDetectorSerial(DetectorId detector,
                                                      const std::string &serial) {
    if (serial.empty()) return;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    for (auto &prof : impl_->profiles) {
        if (pairDetector(prof.pair) != detector) continue;
        prof.expectedDetectorSerial = serial;
        const auto key = std::make_pair(prof.pair, prof.calibrationVersion);
        if (impl_->syntheticCalibrations.count(key) > 0) {
            auto it = impl_->calibrations.find(key);
            if (it != impl_->calibrations.end()) {
                it->second.detectorSerial = serial;
            }
        }
        for (auto &[id, ap] : impl_->autoExposureProfiles) {
            (void)id;
            if (ap.simulationOnly && ap.pair == prof.pair) {
                ap.detectorSerial = QString::fromStdString(serial);
                ap.digest = aeos::profileDigest(ap);
            }
        }
    }
}

void CalibrationCatalog::updateCalibrationFilterBinding(
    PairId pair, int filterSlot, std::optional<int> detectorModeId) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto &prof = impl_->profiles[pairIdx(pair)];
    if (filterSlot > 0) {
        prof.filterSlot = filterSlot;
    }
    const auto calKey = std::make_pair(pair, prof.calibrationVersion);
    auto it = impl_->calibrations.find(calKey);
    if (it != impl_->calibrations.end()) {
        if (filterSlot > 0) {
            it->second.filterSlot = filterSlot;
        }
        if (detectorModeId.has_value()) {
            it->second.detectorModeId = *detectorModeId;
        }
    }
}

void CalibrationCatalog::recordDetectorCalibrationResult(
    PairId pair,
    const std::string &sourceSerial,
    const std::string &detectorSerial,
    int detectorModeId,
    int filterSlot,
    bool gainCalibration,
    double referenceKv) {
    std::filesystem::path savePath;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        auto &prof = impl_->profiles[pairIdx(pair)];
        if (filterSlot > 0 && pairSource(pair) == SourceId::S300) {
            prof.filterSlot = filterSlot;
        }
        const auto calKey = std::make_pair(pair, prof.calibrationVersion);
        auto &cal = impl_->calibrations[calKey];
        const bool wasSynthetic = impl_->syntheticCalibrations.count(calKey) > 0;
        cal.pair = pair;
        cal.version = prof.calibrationVersion;
        if (!sourceSerial.empty()) cal.sourceSerial = sourceSerial;
        if (!detectorSerial.empty()) cal.detectorSerial = detectorSerial;
        cal.detectorModeId = detectorModeId;
        if (filterSlot > 0) cal.filterSlot = filterSlot;
        cal.focalSpot = prof.focalSpot;
        cal.collimatorHorizMm = prof.collimatorHorizMm;
        cal.collimatorVertMm = prof.collimatorVertMm;
        if (referenceKv > 0.0) cal.referenceKv = referenceKv;
        if (cal.kvTolerance <= 0.0) cal.kvTolerance = 500.0;
        cal.createdAt = SystemClock::now();
        if (gainCalibration) {
            cal.hasDarkReference = true;
            cal.hasFlatReference = true;
            cal.valid = true;
            impl_->syntheticCalibrations.erase(calKey);
        } else {
            cal.hasDarkReference = true;
            if (wasSynthetic) {
                cal.hasFlatReference = false;
                cal.valid = false;
                impl_->syntheticCalibrations.erase(calKey);
            }
        }
        savePath = impl_->persistencePath;
    }
    if (!savePath.empty()) {
        (void)saveToFile(savePath);
    }
}

bool CalibrationCatalog::isCalibrationSynthetic(PairId pair,
                                                const std::string &version) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->syntheticCalibrations.count({pair, version}) > 0;
}

void CalibrationCatalog::setPersistencePath(std::filesystem::path path) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->persistencePath = std::move(path);
}

std::vector<aeos::Profile> CalibrationCatalog::autoExposureProfiles(PairId pair) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::vector<aeos::Profile> out;
    for(const auto &[id,p]:impl_->autoExposureProfiles) { (void)id;if(p.pair==pair) out.push_back(p); }
    return out;
}
std::optional<aeos::Profile> CalibrationCatalog::autoExposureProfile(const QString &id) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto it=impl_->autoExposureProfiles.find(id);
    return it==impl_->autoExposureProfiles.end()?std::nullopt:std::make_optional(it->second);
}
CommandResult CalibrationCatalog::setAutoExposureProfile(aeos::Profile profile) {
    const auto err=aeos::validateProfile(profile);
    if(!err.isEmpty()) return CommandResult::rejected(
        ErrorInfo::make(ErrorCategory::InvalidArgument,"AEOS","profile",err.isEmpty()?"缺少档案摘要":err.toStdString()));
    profile.digest=aeos::profileDigest(profile);
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->autoExposureProfiles[profile.id]=std::move(profile);return CommandResult::success();
}
CommandResult CalibrationCatalog::importAutoExposureProfile(const QString &path,QString *outId) {
    aeos::Profile p;QString err;
    if(!aeos::loadProfile(path,&p,&err)) return CommandResult::rejected(
        ErrorInfo::make(ErrorCategory::InvalidArgument,"AEOS","importProfile",err.toStdString()));
    const auto id=p.id;auto result=setAutoExposureProfile(std::move(p));
    if(result.ok()&&outId) *outId=id;return result;
}

PairProfile CalibrationCatalog::pairProfile(PairId pair) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->profiles[pairIdx(pair)];
}

void CalibrationCatalog::setPairProfile(const PairProfile &profile) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->profiles[pairIdx(profile.pair)] = profile;
}

std::optional<GeometryConfig> CalibrationCatalog::geometry(
    PairId pair, const std::string &version) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto it = impl_->geometries.find({pair, version});
    return it == impl_->geometries.end() ? std::nullopt
                                         : std::make_optional(it->second);
}

void CalibrationCatalog::upsertGeometry(const GeometryConfig &geom) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->geometries[{geom.pair, geom.version}] = geom;
}

std::optional<CalibrationRecord> CalibrationCatalog::calibration(
    PairId pair, const std::string &version) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto it = impl_->calibrations.find({pair, version});
    return it == impl_->calibrations.end() ? std::nullopt
                                           : std::make_optional(it->second);
}

void CalibrationCatalog::upsertCalibration(const CalibrationRecord &cal) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto key = std::make_pair(cal.pair, cal.version);
    impl_->calibrations[key] = cal;
    impl_->syntheticCalibrations.erase(key);
}

ErrorInfo CalibrationCatalog::verifyCompatibility(
    PairId pair,
    const std::string &actualSourceSerial,
    const std::string &actualDetectorSerial,
    int detectorModeId,
    FocalSpot actualFocus,
    int actualFilterSlot,
    double actualCollimatorHorizMm,
    double actualCollimatorVertMm,
    double targetKv,
    bool requireRealCalibration) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto &prof = impl_->profiles[pairIdx(pair)];

    if (requireRealCalibration &&
        impl_->syntheticCalibrations.count({pair, prof.calibrationVersion}) > 0) {
        return ErrorInfo::make(
            ErrorCategory::NotReady, toString(pair), "SyntheticCalibrationBlocked",
            "实机模式禁止沿用模拟合成校准记录，请先在探测器面板完成真实暗场+增益校正（A1）");
    }

    if (!prof.expectedSourceSerial.empty() &&
        (actualSourceSerial.empty() || prof.expectedSourceSerial != actualSourceSerial)) {
        return ErrorInfo::make(
            ErrorCategory::NotReady, toString(pairSource(pair)), "IdentityMatch",
            actualSourceSerial.empty()
                ? "源物理序列号为空或未确认，禁止沿用旧设备校准（P1-09）"
                : "源物理序列号与当前组合部署配置不符，禁止沿用旧设备校准（T01/T06）");
    }
    if (!prof.expectedDetectorSerial.empty() &&
        (actualDetectorSerial.empty() || prof.expectedDetectorSerial != actualDetectorSerial)) {
        return ErrorInfo::make(
            ErrorCategory::NotReady, toString(pairDetector(pair)), "IdentityMatch",
            actualDetectorSerial.empty()
                ? "探测器物理标识为空或未确认，禁止沿用旧设备校准（P1-09）"
                : "探测器物理标识与当前组合部署配置不符，必须重新核对校准（T01/T20）");
    }

    const auto geomIt = impl_->geometries.find({pair, prof.geometryVersion});
    if (geomIt == impl_->geometries.end() || !geomIt->second.calibratedAndVerified) {
        return ErrorInfo::make(
            ErrorCategory::NotReady, toString(pair), "GeometryCheck",
            "当前组合缺少有效几何标定配置（H15）");
    }

    const auto calIt = impl_->calibrations.find({pair, prof.calibrationVersion});
    if (calIt == impl_->calibrations.end() || !calIt->second.valid ||
        !calIt->second.hasDarkReference || !calIt->second.hasFlatReference) {
        return ErrorInfo::make(
            ErrorCategory::NotReady, toString(pair), "CalibrationCheck",
            "当前组合暗场/空场参考校准缺失或已失效（T20）");
    }
    const auto &cal = calIt->second;
    if ((!cal.sourceSerial.empty() &&
         (actualSourceSerial.empty() || cal.sourceSerial != actualSourceSerial)) ||
        (!cal.detectorSerial.empty() &&
         (actualDetectorSerial.empty() || cal.detectorSerial != actualDetectorSerial))) {
        return ErrorInfo::make(
            ErrorCategory::NotReady, toString(pair), "CalibrationDeviceBinding",
            "当前校准记录绑定的源/探测器序列号为空或与在线硬件标识不一致（T01/T20）");
    }
    if (cal.detectorModeId != detectorModeId) {
        return ErrorInfo::make(
            ErrorCategory::NotReady, toString(pairDetector(pair)), "CalibrationMode",
            "探测器工作模式与绑定校准记录不匹配（T20）");
    }
    if (pairSource(pair) == SourceId::S600) {
        if (cal.focalSpot != actualFocus) {
            return ErrorInfo::make(
                ErrorCategory::NotReady, "S600", "FocusCompatibility",
                "S600 大小焦点变更后当前校准不适用，请切换对应焦点校准版本（T07）");
        }
        if (std::abs(cal.collimatorHorizMm - actualCollimatorHorizMm) > 1e-3 ||
            std::abs(cal.collimatorVertMm - actualCollimatorVertMm) > 1e-3) {
            return ErrorInfo::make(
                ErrorCategory::NotReady, "COL600", "ApertureCompatibility",
                "COL600 准直钨门开口变更后与当前参考校准不匹配（T07）");
        }
    } else {
        // S300 filter wheel slot changes (including between-slots) are reported as
        // non-blocking warnings in AcquisitionService::validateRecipe rather than
        // hard-blocking scans; completed detector calibrations automatically re-bind filterSlot.
        (void)actualFilterSlot;
    }
    if (std::abs(targetKv - cal.referenceKv) > cal.kvTolerance) {
        return ErrorInfo::make(
            ErrorCategory::NotReady, toString(pairSource(pair)), "KvCompatibility",
            "请求管电压偏离校准适用电压容差范围（T20）");
    }
    return ErrorInfo::none();
}

ErrorInfo CalibrationCatalog::saveToFile(const std::filesystem::path &path) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    QJsonObject root;
    root.insert(QStringLiteral("formatVersion"), 1);

    QJsonArray pairsArr;
    for (const auto p : kAllPairs) {
        const auto &prof = impl_->profiles[pairIdx(p)];
        QJsonObject o;
        o.insert(QStringLiteral("pair"), QString::fromLatin1(toString(p)));
        o.insert(QStringLiteral("profileVersion"), QString::fromStdString(prof.profileVersion));
        o.insert(QStringLiteral("expectedSourceSerial"), QString::fromStdString(prof.expectedSourceSerial));
        o.insert(QStringLiteral("expectedDetectorSerial"), QString::fromStdString(prof.expectedDetectorSerial));
        o.insert(QStringLiteral("defaultKv"), prof.defaultKv);
        o.insert(QStringLiteral("defaultMicroAmp"), prof.defaultMicroAmp);
        o.insert(QStringLiteral("focalSpot"), QString::fromLatin1(toString(prof.focalSpot)));
        o.insert(QStringLiteral("filterSlot"), prof.filterSlot);
        o.insert(QStringLiteral("collimatorHorizMm"), prof.collimatorHorizMm);
        o.insert(QStringLiteral("collimatorVertMm"), prof.collimatorVertMm);
        o.insert(QStringLiteral("detectorModeId"), prof.detectorModeId);
        o.insert(QStringLiteral("defaultRateHz"), prof.defaultRateHz);
        o.insert(QStringLiteral("geometryVersion"), QString::fromStdString(prof.geometryVersion));
        o.insert(QStringLiteral("calibrationVersion"), QString::fromStdString(prof.calibrationVersion));
        pairsArr.append(o);
    }
    root.insert(QStringLiteral("pairProfiles"), pairsArr);

    QSaveFile file(QString::fromStdWString(path.wstring()));
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text) ||
        file.write(QJsonDocument(root).toJson(QJsonDocument::Indented)) < 0 ||
        !file.commit()) {
        return ErrorInfo::make(ErrorCategory::Storage, "CalibrationCatalog",
                               "saveToFile", file.errorString().toStdString());
    }
    return ErrorInfo::none();
}

ErrorInfo CalibrationCatalog::loadFromFile(const std::filesystem::path &path) {
    QFile file(QString::fromStdWString(path.wstring()));
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return ErrorInfo::make(ErrorCategory::Storage, "CalibrationCatalog",
                               "loadFromFile", "无法打开配置文件");
    }
    QJsonParseError parseErr{};
    const auto doc = QJsonDocument::fromJson(file.readAll(), &parseErr);
    if (parseErr.error != QJsonParseError::NoError || !doc.isObject()) {
        // Section 10.1 / T22: Corrupted file must NOT overwrite active config!
        return ErrorInfo::make(ErrorCategory::Protocol, "CalibrationCatalog",
                               "loadFromFile",
                               "配置文件 JSON 损坏，已保留原配置并拒绝启用（T22）");
    }
    const auto root = doc.object();
    const int ver = root.value(QStringLiteral("formatVersion")).toInt(-1);
    if (ver != 1) {
        return ErrorInfo::make(ErrorCategory::CapabilityUnsupported,
                               "CalibrationCatalog", "loadFromFile",
                               "未知配置文件 formatVersion，拒绝用于真实控制（T22）");
    }
    const auto arr = root.value(QStringLiteral("pairProfiles")).toArray();
    if (arr.isEmpty()) {
        return ErrorInfo::make(ErrorCategory::Protocol, "CalibrationCatalog",
                               "loadFromFile", "缺少 pairProfiles 定义");
    }

    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto staged = impl_->profiles;
    auto readStringOrKeep = [](const QJsonObject &o, const QString &key, std::string &target) {
        if (o.contains(key) && o.value(key).isString()) {
            target = o.value(key).toString().toStdString();
        }
    };
    for (const auto &v : arr) {
        if (!v.isObject()) {
            return ErrorInfo::make(ErrorCategory::Protocol, "CalibrationCatalog",
                                   "loadFromFile", "pairProfiles 包含非对象条目");
        }
        const auto o = v.toObject();
        PairId pid{};
        if (!parsePairId(o.value(QStringLiteral("pair")).toString(), &pid)) {
            return ErrorInfo::make(ErrorCategory::Protocol, "CalibrationCatalog",
                                   "loadFromFile", "包含未知组合 ID");
        }
        auto &prof = staged[pairIdx(pid)];
        readStringOrKeep(o, QStringLiteral("profileVersion"), prof.profileVersion);
        readStringOrKeep(o, QStringLiteral("expectedSourceSerial"), prof.expectedSourceSerial);
        readStringOrKeep(o, QStringLiteral("expectedDetectorSerial"), prof.expectedDetectorSerial);
        prof.defaultKv = o.value(QStringLiteral("defaultKv")).toDouble(prof.defaultKv);
        prof.defaultMicroAmp = o.value(QStringLiteral("defaultMicroAmp")).toDouble(prof.defaultMicroAmp);
        if (o.contains(QStringLiteral("focalSpot")) && o.value(QStringLiteral("focalSpot")).isString()) {
            prof.focalSpot = o.value(QStringLiteral("focalSpot")).toString() == QStringLiteral("Large")
                                 ? FocalSpot::Large
                                 : FocalSpot::Small;
        }
        prof.filterSlot = o.value(QStringLiteral("filterSlot")).toInt(prof.filterSlot);
        prof.collimatorHorizMm = o.value(QStringLiteral("collimatorHorizMm")).toDouble(prof.collimatorHorizMm);
        prof.collimatorVertMm = o.value(QStringLiteral("collimatorVertMm")).toDouble(prof.collimatorVertMm);
        prof.detectorModeId = o.value(QStringLiteral("detectorModeId")).toInt(prof.detectorModeId);
        prof.defaultRateHz = o.value(QStringLiteral("defaultRateHz")).toDouble(prof.defaultRateHz);
        readStringOrKeep(o, QStringLiteral("geometryVersion"), prof.geometryVersion);
        readStringOrKeep(o, QStringLiteral("calibrationVersion"), prof.calibrationVersion);
    }
    impl_->profiles = std::move(staged);
    for (const auto &prof : impl_->profiles) {
        const auto key = std::make_pair(prof.pair, prof.calibrationVersion);
        if (impl_->syntheticCalibrations.count(key) > 0) {
            auto it = impl_->calibrations.find(key);
            if (it != impl_->calibrations.end()) {
                it->second.sourceSerial = prof.expectedSourceSerial;
                it->second.detectorSerial = prof.expectedDetectorSerial;
            }
        }
        for (auto &[id, ap] : impl_->autoExposureProfiles) {
            (void)id;
            if (ap.simulationOnly && ap.pair == prof.pair) {
                ap.sourceSerial = QString::fromStdString(prof.expectedSourceSerial);
                ap.detectorSerial = QString::fromStdString(prof.expectedDetectorSerial);
                ap.digest = aeos::profileDigest(ap);
            }
        }
    }
    return ErrorInfo::none();
}

} // namespace ct::acq
