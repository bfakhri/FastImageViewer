#include "../exif_orientation.hpp"
#include "../image_cache.hpp"
#include "../view_transform.hpp"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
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
        // Pixel (0,0) rotated 90 deg CW moves to top-right (x=19, y=0) -> index (0*20 + 19)*4
        size_t rotIdx = static_cast<size_t>(0 * 20 + 19) * 4;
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
        size_t rotIdx = static_cast<size_t>(0 * 20 + 19) * 4;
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

void testExifOrientationParsingAndTransforms() {
    std::cout << "[TEST] EXIF orientation parsing (JPEG LE/BE, PNG eXIf) & all 8 pixel transforms..." << std::endl;

    auto buildTiff = [](bool littleEndian, uint16_t orientation) -> std::vector<uint8_t> {
        std::vector<uint8_t> t;
        auto push16 = [&](uint16_t v) {
            if (littleEndian) {
                t.push_back(static_cast<uint8_t>(v & 0xFF));
                t.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
            } else {
                t.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
                t.push_back(static_cast<uint8_t>(v & 0xFF));
            }
        };
        auto push32 = [&](uint32_t v) {
            if (littleEndian) {
                t.push_back(static_cast<uint8_t>(v & 0xFF));
                t.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
                t.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
                t.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
            } else {
                t.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
                t.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
                t.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
                t.push_back(static_cast<uint8_t>(v & 0xFF));
            }
        };

        // TIFF header
        t.push_back(littleEndian ? 'I' : 'M');
        t.push_back(littleEndian ? 'I' : 'M');
        push16(0x002A);
        push32(8); // IFD0 offset

        // IFD0: 2 entries (dummy tag + orientation tag 0x0112)
        push16(2);
        // Entry 1: Make (0x010F)
        push16(0x010F);
        push16(2);
        push32(1);
        push32(0);
        // Entry 2: Orientation (0x0112), SHORT (3), count 1
        push16(0x0112);
        push16(3);
        push32(1);
        push16(orientation);
        push16(0);
        return t;
    };

    auto writeJpegWithExif = [&](const std::string& path, bool le, uint16_t orient) {
        std::vector<uint8_t> tiff = buildTiff(le, orient);
        std::vector<uint8_t> jpeg;
        // SOI
        jpeg.push_back(0xFF);
        jpeg.push_back(0xD8);
        // Dummy APP0 (JFIF) before APP1 to test marker skipping
        jpeg.push_back(0xFF);
        jpeg.push_back(0xE0);
        jpeg.push_back(0x00);
        jpeg.push_back(0x06); // length 6 = 2 + 4 bytes
        jpeg.insert(jpeg.end(), {'J', 'F', 'I', 'F'});
        // APP1 Exif
        uint16_t app1Len = static_cast<uint16_t>(2 + 6 + tiff.size());
        jpeg.push_back(0xFF);
        jpeg.push_back(0xE1);
        jpeg.push_back(static_cast<uint8_t>((app1Len >> 8) & 0xFF));
        jpeg.push_back(static_cast<uint8_t>(app1Len & 0xFF));
        jpeg.insert(jpeg.end(), {'E', 'x', 'i', 'f', 0x00, 0x00});
        jpeg.insert(jpeg.end(), tiff.begin(), tiff.end());
        // EOI
        jpeg.push_back(0xFF);
        jpeg.push_back(0xD9);

        std::ofstream f(path, std::ios::binary);
        f.write(reinterpret_cast<const char*>(jpeg.data()), static_cast<std::streamsize>(jpeg.size()));
    };

    auto writePngWithExif = [&](const std::string& path, bool le, uint16_t orient) {
        std::vector<uint8_t> tiff = buildTiff(le, orient);
        std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
        auto appendChunk = [&](const char type[4], const std::vector<uint8_t>& data) {
            uint32_t len = static_cast<uint32_t>(data.size());
            png.push_back(static_cast<uint8_t>((len >> 24) & 0xFF));
            png.push_back(static_cast<uint8_t>((len >> 16) & 0xFF));
            png.push_back(static_cast<uint8_t>((len >> 8) & 0xFF));
            png.push_back(static_cast<uint8_t>(len & 0xFF));
            png.insert(png.end(), type, type + 4);
            png.insert(png.end(), data.begin(), data.end());
            png.insert(png.end(), {0, 0, 0, 0}); // dummy CRC
        };
        appendChunk("IHDR", std::vector<uint8_t>(13, 0));
        appendChunk("eXIf", tiff);
        appendChunk("IEND", {});

        std::ofstream f(path, std::ios::binary);
        f.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
    };

    const std::string jpgLe = "/tmp/test_exif_le.jpg";
    const std::string jpgBe = "/tmp/test_exif_be.jpg";
    const std::string pngEx = "/tmp/test_exif.png";
    const std::string badFile = "/tmp/test_exif_bad.jpg";

    writeJpegWithExif(jpgLe, true, 6);
    assert(readExifOrientation(jpgLe) == 6);

    writeJpegWithExif(jpgBe, false, 8);
    assert(readExifOrientation(jpgBe) == 8);

    writePngWithExif(pngEx, true, 3);
    assert(readExifOrientation(pngEx) == 3);

    {
        // Truncated/corrupted JPEG should safely return 1
        std::ofstream f(badFile, std::ios::binary);
        const uint8_t garbage[] = {0xFF, 0xD8, 0xFF, 0xE1, 0x00, 0x10, 'E', 'x', 'i', 'f'};
        f.write(reinterpret_cast<const char*>(garbage), sizeof(garbage));
    }
    assert(readExifOrientation(badFile) == 1);

    std::remove(jpgLe.c_str());
    std::remove(jpgBe.c_str());
    std::remove(pngEx.c_str());
    std::remove(badFile.c_str());

    // Verify all 8 orientation pixel transforms on a 3x2 image:
    // (0,0)=1  (1,0)=2  (2,0)=3
    // (0,1)=4  (1,1)=5  (2,1)=6
    auto make3x2 = []() -> unsigned char* {
        auto* p = static_cast<unsigned char*>(std::malloc(3 * 2 * 4));
        for (int i = 0; i < 6; ++i) {
            p[i * 4 + 0] = static_cast<unsigned char>(i + 1);
            p[i * 4 + 1] = 0;
            p[i * 4 + 2] = 0;
            p[i * 4 + 3] = 255;
        }
        return p;
    };
    auto pixelAt = [](const unsigned char* p, int w, int x, int y) -> unsigned char {
        return p[(y * w + x) * 4];
    };

    // Orientation 1: identity (3x2), (0,0)=1
    {
        unsigned char* d = make3x2();
        int w = 3, h = 2;
        assert(applyExifOrientationInPlace(d, w, h, 1));
        assert(w == 3 && h == 2 && pixelAt(d, w, 0, 0) == 1 && pixelAt(d, w, 2, 1) == 6);
        std::free(d);
    }
    // Orientation 2: flip horizontal (3x2), top row becomes 3,2,1
    {
        unsigned char* d = make3x2();
        int w = 3, h = 2;
        assert(applyExifOrientationInPlace(d, w, h, 2));
        assert(w == 3 && h == 2 && pixelAt(d, w, 0, 0) == 3 && pixelAt(d, w, 2, 0) == 1);
        std::free(d);
    }
    // Orientation 3: rotate 180 (3x2), top row becomes 6,5,4
    {
        unsigned char* d = make3x2();
        int w = 3, h = 2;
        assert(applyExifOrientationInPlace(d, w, h, 3));
        assert(w == 3 && h == 2 && pixelAt(d, w, 0, 0) == 6 && pixelAt(d, w, 2, 1) == 1);
        std::free(d);
    }
    // Orientation 4: flip vertical (3x2), top row becomes 4,5,6
    {
        unsigned char* d = make3x2();
        int w = 3, h = 2;
        assert(applyExifOrientationInPlace(d, w, h, 4));
        assert(w == 3 && h == 2 && pixelAt(d, w, 0, 0) == 4 && pixelAt(d, w, 0, 1) == 1);
        std::free(d);
    }
    // Orientation 5: transpose (2x3), rows: (1,4), (2,5), (3,6)
    {
        unsigned char* d = make3x2();
        int w = 3, h = 2;
        assert(applyExifOrientationInPlace(d, w, h, 5));
        assert(w == 2 && h == 3 && pixelAt(d, w, 0, 0) == 1 && pixelAt(d, w, 1, 0) == 4 && pixelAt(d, w, 0, 2) == 3);
        std::free(d);
    }
    // Orientation 6: rotate 90 CW (2x3), rows: (4,1), (5,2), (6,3)
    {
        unsigned char* d = make3x2();
        int w = 3, h = 2;
        assert(applyExifOrientationInPlace(d, w, h, 6));
        assert(w == 2 && h == 3 && pixelAt(d, w, 0, 0) == 4 && pixelAt(d, w, 1, 0) == 1 && pixelAt(d, w, 1, 2) == 3);
        std::free(d);
    }
    // Orientation 7: transverse (2x3), rows: (6,3), (5,2), (4,1)
    {
        unsigned char* d = make3x2();
        int w = 3, h = 2;
        assert(applyExifOrientationInPlace(d, w, h, 7));
        assert(w == 2 && h == 3 && pixelAt(d, w, 0, 0) == 6 && pixelAt(d, w, 1, 0) == 3 && pixelAt(d, w, 1, 2) == 1);
        std::free(d);
    }
    // Orientation 8: rotate 90 CCW (2x3), rows: (3,6), (2,5), (1,4)
    {
        unsigned char* d = make3x2();
        int w = 3, h = 2;
        assert(applyExifOrientationInPlace(d, w, h, 8));
        assert(w == 2 && h == 3 && pixelAt(d, w, 0, 0) == 3 && pixelAt(d, w, 1, 0) == 6 && pixelAt(d, w, 0, 2) == 1);
        std::free(d);
    }
}

void testViewTransformZoomAndPan() {
    std::cout << "[TEST] Mouse-wheel cursor-anchored zoom, pan clamping, and reset..." << std::endl;

    ViewTransform vt;
    const int texW = 2000, texH = 1000;
    const int viewW = 1000, viewH = 1000;

    // Fit rect for 2:1 image in 1000x1000 viewport -> 1000x500 centered at y=250
    RectF r0 = vt.computeDisplayRect(texW, texH, viewW, viewH);
    assert(std::fabs(r0.x - 0.0f) < 1e-3f);
    assert(std::fabs(r0.y - 250.0f) < 1e-3f);
    assert(std::fabs(r0.w - 1000.0f) < 1e-3f);
    assert(std::fabs(r0.h - 500.0f) < 1e-3f);

    // Zooming out at min zoom (1.0) is a no-op
    assert(!vt.zoomAt(-1.0f, 500.0f, 500.0f, texW, texH, viewW, viewH));
    assert(!vt.isZoomed());

    // Zoom in anchored at (750, 400): normalized coords (u=0.75, v=0.3) should stay under (750, 400)
    assert(vt.zoomAt(4.0f, 750.0f, 400.0f, texW, texH, viewW, viewH));
    assert(vt.isZoomed());
    RectF r1 = vt.computeDisplayRect(texW, texH, viewW, viewH);
    float uAfter = (750.0f - r1.x) / r1.w;
    assert(std::fabs(uAfter - 0.75f) < 1e-3f);

    // Pan clamping: huge pan cannot move image off-screen
    vt.panBy(100000.0f, 100000.0f, texW, texH, viewW, viewH);
    RectF rClamped = vt.computeDisplayRect(texW, texH, viewW, viewH);
    assert(rClamped.x <= 1e-3f);

    // Max zoom clamp
    for (int i = 0; i < 40; ++i) {
        vt.zoomAt(2.0f, 500.0f, 500.0f, texW, texH, viewW, viewH);
    }
    assert(std::fabs(vt.zoom - ViewTransform::kMaxZoom) < 1e-4f);

    // Reset snaps cleanly back to 1.0 centered
    vt.reset();
    assert(!vt.isZoomed());
    assert(vt.panX == 0.0f && vt.panY == 0.0f);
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
    testExifOrientationParsingAndTransforms();
    testViewTransformZoomAndPan();

    std::cout << "All ImageCacheManager, EXIF & ViewTransform tests passed!" << std::endl;
    return 0;
}

