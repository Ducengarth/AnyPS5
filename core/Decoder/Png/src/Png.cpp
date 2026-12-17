#include "Decoder/Png.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <climits>
#include <cstddef>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include "zlib.h"

#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#include "stb_image.h"

namespace Decoder::Png {

namespace {

constexpr std::array<std::uint8_t, 8> SIGNATURE = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
constexpr std::size_t CHUNK_OVERHEAD = 12;
constexpr std::size_t IHDR_SIZE = 13;
constexpr std::uint32_t MAX_DIMENSION = 0x7FFFFFFF;
constexpr std::uint8_t FILTER_TYPE_COUNT = 5;
constexpr std::size_t FILTER_COST_BLOCK = 128;
constexpr std::array<std::uint8_t, 5> COLOR_TYPE_BY_CHANNELS = {0, 0, 4, 2, 6};

std::uint32_t readBigEndian32(const std::uint8_t* bytes) {
    return static_cast<std::uint32_t>(bytes[0]) << 24 | static_cast<std::uint32_t>(bytes[1]) << 16
        | static_cast<std::uint32_t>(bytes[2]) << 8 | static_cast<std::uint32_t>(bytes[3]);
}

bool isChunkType(const std::uint8_t* bytes, const char* type) {
    return std::equal(bytes, bytes + 4, type);
}

std::optional<std::uint16_t> readGrayscaleTransparencyKey(std::span<const std::uint8_t> png) {
    std::size_t offset = SIGNATURE.size();
    if (png.size() < offset || !std::equal(SIGNATURE.begin(), SIGNATURE.end(), png.begin())) return std::nullopt;
    std::optional<std::uint16_t> key;
    while (png.size() - offset >= CHUNK_OVERHEAD) {
        const std::uint32_t length = readBigEndian32(&png[offset]);
        const std::uint8_t* type = &png[offset + 4];
        if (length > png.size() - offset - CHUNK_OVERHEAD) return std::nullopt;
        if (isChunkType(type, "tRNS")) {
            if (length != 2) return std::nullopt;
            key = static_cast<std::uint16_t>(png[offset + 8] << 8 | png[offset + 9]);
        }
        if (isChunkType(type, "IDAT") || isChunkType(type, "IEND")) return key;
        offset += CHUNK_OVERHEAD + length;
    }
    return std::nullopt;
}

void repairGrayscaleTransparency(const Header& header, std::span<const std::uint8_t> png, Image& image) {
    if (header.colorType != ColorType::Grayscale || !header.hasTransparency) return;
    if (header.bitDepth != 1 && header.bitDepth != 2 && header.bitDepth != 4) return;
    const std::optional<std::uint16_t> key = readGrayscaleTransparencyKey(png);
    if (!key.has_value()) return;
    const std::uint16_t mask = static_cast<std::uint16_t>((1u << header.bitDepth) - 1);
    if ((*key & 0xFF) == (*key & mask)) return;
    const std::uint8_t transparent = static_cast<std::uint8_t>((*key & mask) * (255u / mask));
    for (std::size_t offset = 3; offset < image.pixels.size(); offset += 4) {
        image.pixels[offset] = static_cast<std::uint8_t>(image.pixels[offset - 3] == transparent ? 0 : 255);
    }
}

bool isValidFormat(std::uint8_t bitDepth, std::uint8_t colorType) {
    switch (colorType) {
    case 0:
        return bitDepth == 1 || bitDepth == 2 || bitDepth == 4 || bitDepth == 8 || bitDepth == 16;
    case 3:
        return bitDepth == 1 || bitDepth == 2 || bitDepth == 4 || bitDepth == 8;
    case 2:
    case 4:
    case 6:
        return bitDepth == 8 || bitDepth == 16;
    default:
        return false;
    }
}

void appendBigEndian32(std::vector<std::uint8_t>& output, std::uint32_t value) {
    const std::array<std::uint8_t, 4> bytes = {
        static_cast<std::uint8_t>(value >> 24),
        static_cast<std::uint8_t>(value >> 16),
        static_cast<std::uint8_t>(value >> 8),
        static_cast<std::uint8_t>(value),
    };
    output.insert(output.end(), bytes.begin(), bytes.end());
}

std::uint32_t chunkCrc(std::span<const std::uint8_t> typeAndData) {
    return static_cast<std::uint32_t>(crc32_z(0u, typeAndData.data(), typeAndData.size()));
}

void appendChunk(std::vector<std::uint8_t>& output, const char* type, std::span<const std::uint8_t> data) {
    appendBigEndian32(output, static_cast<std::uint32_t>(data.size()));
    const std::size_t checkedFrom = output.size();
    output.insert(output.end(), type, type + 4);
    output.insert(output.end(), data.begin(), data.end());
    const auto crc = chunkCrc(std::span(output).subspan(checkedFrom));
    appendBigEndian32(output, crc);
}

std::uint8_t byteCost(std::uint8_t value) {
    const auto negated = static_cast<std::uint8_t>(0u - value);
    return value < negated ? value : negated;
}

int paethPredictor(int left, int up, int upLeft) {
    const int dLeft = up - upLeft;
    const int dUp = left - upLeft;
    const int pa = std::abs(dLeft);
    const int pb = std::abs(dUp);
    const int pc = std::abs(dLeft + dUp);
    if (pa <= pb && pa <= pc) return left;
    return pb <= pc ? up : upLeft;
}

template<bool Score>
std::uint64_t filterRow(const std::uint8_t* row, const std::uint8_t* previousRow, std::size_t rowSize, std::size_t pixelSize,
                        std::uint8_t filterType, std::uint8_t* dst, std::uint64_t bestCost) {
    std::uint64_t cost = 0;
    auto writeRange = [&](std::size_t start, std::size_t end, auto predict) {
        if constexpr (!Score) {
            for (std::size_t i = start; i < end; ++i) dst[i] = static_cast<std::uint8_t>(row[i] - predict(i));
        } else {
            for (std::size_t block = start; block < end && cost < bestCost; block += FILTER_COST_BLOCK) {
                const auto limit = std::min(block + FILTER_COST_BLOCK, end);
                unsigned blockCost = 0;
                for (std::size_t i = block; i < limit; ++i) {
                    const auto value = static_cast<std::uint8_t>(row[i] - predict(i));
                    dst[i] = value;
                    blockCost += byteCost(value);
                }
                cost += blockCost;
            }
        }
    };
    const auto zero = [](std::size_t) { return 0; };
    const auto left = [&](std::size_t i) { return row[i - pixelSize]; };
    const auto up = [&](std::size_t i) { return previousRow[i]; };
    if (!previousRow) {
        if (filterType == 2) filterType = 0;
        if (filterType == 4) filterType = 1;
    }
    switch (filterType) {
    case 0:
        if constexpr (Score) writeRange(0, rowSize, zero);
        else std::copy_n(row, rowSize, dst);
        break;
    case 1:
        writeRange(0, pixelSize, zero);
        writeRange(pixelSize, rowSize, left);
        break;
    case 2:
        writeRange(0, rowSize, up);
        break;
    case 3:
        if (previousRow) {
            writeRange(0, pixelSize, [&](std::size_t i) { return up(i) >> 1; });
            writeRange(pixelSize, rowSize, [&](std::size_t i) { return (left(i) + up(i)) >> 1; });
        } else {
            writeRange(0, pixelSize, zero);
            writeRange(pixelSize, rowSize, [&](std::size_t i) { return left(i) >> 1; });
        }
        break;
    case 4:
        writeRange(0, pixelSize, up);
        writeRange(pixelSize, rowSize, [&](std::size_t i) { return paethPredictor(left(i), up(i), up(i - pixelSize)); });
        break;
    }
    return cost;
}

}  // namespace

std::optional<Header> ParseHeader(std::span<const std::uint8_t> png) {
    const std::size_t firstChunk = SIGNATURE.size();
    if (png.size() < firstChunk + CHUNK_OVERHEAD + IHDR_SIZE) return std::nullopt;
    if (!std::equal(SIGNATURE.begin(), SIGNATURE.end(), png.begin())) return std::nullopt;
    if (readBigEndian32(&png[firstChunk]) != IHDR_SIZE || !isChunkType(&png[firstChunk + 4], "IHDR")) return std::nullopt;

    const std::uint8_t* ihdr = &png[firstChunk + 8];
    Header header{};
    header.width = readBigEndian32(ihdr);
    header.height = readBigEndian32(ihdr + 4);
    header.bitDepth = ihdr[8];
    header.colorType = static_cast<ColorType>(ihdr[9]);
    header.interlaced = ihdr[12] == 1;
    if (header.width == 0 || header.height == 0 || header.width > MAX_DIMENSION || header.height > MAX_DIMENSION) return std::nullopt;
    if (!isValidFormat(ihdr[8], ihdr[9]) || ihdr[10] != 0 || ihdr[11] != 0 || ihdr[12] > 1) return std::nullopt;

    std::size_t offset = firstChunk + CHUNK_OVERHEAD + IHDR_SIZE;
    while (png.size() - offset >= CHUNK_OVERHEAD) {
        const std::uint32_t length = readBigEndian32(&png[offset]);
        const std::uint8_t* type = &png[offset + 4];
        if (length > png.size() - offset - CHUNK_OVERHEAD) break;
        if (isChunkType(type, "tRNS")) header.hasTransparency = true;
        if (isChunkType(type, "tRNS") || isChunkType(type, "IDAT") || isChunkType(type, "IEND")) break;
        offset += CHUNK_OVERHEAD + length;
    }
    return header;
}

std::optional<Image> Decode(std::span<const std::uint8_t> png) {
    if (png.empty() || png.size() > INT_MAX) return std::nullopt;

    int width = 0;
    int height = 0;
    int channels = 0;
    const std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> decoded(
        stbi_load_from_memory(png.data(), static_cast<int>(png.size()), &width, &height, &channels, 4), stbi_image_free);
    if (!decoded) return std::nullopt;

    Image image{static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height), {}};
    image.pixels.assign(decoded.get(), decoded.get() + static_cast<std::size_t>(image.width) * image.height * 4);
    const std::optional<Header> header = ParseHeader(png);
    if (header.has_value()) repairGrayscaleTransparency(*header, png, image);
    return image;
}

std::vector<std::uint16_t> DecodeRgba16(std::span<const std::uint8_t> png) {
    if (png.empty() || png.size() > INT_MAX) return {};
    const auto header = ParseHeader(png);
    if (!header || header->bitDepth != 16) return {};
    int width = 0;
    int height = 0;
    const std::unique_ptr<stbi_us, decltype(&stbi_image_free)> decoded(
        stbi_load_16_from_memory(png.data(), static_cast<int>(png.size()), &width, &height, nullptr, 4),
        stbi_image_free);
    if (!decoded || width != static_cast<int>(header->width) || height != static_cast<int>(header->height)) return {};
    return {decoded.get(), decoded.get() + static_cast<std::size_t>(width) * height * 4};
}

bool CheckChunkCrc(std::span<const std::uint8_t> typeAndData, std::uint32_t expected) {
    return chunkCrc(typeAndData) == expected;
}

std::vector<std::uint8_t> Encode(std::span<const std::uint8_t> pixels, std::uint32_t width, std::uint32_t height,
                                 std::uint32_t channels, EncodeOptions options) {
    if (channels < 1 || channels > 4) throw std::invalid_argument("Png::Encode: channels must be 1-4");
    if (options.compressionLevel < 0 || options.compressionLevel > 9 || options.filters == 0 || (options.filters & ~FILTER_ALL) != 0) {
        throw std::invalid_argument("Png::Encode: unsupported options");
    }
    if (options.bitDepth != 8 && options.bitDepth != 16)
        throw std::invalid_argument("Png::Encode: unsupported sample depth");
    const std::uint32_t pixelSize = channels * (options.bitDepth / 8);
    const std::uint64_t rowSize = static_cast<std::uint64_t>(width) * pixelSize;
    if (width == 0 || height == 0 || rowSize > INT_MAX || (rowSize + 1) * height > INT_MAX) {
        throw std::invalid_argument("Png::Encode: unsupported image size");
    }
    if (pixels.size() < rowSize * height) {
        throw std::invalid_argument("Png::Encode: pixel buffer is too small");
    }

    const std::size_t filteredSize = static_cast<std::size_t>((rowSize + 1) * height);
    const auto filtered = std::make_unique_for_overwrite<std::uint8_t[]>(filteredSize);
    const bool singleFilter = std::has_single_bit(options.filters);
    const auto firstFilter = static_cast<std::uint8_t>(std::countr_zero(options.filters));
    const auto candidate = singleFilter ? nullptr : std::make_unique_for_overwrite<std::uint8_t[]>(rowSize);
    for (std::uint32_t y = 0; y < height; ++y) {
        const auto* row = pixels.data() + rowSize * y;
        const auto* previousRow = y == 0 ? nullptr : row - rowSize;
        auto* filteredRow = filtered.get() + (rowSize + 1) * y;
        filteredRow[0] = firstFilter;
        if (singleFilter) {
            filterRow<false>(row, previousRow, rowSize, pixelSize, firstFilter, filteredRow + 1, UINT64_MAX);
            continue;
        }
        auto bestCost = filterRow<true>(row, previousRow, rowSize, pixelSize, firstFilter, filteredRow + 1, UINT64_MAX);
        for (std::uint8_t type = firstFilter + 1; type < FILTER_TYPE_COUNT && bestCost != 0; ++type) {
            if ((options.filters & (1u << type)) == 0) continue;
            const auto cost = filterRow<true>(row, previousRow, rowSize, pixelSize, type, candidate.get(), bestCost);
            if (cost >= bestCost) continue;
            bestCost = cost;
            filteredRow[0] = type;
            std::copy_n(candidate.get(), rowSize, filteredRow + 1);
        }
    }

    const auto inputSize = static_cast<uLong>(filteredSize);
    uLongf compressedSize = compressBound(inputSize);
    const auto compressed = std::make_unique_for_overwrite<std::uint8_t[]>(compressedSize);
    if (compress2(compressed.get(), &compressedSize, filtered.get(), inputSize, options.compressionLevel) != Z_OK) {
        throw std::runtime_error("Png::Encode: encoding failed");
    }
    if (compressedSize > INT_MAX) throw std::runtime_error("Png::Encode: PNG chunk is too large");

    const std::array<std::uint8_t, IHDR_SIZE> header = {
        static_cast<std::uint8_t>(width >> 24),
        static_cast<std::uint8_t>(width >> 16),
        static_cast<std::uint8_t>(width >> 8),
        static_cast<std::uint8_t>(width),
        static_cast<std::uint8_t>(height >> 24),
        static_cast<std::uint8_t>(height >> 16),
        static_cast<std::uint8_t>(height >> 8),
        static_cast<std::uint8_t>(height),
        options.bitDepth,
        COLOR_TYPE_BY_CHANNELS[channels],
        0,
        0,
        0,
    };

    const std::size_t bkgdSize = options.whiteBackground ? (CHUNK_OVERHEAD + (channels < 3 ? 2u : 6u)) : 0u;
    std::vector<std::uint8_t> output;
    output.reserve(SIGNATURE.size() + 3 * CHUNK_OVERHEAD + IHDR_SIZE + bkgdSize + static_cast<std::size_t>(compressedSize));
    output.insert(output.end(), SIGNATURE.begin(), SIGNATURE.end());
    appendChunk(output, "IHDR", header);
    if (options.whiteBackground) {
        const auto high = static_cast<std::uint8_t>(options.bitDepth == 16 ? 255 : 0);
        const std::array<std::uint8_t, 6> background{high, 255, high, 255, high, 255};
        appendChunk(output, "bKGD", std::span(background).first(channels < 3 ? 2 : 6));
    }
    appendChunk(output, "IDAT", std::span<const std::uint8_t>(compressed.get(), static_cast<std::size_t>(compressedSize)));
    appendChunk(output, "IEND", {});
    return output;
}

}  // namespace Decoder::Png
