#pragma once

// Widget-free Phase 2 helpers: intuitive BHC preset/strength <-> polynomial conversion,
// radial cupping flatness metric (for Auto-BHC), automatic metal/high-density threshold estimation,
// parametric CL (RotaryTilted / PlanarCircular) ModularViewPose synthesis, and poses.csv import.

#include "processing/recon/ReconTypes.h"

#include <QString>

#include <vector>

namespace ct::recon {

// Returns recommended default BHC strength (0..100%) for a material preset.
double bhcPresetDefaultStrengthPct(BhcMaterialPreset preset) noexcept;

// Converts intuitive BHC strength (0..100%) into strictly monotonic polynomial coefficients
// p' = c0*p + c1*p^2 + c2*p^3 (c0 = 1.0, c1 >= 0, c2 >= 0).
void bhcStrengthToPolyCoeffs(double strengthPct, double outCoeffs[3]) noexcept;

// Estimates an approximate 0..100% strength value from polynomial coefficients.
double bhcPolyCoeffsToStrengthPct(const double coeffs[3]) noexcept;

// Initializes a BeamHardeningConfig from a material preset (sets preset, strengthPct, and polyCoeffs).
void applyBhcMaterialPreset(BeamHardeningConfig *cfg, BhcMaterialPreset preset) noexcept;

// Resolves effective polynomial coefficients for a BeamHardeningConfig:
// uses custom polyCoeffs when preset == Custom or polyCoeffs differ from identity at strengthPct == 0,
// otherwise derives directly from strengthPct (preserving explicit 0% -> identity without falling back to preset).
void resolveEffectiveBhcPolyCoeffs(const BeamHardeningConfig &cfg, double outCoeffs[3]) noexcept;

// Resolves the pre-2622e4f3 (bdda95ea) polynomial coefficients regardless of cfg.enabled; used solely
// for backward-compatible resume verification of non-V1 Helical V4 metadata where BHC was disabled.
void resolveLegacyDisabledBhcPolyCoeffs(const BeamHardeningConfig &cfg, double outCoeffs[3]) noexcept;

// Measures radial cupping error in a reconstructed 2D slice (smaller = flatter/less cupping).
// Compares outer object rim vs inner object core attenuation inside the detected foreground mask.
double evaluateSliceCuppingMetric(const std::vector<float> &slice, int w, int h,
                                  double *signedRimMinusCoreOut = nullptr);

// Automatically estimates a metal / high-density segmentation threshold from a reconstructed volume.
// Returns true if a distinct high-density metallic tail was found; writes fallback threshold otherwise.
bool estimateAutoMetalThreshold(const std::vector<float> &vol, float *outThreshold);

// Generates per-view ModularViewPose vectors for Laminography (CL) matching LEAP set_modularbeam:
//   - RotaryTilted: optical axis tilted clTiltAngleDeg from Z while sample rotates through anglesDeg
//   - PlanarCircular: synchronized source & flat-panel circular orbits parallel to sample XY plane
//   - CustomModularPoses: returns geom.modularPoses directly
std::vector<ModularViewPose> generateLaminographyPoses(const ReconGeometry &geom);

// Loads 12-column poses.csv: srcX,srcY,srcZ,detX,detY,detZ,uX,uY,uZ,vX,vY,vZ (mm / unit vectors).
bool loadModularPosesCsv(const QString &csvPath,
                         std::vector<ModularViewPose> *outPoses,
                         QString *error = nullptr);

// Probes a single 2D Fan-Beam sinogram file (.tif/.tiff/.raw) into ReconDatasetInfo.
ReconDatasetInfo scanSingleSinogram2DFile(const QString &filePath, bool forceRawBinary);

// Loads a single 2D Fan-Beam sinogram image (rows = numAngles, cols = detCols) into a
// flat [numAngles * 1 * detCols] Beer-Lambert attenuation buffer (converting intensity -> -ln(I/I0)
// when values represent raw transmission counts, or preserving post-log attenuation when max <= 16).
bool loadSingleSinogram2DAttenuation(const ReconDatasetInfo &info,
                                     const ReconGeometry &geom,
                                     const std::vector<float> &darkField,
                                     const std::vector<float> &airField,
                                     std::vector<float> *outAttenuation,
                                     QString *error = nullptr);

// Parses Waygate / Phoenix X-ray .pca scan metadata (PlanarCT CL or CBCT).
// Returns true when valid FOD/FDD geometry was extracted; sets *isLaminographyOut when Tilt > 0 or [PlanarCTReco] present.
bool parsePhoenixPcaGeometry(const QString &pcaPath,
                             ReconGeometry *geom,
                             ReconRoiBox *suggestedRoiOut,
                             bool *isLaminographyOut,
                             QString *summaryOut = nullptr);

} // namespace ct::recon
