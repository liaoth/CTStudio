#include "AppSettings.h"
#include "Logging.h"
#include "acquisition/AcquisitionRuntime.h"
#include "plugins/PluginManager.h"
#include "processing/ImageFilterFramework.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <future>
#include <thread>

namespace {

QString examplePluginsRoot() {
    return QString::fromUtf8(CT_EXAMPLE_PLUGINS_DIR);
}

QString abiMismatchDllPath() {
    return QString::fromUtf8(CT_TEST_ABI_MISMATCH_DLL);
}

bool stagePluginFolder(const QString &dstDirPath,
                       const QString &dllSrcPath,
                       const QString &dllName,
                       const QJsonObject &manifestObj) {
    QDir().mkpath(dstDirPath);
    const QString dllDst = QDir(dstDirPath).filePath(dllName);
    QFile::remove(dllDst);
    if (!QFile::copy(dllSrcPath, dllDst)) return false;

    QFile mf(QDir(dstDirPath).filePath(QStringLiteral("manifest.json")));
    if (!mf.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    mf.write(QJsonDocument(manifestObj).toJson(QJsonDocument::Indented));
    return mf.flush();
}

bool stageBuiltExample(const QString &subName,
                       const QString &dllName,
                       const QString &destRoot,
                       QString *outDllDst = nullptr) {
    const QDir srcDir(QDir(examplePluginsRoot()).filePath(subName));
    const QString dllSrc = srcDir.filePath(dllName);
    const QString mfSrc = srcDir.filePath(QStringLiteral("manifest.json"));
    if (!QFileInfo::exists(dllSrc) || !QFileInfo::exists(mfSrc)) return false;

    const QString subDst = QDir(destRoot).filePath(subName);
    QDir().mkpath(subDst);
    const QString dllDst = QDir(subDst).filePath(dllName);
    const QString mfDst = QDir(subDst).filePath(QStringLiteral("manifest.json"));
    QFile::remove(dllDst);
    QFile::remove(mfDst);
    if (!QFile::copy(dllSrc, dllDst) || !QFile::copy(mfSrc, mfDst)) return false;
    if (outDllDst) *outDllDst = dllDst;
    return true;
}

QString sha256HexOfFile(const QString &filePath) {
    QFile f(filePath);
    if (!f.open(QIODevice::ReadOnly)) return {};
    QCryptographicHash h(QCryptographicHash::Sha256);
    if (!h.addData(&f)) return {};
    return QString::fromLatin1(h.result().toHex()).toLower();
}

} // namespace

TEST(CtPluginHost, AlgorithmPluginLoadsExecutesCancelsAndIsolatesFaults) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(stageBuiltExample(QStringLiteral("algo_gain_offset"),
                                  QStringLiteral("ct_plugin_algo_gain_offset.dll"),
                                  dir.path()));

    ct::plugins::PluginManager mgr;
    ct::plugins::PluginHostConfig cfg;
    cfg.directories.emplace_back(dir.path().toStdWString());
    mgr.scanAndLoad(cfg);

    const auto rec = mgr.record(QStringLiteral("com.ctstudio.example.gain_offset"));
    EXPECT_TRUE(rec.loaded) << rec.message.toStdString();
    EXPECT_EQ(rec.state, ct::plugins::PluginState::Loaded);
    EXPECT_EQ(rec.abiMajor, 1);

    auto algo = ct::proc::ImageFilterRegistry::instance().find(
        QStringLiteral("com.ctstudio.example.gain_offset"));
    ASSERT_NE(algo, nullptr);
    EXPECT_EQ(algo->parameterSchema().size(), 5u);

    // 1. Deterministic 16-bit execution: y = x * 2.0 + 100.0
    cv::Mat src16(32, 32, CV_16UC1, cv::Scalar(1500));
    ct::proc::FilterParameterMap params = algo->defaultParameters();
    params.insert(QStringLiteral("gain"), 2.0);
    params.insert(QStringLiteral("offset"), 100.0);
    params.insert(QStringLiteral("invert"), false);
    params.insert(QStringLiteral("delay_ms"), 0);
    params.insert(QStringLiteral("simulate_fault"), false);

    ct::proc::FilterExecutionContext ctx;
    const auto res = algo->execute(src16, params, ctx);
    ASSERT_TRUE(res.ok) << res.errorMessage.toStdString();
    EXPECT_EQ(res.outputMat.at<quint16>(0, 0), 3100u);

    // 2. Cooperative cancellation stops delay loop cleanly
    std::atomic<bool> cancelFlag{false};
    std::atomic<int> maxProgress{0};
    ct::proc::FilterExecutionContext cancelCtx;
    cancelCtx.cancel = &cancelFlag;
    cancelCtx.onProgress = [&maxProgress](int pct) {
        maxProgress.store(std::max(maxProgress.load(), pct));
    };
    params.insert(QStringLiteral("delay_ms"), 400);
    std::thread cancelThread([&cancelFlag]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        cancelFlag.store(true);
    });
    const auto t0 = std::chrono::steady_clock::now();
    const auto cancelRes = algo->execute(src16, params, cancelCtx);
    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - t0).count();
    cancelThread.join();
    EXPECT_TRUE(cancelRes.canceled);
    EXPECT_FALSE(cancelRes.ok);
    EXPECT_LT(elapsedMs, 350);

    // 3. SEH fault isolation: plugin raises OS exception -> caught & quarantined
    params.insert(QStringLiteral("delay_ms"), 0);
    params.insert(QStringLiteral("simulate_fault"), true);
    const auto faultRes = algo->execute(src16, params, ctx);
    EXPECT_FALSE(faultRes.ok);
    EXPECT_EQ(mgr.record(QStringLiteral("com.ctstudio.example.gain_offset")).state,
              ct::plugins::PluginState::Faulted);

    // Subsequent call refuses execution after quarantine
    params.insert(QStringLiteral("simulate_fault"), false);
    const auto postFaultRes = algo->execute(src16, params, ctx);
    EXPECT_FALSE(postFaultRes.ok);

    mgr.unloadAll();
    EXPECT_EQ(ct::proc::ImageFilterRegistry::instance().find(
        QStringLiteral("com.ctstudio.example.gain_offset")), nullptr);
}

TEST(CtPluginHost, DetectorPluginBridgesToDeviceManagerAndObeysInterlockGate) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(stageBuiltExample(QStringLiteral("device_sim_detector"),
                                  QStringLiteral("ct_plugin_sim_detector.dll"),
                                  dir.path()));

    const auto root = std::filesystem::path(dir.path().toStdWString());
    ct::acq::RuntimeOptions opts;
    opts.projectRoot = root / L"proj";
    opts.authStorePath = root / L"sec" / L"users.json";
    ct::acq::AcquisitionRuntime runtime(opts);

    ct::plugins::PluginManager mgr;
    ct::plugins::PluginHostConfig cfg;
    cfg.directories.emplace_back(dir.path().toStdWString());
    mgr.scanAndLoad(cfg, &runtime.devices(), &runtime.alarms());

    const auto rec = mgr.record(QStringLiteral("com.ctstudio.example.sim_detector"));
    EXPECT_TRUE(rec.loaded) << rec.message.toStdString();
    ASSERT_NE(runtime.devices().pluginDetector("com.ctstudio.example.sim_detector"), nullptr);

    // Nominal interlock gate: acquires 256x192 Mono16 frame cleanly
    ct::acq::ImageFrame frame;
    const auto okRes = runtime.devices().acquirePluginDetectorFrame(
        "com.ctstudio.example.sim_detector", std::chrono::milliseconds(500), &frame);
    ASSERT_TRUE(okRes.ok()) << okRes.error.message;
    EXPECT_TRUE(frame.valid);
    EXPECT_EQ(frame.width, 256);
    EXPECT_EQ(frame.height, 192);
    ASSERT_NE(frame.pixels, nullptr);
    EXPECT_EQ(frame.pixels->size(), 256u * 192u);

    // Open safety door -> safety interlock trip -> MUST block plugin detector frame!
    runtime.safetyAdapter().setDoorClosedAndLocked(false);
    ct::acq::ImageFrame blockedFrame;
    const auto blockedRes = runtime.devices().acquirePluginDetectorFrame(
        "com.ctstudio.example.sim_detector", std::chrono::milliseconds(200), &blockedFrame);
    EXPECT_FALSE(blockedRes.ok());
    EXPECT_EQ(blockedRes.error.category, ct::acq::ErrorCategory::Interlock);

    mgr.unloadAll(&runtime.devices());
    EXPECT_EQ(runtime.devices().pluginDetector("com.ctstudio.example.sim_detector"), nullptr);
}

TEST(CtPluginHost, SecurityRejectsAbiMismatchCorruptDllBadSha256AndUnlistedPlugin) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    // A. Real DLL with incompatible major ABI (CT_PLUGIN_ABI_MAJOR + 99)
    {
        QJsonObject m;
        m[QStringLiteral("formatVersion")] = 1;
        m[QStringLiteral("id")] = QStringLiteral("com.ctstudio.test.abi_mismatch");
        m[QStringLiteral("name")] = QStringLiteral("Bad ABI DLL");
        m[QStringLiteral("version")] = QStringLiteral("1.0.0");
        m[QStringLiteral("kind")] = QStringLiteral("algorithm");
        m[QStringLiteral("abiMajor")] = 1; // manifest lies as v1, DLL reports v100!
        m[QStringLiteral("abiMinor")] = 0;
        m[QStringLiteral("architecture")] = QStringLiteral("x64");
        m[QStringLiteral("library")] = QStringLiteral("ct_plugin_abi_mismatch.dll");
        ASSERT_TRUE(stagePluginFolder(
            QDir(dir.path()).filePath(QStringLiteral("01_abi_mismatch")),
            abiMismatchDllPath(), QStringLiteral("ct_plugin_abi_mismatch.dll"), m));
    }

    // B. Corrupt DLL (garbage non-PE bytes)
    {
        const QString corruptDir = QDir(dir.path()).filePath(QStringLiteral("02_corrupt"));
        QDir().mkpath(corruptDir);
        QFile badDll(QDir(corruptDir).filePath(QStringLiteral("corrupt.dll")));
        ASSERT_TRUE(badDll.open(QIODevice::WriteOnly));
        badDll.write("NOT_A_VALID_PE_DLL_IMAGE");
        badDll.close();

        QJsonObject m;
        m[QStringLiteral("formatVersion")] = 1;
        m[QStringLiteral("id")] = QStringLiteral("com.ctstudio.test.corrupt");
        m[QStringLiteral("name")] = QStringLiteral("Corrupt DLL");
        m[QStringLiteral("version")] = QStringLiteral("1.0.0");
        m[QStringLiteral("kind")] = QStringLiteral("algorithm");
        m[QStringLiteral("abiMajor")] = 1;
        m[QStringLiteral("abiMinor")] = 0;
        m[QStringLiteral("architecture")] = QStringLiteral("x64");
        m[QStringLiteral("library")] = QStringLiteral("corrupt.dll");
        QFile mf(QDir(corruptDir).filePath(QStringLiteral("manifest.json")));
        ASSERT_TRUE(mf.open(QIODevice::WriteOnly));
        mf.write(QJsonDocument(m).toJson());
    }

    // C. Path traversal attempt ("../algo_gain_offset/ct_plugin_algo_gain_offset.dll")
    {
        const QString travDir = QDir(dir.path()).filePath(QStringLiteral("03_traversal"));
        QDir().mkpath(travDir);
        QJsonObject m;
        m[QStringLiteral("formatVersion")] = 1;
        m[QStringLiteral("id")] = QStringLiteral("com.ctstudio.test.traversal");
        m[QStringLiteral("name")] = QStringLiteral("Traversal");
        m[QStringLiteral("version")] = QStringLiteral("1.0.0");
        m[QStringLiteral("kind")] = QStringLiteral("algorithm");
        m[QStringLiteral("abiMajor")] = 1;
        m[QStringLiteral("abiMinor")] = 0;
        m[QStringLiteral("architecture")] = QStringLiteral("x64");
        m[QStringLiteral("library")] = QStringLiteral("../01_abi_mismatch/ct_plugin_abi_mismatch.dll");
        QFile mf(QDir(travDir).filePath(QStringLiteral("manifest.json")));
        ASSERT_TRUE(mf.open(QIODevice::WriteOnly));
        mf.write(QJsonDocument(m).toJson());
    }

    // D. Bad SHA-256 on real gain_offset plugin
    const QString realDll = QDir(QDir(examplePluginsRoot()).filePath(QStringLiteral("algo_gain_offset")))
                                .filePath(QStringLiteral("ct_plugin_algo_gain_offset.dll"));
    {
        QJsonObject m;
        m[QStringLiteral("formatVersion")] = 1;
        m[QStringLiteral("id")] = QStringLiteral("com.ctstudio.test.badsha");
        m[QStringLiteral("name")] = QStringLiteral("Bad SHA");
        m[QStringLiteral("version")] = QStringLiteral("1.0.0");
        m[QStringLiteral("kind")] = QStringLiteral("algorithm");
        m[QStringLiteral("abiMajor")] = 1;
        m[QStringLiteral("abiMinor")] = 0;
        m[QStringLiteral("architecture")] = QStringLiteral("x64");
        m[QStringLiteral("library")] = QStringLiteral("ct_plugin_algo_gain_offset.dll");
        m[QStringLiteral("sha256")] = QString(64, QLatin1Char('0'));
        ASSERT_TRUE(stagePluginFolder(
            QDir(dir.path()).filePath(QStringLiteral("04_badsha")),
            realDll, QStringLiteral("ct_plugin_algo_gain_offset.dll"), m));
    }

    // E. Valid SHA-256 plugin blocked by allowlist
    const QString goodSha = sha256HexOfFile(realDll);
    ASSERT_EQ(goodSha.size(), 64);
    {
        QJsonObject m;
        m[QStringLiteral("formatVersion")] = 1;
        m[QStringLiteral("id")] = QStringLiteral("com.ctstudio.test.unlisted");
        m[QStringLiteral("name")] = QStringLiteral("Unlisted");
        m[QStringLiteral("version")] = QStringLiteral("1.0.0");
        m[QStringLiteral("kind")] = QStringLiteral("algorithm");
        m[QStringLiteral("abiMajor")] = 1;
        m[QStringLiteral("abiMinor")] = 0;
        m[QStringLiteral("architecture")] = QStringLiteral("x64");
        m[QStringLiteral("library")] = QStringLiteral("ct_plugin_algo_gain_offset.dll");
        m[QStringLiteral("sha256")] = goodSha;
        ASSERT_TRUE(stagePluginFolder(
            QDir(dir.path()).filePath(QStringLiteral("05_unlisted")),
            realDll, QStringLiteral("ct_plugin_algo_gain_offset.dll"), m));
    }

    ct::plugins::PluginManager mgr;
    ct::plugins::PluginHostConfig cfg;
    cfg.directories.emplace_back(dir.path().toStdWString());
    cfg.enforceAllowlist = true;
    cfg.allowedIds = {
        QStringLiteral("com.ctstudio.test.abi_mismatch"),
        QStringLiteral("com.ctstudio.test.corrupt"),
        QStringLiteral("com.ctstudio.test.traversal"),
        QStringLiteral("com.ctstudio.test.badsha")};
    mgr.scanAndLoad(cfg);

    EXPECT_EQ(mgr.record(QStringLiteral("com.ctstudio.test.abi_mismatch")).state,
              ct::plugins::PluginState::RejectedAbiMismatch);
    EXPECT_EQ(mgr.record(QStringLiteral("com.ctstudio.test.corrupt")).state,
              ct::plugins::PluginState::LoadFailed);
    EXPECT_EQ(mgr.record(QStringLiteral("com.ctstudio.test.traversal")).state,
              ct::plugins::PluginState::RejectedSignature);
    EXPECT_EQ(mgr.record(QStringLiteral("com.ctstudio.test.badsha")).state,
              ct::plugins::PluginState::RejectedSignature);
    EXPECT_EQ(mgr.record(QStringLiteral("com.ctstudio.test.unlisted")).state,
              ct::plugins::PluginState::BlockedByAllowlist);

    for (const auto &r : mgr.records()) {
        EXPECT_FALSE(r.loaded) << r.id.toStdString();
    }
}

TEST(CtPluginHost, RbacGatesPluginEnableDisableToAdminOnlyAndPersistsRestartFlag) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(stageBuiltExample(QStringLiteral("algo_gain_offset"),
                                  QStringLiteral("ct_plugin_algo_gain_offset.dll"),
                                  dir.path()));

    auto &settings = ct::AppSettings::instance();
    const QStringList savedDisabled = settings.disabledPluginIds();
    settings.setDisabledPluginIds({});
    settings.save();
    const auto restoreSettings = [&]() {
        settings.setDisabledPluginIds(savedDisabled);
        settings.save();
    };
    struct ScopeRestore {
        std::function<void()> fn;
        ~ScopeRestore() { fn(); }
    } cleanup{restoreSettings};

    const auto root = std::filesystem::path(dir.path().toStdWString());
    ct::acq::RuntimeOptions opts;
    opts.projectRoot = root / L"proj";
    opts.authStorePath = root / L"sec" / L"users.json";
    ct::acq::AcquisitionRuntime runtime(opts);

    ct::plugins::PluginManager mgr;
    ct::plugins::PluginHostConfig cfg;
    cfg.directories.emplace_back(dir.path().toStdWString());
    mgr.scanAndLoad(cfg, &runtime.devices(), &runtime.alarms());
    ASSERT_TRUE(mgr.record(QStringLiteral("com.ctstudio.example.gain_offset")).loaded);

    // Default operator cannot disable plugin
    QString err;
    EXPECT_FALSE(mgr.setPluginEnabled(QStringLiteral("com.ctstudio.example.gain_offset"),
                                      false, &runtime.auth(), &runtime.alarms(), &err));
    EXPECT_FALSE(mgr.restartRequired());

    // Admin authenticates, creates an engineer, verifies Engineer is ALSO denied
    ASSERT_TRUE(runtime.auth().authenticate("admin", "admin").ok);
    ASSERT_TRUE(runtime.auth().changePassword("admin", "admin", "AdminPlugin#2026").ok);
    std::string authErr;
    ASSERT_TRUE(runtime.auth().createUser(
        "eng1", "Engineer", "EngPass#2026",
        ct::acq::UserRole::MaintenanceEngineer, false, &authErr)) << authErr;

    ASSERT_TRUE(runtime.auth().authenticate("eng1", "EngPass#2026").ok);
    EXPECT_FALSE(mgr.setPluginEnabled(QStringLiteral("com.ctstudio.example.gain_offset"),
                                      false, &runtime.auth(), &runtime.alarms(), &err));

    // Re-auth as Admin -> disable succeeds, persists, sets restartRequired(), and blocks load on restart!
    ASSERT_TRUE(runtime.auth().authenticate("admin", "AdminPlugin#2026").ok);
    EXPECT_TRUE(mgr.setPluginEnabled(QStringLiteral("com.ctstudio.example.gain_offset"),
                                     false, &runtime.auth(), &runtime.alarms(), &err))
        << err.toStdString();
    EXPECT_TRUE(mgr.restartRequired());
    EXPECT_TRUE(settings.disabledPluginIds().contains(QStringLiteral("com.ctstudio.example.gain_offset")));

    cfg.disabledIds = settings.disabledPluginIds();
    mgr.scanAndLoad(cfg, &runtime.devices(), &runtime.alarms());
    EXPECT_EQ(mgr.record(QStringLiteral("com.ctstudio.example.gain_offset")).state,
              ct::plugins::PluginState::DisabledByAdmin);
    EXPECT_FALSE(mgr.record(QStringLiteral("com.ctstudio.example.gain_offset")).loaded);
    EXPECT_EQ(ct::proc::ImageFilterRegistry::instance().find(
        QStringLiteral("com.ctstudio.example.gain_offset")), nullptr);
}

TEST(CtPluginHost, HardwareConfigParsesPluginsBlockAndRollsBackOnError) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    const QString validPath = dir.filePath(QStringLiteral("hw_valid.json"));
    {
        QFile f(validPath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write(R"({
  "formatVersion": 1,
  "useRealHardware": false,
  "plugins": {
    "enforceAllowlist": true,
    "requireSha256": true,
    "allowedIds": ["com.ctstudio.example.gain_offset"],
    "directories": ["D:/custom/plugins"]
  }
})");
    }

    ct::acq::RuntimeOptions opts;
    const auto okRes = ct::acq::loadHardwareConfigFile(
        std::filesystem::path(validPath.toStdWString()), opts);
    ASSERT_TRUE(okRes.ok()) << okRes.error.message;
    EXPECT_TRUE(opts.plugins.enforceAllowlist);
    EXPECT_TRUE(opts.plugins.requireSha256);
    ASSERT_EQ(opts.plugins.allowedIds.size(), 1u);
    EXPECT_EQ(opts.plugins.allowedIds[0], "com.ctstudio.example.gain_offset");
    ASSERT_EQ(opts.plugins.directories.size(), 1u);

    // Invalid plugins block must leave prior valid options untouched!
    const QString badPath = dir.filePath(QStringLiteral("hw_bad.json"));
    {
        QFile f(badPath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write(R"({
  "formatVersion": 1,
  "useRealHardware": true,
  "plugins": {
    "enforceAllowlist": false,
    "allowedIds": [12345]
  }
})");
    }
    const auto badRes = ct::acq::loadHardwareConfigFile(
        std::filesystem::path(badPath.toStdWString()), opts);
    EXPECT_FALSE(badRes.ok());
    EXPECT_FALSE(opts.useRealHardware);
    EXPECT_TRUE(opts.plugins.enforceAllowlist);
    EXPECT_EQ(opts.plugins.allowedIds.size(), 1u);
}

TEST(CtPluginHost, UnloadAndRescanWaitForInFlightAlgorithmExecutionWithoutCrash) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(stageBuiltExample(QStringLiteral("algo_gain_offset"),
                                  QStringLiteral("ct_plugin_algo_gain_offset.dll"),
                                  dir.path()));

    ct::plugins::PluginManager mgr;
    ct::plugins::PluginHostConfig cfg;
    cfg.directories.emplace_back(dir.path().toStdWString());
    mgr.scanAndLoad(cfg);

    auto algo = ct::proc::ImageFilterRegistry::instance().find(
        QStringLiteral("com.ctstudio.example.gain_offset"));
    ASSERT_NE(algo, nullptr);

    cv::Mat src(64, 64, CV_16UC1, cv::Scalar(1000));
    auto params = algo->defaultParameters();
    params.insert(QStringLiteral("delay_ms"), 50);

    std::promise<void> enteredPromise;
    auto enteredFuture = enteredPromise.get_future();
    std::promise<void> releasePromise;
    auto releaseFuture = releasePromise.get_future().share();
    std::atomic<bool> signaled{false};

    ct::proc::FilterExecutionContext ctx;
    ctx.onProgress = [&](int) {
        if (!signaled.exchange(true, std::memory_order_acq_rel)) {
            enteredPromise.set_value();
            releaseFuture.wait();
        }
    };

    auto execFut = std::async(std::launch::async, [&]() {
        return algo->execute(src, params, ctx);
    });
    ASSERT_EQ(enteredFuture.wait_for(std::chrono::seconds(5)), std::future_status::ready);

    // Concurrent unloadAll MUST block until the in-flight DLL invocation exits!
    std::atomic<bool> unloadFinished{false};
    std::thread unloadThread([&]() {
        mgr.unloadAll();
        unloadFinished.store(true, std::memory_order_release);
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    EXPECT_FALSE(unloadFinished.load(std::memory_order_acquire));

    // New calls while unloading/closing must fail gracefully without invoking unloaded code.
    auto rejected = algo->execute(src, params, {});
    EXPECT_FALSE(rejected.ok);

    releasePromise.set_value();
    const auto res = execFut.get();
    EXPECT_TRUE(res.ok) << res.errorMessage.toStdString();
    unloadThread.join();
    EXPECT_TRUE(unloadFinished.load(std::memory_order_acquire));

    // Verify scanAndLoad rescan drain under the same concurrent pause condition.
    mgr.scanAndLoad(cfg);
    auto algo2 = ct::proc::ImageFilterRegistry::instance().find(
        QStringLiteral("com.ctstudio.example.gain_offset"));
    ASSERT_NE(algo2, nullptr);

    std::promise<void> enteredPromise2;
    auto enteredFuture2 = enteredPromise2.get_future();
    std::promise<void> releasePromise2;
    auto releaseFuture2 = releasePromise2.get_future().share();
    std::atomic<bool> signaled2{false};
    ct::proc::FilterExecutionContext ctx2;
    ctx2.onProgress = [&](int) {
        if (!signaled2.exchange(true, std::memory_order_acq_rel)) {
            enteredPromise2.set_value();
            releaseFuture2.wait();
        }
    };
    auto execFut2 = std::async(std::launch::async, [&]() {
        return algo2->execute(src, params, ctx2);
    });
    ASSERT_EQ(enteredFuture2.wait_for(std::chrono::seconds(5)), std::future_status::ready);

    std::atomic<bool> rescanFinished{false};
    std::thread rescanThread([&]() {
        mgr.scanAndLoad(cfg);
        rescanFinished.store(true, std::memory_order_release);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    EXPECT_FALSE(rescanFinished.load(std::memory_order_acquire));

    releasePromise2.set_value();
    const auto res2 = execFut2.get();
    EXPECT_TRUE(res2.ok) << res2.errorMessage.toStdString();
    rescanThread.join();
    EXPECT_TRUE(rescanFinished.load(std::memory_order_acquire));
}

int main(int argc, char **argv) {
    QGuiApplication app(argc, argv);
    QStandardPaths::setTestModeEnabled(true);
    const QString logDir = QDir::tempPath() +
        QStringLiteral("/ctstudio-plugin-tests/%1/logs").arg(QCoreApplication::applicationPid());
    QDir().mkpath(logDir);
    ct::logging::initialize(std::filesystem::path(logDir.toStdWString()),
                            "ctstudio-plugin-test", false);
    ::testing::InitGoogleTest(&argc, argv);
    const int result = RUN_ALL_TESTS();
    ct::logging::shutdown();
    return result;
}
