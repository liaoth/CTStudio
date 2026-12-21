#pragma once

#include <QCloseEvent>
#include <QDialog>
#include <QFrame>
#include <QLabel>
#include <QMessageBox>
#include <QString>
#include <QVBoxLayout>

namespace ct::ui::device_center {

inline QFrame *makeMetricTile(const QString &caption,
                              QLabel **outValue,
                              QLabel **outSub,
                              QWidget *parent) {
    auto *tile = new QFrame(parent);
    tile->setObjectName(QStringLiteral("MetricTile"));
    auto *col = new QVBoxLayout(tile);
    col->setContentsMargins(12, 10, 12, 10);
    col->setSpacing(3);
    auto *lbl = new QLabel(caption, tile);
    lbl->setObjectName(QStringLiteral("MetricTileLabel"));
    auto *val = new QLabel(QStringLiteral("—"), tile);
    val->setObjectName(QStringLiteral("MetricTileValue"));
    auto *sub = new QLabel(QStringLiteral("—"), tile);
    sub->setObjectName(QStringLiteral("MetricTileSub"));
    col->addWidget(lbl);
    col->addWidget(val);
    col->addWidget(sub);
    if (outValue) *outValue = val;
    if (outSub) *outSub = sub;
    return tile;
}

inline QFrame *makeStepPill(const QString &title,
                            const QString &desc,
                            QWidget *parent) {
    auto *pill = new QFrame(parent);
    pill->setObjectName(QStringLiteral("StepPill"));
    auto *col = new QVBoxLayout(pill);
    col->setContentsMargins(10, 7, 10, 7);
    col->setSpacing(2);
    auto *t = new QLabel(title, pill);
    t->setObjectName(QStringLiteral("StepPillTitle"));
    auto *d = new QLabel(desc, pill);
    d->setObjectName(QStringLiteral("StepPillDesc"));
    col->addWidget(t);
    col->addWidget(d);
    return pill;
}

// Shared closeEvent guard for device management centers when an async
// operation, maintenance workflow, or calibration is active.
inline bool confirmCloseWhileBusy(QDialog *dialog,
                                  bool busy,
                                  const QString &title,
                                  const QString &message,
                                  QCloseEvent *event) {
    if (!busy) return true;
    const auto ans = QMessageBox::question(
        dialog,
        title,
        message,
        QMessageBox::Yes | QMessageBox::No,
        QMessageBox::No);
    if (ans != QMessageBox::Yes) {
        if (event) event->ignore();
        return false;
    }
    return true;
}

} // namespace ct::ui::device_center
