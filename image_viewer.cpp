/**
 * High Performance JPG Previewer
 *
 * Dependencies:
 * 1. SDL2 (Simple DirectMedia Layer) - For windowing and hardware accelerated rendering.
 * 2. stb_image.h - For image decoding (Single header library).
 *
 * Setup:
 * Ensure 'stb_image.h' is in the same directory or include path.
 * Download it here: https://github.com/nothings/stb/blob/master/stb_image.h
 */

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

// SDL2
#include <SDL2/SDL.h>

// STB Image Implementation
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

#include "exif_orientation.hpp"
#include "image_cache.hpp"

namespace fs = std::filesystem;

// ---------------------------------------------------------
// Global State
// ---------------------------------------------------------

std::vector<RawImage> g_images;
size_t g_currentIndex = 0;
SDL_Texture* g_displayTexture = nullptr;
int g_texWidth = 0;
int g_texHeight = 0;
bool g_textureValid = false;
fs::path g_chosenDir; // Path to the "chosen" subdirectory

// ---------------------------------------------------------
// Helper Functions
// ---------------------------------------------------------

bool isImageFile(const fs::path& path) {
    std::string ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    return (ext == ".jpg" || ext == ".jpeg" || ext == ".png" || ext == ".bmp" || ext == ".tga");
}

std::string formatBytes(uint64_t bytes) {
    constexpr double kKiB = 1024.0;
    constexpr double kMiB = kKiB * 1024.0;
    constexpr double kGiB = kMiB * 1024.0;

    std::ostringstream oss;
    oss << std::fixed << std::setprecision(1);
    if (bytes >= static_cast<uint64_t>(kGiB)) {
        oss << (static_cast<double>(bytes) / kGiB) << " GB";
    } else if (bytes >= static_cast<uint64_t>(kMiB)) {
        oss << (static_cast<double>(bytes) / kMiB) << " MB";
    } else {
        oss << (static_cast<double>(bytes) / kKiB) << " KB";
    }
    return oss.str();
}

// Handles creating/removing symlinks and updating status
void setReviewStatus(RawImage& img, ImageStatus newStatus) {
    if (img.status == newStatus) return;

    img.status = newStatus;
    fs::path linkPath = g_chosenDir / img.filename;

    try {
        if (newStatus == ImageStatus::Good) {
            if (fs::exists(linkPath)) fs::remove(linkPath);
            fs::create_symlink(img.fullPath, linkPath);
            std::cout << "Marked GOOD: " << img.filename << " -> Symlink created." << std::endl;
        } else {
            if (fs::exists(linkPath) || fs::is_symlink(linkPath)) {
                fs::remove(linkPath);
                std::cout << "Removed symlink for: " << img.filename << std::endl;
            }

            if (newStatus == ImageStatus::Bad) {
                std::cout << "Marked BAD: " << img.filename << std::endl;
            } else {
                std::cout << "Marked NEUTRAL: " << img.filename << std::endl;
            }
        }
    } catch (const std::exception& e) {
        std::cerr << "File system error: " << e.what() << std::endl;
    }
}

// Uploads the currently selected image to the GPU texture if it is loaded in RAM.
bool uploadCurrentTexture(SDL_Renderer* renderer, ImageCacheManager& cache) {
    if (g_images.empty()) {
        g_textureValid = false;
        return false;
    }

    ImageView view{};
    if (!cache.acquireImage(g_currentIndex, view)) {
        g_textureValid = false;
        return false;
    }

    // If texture exists but dimensions are different, destroy it
    if (g_displayTexture && (g_texWidth != view.width || g_texHeight != view.height)) {
        SDL_DestroyTexture(g_displayTexture);
        g_displayTexture = nullptr;
    }

    // Create texture if needed
    if (!g_displayTexture) {
        g_displayTexture = SDL_CreateTexture(
            renderer,
            SDL_PIXELFORMAT_RGBA32,
            SDL_TEXTUREACCESS_STREAMING,
            view.width,
            view.height
        );
        g_texWidth = view.width;
        g_texHeight = view.height;
    }

    bool ok = false;
    if (g_displayTexture) {
        SDL_UpdateTexture(g_displayTexture, nullptr, view.data, view.width * 4);
        SDL_SetTextureScaleMode(g_displayTexture, SDL_ScaleModeLinear);
        ok = true;
    }

    cache.releaseImage(g_currentIndex);

    g_textureValid = ok;
    if (ok) {
        std::cout << "[" << (g_currentIndex + 1) << "/" << g_images.size()
                  << "] Viewing: " << g_images[g_currentIndex].filename << std::endl;
    }
    return ok;
}

void updateWindowTitle(SDL_Window* window, const ImageCacheManager& cache) {
    if (g_images.empty()) return;

    CacheStats stats = cache.getStats();
    LoadState state = cache.getImageState(g_currentIndex);
    const RawImage& current = g_images[g_currentIndex];

    std::ostringstream title;
    title << "High-Res Reviewer - [" << (g_currentIndex + 1) << "/" << g_images.size() << "] "
          << current.filename;

    if (state == LoadState::Loading || state == LoadState::Unloaded) {
        title << " [Loading...]";
    } else if (state == LoadState::Failed) {
        title << " [Load Failed]";
    }

    if (current.status == ImageStatus::Good) {
        title << " [GOOD]";
    } else if (current.status == ImageStatus::Bad) {
        title << " [BAD]";
    }

    title << " | Cached: " << stats.loadedCount << "/" << stats.totalCount
          << " (" << formatBytes(stats.usedBytes) << " / "
          << formatBytes(stats.effectiveBudgetBytes) << ")";

    SDL_SetWindowTitle(window, title.str().c_str());
}

void renderLoadingIndicator(SDL_Renderer* renderer, LoadState state, uint32_t ticksMs) {
    int winW = 0, winH = 0;
    SDL_GetRendererOutputSize(renderer, &winW, &winH);

    int barW = std::min(320, std::max(120, winW / 3));
    int barH = 12;
    int barX = (winW - barW) / 2;
    int barY = (winH - barH) / 2;

    if (state == LoadState::Failed) {
        SDL_SetRenderDrawColor(renderer, 220, 40, 60, 255);
        SDL_Rect errRect{barX, barY, barW, barH};
        SDL_RenderFillRect(renderer, &errRect);
        return;
    }

    // Track background
    SDL_SetRenderDrawColor(renderer, 60, 60, 65, 255);
    SDL_Rect trackRect{barX, barY, barW, barH};
    SDL_RenderFillRect(renderer, &trackRect);

    // Smooth animated sliding bar
    int thumbW = barW / 3;
    float phase = std::fmod(static_cast<float>(ticksMs) / 900.0f, 2.0f);
    float normPos = (phase <= 1.0f) ? phase : (2.0f - phase);
    int thumbX = barX + static_cast<int>(normPos * static_cast<float>(barW - thumbW));

    SDL_SetRenderDrawColor(renderer, 110, 180, 255, 255);
    SDL_Rect thumbRect{thumbX, barY, thumbW, barH};
    SDL_RenderFillRect(renderer, &thumbRect);
}

void printUsage(const char* progName) {
    std::cout << "Usage: " << progName << " [directory] [--max-ram <MB>]\n"
              << "  directory       Directory containing images (default: current directory)\n"
              << "  --max-ram <MB>  Override dynamic RAM cache limit in megabytes\n"
              << "                  (also configurable via FIV_MAX_RAM_MB env var)\n";
}

// ---------------------------------------------------------
// Main Application
// ---------------------------------------------------------

int main(int argc, char* argv[]) {
    // 1. Argument Parsing
    std::string inputPathStr = ".";
    bool hasCustomMaxRam = false;
    uint64_t customMaxRamMb = 0;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            printUsage(argv[0]);
            return 0;
        } else if (arg == "--max-ram") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --max-ram requires a value in MB." << std::endl;
                return 1;
            }
            try {
                long long val = std::stoll(argv[++i]);
                if (val <= 0) {
                    std::cerr << "Error: --max-ram must be a positive integer." << std::endl;
                    return 1;
                }
                customMaxRamMb = static_cast<uint64_t>(val);
                hasCustomMaxRam = true;
            } catch (const std::exception&) {
                std::cerr << "Error: Invalid --max-ram value." << std::endl;
                return 1;
            }
        } else if (!arg.empty() && arg[0] == '-') {
            std::cerr << "Error: Unknown option -> " << arg << std::endl;
            printUsage(argv[0]);
            return 1;
        } else {
            inputPathStr = arg;
        }
    }

    if (!hasCustomMaxRam) {
        if (const char* envRam = std::getenv("FIV_MAX_RAM_MB")) {
            try {
                long long val = std::stoll(envRam);
                if (val > 0) {
                    customMaxRamMb = static_cast<uint64_t>(val);
                    hasCustomMaxRam = true;
                }
            } catch (const std::exception&) {
                // Ignore malformed environment variable
            }
        }
    }

    fs::path inputDir(inputPathStr);

    if (!fs::exists(inputDir) || !fs::is_directory(inputDir)) {
        std::cerr << "Error: Directory not found -> " << inputPathStr << std::endl;
        return 1;
    }

    // Resolve to absolute path so all stored paths are absolute
    inputDir = fs::absolute(inputDir);

    // Setup output directory: {cwd}/{folder_name}_chosen
    std::string dirName = inputDir.filename().string();
    if (dirName.empty()) {
        dirName = inputDir.parent_path().filename().string();
    }
    if (dirName.empty()) {
        dirName = "output";
    }

    g_chosenDir = fs::current_path() / (dirName + "_chosen");

    if (!fs::exists(g_chosenDir)) {
        try {
            fs::create_directory(g_chosenDir);
            std::cout << "Created output directory: " << g_chosenDir << std::endl;
        } catch (const std::exception& e) {
            std::cerr << "Error creating output directory: " << e.what() << std::endl;
            return 1;
        }
    } else {
        std::cout << "Using output directory: " << g_chosenDir << std::endl;
    }

    // 2. Scan Directory
    std::vector<fs::path> foundFiles;
    std::cout << "Scanning directory: " << inputPathStr << " ..." << std::endl;
    try {
        for (const auto& entry : fs::directory_iterator(inputDir)) {
            if (entry.is_regular_file() && isImageFile(entry.path())) {
                foundFiles.push_back(entry.path());
            }
        }
    } catch (const std::exception& e) {
        std::cerr << "Error reading directory: " << e.what() << std::endl;
    }

    if (foundFiles.empty()) {
        std::cout << "No images found in directory. Look for image files recursively? (y/n): ";
        std::string response;
        if (std::cin >> response) {
            std::string lowerResponse = response;
            std::transform(lowerResponse.begin(), lowerResponse.end(), lowerResponse.begin(), ::tolower);
            if (lowerResponse == "y" || lowerResponse == "yes") {
                std::cout << "Scanning directory recursively: " << inputPathStr << " ..." << std::endl;
                try {
                    for (const auto& entry : fs::recursive_directory_iterator(
                             inputDir, fs::directory_options::skip_permission_denied)) {
                        if (entry.is_regular_file() && isImageFile(entry.path())) {
                            foundFiles.push_back(entry.path());
                        }
                    }
                } catch (const std::exception& e) {
                    std::cerr << "Error during recursive scan: " << e.what() << std::endl;
                }
            }
        }
    }

    // Sort files alphabetically
    std::sort(foundFiles.begin(), foundFiles.end());

    if (foundFiles.empty()) {
        std::cerr << "No images found in directory." << std::endl;
        return 1;
    }

    // 3. Initialize Image Metadata
    size_t count = foundFiles.size();
    g_images.resize(count);
    for (size_t i = 0; i < count; ++i) {
        g_images[i].filename = foundFiles[i].filename().string();
        g_images[i].fullPath = foundFiles[i].string();

        // Check if already chosen (persistence)
        if (fs::exists(g_chosenDir / g_images[i].filename)) {
            g_images[i].status = ImageStatus::Good;
        }
    }

    // 4. Configure Dynamic RAM-Bounded Background Loader
    SystemMemoryInfo memInfo = querySystemMemory();
    uint64_t memoryBudgetBytes = hasCustomMaxRam
                                     ? (customMaxRamMb * 1024ULL * 1024ULL)
                                     : computeDefaultMemoryBudget(memInfo);

    std::cout << "Found " << count << " images. System RAM: "
              << formatBytes(memInfo.availableBytes) << " available / "
              << formatBytes(memInfo.totalBytes) << " total. "
              << "Cache budget: " << formatBytes(memoryBudgetBytes)
              << (hasCustomMaxRam ? " (user override)" : " (dynamic with headroom)")
              << std::endl;

    auto stbiLoader = [](const std::string& path) -> DecodedImage {
        DecodedImage img{};
        img.data = stbi_load(path.c_str(), &img.width, &img.height, &img.channels, 4);
        if (!img.data) {
            std::cerr << "Failed to load: " << path << std::endl;
            return img;
        }
        int orientation = readExifOrientation(path);
        if (orientation > 1 && orientation <= 8) {
            applyExifOrientationInPlace(
                img.data, img.width, img.height, orientation,
                [](void* ptr) { stbi_image_free(ptr); }
            );
        }
        return img;
    };

    ImageCacheManager cache(
        g_images,
        memoryBudgetBytes,
        stbiLoader,
        [](void* ptr) { stbi_image_free(ptr); },
        !hasCustomMaxRam
    );
    cache.start();

    // 5. Initialize SDL immediately so UI stays responsive while images load dynamically
    if (SDL_Init(SDL_INIT_VIDEO) < 0) {
        std::cerr << "SDL could not initialize! Error: " << SDL_GetError() << std::endl;
        cache.stop();
        cache.freeAllImages();
        return 1;
    }

    SDL_Window* window = SDL_CreateWindow(
        "High-Res Reviewer",
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        1280, 720,
        SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI
    );

    if (!window) {
        cache.stop();
        cache.freeAllImages();
        SDL_Quit();
        return 1;
    }

    bool usingSoftwareRenderer = false;
    SDL_Renderer* renderer = SDL_CreateRenderer(
        window, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC
    );
    if (!renderer) {
        renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_SOFTWARE);
        usingSoftwareRenderer = true;
    }
    if (!renderer) {
        std::cerr << "SDL could not create renderer! Error: " << SDL_GetError() << std::endl;
        SDL_DestroyWindow(window);
        cache.stop();
        cache.freeAllImages();
        SDL_Quit();
        return 1;
    }

    // Attempt initial texture upload (will succeed immediately if image 0 already finished,
    // otherwise the main loop will upload it as soon as the worker finishes).
    uploadCurrentTexture(renderer, cache);
    updateWindowTitle(window, cache);

    // 6. Main Loop
    bool quit = false;
    SDL_Event e;
    uint64_t lastTitleRevision = UINT64_MAX;
    size_t lastTitleIndex = SIZE_MAX;
    auto lastPeriodicCheck = std::chrono::steady_clock::now();

    while (!quit) {
        bool statusOrSelectionChanged = false;

        while (SDL_PollEvent(&e) != 0) {
            if (e.type == SDL_QUIT) {
                quit = true;
            } else if (e.type == SDL_KEYDOWN) {
                switch (e.key.keysym.sym) {
                    // Navigation
                    case SDLK_RIGHT:
                    case SDLK_d:
                    case SDLK_SPACE:
                        g_currentIndex = (g_currentIndex + 1) % g_images.size();
                        cache.setCurrentIndex(g_currentIndex);
                        g_textureValid = false;
                        uploadCurrentTexture(renderer, cache);
                        statusOrSelectionChanged = true;
                        break;
                    case SDLK_LEFT:
                    case SDLK_a:
                        g_currentIndex = (g_currentIndex == 0) ? g_images.size() - 1 : g_currentIndex - 1;
                        cache.setCurrentIndex(g_currentIndex);
                        g_textureValid = false;
                        uploadCurrentTexture(renderer, cache);
                        statusOrSelectionChanged = true;
                        break;

                    // Review Controls
                    case SDLK_UP:
                        setReviewStatus(g_images[g_currentIndex], ImageStatus::Good);
                        statusOrSelectionChanged = true;
                        break;
                    case SDLK_DOWN:
                        if (g_images[g_currentIndex].status == ImageStatus::Good) {
                            setReviewStatus(g_images[g_currentIndex], ImageStatus::Neutral);
                        } else {
                            setReviewStatus(g_images[g_currentIndex], ImageStatus::Bad);
                        }
                        statusOrSelectionChanged = true;
                        break;

                    // Rotation Controls
                    case SDLK_PAGEDOWN: // Clockwise rotation (90 deg)
                        if (cache.rotateImage(g_currentIndex, +1)) {
                            uploadCurrentTexture(renderer, cache);
                            std::cout << "Rotated Clockwise: " << g_texWidth << "x" << g_texHeight << std::endl;
                        }
                        statusOrSelectionChanged = true;
                        break;
                    case SDLK_PAGEUP: // Counter-Clockwise rotation (90 deg)
                        if (cache.rotateImage(g_currentIndex, -1)) {
                            uploadCurrentTexture(renderer, cache);
                            std::cout << "Rotated Counter-Clockwise: " << g_texWidth << "x" << g_texHeight << std::endl;
                        }
                        statusOrSelectionChanged = true;
                        break;

                    case SDLK_ESCAPE:
                        quit = true;
                        break;
                }
            }
        }

        // If the current image was still loading, upload it as soon as it becomes ready
        if (!g_textureValid && cache.getImageState(g_currentIndex) == LoadState::Loaded) {
            uploadCurrentTexture(renderer, cache);
            statusOrSelectionChanged = true;
        }

        // Periodic memory pressure check and throttled window title refresh
        auto now = std::chrono::steady_clock::now();
        bool periodicTick = (now - lastPeriodicCheck >= std::chrono::milliseconds(200));
        if (periodicTick) {
            lastPeriodicCheck = now;
            cache.checkMemoryPressure();
        }

        CacheStats stats = cache.getStats();
        if (statusOrSelectionChanged ||
            (periodicTick && (stats.revision != lastTitleRevision || g_currentIndex != lastTitleIndex))) {
            updateWindowTitle(window, cache);
            lastTitleRevision = stats.revision;
            lastTitleIndex = g_currentIndex;
        }

        // ------------------
        // Rendering
        // ------------------
        SDL_SetRenderDrawColor(renderer, 20, 20, 20, 255); // Dark Grey Background
        SDL_RenderClear(renderer);

        int winW = 0, winH = 0;
        SDL_GetRendererOutputSize(renderer, &winW, &winH);

        SDL_Rect borderRect{0, 0, winW, winH};

        if (g_textureValid && g_displayTexture && g_texWidth > 0 && g_texHeight > 0) {
            float imgAspect = static_cast<float>(g_texWidth) / static_cast<float>(g_texHeight);
            float winAspect = static_cast<float>(winW) / static_cast<float>(winH);

            SDL_Rect dstRect;
            if (winAspect > imgAspect) {
                dstRect.h = winH;
                dstRect.w = static_cast<int>(winH * imgAspect);
                dstRect.y = 0;
                dstRect.x = (winW - dstRect.w) / 2;
            } else {
                dstRect.w = winW;
                dstRect.h = static_cast<int>(winW / imgAspect);
                dstRect.x = 0;
                dstRect.y = (winH - dstRect.h) / 2;
            }

            SDL_RenderCopy(renderer, g_displayTexture, nullptr, &dstRect);
            borderRect = dstRect;
        } else {
            renderLoadingIndicator(renderer, cache.getImageState(g_currentIndex), SDL_GetTicks());
        }

        // Draw Status Border
        const RawImage& current = g_images[g_currentIndex];
        if (current.status == ImageStatus::Good) {
            SDL_SetRenderDrawColor(renderer, 50, 205, 50, 255); // Lime Green
            SDL_Rect border = borderRect;
            for (int i = 0; i < 5; ++i) {
                SDL_RenderDrawRect(renderer, &border);
                border.x++;
                border.y++;
                border.w -= 2;
                border.h -= 2;
            }
        } else if (current.status == ImageStatus::Bad) {
            SDL_SetRenderDrawColor(renderer, 220, 20, 60, 255); // Crimson Red
            SDL_Rect border = borderRect;
            for (int i = 0; i < 5; ++i) {
                SDL_RenderDrawRect(renderer, &border);
                border.x++;
                border.y++;
                border.w -= 2;
                border.h -= 2;
            }
        }

        SDL_RenderPresent(renderer);
        if (usingSoftwareRenderer) {
            SDL_Delay(16);
        }
    }

    // 7. Cleanup
    cache.stop();
    cache.freeAllImages();

    if (g_displayTexture) SDL_DestroyTexture(g_displayTexture);
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();

    return 0;
}
