#pragma once

// Shared widget-free acquisition detector geometry, principal point mapping, and center-calibration
// policy used identically across Circular CBCT, TX-offset CBCT, Helical, Online, Offline, Batch,
// and Pause/Resume paths. Strictly Qt6::Core only (NO QWidget, NO LEAP headers).

#include <QJsonObject>
#include <QString>

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace ct::recon {

enum class CorInitMode {
    LockedManual = 0,
    PendingAuto
};

enum class ReconCenterPolicy {
    AutoCalibrate = 0,            // Default: follow session corInitMode / run vCenter + COR image calibration
    AcquisitionGeometryDirect = 1, // Field direct mode: raw size + ROI (+ calibrated raw PP if present + corResidualPx), ZERO image search
    ManualFixed = 2               // Operator-supplied fixed uCorPx / vCenterPx
};

enum class PrincipalPointResolutionMode {
    RequireExplicit = 0,          // Original strict v1 protocol: missing principal point arrays MUST fail
    AllowRawSizeMidpointFallback  // Direct acquisition-geometry mode: prefer calibrated raw PP, else derive ((W-1)/2, (H-1)/2)
};

enum class CorCenterSource {
    LockedManual = 0,               // Explicitly locked from scan_session.json (LockedManual)
    HistoricalVerifiedSeed,         // Matched verified historical residual (provisional until confirmed)
    NominalGeometrySeed,            // Zero residual with actual TX & current principal point (provisional until confirmed)
    CurrentScanAutoConfirmed,       // Independently solved & confirmed on current scan
    AcquisitionGeometryCalibrated,  // Direct mode using calibrated opticalPrincipalPointRawPx (+ corResidualPx)
    AcquisitionGeometryRawMidpoint  // Direct mode using raw readout midpoint ((W-1)/2,(H-1)/2) + ROI (+ corResidualPx)
};

struct DetectorModeDescriptor {
    QString model;
    QString modeId;
    int binX = 1;
    int binY = 1;
    int rawWidth = 0;
    int rawHeight = 0;
    double basePixelWidthMm = 0.0;  // Unbinned physical detector pitch (optional; checked vs pixelWidthMm if > 0)
    double basePixelHeightMm = 0.0;
    double pixelWidthMm = 0.139;    // Effective binned pitch = basePixelWidthMm * binX
    double pixelHeightMm = 0.139;
    double configuredFrameRateHz = 0.0;

    // Post-readout DetectorImageMap (applied before writing committed cropped projections)
    int clockwiseDegrees = 0; // 0, 90, 180, 270
    bool flipX = false;
    bool flipY = false;
    int roiX = 0;
    int roiY = 0;
    int roiW = 0;
    int roiH = 0;

    // Optical principal point strictly separated from crop & COR residual.
    // Explicit presence flags prevent confusing missing JSON fields with legitimate coordinate 0.0.
    bool hasAcquisitionGeometry = false;
    bool hasOpticalPrincipalPointRaw = false;
    bool hasPrincipalPointOutput = false;
    bool principalPointDerivedFromRawSize = false;
    bool hasExplicitCorResidual = false;

    double opticalPrincipalPointRawX = 0.0;
    double opticalPrincipalPointRawY = 0.0;
    double principalPointOutputX = 0.0;
    double principalPointOutputY = 0.0;
    CorInitMode corInitMode = CorInitMode::LockedManual;
    double corResidualPx = 0.0;
    double detectorTiltDeg = 0.0;

    void mapRawToOutput(double uRaw, double vRaw, double *outU, double *outV) const noexcept {
        const int turns = ((clockwiseDegrees / 90) % 4 + 4) % 4;
        const double rw = static_cast<double>(std::max(1, rawWidth) - 1);
        const double rh = static_cast<double>(std::max(1, rawHeight) - 1);
        double u = uRaw;
        double v = vRaw;
        double rotW = rw;
        double rotH = rh;
        if (turns == 1) {
            u = rh - vRaw;
            v = uRaw;
            rotW = rh;
            rotH = rw;
        } else if (turns == 2) {
            u = rw - uRaw;
            v = rh - vRaw;
        } else if (turns == 3) {
            u = vRaw;
            v = rw - uRaw;
            rotW = rh;
            rotH = rw;
        }
        if (flipX) u = rotW - u;
        if (flipY) v = rotH - v;
        if (outU) *outU = u - static_cast<double>(roiX);
        if (outV) *outV = v - static_cast<double>(roiY);
    }

    bool validateDetectorBoundsAndPitch(QString *error) const;

    bool resolveAndValidatePrincipalPoint(PrincipalPointResolutionMode mode,
                                          QString *error,
                                          double tolPx = 1e-3);

    bool validatePrincipalPointMapping(QString *error, double tolPx = 1e-3) const;

    double effectiveCenterColPx() const noexcept { return principalPointOutputX + corResidualPx; }
};

struct AcquisitionGeometrySummary {
    bool present = false;
    bool valid = false;
    DetectorModeDescriptor detector;
    CorCenterSource centerSource = CorCenterSource::LockedManual;
    double resolvedUCorPx = 0.0;
    double resolvedVCenterPx = 0.0;
    QString sourceSummary;
    QString errorText;
};

// Strict JSON parsing for scan_session.json `geometry.detector` or compatible detector objects.
// Rejects non-numeric/malformed principal point arrays instead of coercing them to 0.0.
bool parseDetectorModeFromJson(const QJsonObject &detObj,
                               DetectorModeDescriptor *outDet,
                               PrincipalPointResolutionMode ppMode,
                               QString *error);

// Strict zero-based coordinate parser accepting [minVal, maxVal] (including exact 0.0) while
// rejecting missing keys, strings, booleans, nulls, NaN/Inf, and out-of-range values.
bool readStrictJsonCoordinate(const QJsonObject &obj,
                              const QStringList &keys,
                              double minVal,
                              double maxVal,
                              double *outVal,
                              bool *outKeyPresent = nullptr,
                              bool *outInvalidFormat = nullptr);

// Formats a human-readable provenance summary for AcquisitionGeometryDirect mode, explicitly
// labeling zero residual as a geometric assumption (raw center != measured mechanical axis).
QString formatAcquisitionDirectCenterNote(const DetectorModeDescriptor &det,
                                          double effectiveUCorPx,
                                          double effectiveVCenterPx);

QString reconCenterPolicyToString(ReconCenterPolicy p);
ReconCenterPolicy reconCenterPolicyFromString(const QString &s);
QString corCenterSourceToString(CorCenterSource s);
CorCenterSource corCenterSourceFromString(const QString &s);

struct ReconDatasetInfo;
struct ReconGeometry;
struct ReconSessionHeader;
struct IncrementalSessionOptions;
struct CorTaskRecord;

// Parses a ctstudio-recon-session/v1 directory into ReconDatasetInfo using the exact same
// CommittedStreamProjectionSource & DetectorModeDescriptor mapping (AllowRawSizeMidpointFallback).
// Returns true if scan_session.json exists in `sessionDir` (even if invalid, populating errorText).
bool tryScanSessionV1ToDatasetInfo(const QString &sessionDir, ReconDatasetInfo *outInfo);

// Resolves AcquisitionGeometryDirect (uCorPx, vCenterPx) for offline/batch/UI geometry from a
// scanned AcquisitionGeometrySummary. Fails closed when acquisition geometry is missing or invalid.
bool resolveAcquisitionDirectCenter(const AcquisitionGeometrySummary &acq,
                                    const ReconGeometry &geom,
                                    double *outUCorPx,
                                    double *outVCenterPx,
                                    CorCenterSource *outSource,
                                    QString *outSummaryNote,
                                    QString *outError);

// Shared initial COR & center-policy resolver for BOTH LeapIncrementalReconSession (CBCT / TX)
// and HelicalIncrementalReconSession (Helical). Enforces fail-closed validation and zero-search
// locking for AcquisitionGeometryDirect.
bool configureSessionInitialCorState(const ReconSessionHeader &header,
                                     const IncrementalSessionOptions &options,
                                     CorTaskRecord *corRecord,
                                     double *outUCorPx,
                                     double *outVCenterPx,
                                     QString *outError);

} // namespace ct::recon
