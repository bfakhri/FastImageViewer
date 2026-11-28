#include "../image_cache.hpp"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstring>
#include <iostream>
#include <thread>
#include <vector>

namespace {

std::vector<RawImage> makeDummyImages(size_t count) {
    std::vector<RawImage> imgs(count);
    for (size_t i = 0; i < count; ++i) {
        imgs[i].filename = "img_" + std::to_string(i) + ".jpg";
        imgs[i].fullPath = "/fake/" + imgs[i].filename;
    }
    return imgs;
}

// Creates a deterministic WxH RGBA image where pixel (0,0) has a unique marker byte
DecodedImage makeSyntheticImage(int w, int h, unsigned char marker, int delayMs = 0) {
    if (delayMs > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
    }
    size_t bytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4ULL;
    auto* data = static_cast<unsigned char*>(std::malloc(bytes));
    std::memset(data, 0, bytes);
    // Mark top-left pixel (0,0) distinctively for rotation verification
    data[0] = marker;
    data[1] = 11;
    data[2] = 22;
    data[3] = 255;
    return DecodedImage{data, w, h, 4};
}

template <typename Pred>
bool waitUntil(Pred pred, int timeoutMs = 5000) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

void testSystemMemoryBudget() {
    std::cout << "[TEST] System memory & budget calculation..." << std::endl;

    SystemMemoryInfo live = querySystemMemory();
    assert(live.totalBytes > 0);
    assert(live.availableBytes > 0);

    // 16 GiB total, 12 GiB available -> headroom = max(2 GiB, 1.6 GiB) = 2 GiB
    // byHeadroom = 10 GiB, byFraction = 9.6 GiB -> budget = 9.6 GiB
    constexpr uint64_t GiB = 1024ULL * 1024ULL * 1024ULL;
    SystemMemoryInfo m16{16ULL * GiB, 12ULL * GiB};
    uint64_t b16 = computeDefaultMemoryBudget(m16);
    assert(b16 < m16.availableBytes);
    assert(m16.availableBytes - b16 >= 2ULL * GiB);

    // Low RAM system: 1 GiB total, 512 MiB available -> should leave headroom (>= 64 MiB floor)
    SystemMemoryInfo mLow{1ULL * GiB, 512ULL * 1024ULL * 1024ULL};
    uint64_t bLow = computeDefaultMemoryBudget(mLow);
    assert(bLow >= 64ULL * 1024ULL * 1024ULL);
    assert(bLow < mLow.availableBytes);
}

void testAllImagesFitInRam() {
    std::cout << "[TEST] Small dataset fits completely in RAM..." << std::endl;

    auto images = makeDummyImages(20);
    // Each image is 100x100x4 = 40,000 bytes; 20 images = 800,000 bytes. Budget = 10 MiB.
    auto loader = [](const std::string&) { return makeSyntheticImage(100, 100, 42, 1); };

    ImageCacheManager cache(images, 10ULL * 1024ULL * 1024ULL, loader,
                            [](void* p) { std::free(p); }, false, 4);
    cache.start();

    bool ok = waitUntil([&]() {
        auto s = cache.getStats();
        return s.loadedCount == 20 && s.loadingCount == 0;
    });
    assert(ok);
    assert(cache.getStats().usedBytes == 20ULL * 40000ULL);

    cache.stop();
    cache.freeAllImages();
    assert(cache.getStats().loadedCount == 0);
    assert(cache.getStats().usedBytes == 0);
}

void testBudgetEnforcedAndDynamicSlidingWindow() {
    std::cout << "[TEST] Budget enforcement & dynamic sliding window..." << std::endl;

    constexpr size_t N = 40;
    auto images = makeDummyImages(N);
    // Each image = 256x256x4 = 262,144 bytes (256 KiB).
    // Budget = 6 * 256 KiB = 1.5 MiB -> at most 6 images in RAM at once!
    constexpr uint64_t kImgBytes = 256ULL * 256ULL * 4ULL;
    constexpr uint64_t kBudget = 6ULL * kImgBytes;

    auto loader = [](const std::string&) { return makeSyntheticImage(256, 256, 7, 2); };

    ImageCacheManager cache(images, kBudget, loader, [](void* p) { std::free(p); }, false, 4);
    cache.start();

    // Wait until cache fills to 6 images and workers settle
    bool filled = waitUntil([&]() {
        auto s = cache.getStats();
        return s.loadedCount == 6 && s.loadingCount == 0;
    });
    assert(filled);

    auto stats0 = cache.getStats();
    assert(stats0.usedBytes <= kBudget);
    assert(cache.getImageState(0) == LoadState::Loaded);
    assert(cache.getImageState(1) == LoadState::Loaded);
    // Distant image should NOT be loaded
    assert(cache.getImageState(20) == LoadState::Unloaded);

    // Jump to index 20: cache should dynamically evict around 0 and load around 20
    cache.setCurrentIndex(20);
    bool jumped = waitUntil([&]() {
        auto s = cache.getStats();
        return cache.getImageState(20) == LoadState::Loaded &&
               cache.getImageState(21) == LoadState::Loaded &&
               s.loadingCount == 0;
    });
    assert(jumped);

    auto stats20 = cache.getStats();
    assert(stats20.loadedCount <= 6);
    assert(stats20.usedBytes <= kBudget);
    assert(cache.getImageState(0) == LoadState::Unloaded);

    // Move backward to 19 -> backward prefetch should load 18
    cache.setCurrentIndex(19);
    bool movedBack = waitUntil([&]() {
        auto s = cache.getStats();
        return cache.getImageState(19) == LoadState::Loaded &&
               cache.getImageState(18) == LoadState::Loaded &&
               s.loadingCount == 0;
    });
    assert(movedBack);
    assert(cache.getStats().usedBytes <= kBudget);

    cache.stop();
    cache.freeAllImages();
}

void testOversizedSingleImageStillLoads() {
    std::cout << "[TEST] Single image larger than budget still loads when current..." << std::endl;

    auto images = makeDummyImages(5);
    // Each image = 512x512x4 = 1 MiB, budget = 512 KiB (smaller than 1 image!)
    constexpr uint64_t kBudget = 512ULL * 1024ULL;
    auto loader = [](const std::string&) { return makeSyntheticImage(512, 512, 99, 1); };

    ImageCacheManager cache(images, kBudget, loader, [](void* p) { std::free(p); }, false, 2);
    cache.start();

    bool ok0 = waitUntil([&]() { return cache.getImageState(0) == LoadState::Loaded; });
    assert(ok0);
    // Only current image should remain loaded
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    assert(cache.getStats().loadedCount == 1);

    // Navigate to index 3 -> image 0 should be evicted and image 3 loaded
    cache.setCurrentIndex(3);
    bool ok3 = waitUntil([&]() {
        return cache.getImageState(3) == LoadState::Loaded &&
               cache.getImageState(0) == LoadState::Unloaded;
    });
    assert(ok3);

    cache.stop();
    cache.freeAllImages();
}

void testRotationPersistsAcrossEvictionAndReload() {
    std::cout << "[TEST] Rotation persists across eviction and reload..." << std::endl;

    auto images = makeDummyImages(20);
    // Non-square 40x20x4 = 3200 bytes. Budget = 3 images = 9600 bytes.
    constexpr uint64_t kImgBytes = 40ULL * 20ULL * 4ULL;
    constexpr uint64_t kBudget = 3ULL * kImgBytes;

    auto loader = [](const std::string&) { return makeSyntheticImage(40, 20, 123, 1); };

    ImageCacheManager cache(images, kBudget, loader, [](void* p) { std::free(p); }, false, 2);
    cache.start();

    assert(waitUntil([&]() { return cache.getImageState(0) == LoadState::Loaded; }));

    // Rotate image 0 clockwise (40x20 -> 20x40)
    assert(cache.rotateImage(0, +1));
    {
        ImageView view{};
        assert(cache.acquireImage(0, view));
        assert(view.width == 20 && view.height == 40);
        // Pixel (0,0) rotated CW moves to (x=0, y=40-1=39) -> index (39*20 + 0)*4
        size_t rotIdx = static_cast<size_t>(39 * 20 + 0) * 4;
        assert(view.data[rotIdx] == 123);
        cache.releaseImage(0);
    }

    // Jump far away so image 0 is evicted
    cache.setCurrentIndex(10);
    assert(waitUntil([&]() {
        return cache.getImageState(10) == LoadState::Loaded &&
               cache.getImageState(0) == LoadState::Unloaded;
    }));

    // Jump back to 0: reload must re-apply the CW rotation!
    cache.setCurrentIndex(0);
    assert(waitUntil([&]() { return cache.getImageState(0) == LoadState::Loaded; }));
    {
        ImageView view{};
        assert(cache.acquireImage(0, view));
        assert(view.width == 20 && view.height == 40);
        size_t rotIdx = static_cast<size_t>(39 * 20 + 0) * 4;
        assert(view.data[rotIdx] == 123);
        cache.releaseImage(0);
    }

    cache.stop();
    cache.freeAllImages();
}

void testPinnedImageIsNotEvicted() {
    std::cout << "[TEST] Pinned image is protected from eviction..." << std::endl;

    auto images = makeDummyImages(10);
    constexpr uint64_t kImgBytes = 100ULL * 100ULL * 4ULL;
    constexpr uint64_t kBudget = 2ULL * kImgBytes;

    auto loader = [](const std::string&) { return makeSyntheticImage(100, 100, 5, 1); };
    ImageCacheManager cache(images, kBudget, loader, [](void* p) { std::free(p); }, false, 2);
    cache.start();

    assert(waitUntil([&]() { return cache.getImageState(0) == LoadState::Loaded; }));

    // Pin image 0 while navigating away
    ImageView view{};
    assert(cache.acquireImage(0, view));
    cache.setCurrentIndex(5);
    assert(waitUntil([&]() { return cache.getImageState(5) == LoadState::Loaded; }));
    // Image 0 must still be loaded while pinned
    assert(cache.getImageState(0) == LoadState::Loaded);

    // Release pin -> now image 0 can be evicted for image 6
    cache.releaseImage(0);
    assert(waitUntil([&]() {
        return cache.getImageState(6) == LoadState::Loaded &&
               cache.getImageState(0) == LoadState::Unloaded;
    }));

    cache.stop();
    cache.freeAllImages();
}

void testDynamicSystemMemoryPressure() {
    std::cout << "[TEST] Dynamic system RAM pressure triggers eviction and recovery..." << std::endl;

    auto images = makeDummyImages(20);
    constexpr uint64_t kImgBytes = 256ULL * 256ULL * 4ULL; // 256 KiB
    constexpr uint64_t kBudget = 10ULL * kImgBytes;        // 2.5 MiB
    constexpr uint64_t GiB = 1024ULL * 1024ULL * 1024ULL;

    std::atomic<uint64_t> fakeAvailBytes{8ULL * GiB};
    auto fakeMemQuery = [&]() -> SystemMemoryInfo {
        return SystemMemoryInfo{16ULL * GiB, fakeAvailBytes.load()};
    };
    auto loader = [](const std::string&) { return makeSyntheticImage(256, 256, 1, 1); };

    ImageCacheManager cache(images, kBudget, loader, [](void* p) { std::free(p); }, true, 2, fakeMemQuery);
    cache.start();

    assert(waitUntil([&]() {
        auto s = cache.getStats();
        return s.loadedCount == 10 && s.loadingCount == 0;
    }));

    // Simulate sudden external memory pressure (available drops to 200 MiB, well below safety floor)
    fakeAvailBytes.store(200ULL * 1024ULL * 1024ULL);
    std::this_thread::sleep_for(std::chrono::milliseconds(260));
    cache.checkMemoryPressure();

    auto underPressure = cache.getStats();
    // Only currentIndex (image 0) should remain
    assert(underPressure.loadedCount == 1);
    assert(cache.getImageState(0) == LoadState::Loaded);

    // Simulate memory pressure easing
    fakeAvailBytes.store(8ULL * GiB);
    std::this_thread::sleep_for(std::chrono::milliseconds(260));
    cache.checkMemoryPressure();

    bool recovered = waitUntil([&]() {
        auto s = cache.getStats();
        return s.loadedCount == 10 && s.loadingCount == 0;
    });
    assert(recovered);

    cache.stop();
    cache.freeAllImages();
}

void testFailedDecodeHandling() {
    std::cout << "[TEST] Failed decode does not stall cache..." << std::endl;

    auto images = makeDummyImages(6);
    auto loader = [](const std::string& path) -> DecodedImage {
        if (path.find("img_2.jpg") != std::string::npos) {
            return DecodedImage{nullptr, 0, 0, 0};
        }
        return makeSyntheticImage(64, 64, 1, 1);
    };

    ImageCacheManager cache(images, 4ULL * 1024ULL * 1024ULL, loader,
                            [](void* p) { std::free(p); }, false, 2);
    cache.start();

    bool done = waitUntil([&]() {
        auto s = cache.getStats();
        return s.loadedCount == 5 && s.failedCount == 1 && s.loadingCount == 0;
    });
    assert(done);
    assert(cache.getImageState(2) == LoadState::Failed);

    cache.stop();
    cache.freeAllImages();
}

} // namespace

int main() {
    testSystemMemoryBudget();
    testAllImagesFitInRam();
    testBudgetEnforcedAndDynamicSlidingWindow();
    testOversizedSingleImageStillLoads();
    testRotationPersistsAcrossEvictionAndReload();
    testPinnedImageIsNotEvicted();
    testDynamicSystemMemoryPressure();
    testFailedDecodeHandling();

    std::cout << "All ImageCacheManager tests passed!" << std::endl;
    return 0;
}

