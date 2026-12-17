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
#include <thread>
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
    UA_Server *server_;std::atomic<bool> running_{true};std::thread thread_;
public:
    std::string endpoint;
    std::atomic<int> pauseMs{0};
    TlsServer(const Identity &serverIdentity,const Identity &clientIdentity,UA_UInt32 tokenLifetime=600000) {
        static std::atomic<unsigned> port{49110};const auto p=static_cast<UA_UInt16>(port.fetch_add(1));
        UA_ServerConfig config{};
        config.logging=UA_Log_Stdout_new(UA_LOGLEVEL_ERROR);
        auto rc=UA_ServerConfig_setDefaultWithSecurityPolicies(&config,p,&serverIdentity.cert,&serverIdentity.key,
            &clientIdentity.cert,1,nullptr,0,nullptr,0);
        if(rc!=UA_STATUSCODE_GOOD) throw std::runtime_error("TLS fixture configuration failed");
        config.maxSecurityTokenLifetime=tokenLifetime;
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
        if(UA_Server_run_startup(server_)!=UA_STATUSCODE_GOOD) throw std::runtime_error("TLS fixture startup failed");
        thread_=std::thread([this]{while(running_.load()){const auto delay=pauseMs.exchange(0);if(delay>0) std::this_thread::sleep_for(std::chrono::milliseconds(delay));
            UA_Server_run_iterate(server_,false);std::this_thread::sleep_for(std::chrono::milliseconds(2));}});
    }
    ~TlsServer() {running_=false;thread_.join();UA_Server_run_shutdown(server_);UA_Server_delete(server_);}
};

TEST(OpcMotionTls,SecureChannelRenewalSurvivesDelayWithoutReplacingSession) {
    QTemporaryDir dir;Identity serverIdentity("urn:ctstudio:test:motion"),clientIdentity("urn:CTStudio:MotionClient");
    TlsServer server(serverIdentity,clientIdentity,2000);
    Identity::save(dir.filePath("server.der"),serverIdentity.cert);Identity::save(dir.filePath("client.der"),clientIdentity.cert);Identity::save(dir.filePath("key.der"),clientIdentity.key);
    OpcUaMotionOptions options;options.endpointUrl=server.endpoint;options.expectedServerUri="urn:ctstudio:test:motion";options.anonymousAuthentication=true;
    options.clientCertificate=dir.filePath("client.der").toStdWString();options.clientPrivateKey=dir.filePath("key.der").toStdWString();options.trustedServerCertificate=dir.filePath("server.der").toStdWString();
    OpcUaMotionController motion(options);ASSERT_TRUE(motion.connect().ok());const auto epoch=motion.snapshot().connectionEpoch;
    const auto start=SteadyClock::now();bool delayed=false;std::int64_t maxLatency=0;
    while(SteadyClock::now()-start<std::chrono::milliseconds(6500)) {
        if(!delayed && SteadyClock::now()-start>std::chrono::milliseconds(1200)) {server.pauseMs=650;delayed=true;}
        const auto state=motion.snapshot();EXPECT_EQ(state.connection,ConnectionState::Connected);EXPECT_EQ(state.connectionEpoch,epoch);
        maxLatency=std::max(maxLatency,state.lastReadLatencyMs);std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    EXPECT_GT(maxLatency,300);EXPECT_EQ(motion.snapshot().readTimeoutCount,0u);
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
