#include "AcquisitionRuntime.h"

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>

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
    }

    outOptions = std::move(staged);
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

    DLineAdapterOptions oLine;
    oLine.useRealHardware = options.useRealHardware;
    dline_ = std::make_unique<DLineDetector>(oLine);

    MotionAdapterOptions oMot;
    oMot.useRealHardware = options.useRealHardware;
    oMot.simulatedStepDelayMs = options.simulatedMotionStepMs;
    motion_ = std::make_unique<MotionControllerAdapter>(oMot);

    collimator_ = std::make_unique<CollimatorAdapter>(options.useRealHardware);
    filter_ = std::make_unique<FilterChangerAdapter>(options.useRealHardware);

    HardwareSuite suite{s600_.get(),      s300_.get(),   d4343_.get(),
                        dline_.get(),     motion_.get(), collimator_.get(),
                        filter_.get(),    safety_.get()};
    deviceManager_ = std::make_unique<DeviceManager>(suite, catalog_, alarms_);
    const bool anyReal = options.useRealHardware || o300.useRealCom || o4343.useRealHardware;
    if (!anyReal) {
        (void)deviceManager_->connectAll();
    }
    acquisitionService_ = std::make_unique<AcquisitionService>(
        *deviceManager_, catalog_, alarms_, options.projectRoot);
}

AcquisitionRuntime::~AcquisitionRuntime() {
    if (acquisitionService_ && acquisitionService_->isRunningOrPaused()) {
        (void)acquisitionService_->requestStopOrAbort("Application shutdown");
        (void)acquisitionService_->waitForCurrentRun(std::chrono::milliseconds(3000));
    }
    if (deviceManager_) {
        deviceManager_->disconnectAll();
    }
}

} // namespace ct::acq
