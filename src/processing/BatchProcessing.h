#pragma once
#include "io/ImageCodecRegistry.h"
#include "ProcessingPresetStore.h"
#include <QRect>
#include <QJsonArray>
namespace ct::proc {
enum class ProcessingBackend { Auto, Cpu, PreferCuda };
enum class Mapping { Batch, PerSlice, Custom, Preserve };
enum class Combine { Separate, Volume, Average, Sliding, Recursive, Stitch, Hdr, Register };
struct BatchProcessingPlan {
    QStringList inputs;
    QString recoverFrom; // transient, never follow a path specified by a plan file
    QString directory, extension = "tif", prefix, suffix;
    io::RawImportOptions raw;
    int target = -1, workers = 0, quality = 95, groupSize = 0, firstZ = 0, lastZ = -1;
    Mapping mapping = Mapping::Batch;
    ProcessingBackend backend = ProcessingBackend::Auto;
    Combine combine = Combine::Separate;
    double low = 0, high = 65535;
    QRect roi;
    QSize proportionalBase;
    QHash<QString, QString> groups;
    QHash<QString, QRect> groupRegions;
    QString groupPattern;
    bool split = false, clip = false, cropLast = false, bigEndian = false, manualGeometry = false;
    std::array<double, 3> spacing{1, 1, 1};
    std::vector<double> exposures;
    int stitchMode = 0, columns = 2, window = 4;
    ProcessingRecipePreset recipe;
    QJsonObject toJson() const;
    static BatchProcessingPlan fromJson(const QJsonObject &object);
};
struct BatchControl {
    std::atomic_bool cancel{}, pause{};
    std::atomic_int completed{}, total{}, stage{};
};
struct BatchJobReport {
    QString folder, error;
    QJsonArray entries;
    int written = 0, failed = 0;
    qint64 ms = 0;
    bool canceled = false;
    bool ok() const { return !failed && !canceled && error.isEmpty() && written > 0; }
};
class BatchProcessingEngine {
  public:
    static BatchJobReport run(const BatchProcessingPlan &plan, BatchControl &control);
    static QImage preview(const BatchProcessingPlan &plan, const QString &path, QString &error, bool result);
};
} // namespace ct::proc
