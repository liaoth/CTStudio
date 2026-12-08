#include "plugins/PluginManager.h"

#include "AppSettings.h"
#include "Logging.h"
#include "acquisition/AlarmAuditService.h"
#include "acquisition/DeviceInterfaces.h"
#include "acquisition/DeviceManager.h"
#include "ctstudio_plugin_abi/ct_algorithm_plugin.h"
#include "ctstudio_plugin_abi/ct_device_plugin.h"
#include "processing/CvQtBridge.h"
#include "processing/ImageFilterFramework.h"
#include "security/UserAuthService.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLibrary>
#include <QScopeGuard>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

namespace ct::plugins {
namespace {

// Pure C / POD Windows SEH trampolines (no C++ objects with destructors in frame)
// so /EHsc compiles cleanly while isolating plugin OS faults.
int32_t sehGetDescriptor(CtPluginGetDescriptorFn fn,
                         const CtPluginDescriptor **outDesc) noexcept {
    if (!fn || !outDesc) return CT_PLUGIN_ERR_INVALID_ARG;
#ifdef _WIN32
    __try {
        *outDesc = fn();
        return CT_PLUGIN_OK;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *outDesc = nullptr;
        return CT_PLUGIN_ERR_FAULT;
    }
#else
    *outDesc = fn();
    return CT_PLUGIN_OK;
#endif
}

typedef int32_t (CT_PLUGIN_CALL *GetParamsFn)(const CtParamSpec **, size_t *);
typedef int32_t (CT_PLUGIN_CALL *AlgoExecFn)(const CtImageView *,
                                             CtMutableImageView *,
                                             CtAlgorithmExecuteContext *);

int32_t sehGetParams(GetParamsFn fn,
                     const CtParamSpec **outSpecs,
                     size_t *outCount) noexcept {
    if (!fn || !outSpecs || !outCount) return CT_PLUGIN_ERR_INVALID_ARG;
#ifdef _WIN32
    __try {
        return fn(outSpecs, outCount);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *outSpecs = nullptr;
        *outCount = 0;
        return CT_PLUGIN_ERR_FAULT;
    }
#else
    return fn(outSpecs, outCount);
#endif
}

int32_t sehAlgoExecute(AlgoExecFn fn,
                       const CtImageView *input,
                       CtMutableImageView *output,
                       CtAlgorithmExecuteContext *ctx) noexcept {
    if (!fn) return CT_PLUGIN_ERR_INVALID_ARG;
#ifdef _WIN32
    __try {
        return fn(input, output, ctx);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return CT_PLUGIN_ERR_FAULT;
    }
#else
    return fn(input, output, ctx);
#endif
}

template <typename Fn, typename... Args>
int32_t sehInvokeDet(Fn fn, Args... args) noexcept {
    if (!fn) return CT_PLUGIN_ERR_INVALID_ARG;
#ifdef _WIN32
    __try {
        return fn(args...);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return CT_PLUGIN_ERR_FAULT;
    }
#else
    return fn(args...);
#endif
}

void *sehDetCreate(void *(CT_PLUGIN_CALL *fn)(const CtPluginHostApi *),
                   const CtPluginHostApi *host,
                   bool *faulted) noexcept {
    if (faulted) *faulted = false;
    if (!fn) return nullptr;
#ifdef _WIN32
    __try {
        return fn(host);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (faulted) *faulted = true;
        return nullptr;
    }
#else
    return fn(host);
#endif
}

void sehDetVoid(void (CT_PLUGIN_CALL *fn)(void *), void *arg) noexcept {
    if (!fn || !arg) return;
#ifdef _WIN32
    __try {
        fn(arg);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
#else
    fn(arg);
#endif
}

void CT_PLUGIN_CALL hostLogCallback(void *, int32_t level, const char *message) {
    if (!message) return;
    switch (level) {
    case CT_LOG_DEBUG: ct::logging::debug("plugin", "{}", message); break;
    case CT_LOG_WARN: ct::logging::warn("plugin", "{}", message); break;
    case CT_LOG_ERROR: ct::logging::error("plugin", "{}", message); break;
    case CT_LOG_INFO:
    default: ct::logging::info("plugin", "{}", message); break;
    }
}

struct HostExecBridge {
    const ct::proc::FilterExecutionContext *execCtx = nullptr;
};

int32_t CT_PLUGIN_CALL hostIsCanceledCallback(void *ctxPtr) {
    auto *bridge = static_cast<HostExecBridge *>(ctxPtr);
    if (!bridge || !bridge->execCtx) return 0;
    return bridge->execCtx->isCanceled() ? 1 : 0;
}

void CT_PLUGIN_CALL hostReportProgressCallback(void *ctxPtr, int32_t percent) {
    auto *bridge = static_cast<HostExecBridge *>(ctxPtr);
    if (!bridge || !bridge->execCtx) return;
    bridge->execCtx->reportProgress(std::clamp<int>(percent, 0, 100));
}

int32_t CT_PLUGIN_CALL hostDetNeverCanceled(void *) { return 0; }
void CT_PLUGIN_CALL hostDetNoopProgress(void *, int32_t) {}

bool computeFileSha256Hex(const QString &filePath, QString *outHex) {
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly)) return false;
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!hash.addData(&file)) return false;
    if (outHex) *outHex = QString::fromLatin1(hash.result().toHex()).toLower();
    return true;
}

bool isValidSha256Hex(const QString &s) {
    if (s.size() != 64) return false;
    for (const QChar c : s) {
        const ushort u = c.unicode();
        const bool isHex = (u >= '0' && u <= '9') ||
                           (u >= 'a' && u <= 'f') ||
                           (u >= 'A' && u <= 'F');
        if (!isHex) return false;
    }
    return true;
}

bool isSafeRelativeLibraryPath(const QString &rel, const QDir &baseDir, QString *outAbsPath) {
    if (rel.isEmpty() || QDir::isAbsolutePath(rel) || rel.contains(QLatin1Char(':'))) {
        return false;
    }
    const QString cleaned = QDir::cleanPath(rel);
    if (cleaned.isEmpty() || cleaned == QStringLiteral(".") ||
        cleaned.startsWith(QStringLiteral("../")) ||
        cleaned.contains(QStringLiteral("/../")) ||
        cleaned == QStringLiteral("..")) {
        return false;
    }
    const QString absBase = QFileInfo(baseDir.absolutePath()).canonicalFilePath();
    const QString candidate = baseDir.absoluteFilePath(cleaned);
    const QFileInfo candInfo(candidate);
    const QString absTarget = candInfo.exists()
                                  ? candInfo.canonicalFilePath()
                                  : candInfo.absoluteFilePath();
    if (absBase.isEmpty()) return false;
    const QString basePrefix = absBase.endsWith(QLatin1Char('/'))
                                   ? absBase
                                   : (absBase + QLatin1Char('/'));
    if (!absTarget.startsWith(basePrefix, Qt::CaseInsensitive)) {
        return false;
    }
    if (outAbsPath) *outAbsPath = absTarget;
    return true;
}

ct::proc::ParameterKind mapParamKind(int32_t k) {
    switch (k) {
    case CT_PARAM_INT: return ct::proc::ParameterKind::Int;
    case CT_PARAM_BOOL: return ct::proc::ParameterKind::Bool;
    case CT_PARAM_ENUM: return ct::proc::ParameterKind::Enum;
    case CT_PARAM_FILEPATH: return ct::proc::ParameterKind::FilePath;
    case CT_PARAM_DOUBLE:
    default: return ct::proc::ParameterKind::Double;
    }
}

class PluginAlgorithmAdapter final : public ct::proc::IImageFilterAlgorithm {
public:
    PluginAlgorithmAdapter(PluginManager *owner,
                           QString pluginId,
                           QString displayName,
                           QString description,
                           const CtAlgorithmPluginV1 *api)
        : owner_(owner),
          id_(std::move(pluginId)),
          name_(std::move(displayName)),
          description_(std::move(description)),
          api_(api) {
        if (api_ && api_->ribbon_page && api_->ribbon_page[0] != '\0') {
            ribbonPage_ = QString::fromUtf8(api_->ribbon_page);
        }
        if (api_ && api_->ribbon_group && api_->ribbon_group[0] != '\0') {
            ribbonGroup_ = QString::fromUtf8(api_->ribbon_group);
        }
        if (api_ && api_->icon_name && api_->icon_name[0] != '\0') {
            iconName_ = QString::fromUtf8(api_->icon_name);
        }
        isReadOnly_ = (api_ && api_->is_input_read_only != 0);

        if (api_ && api_->get_params) {
            const CtParamSpec *specs = nullptr;
            size_t count = 0;
            if (sehGetParams(api_->get_params, &specs, &count) == CT_PLUGIN_OK &&
                specs && count > 0 && count <= 128) {
                for (size_t i = 0; i < count; ++i) {
                    const CtParamSpec &sp = specs[i];
                    if (sp.struct_size < sizeof(CtParamSpec) || !sp.key) continue;
                    ct::proc::ParameterDescriptor desc;
                    desc.key = QString::fromUtf8(sp.key);
                    desc.label = sp.label ? QString::fromUtf8(sp.label) : desc.key;
                    desc.tooltip = sp.tooltip ? QString::fromUtf8(sp.tooltip) : QString();
                    desc.kind = mapParamKind(sp.kind);
                    desc.minValue = sp.min_value;
                    desc.maxValue = sp.max_value;
                    desc.step = sp.step > 0.0 ? sp.step : 1.0;
                    desc.decimals = sp.decimals;
                    desc.unit = sp.unit ? QString::fromUtf8(sp.unit) : QString();
                    if (desc.kind == ct::proc::ParameterKind::Bool) {
                        desc.defaultValue = (sp.default_bool != 0);
                    } else if (desc.kind == ct::proc::ParameterKind::Int) {
                        desc.defaultValue = static_cast<int>(sp.default_number);
                    } else if (desc.kind == ct::proc::ParameterKind::Double) {
                        desc.defaultValue = sp.default_number;
                    } else {
                        desc.defaultValue = sp.default_text ? QString::fromUtf8(sp.default_text) : QString();
                    }
                    if (sp.enum_labels && sp.enum_values && sp.enum_count > 0 && sp.enum_count <= 64) {
                        for (size_t ei = 0; ei < sp.enum_count; ++ei) {
                            desc.enumLabels << (sp.enum_labels[ei] ? QString::fromUtf8(sp.enum_labels[ei]) : QString());
                            desc.enumValues << (sp.enum_values[ei] ? QString::fromUtf8(sp.enum_values[ei]) : QString());
                        }
                    }
                    params_.push_back(std::move(desc));
                }
            }
        }
    }

    void invalidateAndDrain() noexcept {
        std::unique_lock<std::mutex> lock(gateMutex_);
        closing_ = true;
        api_ = nullptr;
        owner_ = nullptr;
        gateCv_.wait(lock, [this]() { return activeCalls_ == 0; });
    }

    QString id() const override { return id_; }
    QString displayName() const override { return name_; }
    QString ribbonPage() const override { return ribbonPage_; }
    QString ribbonGroup() const override { return ribbonGroup_; }
    QString iconName() const override { return iconName_; }
    QString description() const override { return description_; }
    bool isInputReadOnly() const noexcept override { return isReadOnly_; }
    std::vector<ct::proc::ParameterDescriptor> parameterSchema() const override { return params_; }

    ct::proc::FilterExecutionResult execute(
        const cv::Mat &input,
        const ct::proc::FilterParameterMap &params,
        const ct::proc::FilterExecutionContext &ctx) const override {
        ct::proc::FilterExecutionResult res;
        res.algorithmId = id_;
        res.algorithmName = name_;

        struct CallLease {
            const PluginAlgorithmAdapter *self = nullptr;
            const CtAlgorithmPluginV1 *api = nullptr;
            PluginManager *owner = nullptr;
            bool wasFaulted = false;
            bool active = false;

            explicit CallLease(const PluginAlgorithmAdapter *w) : self(w) {
                std::lock_guard<std::mutex> lock(self->gateMutex_);
                wasFaulted = self->faulted_;
                if (!self->closing_ && !self->faulted_ && self->api_ && self->api_->execute) {
                    api = self->api_;
                    owner = self->owner_;
                    ++self->activeCalls_;
                    active = true;
                }
            }
            ~CallLease() {
                if (!active) return;
                std::lock_guard<std::mutex> lock(self->gateMutex_);
                --self->activeCalls_;
                if (self->activeCalls_ == 0 && self->closing_) {
                    self->gateCv_.notify_all();
                }
            }
        } lease(this);

        if (lease.wasFaulted) {
            res.errorMessage = QStringLiteral("插件先前发生异常，已被宿主安全隔离");
            return res;
        }
        if (!lease.active) {
            res.errorMessage = QStringLiteral("插件接口未就绪或已卸载");
            return res;
        }
        const CtAlgorithmPluginV1 *api = lease.api;
        PluginManager *owner = lease.owner;
        if (input.empty() || input.channels() != 1) {
            res.errorMessage = QStringLiteral("插件仅支持单通道灰度图像");
            return res;
        }
        int32_t pixFmt = 0;
        if (input.depth() == CV_8U) pixFmt = CT_PIXEL_GRAY8;
        else if (input.depth() == CV_16U) pixFmt = CT_PIXEL_GRAY16;
        else if (input.depth() == CV_32F) pixFmt = CT_PIXEL_FLOAT32;
        else {
            res.errorMessage = QStringLiteral("不支持的像素位深");
            return res;
        }

        cv::Mat outMat(input.rows, input.cols, input.type());
        CtImageView inView{
            static_cast<uint32_t>(sizeof(CtImageView)),
            input.cols,
            input.rows,
            static_cast<uint32_t>(input.step),
            pixFmt,
            input.data};
        CtMutableImageView outView{
            static_cast<uint32_t>(sizeof(CtMutableImageView)),
            outMat.cols,
            outMat.rows,
            static_cast<uint32_t>(outMat.step),
            pixFmt,
            outMat.data};

        struct ParamStorage {
            std::string key;
            std::string text;
            int32_t kind = CT_PARAM_DOUBLE;
            double numVal = 0.0;
            int32_t boolVal = 0;
        };
        std::vector<ParamStorage> storage;
        storage.reserve(params.size());
        for (auto it = params.cbegin(); it != params.cend(); ++it) {
            ParamStorage st;
            st.key = it.key().toUtf8().toStdString();
            const QVariant &v = it.value();
            if (v.typeId() == QMetaType::Bool) {
                st.kind = CT_PARAM_BOOL;
                st.boolVal = v.toBool() ? 1 : 0;
            } else if (v.typeId() == QMetaType::Int || v.typeId() == QMetaType::LongLong) {
                st.kind = CT_PARAM_INT;
                st.numVal = static_cast<double>(v.toInt());
            } else if (v.typeId() == QMetaType::Double || v.typeId() == QMetaType::Float) {
                st.kind = CT_PARAM_DOUBLE;
                st.numVal = v.toDouble();
            } else {
                st.kind = CT_PARAM_FILEPATH;
                st.text = v.toString().toUtf8().toStdString();
            }
            storage.push_back(std::move(st));
        }
        std::vector<CtParamValue> abiParams;
        abiParams.reserve(storage.size());
        for (const auto &s : storage) {
            abiParams.push_back(CtParamValue{
                static_cast<uint32_t>(sizeof(CtParamValue)),
                s.key.c_str(),
                s.kind,
                s.numVal,
                s.boolVal,
                s.text.c_str()});
        }

        HostExecBridge bridge{&ctx};
        CtPluginHostApi hostApi{
            static_cast<uint32_t>(sizeof(CtPluginHostApi)),
            &bridge,
            &hostLogCallback,
            &hostIsCanceledCallback,
            &hostReportProgressCallback};

        char summaryBuf[256]{};
        char errorBuf[512]{};
        CtAlgorithmExecuteContext execCtx{
            static_cast<uint32_t>(sizeof(CtAlgorithmExecuteContext)),
            &hostApi,
            abiParams.empty() ? nullptr : abiParams.data(),
            abiParams.size(),
            summaryBuf,
            sizeof(summaryBuf),
            errorBuf,
            sizeof(errorBuf)};

        const int32_t rc = sehAlgoExecute(api->execute, &inView, &outView, &execCtx);
        if (rc == CT_PLUGIN_ERR_CANCELED) {
            res.canceled = true;
            res.ok = false;
            res.errorMessage = QString::fromUtf8(errorBuf[0] ? errorBuf : "已取消");
            return res;
        }
        if (rc == CT_PLUGIN_ERR_FAULT) {
            {
                std::lock_guard<std::mutex> lock(gateMutex_);
                faulted_ = true;
            }
            const QString msg = QStringLiteral("算法插件触发 OS/SEH 异常，已自动隔离不再调用");
            if (owner) owner->markPluginFaulted(id_, msg);
            res.ok = false;
            res.errorMessage = msg;
            return res;
        }
        if (rc != CT_PLUGIN_OK) {
            res.ok = false;
            res.errorMessage = errorBuf[0]
                                   ? QString::fromUtf8(errorBuf)
                                   : QStringLiteral("插件执行失败 (错误码 %1)").arg(rc);
            return res;
        }

        res.outputMat = std::move(outMat);
        if (!ctx.skipQImageCopy) {
            res.outputImage = ct::proc::cvMatToQImageCopy(res.outputMat);
        }
        res.summary = summaryBuf[0] ? QString::fromUtf8(summaryBuf) : name_;
        res.ok = true;
        return res;
    }

private:
    mutable std::mutex gateMutex_;
    mutable std::condition_variable gateCv_;
    mutable std::size_t activeCalls_ = 0;
    bool closing_ = false;
    PluginManager *owner_ = nullptr;
    QString id_;
    QString name_;
    QString ribbonPage_ = QStringLiteral("图像增强与校准");
    QString ribbonGroup_ = QStringLiteral("插件扩展");
    QString iconName_ = QStringLiteral("plug_connected");
    QString description_;
    bool isReadOnly_ = false;
    std::vector<ct::proc::ParameterDescriptor> params_;
    const CtAlgorithmPluginV1 *api_ = nullptr;
    mutable bool faulted_ = false;
};

class PluginDetectorAdapter final : public ct::acq::IDetector {
public:
    PluginDetectorAdapter(PluginManager *owner,
                          QString pluginId,
                          QString vendor,
                          QString version,
                          const CtDetectorPluginV1 *api)
        : owner_(owner),
          pluginId_(std::move(pluginId)),
          vendor_(std::move(vendor)),
          version_(std::move(version)),
          api_(api) {
        hostApi_.struct_size = sizeof(CtPluginHostApi);
        hostApi_.host_ctx = nullptr;
        hostApi_.log = &hostLogCallback;
        hostApi_.is_canceled = &hostDetNeverCanceled;
        hostApi_.report_progress = &hostDetNoopProgress;

        if (api_ && api_->create) {
            bool fault = false;
            inst_ = sehDetCreate(api_->create, &hostApi_, &fault);
            if (fault) {
                faulted_ = true;
                if (owner_) {
                    owner_->markPluginFaulted(pluginId_, QStringLiteral("探测器插件初始化异常"));
                }
            }
        }
    }

    ~PluginDetectorAdapter() override { invalidateAndDrain(); }

    void invalidateAndDrain() {
        const CtDetectorPluginV1 *savedApi = nullptr;
        void *savedInst = nullptr;
        {
            std::unique_lock<std::mutex> lock(gateMutex_);
            closing_ = true;
            gateCv_.wait(lock, [this]() { return activeCalls_ == 0; });
            savedApi = api_;
            savedInst = inst_;
            inst_ = nullptr;
            api_ = nullptr;
            owner_ = nullptr;
        }
        if (savedApi && savedApi->destroy && savedInst) {
            sehDetVoid(savedApi->destroy, savedInst);
        }
    }

    ct::acq::DetectorId detectorId() const noexcept override {
        return ct::acq::DetectorId::D4343;
    }

    ct::acq::DetectorSnapshot snapshot() const override {
        CallLease lease(this);
        std::lock_guard<std::mutex> lock(ioMutex_);
        ct::acq::DetectorSnapshot snap;
        snap.identity.logicalId = pluginId_.toStdString();
        snap.identity.vendor = vendor_.toStdString();
        snap.identity.model = (lease.api && lease.api->device_model)
                                  ? std::string(lease.api->device_model)
                                  : pluginId_.toStdString();
        snap.identity.sdkOrFirmwareVersion = version_.toStdString();
        snap.identity.simulated = true;
        snap.updatedAt = ct::acq::SteadyClock::now();
        snap.quality = ct::acq::DataQuality::Fresh;
        snap.activeConfig = lastCfg_;
        if (!lease.active) {
            snap.connection = ct::acq::ConnectionState::Faulted;
            return snap;
        }
        if (lease.api->get_status) {
            CtDetectorStatus st{};
            st.struct_size = sizeof(CtDetectorStatus);
            const int32_t rc = sehInvokeDet(lease.api->get_status, lease.inst, &st);
            if (rc == CT_PLUGIN_ERR_FAULT) {
                markFaulted();
                snap.connection = ct::acq::ConnectionState::Faulted;
                return snap;
            }
            if (rc == CT_PLUGIN_OK) {
                snap.connection = st.faulted ? ct::acq::ConnectionState::Faulted
                                             : (st.connected ? ct::acq::ConnectionState::Connected
                                                             : ct::acq::ConnectionState::Disconnected);
                snap.acquiring = (st.acquiring != 0);
                snap.receivedCount = st.frames_captured;
                snap.deliveredCount = st.frames_captured;
            }
        }
        return snap;
    }

    ct::acq::CommandResult connect() override {
        CallLease lease(this);
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (!lease.active || !lease.api->connect) {
            return ct::acq::CommandResult::failed(ct::acq::ErrorInfo::make(
                ct::acq::ErrorCategory::HardwareFault, pluginId_.toStdString(),
                "connect", "探测器插件不可用"));
        }
        char err[256]{};
        const int32_t rc = sehInvokeDet(lease.api->connect, lease.inst, err, sizeof(err));
        if (rc == CT_PLUGIN_ERR_FAULT) {
            markFaulted();
            if (lease.owner) lease.owner->markPluginFaulted(pluginId_, QStringLiteral("connect SEH 故障"));
            return ct::acq::CommandResult::failed(ct::acq::ErrorInfo::make(
                ct::acq::ErrorCategory::HardwareFault, pluginId_.toStdString(),
                "connect", "探测器插件触发异常已隔离"));
        }
        if (rc != CT_PLUGIN_OK) {
            return ct::acq::CommandResult::failed(ct::acq::ErrorInfo::make(
                ct::acq::ErrorCategory::Transport, pluginId_.toStdString(),
                "connect", err[0] ? err : "连接探测器插件失败"));
        }
        return ct::acq::CommandResult::success();
    }

    ct::acq::CommandResult disconnect() override {
        CallLease lease(this);
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (lease.active && lease.api->disconnect) {
            (void)sehInvokeDet(lease.api->disconnect, lease.inst);
        }
        return ct::acq::CommandResult::success();
    }

    ct::acq::CommandResult configure(const ct::acq::DetectorConfigureParams &params,
                                     const ct::acq::CommandRequest &req) override {
        CallLease lease(this);
        std::lock_guard<std::mutex> lock(ioMutex_);
        lastCfg_ = params;
        if (!lease.active || !lease.api->configure) {
            return ct::acq::CommandResult::failed(ct::acq::ErrorInfo::make(
                ct::acq::ErrorCategory::NotReady, pluginId_.toStdString(),
                "configure", "探测器插件未就绪"), req.commandId);
        }
        CtDetectorConfig cfg{
            static_cast<uint32_t>(sizeof(CtDetectorConfig)),
            params.rateHz > 0.0 ? (1000.0 / params.rateHz) : 50.0,
            1.0,
            1,
            256,
            192,
            16};
        char err[256]{};
        const int32_t rc = sehInvokeDet(lease.api->configure, lease.inst, &cfg, err, sizeof(err));
        if (rc == CT_PLUGIN_ERR_FAULT) {
            markFaulted();
            return ct::acq::CommandResult::failed(ct::acq::ErrorInfo::make(
                ct::acq::ErrorCategory::HardwareFault, pluginId_.toStdString(),
                "configure", "探测器插件触发异常已隔离"), req.commandId);
        }
        return rc == CT_PLUGIN_OK
                   ? ct::acq::CommandResult::success(req.commandId)
                   : ct::acq::CommandResult::failed(ct::acq::ErrorInfo::make(
                         ct::acq::ErrorCategory::Protocol, pluginId_.toStdString(),
                         "configure", err[0] ? err : "配置探测器插件失败"), req.commandId);
    }

    ct::acq::CommandResult prepare(const ct::acq::CommandRequest &req) override {
        return ct::acq::CommandResult::success(req.commandId);
    }

    ct::acq::CommandResult start(std::uint64_t epoch,
                                 const ct::acq::CommandRequest &req) override {
        CallLease lease(this);
        std::lock_guard<std::mutex> lock(ioMutex_);
        epoch_ = epoch;
        if (!lease.active || !lease.api->start) {
            return ct::acq::CommandResult::failed(ct::acq::ErrorInfo::make(
                ct::acq::ErrorCategory::NotReady, pluginId_.toStdString(),
                "start", "探测器插件未就绪"), req.commandId);
        }
        char err[256]{};
        const int32_t rc = sehInvokeDet(lease.api->start, lease.inst, static_cast<uint64_t>(epoch), err, sizeof(err));
        if (rc == CT_PLUGIN_ERR_FAULT) {
            markFaulted();
            return ct::acq::CommandResult::failed(ct::acq::ErrorInfo::make(
                ct::acq::ErrorCategory::HardwareFault, pluginId_.toStdString(),
                "start", "探测器启动触发异常已隔离"), req.commandId);
        }
        return rc == CT_PLUGIN_OK
                   ? ct::acq::CommandResult::success(req.commandId)
                   : ct::acq::CommandResult::failed(ct::acq::ErrorInfo::make(
                         ct::acq::ErrorCategory::HardwareFault, pluginId_.toStdString(),
                         "start", err[0] ? err : "启动探测器插件失败"), req.commandId);
    }

    ct::acq::CommandResult softwareTrigger(const ct::acq::CommandRequest &req) override {
        CallLease lease(this);
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (!lease.active || !lease.api->trigger) {
            return ct::acq::CommandResult::failed(ct::acq::ErrorInfo::make(
                ct::acq::ErrorCategory::NotReady, pluginId_.toStdString(),
                "trigger", "探测器插件未就绪"), req.commandId);
        }
        char err[256]{};
        const int32_t rc = sehInvokeDet(lease.api->trigger, lease.inst, ++triggerCounter_, err, sizeof(err));
        return rc == CT_PLUGIN_OK
                   ? ct::acq::CommandResult::success(req.commandId)
                   : ct::acq::CommandResult::failed(ct::acq::ErrorInfo::make(
                         ct::acq::ErrorCategory::HardwareFault, pluginId_.toStdString(),
                         "trigger", err[0] ? err : "触发采帧失败"), req.commandId);
    }

    ct::acq::CommandResult onHardwareTrigger(std::uint64_t triggerId, double, double, double) override {
        ct::acq::CommandRequest req;
        req.commandId = triggerId;
        return softwareTrigger(req);
    }

    ct::acq::CommandResult stop(std::uint64_t commandId) override {
        CallLease lease(this);
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (lease.active && lease.api->stop) {
            (void)sehInvokeDet(lease.api->stop, lease.inst);
        }
        return ct::acq::CommandResult::success(commandId);
    }

    std::optional<ct::acq::ImageFrame> pollFrame(std::chrono::milliseconds timeout) override {
        CallLease lease(this);
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (!lease.active || !lease.api->poll_frame) return std::nullopt;
        CtDetectorFrame frame{};
        frame.struct_size = sizeof(CtDetectorFrame);
        char err[256]{};
        const int32_t rc = sehInvokeDet(lease.api->poll_frame, lease.inst,
                                        static_cast<int32_t>(timeout.count()),
                                        &frame, err, sizeof(err));
        const auto releaseGuard = qScopeGuard([&frame]() {
            if (frame.release_fn) {
                sehDetVoid(frame.release_fn, frame.release_ctx);
            }
        });
        if (rc == CT_PLUGIN_ERR_FAULT) {
            markFaulted();
            if (lease.owner) lease.owner->markPluginFaulted(pluginId_, QStringLiteral("poll_frame SEH 故障"));
            return std::nullopt;
        }
        if (rc != CT_PLUGIN_OK || !frame.pixels || frame.width <= 0 || frame.height <= 0) {
            return std::nullopt;
        }
        const int w = frame.width;
        const int h = frame.height;
        auto buf = std::make_shared<std::vector<std::uint16_t>>(
            static_cast<std::size_t>(w) * static_cast<std::size_t>(h));
        if (frame.format == CT_PIXEL_GRAY16) {
            const auto *base = static_cast<const std::uint8_t *>(frame.pixels);
            const std::size_t rowBytes = static_cast<std::size_t>(w) * 2;
            const std::size_t stride = frame.stride_bytes >= rowBytes ? frame.stride_bytes : rowBytes;
            for (int y = 0; y < h; ++y) {
                std::memcpy(buf->data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w),
                            base + static_cast<std::size_t>(y) * stride,
                            rowBytes);
            }
        } else if (frame.format == CT_PIXEL_GRAY8) {
            const auto *base = static_cast<const std::uint8_t *>(frame.pixels);
            const std::size_t stride = frame.stride_bytes >= static_cast<std::size_t>(w)
                                           ? frame.stride_bytes
                                           : static_cast<std::size_t>(w);
            for (int y = 0; y < h; ++y) {
                const auto *row = base + static_cast<std::size_t>(y) * stride;
                auto *dst = buf->data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
                for (int x = 0; x < w; ++x) dst[x] = static_cast<std::uint16_t>(row[x]) * 257u;
            }
        } else {
            return std::nullopt;
        }

        ct::acq::ImageFrame out;
        out.identity.runId = pluginId_.toStdString();
        out.identity.acquisitionEpoch = epoch_;
        out.identity.sequence = frame.frame_index;
        out.width = w;
        out.height = h;
        out.strideBytes = static_cast<std::size_t>(w) * 2;
        out.validBits = 16;
        out.format = ct::acq::PixelFormat::Mono16LittleEndian;
        out.timing.hostMonotonic = ct::acq::SteadyClock::now();
        out.valid = true;
        out.pixels = std::move(buf);
        return out;
    }

    std::optional<ct::acq::LineBlock> pollLineBlock(std::chrono::milliseconds) override {
        return std::nullopt;
    }

    ct::acq::CommandResult runInternalCalibration(bool, int, const ct::acq::CommandRequest &req) override {
        return ct::acq::CommandResult::rejected(ct::acq::ErrorInfo::make(
            ct::acq::ErrorCategory::CapabilityUnsupported, pluginId_.toStdString(),
            "runInternalCalibration", "插件探测器未声明内部校准"), req.commandId);
    }

    ct::acq::CommandResult confirmCalibrationXRay(bool) override {
        return ct::acq::CommandResult::success();
    }

private:
    struct CallLease {
        const PluginDetectorAdapter *self = nullptr;
        const CtDetectorPluginV1 *api = nullptr;
        void *inst = nullptr;
        PluginManager *owner = nullptr;
        bool active = false;

        explicit CallLease(const PluginDetectorAdapter *d) : self(d) {
            std::lock_guard<std::mutex> lock(self->gateMutex_);
            if (!self->closing_ && !self->faulted_ && self->api_ && self->inst_) {
                api = self->api_;
                inst = self->inst_;
                owner = self->owner_;
                ++self->activeCalls_;
                active = true;
            }
        }
        ~CallLease() {
            if (!active) return;
            std::lock_guard<std::mutex> lock(self->gateMutex_);
            --self->activeCalls_;
            if (self->activeCalls_ == 0 && self->closing_) {
                self->gateCv_.notify_all();
            }
        }
    };

    void markFaulted() const noexcept {
        std::lock_guard<std::mutex> lock(gateMutex_);
        faulted_ = true;
    }

    mutable std::mutex gateMutex_;
    mutable std::condition_variable gateCv_;
    mutable std::size_t activeCalls_ = 0;
    bool closing_ = false;
    mutable std::mutex ioMutex_;
    PluginManager *owner_ = nullptr;
    QString pluginId_;
    QString vendor_;
    QString version_;
    const CtDetectorPluginV1 *api_ = nullptr;
    void *inst_ = nullptr;
    CtPluginHostApi hostApi_{};
    ct::acq::DetectorConfigureParams lastCfg_{};
    std::uint64_t epoch_ = 0;
    std::uint64_t triggerCounter_ = 0;
    mutable bool faulted_ = false;
};

} // namespace

struct PluginManager::LoadedModule {
    QString id;
    QString kind;
    std::unique_ptr<QLibrary> library;
    std::shared_ptr<PluginAlgorithmAdapter> algoAdapter;
    std::shared_ptr<PluginDetectorAdapter> detectorAdapter;
};

QString pluginStateLabel(PluginState state) {
    switch (state) {
    case PluginState::Loaded: return QStringLiteral("已加载");
    case PluginState::DisabledByAdmin: return QStringLiteral("管理员已禁用");
    case PluginState::BlockedByAllowlist: return QStringLiteral("白名单拦截");
    case PluginState::RejectedSignature: return QStringLiteral("校验拒绝");
    case PluginState::RejectedAbiMismatch: return QStringLiteral("ABI 不兼容");
    case PluginState::LoadFailed: return QStringLiteral("加载失败");
    case PluginState::Faulted: return QStringLiteral("异常已隔离");
    }
    return QStringLiteral("未知");
}

PluginManager &PluginManager::instance() {
    static PluginManager mgr;
    return mgr;
}

PluginManager::PluginManager() = default;

PluginManager::~PluginManager() {
    unloadAll(nullptr);
}

void PluginManager::unloadAll(ct::acq::DeviceManager *devices) {
    std::vector<std::unique_ptr<LoadedModule>> mods;
    ct::acq::DeviceManager *devTarget = devices;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        mods = std::move(modules_);
        modules_.clear();
        records_.clear();
        if (!devTarget) devTarget = boundDevices_;
        boundDevices_ = nullptr;
        boundAlarms_ = nullptr;
    }

    auto &filterReg = ct::proc::ImageFilterRegistry::instance();
    for (auto &mod : mods) {
        if (!mod) continue;
        if (mod->algoAdapter) {
            (void)filterReg.unregisterAlgorithm(mod->id);
            mod->algoAdapter->invalidateAndDrain();
            mod->algoAdapter.reset();
        }
        if (mod->detectorAdapter) {
            if (devTarget) {
                devTarget->unregisterPluginDetector(mod->id.toStdString());
            }
            mod->detectorAdapter->invalidateAndDrain();
            mod->detectorAdapter.reset();
        }
        if (mod->library && mod->library->isLoaded()) {
            mod->library->unload();
        }
        mod->library.reset();
    }
}

void PluginManager::scanAndLoad(const PluginHostConfig &config,
                                ct::acq::DeviceManager *devices,
                                ct::acq::AlarmAuditService *alarms) {
    unloadAll(devices);

    {
        std::lock_guard<std::mutex> lock(mutex_);
        lastConfig_ = config;
        boundDevices_ = devices;
        boundAlarms_ = alarms;
    }

    QStringList manifestPaths;
    for (const auto &dirPath : config.directories) {
        if (dirPath.empty()) continue;
        const QDir root(QString::fromStdWString(dirPath.wstring()));
        if (!root.exists()) continue;

        if (root.exists(QStringLiteral("manifest.json"))) {
            const QString cand = QFileInfo(root.filePath(QStringLiteral("manifest.json"))).canonicalFilePath();
            if (!cand.isEmpty() && !manifestPaths.contains(cand)) manifestPaths << cand;
        }
        const auto subdirs = root.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
        for (const auto &sub : subdirs) {
            const QDir subDir(sub.absoluteFilePath());
            if (subDir.exists(QStringLiteral("manifest.json"))) {
                const QString cand = QFileInfo(subDir.filePath(QStringLiteral("manifest.json"))).canonicalFilePath();
                if (!cand.isEmpty() && !manifestPaths.contains(cand)) manifestPaths << cand;
            }
        }
    }

    for (const QString &manifestPath : manifestPaths) {
        PluginRecord rec;
        rec.manifestPath = manifestPath;

        QFile mf(manifestPath);
        if (!mf.open(QIODevice::ReadOnly)) {
            rec.id = QFileInfo(manifestPath).dir().dirName();
            rec.name = rec.id;
            rec.state = PluginState::LoadFailed;
            rec.message = QStringLiteral("无法读取 manifest.json");
            std::lock_guard<std::mutex> lock(mutex_);
            records_.push_back(std::move(rec));
            continue;
        }

        QJsonParseError perr{};
        const QJsonDocument doc = QJsonDocument::fromJson(mf.readAll(), &perr);
        if (perr.error != QJsonParseError::NoError || !doc.isObject()) {
            rec.id = QFileInfo(manifestPath).dir().dirName();
            rec.name = rec.id;
            rec.state = PluginState::LoadFailed;
            rec.message = QStringLiteral("manifest.json 格式无效: %1").arg(perr.errorString());
            std::lock_guard<std::mutex> lock(mutex_);
            records_.push_back(std::move(rec));
            continue;
        }

        const QJsonObject obj = doc.object();
        const int fmtVer = obj.value(QStringLiteral("formatVersion")).toInt(0);
        rec.id = obj.value(QStringLiteral("id")).toString().trimmed();
        rec.name = obj.value(QStringLiteral("name")).toString().trimmed();
        rec.version = obj.value(QStringLiteral("version")).toString(QStringLiteral("0.0.0")).trimmed();
        rec.vendor = obj.value(QStringLiteral("vendor")).toString().trimmed();
        rec.kind = obj.value(QStringLiteral("kind")).toString().trimmed().toLower();
        rec.description = obj.value(QStringLiteral("description")).toString().trimmed();
        rec.abiMajor = obj.value(QStringLiteral("abiMajor")).toInt(-1);
        rec.abiMinor = obj.value(QStringLiteral("abiMinor")).toInt(-1);
        const QString arch = obj.value(QStringLiteral("architecture")).toString().trimmed().toLower();
        const QString libRel = obj.value(QStringLiteral("library")).toString().trimmed();
        rec.expectedSha256 = obj.value(QStringLiteral("sha256")).toString().trimmed().toLower();
        if (rec.name.isEmpty()) rec.name = rec.id;

        if (fmtVer != 1 || rec.id.isEmpty() ||
            (rec.kind != QStringLiteral("algorithm") && rec.kind != QStringLiteral("detector"))) {
            rec.state = PluginState::LoadFailed;
            rec.message = QStringLiteral("manifest.json 缺少必填字段或 formatVersion != 1");
            std::lock_guard<std::mutex> lock(mutex_);
            records_.push_back(std::move(rec));
            continue;
        }
        if (arch != QStringLiteral("x64")) {
            rec.state = PluginState::RejectedAbiMismatch;
            rec.message = QStringLiteral("仅支持 x64 架构插件（声明: %1）").arg(arch);
            std::lock_guard<std::mutex> lock(mutex_);
            records_.push_back(std::move(rec));
            continue;
        }
        if (rec.abiMajor != static_cast<int>(CT_PLUGIN_ABI_MAJOR) ||
            rec.abiMinor < 0 ||
            rec.abiMinor > static_cast<int>(CT_PLUGIN_ABI_MINOR)) {
            rec.state = PluginState::RejectedAbiMismatch;
            rec.message = QStringLiteral("清单声明 ABI %1.%2 与宿主 %3.%4 不兼容")
                              .arg(rec.abiMajor)
                              .arg(rec.abiMinor)
                              .arg(CT_PLUGIN_ABI_MAJOR)
                              .arg(CT_PLUGIN_ABI_MINOR);
            std::lock_guard<std::mutex> lock(mutex_);
            records_.push_back(std::move(rec));
            continue;
        }

        const QDir pluginDir = QFileInfo(manifestPath).dir();
        if (!isSafeRelativeLibraryPath(libRel, pluginDir, &rec.libraryPath)) {
            rec.state = PluginState::RejectedSignature;
            rec.message = QStringLiteral("非法的插件库相对路径: %1").arg(libRel);
            std::lock_guard<std::mutex> lock(mutex_);
            records_.push_back(std::move(rec));
            continue;
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);
            const bool dup = std::any_of(records_.begin(), records_.end(),
                                         [&](const PluginRecord &r) { return r.id == rec.id; });
            if (dup) {
                rec.state = PluginState::LoadFailed;
                rec.message = QStringLiteral("重复的插件 ID: %1").arg(rec.id);
                records_.push_back(std::move(rec));
                continue;
            }
        }

        rec.disabledInSettings = config.disabledIds.contains(rec.id);
        if (rec.disabledInSettings) {
            rec.state = PluginState::DisabledByAdmin;
            rec.message = QStringLiteral("已被管理员禁用");
            std::lock_guard<std::mutex> lock(mutex_);
            records_.push_back(std::move(rec));
            continue;
        }

        if (config.enforceAllowlist && !config.allowedIds.contains(rec.id)) {
            rec.state = PluginState::BlockedByAllowlist;
            rec.message = QStringLiteral("未列入 hardware.json 授权白名单");
            if (alarms) {
                alarms->recordAudit(ct::acq::UserRole::Admin, "Plugin", rec.id.toStdString(), {},
                                    0, "loadPlugin", rec.message.toStdString(), false);
            }
            std::lock_guard<std::mutex> lock(mutex_);
            records_.push_back(std::move(rec));
            continue;
        }

        if (!QFileInfo::exists(rec.libraryPath)) {
            rec.state = PluginState::LoadFailed;
            rec.message = QStringLiteral("找不到插件动态库: %1").arg(libRel);
            std::lock_guard<std::mutex> lock(mutex_);
            records_.push_back(std::move(rec));
            continue;
        }

        if (!computeFileSha256Hex(rec.libraryPath, &rec.actualSha256)) {
            rec.state = PluginState::LoadFailed;
            rec.message = QStringLiteral("无法读取插件动态库计算 SHA-256");
            std::lock_guard<std::mutex> lock(mutex_);
            records_.push_back(std::move(rec));
            continue;
        }
        if (config.requireSha256 && rec.expectedSha256.isEmpty()) {
            rec.state = PluginState::RejectedSignature;
            rec.message = QStringLiteral("策略强制要求 sha256 但清单未提供");
            std::lock_guard<std::mutex> lock(mutex_);
            records_.push_back(std::move(rec));
            continue;
        }
        if (!rec.expectedSha256.isEmpty()) {
            if (!isValidSha256Hex(rec.expectedSha256) || rec.expectedSha256 != rec.actualSha256) {
                rec.state = PluginState::RejectedSignature;
                rec.message = QStringLiteral("SHA-256 校验不匹配，拒绝加载");
                if (alarms) {
                    alarms->recordAudit(ct::acq::UserRole::Admin, "Plugin", rec.id.toStdString(), {},
                                        0, "verifySha256", rec.message.toStdString(), false);
                }
                std::lock_guard<std::mutex> lock(mutex_);
                records_.push_back(std::move(rec));
                continue;
            }
        }

        auto lib = std::make_unique<QLibrary>(rec.libraryPath);
        if (!lib->load()) {
            rec.state = PluginState::LoadFailed;
            rec.message = QStringLiteral("QLibrary 加载失败: %1").arg(lib->errorString());
            std::lock_guard<std::mutex> lock(mutex_);
            records_.push_back(std::move(rec));
            continue;
        }

        auto entryFn = reinterpret_cast<CtPluginGetDescriptorFn>(lib->resolve(CT_PLUGIN_ENTRY_SYMBOL));
        if (!entryFn) {
            lib->unload();
            rec.state = PluginState::LoadFailed;
            rec.message = QStringLiteral("未导出 C ABI 入口符号 %1").arg(QLatin1String(CT_PLUGIN_ENTRY_SYMBOL));
            std::lock_guard<std::mutex> lock(mutex_);
            records_.push_back(std::move(rec));
            continue;
        }

        const CtPluginDescriptor *desc = nullptr;
        const int32_t descRc = sehGetDescriptor(entryFn, &desc);
        if (descRc != CT_PLUGIN_OK || !desc || desc->struct_size < sizeof(CtPluginDescriptor)) {
            lib->unload();
            rec.state = (descRc == CT_PLUGIN_ERR_FAULT) ? PluginState::Faulted : PluginState::LoadFailed;
            rec.message = QStringLiteral("插件描述符无效或导出调用发生异常");
            std::lock_guard<std::mutex> lock(mutex_);
            records_.push_back(std::move(rec));
            continue;
        }

        const int dllMajor = static_cast<int>((desc->abi_version >> 16) & 0xFFFFu);
        const int dllMinor = static_cast<int>(desc->abi_version & 0xFFFFu);
        rec.abiMajor = dllMajor;
        rec.abiMinor = dllMinor;
        if (dllMajor != static_cast<int>(CT_PLUGIN_ABI_MAJOR) ||
            dllMinor > static_cast<int>(CT_PLUGIN_ABI_MINOR)) {
            lib->unload();
            rec.state = PluginState::RejectedAbiMismatch;
            rec.message = QStringLiteral("DLL ABI %1.%2 与宿主 %3.%4 不兼容")
                              .arg(dllMajor)
                              .arg(dllMinor)
                              .arg(CT_PLUGIN_ABI_MAJOR)
                              .arg(CT_PLUGIN_ABI_MINOR);
            std::lock_guard<std::mutex> lock(mutex_);
            records_.push_back(std::move(rec));
            continue;
        }

        auto mod = std::make_unique<LoadedModule>();
        mod->id = rec.id;
        mod->kind = rec.kind;
        mod->library = std::move(lib);

        if (rec.kind == QStringLiteral("algorithm")) {
            const auto *algoApi = static_cast<const CtAlgorithmPluginV1 *>(desc->api_table);
            if (desc->kind != CT_PLUGIN_KIND_ALGORITHM || !algoApi ||
                algoApi->struct_size < sizeof(CtAlgorithmPluginV1) || !algoApi->execute) {
                mod->library->unload();
                rec.state = PluginState::LoadFailed;
                rec.message = QStringLiteral("算法插件 API 表结构无效");
                std::lock_guard<std::mutex> lock(mutex_);
                records_.push_back(std::move(rec));
                continue;
            }
            mod->algoAdapter = std::make_shared<PluginAlgorithmAdapter>(
                this, rec.id, rec.name, rec.description, algoApi);
            ct::proc::ImageFilterRegistry::instance().registerAlgorithm(mod->algoAdapter);
            rec.loaded = true;
            rec.state = PluginState::Loaded;
            rec.message = QStringLiteral("已挂载至滤波注册表");
        } else {
            const auto *detApi = static_cast<const CtDetectorPluginV1 *>(desc->api_table);
            if (desc->kind != CT_PLUGIN_KIND_DETECTOR || !detApi ||
                detApi->struct_size < sizeof(CtDetectorPluginV1) ||
                !detApi->create || !detApi->destroy || !detApi->poll_frame) {
                mod->library->unload();
                rec.state = PluginState::LoadFailed;
                rec.message = QStringLiteral("探测器插件 API 表结构无效");
                std::lock_guard<std::mutex> lock(mutex_);
                records_.push_back(std::move(rec));
                continue;
            }
            mod->detectorAdapter = std::make_shared<PluginDetectorAdapter>(
                this, rec.id, rec.vendor, rec.version, detApi);
            if (devices) {
                (void)devices->registerPluginDetector(rec.id.toStdString(), mod->detectorAdapter);
            }
            rec.loaded = true;
            rec.state = PluginState::Loaded;
            rec.message = devices ? QStringLiteral("已受控挂载至设备管理器")
                                  : QStringLiteral("已加载（独立模式）");
        }

        if (alarms) {
            alarms->recordAudit(ct::acq::UserRole::Admin, "Plugin", rec.id.toStdString(), {},
                                0, "loadPlugin", rec.message.toStdString(), true);
        }
        ct::logging::info("plugin", "Loaded {} plugin {} v{} ({})",
                          rec.kind.toStdString(), rec.id.toStdString(),
                          rec.version.toStdString(), rec.libraryPath.toStdString());

        std::lock_guard<std::mutex> lock(mutex_);
        records_.push_back(std::move(rec));
        modules_.push_back(std::move(mod));
    }
}

std::vector<PluginRecord> PluginManager::records() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return records_;
}

PluginRecord PluginManager::record(const QString &pluginId) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto &r : records_) {
        if (r.id == pluginId) return r;
    }
    return {};
}

PluginHostConfig PluginManager::lastConfig() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return lastConfig_;
}

bool PluginManager::setPluginEnabled(const QString &pluginId,
                                     bool enabled,
                                     ct::security::UserAuthService *auth,
                                     ct::acq::AlarmAuditService *alarms,
                                     QString *error) {
    const QString trimmed = pluginId.trimmed();
    if (trimmed.isEmpty()) {
        if (error) *error = QStringLiteral("插件 ID 不能为空");
        return false;
    }
    if (auth && !auth->hasPermission(ct::security::Permission::ManagePlugins)) {
        const QString msg = QStringLiteral("权限拒绝：仅管理员（Admin）可启用或禁用外部插件");
        if (alarms) {
            alarms->recordAudit(auth->currentRole(), "RBAC", trimmed.toStdString(), {},
                                0, enabled ? "enablePlugin" : "disablePlugin",
                                msg.toStdString(), false);
        }
        if (error) *error = msg;
        return false;
    }

    auto &settings = AppSettings::instance();
    QStringList disabled = settings.disabledPluginIds();
    if (enabled) {
        disabled.removeAll(trimmed);
    } else if (!disabled.contains(trimmed)) {
        disabled.append(trimmed);
    }
    settings.setDisabledPluginIds(disabled);
    settings.save();

    {
        std::lock_guard<std::mutex> lock(mutex_);
        lastConfig_.disabledIds = disabled;
        for (auto &r : records_) {
            if (r.id == trimmed) {
                r.disabledInSettings = !enabled;
                if (!enabled && r.state != PluginState::DisabledByAdmin) {
                    r.message = QStringLiteral("已标记禁用，重启应用后生效");
                } else if (enabled && r.disabledInSettings == false) {
                    r.message = QStringLiteral("已标记启用，重启应用后生效");
                }
            }
        }
        restartRequired_ = true;
    }

    if (alarms) {
        const auto role = auth ? auth->currentRole() : ct::acq::UserRole::Admin;
        alarms->recordAudit(role, "Plugin", trimmed.toStdString(), {}, 0,
                            enabled ? "enablePlugin" : "disablePlugin",
                            enabled ? "已启用插件（需重启生效）" : "已禁用插件（需重启生效）", true);
    }
    return true;
}

void PluginManager::markPluginFaulted(const QString &pluginId, const QString &reason) {
    ct::acq::AlarmAuditService *alarms = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto &r : records_) {
            if (r.id == pluginId) {
                r.state = PluginState::Faulted;
                r.loaded = false;
                r.message = reason;
                break;
            }
        }
        alarms = boundAlarms_;
    }
    ct::logging::error("plugin", "Plugin {} fault isolated: {}",
                       pluginId.toStdString(), reason.toStdString());
    if (alarms) {
        alarms->raiseAlarm(ct::acq::AlarmSeverity::Critical, pluginId.toStdString(),
                           {}, 0, 950, reason.toStdString());
    }
}

} // namespace ct::plugins
