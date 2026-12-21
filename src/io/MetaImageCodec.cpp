#include "io/CtImageCodecInternal.h"
#include "io/ImageCodecRegistry.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>

#include <algorithm>
#include <memory>

namespace ct::io::detail {

bool isPathWithinDirectory(const QString &candidatePath, const QString &baseDirPath) {
    QString base = QDir::cleanPath(baseDirPath);
    QString cand = QDir::cleanPath(candidatePath);
    if (base.isEmpty() || cand.isEmpty()) return false;
    if (!base.endsWith(QLatin1Char('/'))) base.append(QLatin1Char('/'));
#ifdef _WIN32
    return cand.startsWith(base, Qt::CaseInsensitive);
#else
    return cand.startsWith(base, Qt::CaseSensitive);
#endif
}

bool loadMetaImage(const QString &path, LoadedCtImage *out, QString *error, int requestedSlice) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        if (error) *error = QStringLiteral("无法打开 MetaImage 文件：%1").arg(f.errorString());
        return false;
    }
    int dimX = 0, dimY = 0, dimZ = 1;
    QString elemType = QStringLiteral("MET_USHORT");
    QString dataFile;
    bool bigEndian = false;
    bool compressed = false;
    double spacingMm = 0.0;
    ImageDataDescriptor geometry;
    bool hasOffset = false, hasAxes = false;
    qint64 inlineDataPos = -1;

    qint64 headerReadBytes = 0;
    while (!f.atEnd()) {
        const QByteArray lineBytes = f.readLine(65536);
        headerReadBytes += lineBytes.size();
        if (headerReadBytes > kMaxMetaHeaderBytes) {
            if (error) *error = QStringLiteral("MetaImage 头部超出 1 MiB 安全上限");
            return false;
        }
        const QString line = QString::fromUtf8(lineBytes).trimmed();
        const int eq = line.indexOf(QLatin1Char('='));
        if (eq <= 0) continue;
        const QString key = line.left(eq).trimmed();
        const QString val = line.mid(eq + 1).trimmed();
        const auto fields = val.simplified().split(' ');
        if (key == "TransformMatrix" && fields.size() == 9) {
            for (int i = 0; i < 9; ++i)
                geometry.axes[i] = fields[i].toDouble();
            hasAxes = true;
        }
        if ((key == "Offset" || key == "Origin" || key == "Position") && fields.size() >= 2) {
            for (int i = 0; i < 3; ++i)
                geometry.origin[i] = fields.value(i).toDouble();
            hasOffset = true;
        }
        if (key == "ElementSpacing")
            for (int i = 0; i < 3; ++i)
                geometry.spacing[i] = fields.value(i).toDouble();
        if (key.compare(QStringLiteral("DimSize"), Qt::CaseInsensitive) == 0) {
            const auto parts = val.split(QLatin1Char(' '), Qt::SkipEmptyParts);
            if (parts.size() >= 2) {
                dimX = parts[0].toInt();
                dimY = parts[1].toInt();
                if (parts.size() >= 3) dimZ = std::max(1, parts[2].toInt());
            }
        } else if (key.compare(QStringLiteral("ElementType"), Qt::CaseInsensitive) == 0) {
            elemType = val.toUpper();
        } else if (key.compare(QStringLiteral("ElementByteOrderMSB"), Qt::CaseInsensitive) == 0 ||
                   key.compare(QStringLiteral("BinaryDataByteOrderMSB"), Qt::CaseInsensitive) == 0) {
            bigEndian = (val.compare(QStringLiteral("True"), Qt::CaseInsensitive) == 0);
        } else if (key.compare(QStringLiteral("CompressedData"), Qt::CaseInsensitive) == 0) {
            compressed = (val.compare(QStringLiteral("True"), Qt::CaseInsensitive) == 0);
        } else if (key.compare(QStringLiteral("ElementSpacing"), Qt::CaseInsensitive) == 0) {
            const auto parts = val.split(QLatin1Char(' '), Qt::SkipEmptyParts);
            if (!parts.isEmpty()) spacingMm = std::max(0.0, parts[0].toDouble());
        } else if (key.compare(QStringLiteral("ElementDataFile"), Qt::CaseInsensitive) == 0) {
            dataFile = val;
            if (dataFile.compare(QStringLiteral("LOCAL"), Qt::CaseInsensitive) == 0) {
                inlineDataPos = f.pos();
                break;
            }
        }
    }

    if (dimX <= 0 || dimY <= 0) {
        if (error) *error = QStringLiteral("MetaImage 缺少有效的 DimSize");
        return false;
    }

    RawImportOptions opts;
    opts.width = dimX;
    opts.height = dimY;
    opts.bigEndian = bigEndian;
    opts.pixelSpacingMm = spacingMm;
    opts.sliceIndex = (requestedSlice >= 0) ? std::clamp(requestedSlice, 0, dimZ - 1) : (dimZ / 2);

    if (elemType == QStringLiteral("MET_UCHAR")) opts.pixelType = RawPixelType::UInt8;
    else if (elemType == QStringLiteral("MET_USHORT")) opts.pixelType = RawPixelType::UInt16;
    else if (elemType == QStringLiteral("MET_SHORT")) opts.pixelType = RawPixelType::Int16;
    else if (elemType == "MET_CHAR")
        opts.pixelType = RawPixelType::Int8;
    else if (elemType == "MET_INT")
        opts.pixelType = RawPixelType::Int32;
    else if (elemType == "MET_UINT")
        opts.pixelType = RawPixelType::UInt32;
    else if (elemType == QStringLiteral("MET_FLOAT")) opts.pixelType = RawPixelType::Float32;
    else {
        if (error) *error = QStringLiteral("不支持的 MetaImage ElementType：%1").arg(elemType);
        return false;
    }

    QString targetPath = path;
    if (inlineDataPos >= 0) {
        opts.headerBytes = static_cast<int>(inlineDataPos);
    } else {
        // Security boundary (P1-14): strictly confine ElementDataFile to the .mhd
        // directory or its subdirectories. Reject absolute paths, drive prefixes,
        // UNC paths (\\server\share), NTFS ADS (:), and any '..' traversal or symlink escape.
        const QString normalizedRel = QString(dataFile).replace(QLatin1Char('\\'), QLatin1Char('/'));
        if (normalizedRel.isEmpty() ||
            normalizedRel.startsWith(QLatin1Char('/')) ||
            normalizedRel.contains(QLatin1Char(':')) ||
            QFileInfo(dataFile).isAbsolute()) {
            if (error) *error = QStringLiteral("MetaImage ElementDataFile 禁止绝对路径、UNC 或驱动器前缀");
            return false;
        }
        const QStringList segments = normalizedRel.split(QLatin1Char('/'), Qt::SkipEmptyParts);
        if (segments.isEmpty()) {
            if (error) *error = QStringLiteral("MetaImage ElementDataFile 路径无效");
            return false;
        }
        for (const QString &seg : segments) {
            if (seg == QStringLiteral("..")) {
                if (error) *error = QStringLiteral("MetaImage ElementDataFile 禁止上级目录遍历（..）");
                return false;
            }
        }
        const QFileInfo headerInfo(path);
        const QString baseCanon = headerInfo.dir().canonicalPath().isEmpty()
                                      ? headerInfo.absolutePath()
                                      : headerInfo.dir().canonicalPath();
        const QString candidate = QDir::cleanPath(QDir(baseCanon).absoluteFilePath(normalizedRel));
        if (!isPathWithinDirectory(candidate, baseCanon)) {
            if (error) *error = QStringLiteral("MetaImage ElementDataFile 路径越界，已拒绝读取");
            return false;
        }
        const QFileInfo targetInfo(candidate);
        if (targetInfo.exists()) {
            const QString targetCanon = targetInfo.canonicalFilePath();
            if (!isPathWithinDirectory(targetCanon, baseCanon)) {
                if (error) *error = QStringLiteral("MetaImage ElementDataFile 符号链接目标越界，已拒绝读取");
                return false;
            }
            targetPath = targetCanon;
        } else {
            targetPath = candidate;
        }
        opts.headerBytes = 0;
    }

    if (compressed) {
        return ImageCodecRegistry::readCompressedMetaImage(path, out, opts.sliceIndex, error);
    }
    if (!loadRawBinaryImage(targetPath, opts, out, error)) return false;
    if (out->native) {
        auto a = std::make_shared<ImageDataDescriptor>(*out->native);
        a->spacing = geometry.spacing;
        a->axes = geometry.axes;
        a->origin = geometry.origin;
        a->positioned = hasOffset && hasAxes;
        a->shift(0, 0, opts.sliceIndex);
        out->native = a;
    }
    out->sliceCount = dimZ;
    out->sliceIndex = opts.sliceIndex;
    out->formatDescription = QStringLiteral("MetaImage %1 (Z %2/%3)")
                                 .arg(elemType).arg(opts.sliceIndex + 1).arg(dimZ);
    return true;
}

} // namespace ct::io::detail
