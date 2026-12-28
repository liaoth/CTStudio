#pragma once

// Internal LEAP Phase 2 solvers: unified ConeBeam/FanBeam/ModularBeam(CL) configuration,
// GPU+CPU forward/backproject dispatch, FBP-CL, iterative OS-SART+TV, Dual-Material iBHC,
// and FS-MAR / NMAR. NEVER include outside src/processing/recon/Leap*.cpp.

#include "processing/recon/ReconTypes.h"

#include <QString>

#include <atomic>
#include <vector>

class tomographicModels;

namespace ct::recon::detail {

// Configures LEAP tomographicModels for ConeBeam, FanBeam (Flat or Curved), or Laminography (Modular-Beam).
bool configureLeapUnifiedGeometry(tomographicModels &tm,
                                  const ReconGeometry &geom,
                                  int subNumRows,
                                  double subCenterRow,
                                  int rowStartInFullDet,
                                  int nx,
                                  int ny,
                                  int nz,
                                  double voxW,
                                  double voxH,
                                  double offsetX,
                                  double offsetY,
                                  double offsetZ,
                                  bool useGpu,
                                  int gpuId,
                                  QString *error);

// GPU + CPU-safe forward projection & backprojection dispatch on an already-configured tomographicModels.
bool leapForwardProject(tomographicModels &tm, float *projOut, float *volIn, bool useGpu, QString *error);
bool leapBackproject(tomographicModels &tm, float *projIn, float *volOut, bool useGpu, QString *error);

// Executes full Phase 2 reconstruction on an already-configured tomographicModels and pre-corrected
// attenuation projection buffer `projBuf`:
//   - ConeBeam / FanBeam: FBP (with Half-Fan padding & Hamming/Hann apodization)
//   - Laminography (CL): FBP-CL or iterative OS-SART + TV
//   - Optional Dual-Material Iterative BHC (iBHC)
//   - Optional Metal Artifact Reduction (FS-MAR or NMAR)
bool executeLeapPhase2Reconstruction(tomographicModels &tm,
                                     const ReconGeometry &geom,
                                     int subNumRows,
                                     double subCenterRow,
                                     int rowStartInFullDet,
                                     int nx,
                                     int ny,
                                     int nz,
                                     double voxW,
                                     double voxH,
                                     double offsetX,
                                     double offsetY,
                                     double offsetZ,
                                     float *projBuf,
                                     float *volBuf,
                                     bool useGpu,
                                     int gpuId,
                                     const std::atomic<bool> *cancelFlag,
                                     QString *error);

} // namespace ct::recon::detail
