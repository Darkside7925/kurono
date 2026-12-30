// ed25519 signature verification (RFC 8032) and sha-512, freestanding, no libc, heap or mutable
// globals. verification only; signing happens on the build host. arithmetic follows TweetNaCl's
// small 16-limb layout.
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace Ed25519 {

struct Sha512 {
    uint64_t h[8];
    uint64_t lo, hi;      // message length in bits (128 bit counter)
    uint8_t  buf[128];
    uint32_t n;
};
void Sha512Init(Sha512* c);
void Sha512Update(Sha512* c, const void* data, size_t len);
void Sha512Final(Sha512* c, uint8_t out[64]);
void Sha512Once(const void* data, size_t len, uint8_t out[64]);

// true when sig (64 bytes) is a valid ed25519 signature of msg under pub (32
// bytes). rejects a malformed point, a non canonical S (S >= L) and an all zero
// or small order public key.
bool Verify(const uint8_t sig[64], const uint8_t* msg, size_t len, const uint8_t pub[32]);

// RFC 8032 section 7.1 vectors 1 and 2 + a flipped bit must fail.
bool SelfTest();

}  // namespace Ed25519
