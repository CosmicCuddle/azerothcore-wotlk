#pragma once

#include <cstddef>

// Test-only declarations for linking a real OpenSSL library without its
// development headers on the fixture host.
using EVP_PKEY = struct evp_pkey_st;
using EVP_PKEY_CTX = struct evp_pkey_ctx_st;
using EVP_MD_CTX = struct evp_md_ctx_st;
using EVP_MD = struct evp_md_st;
using ENGINE = struct engine_st;

extern "C"
{
int OBJ_sn2nid(char const* name);
EVP_PKEY* EVP_PKEY_new_raw_public_key(int type, ENGINE* e, unsigned char const* key, std::size_t len);
EVP_PKEY* EVP_PKEY_new_raw_private_key(int type, ENGINE* e, unsigned char const* key, std::size_t len);
int EVP_PKEY_get_raw_public_key(EVP_PKEY const* key, unsigned char* bytes, std::size_t* len);
void EVP_PKEY_free(EVP_PKEY* key);
EVP_MD_CTX* EVP_MD_CTX_new();
void EVP_MD_CTX_free(EVP_MD_CTX* context);
int EVP_DigestVerifyInit(EVP_MD_CTX*, EVP_PKEY_CTX**, EVP_MD const*, ENGINE*, EVP_PKEY*);
int EVP_DigestVerify(EVP_MD_CTX*, unsigned char const*, std::size_t, unsigned char const*, std::size_t);
int EVP_DigestSignInit(EVP_MD_CTX*, EVP_PKEY_CTX**, EVP_MD const*, ENGINE*, EVP_PKEY*);
int EVP_DigestSign(EVP_MD_CTX*, unsigned char*, std::size_t*, unsigned char const*, std::size_t);
}

#define EVP_PKEY_ED25519 OBJ_sn2nid("ED25519")
