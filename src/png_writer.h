// ssx - Minimal stored-DEFLATE RGBA8 PNG writer shared by host diagnostics.

#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

namespace ssx {

inline uint32_t PngCrc32(const uint8_t* data, size_t len) noexcept {
  uint32_t crc = 0xFFFFFFFFu;
  for (size_t i = 0; i < len; ++i) {
    crc ^= data[i];
    for (int b = 0; b < 8; ++b) {
      crc = (crc >> 1) ^ (0xEDB88320u & (~(crc & 1u) + 1u));
    }
  }
  return ~crc;
}

inline void PngAppendBe32(std::vector<uint8_t>& dst, uint32_t v) {
  dst.push_back(uint8_t((v >> 24) & 0xFFu));
  dst.push_back(uint8_t((v >> 16) & 0xFFu));
  dst.push_back(uint8_t((v >> 8) & 0xFFu));
  dst.push_back(uint8_t(v & 0xFFu));
}

inline void PngAppendChunk(std::vector<uint8_t>& file_bytes, const char type[4],
                           const uint8_t* payload, size_t payload_size) {
  PngAppendBe32(file_bytes, uint32_t(payload_size));
  const size_t crc_start = file_bytes.size();
  file_bytes.insert(file_bytes.end(), type, type + 4);
  if (payload_size > 0) {
    file_bytes.insert(file_bytes.end(), payload, payload + payload_size);
  }
  const uint32_t crc = PngCrc32(file_bytes.data() + crc_start, 4 + payload_size);
  PngAppendBe32(file_bytes, crc);
}

inline bool WriteRgba8Png(const std::filesystem::path& path, uint32_t width, uint32_t height,
                          const uint8_t* rgba, size_t row_stride_bytes = 0) {
  if (width == 0 || height == 0 || !rgba) {
    return false;
  }
  const size_t row_bytes = size_t(width) * 4u;
  const size_t src_stride = row_stride_bytes ? row_stride_bytes : row_bytes;
  if (src_stride < row_bytes) {
    return false;
  }

  const size_t scanline_bytes = 1u + row_bytes;
  const size_t raw_bytes_total = scanline_bytes * size_t(height);
  std::vector<uint8_t> raw(raw_bytes_total);
  for (uint32_t y = 0; y < height; ++y) {
    uint8_t* row = raw.data() + size_t(y) * scanline_bytes;
    row[0] = 0;  // Filter type 0 (None)
    std::memcpy(row + 1, rgba + size_t(y) * src_stride, row_bytes);
  }

  // Uncompressed zlib stream (CMF=0x78, FLG=0x01) + stored DEFLATE blocks.
  std::vector<uint8_t> zlib_data;
  zlib_data.reserve(2u + raw_bytes_total + (raw_bytes_total / 65535u + 1u) * 5u + 4u);
  zlib_data.push_back(0x78);
  zlib_data.push_back(0x01);

  uint32_t s1 = 1u;
  uint32_t s2 = 0u;
  constexpr uint32_t kAdlerMod = 65521u;
  size_t pos = 0;
  while (pos < raw.size()) {
    const size_t chunk = std::min<size_t>(raw.size() - pos, 65535u);
    const bool is_last = (pos + chunk == raw.size());
    const uint16_t len = uint16_t(chunk);
    const uint16_t nlen = uint16_t(~len);
    zlib_data.push_back(is_last ? 0x01 : 0x00);
    zlib_data.push_back(uint8_t(len & 0xFFu));
    zlib_data.push_back(uint8_t((len >> 8) & 0xFFu));
    zlib_data.push_back(uint8_t(nlen & 0xFFu));
    zlib_data.push_back(uint8_t((nlen >> 8) & 0xFFu));
    zlib_data.insert(zlib_data.end(), raw.begin() + pos, raw.begin() + pos + chunk);
    for (size_t i = 0; i < chunk; ++i) {
      s1 = (s1 + raw[pos + i]) % kAdlerMod;
      s2 = (s2 + s1) % kAdlerMod;
    }
    pos += chunk;
  }
  PngAppendBe32(zlib_data, (s2 << 16) | s1);

  std::vector<uint8_t> png;
  png.reserve(64 + zlib_data.size());
  static constexpr uint8_t kSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  png.insert(png.end(), kSig, kSig + 8);

  uint8_t ihdr[13]{};
  ihdr[0] = uint8_t((width >> 24) & 0xFFu);
  ihdr[1] = uint8_t((width >> 16) & 0xFFu);
  ihdr[2] = uint8_t((width >> 8) & 0xFFu);
  ihdr[3] = uint8_t(width & 0xFFu);
  ihdr[4] = uint8_t((height >> 24) & 0xFFu);
  ihdr[5] = uint8_t((height >> 16) & 0xFFu);
  ihdr[6] = uint8_t((height >> 8) & 0xFFu);
  ihdr[7] = uint8_t(height & 0xFFu);
  ihdr[8] = 8;  // Bit depth
  ihdr[9] = 6;  // Color type: RGBA
  ihdr[10] = 0;
  ihdr[11] = 0;
  ihdr[12] = 0;
  PngAppendChunk(png, "IHDR", ihdr, sizeof(ihdr));
  PngAppendChunk(png, "IDAT", zlib_data.data(), zlib_data.size());
  PngAppendChunk(png, "IEND", nullptr, 0);

  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out.is_open()) {
    return false;
  }
  out.write(reinterpret_cast<const char*>(png.data()), std::streamsize(png.size()));
  return out.good();
}

}  // namespace ssx
