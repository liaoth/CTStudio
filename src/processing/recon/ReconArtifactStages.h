#pragma once

// Widget-free pluggable projection-domain artifact correction stages.
// Strictly Qt6::Core only (NO QWidget, NO LEAP headers).

#include "processing/recon/ReconTypes.h"

#include <QString>

#include <cstddef>
#include <vector>

namespace ct::recon {

// Validates artifact pipeline options (rejecting unimplemented reserved methods fail-closed).
bool validateArtifactPipelineOptions(const ArtifactPipelineOptions &opts, QString *error);
bool validateArtifactPipelineOptionsForModality(ReconModality modality,
                                                const ArtifactPipelineOptions &opts,
                                                QString *error);

// Applies dark subtraction, flat-field normalization, optional per-view border air drift,
// and Beer-Lambert negative log to a single raw detector frame (rowStart..rowEnd inclusive).
// Output row 0 corresponds to detector row `rowStart` (or vertically flipped if `flipRows`).
void convertRawFrameToAttenuationSlab(const float *rawFrame,
                                      const float *darkField, // nullable
                                      const float *airField,
                                      int detRows,
                                      int detCols,
                                      int rowStart,
                                      int rowEnd,
                                      bool verticalFlip,
                                      bool perViewAirDriftNorm,
                                      int airBorderWidthPx,
                                      float *outSlabView);

// Applies configured ring artifact removal (ProjectionStripeMedian or LeapFastRing)
// to a 3D projection block shaped [numViews * slabRows * detCols].
bool applyRingRemovalToSlab(float *projBlock,
                            int numViews,
                            int slabRows,
                            int detCols,
                            const RingRemovalConfig &cfg,
                            QString *error = nullptr);

// Computes the 2D horizontal median-residual stripe correction image from an accumulated
// sum of `numViews` attenuation frames (size `rows * cols`):
//   delta(r, c) = clamp(strength, 0, 1) * (mean(r, c) - median_{k in [c-rad, c+rad]} mean(r, k))
// where `rad = clamp(radiusPx, 1, 32)`. Callers retain their own frame-loading and caching.
void computeHorizontalStripeDeltaFromSumImage(const std::vector<double> &sumImage,
                                              int numViews,
                                              int rows,
                                              int cols,
                                              int radiusPx,
                                              double strength,
                                              std::vector<float> *outStripeDelta);

// Applies configured single-material polynomial beam hardening correction
// p' = c0 * p + c1 * p^2 + c2 * p^3 to [numViews * slabRows * detCols].
bool applyBeamHardeningToSlab(float *projBlock,
                              int numViews,
                              int slabRows,
                              int detCols,
                              const BeamHardeningConfig &cfg,
                              QString *error = nullptr);

// Applies 1D frequency-domain Hamming or Hann apodization along detector columns
// (complements LEAP's native Ram-Lak / Shepp-Logan / Cosine ramp filters).
void applyApodizationWindowToSlab(float *projBlock,
                                  int numViews,
                                  int slabRows,
                                  int detCols,
                                  FdkFilterKernel kernel);

// Applies Wang/Parker smooth Half-Fan redundancy weighting and symmetric zero-padding
// for offset-detector 360-deg scans so GPU and CPU FDK execute identically without
// relying on upstream LEAP's padOnLeft GPU kernel path. Returns true if padded.
bool prepareOffsetScanPaddedSlab(const float *srcProj,
                                 int numViews,
                                 int slabRows,
                                 int detCols,
                                 const ReconGeometry &geom,
                                 std::vector<float> *outPadded,
                                 int *outNewCols,
                                 double *outNewCenterCol);

// Internal bridge implemented inside LeapReconBackend.cpp so LEAP headers never leak here.
bool runLeapFastRingRemovalBridge(float *projBlock,
                                  int numViews,
                                  int slabRows,
                                  int detCols,
                                  double strength,
                                  int iterations,
                                  QString *error);

} // namespace ct::recon
