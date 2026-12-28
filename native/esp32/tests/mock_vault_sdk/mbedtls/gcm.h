#pragma once
// Host-only adapter to an independent OpenSSL AES-256-GCM implementation.
// Production compiles and links ESP-IDF's real Mbed TLS API.
#include <stddef.h>
#include <stdint.h>
#define MBEDTLS_CIPHER_ID_AES 1
#define MBEDTLS_GCM_ENCRYPT 1
typedef struct {uint8_t key[32];} mbedtls_gcm_context;
void mbedtls_gcm_init(mbedtls_gcm_context *c);
void mbedtls_gcm_free(mbedtls_gcm_context *c);
int mbedtls_gcm_setkey(mbedtls_gcm_context *c,int cipher,const unsigned char *key,unsigned bits);
int mbedtls_gcm_crypt_and_tag(mbedtls_gcm_context *c,int mode,size_t len,
  const unsigned char *iv,size_t ivlen,const unsigned char *aad,size_t aadlen,
  const unsigned char *input,unsigned char *output,size_t taglen,unsigned char *tag);
int mbedtls_gcm_auth_decrypt(mbedtls_gcm_context *c,size_t len,
  const unsigned char *iv,size_t ivlen,const unsigned char *aad,size_t aadlen,
  const unsigned char *tag,size_t taglen,const unsigned char *input,unsigned char *output);
