#include <gtest/gtest.h>

#include <cstdio>
#include <cstring>
#include <string>

#include "mbedtls/base64.h"
#include "mbedtls/sha1.h"

namespace {

std::string hex(const unsigned char (&digest)[20]) {
  std::string out;
  char two[3];
  for (unsigned char byte : digest) {
    std::snprintf(two, sizeof two, "%02x", byte);
    out += two;
  }
  return out;
}

std::string sha1(const std::string& text) {
  unsigned char digest[20];
  EXPECT_EQ(mbedtls_sha1(reinterpret_cast<const unsigned char*>(text.data()), text.size(), digest), 0);
  return hex(digest);
}

}  // namespace

// FIPS 180 test vectors.
TEST(Sha1, EmptyInput) { EXPECT_EQ(sha1(""), "da39a3ee5e6b4b0d3255bfef95601890afd80709"); }

TEST(Sha1, Abc) { EXPECT_EQ(sha1("abc"), "a9993e364706816aba3e25717850c26c9cd0d89d"); }

TEST(Sha1, TwoBlocks) {
  EXPECT_EQ(sha1("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
            "84983e441c3bd26ebaae4aa1f95129e5e54670f1");
}

TEST(Sha1, MillionAsInPieces) {
  const std::string thousand(1000, 'a');
  mbedtls_sha1_context ctx;
  mbedtls_sha1_init(&ctx);
  ASSERT_EQ(mbedtls_sha1_starts(&ctx), 0);
  for (int i = 0; i < 1000; ++i) {
    ASSERT_EQ(mbedtls_sha1_update(&ctx, reinterpret_cast<const unsigned char*>(thousand.data()),
                                  thousand.size()),
              0);
  }
  unsigned char digest[20];
  ASSERT_EQ(mbedtls_sha1_finish(&ctx, digest), 0);
  mbedtls_sha1_free(&ctx);
  EXPECT_EQ(hex(digest), "34aa973cd4c4daa4f61eeb2bdbad27316534016f");
}

// RFC 6455's handshake example, as a WebSocket server answers it.
TEST(Sha1, WebSocketAccept) {
  const std::string key = "dGhlIHNhbXBsZSBub25jZQ==258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
  unsigned char digest[20];
  ASSERT_EQ(mbedtls_sha1(reinterpret_cast<const unsigned char*>(key.data()), key.size(), digest), 0);
  unsigned char encoded[32];
  size_t length = 0;
  ASSERT_EQ(mbedtls_base64_encode(encoded, sizeof encoded, &length, digest, sizeof digest), 0);
  EXPECT_EQ(std::string(reinterpret_cast<char*>(encoded), length), "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
}
