#pragma once

// Exact Katsevich lookup tables and multi-threaded CPU reference implementation
// (filtering + fused voxel-driven helical cone-beam backprojection).
// Used for no-GPU fallback and CUDA-vs-CPU precision verification. Widget-free.

#include "processing/helical/HelicalTypes.h"

#include <atomic>
#include <cstdint>
#include <vector>

namespace ct::helical {

struct KatsevichTables {
    int detRows = 0;
    int detCols = 0;
    int rebinRows = 0;
    int nFft = 0;
    double deltaS = 0.0;
    double uCorPx = 0.0;

    // Lookup tables matching pykatsevich / Noo et al., with clamped revFrac0 in [0, 1]
    // and exact sub-pixel geometric COR offset directly in colCoords (zero shift blur!).
    std::vector<std::int32_t> fwdIdx;  // (rebinRows * detCols)
    std::vector<float> fwdFrac;        // (rebinRows * detCols)
    std::vector<std::int32_t> revIdx0; // (detRows * detCols)
    std::vector<float> revFrac0;       // (detRows * detCols)
    std::vector<float> tdMask;         // (detRows * detCols)
    std::vector<float> coeffCol;       // ((detRows-1) * (detCols-1))
    std::vector<float> coeffRow;       // ((detRows-1) * (detCols-1))
    std::vector<float> lenCorr;        // ((detRows-1) * (detCols-1))
    std::vector<float> hilbertKernel;  // (2*detCols - 1)
};

// Precomputes all Katsevich geometry & filtering tables for exact sub-pixel uCorPx.
KatsevichTables buildKatsevichTables(const HelicalGeometryParams &params,
                                     const HelicalRoiBox &roi);

// Computes exact angle (radians) and source Z (mm) for frame index k in [0, totalFrames).
void computeViewPose(const HelicalGeometryParams &params,
                     int frameIdx,
                     double *outAngleRad,
                     double *outSourceZMm) noexcept;

// Computes inclusive frame index range [kLo, kHi] required to cover slab [zMinMm, zMaxMm].
void computeRequiredViewRange(const HelicalGeometryParams &params,
                              const HelicalRoiBox &roi,
                              double slabZMinMm,
                              double slabZMaxMm,
                              int *outKLo,
                              int *outKHi) noexcept;

// Preprocesses one raw projection on CPU: flat-field / air-drift / -log / vertical+CCW flip.
void preprocessProjectionCpu(const float *raw,
                             const float *airField,
                             const HelicalGeometryParams &params,
                             std::vector<float> *outAtt);

// Runs exact Katsevich filtering (diff -> fwd rebin -> exact Hilbert conv -> rev rebin -> TD mask)
// on one adjacent projection pair (p0, p1) using multi-threaded CPU.
void filterPairKatsevichCpu(const float *p0,
                            const float *p1,
                            const HelicalGeometryParams &params,
                            const KatsevichTables &tables,
                            int numThreads,
                            std::vector<float> *outFiltered);

// Exact fused voxel-driven helical cone-beam backprojection for one filtered view into slab volume.
// Accumulates into recVolume (nz x ny x nx, row-major z-major).
void backprojectViewCpu(const float *filteredProj,
                        const HelicalGeometryParams &params,
                        double angleRad,
                        double sourceZMm,
                        double xMinMm,
                        double yMinMm,
                        double zMinMm,
                        double voxMm,
                        int nx,
                        int ny,
                        int nz,
                        double uCorPx,
                        int numThreads,
                        float *recVolume);

} // namespace ct::helical
