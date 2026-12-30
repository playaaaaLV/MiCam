#pragma once
#include <array>

#include "util.h"

using Key = std::array<uint8_t, 32>;

void RandomBytes(void* p, size_t n);
Bytes Sha1(const std::string& s);
Bytes Sha256(const Bytes& b);

// RC4 with the first 1024 bytes of the key stream dropped, as Xiaomi's cloud uses it.
std::string Rc4Drop1024(const Bytes& key, const std::string& data);

Key X25519(const Key& scalar, const Key& point);
Key X25519Public(const Key& secret);
Key HSalsa20(const Key& key);  // zero input block, as in NaCl's crypto_box_beforenm
void ChaCha20(const Key& key, const uint8_t nonce[12], uint8_t* data, size_t n);  // counter starts at 0

struct KeyPair { Key secret, pub; };
KeyPair NewKeyPair();
Key SharedKey(const Key& peerPublic, const Key& secret);

// 8 random nonce bytes, then the ciphertext.
Bytes Seal(const Key& key, const uint8_t* p, size_t n);
Bytes Open(const Key& key, const uint8_t* p, size_t n);
