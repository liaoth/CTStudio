#include "processing/recon/ReconComputeLease.h"
#include <gtest/gtest.h>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QProcess>
#include <QTemporaryDir>
#include <QThread>
#include <future>

namespace ct::recon {
namespace {
bool waitFor(auto ready) {
    QElapsedTimer timeout;
    timeout.start();
    while (!ready()) {
        if (timeout.elapsed()>10000) return false;
        QThread::msleep(20);
    }
    return true;
}

TEST(CtComputeLease, OnlineProcessTakesOverAtSafeBoundary) {
    const auto args=QCoreApplication::arguments();
    const int child=args.indexOf("--lease-child");
    if (child>=0) {
        const auto root=args.value(child+1);
        ASSERT_FALSE(root.isEmpty());
        ReconComputeLease online(true,root);
        ASSERT_TRUE(online.acquire(nullptr));
        ASSERT_TRUE(QDir(root).mkdir("running"));
        ASSERT_TRUE(waitFor([&]{return QFileInfo::exists(root+"/finish");}));
        return;
    }
    QTemporaryDir root;
    ASSERT_TRUE(root.isValid());
    ReconComputeLease offline(false,root.path());
    ASSERT_TRUE(offline.acquire(nullptr));
    QProcess live;
    live.start(QCoreApplication::applicationFilePath(),
               {"--gtest_filter=CtComputeLease.OnlineProcessTakesOverAtSafeBoundary",
                "--lease-child",root.path()});
    ASSERT_TRUE(live.waitForStarted(10000));
    ASSERT_TRUE(waitFor([&]{return ReconComputeLease::onlinePending(root.path());}));
    EXPECT_FALSE(QFileInfo::exists(root.filePath("running")));
    // Re-entering at the next safe boundary must let the waiting child go first.
    std::atomic_bool cancel{false};
    std::atomic_int waits{0};
    std::atomic_int continuations{0};
    const auto gate=offline.offlineGate(&cancel,[&](bool waiting){
        if (waiting) ++waits;
        else ++continuations;
    });
    EXPECT_TRUE(gate.requested());
    auto resumed=std::async(std::launch::async,[&]{return gate.resume();});
    const bool started=waitFor([&]{return QFileInfo::exists(root.filePath("running"));});
    EXPECT_TRUE(started);
    EXPECT_EQ(resumed.wait_for(std::chrono::milliseconds(50)),std::future_status::timeout);
    EXPECT_TRUE(QDir(root.path()).mkdir("finish"));
    if (!live.waitForFinished(10000)) {
        cancel=true;
        FAIL()<<"Online process did not finish";
    }
    EXPECT_EQ(live.exitStatus(),QProcess::NormalExit);
    EXPECT_EQ(live.exitCode(),0)<<live.readAllStandardOutput().toStdString();
    if (resumed.wait_for(std::chrono::seconds(3))!=std::future_status::ready) cancel=true;
    EXPECT_TRUE(resumed.get());
    EXPECT_EQ(waits.load(),1);
    EXPECT_EQ(continuations.load(),1);
    EXPECT_FALSE(gate.requested());
    EXPECT_FALSE(ReconComputeLease::onlinePending(root.path()));
}

TEST(CtComputeLease, CanceledWaitWithdrawsIntentAndInvalidRootFailsClosed) {
    QTemporaryDir root;
    ASSERT_TRUE(root.isValid());
    ReconComputeLease offline(false,root.path()), live(true,root.path());
    ASSERT_TRUE(offline.acquire(nullptr));
    std::atomic_bool cancel{false};
    auto waiting=std::async(std::launch::async,[&]{return live.acquire(&cancel);});
    EXPECT_TRUE(waitFor([&]{return ReconComputeLease::onlinePending(root.path());}));
    cancel=true;
    EXPECT_FALSE(waiting.get());
    EXPECT_FALSE(ReconComputeLease::onlinePending(root.path()));
    EXPECT_TRUE(offline.acquire(nullptr));
    QFile invalid(root.filePath("not-a-directory"));
    ASSERT_TRUE(invalid.open(QIODevice::WriteOnly));
    ReconComputeLease bad(true,invalid.fileName());
    EXPECT_FALSE(bad.acquire(nullptr));
}
} // namespace
} // namespace ct::recon
