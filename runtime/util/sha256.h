// SPDX-License-Identifier: MIT
// Streaming SHA-256 (FIPS 180-4). Portable, no dependencies. Used to stage game inputs (host/linux/prepare_inputs_linux.cpp) and to verify
// downloaded updates (runtime/updater). Not constant time: it only ever hashes public data.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace snap_util {

class Sha256 {
 public:
  Sha256() { reset(); }
  void reset();
  void update(const void* data, size_t n);
  // Finishes the hash; the object must be reset() before it is used again.
  void finish(uint8_t out[32]);
  std::string finish_hex();

 private:
  void block(const uint8_t* p);
  uint32_t h_[8];
  uint8_t buf_[64];
  size_t buf_len_;
  uint64_t total_;
};

std::string sha256_hex(const void* data, size_t n);
// Hex of the file's SHA-256 and its size; false when the file cannot be read completely.
bool sha256_file(const std::string& path, std::string* hex, uint64_t* size);
// True for exactly 64 hex digits (either case).
bool is_sha256_hex(const std::string& s);

}  // namespace snap_util
