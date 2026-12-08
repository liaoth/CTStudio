#include "i18n/TranslatorLoader.h"

#include <workbench/WorkbenchShell.h>

#include <QCoreApplication>
#include <QPointer>
#include <QTranslator>

static void initCtI18nResources() {
    Q_INIT_RESOURCE(ct_i18n_rcc);
}

namespace ct::i18n {
namespace {

QString &storedLocale() {
    static QString locale = QStringLiteral("zh_CN");
    return locale;
}

} // namespace

QString normalizeLocale(const QString &locale) {
    const QString lower = locale.trimmed().toLower();
    if (lower.startsWith(QStringLiteral("en"))) {
        return QStringLiteral("en_US");
    }
    return QStringLiteral("zh_CN");
}

bool installTranslators(QCoreApplication &app, const QString &locale) {
    ::initCtI18nResources();
    const QString norm = normalizeLocale(locale);
    const bool wbOk = workbench::installWorkbenchTranslator(app, norm);

    static QPointer<QTranslator> activeCtTranslator;
    if (activeCtTranslator) {
        app.removeTranslator(activeCtTranslator);
        delete activeCtTranslator;
        activeCtTranslator.clear();
    }

    auto *translator = new QTranslator(&app);
    const QString qmPath = QStringLiteral(":/ct/i18n/ctstudio_%1.qm").arg(norm);
    bool ctOk = translator->load(qmPath);
    if (ctOk) {
        ctOk = app.installTranslator(translator);
    }
    if (ctOk) {
        activeCtTranslator = translator;
    } else {
        delete translator;
    }

    storedLocale() = norm;
    return wbOk && ctOk;
}

QString activeLocale() {
    return storedLocale();
}

} // namespace ct::i18n
