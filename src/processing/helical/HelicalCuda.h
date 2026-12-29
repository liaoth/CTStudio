#pragma once

// Pure C++/CUDA fused Katsevich helical CT engine (ZERO Qt headers for clean nvcc compilation).

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace ct::helical::cuda {

struct CudaDeviceDesc {
    int deviceId = 0;
    std::string name;
    int ccMajor = 0;
    int ccMinor = 0;
    std::uint64_t totalVramBytes = 0;
    std::uint64_t freeVramBytes = 0;
};

struct CudaHelicalConfig {
    int detRows = 0;
    int detCols = 0;
    int rebinRows = 0;
    int nFft = 0;
    double sodMm = 237.9147;
    double sddMm = 907.2879;
    double pixelSizeMm = 0.139;
    double vCenterPx = -1.0;
    double deltaS = 0.0;
    int projsPerTurn = 1440;
    bool verticalFlip = true;
    bool horizontalFlip = false; // true when CCW
    bool perViewAirDriftNorm = true;
    int airBorderWidthPx = 40;
    bool bhcEnabled = false;
    float bhcC0 = 1.0f;
    float bhcC1 = 0.0f;
    float bhcC2 = 0.0f;
};

struct CudaKatsevichTables {
    const std::int32_t *fwdIdx = nullptr;  // (rebinRows * detCols)
    const float *fwdFrac = nullptr;        // (rebinRows * detCols)
    const std::int32_t *revIdx0 = nullptr; // (detRows * detCols)
    const float *revFrac0 = nullptr;       // (detRows * detCols)
    const float *tdMask = nullptr;         // (detRows * detCols)
    const float *coeffCol = nullptr;       // ((detRows-1) * (detCols-1))
    const float *coeffRow = nullptr;       // ((detRows-1) * (detCols-1))
    const float *lenCorr = nullptr;        // ((detRows-1) * (detCols-1))
    const float *hilbertKernel = nullptr;  // (2*detCols - 1)
    int hilbertKernelLen = 0;
};

// Enumerates all available CUDA GPUs with live free/total VRAM.
std::vector<CudaDeviceDesc> probeCudaDevices();

// Queries current free VRAM bytes on a specific deviceId.
std::uint64_t queryFreeVramBytes(int deviceId);

class HelicalCudaSession final {
public:
    HelicalCudaSession();
    ~HelicalCudaSession();

    HelicalCudaSession(const HelicalCudaSession &) = delete;
    HelicalCudaSession &operator=(const HelicalCudaSession &) = delete;

    bool initialize(int deviceId,
                    const CudaHelicalConfig &cfg,
                    const CudaKatsevichTables &tables,
                    const float *airField,
                    int slabNx,
                    int slabNy,
                    int slabNz,
                    std::string *error = nullptr);

    void resetVolume();

    bool uploadAndPreprocess(const float *hostRaw, int slot, std::string *error = nullptr);

    bool filterAndBackprojectSlab(int prevSlot,
                                  int nextSlot,
                                  double angleRad,
                                  double sourceZMm,
                                  double xMinMm,
                                  double yMinMm,
                                  double zMinMm,
                                  double voxMm,
                                  double uCorPx,
                                  std::string *error = nullptr);

    bool filterAndBackprojectMultiCor(int prevSlot,
                                      int nextSlot,
                                      double angleRad,
                                      double sourceZMm,
                                      double xMinMm,
                                      double yMinMm,
                                      double zMm,
                                      double voxMm,
                                      const std::vector<double> &candidateCorsPx,
                                      std::string *error = nullptr);

    bool downloadVolume(float *hostDst, int nzToCopy, std::string *error = nullptr);
    bool downloadVolumeSliceRange(float *hostDst, int zStart, int nzToCopy, std::string *error = nullptr);

    bool debugFilterPair(const float *hostRaw0,
                         const float *hostRaw1,
                         std::vector<float> *outFiltered,
                         std::string *error = nullptr);

    int deviceId() const noexcept;
    int slabNz() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace ct::helical::cuda
