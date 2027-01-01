/* The four BoringSSL calls of real.c that OpenSSL only has behind EVP. */
#include <openssl/evp.h>
#include <string.h>
typedef unsigned char u8;
void ED25519_keypair_from_seed(u8* pub, u8* priv, const u8* seed) {
  EVP_PKEY* k = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, 0, seed, 32); size_t n = 32;
  EVP_PKEY_get_raw_public_key(k, pub, &n); EVP_PKEY_free(k); memcpy(priv, seed, 32); memcpy(priv + 32, pub, 32);
}
int ED25519_sign(u8* sig, const u8* m, size_t len, const u8* priv) {
  EVP_PKEY* k = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, 0, priv, 32); EVP_MD_CTX* c = EVP_MD_CTX_new(); size_t n = 64;
  int ok = EVP_DigestSignInit(c, 0, 0, 0, k) == 1 && EVP_DigestSign(c, sig, &n, m, len) == 1; EVP_MD_CTX_free(c); EVP_PKEY_free(k); return ok;
}
int ED25519_verify(const u8* m, size_t len, const u8* sig, const u8* pub) {
  EVP_PKEY* k = EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, 0, pub, 32); EVP_MD_CTX* c = EVP_MD_CTX_new();
  int ok = EVP_DigestVerifyInit(c, 0, 0, 0, k) == 1 && EVP_DigestVerify(c, sig, 64, m, len) == 1; EVP_MD_CTX_free(c); EVP_PKEY_free(k); return ok;
}
int X25519(u8* out, const u8* priv, const u8* pub) {
  EVP_PKEY *a = EVP_PKEY_new_raw_private_key(EVP_PKEY_X25519, 0, priv, 32), *b = EVP_PKEY_new_raw_public_key(EVP_PKEY_X25519, 0, pub, 32);
  EVP_PKEY_CTX* c = EVP_PKEY_CTX_new(a, 0); size_t n = 32;
  int ok = EVP_PKEY_derive_init(c) == 1 && EVP_PKEY_derive_set_peer(c, b) == 1 && EVP_PKEY_derive(c, out, &n) == 1;
  EVP_PKEY_CTX_free(c); EVP_PKEY_free(a); EVP_PKEY_free(b); return ok;
}
