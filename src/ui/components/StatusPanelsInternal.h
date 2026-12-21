#pragma once

#include "AppSettings.h"
#include "acquisition/DomainTypes.h"
#include "ui/components/UiPrimitives.h"
#include "ui/theme/ThemeManager.h"

#include <QComboBox>
#include <QCoreApplication>
#include <QDateTime>
#include <QFontMetrics>
#include <QHeaderView>
#include <QTableWidget>
#include <QVector>

namespace ct::detail::panels {

inline QTableWidgetItem *roItem(const QString &text) {
    return ui::makeReadOnlyItem(text);
}

inline void configureFlexibleCombo(QComboBox *combo) {
    if (!combo) return;
    combo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    combo->setMinimumContentsLength(6);
    combo->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
}

inline void bindScaledTableColumns(QTableWidget *table,
                                   const QVector<int> &baseWidths,
                                   QObject *context) {
    if (!table || !context) return;
    const auto updateWidths = [table, baseWidths]() {
        const qreal scale = qMax(1.0, AppSettings::instance().fontScale() / 100.0);
        const QFontMetrics fm = table->horizontalHeader()->fontMetrics();
        const int cols = qMin(table->columnCount(), static_cast<int>(baseWidths.size()));
        for (int c = 0; c < cols; ++c) {
            const auto *item = table->horizontalHeaderItem(c);
            const int headerNeed = item ? (fm.horizontalAdvance(item->text()) + 28) : 0;
            table->setColumnWidth(c, qMax(qRound(baseWidths[c] * scale), headerNeed));
        }
    };
    updateWidths();
    QObject::connect(&theme::Events::instance(), &theme::Events::changed, context, updateWidths);
}

inline QString formatEpochTime(acq::SystemClock::time_point tp) {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        tp.time_since_epoch())
                        .count();
    if (ms <= 0) return QStringLiteral("—");
    return QDateTime::fromMSecsSinceEpoch(ms).toString(QStringLiteral("HH:mm:ss"));
}

inline QString friendlyPairName(acq::PairId pair) {
    switch (pair) {
    case acq::PairId::P300_AREA: return QCoreApplication::translate("CtStudio", "300kV Area");
    case acq::PairId::P300_LINE: return QCoreApplication::translate("CtStudio", "300kV Line");
    case acq::PairId::P600_AREA: return QCoreApplication::translate("CtStudio", "600kV Area");
    case acq::PairId::P600_LINE: return QCoreApplication::translate("CtStudio", "600kV Line");
    }
    return QCoreApplication::translate("CtStudio", "Unknown Pair");
}

inline QString friendlySystemState(acq::SystemState st) {
    switch (st) {
    case acq::SystemState::Unconfigured: return QCoreApplication::translate("CtStudio", "Unconfigured");
    case acq::SystemState::Idle: return QCoreApplication::translate("CtStudio", "Idle");
    case acq::SystemState::Preparing: return QCoreApplication::translate("CtStudio", "Preparing");
    case acq::SystemState::Acquiring: return QCoreApplication::translate("CtStudio", "Acquiring");
    case acq::SystemState::Maintenance: return QCoreApplication::translate("CtStudio", "Maintenance");
    case acq::SystemState::Stopping: return QCoreApplication::translate("CtStudio", "Stopping");
    case acq::SystemState::Switching: return QCoreApplication::translate("CtStudio", "Switching");
    case acq::SystemState::FaultLocked: return QCoreApplication::translate("CtStudio", "Fault Locked");
    }
    return QCoreApplication::translate("CtStudio", "Unknown");
}

inline QString friendlyConnectionState(acq::ConnectionState state) {
    switch (state) {
    case acq::ConnectionState::Disconnected:
        return QCoreApplication::translate("CtStudio", "Disconnected");
    case acq::ConnectionState::Connecting:
        return QCoreApplication::translate("CtStudio", "Connecting...");
    case acq::ConnectionState::Connected:
        return QCoreApplication::translate("CtStudio", "Connected");
    case acq::ConnectionState::Faulted:
        return QCoreApplication::translate("CtStudio", "Faulted");
    }
    return QCoreApplication::translate("CtStudio", "Unknown");
}

inline QString friendlyRoleName(acq::UserRole role) {
    switch (role) {
    case acq::UserRole::Operator: return QCoreApplication::translate("CtStudio", "Operator");
    case acq::UserRole::MaintenanceEngineer: return QCoreApplication::translate("CtStudio", "Engineer");
    case acq::UserRole::Admin: return QCoreApplication::translate("CtStudio", "Admin");
    }
    return QCoreApplication::translate("CtStudio", "Operator");
}

inline QString friendlyQuality(acq::DataQuality q) {
    switch (q) {
    case acq::DataQuality::Fresh: return QCoreApplication::translate("CtStudio", "Online");
    case acq::DataQuality::Stale: return QCoreApplication::translate("CtStudio", "Stale");
    case acq::DataQuality::Unknown: return QCoreApplication::translate("CtStudio", "Unknown");
    }
    return QCoreApplication::translate("CtStudio", "Unknown");
}

inline QString friendlyFocus(acq::FocalSpot f) {
    return f == acq::FocalSpot::Small
               ? QCoreApplication::translate("CtStudio", "Small Focus")
               : QCoreApplication::translate("CtStudio", "Large Focus");
}

inline QString friendlyRunState(acq::RunState st) {
    switch (st) {
    case acq::RunState::Draft: return QCoreApplication::translate("CtStudio", "Draft");
    case acq::RunState::Validated: return QCoreApplication::translate("CtStudio", "Validated");
    case acq::RunState::Preparing: return QCoreApplication::translate("CtStudio", "Preparing");
    case acq::RunState::Running: return QCoreApplication::translate("CtStudio", "Acquiring");
    case acq::RunState::Pausing: return QCoreApplication::translate("CtStudio", "Pausing");
    case acq::RunState::Paused: return QCoreApplication::translate("CtStudio", "Paused");
    case acq::RunState::Finalizing: return QCoreApplication::translate("CtStudio", "Finalizing");
    case acq::RunState::Completed: return QCoreApplication::translate("CtStudio", "Completed");
    case acq::RunState::Aborted: return QCoreApplication::translate("CtStudio", "Aborted");
    case acq::RunState::Failed: return QCoreApplication::translate("CtStudio", "Failed");
    default: return QCoreApplication::translate("CtStudio", "Idle");
    }
}

inline QString friendlyScanKind(acq::ScanKind k) {
    switch (k) {
    case acq::ScanKind::AreaPreview: return QCoreApplication::translate("CtStudio", "Area Preview");
    case acq::ScanKind::AreaDR: return QCoreApplication::translate("CtStudio", "Area DR");
    case acq::ScanKind::LineDR: return QCoreApplication::translate("CtStudio", "Line DR");
    case acq::ScanKind::AreaStepCT: return QCoreApplication::translate("CtStudio", "Step CT");
    case acq::ScanKind::AreaContinuousCT: return QCoreApplication::translate("CtStudio", "Cont. CT");
    case acq::ScanKind::LineCT: return QCoreApplication::translate("CtStudio", "Line CT");
    }
    return QCoreApplication::translate("CtStudio", "Scan");
}

} // namespace ct::detail::panels
