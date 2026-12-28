#include "ImageSaveService.h"
#include "CaptureOutput.h"
#include "AcquisitionService.h"
#include "io/ImageCodecRegistry.h"
#include <QDateTime>
#include <QCryptographicHash>
#include <QDir>
#include <QImage>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStorageInfo>
#include <QUuid>
#include <cmath>
#include <deque>
#include <thread>
#include <condition_variable>
#include <mutex>

namespace ct::acq {
namespace {
bool saveFile(const QString &name, const QByteArray &bytes) {
    QSaveFile f(name);
    return f.open(QIODevice::WriteOnly) && f.write(bytes) == bytes.size() && f.commit();
}
QJsonObject readObject(const QString &path) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return {};
    return QJsonDocument::fromJson(f.readAll()).object();
}
QString yearDir(const QString &root) {
    return QDir(root).filePath(QString::number(QDate::currentDate().year()));
}
QString numbered(quint64 n) { return QString::number(n).rightJustified(6, '0'); }
bool matchesFile(const QString &path,const QJsonValue &digest,qint64 size=-1) {
    QFile file(path);
    QCryptographicHash hash(QCryptographicHash::Sha256);
    return !QFileInfo(path).isSymLink() && file.open(QIODevice::ReadOnly) &&
           (size<0 || file.size()==size) && hash.addData(&file) && file.error()==QFileDevice::NoError &&
           hash.result().toHex()==digest.toString().toLatin1().toLower();
}

// Only committed pairs may supply pixels and poses, including after a crash.
bool verifyCapture(const QString &run,const QJsonObject &manifest,quint64 expected,QStringList &indices) {
    if (manifest["formatVersion"].toInt()!=1 || !expected) return false;
    for (const QString key:{"recipe","devices","calibration","geometry"})
        if (!matchesFile(run+"/"+key+".json",manifest[key+"Sha256"])) return false;
    quint64 samples=0;
    for (const auto &item:manifest["committedChunks"].toArray()) {
        const auto entry=item.toObject();
        const auto id=indices.size()+1;
        const auto suffix=numbered(id);
        const auto name="samples-"+suffix+".jsonl";
        const auto data="chunk-"+suffix+".bin";
        const auto count=entry["samples"].toInteger();
        const auto size=entry["bytes"].toInteger();
        if (entry["index"].toInteger()!=id || entry["indexFile"]!=name || entry["file"]!=data ||
            count<=0 || quint64(count)>expected-samples || size<=0 ||
            !matchesFile(run+"/index/"+name,entry["indexSha256"]) ||
            !matchesFile(run+"/data/"+data,entry["sha256"],size)) return false;
        indices.append(name);
        samples+=quint64(count);
    }
    return samples==expected;
}
} // namespace
bool CaptureOptions::prepare() const {
    if (root.isEmpty() || !QDir::isAbsolutePath(root) ||
        !QStringList{"tif", "raw", "png", "dcm", "jpg", "bmp"}.contains(dr) ||
        !QStringList{"tif", "raw"}.contains(ct))
        return false;
    return QDir().mkpath(yearDir(root) + "/DR") && QDir().mkpath(yearDir(root) + "/CT");
}
QString CaptureOptions::create(bool tomography, QString name) const {
    if (!prepare())
        return {};
    name.replace(QRegularExpression(R"([\\/:*?"<>|\x00-\x1f])"), "_");
    const auto path = yearDir(root) + (tomography ? "/CT/" : "/DR/") +
                      QDateTime::currentDateTime().toString("yyyyMMdd_HHmmss_zzz_") +
                      name.left(50).trimmed() + "_" + QUuid::createUuid().toString(QUuid::Id128).left(8);
    return QDir().mkdir(path) ? path : QString();
}
bool ScanGeometry::valid() const {
    return std::isfinite(sdd) && sdd > sod && sod > 0 && pitchX > 0 && pitchY > 0;
}
ScanGeometry ScanGeometry::from(const MotionSnapshot &m, const DetectorSnapshot &d) {
    const auto *ty = m.axis(AxisId::TY), *dy = m.axis(AxisId::DY);
    double pitchX = 0, pitchY = 0;
    for (const auto &mode : d.capabilities.modes)
        if (mode.modeId == d.selectedModeId) {
            pitchX = 0.139 * mode.binX;
            pitchY = 0.139 * mode.binY;
        }
    if (d.identity.simulated && !pitchX)
        pitchX = pitchY = 0.139;
    if (!ty || !dy || m.connection != ConnectionState::Connected || m.quality != DataQuality::Fresh ||
        ty->quality != DataQuality::Fresh || dy->quality != DataQuality::Fresh || ty->faulted ||
        dy->faulted || ty->moving || dy->moving)
        return {0, 0, pitchX, pitchY};
    // The legacy simulator models positive source distances, not signed PLC coordinates.
    const double sod = m.identity.simulated ? ty->position : 264.6620 - ty->position;
    const double sdd = m.identity.simulated ? dy->position : 668.5079 - dy->position;
    return {sod, sdd, pitchX, pitchY};
}
// Coordinates refer to pixel centres, with +x right, +y down in the corrected image.
static QJsonObject detectorMapping(const ScanGeometry &g) {
    const auto &m=g.image;
    if(!m.valid()) return {};
    const auto o=m.raw(0,0),u=m.raw(1,0),v=m.raw(0,1);
    const double cx=(m.fullW()-1)*.5-m.x, cy=(m.fullH()-1)*.5-m.y;
    return {{"rawPixels",QJsonArray{m.rawW,m.rawH}},{"clockwiseDegrees",90*m.turns},
            {"flipX",m.flipX},{"flipY",m.flipY},{"roi",QJsonArray{m.x,m.y,m.w,m.h}},
            {"rawPitchMm",QJsonArray{m.turns%2?g.pitchY:g.pitchX,m.turns%2?g.pitchX:g.pitchY}},
            {"outputToRaw",QJsonArray{QJsonArray{u[0]-o[0],v[0]-o[0],o[0]},
                                       QJsonArray{u[1]-o[1],v[1]-o[1],o[1]}}},
            {"principalPointPx",QJsonArray{cx,cy}},
            {"cropCenterOffsetMm",QJsonArray{((m.w-1)*.5-cx)*g.pitchX,((m.h-1)*.5-cy)*g.pitchY}}};
}
QJsonObject ScanGeometry::vg(int w, int h, double span, const QJsonArray &angles) const {
    if (!valid() || angles.isEmpty())
        return {};
    const double xy = w * pitchX * sod / sdd, z = h * pitchY * sod / sdd;
    QJsonObject result{{"skipAngle", angles.first()},
            {"totalAngle", std::abs(span)},
            {"projectionAngles", angles},
            {"detectorPixel", QJsonArray{w, h}},
            {"detectorSize", QJsonArray{w * pitchX, h * pitchY}},
            {"distanceObjectDetector", sdd - sod},
            {"distanceSourceObject", sod},
            {"objectBoundingBox",
             QJsonObject{{"centerXYZ", QJsonArray{0, 0, 0}}, {"sizeXYZ", QJsonArray{xy, xy, z}}}}};
    if(image.valid() && !image.identity()) {
        const auto offset=detectorMapping(*this)["cropCenterOffsetMm"].toArray();
        if(offset[0].toDouble()!=0 || offset[1].toDouble()!=0)
            result.insert("detectorOffset",offset);
        auto box=result["objectBoundingBox"].toObject();
        box["centerXYZ"]=QJsonArray{0,0,-offset[1].toDouble()*sod/sdd};
        result["objectBoundingBox"]=box;
    }
    return result;
}
bool saveCaptureImage(const QString &path, const QByteArray &bytes, int w, int h, int bits, QString &err,
                      double pitchX, double pitchY) {
    const auto ext = QFileInfo(path).suffix();
    err = "无法写入图像 " + path;
    if (w <= 0 || h <= 0 || bytes.size() != qint64(w) * h * 2 || QFile::exists(path))
        return false;
    const QString tmp = path + "." + QUuid::createUuid().toString(QUuid::Id128) + ".part." + ext;
    if (QFile::exists(tmp))
        return false;
    if (ext == "bmp" || ext == "jpg" || ext == "png") {
        QImage out(w, h, ext == "png" ? QImage::Format_Grayscale16 : QImage::Format_Grayscale8);
        if (out.isNull())
            return false;
        const auto *p = reinterpret_cast<const quint16 *>(bytes.constData());
        const int shift = std::clamp(bits, 8, 16) - 8;
        for (int y = 0; y < h; ++y) {
            if (ext == "png")
                memcpy(out.scanLine(y), p + y * w, w * 2);
            else
                for (int x = 0; x < w; ++x)
                    out.scanLine(y)[x] = uchar(std::min(255, p[y * w + x] >> shift));
        }
        if (!out.save(tmp, nullptr, 95))
            return false;
        QImage check(tmp);
        if (check.size() != out.size() || (ext == "png" && check != out))
            return false;
    } else {
        io::EncodedImage img;
        img.geometry.width = w;
        img.geometry.height = h;
        img.bytes = bytes;
        img.deidentify = true;
        img.modality = "OT";
        // Detector-local planar coordinates, first pixel at the origin.
        img.geometry.spacing = {pitchX, pitchY, 0};
        img.geometry.positioned = pitchX > 0 && pitchY > 0;
        if (!io::ImageCodecRegistry::write(tmp, img, err) ||
            !io::ImageCodecRegistry::verifyHeader(tmp, img, err))
            return false;
        if (ext == "tif") {
            io::LoadedCtImage check;
            QString loadErr;
            const bool loaded = io::ImageCodecRegistry::readTiff(tmp, &check, 0) ||
                                io::loadCtImageFile(tmp, &check, &loadErr, 0);
            if (!loaded) {
                err = "TIFF 回读失败";
                return false;
            }
            if (check.native && check.native->nativeDataPtr() &&
                check.native->type == io::RawPixelType::UInt16) {
                const auto *data = static_cast<const char *>(check.native->nativeDataPtr());
                for (int i = 0; i < h; ++i)
                    if (memcmp(data + i * check.native->nativeRowStrideBytes(),
                               bytes.constData() + qint64(i) * w * 2, w * 2)) {
                        err = "TIFF 像素校验失败";
                        return false;
                    }
            } else if (!check.image.isNull() &&
                       check.image.format() == QImage::Format_Grayscale16 &&
                       check.image.width() == w && check.image.height() == h) {
                for (int i = 0; i < h; ++i)
                    if (memcmp(check.image.constScanLine(i),
                               bytes.constData() + qint64(i) * w * 2, w * 2)) {
                        err = "TIFF 像素校验失败";
                        return false;
                    }
            } else {
                err = "TIFF 回读失败";
                return false;
            }
        }
        if (ext == "raw") {
            QFile f(tmp);
            if (!f.open(QIODevice::ReadOnly) || f.readAll() != bytes)
                return false;
        }
    }
    if (!QFile::rename(tmp, path)) {
        err = "无法提交 " + path;
        return false;
    }
    err.clear();
    return true;
}

QString exportCapture(const QString &run, const QString &dest, const ScanRecipe &r, const CaptureOptions &opt,
                      const ScanGeometry &geo, quint64 expected, QString saveTask) {
    const auto manifest = readObject(run + "/manifest.json");
    if (manifest["state"].toString() != "Completed" ||
        manifest["plannedSamples"].toInteger() != qint64(expected))
        return "采集未完整提交";
    const QJsonObject frozen{
        {"schemaVersion", 1}, {"detectorImage",detectorMapping(geo)}, {"sod", geo.sod}, {"sdd", geo.sdd}, {"x", geo.pitchX}, {"y", geo.pitchY}};
    const auto sealed = run + "/output-geometry.json";
    if (!QFile::exists(sealed) && !saveFile(sealed, QJsonDocument(frozen).toJson()))
        return "保存几何记录失败";
    QStringList indices;
    if (!verifyCapture(run,manifest,expected,indices))
        return "采集快照、分块或索引校验失败，已保留原始数据";
    const bool ct = r.kind == ScanKind::AreaStepCT || r.kind == ScanKind::AreaContinuousCT;
    const bool line = r.kind == ScanKind::LineCT || r.kind == ScanKind::LineDR;
    const QString ext = ct || r.kind == ScanKind::LineCT ? opt.ct : opt.dr;
    const int group = std::max(1, int(r.kind == ScanKind::AreaDR       ? r.averageFrames
                                      : r.kind == ScanKind::AreaStepCT ? r.framesPerProjection
                                                                       : 1));
    // Preserve measured axes when the temporary chunk store is released.
    // Recovery also uses the frozen recipe, never a workstation default.
    const auto frozenMeta = readObject(run + "/recipe.json");
    const auto pattern = frozenMeta["scanPattern"].toString();
    const bool helical = pattern == "Helical";
    const bool txOffset = pattern == "TxOffset";
    if (ct && !frozenMeta.isEmpty() &&
        (helical || txOffset || r.scanPattern == CtScanPattern::Helical || r.scanPattern == CtScanPattern::TxOffset)) {
        // RunStore deliberately strips the workstation path from portable snapshots.
        auto portable = frozenMeta;
        portable.insert("projectRoot",QStringLiteral(""));
        ScanRecipe checked;
        if (!recipeFromJson(portable, &checked, nullptr, false) ||
            checked.kind != ScanKind::AreaStepCT || !checked.areaRoi.isValid() ||
            quint64(checked.projectionCount)*checked.framesPerProjection != expected ||
            checked.framesPerProjection != quint32(group) || checked.scanSpanDeg != r.scanSpanDeg ||
            (!helical && !txOffset))
            return "投影轨迹或源帧数与冻结配方不一致";
    }
    QSaveFile poses(dest + "/ProjectionPoses.jsonl");
    if (ct && !poses.open(QIODevice::WriteOnly)) return "无法创建投影位姿索引";
    QCryptographicHash posesHash(QCryptographicHash::Sha256);
    QJsonArray framePoses;
    QJsonArray files, angles;
    QByteArray csv = "Index,AngleDeg\r\n";
    QString err;
    int w = 0, h = 0, bits = 0;
    double sumKv = 0, sumUa = 0;
    if (ct && !QDir().mkpath(dest + "/Projections"))
        return "无法创建投影目录";
    auto save = [&](QString path, const QByteArray &data, double px = 0.139, double py = 0.139) {
        const auto seq = files.size() + 1;
        auto &queue = ImageSaveService::instance();
        if (!saveTask.isEmpty()) {
            if (queue.discarding()) {
                err = "已取消保存";
                return false;
            }
            queue.update(saveTask, seq, SavePhase::Writing, path);
        }
        if (!saveCaptureImage(path, data, w, h, bits, err, px, py))
            return false;
        if (!saveTask.isEmpty())
            queue.update(saveTask, seq, SavePhase::Saved, path, QFileInfo(path).size());
        return true;
    };
    if (line) {
        const QDir derived(run + "/derived");
        for (const auto &name : derived.entryList({"*.json"}, QDir::Files, QDir::Name)) {
            const auto meta = readObject(derived.filePath(name));
            const auto stem = QFileInfo(name).completeBaseName();
            QFile data(derived.filePath(stem + ".bin"));
            w = meta["width"].toInt();
            h = meta["height"].toInt();
            bits = meta["validBits"].toInt();
            if (!data.open(QIODevice::ReadOnly))
                return "无法读取线阵图像";
            const auto output = stem + "." + ext;
            const auto pixels=data.readAll();
            if (data.error()!=QFileDevice::NoError || meta["artifactName"]!=stem ||
                QCryptographicHash::hash(pixels,QCryptographicHash::Sha256).toHex()!=meta["sha256"].toString().toLatin1())
                return "线阵图像校验失败";
            if (!save(dest + "/" + output, pixels))
                return err;
            files.append(output);
        }
    } else {
        const QDir index(run + "/index");
        std::vector<quint64> sums;
        quint64 count = 0;
        double angle = 0;
        for (const auto &name : indices) {
            QFile idx(index.filePath(name));
            if (!idx.open(QIODevice::ReadOnly))
                return "无法读取采集索引";
            QFile chunk(run + "/data/chunk-" + QFileInfo(name).completeBaseName().mid(8) + ".bin");
            if (!chunk.open(QIODevice::ReadOnly))
                return "无法读取采集帧";
            const auto first=count;
            while (!idx.atEnd()) {
                const auto row = QJsonDocument::fromJson(idx.readLine()).object();
                if (!count) {
                    w = row["width"].toInt();
                    h = row["height"].toInt();
                    bits = row["validBits"].toInt();
                }
                const qint64 len = qint64(w) * h * 2;
                if (w <= 0 || h <= 0 || row["width"].toInt() != w || row["height"].toInt() != h ||
                    row["byteLength"].toInteger() != len || !row["valid"].toBool() ||
                    row["sequence"].toInteger() != qint64(count + 1) ||
                    row["validBits"].toInt()!=bits || row["byteOffset"].toInteger(-1)!=chunk.pos() ||
                    len>chunk.size()-chunk.pos())
                    return "帧序号、尺寸或状态异常";
                sumKv += row["actualKv"].toDouble();
                sumUa += row["actualMicroAmp"].toDouble();
                if (ct) {
                    if (!row["trustedAssociation"].toBool() || !row["actualAngleDeg"].isDouble())
                        return "缺少投影实测角度";
                    const auto a = row["actualAngleDeg"].toDouble();
                    if (count % group && std::abs(a - angle) > 0.001)
                        return "同组投影角度不一致";
                    angle = a;
                    if ((txOffset || helical) && !row["actualTxMm"].isDouble())
                        return "缺少转台 TX 实测位置";
                    if (helical && (!row["actualSzMm"].isDouble() || !row["actualDzMm"].isDouble()))
                        return "缺少螺旋 SZ/DZ 实测位置";
                    QJsonObject pose;
                    for (const char *key : {"sequence", "epoch", "deviceHardwareSequence",
                                            "actualAngleDeg", "actualTxMm", "actualSzMm", "actualDzMm"})
                        if (row.contains(key)) pose.insert(key,row[key]);
                    framePoses.append(pose);
                }
                auto data = chunk.read(len);
                if (data.size() != len)
                    return "采集帧不完整";
                auto *pixels = reinterpret_cast<quint16 *>(data.data());
                if (group > 1) {
                    if (sums.empty())
                        sums.resize(len / 2);
                    for (size_t i = 0; i < sums.size(); ++i)
                        sums[i] += pixels[i];
                }
                if (++count % group)
                    continue;
                for (size_t i = 0; i < sums.size(); ++i) {
                    pixels[i] = quint16((sums[i] + group / 2) / group);
                    sums[i] = 0;
                }
                const auto file = (ct ? "Proj_" : "DR_") + numbered(count / group) + "." + ext;
                if (!save(dest + (ct ? "/Projections/" : "/") + file, data, geo.pitchX, geo.pitchY))
                    return err.isEmpty() ? QString("图像导出失败") : err;
                files.append(file);
                if (ct) {
                    QFile projection(dest + "/Projections/" + file);
                    QCryptographicHash digest(QCryptographicHash::Sha256);
                    if (!projection.open(QIODevice::ReadOnly) || !digest.addData(&projection))
                        return "无法校验投影文件";
                    QJsonObject entry{{"schemaVersion",1}, {"projectionIndex",qint64(count/group)},
                                      {"file","Projections/"+file}, {"byteCount",projection.size()},
                                      {"sha256",QString::fromLatin1(digest.result().toHex())},
                                      {"sourceFrames",framePoses}};
                    const auto record = QJsonDocument(entry).toJson(QJsonDocument::Compact) + '\n';
                    if (poses.write(record) != record.size()) return "写入投影位姿索引失败";
                    posesHash.addData(record);
                    framePoses = {};
                    angles.append(angle);
                    csv +=
                        QByteArray::number(count / group) + "," + QByteArray::number(angle, 'g', 16) + "\r\n";
                }
            }
            if (first==count || !chunk.atEnd() || idx.error()!=QFileDevice::NoError)
                return "采集索引与分块长度不一致";
        }
        if (count != expected || count % group)
            return "采集帧数量不匹配";
    }
    if (files.isEmpty())
        return "没有有效图像";
    if (line && !QDir(dest).mkpath("Index"))
        return "无法创建线阵索引";
    if (line)
        for (const auto &f : indices)
            if (!QFile::copy(run + "/index/" + f, dest + "/Index/" + f))
                return "线阵角度索引保存失败";
    const auto geometry = geo.vg(w, h, r.scanSpanDeg, angles);
    QJsonObject info{{"schemaVersion", 1},
                     {"recipe", frozenMeta},
                     {"devices", readObject(run + "/devices.json")},
                     {"calibration", readObject(run + "/calibration.json")},
                     {"width", w},
                     {"height", h},
                     {"sourceBits", bits},
                     {"format", ext},
                     {"files", files},
                     {"framesPerImage", group},
                     {"rawEncoding", "UInt16LE"},
                     {"sourceFrames", qint64(expected)}};
    if(geo.image.valid()) {
        if(w!=geo.image.w || h!=geo.image.h)return "导出图像尺寸与采集选区不一致";
        info["detectorImage"]=detectorMapping(geo);
    }
    if (info["recipe"].toObject().isEmpty() || info["devices"].toObject().isEmpty() ||
        info["calibration"].toObject().isEmpty())
        return "缺少采集元数据";
    if (!line && expected) {
        info.insert("meanActualKv", sumKv / expected);
        info.insert("meanActualMicroAmp", sumUa / expected);
    }
    info.insert("startedAtEpochMs", manifest["startedAtEpochMs"]);
    info.insert("finishedAtEpochMs", manifest["finishedAtEpochMs"]);
    info.insert("imageBits", ext == "bmp" || ext == "jpg" ? 8 : 16);
    if (geo.valid()) {
        info.insert("sodMm", geo.sod);
        info.insert("sddMm", geo.sdd);
        info.insert("pixelPitchMm", QJsonArray{geo.pitchX, geo.pitchY});
        info.insert("magnification", geo.sdd / geo.sod);
        info.insert("objectPixelMm",
                    QJsonArray{geo.pitchX * geo.sod / geo.sdd, geo.pitchY * geo.sod / geo.sdd});
    }
    if (ct) {
        if (!poses.commit()) return "提交投影位姿索引失败";
        info.insert("projectionPoses","ProjectionPoses.jsonl");
        info.insert("projectionPosesSha256",QString::fromLatin1(posesHash.result().toHex()));
        if (!saveFile(dest + "/Angles.csv", csv))
            return "保存投影角度失败";
        if (geometry.isEmpty())
            return "缺少有效几何标定，已保留原始数据";
    }
    // The legacy VG description only represents a stationary centred turntable.
    if (ct && !helical && !txOffset) {
        QJsonObject images{{"directory", "Projections/"},
                           {"files", files},
                           {"dataType", "UInt16"},
                           {"fileType", ext == "raw" ? "RAW" : "TIFF"}};
        QJsonObject projections{
            {"images", images}, {"intensityDomain", true}, {"numProjections", int(files.size())}};
        QJsonObject vg{{"version", QJsonObject{{"major", 1}, {"minor", 0}}},
                       {"geometry", geometry},
                       {"projections", projections},
                       {"volumeName", QFileInfo(dest).fileName()}};
        if (!saveFile(dest + "/VG_Reconstruction.json", QJsonDocument(vg).toJson()))
            return "VG 重建参数写入失败";
    }
    // Publish the descriptor last so that an interrupted export is distinguishable.
    if (!saveFile(dest + "/Acquisition.json", QJsonDocument(info).toJson()))
        return "保存采集参数失败";
    return {};
}

QString recoverCapture(const QString &task, const CaptureOptions &opt, QString &result) {
    const auto staged = QDir(task).entryList({".capture-*"}, QDir::Dirs | QDir::Hidden |
                                                                 QDir::NoDotAndDotDot | QDir::NoSymLinks);
    if (staged.size() != 1)
        return "请选择包含临时采集数据的任务目录";
    const auto base = task + "/" + staged.first() + "/runs";
    const auto runs = QDir(base).entryList({"run-*"}, QDir::Dirs | QDir::NoSymLinks);
    if (runs.size() != 1)
        return "未找到唯一的采集任务";
    const auto run = base + "/" + runs.first();
    const auto meta = readObject(run + "/recipe.json");
    const auto manifest = readObject(run + "/manifest.json");
    const auto geometry = readObject(run + "/output-geometry.json");
    if (geometry["schemaVersion"].toInt() != 1 || meta.isEmpty() ||
        manifest["state"].toString() != "Completed")
        return "未完成采集或缺少几何确认，保留诊断数据";
    ScanRecipe recipe;
    const auto type = meta["kind"].toString();
    if (type == "AreaDR")
        recipe.kind = ScanKind::AreaDR;
    else if (type == "AreaStepCT")
        recipe.kind = ScanKind::AreaStepCT;
    else if (type == "AreaContinuousCT")
        recipe.kind = ScanKind::AreaContinuousCT;
    else if (type == "LineCT")
        recipe.kind = ScanKind::LineCT;
    else if (type == "LineDR")
        recipe.kind = ScanKind::LineDR;
    else
        return "未知采集类型";
    recipe.scanSpanDeg = meta["scanSpanDeg"].toDouble();
    recipe.framesPerProjection = meta["framesPerProjection"].toInt(1);
    recipe.averageFrames = meta["averageFrames"].toInt(1);
    ScanGeometry g{geometry["sod"].toDouble(), geometry["sdd"].toDouble(), geometry["x"].toDouble(),
                         geometry["y"].toDouble()};
    const auto map=geometry["detectorImage"].toObject();
    if(!map.isEmpty()){
        auto raw=map["rawPixels"].toArray(),roi=map["roi"].toArray();
        if(raw.size()!=2||roi.size()!=4)return "采集选区记录损坏";
        g.image={raw[0].toInt(),raw[1].toInt(),map["clockwiseDegrees"].toInt()/90,
                 map["flipX"].toBool(),map["flipY"].toBool(),roi[0].toInt(),roi[1].toInt(),
                 roi[2].toInt(),roi[3].toInt()};
        if(!g.image.valid()||detectorMapping(g)!=map)return "采集选区记录不一致";
    }
    result = opt.create(type.endsWith("CT"), "Recovered");
    if (result.isEmpty())
        return "无法创建恢复目录";
    return exportCapture(run, result, recipe, opt, g, manifest["plannedSamples"].toInteger());
}

struct PreviewWriter::Impl {
    struct Session {
        std::mutex mutex;
        RecordingStatus state;
        CaptureOptions options;
        QString key, redirect;
        bool writeFailed = false;
        quint64 sequence = 0;
        double px = 0, py = 0;
    };
    std::mutex mutex;
    PreviewImagePacket latest;
    std::function<quint64(bool)> select;
    quint64 first = 0, expected = 0;
    void releaseFifo() {
        if (first && select) select(false);
        first = expected = 0;
    }
    double x = 0.139, y = 0.139;
    std::shared_ptr<Session> current = std::make_shared<Session>();
    bool enqueue(const PreviewImagePacket &frame) {
        auto session = current;
        auto &s = *session;
        auto &queue = ImageSaveService::instance();
        const auto seq = ++s.sequence;
        const auto name = "DR_" + numbered(seq) + "." + s.options.dr;
        const auto bytes = frame.pixels->size() * 2;
        SaveRow row{s.key, s.state.directory + "/" + name, "DR", {}, {}, seq, bytes};
        auto work = [session, frame, seq, name, written = QString()](QString root) mutable -> QString {
            auto &s = *session;
            QString dir;
            {
                std::lock_guard lock(s.mutex);
                dir = s.state.directory;
            }
            QString error;
            if (!root.isEmpty() && root != s.redirect) {
                auto opt = s.options;
                opt.root = root;
                dir = opt.create(false, "Recording");
                if (dir.isEmpty())
                    return "无法创建录制目录";
                s.redirect = root;
                std::lock_guard lock(s.mutex);
                s.state.directory = dir;
            }
            const auto path = dir + "/" + name;
            ImageSaveService::instance().update(s.key, seq, SavePhase::Writing, path);
            const auto raw = QByteArray::fromRawData(reinterpret_cast<const char *>(frame.pixels->data()),
                                                     frame.pixels->size() * 2);
            if (written != path &&
                !saveCaptureImage(path, raw, frame.width, frame.height, frame.validBits, error, s.px, s.py)) {
                if (error.isEmpty())
                    error = "录制写入失败";
            } else {
                written = path;
                QFile journal(dir + "/Frames.jsonl");
                const auto line = QJsonDocument(QJsonObject{{"schemaVersion", 1},
                                                            {"file", name},
                                                            {"pitchXmm", s.px},
                                                            {"pitchYmm", s.py},
                                                            {"detectorImage",detectorMapping({0,0,s.px,s.py,frame.imageMap})},
                                                            {"width", frame.width},
                                                            {"height", frame.height},
                                                            {"bits", frame.validBits},
                                                            {"sequence", qint64(frame.sampleSequence)},
                                                            {"run", QString::fromStdString(frame.runId)}})
                                      .toJson(QJsonDocument::Compact) +
                                  "\n";
                if (!journal.open(QIODevice::ReadWrite) || !journal.seek(journal.size()))
                    error = "无法打开录制索引";
                else {
                    const auto pos = journal.pos();
                    if (journal.write(line) != line.size() || !journal.flush()) {
                        journal.resize(pos);
                        error = "保存录制索引失败";
                    }
                }
            }
            const auto size = QFileInfo(path).size();
            std::lock_guard lock(s.mutex);
            if (error.isEmpty()) {
                ++s.state.saved;
                s.state.bytes += size;
                if (s.writeFailed && !s.state.recording && s.state.saved == s.sequence)
                    s.state.error.clear();
            } else {
                if (s.state.error.isEmpty()) {
                    s.writeFailed = true;
                    s.state.error = error;
                }
                s.state.recording = false;
            }
            return error;
        };
        if (queue.stats().pressure || !queue.submit(s.key, bytes, std::move(work), row, true)) {
            --s.sequence;
            s.state.recording = false;
            s.state.error = "保存缓存不足或写入失败，录制已停止";
            return false;
        }
        return true;
    }
};
PreviewWriter::PreviewWriter() : impl(std::make_unique<Impl>()) {}
PreviewWriter::~PreviewWriter() = default;
void PreviewWriter::feed(const PreviewImagePacket &p, double x, double y, bool overflowAfter) {
    if (!p.valid || !p.pixels)
        return;
    std::lock_guard lock(impl->mutex);
    impl->latest = p;
    impl->x = x;
    impl->y = y;
    std::lock_guard state(impl->current->mutex);
    auto &s = impl->current->state;
    if (s.recording) {
        if (impl->first && p.sampleSequence < impl->first) return; // In flight before the switch.
        if (impl->expected && p.sampleSequence != impl->expected) {
            s.recording = false;
            s.error = QString("录制已停止，接收帧不连续（期望 %1，收到 %2）")
                          .arg(impl->expected).arg(p.sampleSequence);
        } else if (impl->enqueue(p) && impl->first) {
            ++impl->expected;
            if (overflowAfter) {
                s.recording = false;
                s.error = QString("接收缓存溢出，录制已停止，最后连续帧 %1").arg(p.sampleSequence);
            }
        }
    }
    if (!s.recording) impl->releaseFifo();
}
void PreviewWriter::bindRecording(std::function<quint64(bool)> select) {
    std::lock_guard lock(impl->mutex);
    impl->select = std::move(select);
}
void PreviewWriter::reset() {
    std::lock_guard lock(impl->mutex);
    std::lock_guard state(impl->current->mutex);
    impl->current->state.recording = false;
    impl->releaseFifo();
    impl->select = {};
    impl->latest = {};
}
bool PreviewWriter::start(const CaptureOptions &o, bool single) {
    std::unique_lock lock(impl->mutex);
    {
        std::lock_guard state(impl->current->mutex);
        if (!impl->latest.pixels || impl->current->state.recording)
            return false;
    }
    const auto id = impl->latest.runId;
    lock.unlock();
    auto dir = o.create(false, single ? "Snapshot" : "Recording");
    lock.lock();
    {
        std::lock_guard state(impl->current->mutex);
        if (!impl->latest.pixels || impl->latest.runId != id || impl->current->state.recording)
            return false;
        if (dir.isEmpty()) {
            impl->current->state.error = "请设置可写的采集目录";
            return false;
        }
    }
    impl->current = std::make_shared<Impl::Session>();
    auto &s = *impl->current;
    std::lock_guard state(s.mutex);
    s.options = o;
    s.px = impl->x;
    s.py = impl->y;
    s.key = QFileInfo(dir).fileName();
    s.state.directory = dir;
    impl->releaseFifo();
    if (!single && impl->select) {
        impl->first = impl->expected = impl->select(true);
        if (!impl->first) {
            s.state.error = "无法启用连续录制，预览会话已结束";
            return false;
        }
    }
    s.state.recording = !single;
    return !single || impl->enqueue(impl->latest);
}
void PreviewWriter::stop() {
    std::lock_guard lock(impl->mutex);
    std::lock_guard state(impl->current->mutex);
    impl->current->state.recording = false;
    impl->releaseFifo();
}
RecordingStatus PreviewWriter::status() const {
    std::lock_guard lock(impl->mutex);
    std::lock_guard state(impl->current->mutex);
    return impl->current->state;
}
} // namespace ct::acq
