#include <arpa/inet.h>
#include <string.h>
#include "log_util.h"
#include "md5.h"
#include <stdlib.h>

static const char *g_hex_hash = "0123456789ABCDEF";

void md5_to_string(const char * buffer, int bufLen, char * md5)
{
    unsigned char md5Buf[16];
    mbedtls_md5((const unsigned char *)buffer, bufLen, md5Buf);
    int i = 0;
    for(; i < 32; i+=2)
    {
        md5[i] = g_hex_hash[md5Buf[i >> 1] >> 4];
        md5[i+1] = g_hex_hash[md5Buf[i >> 1] & 0xF];
    }
}

int aos_base64_encode(const unsigned char *in, int inLen, char *out)
{
    static const char *ENC =
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

    char *original_out = out;

    while (inLen) {
        // first 6 bits of char 1
        *out++ = ENC[*in >> 2];
        if (!--inLen) {
            // last 2 bits of char 1, 4 bits of 0
            *out++ = ENC[(*in & 0x3) << 4];
            *out++ = '=';
            *out++ = '=';
            break;
        }
        // last 2 bits of char 1, first 4 bits of char 2
        *out++ = ENC[((*in & 0x3) << 4) | (*(in + 1) >> 4)];
        in++;
        if (!--inLen) {
            // last 4 bits of char 2, 2 bits of 0
            *out++ = ENC[(*in & 0xF) << 2];
            *out++ = '=';
            break;
        }
        // last 4 bits of char 2, first 2 bits of char 3
        *out++ = ENC[((*in & 0xF) << 2) | (*(in + 1) >> 6)];
        in++;
        // last 6 bits of char 3
        *out++ = ENC[*in & 0x3F];
        in++, inLen--;
    }

    return (int)(out - original_out);
}

static void hmac_sha256(uint8_t digest[32], const uint8_t *key, uint32_t key_len, const uint8_t *msg, uint32_t msg_len)
{
    uint8_t k_ipad[64];
    uint8_t k_opad[64];
    uint8_t tk[32];
    sha256_context ctx;
    uint32_t i;

    if (key_len > 64)
    {
        sha256_starts(&ctx);
        sha256_update(&ctx, (uint8 *)key, (uint32)key_len);
        sha256_finish(&ctx, tk);
        key = tk;
        key_len = 32;
    }

    memset(k_ipad, 0x36, sizeof(k_ipad));
    memset(k_opad, 0x5c, sizeof(k_opad));
    for (i = 0; i < key_len; i++)
    {
        k_ipad[i] ^= key[i];
        k_opad[i] ^= key[i];
    }

    sha256_starts(&ctx);
    sha256_update(&ctx, k_ipad, 64);
    if (msg_len > 0)
    {
        sha256_update(&ctx, (uint8 *)msg, (uint32)msg_len);
    }
    sha256_finish(&ctx, digest);

    sha256_starts(&ctx);
    sha256_update(&ctx, k_opad, 64);
    sha256_update(&ctx, digest, 32);
    sha256_finish(&ctx, digest);
}

int signature_to_base64(const char * sig, int sigLen, const char * key, int keyLen, char * base64)
{
    unsigned char sha256Buf[32];
    uint32_t uKeyLen = keyLen > 0 ? (uint32_t)keyLen : 0;
    uint32_t uSigLen = sigLen > 0 ? (uint32_t)sigLen : 0;
    hmac_sha256(sha256Buf, (const uint8_t *)key, uKeyLen, (const uint8_t *)sig, uSigLen);
    return aos_base64_encode((const unsigned char *)sha256Buf, 32, base64);
}

void sha256_to_hex_string(uint8_t hash[32], char hex_str[65]) {
    const char hex_digits[] = "0123456789abcdef";
    int i;
    for (i = 0; i < 32; ++i) {
        hex_str[i * 2] = hex_digits[(hash[i] >> 4) & 0x0F];
        hex_str[i * 2 + 1] = hex_digits[hash[i] & 0x0F];
    }
    hex_str[64] = '\0'; // Null-terminate the string
}

char *sha256_hash_to_hex(const char *input, uint32 length) {
    if (!input) {
        return NULL;
    }

    sha256_context ctx;
    uint8_t hash[32];
    char *output = (char*)malloc(65); // 64 chars for hex + 1 for '\0'
    if (output == NULL) {
        return NULL; // Allocation failed
    }

    sha256_starts(&ctx);
    sha256_update(&ctx, (uint8_t *)input, length);
    sha256_finish(&ctx, hash);

    sha256_to_hex_string(hash, output);

    return output;
}