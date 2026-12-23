#pragma once

#include "DomainTypes.h"
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <filesystem>

namespace ct::acq::detail {

inline bool isSafeRelativeFileName(const QString &name) {
    if (name.isEmpty()) return false;
    if (name.contains(QLatin1Char('/')) || name.contains(QLatin1Char('\\')) ||
        name.contains(QLatin1Char(':')) || name == QStringLiteral(".") ||
        name == QStringLiteral("..") || name.contains(QStringLiteral(".."))) {
        return false;
    }
    return true;
}

inline bool parsePairString(const QString &s, PairId *out) {
    if (s == QStringLiteral("P600_AREA")) { *out = PairId::P600_AREA; return true; }
    if (s == QStringLiteral("P600_LINE")) { *out = PairId::P600_LINE; return true; }
    if (s == QStringLiteral("P300_AREA")) { *out = PairId::P300_AREA; return true; }
    if (s == QStringLiteral("P300_LINE")) { *out = PairId::P300_LINE; return true; }
    return false;
}

inline bool parseScanKindString(const QString &s, ScanKind *out) {
    if (s == QStringLiteral("AreaPreview")) { *out = ScanKind::AreaPreview; return true; }
    if (s == QStringLiteral("AreaDR")) { *out = ScanKind::AreaDR; return true; }
    if (s == QStringLiteral("LineDR")) { *out = ScanKind::LineDR; return true; }
    if (s == QStringLiteral("AreaStepCT")) { *out = ScanKind::AreaStepCT; return true; }
    if (s == QStringLiteral("AreaContinuousCT")) { *out = ScanKind::AreaContinuousCT; return true; }
    if (s == QStringLiteral("LineCT")) { *out = ScanKind::LineCT; return true; }
    return false;
}

inline bool countJsonlIndexSamples(const std::filesystem::path &indexPath,
                            std::uint64_t *outSamples) {
    QFile f(QString::fromStdWString(indexPath.wstring()));
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) return false;
    std::uint64_t total = 0;
    while (!f.atEnd()) {
        const QByteArray line = f.readLine().trimmed();
        if (line.isEmpty()) continue;
        QJsonParseError pe{};
        const auto doc = QJsonDocument::fromJson(line, &pe);
        if (pe.error != QJsonParseError::NoError || !doc.isObject()) return false;
        const auto obj = doc.object();
        const QString kind = obj.value(QStringLiteral("kind")).toString();
        if (kind == QStringLiteral("LineBlock")) {
            const int lc = obj.value(QStringLiteral("lineCount")).toInt(0);
            if (lc <= 0) return false;
            total += static_cast<std::uint64_t>(lc);
        } else if (kind == QStringLiteral("ImageFrame")) {
            ++total;
        } else {
            return false;
        }
    }
    if (outSamples) *outSamples = total;
    return true;
}

} // namespace ct::acq::detail
