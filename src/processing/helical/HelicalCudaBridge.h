#pragma once

// Internal helper converting Qt-level helical structs to pure-C++ CUDA descriptors.

#ifdef CT_HELICAL_CUDA
#include "processing/helical/HelicalCuda.h"
#include "processing/helical/HelicalKatsevichCpu.h"
#include "processing/helical/HelicalTypes.h"

namespace ct::helical::detail {

inline cuda::CudaHelicalConfig toCudaCfg(const HelicalGeometryParams &p, const KatsevichTables &t) {
    cuda::CudaHelicalConfig c;
    c.detRows = t.detRows;
    c.detCols = t.detCols;
    c.rebinRows = t.rebinRows;
    c.nFft = t.nFft;
    c.sodMm = p.sodMm;
    c.sddMm = p.sddMm;
    c.pixelSizeMm = p.pixelSizeMm;
    c.vCenterPx = p.effectiveVCenterPx();
    c.deltaS = t.deltaS;
    c.projsPerTurn = p.projsPerTurn;
    c.verticalFlip = p.verticalFlip;
    c.horizontalFlip = (p.rotationDir == RotationDirection::CounterClockwise);
    c.perViewAirDriftNorm = p.perViewAirDriftNorm;
    c.airBorderWidthPx = p.airBorderWidthPx;
    c.bhcEnabled = p.bhcEnabled;
    c.bhcC0 = static_cast<float>(p.bhcPolyCoeffs[0]);
    c.bhcC1 = static_cast<float>(p.bhcPolyCoeffs[1]);
    c.bhcC2 = static_cast<float>(p.bhcPolyCoeffs[2]);
    return c;
}

inline cuda::CudaKatsevichTables toCudaTables(const KatsevichTables &t) {
    cuda::CudaKatsevichTables ct;
    ct.fwdIdx = t.fwdIdx.data();
    ct.fwdFrac = t.fwdFrac.data();
    ct.revIdx0 = t.revIdx0.data();
    ct.revFrac0 = t.revFrac0.data();
    ct.tdMask = t.tdMask.data();
    ct.coeffCol = t.coeffCol.data();
    ct.coeffRow = t.coeffRow.data();
    ct.lenCorr = t.lenCorr.data();
    ct.hilbertKernel = t.hilbertKernel.data();
    ct.hilbertKernelLen = static_cast<int>(t.hilbertKernel.size());
    return ct;
}

} // namespace ct::helical::detail
#endif
