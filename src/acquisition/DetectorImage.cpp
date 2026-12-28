#include "DetectorImage.h"
#include "SampleFrameTypes.h"
#include "ScanRecipeTypes.h"
#include <cstring>
#include <QCryptographicHash>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <algorithm>

namespace ct::acq {
ErrorInfo applyAreaRecipeRoi(ImageFrame &frame, const AreaScanRoi &roi) {
    if (!roi.enabled) return ErrorInfo::none();
    if (!roi.fitsIn(frame.width, frame.height)) {
        return ErrorInfo::make(
            ErrorCategory::InvalidArgument, "D4343", "AreaScanRoi",
            "配方 ROI 超出当前面阵帧尺寸范围");
    }
    if (roi.x == 0 && roi.y == 0 && roi.width == frame.width && roi.height == frame.height) {
        return ErrorInfo::none();
    }
    if (!frame.pixels ||
        frame.pixels->size() <
            static_cast<std::size_t>(frame.width) * static_cast<std::size_t>(frame.height)) {
        return ErrorInfo::make(
            ErrorCategory::Protocol, "D4343", "AreaScanRoi",
            "面阵帧像素缓冲区不完整，无法执行配方 ROI 裁剪");
    }
    auto cropped = std::make_shared<std::vector<std::uint16_t>>(
        static_cast<std::size_t>(roi.width) * static_cast<std::size_t>(roi.height));
    const auto *src = frame.pixels->data();
    auto *dst = cropped->data();
    for (int row = 0; row < roi.height; ++row) {
        std::memcpy(
            dst + static_cast<std::size_t>(row) * static_cast<std::size_t>(roi.width),
            src + static_cast<std::size_t>(roi.y + row) * static_cast<std::size_t>(frame.width) +
                static_cast<std::size_t>(roi.x),
            static_cast<std::size_t>(roi.width) * sizeof(std::uint16_t));
    }
    if (frame.imageMap.valid()) {
        frame.imageMap.x += roi.x;
        frame.imageMap.y += roi.y;
        frame.imageMap.w = roi.width;
        frame.imageMap.h = roi.height;
    } else {
        DetectorImageMap map;
        map.rawW = frame.width;
        map.rawH = frame.height;
        map.turns = 0;
        map.flipX = false;
        map.flipY = false;
        map.x = roi.x;
        map.y = roi.y;
        map.w = roi.width;
        map.h = roi.height;
        frame.imageMap = map;
    }
    frame.width = roi.width;
    frame.height = roi.height;
    frame.strideBytes = static_cast<std::size_t>(roi.width) * sizeof(std::uint16_t);
    frame.pixels = std::move(cropped);
    return ErrorInfo::none();
}

DetectorImageMap DetectorImageProfile::resolve(int w, int h) const {
    DetectorImageMap t{w, h, turns, flipX, flipY};
    t.w = t.fullW();
    t.h = t.fullH();
    if (auto it = regions.find({w, h}); it != regions.end() && w > 0 && h > 0) {
        auto r = it->second;
        t.x = std::clamp(r[0], 0, t.w - 1);
        t.y = std::clamp(r[1], 0, t.h - 1);
        t.w = std::clamp(r[2], 1, t.w - t.x);
        t.h = std::clamp(r[3], 1, t.h - t.y);
    }
    return t;
}
static QString filePath(const std::wstring &folder, const std::string &key) {
    return QDir(QString::fromStdWString(folder))
        .filePath(QString::fromLatin1(
                      QCryptographicHash::hash(QByteArray::fromStdString(key), QCryptographicHash::Sha256)
                          .toHex()) +
                  ".json");
}
static bool isValidRegionForTransform(int rawW, int rawH, int turns, bool flipX, bool flipY,
                                      const std::array<int, 4> &r) {
    if (rawW <= 0 || rawH <= 0) return false;
    const DetectorImageMap full{rawW, rawH, turns, flipX, flipY};
    const int fw = full.fullW();
    const int fh = full.fullH();
    return r[0] >= 0 && r[1] >= 0 && r[2] > 0 && r[3] > 0 &&
           r[0] <= fw - r[2] && r[1] <= fh - r[3];
}
bool DetectorImageProfile::load(const std::wstring &folder, const std::string &key) {
    *this = {};
    if (folder.empty())
        return true;
    QFile f(filePath(folder, key));
    if (!f.exists())
        return true;
    if (!f.open(QIODevice::ReadOnly) || f.size() > 1048576)
        return false;
    const auto obj = QJsonDocument::fromJson(f.readAll()).object();
    DetectorImageProfile p;
    p.turns = obj["turns"].toInt(-1);
    if (obj["version"].toInt() != 1 || obj["key"].toString().toStdString() != key || p.turns < 0 ||
        p.turns > 3 || !obj["flipX"].isBool() || !obj["flipY"].isBool() || !obj["regions"].isArray())
        return false;
    p.flipX = obj["flipX"].isBool() ? obj["flipX"].toBool() : false;
    p.flipY = obj["flipY"].isBool() ? obj["flipY"].toBool() : false;
    for (auto entry : obj["regions"].toArray()) {
        const auto a = entry.toArray();
        if (a.size() != 6)
            return false;
        int w = a[0].toInt(), h = a[1].toInt();
        std::array<int, 4> r{a[2].toInt(-1), a[3].toInt(-1), a[4].toInt(), a[5].toInt()};
        if (!isValidRegionForTransform(w, h, p.turns, p.flipX, p.flipY, r) ||
            !p.regions.emplace(Size{w, h}, r).second)
            return false;
    }
    *this = std::move(p);
    return true;
}
bool DetectorImageProfile::save(const std::wstring &folder, const std::string &key) const {
    if (folder.empty() || key.empty() || turns < 0 || turns > 3 ||
        !QDir().mkpath(QString::fromStdWString(folder)))
        return false;
    QJsonArray rows;
    for (const auto &[size, r] : regions) {
        if (!isValidRegionForTransform(size.first, size.second, turns, flipX, flipY, r)) {
            return false;
        }
        rows.append(QJsonArray{size.first, size.second, r[0], r[1], r[2], r[3]});
    }
    const auto bytes = QJsonDocument(QJsonObject{{"version", 1},
                                                 {"key", QString::fromStdString(key)},
                                                 {"turns", turns},
                                                 {"flipX", flipX},
                                                 {"flipY", flipY},
                                                 {"regions", rows}})
                           .toJson();
    QSaveFile f(filePath(folder, key));
    return f.open(QIODevice::WriteOnly) && f.write(bytes) == bytes.size() && f.commit();
}
} // namespace ct::acq
