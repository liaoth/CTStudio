#pragma once

#include <QCoreApplication>
#include <QString>

namespace ct::i18n {

QString normalizeLocale(const QString &locale);
bool installTranslators(QCoreApplication &app, const QString &locale);
QString activeLocale();

inline QString tr(const char *sourceText, const char *disambiguation = nullptr, int n = -1) {
    return QCoreApplication::translate("CtStudio", sourceText, disambiguation, n);
}

inline QString trDynamic(const QString &text) {
    return text.isEmpty()
               ? text
               : QCoreApplication::translate("CtDynamic", text.toUtf8().constData());
}

} // namespace ct::i18n
