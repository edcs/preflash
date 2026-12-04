// SHA-1 as FIPS 180-4 defines it.
#include "mbedtls/sha1.h"

#include <cstring>

namespace {

uint32_t rotate(uint32_t value, int bits) { return value << bits | value >> (32 - bits); }

void block(mbedtls_sha1_context* ctx, const unsigned char* data) {
  uint32_t w[80];
  for (int i = 0; i < 16; ++i) {
    w[i] = uint32_t{data[4 * i]} << 24 | uint32_t{data[4 * i + 1]} << 16 |
           uint32_t{data[4 * i + 2]} << 8 | uint32_t{data[4 * i + 3]};
  }
  for (int i = 16; i < 80; ++i) w[i] = rotate(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
  uint32_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2], d = ctx->state[3],
           e = ctx->state[4];
  for (int i = 0; i < 80; ++i) {
    uint32_t f, k;
    if (i < 20) {
      f = (b & c) | (~b & d);
      k = 0x5a827999;
    } else if (i < 40) {
      f = b ^ c ^ d;
      k = 0x6ed9eba1;
    } else if (i < 60) {
      f = (b & c) | (b & d) | (c & d);
      k = 0x8f1bbcdc;
    } else {
      f = b ^ c ^ d;
      k = 0xca62c1d6;
    }
    const uint32_t next = rotate(a, 5) + f + e + k + w[i];
    e = d;
    d = c;
    c = rotate(b, 30);
    b = a;
    a = next;
  }
  ctx->state[0] += a;
  ctx->state[1] += b;
  ctx->state[2] += c;
  ctx->state[3] += d;
  ctx->state[4] += e;
}

}  // namespace

extern "C" {

void mbedtls_sha1_init(mbedtls_sha1_context* ctx) { std::memset(ctx, 0, sizeof *ctx); }

void mbedtls_sha1_free(mbedtls_sha1_context* ctx) {
  if (ctx) std::memset(ctx, 0, sizeof *ctx);
}

int mbedtls_sha1_starts(mbedtls_sha1_context* ctx) {
  ctx->state[0] = 0x67452301;
  ctx->state[1] = 0xefcdab89;
  ctx->state[2] = 0x98badcfe;
  ctx->state[3] = 0x10325476;
  ctx->state[4] = 0xc3d2e1f0;
  ctx->length = 0;
  return 0;
}

int mbedtls_sha1_update(mbedtls_sha1_context* ctx, const unsigned char* input, size_t ilen) {
  size_t used = ctx->length % 64;
  ctx->length += ilen;
  while (ilen > 0) {
    const size_t take = ilen < 64 - used ? ilen : 64 - used;
    std::memcpy(ctx->buffer + used, input, take);
    used += take;
    input += take;
    ilen -= take;
    if (used == 64) {
      block(ctx, ctx->buffer);
      used = 0;
    }
  }
  return 0;
}

int mbedtls_sha1_finish(mbedtls_sha1_context* ctx, unsigned char output[20]) {
  const uint64_t bits = ctx->length * 8;
  const unsigned char one = 0x80;
  mbedtls_sha1_update(ctx, &one, 1);
  const unsigned char zero = 0;
  while (ctx->length % 64 != 56) mbedtls_sha1_update(ctx, &zero, 1);
  unsigned char tail[8];
  for (int i = 0; i < 8; ++i) tail[i] = static_cast<unsigned char>(bits >> (56 - 8 * i));
  mbedtls_sha1_update(ctx, tail, 8);
  for (int i = 0; i < 5; ++i) {
    output[4 * i] = static_cast<unsigned char>(ctx->state[i] >> 24);
    output[4 * i + 1] = static_cast<unsigned char>(ctx->state[i] >> 16);
    output[4 * i + 2] = static_cast<unsigned char>(ctx->state[i] >> 8);
    output[4 * i + 3] = static_cast<unsigned char>(ctx->state[i]);
  }
  return 0;
}

int mbedtls_sha1(const unsigned char* input, size_t ilen, unsigned char output[20]) {
  mbedtls_sha1_context ctx;
  mbedtls_sha1_init(&ctx);
  mbedtls_sha1_starts(&ctx);
  mbedtls_sha1_update(&ctx, input, ilen);
  mbedtls_sha1_finish(&ctx, output);
  mbedtls_sha1_free(&ctx);
  return 0;
}

}  // extern "C"
