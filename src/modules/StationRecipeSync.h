#pragma once
#include <QJsonObject>
#include <QString>

namespace ct::station {
QJsonObject readBinding(const QString &archive,const QString &run);
QJsonObject editableRecipe(const QString &archive,const QString &run);
QJsonObject createPatch(const QJsonObject &binding,const QJsonObject &params);
bool publishPatch(const QString &archive,const QJsonObject &patch);
bool pullPatches(const QString &archive,const QString &local,const QString &project);
QString readAcknowledgement(const QString &archive,const QString &local,const QString &run);
} // namespace ct::station
