#pragma once

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <string>
#include <utility>
#include <vector>

// ---------------------------------------------------------
// EXIF Orientation Metadata Parser (JPEG APP1 & PNG eXIf)
// ---------------------------------------------------------
// Returns standard EXIF orientation tag value (1..8).
// Returns 1 (normal / upright) if metadata is absent, unsupported, or malformed.

namespace exif_detail {

inline uint16_t readU16(const uint8_t* buf, size_t offset, bool littleEndian) {
    if (littleEndian) {
        return static_cast<uint16_t>(buf[offset]) |
               (static_cast<uint16_t>(buf[offset + 1]) << 8);
    }
    return (static_cast<uint16_t>(buf[offset]) << 8) |
           static_cast<uint16_t>(buf[offset + 1]);
}

inline uint32_t readU32(const uint8_t* buf, size_t offset, bool littleEndian) {
    if (littleEndian) {
        return static_cast<uint32_t>(buf[offset]) |
               (static_cast<uint32_t>(buf[offset + 1]) << 8) |
               (static_cast<uint32_t>(buf[offset + 2]) << 16) |
               (static_cast<uint32_t>(buf[offset + 3]) << 24);
    }
    return (static_cast<uint32_t>(buf[offset]) << 24) |
           (static_cast<uint32_t>(buf[offset + 1]) << 16) |
           (static_cast<uint32_t>(buf[offset + 2]) << 8) |
           static_cast<uint32_t>(buf[offset + 3]);
}

inline int parseTiffOrientation(const uint8_t* tiff, size_t size) {
    if (!tiff || size < 8) return 1;

    bool littleEndian = false;
    if (tiff[0] == 'I' && tiff[1] == 'I') {
        littleEndian = true;
    } else if (tiff[0] == 'M' && tiff[1] == 'M') {
        littleEndian = false;
    } else {
        return 1;
    }

    if (readU16(tiff, 2, littleEndian) != 0x002A) {
        return 1;
    }

    uint32_t ifdOffset = readU32(tiff, 4, littleEndian);
    if (ifdOffset > size || size - ifdOffset < 2) {
        return 1;
    }

    uint16_t numEntries = readU16(tiff, ifdOffset, littleEndian);
    size_t entriesStart = static_cast<size_t>(ifdOffset) + 2;

    for (uint16_t i = 0; i < numEntries; ++i) {
        size_t entryOffset = entriesStart + static_cast<size_t>(i) * 12;
        if (entryOffset + 12 > size) break;

        uint16_t tag = readU16(tiff, entryOffset, littleEndian);
        if (tag == 0x0112) { // Orientation tag
            uint16_t type = readU16(tiff, entryOffset + 2, littleEndian);
            uint32_t count = readU32(tiff, entryOffset + 4, littleEndian);
            if (type == 3 && count >= 1) { // SHORT
                uint16_t val = readU16(tiff, entryOffset + 8, littleEndian);
                if (val >= 1 && val <= 8) {
                    return static_cast<int>(val);
                }
            }
            return 1;
        }
    }

    return 1;
}

inline int readJpegExifOrientation(std::ifstream& file) {
    // Already verified SOI (0xFF 0xD8); stream positioned at byte 2
    while (file.good()) {
        int b = file.get();
        if (b == EOF) break;
        if (b != 0xFF) return 1; // Out of sync with JPEG markers

        // Skip any fill 0xFF bytes
        int marker = file.get();
        while (marker == 0xFF) {
            marker = file.get();
        }
        if (marker == EOF) break;

        // EOI (0xD9) or Start of Scan (0xDA): stop before compressed image data
        if (marker == 0xD9 || marker == 0xDA) break;

        // Standalone markers with no payload length
        if ((marker >= 0xD0 && marker <= 0xD7) || marker == 0x01) {
            continue;
        }

        uint8_t lenBytes[2];
        if (!file.read(reinterpret_cast<char*>(lenBytes), 2)) break;
        uint16_t segLen = static_cast<uint16_t>((lenBytes[0] << 8) | lenBytes[1]);
        if (segLen < 2) break;
        size_t payloadLen = static_cast<size_t>(segLen) - 2;

        if (marker == 0xE1 && payloadLen >= 14) { // APP1
            std::vector<uint8_t> payload(payloadLen);
            if (!file.read(reinterpret_cast<char*>(payload.data()), static_cast<std::streamsize>(payloadLen))) {
                break;
            }
            static constexpr uint8_t kExifHeader[6] = {'E', 'x', 'i', 'f', 0x00, 0x00};
            if (std::memcmp(payload.data(), kExifHeader, 6) == 0) {
                return parseTiffOrientation(payload.data() + 6, payloadLen - 6);
            }
        } else {
            file.seekg(static_cast<std::streamoff>(payloadLen), std::ios::cur);
        }
    }
    return 1;
}

inline int readPngExifOrientation(std::ifstream& file) {
    // Already verified 8-byte PNG signature; stream positioned at byte 8
    while (file.good()) {
        uint8_t chunkHeader[8];
        if (!file.read(reinterpret_cast<char*>(chunkHeader), 8)) break;

        uint32_t length = readU32(chunkHeader, 0, false);
        const char* type = reinterpret_cast<const char*>(chunkHeader + 4);

        if (std::memcmp(type, "eXIf", 4) == 0) {
            // Sanity cap: EXIF chunk > 16 MiB is ignored
            if (length >= 8 && length <= 16U * 1024U * 1024U) {
                std::vector<uint8_t> payload(length);
                if (file.read(reinterpret_cast<char*>(payload.data()), static_cast<std::streamsize>(length))) {
                    return parseTiffOrientation(payload.data(), length);
                }
            }
            return 1;
        }

        if (std::memcmp(type, "IEND", 4) == 0) {
            break;
        }

        // Skip chunk payload + 4-byte CRC
        file.seekg(static_cast<std::streamoff>(length) + 4, std::ios::cur);
    }
    return 1;
}

} // namespace exif_detail

inline int readExifOrientation(const std::string& filePath) {
    std::ifstream file(filePath, std::ios::binary);
    if (!file.is_open()) return 1;

    uint8_t sig[8] = {0};
    file.read(reinterpret_cast<char*>(sig), sizeof(sig));
    std::streamsize n = file.gcount();
    if (n < 2) return 1;

    // JPEG: FF D8
    if (sig[0] == 0xFF && sig[1] == 0xD8) {
        file.clear();
        file.seekg(2, std::ios::beg);
        return exif_detail::readJpegExifOrientation(file);
    }

    // PNG: 89 50 4E 47 0D 0A 1A 0A
    static constexpr uint8_t kPngSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (n == 8 && std::memcmp(sig, kPngSig, 8) == 0) {
        return exif_detail::readPngExifOrientation(file);
    }

    return 1;
}

// ---------------------------------------------------------
// RGBA Pixel Orientation Transform (EXIF 1..8)
// ---------------------------------------------------------

inline bool applyExifOrientationInPlace(
    unsigned char*& data,
    int& width,
    int& height,
    int orientation,
    const std::function<void(void*)>& freeFn = [](void* p) { std::free(p); }
) {
    if (!data || width <= 0 || height <= 0 || orientation <= 1 || orientation > 8) {
        return true;
    }

    const bool swapsDims = (orientation >= 5 && orientation <= 8);
    const int newWidth = swapsDims ? height : width;
    const int newHeight = swapsDims ? width : height;
    constexpr int bpp = 4;

    const size_t totalBytes = static_cast<size_t>(newWidth) * static_cast<size_t>(newHeight) * bpp;
    auto* out = static_cast<unsigned char*>(std::malloc(totalBytes));
    if (!out) return false;

    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            int nx = x;
            int ny = y;
            switch (orientation) {
                case 2: // Flip horizontal
                    nx = (width - 1) - x;
                    ny = y;
                    break;
                case 3: // Rotate 180 deg
                    nx = (width - 1) - x;
                    ny = (height - 1) - y;
                    break;
                case 4: // Flip vertical
                    nx = x;
                    ny = (height - 1) - y;
                    break;
                case 5: // Transpose (flip horizontal + rotate 90 CCW)
                    nx = y;
                    ny = x;
                    break;
                case 6: // Rotate 90 deg CW
                    nx = (height - 1) - y;
                    ny = x;
                    break;
                case 7: // Transverse (flip horizontal + rotate 90 CW)
                    nx = (height - 1) - y;
                    ny = (width - 1) - x;
                    break;
                case 8: // Rotate 90 deg CCW
                    nx = y;
                    ny = (width - 1) - x;
                    break;
                default:
                    break;
            }

            const size_t inIdx = (static_cast<size_t>(y) * width + x) * bpp;
            const size_t outIdx = (static_cast<size_t>(ny) * newWidth + nx) * bpp;
            out[outIdx + 0] = data[inIdx + 0];
            out[outIdx + 1] = data[inIdx + 1];
            out[outIdx + 2] = data[inIdx + 2];
            out[outIdx + 3] = data[inIdx + 3];
        }
    }

    freeFn(data);
    data = out;
    width = newWidth;
    height = newHeight;
    return true;
}

