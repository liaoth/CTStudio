#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "OpcUaMotionController.h"
#include <gtest/gtest.h>
#include <open62541/server.h>
#include <open62541/server_config_default.h>
#include <open62541/plugin/accesscontrol_default.h>
#include <open62541/plugin/create_certificate.h>
#include <open62541/plugin/log_stdout.h>
#include <QFile>
#include <QTemporaryDir>
#include <QUuid>
#include <atomic>
#include <cstring>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_map>
#ifdef _WIN32
#include <windows.h>
#include <wincred.h>
#endif

using namespace ct::acq;
namespace {
struct Identity {
    UA_ByteString key=UA_BYTESTRING_NULL,cert=UA_BYTESTRING_NULL;
    explicit Identity(const char *uri) {
        UA_String subject=UA_STRING_STATIC("CN=CTStudio isolated TLS test");
        std::string uriText=std::string("URI:")+uri;
        UA_String san[]={UA_STRING(const_cast<char *>(uriText.c_str())),UA_STRING_STATIC("DNS:localhost"),UA_STRING_STATIC("IP:127.0.0.1")};
        auto *params=UA_KeyValueMap_new();UA_UInt16 bits=2048;
        UA_KeyValueMap_setScalar(params,UA_QUALIFIEDNAME(0,const_cast<char *>("key-size-bits")),&bits,&UA_TYPES[UA_TYPES_UINT16]);
        const auto rc=UA_CreateCertificate(UA_Log_Stdout,&subject,1,san,3,UA_CERTIFICATEFORMAT_DER,params,&key,&cert);
        UA_KeyValueMap_delete(params);
        if(rc!=UA_STATUSCODE_GOOD) throw std::runtime_error("TLS test identity generation failed");
    }
    ~Identity() {UA_ByteString_clear(&key);UA_ByteString_clear(&cert);}
    static void save(const QString &path,const UA_ByteString &value) {
        QFile f(path);if(!f.open(QIODevice::WriteOnly) || f.write(reinterpret_cast<const char *>(value.data),static_cast<qint64>(value.length))!=static_cast<qint64>(value.length))
            throw std::runtime_error("TLS fixture write failed");
    }
};
class TlsServer {
    UA_Server *server_=nullptr;std::atomic<bool> running_{true};std::thread thread_;
    mutable std::mutex obsMutex_;
    UA_UInt32 encryptedChannelId_=0;
    SteadyClock::time_point encryptedChannelOpenedAt_{};
    SteadyClock::time_point lastRenewalAt_{};
    SteadyClock::time_point pauseStartedAt_{};
    SteadyClock::time_point pauseEndedAt_{};
    unsigned encryptedChannelOpens_=0;
    unsigned channelRenewals_=0;
    unsigned encryptedChannelCloses_=0;
    unsigned sessionActivations_=0;
    unsigned sessionDeactivations_=0;
    std::string firstErrorLog_;

    static std::mutex &registryMutex() {
        static std::mutex m;
        return m;
    }
    static std::unordered_map<UA_Server *, TlsServer *> &registry() {
        static std::unordered_map<UA_Server *, TlsServer *> map;
        return map;
    }
    static void onSecureChannelNotification(UA_Server *server,
                                            UA_ApplicationNotificationType type,
                                            const UA_KeyValueMap payload) {
        TlsServer *self=nullptr;
        {
            std::lock_guard<std::mutex> lk(registryMutex());
            const auto it=registry().find(server);
            if(it!=registry().end()) self=it->second;
        }
        if(!self) return;
        const auto *chId=static_cast<const UA_UInt32 *>(
            UA_KeyValueMap_getScalar(&payload,UA_QUALIFIEDNAME(0,const_cast<char *>("securechannel-id")),
                                     &UA_TYPES[UA_TYPES_UINT32]));
        const auto *secMode=static_cast<const UA_MessageSecurityMode *>(
            UA_KeyValueMap_getScalar(&payload,UA_QUALIFIEDNAME(0,const_cast<char *>("security-mode")),
                                     &UA_TYPES[UA_TYPES_MESSAGESECURITYMODE]));
        const auto now=SteadyClock::now();
        std::lock_guard<std::mutex> lk(self->obsMutex_);
        if(type==UA_APPLICATIONNOTIFICATIONTYPE_SECURECHANNEL_OPENED) {
            if(secMode && *secMode==UA_MESSAGESECURITYMODE_SIGNANDENCRYPT) {
                const UA_UInt32 id=chId?*chId:0u;
                if(self->encryptedChannelOpens_==0 || (id!=0 && id!=self->encryptedChannelId_)) {
                    self->encryptedChannelId_=id;
                    self->encryptedChannelOpenedAt_=now;
                    ++self->encryptedChannelOpens_;
                } else {
                    ++self->channelRenewals_;
                    self->lastRenewalAt_=now;
                }
            }
        } else if(type==UA_APPLICATIONNOTIFICATIONTYPE_SECURECHANNEL_CLOSED) {
            if(chId && self->encryptedChannelId_!=0 && *chId==self->encryptedChannelId_) {
                ++self->encryptedChannelCloses_;
            }
        }
    }
    static void onSessionNotification(UA_Server *server,
                                      UA_ApplicationNotificationType type,
                                      const UA_KeyValueMap) {
        TlsServer *self=nullptr;
        {
            std::lock_guard<std::mutex> lk(registryMutex());
            const auto it=registry().find(server);
            if(it!=registry().end()) self=it->second;
        }
        if(!self) return;
        std::lock_guard<std::mutex> lk(self->obsMutex_);
        if(type==UA_APPLICATIONNOTIFICATIONTYPE_SESSION_ACTIVATED) {
            ++self->sessionActivations_;
        } else if(type==UA_APPLICATIONNOTIFICATIONTYPE_SESSION_DEACTIVATED ||
                  type==UA_APPLICATIONNOTIFICATIONTYPE_SESSION_CLOSED) {
            ++self->sessionDeactivations_;
        }
    }
    static void onServerLog(void *context, UA_LogLevel level, UA_LogCategory category,
                            const char *msg, va_list args) {
        auto *self=static_cast<TlsServer *>(context);
        if(self && msg) {
            if(category==UA_LOGCATEGORY_SECURECHANNEL &&
               (std::strstr(msg,"renewed")!=nullptr || std::strstr(msg,"Renewing")!=nullptr)) {
                const auto now=SteadyClock::now();
                std::lock_guard<std::mutex> lk(self->obsMutex_);
                // Avoid double-counting if notification callback already recorded this renewal within 50ms.
                if(self->lastRenewalAt_==SteadyClock::time_point{} ||
                   now-self->lastRenewalAt_>std::chrono::milliseconds(50)) {
                    ++self->channelRenewals_;
                    self->lastRenewalAt_=now;
                }
            }
            if(level>=UA_LOGLEVEL_ERROR) {
                std::lock_guard<std::mutex> lk(self->obsMutex_);
                if(self->firstErrorLog_.empty()) {
                    self->firstErrorLog_=msg;
                }
            }
        }
        if(level>=UA_LOGLEVEL_ERROR) {
            UA_Log_Stdout->log(UA_Log_Stdout->context,level,category,msg,args);
        }
    }
    static void clearServerLog(UA_Logger *logger) {
        delete logger;
    }

public:
    std::string endpoint;
    std::atomic<int> pauseMs{0};

    struct ChannelObservation {
        SteadyClock::time_point encryptedChannelOpenedAt{};
        SteadyClock::time_point lastRenewalAt{};
        SteadyClock::time_point pauseStartedAt{};
        SteadyClock::time_point pauseEndedAt{};
        unsigned encryptedChannelOpens=0;
        unsigned channelRenewals=0;
        unsigned encryptedChannelCloses=0;
        unsigned sessionActivations=0;
        unsigned sessionDeactivations=0;
        std::string firstErrorLog;
    };

    ChannelObservation observation() const {
        std::lock_guard<std::mutex> lk(obsMutex_);
        return {encryptedChannelOpenedAt_,lastRenewalAt_,pauseStartedAt_,pauseEndedAt_,
                encryptedChannelOpens_,channelRenewals_,encryptedChannelCloses_,
                sessionActivations_,sessionDeactivations_,firstErrorLog_};
    }

    TlsServer(const Identity &serverIdentity,const Identity &clientIdentity,UA_UInt32 tokenLifetime=600000) {
        static std::atomic<unsigned> port{49110};const auto p=static_cast<UA_UInt16>(port.fetch_add(1));
        UA_ServerConfig config{};
        auto *logger=new UA_Logger{&TlsServer::onServerLog,this,&TlsServer::clearServerLog};
        config.logging=logger;
        auto rc=UA_ServerConfig_setDefaultWithSecurityPolicies(&config,p,&serverIdentity.cert,&serverIdentity.key,
            &clientIdentity.cert,1,nullptr,0,nullptr,0);
        if(rc!=UA_STATUSCODE_GOOD) throw std::runtime_error("TLS fixture configuration failed");
        config.maxSecurityTokenLifetime=tokenLifetime;
        config.secureChannelNotificationCallback=&TlsServer::onSecureChannelNotification;
        config.sessionNotificationCallback=&TlsServer::onSessionNotification;
        UA_String_clear(&config.applicationDescription.applicationUri);
        config.applicationDescription.applicationUri=UA_STRING_ALLOC("urn:ctstudio:test:motion");
        endpoint="opc.tcp://127.0.0.1:"+std::to_string(p);
        UA_Array_delete(config.serverUrls,config.serverUrlsSize,&UA_TYPES[UA_TYPES_STRING]);
        config.serverUrls=static_cast<UA_String *>(UA_Array_new(1,&UA_TYPES[UA_TYPES_STRING]));config.serverUrlsSize=1;
        config.serverUrls[0]=UA_STRING_ALLOC(endpoint.c_str());
        UA_UsernamePasswordLogin login{UA_STRING_STATIC("tester"),UA_STRING_STATIC("tls-test-only")};
        if(config.accessControl.clear) config.accessControl.clear(&config.accessControl);
        if(UA_AccessControl_default(&config,true,nullptr,1,&login)!=UA_STATUSCODE_GOOD) throw std::runtime_error("TLS fixture login failed");
        server_=UA_Server_newWithConfig(&config);UA_Server_addNamespace(server_,"urn:BeckhoffAutomation:Ua:PLC1");
        {
            std::lock_guard<std::mutex> lk(registryMutex());
            registry()[server_]=this;
        }
        if(UA_Server_run_startup(server_)!=UA_STATUSCODE_GOOD) {
            std::lock_guard<std::mutex> lk(registryMutex());
            registry().erase(server_);
            throw std::runtime_error("TLS fixture startup failed");
        }
        thread_=std::thread([this]{while(running_.load()){const auto delay=pauseMs.exchange(0);if(delay>0) {
            const auto pStart=SteadyClock::now();
            std::this_thread::sleep_for(std::chrono::milliseconds(delay));
            const auto pEnd=SteadyClock::now();
            std::lock_guard<std::mutex> lk(obsMutex_);
            pauseStartedAt_=pStart;
            pauseEndedAt_=pEnd;
        }
            UA_Server_run_iterate(server_,false);std::this_thread::sleep_for(std::chrono::milliseconds(2));}});
    }
    ~TlsServer() {
        running_=false;
        if(thread_.joinable()) thread_.join();
        if(server_) {
            UA_Server_run_shutdown(server_);
            {
                std::lock_guard<std::mutex> lk(registryMutex());
                registry().erase(server_);
            }
            UA_Server_delete(server_);
        }
    }
};

TEST(OpcMotionTls,SecureChannelRenewalSurvivesDelayWithoutReplacingSession) {
    QTemporaryDir dir;Identity serverIdentity("urn:ctstudio:test:motion"),clientIdentity("urn:CTStudio:MotionClient");
    TlsServer server(serverIdentity,clientIdentity,2000);
    Identity::save(dir.filePath("server.der"),serverIdentity.cert);Identity::save(dir.filePath("client.der"),clientIdentity.cert);Identity::save(dir.filePath("key.der"),clientIdentity.key);
    OpcUaMotionOptions options;options.endpointUrl=server.endpoint;options.expectedServerUri="urn:ctstudio:test:motion";options.anonymousAuthentication=true;
    options.clientCertificate=dir.filePath("client.der").toStdWString();options.clientPrivateKey=dir.filePath("key.der").toStdWString();options.trustedServerCertificate=dir.filePath("server.der").toStdWString();
    OpcUaMotionController motion(options);ASSERT_TRUE(motion.connect().ok());const auto epoch=motion.snapshot().connectionEpoch;
    const auto start=SteadyClock::now();bool delayed=false;std::int64_t maxLatency=0;
    SteadyClock::time_point pauseAnchor{};
    unsigned renewalsBeforePause=0;
    bool recordedFailure=false;
    std::string failureDiag;

    auto formatDiag=[&](const MotionSnapshot &st) {
        const auto obs=server.observation();
        const auto ms=[&](SteadyClock::time_point tp) -> long long {
            return tp==SteadyClock::time_point{} ? -1LL
                : std::chrono::duration_cast<std::chrono::milliseconds>(tp-start).count();
        };
        std::ostringstream oss;
        oss<<"elapsedMs="<<ms(SteadyClock::now())
           <<" conn="<<static_cast<int>(st.connection)
           <<" epoch="<<st.connectionEpoch<<" (expected "<<epoch<<")"
           <<" lastErr="<<st.lastError.message<<" (ua=0x"<<std::hex<<st.lastError.nativeCode<<std::dec<<")"
           <<" chOpenMs="<<ms(obs.encryptedChannelOpenedAt)
           <<" anchorMs="<<ms(pauseAnchor)
           <<" lastRenewMs="<<ms(obs.lastRenewalAt)
           <<" pauseStartMs="<<ms(obs.pauseStartedAt)
           <<" pauseEndMs="<<ms(obs.pauseEndedAt)
           <<" renewals="<<obs.channelRenewals
           <<" chClosed="<<obs.encryptedChannelCloses
           <<" sessAct="<<obs.sessionActivations
           <<" sessDeact="<<obs.sessionDeactivations
           <<" serverErr=\""<<obs.firstErrorLog<<"\"";
        return oss.str();
    };

    while(SteadyClock::now()-start<std::chrono::milliseconds(6500)) {
        // Synchronize the 650 ms server stall to an observable SecureChannel renewal event
        // (starting a fresh 2000 ms token lifetime without connect() handshake skew), so the
        // pause deterministically straddles the 75% renewal mark (~1500 ms) while leaving
        // ~350 ms headroom before the 2000 ms hard SecurityToken timeout.
        const auto obs=server.observation();
        if(!delayed && obs.channelRenewals>=1 && obs.lastRenewalAt!=SteadyClock::time_point{}) {
            if(pauseAnchor==SteadyClock::time_point{}) {
                pauseAnchor=obs.lastRenewalAt;
                renewalsBeforePause=obs.channelRenewals;
            }
            if(SteadyClock::now()-pauseAnchor>=std::chrono::milliseconds(1000)) {
                server.pauseMs=650;
                delayed=true;
            }
        }
        const auto state=motion.snapshot();
        if((state.connection!=ConnectionState::Connected || state.connectionEpoch!=epoch) && !recordedFailure) {
            recordedFailure=true;
            failureDiag=formatDiag(state);
        }
        EXPECT_EQ(state.connection,ConnectionState::Connected)<<failureDiag;
        EXPECT_EQ(state.connectionEpoch,epoch)<<failureDiag;
        maxLatency=std::max(maxLatency,state.lastReadLatencyMs);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    const auto finalObs=server.observation();
    EXPECT_TRUE(delayed)<<formatDiag(motion.snapshot());
    EXPECT_GT(finalObs.channelRenewals,renewalsBeforePause)<<formatDiag(motion.snapshot());
    EXPECT_EQ(finalObs.encryptedChannelCloses,0u)<<formatDiag(motion.snapshot());
    EXPECT_EQ(finalObs.sessionDeactivations,0u)<<formatDiag(motion.snapshot());
    EXPECT_GT(maxLatency,300)<<formatDiag(motion.snapshot());
    EXPECT_EQ(motion.snapshot().readTimeoutCount,0u)<<formatDiag(motion.snapshot());
}

TEST(OpcMotionTls,EncryptedAnonymousAndPinnedCertificateWithoutInventedAxisStatus) {
    QTemporaryDir dir;ASSERT_TRUE(dir.isValid());
    Identity serverIdentity("urn:ctstudio:test:motion"),clientIdentity("urn:CTStudio:MotionClient"),wrongIdentity("urn:ctstudio:test:wrong");
    TlsServer server(serverIdentity,clientIdentity);
    Identity::save(dir.filePath("server.der"),serverIdentity.cert);Identity::save(dir.filePath("client.der"),clientIdentity.cert);
    Identity::save(dir.filePath("key.der"),clientIdentity.key);Identity::save(dir.filePath("wrong.der"),wrongIdentity.cert);
    OpcUaMotionOptions options;options.endpointUrl=server.endpoint;options.expectedServerUri="urn:ctstudio:test:motion";
    options.anonymousAuthentication=true;options.clientCertificate=dir.filePath("client.der").toStdWString();
    options.clientPrivateKey=dir.filePath("key.der").toStdWString();options.trustedServerCertificate=dir.filePath("server.der").toStdWString();
    {OpcUaMotionController motion(options);ASSERT_TRUE(motion.connect().ok());
     EXPECT_EQ(motion.snapshot().connection,ConnectionState::Connected);EXPECT_FALSE(motion.snapshot().axis(AxisId::TX)->ready);
     EXPECT_FALSE(motion.snapshot().plcSafety.motionAllowed());EXPECT_TRUE(motion.disconnect().ok());}
    options.trustedServerCertificate=dir.filePath("wrong.der").toStdWString();
    {OpcUaMotionController motion(options);EXPECT_FALSE(motion.connect().ok());EXPECT_NE(motion.snapshot().connection,ConnectionState::Connected);}
}

#ifdef _WIN32
TEST(OpcMotionTls,UsernameCredentialsComeFromWindowsVaultAndFailureNeverFallsBackToAnonymous) {
    QTemporaryDir dir;ASSERT_TRUE(dir.isValid());
    Identity serverIdentity("urn:ctstudio:test:motion"),clientIdentity("urn:CTStudio:MotionClient");TlsServer server(serverIdentity,clientIdentity);
    Identity::save(dir.filePath("server.der"),serverIdentity.cert);Identity::save(dir.filePath("client.der"),clientIdentity.cert);Identity::save(dir.filePath("key.der"),clientIdentity.key);
    OpcUaMotionOptions options;options.endpointUrl=server.endpoint;options.expectedServerUri="urn:ctstudio:test:motion";
    const auto target=QStringLiteral("CTStudio/tests/OPCUA/")+QUuid::createUuid().toString(QUuid::WithoutBraces);
    options.credentialTarget=target.toStdString();options.clientCertificate=dir.filePath("client.der").toStdWString();
    options.clientPrivateKey=dir.filePath("key.der").toStdWString();options.trustedServerCertificate=dir.filePath("server.der").toStdWString();
    struct Cleanup {QString target;~Cleanup(){CredDeleteW(reinterpret_cast<LPCWSTR>(target.utf16()),CRED_TYPE_GENERIC,0);}} cleanup{target};
    std::string error;ASSERT_TRUE(storeMotionCredential(options.credentialTarget,"tester","tls-test-only",error));
    {OpcUaMotionController motion(options);ASSERT_TRUE(motion.connect().ok());EXPECT_TRUE(motion.disconnect().ok());}
    ASSERT_TRUE(storeMotionCredential(options.credentialTarget,"tester","incorrect-test-password",error));
    {OpcUaMotionController motion(options);EXPECT_FALSE(motion.connect().ok());EXPECT_NE(motion.snapshot().connection,ConnectionState::Connected);}
}
#endif
}
