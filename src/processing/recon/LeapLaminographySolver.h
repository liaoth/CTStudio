#pragma once

// Dedicated LLNL/LEAP Modular-Beam Computed Laminography (CL) solver helpers:
//   - Multi-threaded, cosine edge-tapered 1D horizontal ramp filter (truncation-safe, reusable for COR)
//   - FBP-CL and full-3D XY-padded Ordered-Subsets OS-SART + TV reconstruction

#include "processing/recon/ReconTypes.h"

#include <QString>

#include <atomic>
#include <vector>

class tomographicModels;

namespace ct::recon::detail {

// Multi-threaded 1D horizontal ramp filter with smooth cosine edge-extension padding
// to suppress lateral truncation ringing on wide planar objects (e.g. PCBs).
void applyModularRampFilterColumns(float *proj,
                                   int numAngles,
                                   int numRows,
                                   int numCols,
                                   double pixelWidthMm,
                                   FdkFilterKernel kernel);

// Scale-aware 3D Huber-TV denoising step on CPU.
void applySimpleTvDenoiseCpu(std::vector<float> &vol, int nz, int ny, int nx, float beta, int iters);

// Executes CL (Laminography / Modular-Beam) FBP-CL or full-3D OS-SART + TV reconstruction.
// Note: when nz <= 1, OS-SART+TV automatically routes to FBP-CL because single-slice 3D iterative
// fitting against oblique 3D rays is ill-posed.
bool executeLaminographyReconstruction(tomographicModels &tm,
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
                                       const float *projSrc,
                                       float *volOut,
                                       bool useGpu,
                                       int gpuId,
                                       const std::atomic<bool> *cancelFlag,
                                       QString *error);

} // namespace ct::recon::detail
