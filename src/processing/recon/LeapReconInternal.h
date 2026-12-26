#pragma once

// Internal helpers shared across LeapReconBackend.cpp and LeapReconBatch.cpp.
// NEVER include this header outside src/processing/recon/Leap*.cpp.

#include "processing/recon/ReconTypes.h"

#include <QString>

#include <vector>

class tomographicModels;

namespace ct::recon::detail {

bool configureLeapConeBeam(tomographicModels &tm,
                           const ReconGeometry &geom,
                           int subNumRows,
                           double subCenterRow,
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

bool executeLeapFbpConfigured(tomographicModels &tm,
                              const ReconGeometry &geom,
                              float *projBuf,
                              float *volBuf,
                              bool useGpu,
                              QString *error);

struct SliceWindowStats {
    float minVal = 0.0f;
    float maxVal = 0.0f;
    float p001Val = 0.0f;
    float p01Val = 0.0f;
    float p995Val = 0.0f;
    float p9995Val = 0.0f;
};

SliceWindowStats computeSliceWindowStats(const std::vector<float> &pix);
void computeSliceStats(const std::vector<float> &pix, float *mn, float *mx, float *p01, float *p995);

void computeAntiClipping16BitWindow(const std::vector<SliceWindowStats> &probes,
                                    float *outFloatMin,
                                    float *outFloatMax);

bool resolveLeapUseGpu(bool forceCpu, HardwareProfile profile, const HardwareCaps &caps, int *gpuIdOut);

} // namespace ct::recon::detail
