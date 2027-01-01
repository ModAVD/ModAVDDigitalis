// Real ARM64 library code (zlib, SQLite, BoringSSL, bionic) from the component's guest libraries.
// Usage: real [trials] [filter]; prints "<name> <best ns> <median ns> <checksum>".
typedef unsigned char u8; typedef unsigned int u32; typedef unsigned long u64; typedef unsigned long size_t;
typedef struct sqlite3 sqlite3; typedef struct sqlite3_stmt sqlite3_stmt;
int printf(const char*, ...); int snprintf(char*, size_t, const char*, ...); void exit(int); int fflush(void*);
void *malloc(size_t), *memcpy(void*, const void*, size_t), *memset(void*, int, size_t), *memmove(void*, const void*, size_t); void free(void*);
int memcmp(const void*, const void*, size_t), strcmp(const char*, const char*); size_t strlen(const char*); char* strstr(const char*, const char*);
double strtod(const char*, char**); long strtol(const char*, char**, int); void qsort(void*, size_t, size_t, int (*)(const void*, const void*));
struct ts { long s, n; }; int clock_gettime(int, struct ts*);
float sinf(float), cosf(float), powf(float, float), atan2f(float, float), expf(float); double sin(double), exp(double), log(double);
int compress2(u8*, u64*, const u8*, u64, int), uncompress(u8*, u64*, const u8*, u64); u64 crc32(u64, const u8*, u32), adler32(u64, const u8*, u32);
int sqlite3_open(const char*, sqlite3**), sqlite3_exec(sqlite3*, const char*, void*, void*, char**), sqlite3_close(sqlite3*), sqlite3_prepare_v2(sqlite3*, const char*, int, sqlite3_stmt**, const char**), sqlite3_step(sqlite3_stmt*), sqlite3_finalize(sqlite3_stmt*); long sqlite3_column_int64(sqlite3_stmt*, int);
u8 *SHA256(const u8*, size_t, u8*), *MD5(const u8*, size_t, u8*);
void ED25519_keypair_from_seed(u8*, u8*, const u8*); int ED25519_sign(u8*, const u8*, size_t, const u8*), ED25519_verify(const u8*, size_t, const u8*, const u8*), X25519(u8*, const u8*, const u8*);
int AES_set_encrypt_key(const u8*, unsigned, void*); void AES_encrypt(const u8*, u8*, const void*);
typedef long pthread_t; typedef struct { long v[8]; } pt_buf; int pthread_create(pthread_t*, void*, void* (*)(void*), void*), pthread_join(pthread_t, void**), pthread_mutex_lock(void*), pthread_mutex_unlock(void*), pthread_cond_wait(void*, void*), pthread_cond_signal(void*), pthread_cond_broadcast(void*);
#define NOINLINE __attribute__((noinline))
static u64 now(void) { struct ts t; clock_gettime(1, &t); return t.s * 1000000000ul + t.n; }
static u32 seed; static u32 rnd(void) { return seed = seed * 1664525u + 1013904223u; }
static u32 sum(const void* p, size_t n) { u32 h = 0x811c9dc5; const u8* b = p; for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x01000193; return h; }
static void need(int ok, int line) { if (!ok) { printf("FAILED line %d\n", line); fflush(0); exit(3); } }
#define NEED(x) need(!!(x), __LINE__)
enum { TEXT = 1 << 19 };
static char text[TEXT + 256]; static u8 packed[TEXT * 2], plain[TEXT + 256];
static void make_text(void) { size_t n = 0; static const char* w[] = {"weapon", "texture", "assets/map", "position", "true", "false", "shader", "skeleton"}; while (n < TEXT) n += snprintf(text + n, 256, "{\"id\":%u,\"name\":\"%s_%03u\",\"pos\":[%d.%u,%d.5],\"tag\":\"%s\"},", rnd() >> 12, w[rnd() >> 29], rnd() >> 23, (int)(rnd() >> 22) - 512, rnd() >> 28, (int)(rnd() >> 22) - 512, w[rnd() >> 29]); }
static u32 k_deflate(void) { make_text(); u64 n = sizeof packed; NEED(!compress2(packed, &n, (u8*)text, TEXT, 6)); return sum(packed, n); }
static u32 k_inflate(void) { static u64 n; if (!n) { make_text(); n = sizeof packed; NEED(!compress2(packed, &n, (u8*)text, TEXT, 6)); } for (int i = 0; i < 8; i++) { u64 m = sizeof plain; NEED(!uncompress(plain, &m, packed, n)); NEED(m == TEXT); } return sum(plain, TEXT); }
static u32 k_sqlite(void) {
  sqlite3* db; NEED(!sqlite3_open(":memory:", &db)); NEED(!sqlite3_exec(db, "create table t(id integer primary key,a integer,b text,c real);begin;", 0, 0, 0)); char q[160];
  for (int i = 0; i < 2500; i++) { snprintf(q, sizeof q, "insert into t values(%d,%u,'item %u',%u.25)", i, rnd() >> 20, rnd() >> 22, rnd() >> 24); NEED(!sqlite3_exec(db, q, 0, 0, 0)); }
  NEED(!sqlite3_exec(db, "commit;create index i on t(a);", 0, 0, 0)); sqlite3_stmt* s; NEED(!sqlite3_prepare_v2(db, "select a%17,count(*),sum(length(b)),cast(sum(c*2) as integer) from t where b like '%3%' or a>2000 group by 1 order by 3 desc,1", -1, &s, 0));
  u32 h = 0; while (sqlite3_step(s) == 100) for (int c = 0; c < 4; c++) h = h * 31 + (u32)sqlite3_column_int64(s, c); sqlite3_finalize(s); NEED(!sqlite3_close(db)); return h; }
static u32 k_sha256(void) { u8 d[32]; make_text(); for (int i = 0; i < 6; i++) { SHA256((u8*)text, TEXT, d); memcpy(text, d, 32); } return sum(d, 32); }
static u32 k_md5(void) { u8 d[16]; make_text(); for (int i = 0; i < 6; i++) { MD5((u8*)text, TEXT, d); memcpy(text, d, 16); } return sum(d, 16); }
static u32 k_aes(void) { u8 k[16], b[16]; long ctx[64]; for (int i = 0; i < 16; i++) k[i] = b[i] = rnd() >> 24; NEED(!AES_set_encrypt_key(k, 128, ctx)); for (int i = 0; i < 150000; i++) AES_encrypt(b, b, ctx); return sum(b, 16); }
static u32 k_curve(void) { u8 s[32], pub[32], priv[64], sig[64], sh[32]; for (int i = 0; i < 32; i++) s[i] = rnd() >> 24; ED25519_keypair_from_seed(pub, priv, s); for (int i = 0; i < 25; i++) { NEED(ED25519_sign(sig, s, 32, priv)); NEED(ED25519_verify(s, 32, sig, pub)); X25519(sh, s, pub); memcpy(s, sig, 32); } return sum(sig, 64) ^ sum(sh, 32); }
static u32 k_crc(void) { make_text(); u64 h = 0; for (int i = 0; i < 12; i++) h = crc32(h, (u8*)text, TEXT) ^ adler32(h & 0xffff, (u8*)text, TEXT); return h; }
static u32 k_libm(void) { float a = 0; double d = 0; for (int i = 1; i < 120000; i++) { float x = i * 0.013f; a += sinf(x) * cosf(x) + powf(x, 0.3f) + atan2f(x, 3.0f) + expf(-x * 0.01f); d += sin(x) + exp(-x) + log(x); } u32 u; memcpy(&u, &a, 4); u64 v; memcpy(&v, &d, 8); return u ^ (u32)v ^ (u32)(v >> 32); }
typedef struct { u32 k; char n[12]; } Rec; static Rec recs[20000];
static int by_name(const void* a, const void* b) { const Rec *x = a, *y = b; int c = strcmp(x->n, y->n); return c ? c : x->k < y->k ? -1 : x->k > y->k; }
static u32 k_qsort(void) { memset(recs, 0, sizeof recs); for (int i = 0; i < 20000; i++) { recs[i].k = rnd(); snprintf(recs[i].n, 12, "n%u", rnd() >> 18); } qsort(recs, 20000, sizeof(Rec), by_name); return sum(recs, 20000 * 4); }
static u32 k_text(void) { char b[64]; u32 h = 0; for (int i = 0; i < 25000; i++) { double v = (int)(rnd() >> 8) / 997.0; snprintf(b, 64, "%.6f:%d:%s", v, i, "abc"); char* e; double w = strtod(b, &e); h += (u32)(w * 16) + strtol(e + 1, 0, 10) + strlen(b); } return h; }
static u32 k_string(void) { make_text(); memset(plain, 0, sizeof plain); u32 h = 0; for (int i = 0; i < 90000; i++) { u32 o = rnd() >> 15, n = rnd() >> 24, d = rnd() >> 15; memcpy(plain + d, text + o, n); if (!(i & 7)) memmove(plain + d + 3, plain + d, n); h += memcmp(plain + d, text + (rnd() >> 15), 16) > 0; if (!(i & 63)) memset(plain + o, i, n * 4); } text[TEXT] = 0; for (int i = 0; i < 40; i++) h += strlen(text + i * 100) + (strstr(text + i, "zzz") != 0); return h ^ sum(plain, TEXT); }
static u32 k_alloc(void) { static void* p[1024]; u32 h = 0; for (int i = 0; i < 200000; i++) { u32 s = rnd() >> 22; free(p[s]); u32 n = 16 + (rnd() >> 23); u8* q = p[s] = malloc(n); q[0] = i; q[n - 1] = n; h += q[0] + q[n - 1]; } for (int i = 0; i < 1024; i++) { free(p[i]); p[i] = 0; } return h; }
enum { JOBS = 20000, WORKERS = 3 };
static struct { pt_buf mu, cv; int next, done, stop; long acc; int refs; } js;
static void* worker(void* a) { for (;;) { pthread_mutex_lock(&js.mu); while (js.next == 0 && !js.stop) pthread_cond_wait(&js.cv, &js.mu); if (!js.next) { pthread_mutex_unlock(&js.mu); return 0; } int j = js.next--; pthread_mutex_unlock(&js.mu); long v = j; for (int i = 0; i < 60; i++) v = v * 31 + (v >> 7); __atomic_fetch_add(&js.acc, v, __ATOMIC_RELAXED); __atomic_fetch_add(&js.refs, 1, __ATOMIC_ACQ_REL); __atomic_store_n(&js.done, __atomic_load_n(&js.refs, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE); } }
static u32 k_jobs(void) { memset(&js, 0, sizeof js); pthread_t t[WORKERS]; for (int i = 0; i < WORKERS; i++) NEED(!pthread_create(&t[i], 0, worker, 0)); for (int i = 0; i < JOBS; i += 100) { pthread_mutex_lock(&js.mu); js.next += 100; pthread_cond_broadcast(&js.cv); pthread_mutex_unlock(&js.mu); } pthread_mutex_lock(&js.mu); js.stop = 1; pthread_cond_broadcast(&js.cv); pthread_mutex_unlock(&js.mu); for (int i = 0; i < WORKERS; i++) pthread_join(t[i], 0); return js.refs; }
static const struct { const char* n; u32 (*f)(void); } K[] = {{"deflate", k_deflate}, {"inflate", k_inflate}, {"sqlite", k_sqlite}, {"sha256", k_sha256}, {"md5", k_md5}, {"aes", k_aes}, {"curve", k_curve}, {"crc", k_crc}, {"libm", k_libm}, {"qsort", k_qsort}, {"text", k_text}, {"string", k_string}, {"alloc", k_alloc}, {"jobs", k_jobs}};
int real_main(int argc, char** argv) {
  int trials = argc > 1 ? strtol(argv[1], 0, 10) : 5; if (trials < 1 || trials > 4000) trials = 5;
  for (int k = 0; k < (int)(sizeof K / sizeof *K); k++) { if (argc > 2 && strcmp(argv[2], K[k].n)) continue; static u64 t[4000]; u32 h = 0;
    for (int i = 0; i < trials; i++) { seed = 71; u64 s = now(); u32 r = K[k].f(); s = now() - s; if (i) NEED(r == h); h = r; int j = i; while (j && t[j - 1] > s) { t[j] = t[j - 1]; j--; } t[j] = s; }
    printf("%s %lu %lu %u\n", K[k].n, t[0], t[trials / 2], h); }
  fflush(0); exit(0); return 0; }
#if !defined(__ANDROID__)
// The C library starts it.
#elif defined(__aarch64__)
__asm__(".globl _start\n_start: ldr x0, [sp]\n add x1, sp, #8\n mov x2, sp\n and x2, x2, #-16\n mov sp, x2\n bl real_main\n");
#else
__asm__(".globl _start\n_start: mov (%rsp), %rdi\n lea 8(%rsp), %rsi\n and $-16, %rsp\n call real_main\n");
#endif
