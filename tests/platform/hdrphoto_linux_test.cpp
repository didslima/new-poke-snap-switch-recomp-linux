// SPDX-License-Identifier: MIT
// HDR photo copies on Linux (host/linux/photoexport_posix.cpp, runtime/nvn/hdrphoto_core.h): the pure conversion against reference values computed
// independently from the ST 2084 definition, and the written <name>.hdr.png checked chunk by chunk (CRCs, order, cICP/mDCv/cLLi, 16-bit RGB pixels).
// The SDR PNG must be written byte-identically whether or not the HDR copy is on.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "mods/photoexport_host.h"
#include "../../runtime/nvn/hdrphoto_core.h"

namespace fs = std::filesystem;
static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("CHECK FAILED line %d: %s\n", __LINE__, #c); g_fail++; } } while (0)

// Strong override of the weak default in photoexport_posix.cpp (the game binary has its own in nvn_hdr_posix.cpp).
static int g_hdrActive = 1;
static float g_paper = 200.f, g_peak = 1000.f, g_expand = 0.3f;
extern "C" int snap_hdr_photo_state(float* paper, float* peak, float* expand) {
  if (!g_hdrActive) return 0;
  *paper = g_paper; *peak = g_peak; *expand = g_expand;
  return 1;
}

static std::vector<uint8_t> slurp(const fs::path& p) {
  std::ifstream f(p, std::ios::binary);
  return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}
static uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
struct Chunk { std::string type; std::vector<uint8_t> data; bool crcOk; };
static bool parse_png(const std::vector<uint8_t>& png, std::vector<Chunk>& out) {
  static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  if (png.size() < 8 || std::memcmp(png.data(), sig, 8)) return false;
  size_t i = 8;
  while (i + 12 <= png.size()) {
    const uint32_t n = be32(&png[i]);
    if (i + 12 + n > png.size()) return false;
    Chunk c;
    c.type.assign((const char*)&png[i + 4], 4);
    c.data.assign(png.begin() + (std::ptrdiff_t)i + 8, png.begin() + (std::ptrdiff_t)(i + 8 + n));
    c.crcOk = snap_hdrphoto::crc32(&png[i + 4], 4 + n) == be32(&png[i + 8 + n]);
    out.push_back(std::move(c));
    i += 12 + n;
  }
  return i == png.size();
}
// zlib stream of stored blocks -> bytes (what photoexport_posix.cpp writes). Checks the Adler-32.
static bool unstore(const std::vector<uint8_t>& z, std::vector<uint8_t>& raw) {
  if (z.size() < 6 || z[0] != 0x78) return false;
  size_t i = 2;
  for (;;) {
    if (i + 5 > z.size() - 4) return false;
    const bool last = z[i] & 1;
    if ((z[i] & 6) != 0) return false;   // only stored blocks
    const uint32_t n = z[i + 1] | z[i + 2] << 8, nn = z[i + 3] | z[i + 4] << 8;
    if ((n ^ 0xFFFFu) != nn || i + 5 + n > z.size() - 4) return false;
    raw.insert(raw.end(), z.begin() + (std::ptrdiff_t)i + 5, z.begin() + (std::ptrdiff_t)(i + 5 + n));
    i += 5 + n;
    if (last) break;
  }
  uint32_t s1 = 1, s2 = 0;
  for (uint8_t b : raw) { s1 = (s1 + b) % 65521u; s2 = (s2 + s1) % 65521u; }
  return i + 4 == z.size() && be32(&z[i]) == ((s2 << 16) | s1);
}

int main() {
  using namespace snap_hdrphoto;
  // ---- pure core, against values computed independently (python, ST 2084 constants): PQ(0)=0, PQ(100)=33297, PQ(203)=38055, PQ(260)=39760, PQ(1000)=49271, PQ(10000)=65535
  CHECK(pq_oetf(0.f) < 1e-5f && std::lround(pq_oetf(0.f) * 65535.f) == 0);   // ST 2084 gives ~7e-7 at 0 nits: 0 in 16 bits
  CHECK(std::lround(pq_oetf(10000.f) * 65535.f) == 65535);
  CHECK(std::abs(std::lround(pq_oetf(203.f) * 65535.f) - 38055) <= 2);
  CHECK(std::abs(std::lround(pq_oetf(1000.f) * 65535.f) - 49271) <= 2);
  CHECK(rolloff(300.f, 1000.f) == 300.f);                                  // below the knee (750 nits) nothing changes
  CHECK(rolloff(5000.f, 1000.f) <= 1000.f && rolloff(5000.f, 1000.f) > 990.f && rolloff(900.f, 1000.f) > 750.f && rolloff(900.f, 1000.f) < 900.f);   // above it the curve bends toward the peak and never passes it
  {
    const uint8_t px[3 * 4] = {0, 0, 0, 255,  255, 255, 255, 255,  128, 128, 128, 255};   // black, white, mid grey (RGBA)
    std::vector<uint16_t> out; Stats st; Params pr;
    convert(px, 3, 1, false, pr, out, st);
    CHECK(out.size() == 9);
    CHECK(out[0] == 0 && out[1] == 0 && out[2] == 0);                           // black stays black
    CHECK(std::abs((int)out[3] - 39760) <= 2 && out[3] == out[4] && out[4] == out[5]);   // white: 200 nits paper x 1.3 expand gain = 260 nits, neutral
    CHECK(std::abs((int)out[6] - 27945) <= 2 && out[6] == out[7] && out[7] == out[8]);   // sRGB 128 = 43.2 nits, not lifted
    CHECK(st.maxCll > 255.f && st.maxCll < 265.f);
  }
  {   // BGRA input gives the same picture as RGBA with the red and blue bytes swapped
    const uint8_t rgba[4] = {200, 100, 50, 255}, bgra[4] = {50, 100, 200, 255};
    std::vector<uint16_t> a, b; Stats s1, s2; Params pr;
    convert(rgba, 1, 1, false, pr, a, s1); convert(bgra, 1, 1, true, pr, b, s2);
    CHECK(a == b);
  }

  // ---- the file written next to the SDR PNG
  const fs::path dir = fs::temp_directory_path() / "snap_hdrphoto_test";
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir, ec);
  const int W = 8, H = 4;
  std::vector<uint8_t> bgra(W * H * 4);
  for (int i = 0; i < W * H; i++) { bgra[i * 4 + 0] = (uint8_t)(i * 8); bgra[i * 4 + 1] = (uint8_t)(255 - i * 8); bgra[i * 4 + 2] = (uint8_t)(i * 7); bgra[i * 4 + 3] = 255; }
  const std::string sdrOff = (dir / "off.png").string(), sdrOn = (dir / "on.png").string();

  unsetenv("SNAP_HDR_PHOTOS");
  CHECK(snap_photoexport::host::write_png(sdrOff, W, H, bgra.data(), bgra.size()));
  CHECK(!fs::exists(dir / "off.hdr.png"));                                    // off by default: no extra file

  setenv("SNAP_HDR_PHOTOS", "1", 1);
  g_hdrActive = 0;
  CHECK(snap_photoexport::host::write_png((dir / "sdr_only.png").string(), W, H, bgra.data(), bgra.size()));
  CHECK(!fs::exists(dir / "sdr_only.hdr.png"));                               // wanted but HDR output is off: nothing written, SDR photo still saved

  g_hdrActive = 1;
  CHECK(snap_photoexport::host::write_png(sdrOn, W, H, bgra.data(), bgra.size()));
  CHECK(slurp(sdrOff) == slurp(sdrOn));                                       // the SDR file is byte-identical with the HDR copy on
  const fs::path hdrPath = dir / "on.hdr.png";
  CHECK(fs::exists(hdrPath));
  CHECK(!fs::exists(dir / "on.hdr.png.tmp") && !fs::exists(dir / "on.png.tmp"));   // temp files are gone

  std::vector<Chunk> ch;
  CHECK(parse_png(slurp(hdrPath), ch));
  bool allCrc = true; for (auto& c : ch) allCrc = allCrc && c.crcOk;
  CHECK(allCrc);
  CHECK(ch.size() == 6);
  if (ch.size() == 6) {
    CHECK(ch[0].type == "IHDR" && ch[1].type == "cICP" && ch[2].type == "mDCv" && ch[3].type == "cLLi" && ch[4].type == "IDAT" && ch[5].type == "IEND");
    CHECK(ch[0].data.size() == 13 && be32(&ch[0].data[0]) == (uint32_t)W && be32(&ch[0].data[4]) == (uint32_t)H && ch[0].data[8] == 16 && ch[0].data[9] == 2);
    CHECK(ch[1].data == (std::vector<uint8_t>{9, 16, 0, 1}));                  // BT.2020, PQ, RGB, full range
    CHECK(ch[2].data.size() == 24 && be32(&ch[2].data[16]) == 1000u * 10000u && be32(&ch[2].data[20]) == 1);   // mastering max = peak, min 0.0001 nit
    CHECK(ch[3].data.size() == 8 && be32(&ch[3].data[0]) > 0);                  // MaxCLL
    std::vector<uint8_t> raw;
    CHECK(unstore(ch[4].data, raw));
    CHECK(raw.size() == (size_t)H * (1 + W * 6));
    // The decoded pixels equal the converter's output for the same input.
    std::vector<uint16_t> want; Stats st; Params pr; pr.paper = g_paper; pr.peak = g_peak; pr.expand = g_expand;
    convert(bgra.data(), W, H, true, pr, want, st);
    bool same = raw.size() == (size_t)H * (1 + W * 6);
    for (int y = 0; same && y < H; y++) {
      same = raw[(size_t)y * (1 + W * 6)] == 0;                               // filter None
      for (int i = 0; same && i < W * 3; i++) {
        const uint8_t* p = &raw[(size_t)y * (1 + W * 6) + 1 + (size_t)i * 2];
        same = (uint16_t)(p[0] << 8 | p[1]) == want[(size_t)y * W * 3 + i];
      }
    }
    CHECK(same);
  }

  // A different peak reaches the file's mastering metadata.
  g_peak = 600.f;
  CHECK(snap_photoexport::host::write_png((dir / "p600.png").string(), W, H, bgra.data(), bgra.size()));
  { std::vector<Chunk> c2; CHECK(parse_png(slurp(dir / "p600.hdr.png"), c2) && c2.size() == 6 && be32(&c2[2].data[16]) == 600u * 10000u); }

  fs::remove_all(dir, ec);
  std::printf("hdrphoto_linux_test: %s\n", g_fail ? "FAILED" : "ok");
  return g_fail ? 1 : 0;
}
