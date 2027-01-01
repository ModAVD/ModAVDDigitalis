// Kernels shaped like the native code of mobile games. Output: "<name> <best ns> <median ns> <checksum>".
#include "sys.h"
#if defined(__aarch64__)
#include <arm_neon.h>
#else
#include <immintrin.h>
#endif

// Word copies, as the small-size paths of the libc routines do.
void* memcpy(void* restrict d, const void* restrict s, size_t n) {
  u8* a = d; const u8* b = s;
  while (n >= 16) { __uint128_t v; __builtin_memcpy_inline(&v, b, 16); __builtin_memcpy_inline(a, &v, 16); a += 16; b += 16; n -= 16; }
  while (n--) { *a++ = *b++; __asm__ volatile("" ::: "memory"); }
  return d;
}
void* memset(void* d, int c, size_t n) {
  u8* a = d;
  while (n--) { *a++ = c; __asm__ volatile("" ::: "memory"); }
  return d;
}
int memcmp(const void* a, const void* b, size_t n) {
  const u8 *x = a, *y = b;
  while (n--) { if (*x != *y) return *x - *y; x++; y++; }
  return 0;
}

static u32 rng_state;
static u32 rnd(void) { return rng_state = rng_state * 1664525u + 1013904223u; }
static u32 mix(u32 h, u32 v) { return (h ^ v) * 0x01000193u; }
static u32 fbits(float f) { u32 u; __builtin_memcpy(&u, &f, 4); return u; }

// 1. Objects with virtual methods, null checks and small getters (IL2CPP / C++ gameplay code).
typedef struct Obj Obj;
typedef struct { int (*update)(Obj*, int); int (*hp)(const Obj*); void (*hit)(Obj*, int); } VT;
struct Obj { const VT* vt; int hp, x, y, vx, vy, flags; Obj* target; };
enum { OBJS = 1024 };
static Obj objs[OBJS];
static Obj* list[OBJS];
static volatile int class_inited = 1;
NOINLINE static int get_hp(const Obj* o) { return o->hp; }
NOINLINE static void hit(Obj* o, int d) { if (!o) return; o->hp -= d; if (o->hp < 0) { o->hp = 100; o->flags ^= 1; } }
NOINLINE static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
NOINLINE static int upd_a(Obj* o, int t) {
  if (!class_inited) return 0;
  o->x = clampi(o->x + o->vx, -500, 500); o->y = clampi(o->y + o->vy, -500, 500);
  if (o->x == 500 || o->x == -500) o->vx = -o->vx;
  if (o->y == 500 || o->y == -500) o->vy = -o->vy;
  if (o->target && o->target->vt->hp(o->target) > 10) o->target->vt->hit(o->target, t & 3);
  return o->x;
}
NOINLINE static int upd_b(Obj* o, int t) {
  if (!class_inited) return 0;
  o->flags += t; if (o->flags & 4) o->x++; else o->y--;
  return o->target ? o->target->vt->hp(o->target) : 0;
}
static const VT vta = {upd_a, get_hp, hit}, vtb = {upd_b, get_hp, hit};
static u32 k_virtual(void) {
  for (int i = 0; i < OBJS; i++) {
    objs[i] = (Obj){rnd() >> 30 ? &vta : &vtb, 100, (int)(rnd() >> 24), (int)(rnd() >> 24), (int)(rnd() >> 29) - 4, (int)(rnd() >> 29) - 4, 0, 0};
    objs[i].target = rnd() >> 29 ? &objs[(rnd() >> 8) % OBJS] : 0; list[i] = &objs[i];
  }
  u32 h = 0;
  for (int t = 0; t < 2400; t++) for (int i = 0; i < OBJS; i++) { Obj* o = list[i]; if (o) h = mix(h, o->vt->update(o, t)); }
  return h;
}

// 2. Pointer chasing through a shuffled list with a small payload.
typedef struct Node { struct Node* next; u32 v; u32 pad; } Node;
enum { NODES = 4096 };
static Node nodes[NODES];
static u32 k_list(void) {
  static u16 perm[NODES];
  for (int i = 0; i < NODES; i++) perm[i] = i;
  for (int i = NODES - 1; i > 0; i--) { int j = (rnd() >> 8) % (i + 1); u16 t = perm[i]; perm[i] = perm[j]; perm[j] = t; }
  for (int i = 0; i < NODES; i++) { nodes[perm[i]].next = i + 1 < NODES ? &nodes[perm[i + 1]] : 0; nodes[perm[i]].v = rnd(); }
  u32 h = 0;
  for (int r = 0; r < 2500; r++) for (Node* n = &nodes[perm[0]]; n; n = n->next) { h += n->v; if (h & 1) n->v ^= r; }
  return h;
}

// 3. Scalar binary32: normalize, dot, lerp, clamp and compare (Vector3 maths in C#).
typedef struct { float x, y, z; } V3;
enum { VERTS = 2048 };
static V3 va[VERTS], vb[VERTS], vc[VERTS];
NOINLINE static float dot3(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
NOINLINE static V3 normalize3(V3 a) { float l = __builtin_sqrtf(dot3(a, a)); if (l > 1e-5f) { a.x /= l; a.y /= l; a.z /= l; } else a = (V3){0, 0, 0}; return a; }
NOINLINE static V3 lerp3(V3 a, V3 b, float t) { t = t < 0 ? 0 : t > 1 ? 1 : t; return (V3){a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t}; }
static void fill(void) { for (int i = 0; i < VERTS; i++) { va[i] = (V3){(int)(rnd() >> 16) / 4096.0f - 8, (int)(rnd() >> 16) / 4096.0f - 8, (int)(rnd() >> 16) / 4096.0f - 8}; vb[i] = (V3){va[i].z, va[i].x, va[i].y}; } }
static u32 k_scalar_f32(void) {
  fill(); u32 h = 0;
  for (int r = 0; r < 400; r++) for (int i = 0; i < VERTS; i++) {
    V3 n = normalize3(va[i]); float d = dot3(n, vb[i]);
    vc[i] = lerp3(vc[i], n, d * 0.25f); if (vc[i].x > 0.5f) h++;
  }
  for (int i = 0; i < VERTS; i++) h = mix(h, fbits(vc[i].x) ^ fbits(vc[i].y) ^ fbits(vc[i].z));
  return h;
}

// 4. Physics-like inner loop: no calls, scalar binary32 with a sqrt and branches.
static float px[VERTS], py[VERTS], vx_[VERTS], vy_[VERTS];
NOINLINE static void step(float dt) {
  for (int i = 0; i < VERTS; i++) {
    float ax = -px[i] * 0.7f, ay = -9.8f - vy_[i] * 0.1f;
    vx_[i] += ax * dt; vy_[i] += ay * dt; px[i] += vx_[i] * dt; py[i] += vy_[i] * dt;
    if (py[i] < 0) { py[i] = -py[i]; vy_[i] = -vy_[i] * 0.8f; }
    float d = px[i] * px[i] + py[i] * py[i];
    if (d > 400.0f) { float s = 20.0f / __builtin_sqrtf(d); px[i] *= s; py[i] *= s; }
  }
}
static u32 k_physics(void) {
  for (int i = 0; i < VERTS; i++) { px[i] = (rnd() >> 20) / 200.0f - 10; py[i] = (rnd() >> 20) / 200.0f; vx_[i] = vy_[i] = 0; }
  for (int r = 0; r < 2000; r++) step(0.016f);
  u32 h = 0; for (int i = 0; i < VERTS; i++) h = mix(h, fbits(px[i]) ^ fbits(py[i])); return h;
}

// 5. 4x4 matrix products and skinning with 4-lane vectors.
typedef float f4 __attribute__((vector_size(16)));
typedef struct { f4 c[4]; } M4;
enum { BONES = 64 };
static M4 local_[BONES], world[BONES];
static f4 pos4[VERTS], out4[VERTS];
static u8 bone[VERTS][4];
#if defined(__aarch64__)
static inline f4 mulv(const M4* m, f4 v) {
  float32x4_t q = (float32x4_t)v, r = vmulq_laneq_f32((float32x4_t)m->c[0], q, 0);
  r = vfmaq_laneq_f32(r, (float32x4_t)m->c[1], q, 1); r = vfmaq_laneq_f32(r, (float32x4_t)m->c[2], q, 2);
  return (f4)vfmaq_laneq_f32(r, (float32x4_t)m->c[3], q, 3);
}
#else
__attribute__((target("fma"))) static inline f4 mulv(const M4* m, f4 v) {
  __m128 q = (__m128)v, r = _mm_mul_ps((__m128)m->c[0], _mm_shuffle_ps(q, q, 0));
  r = _mm_fmadd_ps((__m128)m->c[1], _mm_shuffle_ps(q, q, 0x55), r); r = _mm_fmadd_ps((__m128)m->c[2], _mm_shuffle_ps(q, q, 0xaa), r);
  return (f4)_mm_fmadd_ps((__m128)m->c[3], _mm_shuffle_ps(q, q, 0xff), r);
}
#endif
#if !defined(__aarch64__)
__attribute__((target("fma")))
#endif
NOINLINE static void matmul(M4* r, const M4* a, const M4* b) { for (int i = 0; i < 4; i++) r->c[i] = mulv(a, b->c[i]); }
#if !defined(__aarch64__)
__attribute__((target("fma")))
#endif
static u32 k_matrix(void) {
  for (int i = 0; i < BONES; i++) for (int c = 0; c < 4; c++) for (int r = 0; r < 4; r++) local_[i].c[c][r] = (r == c) + (int)(rnd() >> 20) / 65536.0f;
  world[0] = local_[0];
  for (int r = 0; r < 25000; r++) for (int i = 1; i < BONES; i++) matmul(&world[i], &world[(i - 1) / 2], &local_[i]);
  u32 h = 0; for (int i = 0; i < BONES; i++) for (int c = 0; c < 4; c++) for (int r = 0; r < 4; r++) h = mix(h, fbits(world[i].c[c][r]));
  return h;
}
#if !defined(__aarch64__)
__attribute__((target("fma")))
#endif
static u32 k_skin(void) {
  for (int i = 0; i < BONES; i++) for (int c = 0; c < 4; c++) for (int r = 0; r < 4; r++) world[i].c[c][r] = (r == c) + (int)(rnd() >> 20) / 65536.0f;
  for (int i = 0; i < VERTS; i++) { for (int c = 0; c < 4; c++) { pos4[i][c] = (int)(rnd() >> 16) / 4096.0f; bone[i][c] = (rnd() >> 16) % BONES; } }
  f4 w = {0.5f, 0.25f, 0.125f, 0.125f};
  for (int r = 0; r < 1000; r++) for (int i = 0; i < VERTS; i++) {
    f4 a = mulv(&world[bone[i][0]], pos4[i]) * w[0]; a += mulv(&world[bone[i][1]], pos4[i]) * w[1];
    a += mulv(&world[bone[i][2]], pos4[i]) * w[2]; a += mulv(&world[bone[i][3]], pos4[i]) * w[3]; out4[i] = a;
  }
  u32 h = 0; for (int i = 0; i < VERTS; i++) for (int c = 0; c < 4; c++) h = mix(h, fbits(out4[i][c])); return h;
}

// 6. Dictionary<int,int>: hash, bucket walk, insert and remove.
enum { BUCKETS = 1024, ENTRIES = 2048 };
typedef struct { i32 hash, next; u32 key, value; } Entry;
static i32 buckets[BUCKETS]; static Entry entries[ENTRIES]; static int used;
NOINLINE static int dict_find(u32 key) { i32 hc = (key * 0x9E3779B1u) & 0x7fffffff; for (i32 i = buckets[hc % BUCKETS] - 1; i >= 0; i = entries[i].next) if (entries[i].hash == hc && entries[i].key == key) return i; return -1; }
NOINLINE static void dict_set(u32 key, u32 v) {
  int i = dict_find(key); if (i >= 0) { entries[i].value = v; return; }
  if (used == ENTRIES) return;
  i32 hc = (key * 0x9E3779B1u) & 0x7fffffff; i = used++;
  entries[i] = (Entry){hc, buckets[hc % BUCKETS] - 1, key, v}; buckets[hc % BUCKETS] = i + 1;
}
static u32 k_dict(void) {
  for (int i = 0; i < BUCKETS; i++) buckets[i] = 0; used = 0;
  u32 h = 0;
  for (int i = 0; i < 1500000; i++) { u32 k = rnd() >> 19; if (i & 3) { int e = dict_find(k); h += e >= 0 ? entries[e].value : 7; } else dict_set(k, i); }
  return h;
}

// 7. Small copies and compares through the libc entry points.
static u8 bufa[65536 + 64], bufb[65536 + 64];
static u32 k_copy(void) {
  for (int i = 0; i < 65536; i++) bufa[i] = rnd() >> 24;
  u32 h = 0;
  for (int i = 0; i < 2000000; i++) { u32 r = rnd(); u32 o = r >> 17, n = r & 63; memcpy(bufb + o, bufa + (o ^ 77), n); h += memcmp(bufb + o, bufa + o, 4) > 0; }
  for (int i = 0; i < 65536; i += 7) h = mix(h, bufb[i]);
  return h;
}

// 8. Reference counting: outline exclusive loops of armv8-a, uncontended.
static i32 refs[256];
NOINLINE static void retain(i32* p) { __atomic_fetch_add(p, 1, __ATOMIC_RELAXED); }
NOINLINE static int release(i32* p) { return __atomic_fetch_sub(p, 1, __ATOMIC_ACQ_REL) == 1; }
static u32 k_refcount(void) {
  for (int i = 0; i < 256; i++) refs[i] = 1;
  u32 h = 0;
  for (int i = 0; i < 2000000; i++) { i32* p = &refs[(i * 7) & 255]; retain(p); h += release(p); }
  return h + refs[3];
}

// 9. A bytecode interpreter (Lua-like switch dispatch).
static u32 k_vm(void) {
  static u32 code[256]; u32 r[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  for (int i = 0; i < 255; i++) code[i] = (rnd() >> 8) & 0xffffff; code[255] = 9;
  for (int t = 0; t < 40000; t++) {
    const u32* pc = code;
    for (;;) {
      u32 c = *pc++; u32 a = (c >> 8) & 7, b = (c >> 12) & 7, d = (c >> 16) & 7;
      if (pc == code + 256) break;
      switch (c & 7) {
        case 0: r[a] = r[b] + r[d]; break;
        case 1: r[a] = r[b] - r[d]; break;
        case 2: r[a] = r[b] * 31 + d; break;
        case 3: r[a] = r[b] ^ (r[d] >> 3); break;
        case 4: if (r[a] < r[b]) r[d]++; break;
        case 5: r[a] = c >> 5; break;
        case 6: r[a] = (r[b] << 5) | (r[b] >> 27); break;
        default: r[a] = r[b] & r[d]; break;
      }
    }
  }
  u32 h = 0; for (int i = 0; i < 8; i++) h = mix(h, r[i]); return h;
}

// 10. Heap sort of structs with a comparison callback.
typedef struct { float key; u32 id; } Item;
enum { ITEMS = 4096 };
static Item items[ITEMS];
NOINLINE static int cmp_item(const Item* a, const Item* b) { return a->key < b->key ? -1 : a->key > b->key ? 1 : (a->id > b->id) - (a->id < b->id); }
NOINLINE static void sift(Item* a, int s, int e, int (*cmp)(const Item*, const Item*)) {
  for (int root = s; root * 2 + 1 < e;) {
    int c = root * 2 + 1; if (c + 1 < e && cmp(&a[c], &a[c + 1]) < 0) c++;
    if (cmp(&a[root], &a[c]) >= 0) return;
    Item t = a[root]; a[root] = a[c]; a[c] = t; root = c;
  }
}
static u32 k_sort(void) {
  u32 h = 0;
  for (int r = 0; r < 40; r++) {
    for (int i = 0; i < ITEMS; i++) items[i] = (Item){(int)(rnd() >> 12) * 0.5f, i};
    for (int i = ITEMS / 2 - 1; i >= 0; i--) sift(items, i, ITEMS, cmp_item);
    for (int e = ITEMS - 1; e > 0; e--) { Item t = items[0]; items[0] = items[e]; items[e] = t; sift(items, 0, e, cmp_item); }
    for (int i = 0; i < ITEMS; i += 5) h = mix(h, items[i].id);
  }
  return h;
}

// 11. LZ-style decompression: literal runs and overlapping matches.
static u8 lz[1 << 17], plain[1 << 17];
static u32 k_lz(void) {
  size_t n = 0, total = 0;
  while (total < 60000) { u32 lit = rnd() >> 28, len = 4 + (rnd() >> 27), off = 1 + (rnd() >> 21); if (off > total + lit) off = total + lit ? total + lit : 1; if (!total && !lit) lit = 1;
    lz[n++] = lit; for (u32 i = 0; i < lit; i++) lz[n++] = rnd() >> 24; lz[n++] = len; lz[n++] = off; lz[n++] = off >> 8; total += lit + len; }
  u32 h = 0;
  for (int r = 0; r < 900; r++) { const u8* s = lz; u8* d = plain;
    while (s < lz + n) { u32 l = *s++; while (l--) *d++ = *s++; l = *s++; u32 o = s[0] | s[1] << 8; s += 2; const u8* m = d - o; if (m < plain) m = plain; do { *d++ = *m++; } while (--l); } h += d[-1]; }
  for (size_t i = 0; i < total; i += 9) h = mix(h, plain[i]);
  return h;
}

// 12. Audio mixing: int16 -> float, gain ramps, clamp, float -> int16.
static int16_t pcm[2][4096], mixed[4096];
NOINLINE static void mix_audio(float g0, float g1) {
  for (int i = 0; i < 4096; i++) { float a = pcm[0][i] * g0 + pcm[1][i] * g1; a = a > 32767.0f ? 32767.0f : a < -32768.0f ? -32768.0f : a; mixed[i] = (int16_t)a; }
}
static u32 k_audio(void) {
  for (int i = 0; i < 4096; i++) { pcm[0][i] = rnd() >> 16; pcm[1][i] = rnd() >> 16; }
  u32 h = 0; for (int r = 0; r < 7000; r++) { mix_audio(r / 7000.0f, 1 - r / 9000.0f); h += (u16)mixed[r & 4095]; }
  return h;
}

// 13. Double precision scalar (Lua numbers, easing curves).
static u32 k_f64(void) {
  double x = 0.5, s = 0; for (int i = 0; i < 5000000; i++) { x = x * 1.0000001 + 0.3; if (x > 2.0) x -= 1.75; s += x * x - s * 1e-6; }
  u64 u; __builtin_memcpy(&u, &s, 8); return (u32)u ^ (u32)(u >> 32);
}

// 14. RGBA8 premultiplied blend, 8-bit NEON after auto-vectorization.
static u32 spr[8192], fb[8192];
NOINLINE static void blend(void) { for (int i = 0; i < 8192; i++) { u32 s = spr[i], d = fb[i], ia = 255 - (s >> 24), r = 0; for (int c = 0; c < 32; c += 8) { u32 v = ((s >> c) & 255) + ((((d >> c) & 255) * ia + 127) >> 8); r |= (v > 255 ? 255 : v) << c; } fb[i] = r; } }
static u32 k_blend(void) { for (int i = 0; i < 8192; i++) { spr[i] = rnd(); fb[i] = rnd(); } for (int r = 0; r < 3500; r++) blend(); u32 h = 0; for (int i = 0; i < 8192; i += 3) h = mix(h, fb[i]); return h; }

static const struct { const char* name; u32 (*fn)(void); } K[] = {
    {"virtual", k_virtual}, {"list", k_list}, {"scalar_f32", k_scalar_f32}, {"physics", k_physics}, {"matrix", k_matrix},
    {"skin", k_skin}, {"dict", k_dict}, {"copy", k_copy}, {"refcount", k_refcount}, {"vm", k_vm}, {"sort", k_sort},
    {"lz", k_lz}, {"audio", k_audio}, {"f64", k_f64}, {"blend", k_blend}};
enum { NK = sizeof K / sizeof *K };

static void run(long* sp) {
  int argc = sp[0]; char** argv = (char**)(sp + 1);
  int trials = 0; if (argc > 1) for (char* p = argv[1]; *p; p++) trials = trials * 10 + *p - '0';
  if (!trials) trials = 9;
  for (int k = 0; k < NK; k++) {
    if (argc > 2) { const char *a = argv[2], *b = K[k].name; while (*a && *a == *b) a++, b++; if (*a || *b) continue; }
    static u64 t[4096]; u32 h = 0;
    for (int i = 0; i < trials && i < 4096; i++) { rng_state = 71; u64 s = now(); h = K[k].fn(); s = now() - s; int j = i; while (j && t[j - 1] > s) { t[j] = t[j - 1]; j--; } t[j] = s; }
    char l[128]; size_t n = put_str(l, K[k].name); l[n++] = ' '; n += put_num(l + n, t[0]); l[n++] = ' '; n += put_num(l + n, t[trials / 2]); l[n++] = ' '; n += put_num(l + n, h); l[n++] = '\n'; out(l, n);
  }
  sys(SYS_exit, 0, 0, 0, 0, 0, 0); __builtin_unreachable();
}
#if defined(__aarch64__)
__asm__(".globl _start\n_start: mov x0, sp\n and sp, x0, #-16\n b start_c\n");
#else
__asm__(".globl _start\n_start: mov %rsp, %rdi\n and $-16, %rsp\n call start_c\n");
#endif
__attribute__((used)) void start_c(long* sp) { run(sp); }
