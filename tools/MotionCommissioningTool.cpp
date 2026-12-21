#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "acquisition/AcquisitionRuntime.h"
#include <open62541/client_config_default.h>
#include <open62541/plugin/log_stdout.h>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTextStream>
#include <algorithm>
#include <future>
#include <iostream>
#include <thread>

using namespace ct::acq;
namespace {
QString uaText(const UA_String &s) {return QString::fromUtf8(reinterpret_cast<const char *>(s.data),static_cast<qsizetype>(s.length));}
void print(const QJsonObject &o) {std::cout<<QJsonDocument(o).toJson(QJsonDocument::Compact).toStdString()<<std::endl;}
int discover(const QString &url,const QString &path) {
    auto *client=UA_Client_new();auto *config=UA_Client_getConfig(client);config->timeout=3000;
    size_t count=0;UA_EndpointDescription *endpoints=nullptr;
    const auto rc=UA_Client_getEndpoints(client,url.toUtf8().constData(),&count,&endpoints);
    QByteArray certificate;QJsonArray found;
    if(rc==UA_STATUSCODE_GOOD) for(size_t i=0;i<count;++i) {
        const auto &e=endpoints[i];
        found.push_back(QJsonObject{{"url",uaText(e.endpointUrl)},{"applicationUri",uaText(e.server.applicationUri)},
            {"securityMode",static_cast<int>(e.securityMode)},{"policy",uaText(e.securityPolicyUri)}});
        if(e.securityMode==UA_MESSAGESECURITYMODE_SIGNANDENCRYPT &&
           uaText(e.securityPolicyUri)==QStringLiteral("http://opcfoundation.org/UA/SecurityPolicy#Basic256Sha256") &&
           uaText(e.server.applicationUri)==QStringLiteral("urn:BeckhoffAutomation:TcOpcUaServer")) {
            QByteArray bytes(reinterpret_cast<const char *>(e.serverCertificate.data),static_cast<qsizetype>(e.serverCertificate.length));
            if(!certificate.isEmpty() && certificate!=bytes) {certificate.clear();break;}
            certificate=bytes;
        }
    }
    UA_Array_delete(endpoints,count,&UA_TYPES[UA_TYPES_ENDPOINTDESCRIPTION]);UA_Client_delete(client);
    print({{"operation","discovery"},{"status",QString::fromLatin1(UA_StatusCode_name(rc))},{"endpoints",found}});
    if(rc!=UA_STATUSCODE_GOOD || certificate.isEmpty()) return 2;
    QFile file(path);
    if(file.exists()) {
        if(!file.open(QIODevice::ReadOnly) || file.readAll()!=certificate) {print({{"error","Existing certificate differs; explicit certificate review is required"}});return 3;}
    } else {
        QDir().mkpath(QFileInfo(path).absolutePath());
        if(!file.open(QIODevice::WriteOnly) || file.write(certificate)!=certificate.size()) return 4;
    }
    print({{"certificate",path},{"sha256",QString::fromLatin1(QCryptographicHash::hash(certificate,QCryptographicHash::Sha256).toHex())}});return 0;
}
QJsonObject signal(const PlcSignalState &s) {
    return {{"node",QString::fromStdString(s.node)},{"value",s.fresh()?QJsonValue(*s.value):QJsonValue()},
            {"quality",QString::fromLatin1(toString(s.quality))},{"error",QString::fromStdString(s.error)}};
}
void readback(const MotionSnapshot &s) {
    QJsonArray axes;
    for(auto id:kManualAxes) {
        auto *a=s.axis(id);if(!a) continue;
        axes.push_back(QJsonObject{{"axis",QString::fromLatin1(toString(id))},{"configured",a->configured},{"position",a->position},{"displayAngleDeg",a->displayAngleDeg},
            {"ready",a->ready},{"moving",a->moving},{"fault",a->faulted},{"faultCode",QString::fromStdString(a->faultCode)},
            {"homed",a->homed},{"quality",QString::fromLatin1(toString(a->quality))},{"stoppedConfirmed",a->stopConfirmed},
            {"detail",QString::fromStdString(a->statusDetail)}});
    }
    print({{"operation","readback"},{"axes",axes},{"door",signal(s.plcSafety.doorClosed)},
        {"connected",s.connection==ConnectionState::Connected},{"connectionEpoch",static_cast<qint64>(s.connectionEpoch)},
        {"readTimeoutCount",static_cast<qint64>(s.readTimeoutCount)},{"lastReadLatencyMs",static_cast<qint64>(s.lastReadLatencyMs)},
        {"emergencyStopReleased",signal(s.plcSafety.emergencyStopReleased)},{"interlock",signal(s.plcSafety.interlockReady)},
        {"coupled",s.szDzCoupled},{"couplingAvailable",s.szDzCouplingAvailable},
        {"couplingBlockReason",QString::fromStdString(s.szDzCouplingBlockReason)}});
}
int report(const CommandResult &r,const char *operation) {
    print({{"operation",QString::fromLatin1(operation)},{"ok",r.ok()},
        {"category",QString::fromLatin1(toString(r.error.category))},{"code",r.error.nativeCode},{"message",QString::fromStdString(r.error.message)}});
    return r.ok()?0:5;
}
}
int main(int argc,char **argv) {
    QCoreApplication app(argc,argv);QCoreApplication::setApplicationName(QStringLiteral("CTStudioMotionCommissioning"));
    const auto args=app.arguments();
    if(args.size()==5 && args[1]==QStringLiteral("--discover") && args[3]==QStringLiteral("--certificate-output"))
        return discover(args[2],args[4]);
    if(args.size()<3 || args[1]!=QStringLiteral("--config")) {
        std::cerr<<"Usage: MotionCommissioningTool --config hardware.json [--read-only [--observe-seconds 60] | --tx-roundtrip --field-observer-ready]\n";return 1;
    }
    RuntimeOptions options;const auto path=std::filesystem::path(args[2].toStdWString());
    auto loaded=loadHardwareConfigFile(path,options);if(!loaded.ok()) return report(loaded,"loadConfig");
    if(!options.motionOpcUa) return 1;
    const bool actuate=args.contains(QStringLiteral("--tx-roundtrip"));
    if(actuate && !args.contains(QStringLiteral("--field-observer-ready"))) {std::cerr<<"Field observer confirmation is required\n";return 1;}
    if(!actuate) options.motionOpcUa->controlEnabled=false;
    options.projectRoot=path.parent_path()/"commissioning"/"project";
    options.authStorePath=path.parent_path()/"commissioning"/"security"/"users.json";
    AcquisitionRuntime runtime(options);
    if(actuate) {
        const auto user=qEnvironmentVariable("CTSTUDIO_COMMISSION_USER");
        auto password=qEnvironmentVariable("CTSTUDIO_COMMISSION_PASSWORD");
        if(user.isEmpty() || password.isEmpty()) {std::cerr<<"Provide the local CTStudio account using the commissioning environment variables\n";return 1;}
        const auto result=runtime.auth().authenticate(user.toStdString(),password.toStdString());password.fill(QChar(0));
        if(!result.ok || result.mustChangePassword) {std::cerr<<"Local CTStudio account authentication failed\n";return 1;}
    }
    auto connected=runtime.devices().connectMotionOnly();if(!connected.ok()) return report(connected,"connect");
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const auto before=runtime.motionAdapter().snapshot();readback(before);
    if(!actuate) {
        const int observeIndex=args.indexOf(QStringLiteral("--observe-seconds"));
        if(observeIndex<0) return 0;
        bool valid=false;
        const int seconds=args.value(observeIndex+1).toInt(&valid);
        if(!valid || seconds<1 || seconds>3600) {
            std::cerr<<"Observation duration must be between 1 and 3600 seconds\n";return 1;
        }
        const auto start=SteadyClock::now(),end=start+std::chrono::seconds(seconds);
        const bool tolerateStale=args.contains(QStringLiteral("--allow-transient-stale"));
        std::int64_t samples=0,maxAgeMs=0,staleSamples=0,lostSamples=0;
        auto nextReport=start+std::chrono::seconds(60);
        while(SteadyClock::now()<end) {
            const auto s=runtime.motionAdapter().snapshot();
            const auto age=std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now()-s.updatedAt).count();
            maxAgeMs=std::max(maxAgeMs,static_cast<std::int64_t>(age));++samples;
            bool good=s.connection==ConnectionState::Connected && s.quality==DataQuality::Fresh;
            for(auto id:kManualAxes) good=good && s.axis(id) && s.axis(id)->quality==DataQuality::Fresh;
            for(const auto *signalState:{&s.plcSafety.doorClosed,&s.plcSafety.doorKeyPermit,
                &s.plcSafety.emergencyStopReleased,&s.plcSafety.emergencyLimitReleased,&s.plcSafety.interlockReady})
                good=good && signalState->fresh();
            if(!good && tolerateStale) {
                ++staleSamples;if(s.connection!=ConnectionState::Connected) ++lostSamples;
            } else if(!good) {
                readback(s);
                print({{"operation","readOnlyObservation"},{"ok",false},{"samples",samples},
                    {"elapsedSeconds",std::chrono::duration<double>(SteadyClock::now()-start).count()},
                    {"maxUpdateAgeMs",maxAgeMs},{"code",s.lastError.nativeCode},
                    {"status",QString::fromLatin1(UA_StatusCode_name(static_cast<UA_StatusCode>(s.lastError.nativeCode)))},
                    {"message",QString::fromStdString(s.lastError.message)}});return 6;
            }
            if(SteadyClock::now()>=nextReport) {
                print({{"operation","readOnlyHeartbeat"},{"elapsedSeconds",std::chrono::duration<double>(SteadyClock::now()-start).count()},
                    {"connected",s.connection==ConnectionState::Connected},{"staleSamples",staleSamples},
                    {"readTimeoutCount",static_cast<qint64>(s.readTimeoutCount)},{"lastReadLatencyMs",static_cast<qint64>(s.lastReadLatencyMs)}});
                nextReport+=std::chrono::seconds(60);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        print({{"operation","readOnlyObservation"},{"ok",lostSamples==0},{"durationSeconds",seconds},
            {"samples",samples},{"maxUpdateAgeMs",maxAgeMs},{"staleSamples",staleSamples},{"lostSamples",lostSamples}});return lostSamples==0?0:6;
    }
    const auto *tx=before.axis(AxisId::TX);
    if(!tx || tx->quality!=DataQuality::Fresh || !tx->ready || !tx->homed || !before.plcSafety.motionAllowed()) return 6;
    // Fail if another mapped axis is moving; never start a concurrent test.
    for(auto id:kManualAxes) if(!before.axis(id)->stopConfirmed) return 6;
    auto stopped=runtime.devices().jogAxisStop(AxisId::TX);if(report(stopped,"verifyTxStop")!=0) return 6;
    const double initial=runtime.motionAdapter().snapshot().axis(AxisId::TX)->position;
    auto monitored=[&](std::function<CommandResult()> fn) {
        auto future=std::async(std::launch::async,std::move(fn));bool unexpected=false;
        while(future.wait_for(std::chrono::milliseconds(25))!=std::future_status::ready) {
            const auto s=runtime.motionAdapter().snapshot();
            for(auto id:kManualAxes) {
                const auto *a=s.axis(id);
                if(!a || a->quality!=DataQuality::Fresh || (id!=AxisId::TX && std::abs(a->position-before.axis(id)->position)>0.05) ||
                   (id==AxisId::TX && (a->position<initial-0.05 || a->position>initial+1.05))) unexpected=true;
            }
            if(unexpected) (void)runtime.devices().stopAllMotion();
        }
        auto result=future.get();
        if(unexpected) return CommandResult::failed(ErrorInfo::make(ErrorCategory::Interlock,"MOTION","commissioning","Unexpected axis displacement or invalid feedback"));
        return result;
    };
    auto outward=monitored([&]{return runtime.devices().moveAxisRelative(AxisId::TX,1.0,0.5);});
    if(report(outward,"txRelativePlus1mm")!=0) {readback(runtime.motionAdapter().snapshot());return 7;}
    auto back=monitored([&]{return runtime.devices().moveAxisAbsolute(AxisId::TX,initial,0.5);});
    if(report(back,"txAbsoluteReturn")!=0) {readback(runtime.motionAdapter().snapshot());return 8;}
    const auto after=runtime.motionAdapter().snapshot();readback(after);
    const bool passed=std::abs(after.axis(AxisId::TX)->position-initial)<=0.02 && after.axis(AxisId::TX)->stopConfirmed;
    print({{"operation","txRoundtripResult"},{"ok",passed},{"initial",initial},{"final",after.axis(AxisId::TX)->position},{"nominalTotalTravelMm",2.0}});
    return passed?0:9;
}
