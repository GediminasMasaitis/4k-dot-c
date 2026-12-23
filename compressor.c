// Derived from Crinkler by Rune L. H. Stubbe and Aske Simon Christensen
// Original: https://github.com/runestubbe/Crinkler (zlib license)
// Rewritten and ported to Linux ELF x86-64

#include <assert.h>
#include <getopt.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef __linux__
#include <sys/mman.h>
#endif

/* CRC-32C (Castagnoli): _mm_crc32_u8 and __crc32cb use the same polynomial,
   so hashes and compressed output are identical across architectures. */
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__)
#include <nmmintrin.h> /* _mm_crc32_u8 (SSE4.2) */
static inline unsigned int crc32c_u8(unsigned int h, unsigned char byte) { return _mm_crc32_u8(h, byte); }
#elif defined(__aarch64__) || defined(_M_ARM64)
#include <arm_acle.h> /* __crc32cb (ARMv8 CRC32) */
#ifdef __clang__
__attribute__((target("+crc")))
#else
__attribute__((target("arch=armv8-a+crc")))
#endif
static inline unsigned int
crc32c_u8(unsigned int h, unsigned char byte) {
  return __crc32cb(h, byte);
}
#else
#error "Unsupported architecture: CRC32-C only for x86-64 and aarch64"
#endif

typedef float v4f __attribute__((vector_size(16)));
typedef uint32_t v4u __attribute__((vector_size(16)));
typedef int32_t v4i __attribute__((vector_size(16)));
typedef uint16_t v8u16 __attribute__((vector_size(16)));

#define TPREC_BITS 12
#define TPREC (1 << TPREC_BITS)
#define MAX_CTX 8
#define DEFAULT_BPROB 10
#define BIT_PREC 256
#define MAX_MODELS 256
#define MAX_SEARCH 21
#define MAX_WEIGHT 9
#define NPV 16
#define PKG_BITS (NPV * 4)

#define DEFAULT_BEAM 1

static int verbose = 0;        /* 0=off, 1=verbose, 2=very verbose */
static int extreme = 0;        /* use real compression instead of estimator */
static int direct_bits = 24;   /* direct-mapped table of 2^direct_bits 2-byte
                                  slots (Crinkler-style, lossy); loader
                                  DIRECT_BITS   must match. Override with -H. */
static int timing_reps = 1;    /* repeat the encode pass for stable timing */
static double g_encode_ms = 0; /* last encode pass time, ms/iteration */
static int large_field = 0;
static int server_mode = 0; /* -S: persistent job loop on stdin/stdout */

/* Server-mode persistent state: the direct-mapped table survives across
   jobs; every touched slot is recorded in the undo log and re-zeroed after
   the job, so each encode still starts from an all-zero table without
   re-faulting/re-zeroing 2 GB per invocation. */
static unsigned char *serv_dt = NULL;
static unsigned int *serv_undo = NULL;
static size_t serv_undo_len = 0, serv_undo_cap = 0;

static int hdr_bitlen_bytes(void) { return large_field ? 4 : 2; }
static int hdr_base_bytes(void) { return large_field ? 8 : 6; }

/* The model count is not stored in the header; recover it by replaying the
   loader's wmask consumption: bits MSB-first, a 0 bit stores a model, a 1 bit
   bumps the weight, and the field ends when the register hits zero. */
static int wmask_num_models(unsigned int w) {
  int num = 0;
  for (;;) {
    unsigned int bit = w & 0x80000000u;
    w <<= 1;
    if (!w)
      break;
    if (!bit)
      num++;
  }
  return num;
}

typedef struct {
  unsigned char weight;
  unsigned char mask;
} Model;

typedef struct {
  Model models[MAX_SEARCH];
  int num_models;
  int size;
} ModelSet;

typedef struct {
  uint16_t prob[NPV][8];
} CompactPredBlock;

typedef struct {
  v4f prob[NPV][2];
} PredBlock;

typedef struct {
  int num_blocks;
  int offset;
} ModelPred;

typedef struct {
  unsigned char *dest;
  unsigned int bit_pos;
  unsigned int range;
  unsigned int low;
} ArithCoder;

typedef struct {
  unsigned char mask;
  unsigned char bitnum;
  unsigned char prob[2];
  const unsigned char *data_ptr;
  unsigned int generation;
} CtxEntry;

typedef struct {
  unsigned int *hashes;
  unsigned int hashes_len, hashes_cap;
  unsigned char *bits;
  int bits_len, bits_cap;
  int *weights;
  int num_weights;
} HashBitStream;

typedef struct {
  int active_weights[MAX_MODELS];
  const struct CompState *cs;
  PredBlock *accum;
  unsigned *accum_sizes;
  int64_t cost;
  float log_scale;
} Evaluator;

typedef struct CompState {
  ModelPred models[MAX_MODELS];
  CompactPredBlock *block_arena;
  int *map_arena;
  Evaluator *eval;
} CompState;

static inline v4f v4f_splat(float x) { return (v4f){x, x, x, x}; }
static inline v4u v4u_splat(uint32_t x) { return (v4u){x, x, x, x}; }

static inline float fast_log2f(float x) {
  union {
    float f;
    uint32_t u;
  } bits = {x};
  int exp = (int)(bits.u >> 23) - 127;
  bits.u = (bits.u & 0x7FFFFFu) | 0x3F800000u;
  float m = bits.f - 1.0f;
  return exp + m * (1.42286530448213f + m * (-0.58208536795165f + m * 0.15922006346951f));
}

static inline void *alloc_aligned(size_t size) {
  void *p = NULL;
  if (posix_memalign(&p, 32, size) != 0)
    return NULL;
  return p;
}

static int next_pow2(int v) {
  v--;
  v |= v >> 1;
  v |= v >> 2;
  v |= v >> 4;
  v |= v >> 8;
  v |= v >> 16;
  return v + 1;
}

static int prev_prime(int n) {
  for (;;) {
    n = (n - 2) | 1;
    int ok = 1;
    for (int d = 3; d * d < n; d += 2) {
      if (n % d == 0) {
        ok = 0;
        break;
      }
    }
    if (ok)
      return n;
  }
}

static double mono_sec(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static inline void counter_update(unsigned char prob[2], int bit) {
  prob[bit] += 1;
  prob[!bit] = (prob[!bit] + 1) >> 1;
}

static unsigned char *alloc_padded(const unsigned char *ctx, const unsigned char *data, int size) {
  unsigned char *buf = (unsigned char *)malloc(size + MAX_CTX);
  memcpy(buf, ctx, MAX_CTX);
  memcpy(buf + MAX_CTX, data, size);
  return buf;
}

#define DYNPUSH(arr, len, cap, val, elem_sz)                                                                                                                   \
  do {                                                                                                                                                         \
    if ((len) >= (cap)) {                                                                                                                                      \
      (cap) = (cap) ? (cap) * 2 : 4096;                                                                                                                        \
      (arr) = realloc((arr), (cap) * (elem_sz));                                                                                                               \
    }                                                                                                                                                          \
    (arr)[(len)++] = (val);                                                                                                                                    \
  } while (0)

static inline unsigned int hash_mix(unsigned int h, unsigned char byte) { return crc32c_u8(h, byte); }

static unsigned int ctx_hash_initial(unsigned int mask) {
  unsigned char cmask = (unsigned char)mask;
  unsigned int h = mask;
  h = crc32c_u8(h, 0);
  while (cmask) {
    if (cmask & 0x80)
      h = crc32c_u8(h, 0);
    cmask += cmask;
  }
  return h;
}

static unsigned int ctx_hash(const unsigned char *data, int bit_pos, unsigned int mask) {
  unsigned char cmask = (unsigned char)mask;
  const unsigned char *ptr = data + (bit_pos >> 3);
  unsigned int h = mask;
  unsigned char cur = (0x100 | *ptr) >> ((~bit_pos & 7) + 1);
  h = hash_mix(h, cur);
  while (cmask) {
    ptr--;
    if (cmask & 0x80) {
      cur = *ptr;
      h = hash_mix(h, cur);
    }
    cmask += cmask;
  }
  return h;
}

static inline int get_bit(const unsigned char *data, int pos) { return (data[pos >> 3] >> (7 - (pos & 7))) & 1; }

static inline int get_compressed_bit(const unsigned char *data, int pos) { return (data[pos >> 3] >> (pos & 7)) & 1; }

static void arith_init(ArithCoder *ac, void *dest) {
  ac->dest = (unsigned char *)dest;
  ac->bit_pos = (unsigned)-1;
  ac->range = 0x80000000u;
  ac->low = 0;
}

static void propagate_carry(unsigned char *dest, int pos) {
  while (--pos >= 0) {
    unsigned int mask = 1u << (pos & 7);
    unsigned int byte = dest[pos >> 3];
    dest[pos >> 3] = byte ^ mask;
    if (!(byte & mask))
      break;
  }
}

static void arith_encode(ArithCoder *ac, unsigned int p0, unsigned int p1, int bit) {
  unsigned int total = p0 + p1;
  unsigned int thresh = (uint64_t)ac->range * p0 / total;
  if (bit) {
    unsigned int old_low = ac->low;
    ac->low += thresh;
    if (ac->low < old_low)
      propagate_carry(ac->dest, ac->bit_pos);
    ac->range -= thresh;
  } else {
    ac->range = thresh;
  }
  while (ac->range < 0x80000000u) {
    ac->bit_pos++;
    if (ac->low & 0x80000000u)
      propagate_carry(ac->dest, ac->bit_pos);
    ac->low <<= 1;
    ac->range <<= 1;
  }
}

static int arith_finish(const ArithCoder *ac) {
  unsigned int pos = ac->bit_pos;
  if (ac->low > 0) {
    if (ac->low + ac->range - 1 >= ac->low)
      pos++;
    propagate_carry(ac->dest, pos);
  }
  return pos;
}

static unsigned int encode_weight_mask(const ModelSet *ml, unsigned char *masks, int terminate) {
  unsigned int wmask = 1u << 31; /* loader weights start one step up */
  int remaining = ml->num_models;
  int bit = 30;
  for (int w = 0; remaining; w++) {
    for (int m = 0; m < ml->num_models; m++) {
      if (ml->models[m].weight == w) {
        if (masks)
          *masks++ = ml->models[m].mask;
        remaining--;
        bit--;
      }
    }
    wmask |= 1u << bit;
    bit--;
  }
  while (bit >= 0) {
    wmask |= 1u << bit;
    bit--;
  }
  int parity = __builtin_parity(wmask & 0xFF);
  return wmask & (unsigned)(-2 + (terminate ^ parity));
}

static void decode_weight_mask(unsigned int wmask, int num_models, const unsigned char *ctx_masks, int *weights, unsigned int *ext_masks) {
  int wval = -1;
  for (int n = 0; n < num_models; n++) {
    while (wmask & 0x80000000u) {
      wmask <<= 1;
      wval++;
    }
    wmask <<= 1;
    weights[n] = wval;
    ext_masks[n] = (unsigned int)ctx_masks[n] | (wmask & 0xFFFFFF00u);
  }
}

static void model_set_print(const ModelSet *ml, FILE *f) {
  for (int m = 0; m < ml->num_models; m++)
    fprintf(f, "%s%02X:%d", m ? " " : "", ml->models[m].mask, ml->models[m].weight);
  fprintf(f, "\n");
}

static void model_set_sprint(const ModelSet *ml, char *buf, int bufsize) {
  int pos = 0;
  for (int m = 0; m < ml->num_models && pos < bufsize - 6; m++)
    pos += snprintf(buf + pos, bufsize - pos, "%s%02X:%d", m ? " " : "", ml->models[m].mask, ml->models[m].weight);
}

static CtxEntry *ctx_table_probe(CtxEntry *table, unsigned int table_size, unsigned char mask, const unsigned char *data, int bit_pos,
                                 unsigned int generation) {
  const unsigned char *dp = &data[bit_pos / 8];
  unsigned char bn = (unsigned char)(bit_pos & 7);
  for (unsigned int h = ctx_hash(data, bit_pos, mask);; h++) {
    CtxEntry *e = &table[h % table_size];
    if (e->generation != generation) {
      e->mask = mask;
      e->bitnum = bn;
      e->data_ptr = dp;
      e->prob[0] = 0;
      e->prob[1] = 0;
      e->generation = generation;
      return e;
    }
    if (e->mask == mask && e->bitnum == bn && (dp[0] & (0xFF00 >> bn)) == (e->data_ptr[0] & (0xFF00 >> bn))) {
      int match = 1;
      for (int i = 0; i < 8; i++) {
        if (((mask >> i) & 1) && dp[i - 8] != e->data_ptr[i - 8]) {
          match = 0;
          break;
        }
      }
      if (match)
        return e;
    }
  }
}

static int compute_single_model(const unsigned char *data, int total_bits, unsigned char mask, CtxEntry *ht, int ht_size, CompactPredBlock *out_blocks,
                                int *out_offsets, unsigned int generation) {
  int max_blocks = (total_bits + PKG_BITS - 1) / PKG_BITS;
  int num_blocks = 0;

  for (int bi = 0; bi < max_blocks; bi++) {
    int base = bi * PKG_BITS;
    int needs_commit = 0;
    for (int off = 0; off < PKG_BITS; off++) {
      float rp = 0, tp = 0;
      if (base + off < total_bits) {
        int bit = get_bit(data, base + off);
        CtxEntry *e = ctx_table_probe(ht, ht_size, mask, data, base + off, generation);
        int boost = e->prob[0] == 0 || e->prob[1] == 0;
        if (e->prob[0] || e->prob[1])
          needs_commit = 1;
        rp = (float)(e->prob[bit] << boost);
        tp = (float)((e->prob[0] + e->prob[1]) << boost);
        counter_update(e->prob, bit);
      }
      uint16_t *packed = (uint16_t *)&out_blocks[num_blocks].prob[off >> 2];
      int ri, ti;
      memcpy(&ri, &rp, sizeof(int));
      memcpy(&ti, &tp, sizeof(int));
      packed[off & 3] = (uint16_t)(ri >> 16);
      packed[4 + (off & 3)] = (uint16_t)(ti >> 16);
    }
    out_offsets[num_blocks] = bi;
    if (needs_commit)
      num_blocks++;
  }

  return num_blocks;
}

static void eval_setup(Evaluator *ev, const CompState *cs, int length, int base_prob, float log_scale) {
  ev->cs = cs;
  ev->log_scale = log_scale;

  int nblocks = (length + PKG_BITS - 1) / PKG_BITS;
  ev->accum = (PredBlock *)alloc_aligned(nblocks * sizeof(PredBlock));
  ev->accum_sizes = (unsigned *)malloc(nblocks * sizeof(unsigned));

  float bv = base_prob * log_scale;
  float tv = base_prob * 2 * log_scale;
  v4f base_v = v4f_splat(bv);
  v4f total_v = v4f_splat(tv);

  for (int i = 0; i < nblocks; i++) {
    for (int j = 0; j < NPV; j++) {
      ev->accum[i].prob[j][0] = base_v;
      ev->accum[i].prob[j][1] = (i * PKG_BITS + j * 4 < length) ? total_v : base_v;
    }
    int remain = length - i * PKG_BITS;
    if (remain > PKG_BITS)
      remain = PKG_BITS;
    ev->accum_sizes[i] = remain * TPREC;
  }
  ev->cost = (int64_t)length << TPREC_BITS;
}

static void eval_destroy(const Evaluator *ev) {
  free(ev->accum);
  free(ev->accum_sizes);
}

static inline int eval_get_size(const Evaluator *ev) { return (int)(ev->cost / (TPREC / BIT_PREC)); }

static int64_t eval_adjust(const Evaluator *ev, int model_idx, int delta) {
  const ModelPred *mp = &ev->cs->models[model_idx];
  const int nblocks = mp->num_blocks;
  const CompactPredBlock *mblocks = &ev->cs->block_arena[mp->offset];
  const int *mmap = &ev->cs->map_arena[mp->offset];

  float dw = delta * ev->log_scale;
  const v4f vdw = v4f_splat(dw);
  const v4f vone = v4f_splat(1);

  static const float C0 = 1.42286530448213f;
  static const float C1 = -0.58208536795165f;
  static const float C2 = 0.15922006346951f;
  const v4f vc0 = v4f_splat(C0);
  const v4f vc1 = v4f_splat(C1);
  const v4f vc2 = v4f_splat(C2);
  const v4f vprec = v4f_splat(TPREC);
  const v4u vmant = v4u_splat(0x7FFFFFu);
  const v4u vexp1 = v4u_splat(0x3F800000u);

  PredBlock *accum = ev->accum;
  unsigned *sizes = ev->accum_sizes;
  int64_t delta_cost = 0;

  for (int bi = 0; bi < nblocks; bi++) {
    const int off = mmap[bi];
    PredBlock *sum = &accum[off];
    const CompactPredBlock *mb = &mblocks[bi];

    v4f prod_r = vone, prod_t = vone;
    const v8u16 vzero16 = {};

#pragma GCC unroll 16
    for (int I = 0; I < NPV; I++) {
      v8u16 packed;
      memcpy(&packed, mb->prob[I], 16);
      v8u16 ri = __builtin_shufflevector(vzero16, packed, 0, 8, 1, 9, 2, 10, 3, 11);
      v8u16 ti = __builtin_shufflevector(vzero16, packed, 4, 12, 5, 13, 6, 14, 7, 15);
      v4f fr;
      memcpy(&fr, &ri, 16);
      v4f ft;
      memcpy(&ft, &ti, 16);

      v4f sr = sum->prob[I][0] + fr * vdw;
      v4f st = sum->prob[I][1] + ft * vdw;
      sum->prob[I][0] = sr;
      sum->prob[I][1] = st;
      prod_r *= sr;
      prod_t *= st;
    }

    v4u rb = (v4u)prod_r, tb = (v4u)prod_t;
    v4i rexp = (v4i)(rb >> 23), texp = (v4i)(tb >> 23);
    v4f rmf = (v4f)((rb & vmant) | vexp1);
    v4f tmf = (v4f)((tb & vmant) | vexp1);
    v4f rx = rmf - vone, tx = tmf - vone;
    v4f rlog = rx * (vc0 + rx * (vc1 + rx * vc2));
    v4f tlog = tx * (vc0 + tx * (vc1 + tx * vc2));
    v4f frac_f = (tlog - rlog) * vprec;
    v4i exp_diff = (texp - rexp) << TPREC_BITS;
    v4u sign = (v4u)frac_f & v4u_splat(0x80000000u);
    v4f bias = (v4f)(sign | v4u_splat(0x3F000000u));
    v4i frac_i = __builtin_convertvector(frac_f + bias, v4i);
    v4i sz = exp_diff + frac_i;

    int new_sz = sz[0] + sz[1] + sz[2] + sz[3];
    int old_sz = sizes[off];
    sizes[off] = new_sz;
    delta_cost += new_sz - old_sz;
  }
  return delta_cost;
}

static int64_t eval_evaluate(Evaluator *ev, const ModelSet *ml) {
  int new_w[MAX_MODELS] = {};
  for (int i = 0; i < ml->num_models; i++)
    new_w[ml->models[i].mask] = 1 << ml->models[i].weight;

  for (int i = 0; i < MAX_MODELS; i++) {
    if (new_w[i] != ev->active_weights[i]) {
      int64_t d = eval_adjust(ev, i, new_w[i] - ev->active_weights[i]);
      if (ev->active_weights[i] == 0)
        ev->cost += 8 * TPREC;
      else if (new_w[i] == 0)
        ev->cost -= 8 * TPREC;
      ev->active_weights[i] = new_w[i];
      ev->cost += d;
    }
  }
  return ev->cost;
}

/* mask_list restricts the estimator to those masks (NULL = all 256).
   Unlisted masks get no prediction blocks, so only sets drawn from the
   list may be evaluated against a restricted state. */
static CompState *state_new(const unsigned char *data, int size, int base_prob, Evaluator *eval, const unsigned char *ctx, const unsigned char *mask_list,
                            int num_masks) {
  CompState *cs = (CompState *)calloc(1, sizeof(CompState));
  cs->eval = eval;
  int total_bits = size * 8;
  float log_scale = 1.0f / 2048.0f;

  unsigned char *padded = alloc_padded(ctx, data, size);
  unsigned char *dp = padded + MAX_CTX;
  assert(base_prob >= 9);

  int max_blocks_per_model = (total_bits + PKG_BITS - 1) / PKG_BITS;
  int arena_capacity = (mask_list ? num_masks : 256) * max_blocks_per_model;
  cs->block_arena = (CompactPredBlock *)alloc_aligned(arena_capacity * sizeof(CompactPredBlock));
  cs->map_arena = (int *)malloc(arena_capacity * sizeof(int));

  int ht_size = prev_prime(total_bits * 2);
  CtxEntry *ht = (CtxEntry *)calloc(ht_size, sizeof(CtxEntry));

  int cursor = 0;
  int count = mask_list ? num_masks : 256;
  for (int i = 0; i < count; i++) {
    int m = mask_list ? mask_list[i] : i;
    cs->models[m].offset = cursor;
    cs->models[m].num_blocks = compute_single_model(dp, total_bits, (unsigned char)m, ht, ht_size, &cs->block_arena[cursor], &cs->map_arena[cursor], i + 1);
    cursor += cs->models[m].num_blocks;
  }
  free(ht);
  free(padded);

  eval_setup(eval, cs, total_bits, base_prob, log_scale);
  return cs;
}

static void state_destroy(CompState *cs) {
  free(cs->block_arena);
  free(cs->map_arena);
  free(cs);
}

static void hbs_init(HashBitStream *hb) { memset(hb, 0, sizeof(*hb)); }

static void hbs_free(const HashBitStream *hb) {
  free(hb->hashes);
  free(hb->bits);
  free(hb->weights);
}

static inline void hbs_push_hash(HashBitStream *hb, unsigned int v) { DYNPUSH(hb->hashes, hb->hashes_len, hb->hashes_cap, v, sizeof(unsigned int)); }

static inline void hbs_push_bit(HashBitStream *hb, int v) { DYNPUSH(hb->bits, hb->bits_len, hb->bits_cap, (unsigned char)v, sizeof(unsigned char)); }

static HashBitStream compute_hash_stream(const unsigned char *data, int size, unsigned char *ctx, const ModelSet *ml, int first, int finish) {
  int total_bits = first + size * 8;
  int num = ml->num_models;
  HashBitStream out;
  hbs_init(&out);
  out.num_weights = num;
  out.weights = (int *)malloc(num * sizeof(int));

  unsigned char *padded = alloc_padded(ctx, data, size);
  unsigned char *dp = padded + MAX_CTX;

  unsigned int ext_masks[MAX_SEARCH];
  unsigned char ctx_masks[MAX_SEARCH];
  unsigned int wmask = encode_weight_mask(ml, ctx_masks, finish);
  decode_weight_mask(wmask, num, ctx_masks, out.weights, ext_masks);

  if (first) {
    for (int m = 0; m < num; m++)
      hbs_push_hash(&out, ctx_hash_initial(ext_masks[m]));
    hbs_push_bit(&out, 1);
  }

  for (int bp = 0; bp < size * 8; bp++) {
    int bit = get_bit(dp, bp);
    for (int m = 0; m < num; m++)
      hbs_push_hash(&out, ctx_hash(dp, bp, ext_masks[m]));
    hbs_push_bit(&out, bit);
  }

  int copy = size < MAX_CTX ? size : MAX_CTX;
  if (copy > 0)
    memcpy(ctx + MAX_CTX - copy, dp + size - copy, copy);
  free(padded);
  return out;
}

/* Direct-mapped, lossy, no-probing encoder (original Crinkler scheme).
   Table is 2 bytes per slot (prob[0], prob[1]); slot = hash & dmask. Two
   different contexts that map to the same slot silently share a counter. */
static void encode_from_stream_direct(ArithCoder *ac, const HashBitStream *hb, unsigned char *dt, unsigned int dmask, int base_prob) {
  int num = hb->num_weights;
  int total_bits = (num == 0) ? hb->bits_len : (int)hb->hashes_len / num;

  /* Persistent-table mode: log every touched slot (duplicates are fine —
     re-zeroing a slot twice is harmless) so the caller can reset. */
  if (dt == serv_dt && serv_dt) {
    size_t need = (size_t)total_bits * (num ? num : 1);
    if (need > serv_undo_cap) {
      serv_undo_cap = need;
      serv_undo = (unsigned int *)realloc(serv_undo, serv_undo_cap * sizeof(unsigned int));
    }
    serv_undo_len = 0;
  }

  unsigned char *matched[MAX_SEARCH];
  int hpos = 0;
  for (int bp = 0; bp < total_bits; bp++) {
    int bit = hb->bits[bp];
    unsigned int probs[2] = {(unsigned)base_prob, (unsigned)base_prob};
    for (int m = 0; m < num; m++) {
      unsigned int h = hb->hashes[hpos++];
      unsigned int slot = h >> (32 - direct_bits);
      if (dt == serv_dt && serv_dt)
        serv_undo[serv_undo_len++] = slot;
      unsigned char *e = &dt[2u * slot];
      unsigned int shift = (1 - (((e[0] + 255) & (e[1] + 255)) >> 8)) + hb->weights[m];
      probs[0] += (unsigned)e[0] << shift;
      probs[1] += (unsigned)e[1] << shift;
      matched[m] = e;
    }
    arith_encode(ac, probs[1], probs[0], 1 - bit);
    for (int m = 0; m < num; m++) {
      unsigned char *e = matched[m];
      e[bit] += 1;
      e[1 - bit] = (e[1 - bit] + 1) >> 1;
    }
  }
}

/* The direct-mapped table is huge (2^30 slots = 2 GB) but the input is tiny,
   so its hashes touch ~370k scattered 4K pages; faulting those in costs more
   kernel time than the encode itself. Ask for transparent huge pages so the
   table faults in 2 MB chunks instead. */
static unsigned char *table_alloc(size_t bytes) {
#ifdef __linux__
  void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED)
    return NULL;
  madvise(p, bytes, MADV_HUGEPAGE); /* best-effort */
  /* Pre-fault with one WRITE per huge page: the encode reads slots before
     writing them, and a read fault maps the shared zero page whose first
     write then CoW-splits the region into 4K pages — the slow path. */
  for (size_t off = 0; off < bytes; off += 2u << 20)
    ((volatile unsigned char *)p)[off] = 0;
  return (unsigned char *)p;
#else
  return (unsigned char *)calloc(bytes, 1);
#endif
}

static void table_free(unsigned char *p, size_t bytes) {
#ifdef __linux__
  munmap(p, bytes);
#else
  (void)bytes;
  free(p);
#endif
}

static int compress_4k(const unsigned char *data, int size, unsigned char *out, const ModelSet *ml, int base_prob) {
  unsigned char ctx[MAX_CTX] = {};
  HashBitStream hb = compute_hash_stream(data, size, ctx, ml, 1, 1);
  int reps = timing_reps < 1 ? 1 : timing_reps;
  ArithCoder ac;
  int total = 0;

  {
    unsigned int dmask = (1u << direct_bits) - 1u;
    size_t dbytes = ((size_t)dmask + 1) * 2;
    unsigned char *dt = serv_dt;
    if (!dt) {
      dt = table_alloc(dbytes);
      if (!dt) {
        fprintf(stderr, "alloc(%zu) failed for direct-mapped table\n", dbytes);
        exit(1);
      }
    }
    if (verbose)
      printf("  Direct-mapped table: %u slots (%zu bytes, 2 B/slot)\n", dmask + 1, dbytes);
    double t0 = mono_sec();
    for (int r = 0; r < reps; r++) {
      if (r > 0)
        memset(dt, 0, dbytes);             /* re-zero only for subsequent timing reps */
      memset(out, 0, (size_t)size + 1024); /* coder XORs into dest */
      arith_init(&ac, out);
      encode_from_stream_direct(&ac, &hb, dt, dmask, base_prob);
    }
    g_encode_ms = (mono_sec() - t0) / reps * 1000.0;
    total = arith_finish(&ac);
    if (dt == serv_dt) {
      /* Reset only the touched slots; the table stays mapped for the next
         job. Duplicate undo entries just zero a slot twice. */
      for (size_t i = 0; i < serv_undo_len; i++) {
        unsigned char *e = &dt[2u * (size_t)serv_undo[i]];
        e[0] = 0;
        e[1] = 0;
      }
      serv_undo_len = 0;
    } else {
      table_free(dt, dbytes);
    }
  }

  hbs_free(&hb);
  return total;
}

static unsigned int real_compress_size(const unsigned char *data, int size, const ModelSet *ml, int base_prob) {
  int max_out = size + 1024;
  unsigned char *out = (unsigned char *)calloc(max_out, 1);
  int comp_bits = compress_4k(data, size, out, ml, base_prob);
  free(out);
  int header_bits = (hdr_base_bytes() + ml->num_models) * 8;
  return (unsigned int)(header_bits + comp_bits) * BIT_PREC;
}

/* Inverse of encode_from_stream_direct: same direct-mapped lossy table. */
static int decompress_4k_direct(const unsigned char *cdata, unsigned char *out, int base_prob) {
  int bitlen = 0;
  memcpy(&bitlen, cdata, hdr_bitlen_bytes()); /* 2 or 4 little-endian bytes */
  unsigned int stored_wmask;
  memcpy(&stored_wmask, cdata + hdr_bitlen_bytes(), 4); /* wmask follows bitlen */
  int num = wmask_num_models(stored_wmask);
  int data_bytes = (bitlen - 1) / 8;

  unsigned char ctx_masks[MAX_SEARCH];
  for (int i = 0; i < num; i++)
    ctx_masks[i] = cdata[hdr_base_bytes() + i];
  unsigned int ext_masks[MAX_SEARCH];
  int weights[MAX_SEARCH];
  decode_weight_mask(stored_wmask, num, ctx_masks, weights, ext_masks);

  const unsigned char *comp = cdata + hdr_base_bytes() + num;
  unsigned char *buf = (unsigned char *)calloc(data_bytes + MAX_CTX, 1);
  unsigned char *dp = buf + MAX_CTX;

  unsigned int dmask = (1u << direct_bits) - 1u;
  size_t dbytes = ((size_t)dmask + 1) * 2;
  unsigned char *dt = table_alloc(dbytes);
  if (!dt) {
    fprintf(stderr, "alloc failed for direct-mapped table\n");
    exit(1);
  }

  unsigned int range = 0x80000000u, low = 0, value = 0;
  int cpos = 0;
  for (int i = 0; i < 31; i++)
    value = (value << 1) | get_compressed_bit(comp, cpos++);

  for (int bp = 0; bp < bitlen; bp++) {
    unsigned int probs[2] = {(unsigned)base_prob, (unsigned)base_prob};
    unsigned char *matched[MAX_SEARCH];
    for (int m = 0; m < num; m++) {
      unsigned int h = (bp == 0) ? ctx_hash_initial(ext_masks[m]) : ctx_hash(dp, bp - 1, ext_masks[m]);
      unsigned char *e = &dt[2u * (h >> (32 - direct_bits))];
      unsigned int shift = (1 - (((e[0] + 255) & (e[1] + 255)) >> 8)) + weights[m];
      probs[0] += (unsigned)e[0] << shift;
      probs[1] += (unsigned)e[1] << shift;
      matched[m] = e;
    }

    unsigned int total = probs[0] + probs[1];
    unsigned int thresh = (uint64_t)range * probs[1] / total;
    unsigned int diff = value - low;
    int bit;
    if (diff < thresh) {
      range = thresh;
      bit = 1;
    } else {
      low += thresh;
      range -= thresh;
      bit = 0;
    }
    while (!(range & 0x80000000u)) {
      low <<= 1;
      range <<= 1;
      value = (value << 1) | get_compressed_bit(comp, cpos++);
    }
    for (int m = 0; m < num; m++) {
      unsigned char *e = matched[m];
      e[bit] += 1;
      e[1 - bit] = (e[1 - bit] + 1) >> 1;
    }
    if (bp > 0 && bit) {
      int dbp = bp - 1;
      dp[dbp >> 3] |= 1 << (7 - (dbp & 7));
    }
  }

  memcpy(out, dp, data_bytes);
  free(buf);
  table_free(dt, dbytes);
  return data_bytes;
}

static unsigned int approximate_weights(CompState *cs, ModelSet *ml, const unsigned char *data, int size, int base_prob) {
  for (int i = 0; i < ml->num_models; i++)
    ml->models[i].weight = __builtin_popcount(ml->models[i].mask);
  if (extreme)
    return real_compress_size(data, size, ml, base_prob);
  eval_evaluate(cs->eval, ml);
  return eval_get_size(cs->eval);
}

static unsigned int optimize_weights(CompState *cs, ModelSet *ml, const unsigned char *data, int size, int base_prob) {
  ModelSet cand = *ml;
  int idx = ml->num_models - 1;
  int dir = 1;
  int last_improved = idx;
  unsigned int best = approximate_weights(cs, ml, data, size, base_prob);
  if (ml->num_models == 0)
    return best;

  do {
    cand = *ml;
    cand.models[idx].weight += dir;
    int improved = 0;
    if (cand.models[idx].weight <= MAX_WEIGHT && cand.models[idx].weight != 255) {
      unsigned int trial;
      if (extreme) {
        trial = real_compress_size(data, size, &cand, base_prob);
      } else {
        eval_evaluate(cs->eval, &cand);
        trial = eval_get_size(cs->eval);
      }
      if (trial < best) {
        if (verbose >= 2)
          printf("    weight %02X: %d->%d, est %.1f -> %.1f bytes\n", ml->models[idx].mask, ml->models[idx].weight, cand.models[idx].weight,
                 best / (float)(BIT_PREC * 8), trial / (float)(BIT_PREC * 8));
        best = trial;
        *ml = cand;
        last_improved = idx;
        improved = 1;
      }
    }
    if (!improved) {
      if (dir == 1 && ml->models[idx].weight > 0) {
        dir = -1;
      } else {
        dir = 1;
        idx--;
        if (idx < 0)
          idx = ml->num_models - 1;
        if (idx == last_improved)
          break;
      }
    }
  } while (1);
  return best;
}

static unsigned int try_weights(CompState *cs, ModelSet *ml, int simple, const unsigned char *data, int size, int base_prob) {
  return simple ? approximate_weights(cs, ml, data, size, base_prob) : optimize_weights(cs, ml, data, size, base_prob);
}

static int model_set_cmp(const void *a, const void *b) {
  int sa = ((const ModelSet *)a)->size;
  int sb = ((const ModelSet *)b)->size;
  return (sa > sb) - (sa < sb);
}

/* mask_list restricts both the estimator and the sweep to those masks
   (NULL = full sweep over all 256). With a seed whose masks are all in the
   list, this is the warm-start search: same add/remove/weight machinery,
   candidate masks limited to the plausible vocabulary. */
static ModelSet search_best_models(const unsigned char *data, int size, const unsigned char ctx[MAX_CTX], int beam, int simple, int base_prob, int *out_size,
                                   const ModelSet *seed, const unsigned char *mask_list, int num_masks) {
  const int EFLAG = INT_MIN;
  const int nsets = beam * 2;
  ModelSet *sets = (ModelSet *)calloc(nsets, sizeof(ModelSet));
  Evaluator eval = {0};
  CompState *cs = extreme ? NULL : state_new(data, size, base_prob, &eval, ctx, mask_list, num_masks);

  unsigned char rev_masks[256];
  for (int m = 0; m <= 255; m++) {
    int v = m;
    v = ((v & 0x0F) << 4) | ((v & 0xF0) >> 4);
    v = ((v & 0x33) << 2) | ((v & 0xCC) >> 2);
    v = ((v & 0x55) << 1) | ((v & 0xAA) >> 1);
    rev_masks[m] = (unsigned char)v;
  }

  if (seed && seed->num_models > 0) {
    sets[0] = *seed;
    if (extreme) {
      sets[0].size = real_compress_size(data, size, &sets[0], base_prob) | EFLAG;
    } else {
      eval_evaluate(cs->eval, &sets[0]);
      sets[0].size = eval_get_size(cs->eval) | EFLAG;
    }
  } else {
    if (extreme) {
      ModelSet empty = {0};
      sets[0].size = real_compress_size(data, size, &empty, base_prob) | EFLAG;
    } else {
      sets[0].size = eval_get_size(cs->eval) | EFLAG;
    }
  }
  for (int s = 1; s < beam; s++)
    sets[s].size = INT_MAX;

  int masks_tried = 0, masks_accepted = 0;
  int sweep = mask_list ? num_masks : 256;

  for (int mi = 0; mi < sweep; mi++) {
    int mask = mask_list ? mask_list[mi] : rev_masks[mi];
    int mask_helped = 0;

    for (int s = 0; s < beam; s++) {
      ModelSet *cur = &sets[s];
      ModelSet *next = &sets[beam + s];
      next->size = INT_MAX;
      if (cur->size == INT_MAX)
        continue;

      int used = 0;
      for (int m = 0; m < cur->num_models; m++) {
        if (cur->models[m].mask == mask) {
          used = 1;
          break;
        }
      }

      if (!used && cur->num_models < (int)MAX_SEARCH) {
        masks_tried++;
        *next = *cur;
        next->models[cur->num_models].mask = (unsigned char)mask;
        next->models[cur->num_models].weight = 0;
        next->num_models = cur->num_models + 1;

        int old_sz = cur->size & ~EFLAG;
        if (verbose >= 2)
          printf("    -- try adding %02X:\n", mask);
        int new_sz = try_weights(cs, next, simple, data, size, base_prob);

        if (new_sz < old_sz || beam > 1) {
          int best_sz = new_sz;

          if (verbose && new_sz < INT_MAX) {
            char setbuf[512] = "";
            model_set_sprint(next, setbuf, sizeof(setbuf));
            printf("  +mask %02X -> %2d models, est %.1f bytes [%s]\n", mask, next->num_models, new_sz / (float)(BIT_PREC * 8), setbuf);
            fflush(stdout);
            mask_helped = 1;
          }

          for (int m = next->num_models - 2; m >= 0; m--) {
            Model removed = next->models[m];
            next->num_models--;
            next->models[m] = next->models[next->num_models];
            if (verbose >= 2)
              printf("    -- try removing %02X:\n", removed.mask);
            int trial = try_weights(cs, next, simple, data, size, base_prob);
            if (trial < best_sz) {
              if (verbose) {
                char setbuf[512] = "";
                model_set_sprint(next, setbuf, sizeof(setbuf));
                printf("  -mask %02X -> %2d models, est %.1f bytes [%s]\n", removed.mask, next->num_models, trial / (float)(BIT_PREC * 8), setbuf);
                fflush(stdout);
              }
              best_sz = trial;
            } else {
              next->models[m] = removed;
              next->num_models++;
            }
          }
          next->size = best_sz;
          if ((cur->size & EFLAG) && new_sz < old_sz) {
            cur->size &= ~EFLAG;
            next->size |= EFLAG;
          }
        } else {
          next->size = INT_MAX;
        }
      }
    }

    qsort(sets, nsets, sizeof(ModelSet), model_set_cmp);
    if (mask_helped)
      masks_accepted++;
    if (!verbose && !server_mode) {
      printf("\rCalculating models... %d/%d", mi + 1, sweep);
      fflush(stdout);
    }
  }

  assert((sets[0].size & EFLAG) != 0);
  sets[0].size &= ~EFLAG;
  qsort(sets, nsets, sizeof(ModelSet), model_set_cmp);

  ModelSet best = sets[0];

  if (verbose) {
    printf("\n  Search: %d masks tried, %d accepted, %d rejected\n", masks_tried, masks_accepted, masks_tried - masks_accepted);
    printf("  Final weight optimization:\n");
  }
  int final_sz = optimize_weights(cs, &best, data, size, base_prob);
  if (out_size)
    *out_size = final_sz;
  if (verbose) {
    char setbuf[512] = "";
    model_set_sprint(&best, setbuf, sizeof(setbuf));
    printf("  Final: %2d models, est %.1f bytes [%s]\n", best.num_models, final_sz / (float)(BIT_PREC * 8), setbuf);
  }

  if (!extreme) {
    state_destroy(cs);
    eval_destroy(&eval);
  }
  free(sets);
  return best;
}

static unsigned char *read_file(const char *path, int *out_size) {
  FILE *f = fopen(path, "rb");
  if (!f)
    return NULL;
  fseek(f, 0, SEEK_END);
  int sz = (int)ftell(f);
  fseek(f, 0, SEEK_SET);
  unsigned char *buf = (unsigned char *)malloc(sz);
  if ((int)fread(buf, 1, sz, f) != sz) {
    free(buf);
    fclose(f);
    return NULL;
  }
  fclose(f);
  *out_size = sz;
  return buf;
}

static int write_file(const char *path, const void *data, int size) {
  FILE *f = fopen(path, "wb");
  if (!f)
    return 0;
  fwrite(data, 1, size, f);
  fclose(f);
  return 1;
}

static int parse_models(const char *str, ModelSet *ml) {
  ml->num_models = 0;
  ml->size = 0;
  const char *p = str;
  while (*p && ml->num_models < MAX_SEARCH) {
    while (*p == ' ' || *p == ',')
      p++;
    if (!*p)
      break;
    unsigned int mask;
    unsigned int weight;
    int consumed = 0;
    if (sscanf(p, "%x:%u%n", &mask, &weight, &consumed) < 2)
      return -1;
    if (mask > 255 || weight > MAX_WEIGHT)
      return -1;
    ml->models[ml->num_models].mask = (unsigned char)mask;
    ml->models[ml->num_models].weight = (unsigned char)weight;
    ml->num_models++;
    p += consumed;
  }
  return ml->num_models;
}

static void print_usage(const char *prog) {
  printf("Usage: %s [options] <input_file>\n\nOptions:\n", prog);
  printf("  -o <file>    Output file (default: <input>.paq or <input>.bin)\n");
  printf("  -d           Decompress mode\n");
  printf("  -k <n>       Search beam width (default: %d). >1 also accepts\n", DEFAULT_BEAM);
  printf("               non-improving mask additions during search\n");
  printf("  -s           Simple search: skip per-candidate weight optimization\n");
  printf("  -m <models>  Use explicit models, skip search (e.g. \"00:1 80:2 "
         "C0:3\")\n");
  printf("  -w           Optimize weights on explicit models from -m\n");
  printf("  -b <n>       Base probability (default: %d)\n", DEFAULT_BPROB);
  printf("  -e           Extreme: use real compression during search\n");
  printf("  -H <bits>    Direct-mapped table size = 2^bits 2-byte slots\n");
  printf("               (default 24); loader DIRECT_BITS must match\n");
  printf("  -L           Large mode: 32-bit header bitlength field for inputs\n");
  printf("               >~8KB. Not stored in file; pass -L to both compress\n");
  printf("               and decompress\n");
  printf("  -R <n>       Repeat encode pass n times for stable timing\n");
  printf("  -S           Server mode: read jobs from stdin (full/warm/quit),\n");
  printf("               reply \"OK <bits> <models>\"; table persists across jobs\n");
  printf("  -v           Verbose output (use -vv for very verbose)\n");
  printf("  -p <n>       Max search passes (default: 1)\n");
  printf("  -h           Show this help\n");
}

/* Server mode (-S): persistent job loop on stdin/stdout. The direct-mapped
   table is allocated once and reset via the undo log between jobs. Requests
   are tab-separated lines:
     full\t<path>                          from-scratch search over all 256 masks
     warm\t<path>\t<seed models>[\t<extra hex masks>]   restricted sweep
     quit
   Replies: OK\t<total_bits>\t<models>  or  ERR\t<message>. The table is
   scanned for leaked state every 256 jobs; a dirty table aborts loudly. */
static int serve(int beam, int simple, int base_prob) {
  unsigned int dmask = (1u << direct_bits) - 1u;
  size_t dbytes = ((size_t)dmask + 1) * 2;
  serv_dt = table_alloc(dbytes);
  if (!serv_dt) {
    fprintf(stderr, "server: failed to allocate %zu-byte table\n", dbytes);
    return 1;
  }
  fprintf(stderr, "server: ready (2^%d slots, bprob %d)\n", direct_bits, base_prob);

  long jobs = 0;
  char line[8192];
  while (fgets(line, sizeof(line), stdin)) {
    line[strcspn(line, "\r\n")] = 0;
    if (!line[0])
      continue;
    if (!strcmp(line, "quit"))
      break;

    char *save = NULL;
    char *cmd = strtok_r(line, "\t", &save);
    char *path = strtok_r(NULL, "\t", &save);
    if (!cmd || !path) {
      printf("ERR\tbad request\n");
      fflush(stdout);
      continue;
    }

    int data_size = 0;
    unsigned char *data = read_file(path, &data_size);
    if (!data) {
      printf("ERR\tcannot read %s\n", path);
      fflush(stdout);
      continue;
    }
    if (!large_field && data_size * 8 + 1 > 65535) {
      printf("ERR\tinput too large for 16-bit bitlength\n");
      free(data);
      fflush(stdout);
      continue;
    }

    ModelSet ml;
    int est = 0;
    unsigned char ctx[MAX_CTX] = {};
    if (!strcmp(cmd, "warm")) {
      char *seed_str = strtok_r(NULL, "\t", &save);
      char *extra = strtok_r(NULL, "\t", &save);
      ModelSet seed = {0};
      if (!seed_str || parse_models(seed_str, &seed) < 1) {
        printf("ERR\tbad seed models\n");
        free(data);
        fflush(stdout);
        continue;
      }
      unsigned char list[256];
      int seen[256] = {0};
      int n = 0;
      for (int i = 0; i < seed.num_models; i++) {
        int m = seed.models[i].mask;
        if (!seen[m]) {
          seen[m] = 1;
          list[n++] = (unsigned char)m;
        }
      }
      if (extra) {
        char *sv2 = NULL;
        for (char *t = strtok_r(extra, " ", &sv2); t; t = strtok_r(NULL, " ", &sv2)) {
          unsigned int m;
          if (sscanf(t, "%x", &m) == 1 && m <= 255 && !seen[m]) {
            seen[m] = 1;
            list[n++] = (unsigned char)m;
          }
        }
      }
      ml = search_best_models(data, data_size, ctx, beam, simple, base_prob, &est, &seed, list, n);
    } else if (!strcmp(cmd, "full")) {
      ml = search_best_models(data, data_size, ctx, beam, simple, base_prob, &est, NULL, NULL, 0);
    } else {
      printf("ERR\tunknown command '%s'\n", cmd);
      free(data);
      fflush(stdout);
      continue;
    }

    int max_out = data_size + 1024;
    unsigned char *out_buf = (unsigned char *)calloc(max_out, 1);
    int comp_bits = compress_4k(data, data_size, out_buf, &ml, base_prob);
    int total_bits = (hdr_base_bytes() + ml.num_models) * 8 + comp_bits;
    free(out_buf);
    free(data);

    char setbuf[512] = "";
    model_set_sprint(&ml, setbuf, sizeof(setbuf));
    printf("OK\t%d\t%s\n", total_bits, setbuf);
    fflush(stdout);

    if (++jobs % 256 == 0) {
      for (size_t i = 0; i < dbytes; i++) {
        if (serv_dt[i]) {
          fprintf(stderr, "server: FATAL: table dirty at byte %zu after reset (job %ld)\n", i, jobs);
          exit(2);
        }
      }
    }
  }
  return 0;
}

int main(int argc, char *argv[]) {
  const char *output_file = NULL;
  int beam = DEFAULT_BEAM;
  int simple = 0;
  int base_prob = DEFAULT_BPROB;
  int decompress = 0;
  int max_passes = 1;
  ModelSet explicit_models = {0};
  int have_explicit_models = 0;
  int optimize_explicit_weights = 0;

  int opt;
  while ((opt = getopt(argc, argv, "o:m:b:p:k:H:R:sdwehvLS")) != -1) {
    switch (opt) {
    case 'S':
      server_mode = 1;
      break;
    case 'o':
      output_file = optarg;
      break;
    case 'd':
      decompress = 1;
      break;
    case 'k':
      beam = atoi(optarg);
      if (beam < 1) {
        fprintf(stderr, "Beam width must be >= 1\n");
        return 1;
      }
      break;
    case 's':
      simple = 1;
      break;
    case 'm': {
      int n = parse_models(optarg, &explicit_models);
      if (n < 1) {
        fprintf(stderr, "Invalid model string: '%s'\n", optarg);
        fprintf(stderr, "Expected format: \"00:1 80:2 C0:3\" (hex_mask:weight)\n");
        return 1;
      }
      have_explicit_models = 1;
      break;
    }
    case 'w':
      optimize_explicit_weights = 1;
      break;
    case 'e':
      extreme = 1;
      break;
    case 'H':
      direct_bits = atoi(optarg);
      if (direct_bits < 1 || direct_bits > 30) {
        fprintf(stderr, "Direct-map bits must be 1..30 (table = 2^bits slots)\n");
        return 1;
      }
      break;
    case 'L':
      large_field = 1;
      break;
    case 'R':
      timing_reps = atoi(optarg);
      if (timing_reps < 1) {
        fprintf(stderr, "Reps must be >= 1\n");
        return 1;
      }
      break;
    case 'b':
      base_prob = atoi(optarg);
      if (base_prob < 9) {
        fprintf(stderr, "Base prob must be >= 9\n");
        return 1;
      }
      break;
    case 'h':
      print_usage(argv[0]);
      return 0;
    case 'v':
      verbose++;
      break;
    case 'p':
      max_passes = atoi(optarg);
      if (max_passes < 1) {
        fprintf(stderr, "Passes must be >= 1\n");
        return 1;
      }
      break;
    default:
      print_usage(argv[0]);
      return 1;
    }
  }
  if (server_mode)
    return serve(beam, simple, base_prob);

  if (optind >= argc) {
    fprintf(stderr, "Error: no input file specified\n");
    print_usage(argv[0]);
    return 1;
  }

  const char *input_file = argv[optind];
  int data_size;
  unsigned char *data = read_file(input_file, &data_size);
  if (!data) {
    fprintf(stderr, "Failed to read '%s'\n", input_file);
    return 1;
  }

  char default_out[512];

  if (decompress) {
    if (!output_file) {
      int len = strlen(input_file);
      if (len > 4 && !strcmp(input_file + len - 4, ".paq"))
        snprintf(default_out, sizeof(default_out), "%.*s", len - 4, input_file);
      else
        snprintf(default_out, sizeof(default_out), "%s.bin", input_file);
      output_file = default_out;
    }

    printf("Input:       %s (%d bytes)\n", input_file, data_size);
    printf("Base prob:   %d\n", base_prob);

    if (data_size < hdr_base_bytes()) {
      fprintf(stderr, "Input too small to be a valid .paq file\n");
      free(data);
      return 1;
    }

    int bitlen = 0;
    memcpy(&bitlen, data, hdr_bitlen_bytes()); /* 2 or 4 little-endian bytes */
    unsigned int wm;
    memcpy(&wm, data + hdr_bitlen_bytes(), 4);
    int num_models = wmask_num_models(wm);

    if (bitlen < 1 || hdr_base_bytes() + num_models > data_size) {
      fprintf(stderr, "Corrupt header (bitlen=%d, models=%d, filesize=%d)\n", bitlen, num_models, data_size);
      free(data);
      return 1;
    }

    int out_sz = (bitlen - 1) / 8;
    printf("Bitlength:   %d (%d data bytes)\n", bitlen, out_sz);
    printf("Models:      %d\n", num_models);

    unsigned char *out_data = (unsigned char *)calloc(out_sz + 16, 1);
    int decoded = decompress_4k_direct(data, out_data, base_prob);

    if (!write_file(output_file, out_data, decoded)) {
      fprintf(stderr, "Failed to open output '%s'\n", output_file);
      free(out_data);
      free(data);
      return 1;
    }
    printf("Output:      %s (%d bytes)\n", output_file, decoded);
    free(out_data);
    free(data);
    return 0;
  }

  if (!output_file) {
    snprintf(default_out, sizeof(default_out), "%s.paq", input_file);
    output_file = default_out;
  }

  int bitlen = data_size * 8 + 1;
  if (!large_field && bitlen > 65535) {
    fprintf(stderr,
            "Input too large for 16-bit bitlength (%d bits); pass -L for a "
            "32-bit field\n",
            bitlen);
    free(data);
    return 1;
  }

  printf("Input:       %s (%d bytes)\n", input_file, data_size);
  printf("Search:      beam %d%s%s\n", beam, simple ? " simple" : "", extreme ? " extreme" : "");
  printf("Base prob:   %d\n", base_prob);
  if (max_passes > 1 && !have_explicit_models)
    printf("Max passes:  %d\n", max_passes);

  unsigned char ctx[MAX_CTX] = {};
  int est_size = 0;
  ModelSet ml;
  double t_search = mono_sec();

  if (have_explicit_models) {
    ml = explicit_models;
    printf("Models:      ");
    model_set_print(&ml, stdout);
    if (optimize_explicit_weights) {
      printf("Optimizing weights for %d explicit models...\n", ml.num_models);
      unsigned char wmasks[MAX_SEARCH];
      for (int i = 0; i < ml.num_models; i++)
        wmasks[i] = ml.models[i].mask;
      Evaluator eval = {0};
      CompState *cs = extreme ? NULL : state_new(data, data_size, base_prob, &eval, ctx, wmasks, ml.num_models);
      est_size = optimize_weights(cs, &ml, data, data_size, base_prob);
      if (!extreme) {
        state_destroy(cs);
        eval_destroy(&eval);
      }
      printf("Optimized:   ");
      model_set_print(&ml, stdout);
      printf("Estimated:   %.3f bytes\n", est_size / (float)(BIT_PREC * 8));
    } else {
      printf("Skipping search, using %d explicit models\n", ml.num_models);
    }
  } else {
    ml = search_best_models(data, data_size, ctx, beam, simple, base_prob, &est_size, NULL, NULL, 0);

    for (int pass = 2; pass <= max_passes; pass++) {
      int prev_size = est_size;
      if (verbose)
        printf("\n  Pass %d (seeded with %d models):\n", pass, ml.num_models);
      ml = search_best_models(data, data_size, ctx, beam, simple, base_prob, &est_size, &ml, NULL, 0);
      if (est_size >= prev_size) {
        if (verbose)
          printf("  No improvement, stopping.\n");
        break;
      }
      if (verbose)
        printf("  Pass %d improved: %.1f -> %.1f bytes\n", pass, prev_size / (float)(BIT_PREC * 8), est_size / (float)(BIT_PREC * 8));
    }

    printf("\nEstimated:   %.3f bytes\n", est_size / (float)(BIT_PREC * 8));
    printf("Models:      ");
    model_set_print(&ml, stdout);
  }

  double search_ms = (mono_sec() - t_search) * 1000.0;

  int max_out = data_size + 1024;
  unsigned char *out_buf = (unsigned char *)calloc(max_out, 1);
  int comp_bits = compress_4k(data, data_size, out_buf, &ml, base_prob);
  int comp_bytes = (comp_bits + 7) / 8;

  unsigned char ordered_masks[MAX_SEARCH];
  unsigned int wmask = encode_weight_mask(&ml, ordered_masks, 1);

  int header_bytes = hdr_base_bytes() + ml.num_models;
  int total_bytes = header_bytes + comp_bytes;
  int total_bits = header_bytes * 8 + comp_bits;

  if (verbose) {
    printf("Raw:         %d bytes %d bits (%.2f%%)\n", comp_bytes, comp_bits, 100.0f * comp_bytes / data_size);
    printf("Weightmask:  %08X\n", wmask);
    printf("Padding:     %d bits\n", total_bytes * 8 - total_bits);
  }
  printf("Compressed:  %d bytes %d bits (%.2f%%)\n", total_bytes, total_bits, 100.0f * total_bytes / data_size);
  printf("Table:       direct-mapped (lossy), 2^%d slots\n", direct_bits);
  printf("Search time: %.1f ms\n", search_ms);
  printf("Encode time: %.3f ms/iter (reps=%d)\n", g_encode_ms, timing_reps);

  unsigned char header[8];
  unsigned int bl = (unsigned int)bitlen;
  memcpy(header, &bl, hdr_bitlen_bytes());        /* bitlen: 2 or 4 bytes */
  memcpy(header + hdr_bitlen_bytes(), &wmask, 4); /* wmask follows bitlen */

  FILE *fout = fopen(output_file, "wb");
  if (!fout) {
    fprintf(stderr, "Failed to open output '%s'\n", output_file);
    free(out_buf);
    free(data);
    return 1;
  }
  fwrite(header, 1, hdr_base_bytes(), fout);
  fwrite(ordered_masks, 1, ml.num_models, fout);
  fwrite(out_buf, 1, comp_bytes, fout);
  fclose(fout);

  printf("Output:      %s (%d bytes)\n", output_file, total_bytes);

  free(out_buf);
  free(data);
  return 0;
}
