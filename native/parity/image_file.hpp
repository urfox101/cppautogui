#pragma once
// Template image loading for locate/click_image. Port of rsautogui
// Screenshot::load (src/types.rs) and cli::scaled_template (cli/mod.rs).
//
// rsautogui builds the `image` crate with exactly the png, jpeg and bmp
// decoders, so those are the formats accepted here; the format is detected
// from the file content, not the extension. A ".ppm" file that no decoder
// accepts falls back to the SDK's PPM reader, as in Rust.

#include <autogui/types.hpp>

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>

namespace cppautogui::native::parity {

enum class ImageFormat { Png, Jpeg, Bmp, Unknown };

// Detects a supported container from the leading bytes.
[[nodiscard]] ImageFormat sniff_image_format(std::span<const std::uint8_t> bytes) noexcept;

// Decodes PNG/JPEG/BMP bytes (through WIC) to 8-bit RGB with alpha dropped,
// the same conversion as image::DynamicImage::to_rgb8. Throws
// autogui::Error(Screenshot, "<reason>") on any failure.
[[nodiscard]] autogui::Screenshot decode_image_bytes(std::span<const std::uint8_t> bytes);

// Screenshot::load: reads and decodes `path`. Errors: Io for an unreadable
// file, Screenshot for an undecodable one.
[[nodiscard]] autogui::Screenshot load_image_file(const std::filesystem::path& path);

// image::imageops::resize with FilterType::Triangle on an RGB image.
[[nodiscard]] autogui::Screenshot resize_triangle(const autogui::Screenshot& source,
                                                  std::uint32_t width, std::uint32_t height);

// cli::scaled_template: scale must be within 0.1..=4.0 (InvalidArgument
// "scale must be between 0.1 and 4.0"); 1.0 returns the image unchanged.
[[nodiscard]] autogui::Screenshot scaled_template(const std::filesystem::path& path, double scale);

// Same as scaled_template for an already decoded image.
[[nodiscard]] autogui::Screenshot scale_image(const autogui::Screenshot& image, double scale);

} // namespace cppautogui::native::parity
