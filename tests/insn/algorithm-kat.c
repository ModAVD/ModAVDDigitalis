/* SPDX-License-Identifier: Apache-2.0
 * Application-level known answers. No private inputs, no release dependencies.
 * Compare to published bytes, not to another build of this program.
 */
#include <openssl/evp.h>
#include <stdio.h>
#include <string.h>

static int nib(char c) {
    return c <= '9' ? c-'0' : c-'a'+10;
}
static size_t unhex(const char *s, unsigned char *out) {
    size_t i;
    for (i=0;s[2*i];i++) out[i]=(unsigned char)((nib(s[2*i])<<4)|nib(s[2*i+1]));
    return i;
}
static int same(const char *name,const unsigned char *out,size_t len,const char *hex) {
    unsigned char want[EVP_MAX_MD_SIZE];
    size_t expect=unhex(hex,want);
    printf("%s actual=",name);
    for (size_t i=0;i<len;i++) printf("%02x",out[i]);
    printf(" expected=%s\n",hex);
    return len==expect && !memcmp(out,want,len);
}
static int hash(const EVP_MD *md,const char *name,const char *hex) {
    unsigned char out[EVP_MAX_MD_SIZE]; unsigned int len=0;
    return EVP_Digest("abc",3,out,&len,md,NULL) && same(name,out,len,hex);
}
static int block(const EVP_CIPHER *cipher,const char *name,const char *key,
                 const char *input,const char *hex,int gcm) {
    unsigned char k[32],src[16],dst[48],tag[16],iv[12]={0};
    unhex(key,k); unhex(input,src);
    int n=0,last=0;
    EVP_CIPHER_CTX *ctx=EVP_CIPHER_CTX_new();
    int ok=ctx && EVP_EncryptInit_ex(ctx,cipher,NULL,k,gcm ? iv:NULL) &&
           EVP_CIPHER_CTX_set_padding(ctx,0) && EVP_EncryptUpdate(ctx,dst,&n,src,16) &&
           EVP_EncryptFinal_ex(ctx,dst+n,&last) && same(name,dst,(size_t)(n+last),hex);
    if (ok && gcm) ok=EVP_CIPHER_CTX_ctrl(ctx,EVP_CTRL_GCM_GET_TAG,16,tag) &&
                      same("GCM-TAG",tag,16,"ab6e47d42cec13bdf53a67b21257bddf");
    EVP_CIPHER_CTX_free(ctx);
    return ok;
}
int main(void) {
    int ok=1;
    /* FIPS 180-4, FIPS 202, the GB/T 32905-2016 / RFC 8998 SM3 example,
     * and GB/T 32907-2016 / draft-ribose-cfrg-sm4 test case 1. */
    ok &= hash(EVP_sha1(),"SHA-1","a9993e364706816aba3e25717850c26c9cd0d89d");
    ok &= hash(EVP_sha256(),"SHA-256","ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    ok &= hash(EVP_sha512(),"SHA-512",
      "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
      "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f");
    ok &= hash(EVP_sha3_256(),"SHA3-256","3a985da74fe225b2045c172d6bd390bd855f086e3e9d525b46bfe24511431532");
    ok &= hash(EVP_sm3(),"SM3","66c7f0f462eeedd9d1f2d46bdc10e4e24167c4875cf2f7a2297da02b8f4ba8e0");
    ok &= block(EVP_sm4_ecb(),"SM4","0123456789abcdeffedcba9876543210","0123456789abcdeffedcba9876543210",
                "681edf34d206965e86b3e94f536e4246",0);
    /* NIST SP 800-38D, AES-128-GCM, 96-bit zero IV, single zero block,
     * empty AAD. Tests the polynomial GHASH in addition to the ciphertext. */
    ok &= block(EVP_aes_128_gcm(),"AES-GCM","00000000000000000000000000000000","00000000000000000000000000000000",
                "0388dace60b6a392f328c2b971b2fe78",1);
    return !ok;
}
