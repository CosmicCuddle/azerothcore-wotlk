#pragma once

#include <cstddef>

// Test declaration. The fixture links the real libcrypto SHA-256 implementation.
#define SHA256_DIGEST_LENGTH 32
extern "C" unsigned char* SHA256(unsigned char const* data, std::size_t size, unsigned char* digest);
