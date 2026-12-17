#include "AcquisitionRuntime.h"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QStandardPaths>
#include <cmath>

namespace ct::acq {

CommandResult loadHardwareConfigFile(const std::filesystem::path &path,
                                     RuntimeOptions &outOptions) {
    QFile file(QString::fromStdWString(path.wstring()));
    if (!file.open(QIODevice::ReadOnly)) {
        return CommandResult::failed(ErrorInfo::make(
            ErrorCategory::Storage, "HardwareConfig", "loadHardwareConfigFile",
            "无法打开硬件部署配置文件：" +
                QString::fromStdWString(path.wstring()).toStdString()));
    }
    const QByteArray data = file.readAll();
    file.close();

    QJsonParseError parseErr{};
    const QJsonDocument doc = QJsonDocument::fromJson(data, &parseErr);
    if (parseErr.error != QJsonParseError::NoError || !doc.isObject()) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::InvalidArgument, "HardwareConfig", "loadHardwareConfigFile",
            "硬件部署配置 JSON 格式无效：" + parseErr.errorString().toStdString()));
    }

    const QJsonObject root = doc.object();
    if (!root.contains(QStringLiteral("formatVersion")) ||
        !root.value(QStringLiteral("formatVersion")).isDouble() ||
        root.value(QStringLiteral("formatVersion")).toInt(-1) != 1) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::InvalidArgument, "HardwareConfig", "loadHardwareConfigFile",
            "硬件部署配置缺少或不支持的 formatVersion（仅支持版本 1）"));
    }

    RuntimeOptions staged = outOptions;

    if (root.contains(QStringLiteral("useRealHardware"))) {
        const auto v = root.value(QStringLiteral("useRealHardware"));
        if (!v.isBool()) {
            return CommandResult::rejected(ErrorInfo::make(
                ErrorCategory::InvalidArgument, "HardwareConfig", "useRealHardware",
                "useRealHardware 必须为布尔值"));
        }
        staged.useRealHardware = v.toBool();
    }

    auto readOptionalPath = [](const QJsonObject &obj, const QString &key,
                               std::filesystem::path &target) -> bool {
        if (!obj.contains(key)) return true;
        const auto v = obj.value(key);
        if (!v.isString()) return false;
        const QString s = v.toString().trimmed();
        if (!s.isEmpty()) {
            target = std::filesystem::path(s.toStdWString());
        }
        return true;
    };

    if (root.contains(QStringLiteral("s300"))) {
        const auto s300Val = root.value(QStringLiteral("s300"));
        if (!s300Val.isObject()) {
            return CommandResult::rejected(ErrorInfo::make(
                ErrorCategory::InvalidArgument, "HardwareConfig", "s300",
                "s300 配置节点必须为 JSON 对象"));
        }
        const QJsonObject s300 = s300Val.toObject();
        if (s300.contains(QStringLiteral("useRealCom"))) {
            const auto v = s300.value(QStringLiteral("useRealCom"));
            if (!v.isBool()) {
                return CommandResult::rejected(ErrorInfo::make(
                    ErrorCategory::InvalidArgument, "HardwareConfig", "s300.useRealCom",
                    "s300.useRealCom 必须为布尔值"));
            }
            staged.s300UseRealCom = v.toBool();
        }
        if (s300.contains(QStringLiteral("comProgId"))) {
            const auto v = s300.value(QStringLiteral("comProgId"));
            if (!v.isString() || v.toString().trimmed().isEmpty()) {
                return CommandResult::rejected(ErrorInfo::make(
                    ErrorCategory::InvalidArgument, "HardwareConfig", "s300.comProgId",
                    "s300.comProgId 必须为非空字符串"));
            }
            staged.s300Options.comProgId = v.toString().trimmed().toStdString();
        }
        if (s300.contains(QStringLiteral("plcIpAddress"))) {
            const auto v = s300.value(QStringLiteral("plcIpAddress"));
            if (!v.isString()) {
                return CommandResult::rejected(ErrorInfo::make(
                    ErrorCategory::InvalidArgument, "HardwareConfig", "s300.plcIpAddress",
                    "s300.plcIpAddress 必须为字符串"));
            }
            staged.s300Options.plcIpAddress = v.toString().trimmed().toStdString();
        }
        if (s300.contains(QStringLiteral("expectedSerial"))) {
            const auto v = s300.value(QStringLiteral("expectedSerial"));
            if (!v.isString()) {
                return CommandResult::rejected(ErrorInfo::make(
                    ErrorCategory::InvalidArgument, "HardwareConfig", "s300.expectedSerial",
                    "s300.expectedSerial 必须为字符串"));
            }
            staged.s300Options.expectedSerial = v.toString().trimmed().toStdString();
        }
        if (!readOptionalPath(s300, QStringLiteral("defaultDataPath"),
                              staged.s300Options.defaultDataPath) ||
            !readOptionalPath(s300, QStringLiteral("appDataPath"),
                              staged.s300Options.appDataPath) ||
            !readOptionalPath(s300, QStringLiteral("userDataPath"),
                              staged.s300Options.userDataPath) ||
            !readOptionalPath(s300, QStringLiteral("inprocServerDll"),
                              staged.s300Options.inprocServerDll)) {
            return CommandResult::rejected(ErrorInfo::make(
                ErrorCategory::InvalidArgument, "HardwareConfig", "s300",
                "s300 路径字段必须为字符串"));
        }
        if (s300.contains(QStringLiteral("keepDefaultLogging"))) {
            const auto v = s300.value(QStringLiteral("keepDefaultLogging"));
            if (!v.isBool()) {
                return CommandResult::rejected(ErrorInfo::make(
                    ErrorCategory::InvalidArgument, "HardwareConfig", "s300.keepDefaultLogging",
                    "s300.keepDefaultLogging 必须为布尔值"));
            }
            staged.s300Options.keepDefaultLogging = v.toBool();
        }
        if (s300.contains(QStringLiteral("allowTubeInterlockWithoutSafetyIo"))) {
            const auto v = s300.value(QStringLiteral("allowTubeInterlockWithoutSafetyIo"));
            if (!v.isBool()) {
                return CommandResult::rejected(ErrorInfo::make(
                    ErrorCategory::InvalidArgument, "HardwareConfig",
                    "s300.allowTubeInterlockWithoutSafetyIo",
                    "s300.allowTubeInterlockWithoutSafetyIo 必须为布尔值"));
            }
            staged.s300Options.allowTubeInterlockWithoutSafetyIo = v.toBool();
        }
        auto readPositiveDouble = [&](const QString &key, double &target) -> bool {
            if (!s300.contains(key)) return true;
            const auto v = s300.value(key);
            if (!v.isDouble() || v.toDouble() <= 0.0) return false;
            target = v.toDouble();
            return true;
        };
        if (!readPositiveDouble(QStringLiteral("maxAllowedKv"), staged.s300Options.maxAllowedKv) ||
            !readPositiveDouble(QStringLiteral("maxAllowedMicroAmp"),
                                staged.s300Options.maxAllowedMicroAmp) ||
            !readPositiveDouble(QStringLiteral("maxPowerWatts"),
                                staged.s300Options.maxPowerWatts)) {
            return CommandResult::rejected(ErrorInfo::make(
                ErrorCategory::InvalidArgument, "HardwareConfig", "s300",
                "s300 包络上限参数必须为正数"));
        }
        auto readPositiveInt = [&](const QString &key, int &target) -> bool {
            if (!s300.contains(key)) return true;
            const auto v = s300.value(key);
            if (!v.isDouble() || v.toInt() <= 0) return false;
            target = v.toInt();
            return true;
        };
        if (!readPositiveInt(QStringLiteral("connectTimeoutMs"),
                             staged.s300Options.connectTimeoutMs) ||
            !readPositiveInt(QStringLiteral("commandTimeoutMs"),
                             staged.s300Options.commandTimeoutMs) ||
            !readPositiveInt(QStringLiteral("maintenanceTimeoutMs"),
                             staged.s300Options.maintenanceTimeoutMs)) {
            return CommandResult::rejected(ErrorInfo::make(
                ErrorCategory::InvalidArgument, "HardwareConfig", "s300",
                "s300 超时配置必须为正整数（毫秒）"));
        }
    }

    if (root.contains(QStringLiteral("d4343"))) {
        const auto dVal = root.value(QStringLiteral("d4343"));
        if (!dVal.isObject()) {
            return CommandResult::rejected(ErrorInfo::make(
                ErrorCategory::InvalidArgument, "HardwareConfig", "d4343",
                "d4343 配置节点必须为 JSON 对象"));
        }
        const QJsonObject d = dVal.toObject();
        if (d.contains(QStringLiteral("useRealHardware"))) {
            const auto v = d.value(QStringLiteral("useRealHardware"));
            if (!v.isBool()) {
                return CommandResult::rejected(ErrorInfo::make(
                    ErrorCategory::InvalidArgument, "HardwareConfig", "d4343.useRealHardware",
                    "d4343.useRealHardware 必须为布尔值"));
            }
            staged.d4343UseRealHardware = v.toBool();
        }
        if (d.contains(QStringLiteral("expectedSerial"))) {
            const auto v = d.value(QStringLiteral("expectedSerial"));
            if (!v.isString()) {
                return CommandResult::rejected(ErrorInfo::make(
                    ErrorCategory::InvalidArgument, "HardwareConfig", "d4343.expectedSerial",
                    "d4343.expectedSerial 必须为字符串"));
            }
            staged.d4343Options.expectedSerial = v.toString().trimmed().toStdString();
        }
        if (!readOptionalPath(d, QStringLiteral("sdkDirectory"),
                              staged.d4343Options.sdkDirectory) ||
            !readOptionalPath(d, QStringLiteral("configDirectory"),
                              staged.d4343Options.configDirectory) ||
            !readOptionalPath(d, QStringLiteral("workDirectory"),
                              staged.d4343Options.workDirectory)) {
            return CommandResult::rejected(ErrorInfo::make(
                ErrorCategory::InvalidArgument, "HardwareConfig", "d4343",
                "d4343 路径字段必须为字符串"));
        }
        if (d.contains(QStringLiteral("connectTimeoutMs"))) {
            const auto v = d.value(QStringLiteral("connectTimeoutMs"));
            if (!v.isDouble() || v.toInt() < 1000 || v.toInt() > 300000) {
                return CommandResult::rejected(ErrorInfo::make(
                    ErrorCategory::InvalidArgument, "HardwareConfig", "d4343.connectTimeoutMs",
                    "d4343.connectTimeoutMs 必须为 1000..300000 毫秒整数"));
            }
            staged.d4343Options.connectTimeoutMs = v.toInt();
        }
    }

    if (root.contains(QStringLiteral("plugins"))) {
        const auto pVal = root.value(QStringLiteral("plugins"));
        if (!pVal.isObject()) {
            return CommandResult::rejected(ErrorInfo::make(
                ErrorCategory::InvalidArgument, "HardwareConfig", "plugins",
                "plugins 配置节点必须为 JSON 对象"));
        }
        const QJsonObject pObj = pVal.toObject();
        if (pObj.contains(QStringLiteral("enforceAllowlist"))) {
            const auto v = pObj.value(QStringLiteral("enforceAllowlist"));
            if (!v.isBool()) {
                return CommandResult::rejected(ErrorInfo::make(
                    ErrorCategory::InvalidArgument, "HardwareConfig", "plugins.enforceAllowlist",
                    "plugins.enforceAllowlist 必须为布尔值"));
            }
            staged.plugins.enforceAllowlist = v.toBool();
        }
        if (pObj.contains(QStringLiteral("requireSha256"))) {
            const auto v = pObj.value(QStringLiteral("requireSha256"));
            if (!v.isBool()) {
                return CommandResult::rejected(ErrorInfo::make(
                    ErrorCategory::InvalidArgument, "HardwareConfig", "plugins.requireSha256",
                    "plugins.requireSha256 必须为布尔值"));
            }
            staged.plugins.requireSha256 = v.toBool();
        }
        if (pObj.contains(QStringLiteral("allowedIds"))) {
            const auto v = pObj.value(QStringLiteral("allowedIds"));
            if (!v.isArray()) {
                return CommandResult::rejected(ErrorInfo::make(
                    ErrorCategory::InvalidArgument, "HardwareConfig", "plugins.allowedIds",
                    "plugins.allowedIds 必须为字符串数组"));
            }
            staged.plugins.allowedIds.clear();
            for (const auto &elem : v.toArray()) {
                const QString id = elem.toString().trimmed();
                if (!elem.isString() || id.isEmpty()) {
                    return CommandResult::rejected(ErrorInfo::make(
                        ErrorCategory::InvalidArgument, "HardwareConfig", "plugins.allowedIds",
                        "plugins.allowedIds 数组元素必须为非空字符串"));
                }
                staged.plugins.allowedIds.push_back(id.toStdString());
            }
        }
        if (pObj.contains(QStringLiteral("directories"))) {
            const auto v = pObj.value(QStringLiteral("directories"));
            if (!v.isArray()) {
                return CommandResult::rejected(ErrorInfo::make(
                    ErrorCategory::InvalidArgument, "HardwareConfig", "plugins.directories",
                    "plugins.directories 必须为字符串数组"));
            }
            staged.plugins.directories.clear();
            for (const auto &elem : v.toArray()) {
                const QString dir = elem.toString().trimmed();
                if (!elem.isString() || dir.isEmpty()) {
                    return CommandResult::rejected(ErrorInfo::make(
                        ErrorCategory::InvalidArgument, "HardwareConfig", "plugins.directories",
                        "plugins.directories 数组元素必须为非空字符串"));
                }
                staged.plugins.directories.emplace_back(dir.toStdWString());
            }
        }
    }

    if (root.contains(QStringLiteral("motion"))) {
        const auto value=root.value(QStringLiteral("motion"));
        auto invalid=[] { return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::InvalidArgument,"HardwareConfig","motion",
            "运动配置无效：需要 opcua 后端、端点、凭据引用、证书路径和有效速度上限")); };
        if(!value.isObject()) return invalid();
        const auto obj=value.toObject();
        if(obj.value(QStringLiteral("backend")).toString()!=QStringLiteral("opcua")) return invalid();
        for(const auto &key:obj.keys()) if(key!=QStringLiteral("backend") && key!=QStringLiteral("endpointUrl") &&
            key!=QStringLiteral("credentialTarget") && key!=QStringLiteral("namespaceUri") && key!=QStringLiteral("expectedServerUri") &&
            key!=QStringLiteral("clientCertificate") && key!=QStringLiteral("clientPrivateKey") && key!=QStringLiteral("trustedServerCertificate") &&
            key!=QStringLiteral("controlEnabled") && key!=QStringLiteral("authentication") && key!=QStringLiteral("commissioningSpeedLimit") &&
            key!=QStringLiteral("trFullRotationEnabled") && key!=QStringLiteral("trSpeedLimitDegPerSecond") &&
            key!=QStringLiteral("tgSpeedLimitDegPerSecond")) return invalid();
        OpcUaMotionOptions motion;
        if(obj.contains(QStringLiteral("authentication"))) {
            const auto mode=obj.value(QStringLiteral("authentication")).toString();
            if(mode!=QStringLiteral("username") && mode!=QStringLiteral("anonymous")) return invalid();
            motion.anonymousAuthentication=mode==QStringLiteral("anonymous");
        }
        auto text=[&](const char *key,std::string &target,bool required=false) {
            const auto k=QString::fromLatin1(key);
            if(!obj.contains(k)) return !required;
            const auto v=obj.value(k);
            if(!v.isString() || v.toString().trimmed().isEmpty()) return false;
            target=v.toString().trimmed().toStdString();return true;
        };
        if(!text("endpointUrl",motion.endpointUrl,true) || motion.endpointUrl.rfind("opc.tcp://",0)!=0 ||
           !text("credentialTarget",motion.credentialTarget) || !text("namespaceUri",motion.namespaceUri) ||
           !text("expectedServerUri",motion.expectedServerUri)) return invalid();
        auto requiredPath=[&](const char *key,std::filesystem::path &target) {
            const auto k=QString::fromLatin1(key);
            if(!obj.contains(k) || !readOptionalPath(obj,k,target) || target.empty()) return false;
            if(target.is_relative()) target=path.parent_path()/target;
            return true;
        };
        if(!requiredPath("clientCertificate",motion.clientCertificate) || !requiredPath("clientPrivateKey",motion.clientPrivateKey) ||
           !requiredPath("trustedServerCertificate",motion.trustedServerCertificate)) return invalid();
        if(obj.contains(QStringLiteral("controlEnabled"))) {
            if(!obj.value(QStringLiteral("controlEnabled")).isBool()) return invalid();
            motion.controlEnabled=obj.value(QStringLiteral("controlEnabled")).toBool();
        }
        if(obj.contains(QStringLiteral("commissioningSpeedLimit"))) {
            if(!obj.value(QStringLiteral("commissioningSpeedLimit")).isDouble()) return invalid();
            motion.commissioningSpeedLimit=obj.value(QStringLiteral("commissioningSpeedLimit")).toDouble();
            if(!std::isfinite(motion.commissioningSpeedLimit) || motion.commissioningSpeedLimit<=0 || motion.commissioningSpeedLimit>25) return invalid();
        }
        if(obj.contains(QStringLiteral("trFullRotationEnabled"))) {
            if(!obj.value(QStringLiteral("trFullRotationEnabled")).isBool()) return invalid();
            motion.trFullRotationEnabled=obj.value(QStringLiteral("trFullRotationEnabled")).toBool();
        }
        if(obj.contains(QStringLiteral("trSpeedLimitDegPerSecond"))) {
            const auto v=obj.value(QStringLiteral("trSpeedLimitDegPerSecond"));
            if(!v.isDouble() || !std::isfinite(v.toDouble()) || v.toDouble()<0.01 || v.toDouble()>25) return invalid();
            motion.trSpeedLimitDegPerSecond=v.toDouble();
        }
        if(obj.contains(QStringLiteral("tgSpeedLimitDegPerSecond"))) {
            const auto v=obj.value(QStringLiteral("tgSpeedLimitDegPerSecond"));
            if(!v.isDouble() || !std::isfinite(v.toDouble()) || v.toDouble()<0.01 || v.toDouble()>20) return invalid();
            motion.tgSpeedLimitDegPerSecond=v.toDouble();
        }
        motion.diagnosticLogPath=path.parent_path()/"motion-opcua.log";
        staged.motionOpcUa=std::move(motion);
    }

    outOptions = std::move(staged);
    return CommandResult::success();
}

CommandResult saveD4343HardwareConfigFile(const std::filesystem::path &path,
                                          const D4343AdapterOptions &options) {
    if (path.empty()) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::InvalidArgument, "HardwareConfig", "saveD4343HardwareConfigFile",
            "硬件配置文件路径为空"));
    }

    QJsonObject root;
    const QString qPath = QString::fromStdWString(path.wstring());
    if (QFile::exists(qPath)) {
        QFile existing(qPath);
        if (existing.open(QIODevice::ReadOnly)) {
            QJsonParseError err{};
            const auto doc = QJsonDocument::fromJson(existing.readAll(), &err);
            if (err.error == QJsonParseError::NoError && doc.isObject()) {
                root = doc.object();
            }
        }
    }
    root.insert(QStringLiteral("formatVersion"), 1);
    if (!root.contains(QStringLiteral("useRealHardware"))) {
        root.insert(QStringLiteral("useRealHardware"), false);
    }

    QJsonObject d = root.value(QStringLiteral("d4343")).toObject();
    d.insert(QStringLiteral("useRealHardware"), options.useRealHardware);
    d.insert(QStringLiteral("expectedSerial"), QString::fromStdString(options.expectedSerial));
    d.insert(QStringLiteral("sdkDirectory"), QString::fromStdWString(options.sdkDirectory.wstring()));
    d.insert(QStringLiteral("configDirectory"), QString::fromStdWString(options.configDirectory.wstring()));
    d.insert(QStringLiteral("workDirectory"), QString::fromStdWString(options.workDirectory.wstring()));
    d.insert(QStringLiteral("connectTimeoutMs"), std::clamp(options.connectTimeoutMs, 1000, 300000));
    root.insert(QStringLiteral("d4343"), d);

    std::error_code ec;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
        if (ec) {
            return CommandResult::failed(ErrorInfo::make(
                ErrorCategory::Storage, "HardwareConfig", "saveD4343HardwareConfigFile",
                "无法创建硬件配置目录：" + ec.message()));
        }
    }

    QSaveFile out(qPath);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        return CommandResult::failed(ErrorInfo::make(
            ErrorCategory::Storage, "HardwareConfig", "saveD4343HardwareConfigFile",
            "无法写入硬件配置文件：" + out.errorString().toStdString()));
    }
    const QByteArray bytes = QJsonDocument(root).toJson(QJsonDocument::Indented);
    if (out.write(bytes) != bytes.size() || !out.commit()) {
        return CommandResult::failed(ErrorInfo::make(
            ErrorCategory::Storage, "HardwareConfig", "saveD4343HardwareConfigFile",
            "提交硬件配置文件失败：" + out.errorString().toStdString()));
    }
    return CommandResult::success();
}

CommandResult saveS300HardwareConfigFile(const std::filesystem::path &path,
                                         const S300XComOptions &options) {
    if (path.empty()) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::InvalidArgument, "HardwareConfig", "saveS300HardwareConfigFile",
            "硬件配置文件路径为空"));
    }

    QJsonObject root;
    const QString qPath = QString::fromStdWString(path.wstring());
    if (QFile::exists(qPath)) {
        QFile existing(qPath);
        if (existing.open(QIODevice::ReadOnly)) {
            QJsonParseError err{};
            const auto doc = QJsonDocument::fromJson(existing.readAll(), &err);
            if (err.error == QJsonParseError::NoError && doc.isObject()) {
                root = doc.object();
            }
        }
    }
    root.insert(QStringLiteral("formatVersion"), 1);
    if (!root.contains(QStringLiteral("useRealHardware"))) {
        root.insert(QStringLiteral("useRealHardware"), false);
    }

    QJsonObject s = root.value(QStringLiteral("s300")).toObject();
    s.insert(QStringLiteral("useRealCom"), options.useRealCom);
    s.insert(QStringLiteral("comProgId"),
             QString::fromStdString(options.comProgId.empty()
                                        ? std::string("XRAYWorXBaseCOM.TubeLoaderCOM")
                                        : options.comProgId));
    s.insert(QStringLiteral("plcIpAddress"), QString::fromStdString(options.plcIpAddress));
    s.insert(QStringLiteral("expectedSerial"), QString::fromStdString(options.expectedSerial));
    if (!options.defaultDataPath.empty()) {
        s.insert(QStringLiteral("defaultDataPath"),
                 QString::fromStdWString(options.defaultDataPath.wstring()));
    } else {
        s.remove(QStringLiteral("defaultDataPath"));
    }
    if (!options.appDataPath.empty()) {
        s.insert(QStringLiteral("appDataPath"),
                 QString::fromStdWString(options.appDataPath.wstring()));
    } else {
        s.remove(QStringLiteral("appDataPath"));
    }
    if (!options.userDataPath.empty()) {
        s.insert(QStringLiteral("userDataPath"),
                 QString::fromStdWString(options.userDataPath.wstring()));
    } else {
        s.remove(QStringLiteral("userDataPath"));
    }
    s.insert(QStringLiteral("keepDefaultLogging"), options.keepDefaultLogging);
    s.insert(QStringLiteral("maxAllowedKv"), options.maxAllowedKv);
    s.insert(QStringLiteral("maxAllowedMicroAmp"), options.maxAllowedMicroAmp);
    s.insert(QStringLiteral("maxPowerWatts"), options.maxPowerWatts);
    s.insert(QStringLiteral("connectTimeoutMs"), std::clamp(options.connectTimeoutMs, 1000, 300000));
    s.insert(QStringLiteral("commandTimeoutMs"), std::clamp(options.commandTimeoutMs, 500, 120000));
    s.insert(QStringLiteral("maintenanceTimeoutMs"),
             std::clamp(options.maintenanceTimeoutMs, 1000, 3600000));
    s.insert(QStringLiteral("allowTubeInterlockWithoutSafetyIo"),
             options.allowTubeInterlockWithoutSafetyIo);
    root.insert(QStringLiteral("s300"), s);

    std::error_code ec;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
        if (ec) {
            return CommandResult::failed(ErrorInfo::make(
                ErrorCategory::Storage, "HardwareConfig", "saveS300HardwareConfigFile",
                "无法创建硬件配置目录：" + ec.message()));
        }
    }

    QSaveFile out(qPath);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        return CommandResult::failed(ErrorInfo::make(
            ErrorCategory::Storage, "HardwareConfig", "saveS300HardwareConfigFile",
            "无法写入硬件配置文件：" + out.errorString().toStdString()));
    }
    const QByteArray bytes = QJsonDocument(root).toJson(QJsonDocument::Indented);
    if (out.write(bytes) != bytes.size() || !out.commit()) {
        return CommandResult::failed(ErrorInfo::make(
            ErrorCategory::Storage, "HardwareConfig", "saveS300HardwareConfigFile",
            "提交硬件配置文件失败：" + out.errorString().toStdString()));
    }
    return CommandResult::success();
}

CommandResult saveMotionHardwareConfigFile(const std::filesystem::path &path,
                                           const std::optional<OpcUaMotionOptions> &options) {
    if (path.empty()) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::InvalidArgument, "HardwareConfig", "saveMotionHardwareConfigFile",
            "硬件配置文件路径为空"));
    }

    QJsonObject root;
    const QString qPath = QString::fromStdWString(path.wstring());
    if (QFile::exists(qPath)) {
        QFile existing(qPath);
        if (existing.open(QIODevice::ReadOnly)) {
            QJsonParseError err{};
            const auto doc = QJsonDocument::fromJson(existing.readAll(), &err);
            if (err.error == QJsonParseError::NoError && doc.isObject()) {
                root = doc.object();
            }
        }
    }
    root.insert(QStringLiteral("formatVersion"), 1);
    if (!root.contains(QStringLiteral("useRealHardware"))) {
        root.insert(QStringLiteral("useRealHardware"), false);
    }

    if (options.has_value()) {
        const auto &m = *options;
        QJsonObject obj;
        obj.insert(QStringLiteral("backend"), QStringLiteral("opcua"));
        obj.insert(QStringLiteral("endpointUrl"), QString::fromStdString(m.endpointUrl));
        obj.insert(QStringLiteral("authentication"),
                   m.anonymousAuthentication ? QStringLiteral("anonymous") : QStringLiteral("username"));
        if (!m.credentialTarget.empty())
            obj.insert(QStringLiteral("credentialTarget"), QString::fromStdString(m.credentialTarget));
        if (!m.namespaceUri.empty())
            obj.insert(QStringLiteral("namespaceUri"), QString::fromStdString(m.namespaceUri));
        if (!m.expectedServerUri.empty())
            obj.insert(QStringLiteral("expectedServerUri"), QString::fromStdString(m.expectedServerUri));
        obj.insert(QStringLiteral("clientCertificate"), QString::fromStdWString(m.clientCertificate.wstring()));
        obj.insert(QStringLiteral("clientPrivateKey"), QString::fromStdWString(m.clientPrivateKey.wstring()));
        obj.insert(QStringLiteral("trustedServerCertificate"), QString::fromStdWString(m.trustedServerCertificate.wstring()));
        obj.insert(QStringLiteral("controlEnabled"), m.controlEnabled);
        obj.insert(QStringLiteral("commissioningSpeedLimit"), std::clamp(m.commissioningSpeedLimit, 0.01, 25.0));
        obj.insert(QStringLiteral("trSpeedLimitDegPerSecond"), std::clamp(m.trSpeedLimitDegPerSecond, 0.01, 25.0));
        obj.insert(QStringLiteral("tgSpeedLimitDegPerSecond"), std::clamp(m.tgSpeedLimitDegPerSecond, 0.01, 20.0));
        obj.insert(QStringLiteral("trFullRotationEnabled"), m.trFullRotationEnabled);
        root.insert(QStringLiteral("motion"), obj);
    } else {
        root.remove(QStringLiteral("motion"));
    }

    std::error_code ec;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
        if (ec) {
            return CommandResult::failed(ErrorInfo::make(
                ErrorCategory::Storage, "HardwareConfig", "saveMotionHardwareConfigFile",
                "无法创建硬件配置目录：" + ec.message()));
        }
    }

    QSaveFile out(qPath);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        return CommandResult::failed(ErrorInfo::make(
            ErrorCategory::Storage, "HardwareConfig", "saveMotionHardwareConfigFile",
            "无法写入硬件配置文件：" + out.errorString().toStdString()));
    }
    const QByteArray bytes = QJsonDocument(root).toJson(QJsonDocument::Indented);
    if (out.write(bytes) != bytes.size() || !out.commit()) {
        return CommandResult::failed(ErrorInfo::make(
            ErrorCategory::Storage, "HardwareConfig", "saveMotionHardwareConfigFile",
            "提交硬件配置文件失败：" + out.errorString().toStdString()));
    }
    return CommandResult::success();
}

AcquisitionRuntime::AcquisitionRuntime(RuntimeOptions options) {
    if (options.projectRoot.empty()) {
        QString base = QStandardPaths::writableLocation(
            QStandardPaths::AppLocalDataLocation);
        if (base.isEmpty()) base = QDir::tempPath() + QStringLiteral("/CTStudio");
        options.projectRoot = std::filesystem::path(
            (base + QStringLiteral("/projects/default")).toStdWString());
    }
    hardwareConfigPath_ = options.hardwareConfigPath.empty()
                              ? (options.projectRoot / L"hardware.json")
                              : options.hardwareConfigPath;
    workBaseRoot_ = options.projectRoot.parent_path().parent_path();
    if (workBaseRoot_.empty()) {
        workBaseRoot_ = options.projectRoot;
    }

    if (options.authStorePath.empty()) {
        options.authStorePath = options.projectRoot.parent_path() / L"security" / L"users.json";
    }
    auth_ = std::make_unique<security::UserAuthService>(
        options.authStorePath, options.authClockMsFn);

    safety_ = std::make_unique<SafetyMonitorAdapter>(options.useRealHardware);

    S600SourceOptions o600;
    o600.useRealHardware = options.useRealHardware;
    o600.commandSettleMs = options.simulatedSourceSettleMs;
    s600_ = std::make_unique<S600Source>(o600);

    S300XComOptions o300 = options.s300Options;
    o300.useRealCom = options.s300UseRealCom.value_or(options.useRealHardware);
    if (!o300.useRealCom) {
        o300.commandSettleMs = options.simulatedSourceSettleMs;
    }
    s300_ = std::make_unique<S300XComSource>(o300);

    D4343AdapterOptions o4343 = options.d4343Options;
    o4343.useRealHardware = options.d4343UseRealHardware.value_or(options.useRealHardware);
    d4343_ = std::make_unique<VarexD4343Adapter>(o4343);

    const std::string s300Expected =
        o300.expectedSerial.empty() ? std::string("SIM-XRW300-001") : o300.expectedSerial;
    const std::string d4343Expected =
        o4343.expectedSerial.empty() ? std::string("SIM-4343HE-001") : o4343.expectedSerial;
    catalog_.initializeSimulationDefaults(
        "SIM-S600-001", s300Expected, d4343Expected, "SIM-DLINE-001");

    DLineAdapterOptions oLine;
    oLine.useRealHardware = options.useRealHardware;
    dline_ = std::make_unique<DLineDetector>(oLine);

    MotionAdapterOptions oMot;
    oMot.useRealHardware = options.useRealHardware || options.motionOpcUa.has_value();
    oMot.opcUa=options.motionOpcUa;
    oMot.simulatedStepDelayMs = options.simulatedMotionStepMs;
    motion_ = std::make_unique<MotionControllerAdapter>(oMot);
    if (options.motionOpcUa.has_value()) {
        auto *motionRaw = motion_.get();
        auto *safetyRaw = safety_.get();
        safety_->attachMotionPlcMonitor([motionRaw]() { return motionRaw->snapshot(); });
        motion_->setPlcSafetyCallback([safetyRaw](const MotionSnapshot &s) {
            safetyRaw->onPlcMotionUpdate(s);
        });
    }

    collimator_ = std::make_unique<CollimatorAdapter>(options.useRealHardware);
    filter_ = std::make_unique<FilterChangerAdapter>(options.useRealHardware || options.motionOpcUa.has_value());
    if (options.motionOpcUa.has_value()) {
        filter_->attachMotionController(motion_.get(), options.motionOpcUa->tgSpeedLimitDegPerSecond);
    }

    HardwareSuite suite{s600_.get(),      s300_.get(),   d4343_.get(),
                        dline_.get(),     motion_.get(), collimator_.get(),
                        filter_.get(),    safety_.get()};
    deviceManager_ = std::make_unique<DeviceManager>(suite, catalog_, alarms_);
    deviceManager_->setActiveUser(auth_->currentUserId(), auth_->currentRole(), auth_->isLocked());
    auth_->setSessionChangeCallback([this]() {
        if (!deviceManager_ || !auth_) return;
        const auto uid = auth_->currentUserId();
        const bool locked = auth_->isLocked();
        const auto role = locked ? UserRole::Operator : auth_->currentRole();
        deviceManager_->setActiveUser(uid, role, locked);
        alarms_.recordAudit(role, "RBAC", "SYSTEM", {}, deviceManager_->nextCommandId(),
                            locked ? "sessionLocked" : "sessionChanged",
                            uid + " (" + std::string(toString(role)) + ")", true);
    });
    const bool anyReal = options.useRealHardware || o300.useRealCom || o4343.useRealHardware || options.motionOpcUa.has_value();
    d4343StartupAutoConnect_ = o4343.useRealHardware;
    s300StartupAutoConnect_ = o300.useRealCom;
    motionStartupAutoConnect_ = options.motionOpcUa.has_value();
    if (!anyReal) {
        (void)deviceManager_->connectAll();
    } else {
        (void)deviceManager_->connectSimulatedDevices();
    }
    acquisitionService_ = std::make_unique<AcquisitionService>(
        *deviceManager_, catalog_, alarms_, options.projectRoot);
    detectorDirect_ = std::make_unique<DetectorDirectSession>(
        *deviceManager_, alarms_,
        [this](PreviewImagePacket pkt) {
            if (acquisitionService_) {
                acquisitionService_->submitExternalPreview(std::move(pkt));
            }
        });
}

CommandResult AcquisitionRuntime::reconfigureD4343(const D4343AdapterOptions &options,
                                                   bool persistToHardwareConfig) {
    const auto authRes = deviceManager_->checkEngineerAccess("D4343", "reconfigureD4343");
    if (!authRes.ok()) return authRes;
    if ((acquisitionService_ && acquisitionService_->isRunningOrPaused()) ||
        (detectorDirect_ && detectorDirect_->isActive())) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::Busy, "D4343", "reconfigureD4343",
            "存在正在进行的采集任务，请先停止后再更改 4343HE 配置"));
    }
    const auto res = d4343_->updateOptions(options);
    if (!res.ok()) return res;
    catalog_.updateExpectedDetectorSerial(
        DetectorId::D4343,
        options.expectedSerial.empty() ? std::string("SIM-4343HE-001") : options.expectedSerial);
    d4343StartupAutoConnect_ = options.useRealHardware;
    if (persistToHardwareConfig) {
        const auto saveRes = saveD4343HardwareConfigFile(hardwareConfigPath_, options);
        if (!saveRes.ok()) return saveRes;
    }
    alarms_.recordAudit(deviceManager_->currentRole(), "DetectorConfig", "D4343", {},
                        deviceManager_->nextCommandId(), "reconfigure",
                        options.useRealHardware ? "Real VCP" : "Simulated", true);
    return CommandResult::success();
}

CommandResult AcquisitionRuntime::reconfigureS300(const S300XComOptions &options,
                                                  bool persistToHardwareConfig) {
    const auto authRes = deviceManager_->checkEngineerAccess("S300", "reconfigureS300");
    if (!authRes.ok()) return authRes;
    if ((acquisitionService_ && acquisitionService_->isRunningOrPaused()) ||
        deviceManager_->activeLease().has_value()) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::Busy, "S300", "reconfigureS300",
            "存在正在进行的采集、维护或出束任务，请先停止后再更改 S300 配置"));
    }
    const auto res = s300_->updateOptions(options);
    if (!res.ok()) return res;
    catalog_.updateExpectedSourceSerial(
        SourceId::S300,
        options.expectedSerial.empty() ? std::string("SIM-XRW300-001") : options.expectedSerial);
    s300StartupAutoConnect_ = options.useRealCom;
    if (persistToHardwareConfig) {
        const auto saveRes = saveS300HardwareConfigFile(hardwareConfigPath_, options);
        if (!saveRes.ok()) return saveRes;
    }
    alarms_.recordAudit(
        deviceManager_->currentRole(), "SourceConfig", "S300", {},
        deviceManager_->nextCommandId(), "reconfigure",
        std::string(options.useRealCom ? "Real X-COM" : "Simulated") +
            (options.allowTubeInterlockWithoutSafetyIo ? " [TubeInterlockOptIn]" : " [StrictR01]"),
        true);
    return CommandResult::success();
}

CommandResult AcquisitionRuntime::reconfigureMotionOpcUa(
    const std::optional<OpcUaMotionOptions> &options,
    bool persistToHardwareConfig) {
    const auto authRes = deviceManager_->checkEngineerAccess("MOTION", "reconfigureMotionOpcUa");
    if (!authRes.ok()) return authRes;
    if ((acquisitionService_ && acquisitionService_->isRunningOrPaused()) ||
        deviceManager_->activeLease().has_value()) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::Busy, "MOTION", "reconfigureMotionOpcUa",
            "存在正在进行的采集或租约，请先停止后再更改运动 PLC 配置"));
    }
    if (motion_) {
        motion_->setPlcSafetyCallback({});
    }
    if (filter_) {
        filter_->attachMotionController(nullptr);
    }
    if (safety_) {
        safety_->attachMotionPlcMonitor({});
    }
    const auto res = motion_->reconfigureOpcUa(options);
    if (!res.ok()) {
        // Restore prior callbacks if reconfigure failed
        const auto existing = motion_->currentOpcUaOptions();
        if (existing.has_value()) {
            auto *motionRaw = motion_.get();
            auto *safetyRaw = safety_.get();
            safety_->attachMotionPlcMonitor([motionRaw]() { return motionRaw->snapshot(); });
            motion_->setPlcSafetyCallback([safetyRaw](const MotionSnapshot &s) { safetyRaw->onPlcMotionUpdate(s); });
            filter_->attachMotionController(motion_.get(), existing->tgSpeedLimitDegPerSecond);
        }
        return res;
    }
    motionStartupAutoConnect_ = options.has_value();
    if (options.has_value()) {
        auto *motionRaw = motion_.get();
        auto *safetyRaw = safety_.get();
        safety_->attachMotionPlcMonitor([motionRaw]() { return motionRaw->snapshot(); });
        motion_->setPlcSafetyCallback([safetyRaw](const MotionSnapshot &s) { safetyRaw->onPlcMotionUpdate(s); });
        filter_->attachMotionController(motion_.get(), options->tgSpeedLimitDegPerSecond);
    }
    if (persistToHardwareConfig) {
        const auto saveRes = saveMotionHardwareConfigFile(hardwareConfigPath_, options);
        if (!saveRes.ok()) return saveRes;
    }
    alarms_.recordAudit(deviceManager_->currentRole(), "MotionConfig", "MOTION", {},
                        deviceManager_->nextCommandId(), "reconfigure",
                        options.has_value() ? ("Real OPC-UA (" + options->endpointUrl + ")") : "Simulated",
                        true);
    return CommandResult::success();
}

AcquisitionRuntime::~AcquisitionRuntime() {
    if (auth_) {
        auth_->setSessionChangeCallback({});
    }
    if (detectorDirect_ && detectorDirect_->isActive()) {
        (void)detectorDirect_->stopCapture("Application shutdown");
        (void)detectorDirect_->waitUntilIdle(std::chrono::milliseconds(3000));
    }
    if (acquisitionService_ && acquisitionService_->isRunningOrPaused()) {
        (void)acquisitionService_->requestStopOrAbort("Application shutdown");
        (void)acquisitionService_->waitForCurrentRun(std::chrono::milliseconds(3000));
    }
    if (motion_) {
        motion_->setPlcSafetyCallback({});
    }
    if (filter_) {
        filter_->attachMotionController(nullptr);
    }
    if (deviceManager_) {
        deviceManager_->disconnectAll();
    }
    if (safety_) {
        safety_->attachMotionPlcMonitor({});
    }
}

} // namespace ct::acq
