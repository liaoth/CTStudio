#pragma once
#include <QJsonObject>
#include <QString>

namespace ct::acq {
enum class RecipeReceipt { Applied, Duplicate, Conflict, Rejected, Unavailable };
bool validRecipeParams(const QJsonObject &params,bool helical);
QJsonObject bindStationRecipe(const QString &project,const QString &runId,const QJsonObject &recipe);
RecipeReceipt acceptStationRecipe(const QString &project,const QJsonObject &patch);
} // namespace ct::acq
