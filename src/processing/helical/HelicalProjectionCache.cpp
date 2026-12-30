#include "processing/helical/HelicalProjectionCache.h"

#include "processing/helical/HelicalDatasetIO.h"
#include "processing/helical/HelicalScheduler.h"

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <list>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace ct::helical {

void bin2DProjection(const float *src, int srcRows, int srcCols, int bin, std::vector<float> *dst) {
    const int dr = srcRows / bin;
    const int dc = srcCols / bin;
    dst->resize(static_cast<std::size_t>(dr) * static_cast<std::size_t>(dc));
    if (bin == 2) {
        for (int r = 0; r < dr; ++r) {
            const float *s0 = src + static_cast<std::size_t>(r * 2) * srcCols;
            const float *s1 = s0 + srcCols;
            float *outRow = dst->data() + static_cast<std::size_t>(r) * dc;
            for (int c = 0; c < dc; ++c) {
                const int c2 = c * 2;
                outRow[c] = 0.25f * (s0[c2] + s0[c2 + 1] + s1[c2] + s1[c2 + 1]);
            }
        }
        return;
    }
    const float inv = 1.0f / static_cast<float>(bin * bin);
    for (int r = 0; r < dr; ++r) {
        float *outRow = dst->data() + static_cast<std::size_t>(r) * dc;
        for (int c = 0; c < dc; ++c) {
            float sum = 0.0f;
            for (int br = 0; br < bin; ++br) {
                const float *sRow = src + static_cast<std::size_t>(r * bin + br) * srcCols + c * bin;
                for (int bc = 0; bc < bin; ++bc) sum += sRow[bc];
            }
            outRow[c] = sum * inv;
        }
    }
}

namespace {

struct MappingIdentity {
    bool mapped = false;
    std::uint64_t slopeBits = 0;
    std::uint64_t interceptBits = 0;

    bool operator==(const MappingIdentity &o) const noexcept {
        return mapped == o.mapped && slopeBits == o.slopeBits && interceptBits == o.interceptBits;
    }
};

std::size_t hashMappingIdentity(const MappingIdentity &m) noexcept {
    if (!m.mapped) return 0;
    return static_cast<std::size_t>(m.slopeBits * 11400714819323198485ULL) ^
           static_cast<std::size_t>(m.interceptBits * 14029467366897019727ULL) ^ 1ULL;
}

MappingIdentity makeMappingIdentity(const DatasetScanInfo &info, int frameIdx) noexcept {
    MappingIdentity id;
    if (frameIdx >= 0 && static_cast<std::size_t>(frameIdx) < info.frameMappings.size()) {
        const auto &m = info.frameMappings[static_cast<std::size_t>(frameIdx)];
        if (m.mapped) {
            id.mapped = true;
            const double sl = (m.slope == 0.0) ? 0.0 : m.slope;
            const double ic = (m.intercept == 0.0) ? 0.0 : m.intercept;
            std::memcpy(&id.slopeBits, &sl, sizeof(double));
            std::memcpy(&id.interceptBits, &ic, sizeof(double));
        }
    }
    return id;
}

QString framePathFor(const DatasetScanInfo &info, int frameIdx) {
    return (frameIdx >= 0 && frameIdx < info.framePaths.size()) ? info.framePaths[frameIdx] : QString();
}

struct CacheKey {
    QString datasetTag;
    QString framePath;
    MappingIdentity mapping;
    int bin = 1;
    int frameIndex = 0;

    bool operator==(const CacheKey &o) const noexcept {
        return bin == o.bin && frameIndex == o.frameIndex && mapping == o.mapping &&
               framePath == o.framePath && datasetTag == o.datasetTag;
    }
};

struct CacheKeyHash {
    std::size_t operator()(const CacheKey &k) const noexcept {
        std::size_t h = qHash(k.datasetTag);
        h ^= qHash(k.framePath) * 1099511628211ULL;
        h ^= hashMappingIdentity(k.mapping);
        h ^= static_cast<std::size_t>(k.bin) * 2654435761ULL;
        h ^= static_cast<std::size_t>(k.frameIndex) * 2246822519ULL;
        return h;
    }
};

struct VerifiedCacheKey {
    QString decodeTag;
    QString framePath;
    QString expectedSha256;
    std::int64_t expectedSizeBytes = 0;
    MappingIdentity mapping;
    int bin = 1;
    int frameIndex = 0;

    bool operator==(const VerifiedCacheKey &o) const noexcept {
        return bin == o.bin && frameIndex == o.frameIndex &&
               expectedSizeBytes == o.expectedSizeBytes && mapping == o.mapping &&
               expectedSha256 == o.expectedSha256 && framePath == o.framePath &&
               decodeTag == o.decodeTag;
    }
};

struct VerifiedCacheKeyHash {
    std::size_t operator()(const VerifiedCacheKey &k) const noexcept {
        std::size_t h = qHash(k.decodeTag);
        h ^= qHash(k.framePath) * 1099511628211ULL;
        h ^= qHash(k.expectedSha256) * 2654435761ULL;
        h ^= static_cast<std::size_t>(k.expectedSizeBytes) * 2246822519ULL;
        h ^= hashMappingIdentity(k.mapping);
        h ^= static_cast<std::size_t>(k.bin) * 1315423911ULL;
        h ^= static_cast<std::size_t>(k.frameIndex) * 374761393ULL;
        return h;
    }
};

struct CompactFrame {
    // Either exact float32 (exactData non-empty) or 16-bit lossless-equivalent per-frame scaled.
    std::shared_ptr<const std::vector<float>> exactData;
    std::vector<std::uint16_t> q16Data;
    float qMin = 0.0f;
    float qStep = 1.0f;
    std::uint64_t bytes = 0;
};

std::shared_ptr<const std::vector<float>> unpackCompact(const CompactFrame &cf);
CompactFrame packCompact(const std::shared_ptr<const std::vector<float>> &data, bool storeFloat32);

template <typename Key, typename Hash>
struct ScanResistantFrameCache {
    struct Entry {
        CompactFrame frame;
        typename std::list<Key>::iterator lruIt;
    };

    std::mutex mu;
    QString activeTag;
    std::uint64_t budgetCapBytes = 0;
    std::uint64_t totalBytes = 0;
    std::list<Key> lruOrder;
    std::unordered_map<Key, Entry, Hash> map;

    std::shared_ptr<const std::vector<float>> tryGet(const Key &key, bool requireExactFloat32) {
        std::lock_guard<std::mutex> lk(mu);
        auto it = map.find(key);
        if (it == map.end()) return nullptr;
        if (requireExactFloat32 && !it->second.frame.exactData) return nullptr;
        lruOrder.splice(lruOrder.begin(), lruOrder, it->second.lruIt);
        return unpackCompact(it->second.frame);
    }

    void insert(const Key &key,
                const QString *resetOnTagMismatch,
                const std::shared_ptr<const std::vector<float>> &data,
                bool storeFloat32,
                std::uint64_t streamBudgetBytes,
                int activeWinMin,
                int activeWinMax) {
        const std::uint64_t effBudget = (budgetCapBytes > 0 && streamBudgetBytes > 0)
                                            ? std::min(budgetCapBytes, streamBudgetBytes)
                                            : (budgetCapBytes > 0 ? budgetCapBytes : streamBudgetBytes);
        if (!data || data->empty() || effBudget == 0) return;
        const std::uint64_t approxBytes =
            static_cast<std::uint64_t>(data->size()) * (storeFloat32 ? sizeof(float) : sizeof(std::uint16_t));
        if (approxBytes > effBudget) return;
        {
            std::lock_guard<std::mutex> lk(mu);
            const bool sameTag = (!resetOnTagMismatch || activeTag == *resetOnTagMismatch);
            if (sameTag && totalBytes + approxBytes > effBudget) {
                bool hasEvictable = false;
                for (const auto &k : lruOrder) {
                    if (k.bin != key.bin || k.frameIndex < activeWinMin || k.frameIndex > activeWinMax) {
                        hasEvictable = true;
                        break;
                    }
                }
                if (!hasEvictable) return;
            }
        }
        CompactFrame cf = packCompact(data, storeFloat32);
        if (cf.bytes > effBudget) return;

        std::lock_guard<std::mutex> lk(mu);
        if (resetOnTagMismatch && activeTag != *resetOnTagMismatch) {
            map.clear();
            lruOrder.clear();
            totalBytes = 0;
            activeTag = *resetOnTagMismatch;
        }
        while (totalBytes + cf.bytes > effBudget && !lruOrder.empty()) {
            auto victimIt = lruOrder.end();
            for (auto it = lruOrder.end(); it != lruOrder.begin();) {
                --it;
                if (it->bin != key.bin || it->frameIndex < activeWinMin || it->frameIndex > activeWinMax) {
                    victimIt = it;
                    break;
                }
            }
            if (victimIt == lruOrder.end()) return;
            const Key victim = *victimIt;
            lruOrder.erase(victimIt);
            auto vit = map.find(victim);
            if (vit != map.end()) {
                totalBytes -= vit->second.frame.bytes;
                map.erase(vit);
            }
        }
        auto it = map.find(key);
        if (it != map.end()) {
            totalBytes -= it->second.frame.bytes;
            it->second.frame = std::move(cf);
            totalBytes += it->second.frame.bytes;
            lruOrder.splice(lruOrder.begin(), lruOrder, it->second.lruIt);
        } else {
            lruOrder.push_front(key);
            const std::uint64_t added = cf.bytes;
            map.emplace(key, Entry{std::move(cf), lruOrder.begin()});
            totalBytes += added;
        }
    }

    void clear() {
        std::lock_guard<std::mutex> lk(mu);
        map.clear();
        lruOrder.clear();
        totalBytes = 0;
        activeTag.clear();
    }
};

ScanResistantFrameCache<CacheKey, CacheKeyHash> &globalCache() {
    static ScanResistantFrameCache<CacheKey, CacheKeyHash> s;
    return s;
}

QString makeDecodeTag(const DatasetScanInfo &info, const HelicalGeometryParams &params) {
    return QStringLiteral("%1|%2x%3|%4|%5|%6|%7")
        .arg(static_cast<int>(info.format))
        .arg(params.detCols)
        .arg(params.detRows)
        .arg(params.rawHeaderBytes)
        .arg(static_cast<int>(params.rawPixelType))
        .arg(params.rawBigEndian ? 1 : 0)
        .arg(params.forceRawBinary ? 1 : 0);
}

QString makeDatasetTag(const DatasetScanInfo &info, const HelicalGeometryParams &params) {
    return QStringLiteral("%1|%2|%3").arg(info.directory, info.cacheIdentityToken, makeDecodeTag(info, params));
}

std::uint64_t computeCacheBudgetBytes(const HardwareCaps &caps,
                                      HardwareProfile profile,
                                      std::uint64_t alreadyCachedBytes) {
    const std::uint64_t effectiveFree = caps.freeRamBytes + alreadyCachedBytes;
    double frac = 0.50;
    std::uint64_t minB = 512ULL * 1024 * 1024;
    std::uint64_t maxB = 48ULL * 1024 * 1024 * 1024;
    switch (profile) {
    case HardwareProfile::AutoMaximize:
        frac = 0.75;
        break;
    case HardwareProfile::Balanced:
        frac = 0.45;
        minB = 256ULL * 1024 * 1024;
        maxB = 24ULL * 1024 * 1024 * 1024;
        break;
    case HardwareProfile::SafeLowVram:
        frac = 0.16;
        minB = 128ULL * 1024 * 1024;
        maxB = 4ULL * 1024 * 1024 * 1024;
        break;
    case HardwareProfile::CpuOnly:
        frac = 0.50;
        maxB = 32ULL * 1024 * 1024 * 1024;
        break;
    }
    // Keep at least 3.0 GB free for Windows + CTStudio UI + Qt/CUDA driver headroom
    const std::uint64_t reserve = 3072ULL * 1024 * 1024;
    if (effectiveFree <= reserve) return minB / 2;
    const std::uint64_t safeAvail = effectiveFree - reserve;
    const std::uint64_t target = static_cast<std::uint64_t>(static_cast<double>(effectiveFree) * frac);
    return std::clamp(std::min(target, safeAvail), minB / 2, maxB);
}

std::shared_ptr<const std::vector<float>> unpackCompact(const CompactFrame &cf) {
    if (cf.exactData) return cf.exactData;
    auto out = std::make_shared<std::vector<float>>(cf.q16Data.size());
    float *dst = out->data();
    const std::uint16_t *src = cf.q16Data.data();
    const float mn = cf.qMin;
    const float st = cf.qStep;
    const std::size_t n = cf.q16Data.size();
    for (std::size_t i = 0; i < n; ++i) {
        dst[i] = mn + static_cast<float>(src[i]) * st;
    }
    return out;
}

CompactFrame packCompact(const std::shared_ptr<const std::vector<float>> &data, bool storeFloat32) {
    CompactFrame cf;
    if (storeFloat32) {
        cf.exactData = data;
        cf.bytes = static_cast<std::uint64_t>(data->size()) * sizeof(float);
        return cf;
    }
    const std::size_t n = data->size();
    const float *src = data->data();
    float mn = n > 0 ? src[0] : 0.0f;
    float mx = mn;
    for (std::size_t i = 1; i < n; ++i) {
        const float v = src[i];
        if (v < mn) mn = v;
        if (v > mx) mx = v;
    }
    const float span = mx - mn;
    const float inv = (span > 1e-12f) ? (65535.0f / span) : 0.0f;
    cf.qMin = mn;
    cf.qStep = (span > 1e-12f) ? (span / 65535.0f) : 0.0f;
    cf.q16Data.resize(n);
    std::uint16_t *dst = cf.q16Data.data();
    for (std::size_t i = 0; i < n; ++i) {
        const float s = (src[i] - mn) * inv;
        dst[i] = static_cast<std::uint16_t>(std::clamp(s + 0.5f, 0.0f, 65535.0f));
    }
    cf.bytes = static_cast<std::uint64_t>(n) * sizeof(std::uint16_t);
    return cf;
}

std::shared_ptr<const std::vector<float>> cacheTryGet(const CacheKey &key, bool requireExactFloat32) {
    return globalCache().tryGet(key, requireExactFloat32);
}

void cacheInsert(const CacheKey &key,
                 const std::shared_ptr<const std::vector<float>> &data,
                 bool storeFloat32,
                 std::uint64_t budgetBytes,
                 int activeWinMin,
                 int activeWinMax) {
    globalCache().insert(key, &key.datasetTag, data, storeFloat32, budgetBytes, activeWinMin, activeWinMax);
}

int chooseReaderThreads(const HardwareCaps &caps, HardwareProfile profile) {
    const int cores = std::max(2, caps.logicalCpuCores);
    switch (profile) {
    case HardwareProfile::AutoMaximize: return std::clamp(cores / 2, 2, 8);
    case HardwareProfile::Balanced: return std::clamp(cores / 3, 2, 4);
    case HardwareProfile::SafeLowVram: return 2;
    case HardwareProfile::CpuOnly: return std::clamp(cores / 2, 2, 6);
    }
    return 4;
}

} // namespace

void clearProjectionMemoryCache() {
    globalCache().clear();
}

std::uint64_t projectionMemoryCacheBytes() {
    auto &gc = globalCache();
    std::lock_guard<std::mutex> lk(gc.mu);
    return gc.totalBytes;
}

struct VerifiedProjectionCache::State : ScanResistantFrameCache<VerifiedCacheKey, VerifiedCacheKeyHash> {
    void insertVerified(const VerifiedCacheKey &key,
                        const std::shared_ptr<const std::vector<float>> &data,
                        bool storeFloat32,
                        std::uint64_t streamBudgetBytes,
                        int activeWinMin,
                        int activeWinMax) {
        insert(key, nullptr, data, storeFloat32, streamBudgetBytes, activeWinMin, activeWinMax);
    }
};

VerifiedProjectionCache::VerifiedProjectionCache(std::uint64_t budgetBytes)
    : state_(std::make_unique<State>()) {
    state_->budgetCapBytes = budgetBytes;
}

VerifiedProjectionCache::~VerifiedProjectionCache() = default;

std::uint64_t VerifiedProjectionCache::cachedBytes() const {
    if (!state_) return 0;
    std::lock_guard<std::mutex> lk(state_->mu);
    return state_->totalBytes;
}

std::size_t VerifiedProjectionCache::entryCount() const {
    if (!state_) return 0;
    std::lock_guard<std::mutex> lk(state_->mu);
    return state_->map.size();
}

void VerifiedProjectionCache::clear() {
    if (state_) state_->clear();
}

struct ParallelProjectionStream::Impl {
    struct Slot {
        bool ready = false;
        bool ok = false;
        std::shared_ptr<const std::vector<float>> data;
        QString error;
    };

    DatasetScanInfo info;
    HelicalGeometryParams params;
    QString datasetTag;
    QString decodeTag;
    int bin = 1;
    bool populateCache = true;
    bool requireExactFloat32 = false;
    bool storeFloat32InCache = true;
    int activeWinMin = 0;
    int activeWinMax = 0;
    std::uint64_t cacheBudgetBytes = 0;
    const std::atomic<bool> *cancelFlag = nullptr;
    std::vector<CommittedSliceRecord> expectedFrameRecords;
    std::shared_ptr<VerifiedProjectionCache> verifiedCache;

    std::size_t windowSize = 16;
    std::mutex mu;
    std::condition_variable cvProd;
    std::condition_variable cvCons;
    std::vector<Slot> ring;
    std::size_t nextDispatch = 0;
    std::size_t consumedCount = 0;
    int activeWorkers = 0;
    bool stop = false;
    ParallelProjectionStreamTestHooks testHooks;
    std::vector<std::thread> workers;
};

ParallelProjectionStream::ParallelProjectionStream(const DatasetScanInfo &info,
                                                   const HelicalGeometryParams &params,
                                                   std::vector<int> viewIndices,
                                                   int binFactor,
                                                   HardwareProfile profile,
                                                   bool populateCache,
                                                   const std::atomic<bool> *cancelFlag,
                                                   bool forceExactFloat32Cache,
                                                   std::uint64_t budgetCapOverrideBytes,
                                                   int readerThreadsOverride,
                                                   int prefetchWindowOverride,
                                                   const std::vector<CommittedSliceRecord> *expectedFrameRecords,
                                                   std::shared_ptr<VerifiedProjectionCache> verifiedCache)
    : impl_(std::make_unique<Impl>()), viewIndices_(std::move(viewIndices)) {
    const HardwareCaps caps = probeHardwareCaps();
    readerThreads_ = (readerThreadsOverride > 0)
                         ? std::clamp(readerThreadsOverride, 1, 16)
                         : chooseReaderThreads(caps, profile);
    const std::uint64_t alreadyUsed = verifiedCache ? verifiedCache->cachedBytes() : projectionMemoryCacheBytes();
    std::uint64_t budget = computeCacheBudgetBytes(caps, profile, alreadyUsed);
    if (budgetCapOverrideBytes > 0) {
        budget = std::min(budget, budgetCapOverrideBytes);
    }

    impl_->info = info;
    impl_->params = params;
    impl_->decodeTag = makeDecodeTag(info, params);
    impl_->datasetTag = makeDatasetTag(info, params);
    impl_->bin = std::max(1, binFactor);
    impl_->populateCache = populateCache && (budget > 0);
    impl_->requireExactFloat32 = forceExactFloat32Cache;
    impl_->cacheBudgetBytes = budget;
    impl_->cancelFlag = cancelFlag;
    impl_->verifiedCache = std::move(verifiedCache);
    if (expectedFrameRecords) impl_->expectedFrameRecords = *expectedFrameRecords;
    if (!viewIndices_.empty()) {
        const auto [mnIt, mxIt] = std::minmax_element(viewIndices_.begin(), viewIndices_.end());
        impl_->activeWinMin = *mnIt;
        impl_->activeWinMax = *mxIt;
    }

    const std::uint64_t outPix =
        static_cast<std::uint64_t>(params.detRows / impl_->bin) *
        static_cast<std::uint64_t>(params.detCols / impl_->bin);
    const std::uint64_t fullRunFloatBytes = outPix * sizeof(float) * viewIndices_.size();
    // Exact float32 when forced (production batch export), when binned, or when full window fits in RAM;
    // otherwise compact 16-bit lossless-equivalent per-frame scaled storage for interactive preview.
    impl_->storeFloat32InCache = forceExactFloat32Cache || (impl_->bin > 1) || (fullRunFloatBytes <= budget);

    std::size_t desiredWin = 0;
    if (prefetchWindowOverride > 0) {
        desiredWin = static_cast<std::size_t>(std::max(1, prefetchWindowOverride));
    } else {
        desiredWin = static_cast<std::size_t>(std::clamp(readerThreads_ * 4, 8, 36));
        const std::uint64_t oneFrameBytes = std::max<std::uint64_t>(1, outPix * sizeof(float));
        if (caps.freeRamBytes > 0) {
            const std::size_t ramMaxWin = static_cast<std::size_t>(
                std::max<std::uint64_t>(2ULL, (caps.freeRamBytes / 8ULL) / oneFrameBytes));
            desiredWin = std::min(desiredWin, ramMaxWin);
        }
    }
    impl_->windowSize = std::max<std::size_t>(1, std::min(desiredWin, std::max<std::size_t>(1, viewIndices_.size())));
    windowSize_ = impl_->windowSize;
    // Never spawn more reader workers than window slots so in-flight frame allocations strictly obey windowSize
    readerThreads_ = std::max(1, std::min<int>(readerThreads_, static_cast<int>(impl_->windowSize)));
    impl_->ring.resize(impl_->windowSize);
    impl_->testHooks = snapshotParallelProjectionStreamTestHooksForTest();

    auto workerFn = [this]() {
        // Unified exit notification: whenever a reader worker exits (due to cancelFlag, stop,
        // completion, or unexpected exception), decrement activeWorkers under mu and wake any
        // consumer already parked in cvCons.wait so cancelFlag flips can never deadlock next().
        struct WorkerExitGuard {
            Impl *impl = nullptr;
            ~WorkerExitGuard() {
                if (!impl) return;
                {
                    std::lock_guard<std::mutex> lk(impl->mu);
                    if (impl->activeWorkers > 0) --impl->activeWorkers;
                }
                impl->cvCons.notify_all();
            }
        } exitGuard{impl_.get()};

        std::vector<float> fullScratch;
        while (true) {
            std::size_t seq = 0;
            {
                std::unique_lock<std::mutex> lk(impl_->mu);
                while (true) {
                    impl_->cvProd.wait(lk, [&]() {
                        return impl_->stop ||
                               (impl_->cancelFlag && impl_->cancelFlag->load()) ||
                               (impl_->nextDispatch < viewIndices_.size() &&
                                (impl_->nextDispatch - impl_->consumedCount) < impl_->windowSize);
                    });
                    if (impl_->testHooks.onWorkerBeforeDispatchCheck &&
                        !impl_->stop && impl_->nextDispatch < viewIndices_.size()) {
                        const std::size_t pendingNext = impl_->nextDispatch;
                        lk.unlock();
                        impl_->testHooks.onWorkerBeforeDispatchCheck(pendingNext);
                        lk.lock();
                    }
                    if (impl_->stop || (impl_->cancelFlag && impl_->cancelFlag->load()) ||
                        impl_->nextDispatch >= viewIndices_.size()) {
                        return;
                    }
                    if ((impl_->nextDispatch - impl_->consumedCount) < impl_->windowSize) {
                        seq = impl_->nextDispatch++;
                        break;
                    }
                }
            }

            const int frameIdx = viewIndices_[seq];
            const bool verifyInputs = !impl_->expectedFrameRecords.empty();
            std::shared_ptr<const std::vector<float>> frame;
            bool ok = true;
            QString err;

            try {
                const CommittedSliceRecord *expRec = nullptr;
                VerifiedCacheKey verifiedKey;
                bool canUseVerifiedCache = false;
                if (verifyInputs) {
                    // Fail-closed isolation: streams with expectedFrameRecords NEVER read from or write
                    // to the interactive preview cache; they only reuse the job's VerifiedProjectionCache
                    // after matching exact content digest, size, path, decode parameters, linear mapping, and precision.
                    if (frameIdx < 0 || static_cast<std::size_t>(frameIdx) >= impl_->expectedFrameRecords.size()) {
                        ok = false;
                        err = QStringLiteral("Missing expected input digest for frame %1").arg(frameIdx);
                    } else {
                        expRec = &impl_->expectedFrameRecords[static_cast<std::size_t>(frameIdx)];
                        if (impl_->verifiedCache && impl_->verifiedCache->state_ && impl_->populateCache &&
                            !expRec->sha256.isEmpty() && expRec->byteSize > 0) {
                            verifiedKey = VerifiedCacheKey{
                                impl_->decodeTag, framePathFor(impl_->info, frameIdx),
                                expRec->sha256, expRec->byteSize,
                                makeMappingIdentity(impl_->info, frameIdx), impl_->bin, frameIdx};
                            canUseVerifiedCache = true;
                            frame = impl_->verifiedCache->state_->tryGet(verifiedKey, impl_->requireExactFloat32);
                        }
                    }
                } else {
                    const CacheKey previewKey{impl_->datasetTag, framePathFor(impl_->info, frameIdx),
                                              makeMappingIdentity(impl_->info, frameIdx), impl_->bin, frameIdx};
                    frame = cacheTryGet(previewKey, impl_->requireExactFloat32);
                }

                if (frame) {
                    cacheHits_.fetch_add(1, std::memory_order_relaxed);
                } else if (ok) {
                    auto loaded = std::make_shared<std::vector<float>>();
                    if (impl_->bin == 1) {
                        ok = loadProjectionFloat32(impl_->info, impl_->params, frameIdx, loaded.get(), &err, expRec);
                    } else {
                        ok = loadProjectionFloat32(impl_->info, impl_->params, frameIdx, &fullScratch, &err, expRec);
                        if (ok) {
                            bin2DProjection(fullScratch.data(), impl_->params.detRows, impl_->params.detCols,
                                            impl_->bin, loaded.get());
                        }
                    }
                    if (ok) {
                        frame = loaded;
                        if (verifyInputs) {
                            if (canUseVerifiedCache) {
                                impl_->verifiedCache->state_->insertVerified(
                                    verifiedKey, frame, impl_->storeFloat32InCache, impl_->cacheBudgetBytes,
                                    impl_->activeWinMin, impl_->activeWinMax);
                            }
                        } else if (impl_->populateCache) {
                            const CacheKey previewKey{impl_->datasetTag, framePathFor(impl_->info, frameIdx),
                                                      makeMappingIdentity(impl_->info, frameIdx), impl_->bin, frameIdx};
                            cacheInsert(previewKey, frame, impl_->storeFloat32InCache, impl_->cacheBudgetBytes,
                                        impl_->activeWinMin, impl_->activeWinMax);
                        }
                    }
                }
            } catch (const std::exception &e) {
                ok = false;
                frame.reset();
                err = QString::fromUtf8(e.what());
            } catch (...) {
                ok = false;
                frame.reset();
                err = QStringLiteral("Unknown projection reader error");
            }

            {
                std::lock_guard<std::mutex> lk(impl_->mu);
                auto &slot = impl_->ring[seq % impl_->windowSize];
                slot.data = std::move(frame);
                slot.ok = ok;
                slot.error = std::move(err);
                slot.ready = true;
            }
            impl_->cvCons.notify_all();
        }
    };

    const int nWorkers = viewIndices_.empty()
                             ? 0
                             : std::min<int>(readerThreads_, static_cast<int>(viewIndices_.size()));
    impl_->activeWorkers = nWorkers;
    impl_->workers.reserve(static_cast<std::size_t>(nWorkers));
    for (int t = 0; t < nWorkers; ++t) {
        impl_->workers.emplace_back(workerFn);
    }
}

ParallelProjectionStream::~ParallelProjectionStream() {
    if (!impl_) return;
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->stop = true;
    }
    impl_->cvProd.notify_all();
    impl_->cvCons.notify_all();
    for (auto &th : impl_->workers) {
        if (th.joinable()) th.join();
    }
}

bool ParallelProjectionStream::next(std::size_t seqIdx,
                                    std::shared_ptr<const std::vector<float>> *outFrame,
                                    QString *error,
                                    bool *outCanceled) {
    if (outCanceled) *outCanceled = false;
    if (seqIdx >= viewIndices_.size()) return false;
    std::unique_lock<std::mutex> lk(impl_->mu);
    auto &slot = impl_->ring[seqIdx % impl_->windowSize];
    bool waitHookFired = false;
    impl_->cvCons.wait(lk, [&]() {
        if (slot.ready || impl_->stop || impl_->activeWorkers == 0 ||
            (impl_->cancelFlag && impl_->cancelFlag->load())) {
            return true;
        }
        if (!waitHookFired && impl_->testHooks.onConsumerWaiting) {
            waitHookFired = true;
            impl_->testHooks.onConsumerWaiting(seqIdx);
        }
        return false;
    });
    if (!slot.ready) {
        const bool canceled = (impl_->cancelFlag && impl_->cancelFlag->load());
        if (outCanceled) *outCanceled = canceled;
        if (error) {
            *error = canceled ? QStringLiteral("Canceled")
                              : QStringLiteral("Projection stream stopped unexpectedly");
        }
        return false;
    }
    const bool ok = slot.ok;
    if (ok) {
        *outFrame = std::move(slot.data);
    } else if (error) {
        *error = slot.error;
    }
    slot.ready = false;
    slot.data.reset();
    slot.error.clear();
    impl_->consumedCount = seqIdx + 1;
    lk.unlock();
    impl_->cvProd.notify_all();
    return ok;
}

namespace {
std::mutex &helicalStreamHookMutex() {
    static std::mutex m;
    return m;
}
HelicalSlabStreamHook &helicalStreamHookStorage() {
    static HelicalSlabStreamHook fn;
    return fn;
}
} // namespace

void setHelicalSlabStreamHookForTest(HelicalSlabStreamHook hook) {
    std::lock_guard<std::mutex> lk(helicalStreamHookMutex());
    helicalStreamHookStorage() = std::move(hook);
}

HelicalSlabStreamHook snapshotHelicalSlabStreamHookForTest() {
    std::lock_guard<std::mutex> lk(helicalStreamHookMutex());
    return helicalStreamHookStorage();
}

namespace {
std::mutex &streamTestHooksMutex() {
    static std::mutex m;
    return m;
}
ParallelProjectionStreamTestHooks &streamTestHooksStorage() {
    static ParallelProjectionStreamTestHooks hooks;
    return hooks;
}
} // namespace

void setParallelProjectionStreamTestHooksForTest(ParallelProjectionStreamTestHooks hooks) {
    std::lock_guard<std::mutex> lk(streamTestHooksMutex());
    streamTestHooksStorage() = std::move(hooks);
}

ParallelProjectionStreamTestHooks snapshotParallelProjectionStreamTestHooksForTest() {
    std::lock_guard<std::mutex> lk(streamTestHooksMutex());
    return streamTestHooksStorage();
}

} // namespace ct::helical
