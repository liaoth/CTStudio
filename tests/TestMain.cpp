#include "Logging.h"

#include <QApplication>
#include <QDir>
#include <QStandardPaths>
#include <QString>

#include <gtest/gtest.h>

#include <filesystem>

int main(int argc, char **argv) {
    QApplication application(argc, argv);
    QStandardPaths::setTestModeEnabled(true);
    QApplication::setOrganizationName(QStringLiteral("CTStudioTest"));
    QApplication::setApplicationName(QStringLiteral("CTStudioTest"));

    const QString logDirectory = QDir::tempPath() +
        QStringLiteral("/ctstudio-tests/%1/logs")
            .arg(QCoreApplication::applicationPid());
    QDir().mkpath(logDirectory);
    ct::logging::initialize(std::filesystem::path(logDirectory.toStdWString()),
                            "ctstudio-test", false);

    ::testing::InitGoogleTest(&argc, argv);
    const int result = RUN_ALL_TESTS();
    ct::logging::shutdown();
    return result;
}
