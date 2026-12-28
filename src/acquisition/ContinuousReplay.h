#pragma once
#include <QJsonObject>
#include <QString>

namespace ct::acq {
// Diagnostic replay only. Host arrival never certifies the exposure pose.
QJsonObject replayContinuous(const QJsonObject &trace);
int runContinuousReplay(const QString &file);
} // namespace ct::acq
