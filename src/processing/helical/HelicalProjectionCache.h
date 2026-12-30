#pragma once

// RAM-adaptive multi-threaded projection prefetch & memory cache shared by
// single-slice preview and two-stage COR calibration. Widget-free (Qt6::Core).

#include "processing/helical/HelicalTypes.h"
#include "processing/helical/OfflineSlabLedger.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace ct::helical {

// Fast 2D box-binning (specialized for bin == 2, generic fallback for bin > 2).
void bin2DProjection(const float *src, int srcRows, int srcCols, int bin, std::vector<float> *dst);

// Releases all cached projection frames immediately (e.g. on dataset switch or dialog close).
void clearProjectionMemoryCache();

// Current memory bytes held by the helical projection cache.
std::uint64_t projectionMemoryCacheBytes();

// Isolated job-scoped verified projection cache for batch reconstruction.
// Never shared with the interactive preview/COR cache; entries are keyed by exact
// (frameIndex, framePath, expectedSha256, expectedSizeBytes, decodeTag, linearMapping, bin)
// and precision-checked before hit so unverified previews or alien frames can never leak into batch output.
class VerifiedProjectionCache final {
public:
    explicit VerifiedProjectionCache(std::uint64_t budgetBytes = 0);
    ~VerifiedProjectionCache();

    VerifiedProjectionCache(const VerifiedProjectionCache &) = delete;
    VerifiedProjectionCache &operator=(const VerifiedProjectionCache &) = delete;

    std::uint64_t cachedBytes() const;
    std::size_t entryCount() const;
    void clear();

private:
    friend class ParallelProjectionStream;
    struct State;
    std::unique_ptr<State> state_;
};

// Streams a sequence of projection indices in exact order using:
//   1) RAM-adaptive memory cache (interactive preview/COR cache when expectedFrameRecords is null,
//      or isolated VerifiedProjectionCache when expectedFrameRecords is provided)
//   2) Multi-threaded concurrent disk I/O + parallel bin2D prefetch window for cache misses.
class ParallelProjectionStream final {
public:
    ParallelProjectionStream(const DatasetScanInfo &info,
                             const HelicalGeometryParams &params,
                             std::vector<int> viewIndices,
                             int binFactor,
                             HardwareProfile profile,
                             bool populateCache,
                             const std::atomic<bool> *cancelFlag = nullptr,
                             bool forceExactFloat32Cache = false,
                             std::uint64_t budgetCapOverrideBytes = 0,
                             int readerThreadsOverride = 0,
                             int prefetchWindowOverride = 0,
                             const std::vector<CommittedSliceRecord> *expectedFrameRecords = nullptr,
                             std::shared_ptr<VerifiedProjectionCache> verifiedCache = nullptr);
    ~ParallelProjectionStream();

    ParallelProjectionStream(const ParallelProjectionStream &) = delete;
    ParallelProjectionStream &operator=(const ParallelProjectionStream &) = delete;

    // Fetches frame at sequence position seqIdx (must be called sequentially 0, 1, ..., N-1).
    // Returns a shared_ptr to the float32 frame buffer (binned if binFactor > 1).
    // Sets *outCanceled=true (when non-null) strictly when returning false due to cancellation
    // rather than an I/O or input-verification failure.
    bool next(std::size_t seqIdx,
              std::shared_ptr<const std::vector<float>> *outFrame,
              QString *error = nullptr,
              bool *outCanceled = nullptr);

    int readerThreadsUsed() const noexcept { return readerThreads_; }
    std::size_t windowSize() const noexcept { return windowSize_; }
    std::size_t cacheHits() const noexcept { return cacheHits_.load(std::memory_order_relaxed); }
    std::size_t totalFrames() const noexcept { return viewIndices_.size(); }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::vector<int> viewIndices_;
    int readerThreads_ = 1;
    std::size_t windowSize_ = 2;
    std::atomic<std::size_t> cacheHits_{0};
};

// Optional deterministic test synchronization hook (snapshotted once per HelicalEngine batch run):
// frameSeqIdx == -1 right before slab stream creation; frameSeqIdx >= 0 right before stream.next(frameSeqIdx).
using HelicalSlabStreamHook = std::function<void(int slabIdx, int frameSeqIdx)>;
void setHelicalSlabStreamHookForTest(HelicalSlabStreamHook hook);
HelicalSlabStreamHook snapshotHelicalSlabStreamHookForTest();

// Optional deterministic test synchronization hooks (snapshotted once per ParallelProjectionStream):
//   onConsumerWaiting(seqIdx): invoked inside next(seqIdx) while holding the stream mutex right before
//       cvCons.wait releases the mutex and parks the consumer (must not call back into the stream).
//   onWorkerBeforeDispatchCheck(nextDispatch): invoked in reader workers with the stream mutex unlocked
//       right before re-acquiring the mutex to check stop/cancelFlag and dispatch the next frame.
struct ParallelProjectionStreamTestHooks {
    std::function<void(std::size_t seqIdx)> onConsumerWaiting;
    std::function<void(std::size_t nextDispatch)> onWorkerBeforeDispatchCheck;
};
void setParallelProjectionStreamTestHooksForTest(ParallelProjectionStreamTestHooks hooks);
ParallelProjectionStreamTestHooks snapshotParallelProjectionStreamTestHooksForTest();

} // namespace ct::helical
