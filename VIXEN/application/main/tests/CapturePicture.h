#pragma once

#include <stb_image.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

namespace Vixen::App::Test {

struct DecodedPng {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> rgba;
};

inline DecodedPng DecodePng(const std::filesystem::path& path) {
    DecodedPng image;
    int channels = 0;
    stbi_uc* pixels = stbi_load(path.string().c_str(), &image.width, &image.height, &channels, 4);
    if (!pixels) return image;
    image.rgba.assign(pixels, pixels + static_cast<size_t>(image.width) * image.height * 4u);
    stbi_image_free(pixels);
    return image;
}

// Pixels that stand out from the picture's commonest colour by more than 8 levels in some channel.
// A black picture has none, and neither has any other flat one.
inline std::size_t CountPicturePixels(const DecodedPng& image) {
    std::unordered_map<uint32_t, std::size_t> counts;
    const auto colour = [&](std::size_t i) {
        return uint32_t(image.rgba[i]) | uint32_t(image.rgba[i + 1]) << 8 | uint32_t(image.rgba[i + 2]) << 16;
    };
    for (std::size_t i = 0; i + 3 < image.rgba.size(); i += 4) ++counts[colour(i)];
    if (counts.empty()) return 0;
    const uint32_t common = std::max_element(counts.begin(), counts.end(), [](const auto& a, const auto& b) {
        return a.second != b.second ? a.second < b.second : a.first < b.first;
    })->first;
    std::size_t pixels = 0;
    for (const auto& [value, count] : counts) {
        int difference = 0;
        for (int shift = 0; shift < 24; shift += 8)
            difference = std::max(difference, std::abs(int(value >> shift & 255u) - int(common >> shift & 255u)));
        if (difference > 8) pixels += count;
    }
    return pixels;
}

// Byte-identical repeats say nothing about content: two black pictures match. Every capture test asks
// this too. The interface must be hidden, since its panels alone would count as a picture.
inline bool ShowsPicture(const std::filesystem::path& path, std::string& error) {
    const DecodedPng image = DecodePng(path);
    const std::size_t total = image.rgba.size() / 4u;
    const std::size_t shown = CountPicturePixels(image);
    if (total != 0u && shown * 1000u >= total) return true;
    error = total == 0u ? "could not decode capture: " + path.string()
        : "capture is black or one flat colour (" + std::to_string(shown) + " of " + std::to_string(total) +
          " pixels stand out, need 1 in 1000): check that the camera sees lit geometry in " + path.string();
    return false;
}

}  // namespace Vixen::App::Test
