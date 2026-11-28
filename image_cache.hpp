#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(__linux__)
#include <unistd.h>
#endif

// ---------------------------------------------------------
// Core Types
// ---------------------------------------------------------

enum class ImageStatus {
    Neutral,
    Good,
    Bad
};

enum class LoadState {
    Unloaded,
    Loading,
    Loaded,
    Failed
};

struct RawImage {
    std::string filename;
    std::string fullPath;
    int width = 0;
    int height = 0;
    int channels = 0;
    unsigned char* data = nullptr;
    uint64_t byteSize = 0;
    LoadState state = LoadState::Unloaded;
    ImageStatus status = ImageStatus::Neutral;
    int rotationSteps = 0; // 0, 1, 2, 3 (90-degree clockwise increments)
    bool inUse = false;    // Pinned by UI thread during upload or rotation
};

struct DecodedImage {
    unsigned char* data = nullptr;
    int width = 0;
    int height = 0;
    int channels = 0;
};

struct ImageView {
    const unsigned char* data = nullptr;
    int width = 0;
    int height = 0;
    uint64_t byteSize = 0;
    int rotationSteps = 0;
};

struct CacheStats {
    size_t loadedCount = 0;
    size_t loadingCount = 0;
    size_t failedCount = 0;
    size_t totalCount = 0;
    uint64_t usedBytes = 0;
    uint64_t budgetBytes = 0;
    uint64_t effectiveBudgetBytes = 0;
    uint64_t revision = 0;
};

struct SystemMemoryInfo {
    uint64_t totalBytes = 0;
    uint64_t availableBytes = 0;
};

// ---------------------------------------------------------
// System RAM Detection & Budget Helpers
// ---------------------------------------------------------

inline SystemMemoryInfo querySystemMemory() {
    SystemMemoryInfo info{};

#if defined(__linux__)
    std::ifstream meminfo("/proc/meminfo");
    if (meminfo.is_open()) {
        std::string line;
        uint64_t memFree = 0;
        uint64_t buffers = 0;
        uint64_t cached = 0;
        bool hasAvailable = false;

        while (std::getline(meminfo, line)) {
            std::istringstream iss(line);
            std::string key;
            uint64_t valueKb = 0;
            if (!(iss >> key >> valueKb)) continue;

            if (key == "MemTotal:") {
                info.totalBytes = valueKb * 1024ULL;
            } else if (key == "MemAvailable:") {
                info.availableBytes = valueKb * 1024ULL;
                hasAvailable = true;
            } else if (key == "MemFree:") {
                memFree = valueKb * 1024ULL;
            } else if (key == "Buffers:") {
                buffers = valueKb * 1024ULL;
            } else if (key == "Cached:") {
                cached = valueKb * 1024ULL;
            }
        }

        if (!hasAvailable) {
            info.availableBytes = memFree + buffers + cached;
        }
    }

    if (info.totalBytes == 0) {
        long pages = sysconf(_SC_PHYS_PAGES);
        long pageSize = sysconf(_SC_PAGE_SIZE);
        if (pages > 0 && pageSize > 0) {
            info.totalBytes = static_cast<uint64_t>(pages) * static_cast<uint64_t>(pageSize);
        }
    }
    if (info.availableBytes == 0 && info.totalBytes > 0) {
        info.availableBytes = info.totalBytes / 2;
    }
#endif

    // Conservative fallback if OS query failed
    if (info.totalBytes == 0) {
        info.totalBytes = 4ULL * 1024 * 1024 * 1024;
        info.availableBytes = 2ULL * 1024 * 1024 * 1024;
    }

    return info;
}

inline uint64_t computeDefaultMemoryBudget(const SystemMemoryInfo& mem) {
    constexpr uint64_t kMiB = 1024ULL * 1024ULL;
    constexpr uint64_t kGiB = 1024ULL * kMiB;

    if (mem.availableBytes == 0) {
        return 256ULL * kMiB;
    }

    // Reserve at least 2 GiB or 10% of total RAM as headroom, and never use more than 80% of available RAM.
    uint64_t headroom = std::max<uint64_t>(2ULL * kGiB, mem.totalBytes / 10ULL);
    uint64_t byHeadroom = (mem.availableBytes > headroom)
                              ? (mem.availableBytes - headroom)
                              : (mem.availableBytes / 2ULL);
    uint64_t byFraction = (mem.availableBytes * 80ULL) / 100ULL;

    uint64_t budget = std::min(byHeadroom, byFraction);
    return std::max<uint64_t>(budget, 64ULL * kMiB);
}

// ---------------------------------------------------------
// Pixel Rotation Helpers (RGBA, 4 bytes per pixel)
// ---------------------------------------------------------

inline unsigned char* rotateImageClockwise(const unsigned char* inData, int width, int height) {
    if (!inData || width <= 0 || height <= 0) return nullptr;

    int newWidth = height;
    int newHeight = width;
    constexpr int bytesPerPixel = 4;

    size_t totalBytes = static_cast<size_t>(newWidth) * static_cast<size_t>(newHeight) * bytesPerPixel;
    unsigned char* outData = static_cast<unsigned char*>(std::malloc(totalBytes));
    if (!outData) return nullptr;

    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            size_t inIdx = (static_cast<size_t>(y) * width + x) * bytesPerPixel;
            int newX = y;
            int newY = (width - 1) - x;
            size_t outIdx = (static_cast<size_t>(newY) * newWidth + newX) * bytesPerPixel;

            outData[outIdx + 0] = inData[inIdx + 0];
            outData[outIdx + 1] = inData[inIdx + 1];
            outData[outIdx + 2] = inData[inIdx + 2];
            outData[outIdx + 3] = inData[inIdx + 3];
        }
    }
    return outData;
}

inline unsigned char* rotateImageCounterClockwise(const unsigned char* inData, int width, int height) {
    if (!inData || width <= 0 || height <= 0) return nullptr;

    int newWidth = height;
    int newHeight = width;
    constexpr int bytesPerPixel = 4;

    size_t totalBytes = static_cast<size_t>(newWidth) * static_cast<size_t>(newHeight) * bytesPerPixel;
    unsigned char* outData = static_cast<unsigned char*>(std::malloc(totalBytes));
    if (!outData) return nullptr;

    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            size_t inIdx = (static_cast<size_t>(y) * width + x) * bytesPerPixel;
            int newX = (height - 1) - y;
            int newY = x;
            size_t outIdx = (static_cast<size_t>(newY) * newWidth + newX) * bytesPerPixel;

            outData[outIdx + 0] = inData[inIdx + 0];
            outData[outIdx + 1] = inData[inIdx + 1];
            outData[outIdx + 2] = inData[inIdx + 2];
            outData[outIdx + 3] = inData[inIdx + 3];
        }
    }
    return outData;
}

inline unsigned char* rotateImage180(const unsigned char* inData, int width, int height) {
    if (!inData || width <= 0 || height <= 0) return nullptr;

    constexpr int bytesPerPixel = 4;
    size_t totalPixels = static_cast<size_t>(width) * static_cast<size_t>(height);
    unsigned char* outData = static_cast<unsigned char*>(std::malloc(totalPixels * bytesPerPixel));
    if (!outData) return nullptr;

    for (size_t i = 0; i < totalPixels; ++i) {
        size_t inIdx = i * bytesPerPixel;
        size_t outIdx = (totalPixels - 1 - i) * bytesPerPixel;
        outData[outIdx + 0] = inData[inIdx + 0];
        outData[outIdx + 1] = inData[inIdx + 1];
        outData[outIdx + 2] = inData[inIdx + 2];
        outData[outIdx + 3] = inData[inIdx + 3];
    }
    return outData;
}

inline bool applyRotationStepsInPlace(
    unsigned char*& data,
    int& width,
    int& height,
    int steps,
    const std::function<void(void*)>& freeFn
) {
    int normSteps = ((steps % 4) + 4) % 4;
    if (normSteps == 0 || !data) return true;

    unsigned char* rotated = nullptr;
    if (normSteps == 1) {
        rotated = rotateImageClockwise(data, width, height);
        if (rotated) std::swap(width, height);
    } else if (normSteps == 2) {
        rotated = rotateImage180(data, width, height);
    } else if (normSteps == 3) {
        rotated = rotateImageCounterClockwise(data, width, height);
        if (rotated) std::swap(width, height);
    }

    if (!rotated) return false;

    freeFn(data);
    data = rotated;
    return true;
}

// ---------------------------------------------------------
// Dynamic RAM-Bounded Image Cache Manager
// ---------------------------------------------------------

class ImageCacheManager {
public:
    using LoaderFn = std::function<DecodedImage(const std::string&)>;
    using FreeFn = std::function<void(void*)>;
    using MemoryQueryFn = std::function<SystemMemoryInfo()>;

    ImageCacheManager(
        std::vector<RawImage>& images,
        uint64_t memoryBudgetBytes,
        LoaderFn loaderFn,
        FreeFn freeFn = [](void* p) { std::free(p); },
        bool dynamicRamCheck = true,
        unsigned int workerCount = 0,
        MemoryQueryFn memQueryFn = querySystemMemory
    )
        : images_(images),
          memoryBudgetBytes_(memoryBudgetBytes),
          effectiveBudgetBytes_(memoryBudgetBytes),
          loaderFn_(std::move(loaderFn)),
          freeFn_(std::move(freeFn)),
          dynamicRamCheck_(dynamicRamCheck),
          memQueryFn_(std::move(memQueryFn)),
          lastMemCheck_(std::chrono::steady_clock::now() - std::chrono::seconds(10)) {
        if (workerCount == 0) {
            unsigned int hw = std::thread::hardware_concurrency();
            if (hw <= 2) {
                workerCount_ = 1;
            } else {
                workerCount_ = std::min(8u, hw - 1);
            }
        } else {
            workerCount_ = workerCount;
        }
    }

    ~ImageCacheManager() {
        stop();
    }

    ImageCacheManager(const ImageCacheManager&) = delete;
    ImageCacheManager& operator=(const ImageCacheManager&) = delete;

    void start() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (running_) return;
        stop_ = false;
        running_ = true;

        workers_.reserve(workerCount_);
        for (unsigned int i = 0; i < workerCount_; ++i) {
            workers_.emplace_back(&ImageCacheManager::workerLoop, this);
        }
    }

    void stop() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!running_) return;
            stop_ = true;
        }
        cv_.notify_all();

        for (auto& t : workers_) {
            if (t.joinable()) t.join();
        }
        workers_.clear();

        std::lock_guard<std::mutex> lock(mutex_);
        running_ = false;
    }

    void freeAllImages() {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& img : images_) {
            if (img.data) {
                freeFn_(img.data);
                img.data = nullptr;
            }
            img.byteSize = 0;
            img.state = LoadState::Unloaded;
            img.inUse = false;
        }
        usedBytes_ = 0;
        loadedCount_ = 0;
        failedCount_ = 0;
        revision_++;
    }

    void setCurrentIndex(size_t newIndex) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (images_.empty()) return;
        newIndex %= images_.size();
        if (newIndex == currentIndex_) return;

        size_t n = images_.size();
        size_t fwd = (newIndex + n - currentIndex_) % n;
        size_t bwd = (currentIndex_ + n - newIndex) % n;
        if (fwd < bwd) {
            direction_ = 1;
        } else if (bwd < fwd) {
            direction_ = -1;
        }

        currentIndex_ = newIndex;
        cv_.notify_all();
    }

    // Pins the image for reading (e.g., GPU texture upload).
    // Must be paired with releaseImage(idx) if this returns true.
    bool acquireImage(size_t idx, ImageView& out) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (idx >= images_.size()) return false;
        RawImage& img = images_[idx];
        if (img.state != LoadState::Loaded || !img.data) return false;

        img.inUse = true;
        out.data = img.data;
        out.width = img.width;
        out.height = img.height;
        out.byteSize = img.byteSize;
        out.rotationSteps = img.rotationSteps;
        return true;
    }

    void releaseImage(size_t idx) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (idx < images_.size()) {
                images_[idx].inUse = false;
            }
        }
        cv_.notify_all();
    }

    // Rotates an image by deltaSteps (+1 = 90 deg CW, -1 = 90 deg CCW).
    // If the image is already loaded, rotates its pixel buffer immediately (outside the lock).
    // If unloaded/loading, records the rotation so it is applied automatically when decoded.
    bool rotateImage(size_t idx, int deltaSteps) {
        unsigned char* dataToRotate = nullptr;
        int w = 0;
        int h = 0;

        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (idx >= images_.size()) return false;
            RawImage& img = images_[idx];
            img.rotationSteps = ((img.rotationSteps + deltaSteps) % 4 + 4) % 4;

            if (img.state != LoadState::Loaded || !img.data || img.inUse) {
                return false;
            }

            img.inUse = true;
            dataToRotate = img.data;
            w = img.width;
            h = img.height;
        }

        int normDelta = ((deltaSteps % 4) + 4) % 4;
        unsigned char* newData = dataToRotate;
        int newW = w;
        int newH = h;
        bool ok = false;

        if (normDelta == 1) {
            newData = rotateImageClockwise(dataToRotate, w, h);
            if (newData) {
                newW = h;
                newH = w;
                ok = true;
            }
        } else if (normDelta == 2) {
            newData = rotateImage180(dataToRotate, w, h);
            ok = (newData != nullptr);
        } else if (normDelta == 3) {
            newData = rotateImageCounterClockwise(dataToRotate, w, h);
            if (newData) {
                newW = h;
                newH = w;
                ok = true;
            }
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);
            RawImage& img = images_[idx];
            if (ok) {
                freeFn_(img.data);
                img.data = newData;
                img.width = newW;
                img.height = newH;
                revision_++;
            }
            img.inUse = false;
        }
        cv_.notify_all();
        return ok;
    }

    LoadState getImageState(size_t idx) const {
        std::lock_guard<std::mutex> lock(mutex_);
        if (idx >= images_.size()) return LoadState::Failed;
        return images_[idx].state;
    }

    CacheStats getStats() const {
        std::lock_guard<std::mutex> lock(mutex_);
        CacheStats s{};
        s.loadedCount = loadedCount_;
        s.loadingCount = loadingCount_;
        s.failedCount = failedCount_;
        s.totalCount = images_.size();
        s.usedBytes = usedBytes_;
        s.budgetBytes = memoryBudgetBytes_;
        s.effectiveBudgetBytes = effectiveBudgetBytes_;
        s.revision = revision_;
        return s;
    }

    // Allows the main loop to trigger a periodic dynamic RAM check even when workers are idle.
    void checkMemoryPressure() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (updateDynamicBudgetLocked()) {
            evictToBudgetLocked();
            cv_.notify_all();
        }
    }

    // Exposed for testing/inspection: lower score means higher priority.
    size_t priorityScoreLocked(size_t idx) const {
        size_t n = images_.size();
        if (n == 0) return 0;
        size_t fwd = (idx + n - currentIndex_) % n;
        size_t bwd = (currentIndex_ + n - idx) % n;
        if (direction_ >= 0) {
            return std::min(fwd * 2, bwd * 3 + 1);
        }
        return std::min(bwd * 2, fwd * 3 + 1);
    }

private:
    static constexpr uint64_t kDefaultEstimatedImageBytes = 16ULL * 1024 * 1024; // 16 MiB

    uint64_t getEstimatedImageBytesLocked() const {
        if (totalDecodedCount_ == 0) {
            uint64_t capped = std::max<uint64_t>(effectiveBudgetBytes_ / 4ULL, 1024ULL);
            return std::min(kDefaultEstimatedImageBytes, capped);
        }
        uint64_t avg = totalDecodedBytes_ / totalDecodedCount_;
        return std::max<uint64_t>(avg, 1024ULL);
    }

    // Returns true if effectiveBudgetBytes_ changed.
    bool updateDynamicBudgetLocked() {
        if (!dynamicRamCheck_) return false;

        auto now = std::chrono::steady_clock::now();
        if (now - lastMemCheck_ < std::chrono::milliseconds(250)) {
            return false;
        }
        lastMemCheck_ = now;

        SystemMemoryInfo mem = memQueryFn_();
        constexpr uint64_t kGiB = 1024ULL * 1024ULL * 1024ULL;
        uint64_t safetyFloor = std::max<uint64_t>(kGiB, mem.totalBytes / 12ULL);

        uint64_t oldEffective = effectiveBudgetBytes_;
        if (mem.availableBytes < safetyFloor) {
            // System is under memory pressure from other processes: shed cache memory.
            uint64_t deficit = safetyFloor - mem.availableBytes;
            effectiveBudgetBytes_ = (usedBytes_ > deficit) ? (usedBytes_ - deficit) : 0;
        } else if (mem.availableBytes > safetyFloor + (safetyFloor / 2ULL) &&
                   effectiveBudgetBytes_ < memoryBudgetBytes_) {
            // Pressure eased: allow budget to recover toward configured ceiling.
            uint64_t surplus = mem.availableBytes - safetyFloor;
            effectiveBudgetBytes_ = std::min<uint64_t>(memoryBudgetBytes_, usedBytes_ + surplus / 2ULL);
        }

        return effectiveBudgetBytes_ != oldEffective;
    }

    void evictImageLocked(size_t idx) {
        RawImage& img = images_[idx];
        if (img.state != LoadState::Loaded) return;

        if (img.data) {
            freeFn_(img.data);
            img.data = nullptr;
        }
        if (usedBytes_ >= img.byteSize) {
            usedBytes_ -= img.byteSize;
        } else {
            usedBytes_ = 0;
        }
        img.byteSize = 0;
        img.state = LoadState::Unloaded;
        if (loadedCount_ > 0) loadedCount_--;
        revision_++;
    }

    void evictToBudgetLocked() {
        if (usedBytes_ <= effectiveBudgetBytes_) return;

        std::vector<std::pair<size_t, size_t>> candidates; // (score, idx)
        for (size_t i = 0; i < images_.size(); ++i) {
            if (i == currentIndex_) continue;
            const RawImage& img = images_[i];
            if (img.state == LoadState::Loaded && !img.inUse) {
                candidates.emplace_back(priorityScoreLocked(i), i);
            }
        }

        // Evict farthest (highest score) first
        std::sort(candidates.begin(), candidates.end(),
                  [](const auto& a, const auto& b) { return a.first > b.first; });

        for (const auto& [score, idx] : candidates) {
            if (usedBytes_ <= effectiveBudgetBytes_) break;
            evictImageLocked(idx);
        }
    }

    bool pickNextJobLocked(size_t& outIdx, uint64_t& outEstimatedBytes, int& outRotationSteps) {
        updateDynamicBudgetLocked();
        evictToBudgetLocked();

        size_t n = images_.size();
        if (n == 0) return false;

        // Find highest-priority (lowest score) Unloaded image
        size_t bestIdx = n;
        size_t bestScore = SIZE_MAX;
        for (size_t i = 0; i < n; ++i) {
            if (images_[i].state == LoadState::Unloaded) {
                size_t sc = priorityScoreLocked(i);
                if (sc < bestScore) {
                    bestScore = sc;
                    bestIdx = i;
                    if (sc == 0) break; // Current image is always top priority
                }
            }
        }

        if (bestIdx == n) return false; // Nothing left to load

        uint64_t estBytes = getEstimatedImageBytesLocked();
        uint64_t budget = effectiveBudgetBytes_;

        if (bestIdx == currentIndex_) {
            // Always allow loading the current image; evict lower-priority images to make room if needed.
            if (usedBytes_ + reservedBytes_ + estBytes > budget) {
                std::vector<std::pair<size_t, size_t>> evictable;
                for (size_t i = 0; i < n; ++i) {
                    if (i == currentIndex_) continue;
                    if (images_[i].state == LoadState::Loaded && !images_[i].inUse) {
                        evictable.emplace_back(priorityScoreLocked(i), i);
                    }
                }
                std::sort(evictable.begin(), evictable.end(),
                          [](const auto& a, const auto& b) { return a.first > b.first; });

                for (const auto& [sc, idx] : evictable) {
                    if (usedBytes_ + reservedBytes_ + estBytes <= budget) break;
                    evictImageLocked(idx);
                }
            }
        } else {
            // Non-current image: only load if it fits in budget (possibly by evicting strictly lower-priority images).
            if (usedBytes_ + reservedBytes_ + estBytes > budget) {
                std::vector<std::pair<size_t, size_t>> evictable;
                for (size_t i = 0; i < n; ++i) {
                    if (i == currentIndex_) continue;
                    if (images_[i].state == LoadState::Loaded && !images_[i].inUse) {
                        size_t sc = priorityScoreLocked(i);
                        if (sc > bestScore) {
                            evictable.emplace_back(sc, i);
                        }
                    }
                }
                std::sort(evictable.begin(), evictable.end(),
                          [](const auto& a, const auto& b) { return a.first > b.first; });

                // Lookahead: verify that evicting these lower-priority images actually frees enough room
                uint64_t projectedUsed = usedBytes_;
                size_t toEvictCount = 0;
                for (const auto& [sc, idx] : evictable) {
                    if (projectedUsed + reservedBytes_ + estBytes <= budget) break;
                    projectedUsed = (projectedUsed >= images_[idx].byteSize)
                                        ? (projectedUsed - images_[idx].byteSize)
                                        : 0;
                    toEvictCount++;
                }

                if (projectedUsed + reservedBytes_ + estBytes > budget) {
                    // Cannot fit without evicting equal-or-higher priority images; wait.
                    return false;
                }

                for (size_t k = 0; k < toEvictCount; ++k) {
                    evictImageLocked(evictable[k].second);
                }
            }
        }

        // Claim the job
        images_[bestIdx].state = LoadState::Loading;
        loadingCount_++;
        reservedBytes_ += estBytes;
        outIdx = bestIdx;
        outEstimatedBytes = estBytes;
        outRotationSteps = images_[bestIdx].rotationSteps;
        return true;
    }

    void workerLoop() {
        while (true) {
            size_t jobIdx = 0;
            uint64_t estBytes = 0;
            int appliedRot = 0;
            std::string path;

            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [this, &jobIdx, &estBytes, &appliedRot]() {
                    if (stop_) return true;
                    return pickNextJobLocked(jobIdx, estBytes, appliedRot);
                });

                if (stop_) return;
                path = images_[jobIdx].fullPath;
            }

            // Decode outside the lock so UI & other workers stay fast
            DecodedImage decoded = loaderFn_(path);
            if (decoded.data && appliedRot != 0) {
                applyRotationStepsInPlace(decoded.data, decoded.width, decoded.height, appliedRot, freeFn_);
            }

            // Commit result under lock
            {
                std::unique_lock<std::mutex> lock(mutex_);

                // If user rotated the image while it was decoding, apply the remaining delta outside the lock
                while (!stop_ && decoded.data && images_[jobIdx].rotationSteps != appliedRot) {
                    int targetRot = images_[jobIdx].rotationSteps;
                    int delta = ((targetRot - appliedRot) % 4 + 4) % 4;
                    lock.unlock();
                    applyRotationStepsInPlace(decoded.data, decoded.width, decoded.height, delta, freeFn_);
                    appliedRot = targetRot;
                    lock.lock();
                }

                if (loadingCount_ > 0) loadingCount_--;
                if (reservedBytes_ >= estBytes) {
                    reservedBytes_ -= estBytes;
                } else {
                    reservedBytes_ = 0;
                }

                if (stop_) {
                    if (decoded.data) freeFn_(decoded.data);
                    return;
                }

                RawImage& img = images_[jobIdx];
                if (decoded.data && decoded.width > 0 && decoded.height > 0) {
                    uint64_t actualBytes =
                        static_cast<uint64_t>(decoded.width) * static_cast<uint64_t>(decoded.height) * 4ULL;
                    img.data = decoded.data;
                    img.width = decoded.width;
                    img.height = decoded.height;
                    img.channels = decoded.channels;
                    img.byteSize = actualBytes;
                    img.state = LoadState::Loaded;

                    usedBytes_ += actualBytes;
                    loadedCount_++;
                    totalDecodedBytes_ += actualBytes;
                    totalDecodedCount_++;
                    revision_++;

                    // Enforce budget in case actual size exceeded estimate or currentIndex moved
                    evictToBudgetLocked();
                } else {
                    if (decoded.data) freeFn_(decoded.data);
                    img.state = LoadState::Failed;
                    failedCount_++;
                    revision_++;
                }
            }
            cv_.notify_all();
        }
    }

    std::vector<RawImage>& images_;
    uint64_t memoryBudgetBytes_;
    uint64_t effectiveBudgetBytes_;
    LoaderFn loaderFn_;
    FreeFn freeFn_;
    bool dynamicRamCheck_;
    unsigned int workerCount_ = 1;
    MemoryQueryFn memQueryFn_;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::vector<std::thread> workers_;

    bool running_ = false;
    bool stop_ = false;

    size_t currentIndex_ = 0;
    int direction_ = 1; // +1 forward, -1 backward

    uint64_t usedBytes_ = 0;
    uint64_t reservedBytes_ = 0;
    size_t loadedCount_ = 0;
    size_t loadingCount_ = 0;
    size_t failedCount_ = 0;
    uint64_t totalDecodedBytes_ = 0;
    uint64_t totalDecodedCount_ = 0;
    uint64_t revision_ = 0;

    std::chrono::steady_clock::time_point lastMemCheck_;
};
