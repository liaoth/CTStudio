#pragma once

#include "acquisition/ImageSaveService.h"
#include "io/ImageCodecRegistry.h"
#include <QTableView>
#include <QThread>
#include <QTimer>
#include <QEventLoop>
namespace ct { QWidget *makeSaveQueuePanel(); }
#include "CtModules.h"
#include "modules/AppShutdownCoordinator.h"
#include "ui/windows/ImageWindow.h"
#include "Logging.h"
#include "ui/components/SafetyStatusBanner.h"
#include "ui/components/StatusPanels.h"
#include "ui/dialogs/LoginDialog.h"
#include "acquisition/AcquisitionRuntime.h"
#include "diagnostics/CrashHandler.h"
#include "security/OfflineAuthRecovery.h"
#include "security/UserAuthService.h"
#include "SafetyMonitor.h"
#include <workbench/CommandRegistry.h>
#include <workbench/WorkbenchShell.h>
#include <QDoubleSpinBox>
#include <QKeyEvent>
#include <QLineEdit>
#include <QPushButton>
#include <QScopeGuard>

#include <QApplication>
#include <QComboBox>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QProcess>
#include <QStandardPaths>
#include <QStatusBar>
#include <QTemporaryDir>
#include <QTranslator>

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <thread>


namespace ct_acq_test {

using namespace ct::acq;

struct TestEnv {
    QTemporaryDir tempDir;
    std::unique_ptr<AcquisitionRuntime> rt;

    explicit TestEnv(int stepMs = 1, int settleMs = 2,
                     UserRole initialRole = UserRole::MaintenanceEngineer) {
        RuntimeOptions opts;
        opts.useRealHardware = false;
        opts.projectRoot =
            std::filesystem::path(tempDir.path().toStdWString()) / L"project";
        opts.simulatedMotionStepMs = stepMs;
        opts.simulatedSourceSettleMs = settleMs;
        rt = std::make_unique<AcquisitionRuntime>(opts);
        rt->devices().setActiveUser("test-user", initialRole);
    }

    void homeRequiredAxes() {
        for (const auto axis : kAllAxes) {
            ASSERT_TRUE(rt->devices().homeAxis(axis).ok());
        }
    }
};

inline QJsonObject readJsonFile(const std::filesystem::path &path) {
    QFile f(QString::fromStdWString(path.wstring()));
    if (!f.open(QIODevice::ReadOnly)) return {};
    return QJsonDocument::fromJson(f.readAll()).object();
}

inline std::string readTextFile(const std::filesystem::path &path) {
    std::ifstream in(path);
    if (!in.is_open()) return {};
    return std::string((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
}

inline bool waitUntilRunState(AcquisitionService &acq, RunState target,
                       std::chrono::milliseconds timeout = std::chrono::milliseconds(3000)) {
    const auto deadline = SteadyClock::now() + timeout;
    while (SteadyClock::now() < deadline) {
        const auto cur = acq.activeRunSummary();
        if (cur.has_value() && cur->state == target) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return false;
}

inline bool waitUntilSystemState(DeviceManager &dm, SystemState target,
                          std::chrono::milliseconds timeout = std::chrono::milliseconds(2000)) {
    const auto deadline = SteadyClock::now() + timeout;
    while (SteadyClock::now() < deadline) {
        if (dm.systemState() == target) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}

inline bool waitSaveIdle(int ms = 10000) {
    auto &q = ImageSaveService::instance();
    QElapsedTimer t;
    t.start();
    while (q.stats().tasks && t.elapsed() < ms)
        QThread::msleep(5);
    return !q.stats().tasks;
}

} // namespace ct_acq_test
