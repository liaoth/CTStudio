#pragma once
#include <QStringList>
#include <QRect>
class QWidget;
namespace ct {
void showBatchStudio(QWidget *parent, int tab, const QStringList &files = {}, QRect roi = {});
}
