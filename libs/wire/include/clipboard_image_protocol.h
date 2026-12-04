#ifndef _CLIPBOARD_IMAGE_PROTOCOL_H_
#define _CLIPBOARD_IMAGE_PROTOCOL_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

#include "stream_names.h"

namespace crossdesk::clipboard_image {

inline constexpr uint32_t kVersion = 1;
inline constexpr std::size_t kHeaderBytes = 16;
inline constexpr std::size_t kChunkBytes = 32 * 1024;
inline constexpr std::size_t kMaxImageBytes = kMaxClipboardImageBytes;
inline constexpr unsigned char kPngSignature[8] = {
    0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};

inline uint32_t Read32(const char* data) {
  const auto* p = reinterpret_cast<const unsigned char*>(data);
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) |
         (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

inline void Write32(char* data, uint32_t value) {
  for (int i = 0; i < 4; ++i) data[i] = char(value >> (8 * i));
}

inline bool HasPngSignature(std::string_view bytes) {
  return bytes.size() >= sizeof(kPngSignature) &&
         std::memcmp(bytes.data(), kPngSignature, sizeof(kPngSignature)) == 0;
}

inline bool ValidPng(std::string_view bytes) {
  return bytes.size() >= sizeof(kPngSignature) &&
         bytes.size() <= kMaxImageBytes && HasPngSignature(bytes);
}

inline uint64_t HashBytes(std::string_view bytes) {
  uint64_t hash = 14695981039346656037ULL;
  for (unsigned char c : bytes) {
    hash ^= c;
    hash *= 1099511628211ULL;
  }
  return hash;
}

// Four little-endian uint32 fields: version, transfer ID, total bytes, offset.
inline std::string Frame(uint32_t transfer_id, uint32_t total_bytes,
                         uint32_t offset, std::string_view chunk) {
  std::string frame(kHeaderBytes, '\0');
  Write32(frame.data(), kVersion);
  Write32(frame.data() + 4, transfer_id);
  Write32(frame.data() + 8, total_bytes);
  Write32(frame.data() + 12, offset);
  frame.append(chunk);
  return frame;
}

template <typename Send>
bool SendImage(std::string_view png, uint32_t transfer_id, Send send,
               std::size_t chunk_limit = kChunkBytes) {
  if (!transfer_id || !ValidPng(png) || !chunk_limit) return false;
  const std::size_t chunk_size = std::min(kChunkBytes, chunk_limit);
  for (std::size_t offset = 0; offset < png.size(); offset += chunk_size) {
    const auto slice = png.substr(offset, chunk_size);
    if (!send(Frame(transfer_id, static_cast<uint32_t>(png.size()),
                    static_cast<uint32_t>(offset), slice))) {
      return false;
    }
  }
  return true;
}

// One bounded in-flight PNG image per ordered reliable channel. A new
// offset-zero frame supersedes any incomplete transfer.
class Assembler {
 public:
  std::string Receive(std::string_view frame) {
    if (frame.size() <= kHeaderBytes ||
        frame.size() > kHeaderBytes + kChunkBytes) {
      return Reset();
    }
    const uint32_t version = Read32(frame.data());
    const uint32_t id = Read32(frame.data() + 4);
    const uint32_t total = Read32(frame.data() + 8);
    const uint32_t offset = Read32(frame.data() + 12);
    const std::string_view payload = frame.substr(kHeaderBytes);
    if (version != kVersion || id == 0 || total < sizeof(kPngSignature) ||
        total > kMaxImageBytes || payload.empty() || offset > total ||
        payload.size() > total - offset) {
      return Reset();
    }
    if (offset == 0) {
      if (payload.size() >= sizeof(kPngSignature) && !HasPngSignature(payload)) {
        return Reset();
      }
      image_.clear();
      image_.reserve(total);
      id_ = id;
      total_ = total;
    }
    if (id != id_ || total != total_ || offset != image_.size()) {
      return Reset();
    }
    image_.append(payload);
    if (image_.size() < total_) return {};
    if (!ValidPng(image_)) return Reset();
    std::string completed = std::move(image_);
    Reset();
    return completed;
  }

  void Clear() { Reset(); }

 private:
  std::string Reset() {
    image_.clear();
    image_.shrink_to_fit();
    id_ = 0;
    total_ = 0;
    return {};
  }

  std::string image_;
  uint32_t id_ = 0;
  uint32_t total_ = 0;
};

}  // namespace crossdesk::clipboard_image

#endif  // _CLIPBOARD_IMAGE_PROTOCOL_H_
