#pragma once

#include <QString>

class QCoreApplication;

namespace ct::i18n {

QString normalizeLocale(const QString &locale);
bool installTranslators(QCoreApplication &app, const QString &locale);
QString activeLocale();

} // namespace ct::i18n
