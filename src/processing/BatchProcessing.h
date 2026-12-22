#pragma once
#include "io/ImageCodecRegistry.h"
#include "ProcessingPresetStore.h"
#include <QImage>
#include <QJsonArray>
#include <QRect>
#include <array>
#include <atomic>
#include <vector>

namespace ct::proc {

enum class ProcessingBackend { Auto, Cpu, PreferCuda };
enum class Mapping { Batch, PerSlice, Custom, Preserve };
enum class Combine { Separate, Volume, Average, Sliding, Recursive, Stitch, Hdr, Register };
enum class OutOfBoundsMode { Reject = 0, Clip = 1, Skip = 2 };

struct CudaDeviceSummary {
    bool available = false;
    QString name;
    quint64 totalVramBytes = 0;
    quint64 freeVramBytes = 0;
    quint64 budgetVramBytes = 0;
    int computeMajor = 0;
    int computeMinor = 0;
};

struct ConversionPreviewStats {
    bool ok = false;
    QString error;
    QString sourceTypeName;
    QString targetTypeName;
    double minVal = 0.0;
    double maxVal = 0.0;
    double low = 0.0;
    double high = 0.0;
    qint64 totalPixels = 0;
    qint64 finitePixels = 0;
    qint64 invalidPixels = 0;
    qint64 clippedLow = 0;
    qint64 clippedHigh = 0;
    double clippedPercent = 0.0;
    double rmsQuantError = 0.0;
    double maxQuantError = 0.0;
    bool mapped = false;
    std::array<int, 256> histogram{};
    QImage previewImage;
};

struct OutOfBoundsCheckItem {
    QString path;
    int width = 0;
    int height = 0;
    QRect requestedRoi;
    bool outOfBounds = false;
    QString reason;
};

struct BatchProcessingPlan {
    QStringList inputs;
    QString recoverFrom;       // transient, never follow a path specified by a plan file
    QStringList retryOnlyInputs; // transient, re-run only specific failed inputs
    QString directory, extension = "tif", prefix, suffix;
    QString commonInputRoot;
    io::RawImportOptions raw;
    int target = -1, workers = 0, memoryBudgetPercent = 75, quality = 95, groupSize = 0, firstZ = 0, lastZ = -1;
    Mapping mapping = Mapping::Batch;
    ProcessingBackend backend = ProcessingBackend::Auto;
    Combine combine = Combine::Separate;
    OutOfBoundsMode outOfBounds = OutOfBoundsMode::Reject;
    double low = 0, high = 65535;
    QRect roi;
    QSize proportionalBase;
    QHash<QString, QString> groups;
    QHash<QString, QRect> groupRegions;
    QString groupPattern;
    bool split = false, clip = false, cropLast = false, bigEndian = false, manualGeometry = false;
    bool forceRawInput = false;
    bool createJobFolder = true;
    bool preserveDirectoryStructure = false;
    bool addSequenceNumber = false;
    bool deidentifyDicom = false;
    bool strictCudaVerify = false;
    bool verifyPixels = false;
    std::array<double, 3> spacing{1, 1, 1};
    std::vector<double> exposures;
    int stitchMode = 0, columns = 2, window = 4;
    // Full Registration / Stitching / HDR batch options
    QString fixedReferencePath;
    int regTransform = 1;      // RegistrationTransformKind (default RigidEuler2D)
    int regMetric = 0;         // RegistrationMetricKind (default MattesMI)
    int regMaxIterations = 120;
    int regPyramidLevels = 3;
    int regOutputMode = 0;     // RegistrationComparisonKind (0=AlignedMoving, 1=Diff, 2=Checker, 3=RedCyan)
    int stitchBlendMode = 1;   // StitchBlendMode (0=Feather, 1=MultiBandLaplacian)
    double stitchOverlapRatio = 0.25;
    bool stitchGainComp = true;
    bool stitchUseManualStep = false;
    int stitchManualStepX = 0;
    int stitchManualStepY = 0;
    int hdrMode = 0;           // HdrFusionMode (0=IndustrialLinear16Bit, 1=Mertens)
    int hdrToneCurve = 1;      // HdrToneCurve (0=Linear, 1=LogCompress, 2=Reinhard, 3=Drago)
    double hdrDarkFloor = 0.02;
    double hdrSatCeil = 0.96;
    double hdrToneGamma = 1.0;
    ProcessingRecipePreset recipe;

    OutOfBoundsMode effectiveOutOfBoundsMode() const {
        if (outOfBounds != OutOfBoundsMode::Reject)
            return outOfBounds;
        return clip ? OutOfBoundsMode::Clip : OutOfBoundsMode::Reject;
    }

    QJsonObject toJson() const;
    static BatchProcessingPlan fromJson(const QJsonObject &object);
};

struct BatchControl {
    std::atomic_bool cancel{}, pause{};
    std::atomic_int completed{}, total{}, stage{}, skipped{};
    std::atomic<qint64> bytesProcessed{};
};

struct BatchJobReport {
    QString folder, error;
    QJsonArray entries;
    int written = 0, failed = 0, skipped = 0;
    qint64 ms = 0;
    bool canceled = false;
    bool ok() const { return !failed && !canceled && error.isEmpty() && written > 0; }
};

struct BatchJobDiagnosticSummary {
    bool hasRun = false;
    int inputCount = 0;
    int written = 0;
    int failed = 0;
    int skipped = 0;
    bool canceled = false;
    qint64 elapsedMs = 0;
    int backendMode = 0;
    int combineMode = 0;
    QString outputExtension;
    QString errorSummary;
    QString finishedAtUtc;
};

class BatchProcessingEngine {
  public:
    static CudaDeviceSummary queryCudaDevice();
    static BatchJobDiagnosticSummary lastJobDiagnosticSummary();
    static BatchJobReport run(const BatchProcessingPlan &plan, BatchControl &control);
    static QImage preview(const BatchProcessingPlan &plan, const QString &path, QString &error, bool result);
    static bool previewBuffer(const BatchProcessingPlan &plan,
                              const QString &path,
                              io::LoadedCtImage *out,
                              QString &error,
                              bool result);
    static bool previewGroupBuffer(const BatchProcessingPlan &plan,
                                   const QStringList &groupPaths,
                                   io::LoadedCtImage *out,
                                   QString &error);
    static ConversionPreviewStats analyzeConversionPreview(const BatchProcessingPlan &plan,
                                                           const QString &samplePath);
    static std::vector<OutOfBoundsCheckItem> inspectOutOfBounds(const BatchProcessingPlan &plan);
    static bool isCustomRawPath(const QString &path, const BatchProcessingPlan &plan);
};

} // namespace ct::proc
