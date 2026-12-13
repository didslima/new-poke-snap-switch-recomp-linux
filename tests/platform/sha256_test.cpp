// SPDX-License-Identifier: MIT
// SHA-256 against the FIPS 180-4 / NIST vectors, with the boundary lengths where padding changes shape (55, 56, 63, 64, 65 bytes).
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../../runtime/util/sha256.h"

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); g_fail++; } } while (0)

static std::string h(const std::string &s) { return snap_util::sha256_hex(s.data(), s.size()); }

int main() {
    using snap_util::Sha256;
    CHECK(h("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    CHECK(h("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(h("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") == "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    CHECK(h("abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu") ==
          "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1");
    CHECK(h(std::string(1000000, 'a')) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
    // Known digests at the padding boundaries (computed with the reference implementation of Python's hashlib).
    CHECK(h(std::string(55, 'a')) == "9f4390f8d30c2dd92ec9f095b65e2b9ae9b0a925a5258e241c9f1e910f734318");
    CHECK(h(std::string(56, 'a')) == "b35439a4ac6f0948b6d6f9e3c6af0f5f590ce20f1bde7090ef7970686ec6738a");
    CHECK(h(std::string(63, 'a')) == "7d3e74a05d7db15bce4ad9ec0658ea98e3f06eeecf16b4c6fff2da457ddc2f34");
    CHECK(h(std::string(64, 'a')) == "ffe054fe7ae0cb6dc65c3af9b61d5209f439851db43d0ba5997337df154668eb");
    CHECK(h(std::string(65, 'a')) == "635361c48bb9eab14198e76ea8ab7f1a41685d6ad62aa9146d301d4f17eb0ae0");

    // Feeding the same bytes in odd pieces gives the same digest.
    std::string big(100003, 0);
    for (size_t i = 0; i < big.size(); i++) big[i] = (char)(i * 131 + 7);
    const std::string whole = h(big);
    for (size_t step : {1u, 3u, 63u, 64u, 65u, 1000u}) {
        Sha256 s;
        for (size_t off = 0; off < big.size(); off += step) s.update(big.data() + off, std::min(step, big.size() - off));
        CHECK(s.finish_hex() == whole);
    }
    // reset() makes the object reusable.
    Sha256 s;
    s.update("abc", 3);
    (void)s.finish_hex();
    s.reset();
    s.update("abc", 3);
    CHECK(s.finish_hex() == h("abc"));

    CHECK(snap_util::is_sha256_hex(h("x")));
    CHECK(!snap_util::is_sha256_hex(std::string(63, 'a')));
    CHECK(!snap_util::is_sha256_hex(std::string(64, 'g')));
    CHECK(snap_util::is_sha256_hex(std::string(64, 'F')));

    // sha256_file: reads a real file, refuses a missing one.
    const char *path = "sha256_test.tmp";
    std::FILE *f = std::fopen(path, "wb");
    std::fwrite("abc", 1, 3, f);
    std::fclose(f);
    std::string hex; uint64_t size = 0;
    CHECK(snap_util::sha256_file(path, &hex, &size) && size == 3 && hex == h("abc"));
    std::remove(path);
    CHECK(!snap_util::sha256_file("no such file.bin", &hex, &size));

    std::printf("sha256_test: %s\n", g_fail ? "FAILED" : "ok");
    return g_fail ? 1 : 0;
}
