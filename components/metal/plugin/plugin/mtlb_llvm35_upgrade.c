/* SPDX-License-Identifier: MIT */
/*
 * mtlb_llvm35_upgrade.c — Zero-dependency pure-C11 lossless upgrader from legacy
 * Apple Metal AIR 1.x / LLVM 3.5 bitcode (MTLB v2.1 / v2.2) to modern LLVM 5.0+
 * bitcode accepted by metal2vulkan-air (RedwoodMetal).
 *
 * Upgrades ONLY the 5 legacy LLVM 3.5 bitcode encodings:
 *   1. METADATA_BLOCK (15):
 *      - METADATA_STRING_OLD (1) -> batched/single METADATA_STRINGS (35) with VBR6+blob abbrev
 *      - METADATA_OLD_NODE (8)   -> METADATA_VALUE (2) for constant operands + METADATA_NODE (3)
 *      - METADATA_KIND (6)       -> moved to sibling METADATA_KIND_BLOCK (22)
 *      - Remaps MdIds in METADATA_NODE (3), METADATA_NAMED_NODE (10), METADATA_ATTACHMENT (11)
 *   2. FUNCTION_BLOCK (12):
 *      - INST_INBOUNDS_GEP_OLD (30) / INST_GEP_OLD (4) -> FUNC_GEP (43) [inbounds, src_ty, ...]
 *      - INST_LOAD (20) without explicit type          -> insert pointee_ty after ptr
 *      - INST_CALL (34) without CALL_EXPLICIT_TYPE     -> set bit 15 and insert fn_ty
 *      - INST_STORE_OLD (24)                           -> FUNC_STORE (44)
 *      - INST_SELECT_OLD (5)                           -> FUNC_VSELECT (29)
 *   3. MTLB container:
 *      - Rewrites bitcode payloads, updates OFFT & SHA-256 HASH, and ensures MDSZ is present.
 */
#include "mtlb_llvm35_upgrade.h"

#include <stdlib.h>
#include <string.h>

/* ==================== Minimal FIPS 180-4 SHA-256 ==================== */

static const uint32_t SHA_K[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};

static inline uint32_t rotr32(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

static void sha256_block(uint32_t st[8], const uint8_t b[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)b[i*4]<<24)|((uint32_t)b[i*4+1]<<16)|((uint32_t)b[i*4+2]<<8)|b[i*4+3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(w[i-15],7) ^ rotr32(w[i-15],18) ^ (w[i-15]>>3);
        uint32_t s1 = rotr32(w[i-2],17) ^ rotr32(w[i-2],19) ^ (w[i-2]>>10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint32_t a=st[0],c=st[2],d=st[3],e=st[4],f=st[5],g=st[6],h=st[7],bv=st[1];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = rotr32(e,6)^rotr32(e,11)^rotr32(e,25);
        uint32_t ch = (e&f)^((~e)&g);
        uint32_t t1 = h + S1 + ch + SHA_K[i] + w[i];
        uint32_t S0 = rotr32(a,2)^rotr32(a,13)^rotr32(a,22);
        uint32_t maj = (a&bv)^(a&c)^(bv&c);
        uint32_t t2 = S0 + maj;
        h=g; g=f; f=e; e=d+t1; d=c; c=bv; bv=a; a=t1+t2;
    }
    st[0]+=a; st[1]+=bv; st[2]+=c; st[3]+=d; st[4]+=e; st[5]+=f; st[6]+=g; st[7]+=h;
}

static void sha256_calc(const uint8_t *data, size_t len, uint8_t out[32]) {
    uint32_t st[8] = {
        0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
        0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19
    };
    size_t i = 0;
    while (i + 64 <= len) { sha256_block(st, data + i); i += 64; }
    uint8_t tail[128];
    memset(tail, 0, sizeof(tail));
    size_t rem = len - i;
    if (rem) memcpy(tail, data + i, rem);
    tail[rem] = 0x80;
    size_t pad_len = (rem + 9 <= 64) ? 64 : 128;
    uint64_t bits = (uint64_t)len * 8ULL;
    for (int k = 0; k < 8; k++) tail[pad_len - 1 - k] = (uint8_t)(bits >> (k * 8));
    sha256_block(st, tail);
    if (pad_len == 128) sha256_block(st, tail + 64);
    for (int k = 0; k < 8; k++) {
        out[k*4]   = (uint8_t)(st[k] >> 24);
        out[k*4+1] = (uint8_t)(st[k] >> 16);
        out[k*4+2] = (uint8_t)(st[k] >> 8);
        out[k*4+3] = (uint8_t)(st[k]);
    }
}

/* ==================== Little-endian helpers ==================== */

static inline uint16_t rd16(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static inline uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24);
}
static inline uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p+4) << 32); }
static inline void wr16(uint8_t *p, uint16_t v) { p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); }
static inline void wr32(uint8_t *p, uint32_t v) {
    p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); p[2]=(uint8_t)(v>>16); p[3]=(uint8_t)(v>>24);
}
static inline void wr64(uint8_t *p, uint64_t v) { wr32(p, (uint32_t)v); wr32(p+4, (uint32_t)(v>>32)); }

/* ==================== Bitstream Reader ==================== */

typedef struct {
    const uint8_t *data;
    size_t len;
    size_t bit_pos;
    int err;
} BitReader;

static uint64_t br_read(BitReader *r, unsigned bits) {
    if (bits == 0) return 0;
    if (bits > 64 || r->bit_pos + bits > r->len * 8) { r->err = 1; return 0; }
    uint64_t out = 0;
    for (unsigned i = 0; i < bits; i++) {
        size_t bp = r->bit_pos++;
        uint64_t bit = (r->data[bp >> 3] >> (bp & 7)) & 1ULL;
        out |= (bit << i);
    }
    return out;
}

static uint64_t br_vbr(BitReader *r, unsigned width) {
    if (width < 2 || width > 32) { r->err = 1; return 0; }
    uint64_t res = 0;
    unsigned shift = 0;
    uint64_t cont = 1ULL << (width - 1);
    uint64_t mask = cont - 1ULL;
    for (int iter = 0; iter < 16; iter++) {
        uint64_t piece = br_read(r, width);
        if (r->err) return 0;
        res |= (piece & mask) << shift;
        if (!(piece & cont)) return res;
        shift += (width - 1);
        if (shift >= 64) { r->err = 1; return 0; }
    }
    r->err = 1;
    return 0;
}

static void br_align32(BitReader *r) {
    size_t rem = r->bit_pos & 31U;
    if (rem) r->bit_pos += (32U - rem);
    if (r->bit_pos > r->len * 8) r->err = 1;
}

static uint64_t br_char6(BitReader *r) {
    static const char tbl[65] =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._";
    uint64_t v = br_read(r, 6);
    return (uint64_t)(uint8_t)tbl[v & 63];
}

/* ==================== Bitstream Writer ==================== */

typedef struct {
    uint8_t *data;
    size_t cap;
    size_t bit_pos;
    int err;
} BitWriter;

static void bw_init(BitWriter *w, size_t init_cap) {
    w->data = (uint8_t *)calloc(1, init_cap);
    w->cap = w->data ? init_cap : 0;
    w->bit_pos = 0;
    w->err = w->data ? 0 : 1;
}

static void bw_free(BitWriter *w) {
    free(w->data);
    w->data = NULL;
    w->cap = w->bit_pos = 0;
}

static void bw_reserve_bytes(BitWriter *w, size_t need_bytes) {
    if (w->err) return;
    if (need_bytes <= w->cap) return;
    size_t ncap = w->cap ? w->cap : 4096;
    while (ncap < need_bytes) ncap *= 2;
    uint8_t *nd = (uint8_t *)realloc(w->data, ncap);
    if (!nd) { w->err = 1; return; }
    memset(nd + w->cap, 0, ncap - w->cap);
    w->data = nd;
    w->cap = ncap;
}

static void bw_write(BitWriter *w, uint64_t val, unsigned bits) {
    if (w->err || bits == 0) return;
    bw_reserve_bytes(w, (w->bit_pos + bits + 7) / 8 + 8);
    if (w->err) return;
    for (unsigned i = 0; i < bits; i++) {
        if ((val >> i) & 1ULL) {
            w->data[w->bit_pos >> 3] |= (uint8_t)(1U << (w->bit_pos & 7));
        }
        w->bit_pos++;
    }
}

static void bw_vbr(BitWriter *w, uint64_t val, unsigned width) {
    uint64_t cont = 1ULL << (width - 1);
    uint64_t mask = cont - 1ULL;
    for (;;) {
        uint64_t chunk = val & mask;
        val >>= (width - 1);
        if (val) bw_write(w, chunk | cont, width);
        else { bw_write(w, chunk, width); break; }
    }
}

static void bw_align32(BitWriter *w) {
    size_t rem = w->bit_pos & 31U;
    if (rem) bw_write(w, 0, (unsigned)(32U - rem));
}

static void bw_write_bytes_aligned(BitWriter *w, const uint8_t *src, size_t n) {
    bw_align32(w);
    if (w->err) return;
    size_t byte_pos = w->bit_pos >> 3;
    bw_reserve_bytes(w, byte_pos + n + 8);
    if (w->err) return;
    if (n) memcpy(w->data + byte_pos, src, n);
    w->bit_pos += n * 8;
    bw_align32(w);
}

static size_t bw_enter_subblock(BitWriter *w, unsigned parent_cl, uint32_t block_id, unsigned new_cl) {
    bw_write(w, 1 /* ENTER_SUBBLOCK */, parent_cl);
    bw_vbr(w, block_id, 8);
    bw_vbr(w, new_cl, 4);
    bw_align32(w);
    size_t len_word_byte_off = w->bit_pos >> 3;
    bw_write(w, 0, 32); /* placeholder word count */
    return len_word_byte_off;
}

static void bw_end_block(BitWriter *w, unsigned cl, size_t len_word_byte_off) {
    bw_write(w, 0 /* END_BLOCK */, cl);
    bw_align32(w);
    if (w->err) return;
    size_t end_byte = w->bit_pos >> 3;
    uint32_t words = (uint32_t)((end_byte - (len_word_byte_off + 4)) / 4);
    wr32(w->data + len_word_byte_off, words);
}

static void bw_unabbrev(BitWriter *w, unsigned cl, uint32_t code, const uint64_t *ops, size_t nops) {
    bw_write(w, 3 /* UNABBREV_RECORD */, cl);
    bw_vbr(w, code, 6);
    bw_vbr(w, nops, 6);
    for (size_t i = 0; i < nops; i++) bw_vbr(w, ops[i], 6);
}

/* ==================== Abbrev Decoder ==================== */

enum {
    ABV_LITERAL = 0,
    ABV_FIXED   = 1,
    ABV_VBR     = 2,
    ABV_ARRAY   = 3,
    ABV_CHAR6   = 4,
    ABV_BLOB    = 5
};

typedef struct {
    uint8_t kind;
    uint64_t val; /* literal value or bit width */
} AbbrevOp;

typedef struct {
    AbbrevOp *ops;
    size_t nops;
} Abbrev;

typedef struct {
    Abbrev *items;
    size_t count;
    size_t cap;
} AbbrevList;

static void abv_list_free(AbbrevList *l) {
    for (size_t i = 0; i < l->count; i++) free(l->items[i].ops);
    free(l->items);
    l->items = NULL;
    l->count = l->cap = 0;
}

static int abv_list_push(AbbrevList *l, const Abbrev *a) {
    if (l->count == l->cap) {
        size_t nc = l->cap ? l->cap * 2 : 8;
        Abbrev *ni = (Abbrev *)realloc(l->items, nc * sizeof(Abbrev));
        if (!ni) return -1;
        l->items = ni;
        l->cap = nc;
    }
    Abbrev cp;
    cp.nops = a->nops;
    cp.ops = (AbbrevOp *)malloc(a->nops * sizeof(AbbrevOp));
    if (!cp.ops && a->nops) return -1;
    if (a->nops) memcpy(cp.ops, a->ops, a->nops * sizeof(AbbrevOp));
    l->items[l->count++] = cp;
    return 0;
}

static int br_read_abbrev_def(BitReader *r, Abbrev *out) {
    uint64_t n = br_vbr(r, 5);
    if (r->err || n == 0 || n > 1024) { r->err = 1; return -1; }
    out->ops = (AbbrevOp *)calloc((size_t)n, sizeof(AbbrevOp));
    if (!out->ops) { r->err = 1; return -1; }
    out->nops = (size_t)n;
    for (size_t i = 0; i < (size_t)n; i++) {
        uint64_t is_lit = br_read(r, 1);
        if (is_lit) {
            out->ops[i].kind = ABV_LITERAL;
            out->ops[i].val = br_vbr(r, 8);
        } else {
            uint64_t enc = br_read(r, 3);
            if (enc == ABV_FIXED || enc == ABV_VBR) {
                out->ops[i].kind = (uint8_t)enc;
                out->ops[i].val = br_vbr(r, 5);
            } else if (enc == ABV_ARRAY || enc == ABV_CHAR6 || enc == ABV_BLOB) {
                out->ops[i].kind = (uint8_t)enc;
                out->ops[i].val = 0;
            } else {
                r->err = 1;
            }
        }
        if (r->err) { free(out->ops); out->ops = NULL; return -1; }
    }
    return 0;
}

/* ==================== Dynamic Record / AST Representation ==================== */

typedef struct {
    uint32_t code;
    uint64_t *ops;
    size_t nops;
    uint8_t *blob;
    size_t blob_len;
} BcRecord;

typedef struct BcBlock BcBlock;
typedef struct {
    int is_block;
    BcRecord rec;
    BcBlock *blk;
} BcItem;

struct BcBlock {
    uint32_t id;
    BcItem *items;
    size_t nitems;
    size_t cap;
};

static void bc_block_free(BcBlock *b) {
    if (!b) return;
    for (size_t i = 0; i < b->nitems; i++) {
        if (b->items[i].is_block) bc_block_free(b->items[i].blk);
        else { free(b->items[i].rec.ops); free(b->items[i].rec.blob); }
    }
    free(b->items);
    free(b);
}

static BcItem *bc_block_add(BcBlock *b) {
    if (b->nitems == b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 16;
        BcItem *ni = (BcItem *)realloc(b->items, nc * sizeof(BcItem));
        if (!ni) return NULL;
        b->items = ni;
        b->cap = nc;
    }
    BcItem *it = &b->items[b->nitems++];
    memset(it, 0, sizeof(*it));
    return it;
}

typedef struct {
    uint32_t block_id;
    AbbrevList abbrevs;
} BlockInfoEntry;

typedef struct {
    BlockInfoEntry *entries;
    size_t count;
    size_t cap;
} BlockInfo;

static void bi_free(BlockInfo *bi) {
    for (size_t i = 0; i < bi->count; i++) abv_list_free(&bi->entries[i].abbrevs);
    free(bi->entries);
    bi->entries = NULL;
    bi->count = bi->cap = 0;
}

static AbbrevList *bi_get(BlockInfo *bi, uint32_t bid, int create) {
    for (size_t i = 0; i < bi->count; i++)
        if (bi->entries[i].block_id == bid) return &bi->entries[i].abbrevs;
    if (!create) return NULL;
    if (bi->count == bi->cap) {
        size_t nc = bi->cap ? bi->cap * 2 : 8;
        BlockInfoEntry *ne = (BlockInfoEntry *)realloc(bi->entries, nc * sizeof(BlockInfoEntry));
        if (!ne) return NULL;
        bi->entries = ne;
        bi->cap = nc;
    }
    BlockInfoEntry *e = &bi->entries[bi->count++];
    memset(e, 0, sizeof(*e));
    e->block_id = bid;
    return &e->abbrevs;
}

static int parse_blockinfo(BitReader *r, unsigned cl, BlockInfo *bi) {
    uint32_t cur_bid = 0;
    for (;;) {
        uint64_t abv = br_read(r, cl);
        if (r->err) return -1;
        if (abv == 0) { br_align32(r); return r->err ? -1 : 0; }
        else if (abv == 2) {
            Abbrev a;
            if (br_read_abbrev_def(r, &a) < 0) return -1;
            AbbrevList *al = bi_get(bi, cur_bid, 1);
            int rc = al ? abv_list_push(al, &a) : -1;
            free(a.ops);
            if (rc < 0) return -1;
        } else if (abv == 3) {
            uint64_t code = br_vbr(r, 6);
            uint64_t nops = br_vbr(r, 6);
            if (r->err || nops > 65536) return -1;
            uint64_t first = 0;
            for (uint64_t i = 0; i < nops; i++) {
                uint64_t v = br_vbr(r, 6);
                if (i == 0) first = v;
            }
            if (r->err) return -1;
            if (code == 1 /* SETBID */ && nops >= 1) cur_bid = (uint32_t)first;
        } else {
            return -1;
        }
    }
}

static int rec_push_op(BcRecord *rec, size_t *cap, uint64_t v) {
    if (rec->nops == *cap) {
        size_t nc = *cap ? (*cap * 2) : 16;
        uint64_t *no = (uint64_t *)realloc(rec->ops, nc * sizeof(uint64_t));
        if (!no) return -1;
        rec->ops = no;
        *cap = nc;
    }
    rec->ops[rec->nops++] = v;
    return 0;
}

static int read_abbrev_scalar(BitReader *r, const AbbrevOp *op, uint64_t *out) {
    switch (op->kind) {
        case ABV_LITERAL: *out = op->val; return 0;
        case ABV_FIXED:   *out = br_read(r, (unsigned)op->val); return r->err ? -1 : 0;
        case ABV_VBR:     *out = br_vbr(r, (unsigned)op->val); return r->err ? -1 : 0;
        case ABV_CHAR6:   *out = br_char6(r); return r->err ? -1 : 0;
        default: return -1;
    }
}

static int read_abbrev_record(BitReader *r, const Abbrev *ab, BcRecord *rec) {
    memset(rec, 0, sizeof(*rec));
    size_t cap = 0;
    uint64_t vals_code = 0;
    int have_code = 0;
    for (size_t i = 0; i < ab->nops; i++) {
        const AbbrevOp *op = &ab->ops[i];
        if (op->kind == ABV_ARRAY) {
            if (i + 1 >= ab->nops) return -1;
            const AbbrevOp *elem = &ab->ops[++i];
            uint64_t n = br_vbr(r, 6);
            if (r->err || n > 1000000) return -1;
            for (uint64_t k = 0; k < n; k++) {
                uint64_t v = 0;
                if (read_abbrev_scalar(r, elem, &v) < 0) return -1;
                if (!have_code) { vals_code = v; have_code = 1; }
                else if (rec_push_op(rec, &cap, v) < 0) return -1;
            }
        } else if (op->kind == ABV_BLOB) {
            uint64_t n = br_vbr(r, 6);
            br_align32(r);
            if (r->err || n > 16 * 1024 * 1024) return -1;
            size_t bp = r->bit_pos >> 3;
            if (bp + (size_t)n > r->len) { r->err = 1; return -1; }
            rec->blob = (uint8_t *)malloc((size_t)n + 1);
            if (!rec->blob) return -1;
            if (n) memcpy(rec->blob, r->data + bp, (size_t)n);
            rec->blob[n] = 0;
            rec->blob_len = (size_t)n;
            r->bit_pos += (size_t)n * 8;
            br_align32(r);
        } else {
            uint64_t v = 0;
            if (read_abbrev_scalar(r, op, &v) < 0) return -1;
            if (!have_code) { vals_code = v; have_code = 1; }
            else if (rec_push_op(rec, &cap, v) < 0) return -1;
        }
    }
    if (!have_code || r->err) return -1;
    rec->code = (uint32_t)vals_code;
    return 0;
}

static BcBlock *parse_block(BitReader *r, uint32_t bid, unsigned cl, BlockInfo *bi) {
    BcBlock *blk = (BcBlock *)calloc(1, sizeof(BcBlock));
    if (!blk) return NULL;
    blk->id = bid;

    AbbrevList abvs = {0};
    AbbrevList *inherited = bi_get(bi, bid, 0);
    if (inherited) {
        for (size_t i = 0; i < inherited->count; i++) {
            if (abv_list_push(&abvs, &inherited->items[i]) < 0) goto fail;
        }
    }

    for (;;) {
        uint64_t abv = br_read(r, cl);
        if (r->err) goto fail;
        if (abv == 0 /* END_BLOCK */) {
            br_align32(r);
            if (r->err) goto fail;
            abv_list_free(&abvs);
            return blk;
        } else if (abv == 1 /* ENTER_SUBBLOCK */) {
            uint32_t sub_id = (uint32_t)br_vbr(r, 8);
            unsigned sub_cl = (unsigned)br_vbr(r, 4);
            br_align32(r);
            uint32_t sub_words = (uint32_t)br_read(r, 32);
            (void)sub_words;
            if (r->err || sub_cl < 2 || sub_cl > 32) goto fail;
            if (sub_id == 0 /* BLOCKINFO_BLOCK */) {
                if (parse_blockinfo(r, sub_cl, bi) < 0) goto fail;
            } else {
                BcBlock *sub = parse_block(r, sub_id, sub_cl, bi);
                if (!sub) goto fail;
                BcItem *it = bc_block_add(blk);
                if (!it) { bc_block_free(sub); goto fail; }
                it->is_block = 1;
                it->blk = sub;
            }
        } else if (abv == 2 /* DEFINE_ABBREV */) {
            Abbrev a;
            if (br_read_abbrev_def(r, &a) < 0) goto fail;
            int rc = abv_list_push(&abvs, &a);
            free(a.ops);
            if (rc < 0) goto fail;
        } else if (abv == 3 /* UNABBREV_RECORD */) {
            uint64_t code = br_vbr(r, 6);
            uint64_t nops = br_vbr(r, 6);
            if (r->err || nops > 1000000) goto fail;
            BcItem *it = bc_block_add(blk);
            if (!it) goto fail;
            it->rec.code = (uint32_t)code;
            if (nops) {
                it->rec.ops = (uint64_t *)malloc((size_t)nops * sizeof(uint64_t));
                if (!it->rec.ops) goto fail;
                it->rec.nops = (size_t)nops;
                for (uint64_t i = 0; i < nops; i++) it->rec.ops[i] = br_vbr(r, 6);
            }
            if (r->err) goto fail;
        } else {
            size_t idx = (size_t)(abv - 4);
            if (idx >= abvs.count) goto fail;
            BcItem *it = bc_block_add(blk);
            if (!it) goto fail;
            if (read_abbrev_record(r, &abvs.items[idx], &it->rec) < 0) goto fail;
        }
    }

fail:
    abv_list_free(&abvs);
    bc_block_free(blk);
    return NULL;
}

/* ==================== Type & Value Tracker ==================== */

enum {
    TY_OTHER = 0,
    TY_VOID,
    TY_INT,
    TY_PTR,
    TY_ARRAY,
    TY_VECTOR,
    TY_STRUCT,
    TY_FUNC,
    TY_METADATA
};

typedef struct {
    uint8_t kind;
    uint32_t elem_ty;      /* PTR pointee, ARRAY/VECTOR elem, FUNC ret_ty */
    uint32_t addrspace;    /* PTR addrspace */
    uint32_t int_bits;     /* INT bitwidth */
    uint64_t num_elems;    /* ARRAY/VECTOR count */
    uint32_t *fields;      /* STRUCT fields or FUNC param types */
    size_t nfields;
} BcType;

typedef struct {
    BcType *types;
    size_t ntypes;
    size_t cap;
    int32_t void_ty;
    int32_t md_ty;
    int32_t i1_ty;
} TypeTable;

static void tt_free(TypeTable *t) {
    for (size_t i = 0; i < t->ntypes; i++) free(t->types[i].fields);
    free(t->types);
    memset(t, 0, sizeof(*t));
}

static int tt_push(TypeTable *t, const BcType *ty) {
    if (t->ntypes == t->cap) {
        size_t nc = t->cap ? t->cap * 2 : 32;
        BcType *nt = (BcType *)realloc(t->types, nc * sizeof(BcType));
        if (!nt) return -1;
        t->types = nt;
        t->cap = nc;
    }
    t->types[t->ntypes++] = *ty;
    return 0;
}

static int parse_type_block(const BcBlock *tb, TypeTable *tt) {
    tt->void_ty = -1;
    tt->md_ty = -1;
    tt->i1_ty = -1;
    for (size_t i = 0; i < tb->nitems; i++) {
        if (tb->items[i].is_block) continue;
        const BcRecord *r = &tb->items[i].rec;
        if (r->code == 1 /* NUMENTRY */ || r->code == 19 /* STRUCT_NAME */) continue;
        BcType ty;
        memset(&ty, 0, sizeof(ty));
        switch (r->code) {
            case 2: /* VOID */
                ty.kind = TY_VOID;
                if (tt->void_ty < 0) tt->void_ty = (int32_t)tt->ntypes;
                break;
            case 7: /* INTEGER */
                ty.kind = TY_INT;
                ty.int_bits = r->nops >= 1 ? (uint32_t)r->ops[0] : 32;
                if (ty.int_bits == 1 && tt->i1_ty < 0) tt->i1_ty = (int32_t)tt->ntypes;
                break;
            case 8: /* POINTER */
                ty.kind = TY_PTR;
                ty.elem_ty = r->nops >= 1 ? (uint32_t)r->ops[0] : 0;
                ty.addrspace = r->nops >= 2 ? (uint32_t)r->ops[1] : 0;
                break;
            case 11: /* ARRAY */
                ty.kind = TY_ARRAY;
                ty.num_elems = r->nops >= 1 ? r->ops[0] : 0;
                ty.elem_ty = r->nops >= 2 ? (uint32_t)r->ops[1] : 0;
                break;
            case 12: /* VECTOR */
                ty.kind = TY_VECTOR;
                ty.num_elems = r->nops >= 1 ? r->ops[0] : 0;
                ty.elem_ty = r->nops >= 2 ? (uint32_t)r->ops[1] : 0;
                break;
            case 16: /* METADATA */
                ty.kind = TY_METADATA;
                if (tt->md_ty < 0) tt->md_ty = (int32_t)tt->ntypes;
                break;
            case 18: /* STRUCT_ANON */
            case 20: /* STRUCT_NAMED */
                ty.kind = TY_STRUCT;
                if (r->nops > 1) {
                    ty.nfields = r->nops - 1;
                    ty.fields = (uint32_t *)malloc(ty.nfields * sizeof(uint32_t));
                    if (!ty.fields) return -1;
                    for (size_t k = 0; k < ty.nfields; k++) ty.fields[k] = (uint32_t)r->ops[k + 1];
                }
                break;
            case 21: /* FUNCTION */
                ty.kind = TY_FUNC;
                if (r->nops >= 2) {
                    ty.elem_ty = (uint32_t)r->ops[1]; /* ret_ty */
                    ty.nfields = r->nops - 2;
                    if (ty.nfields) {
                        ty.fields = (uint32_t *)malloc(ty.nfields * sizeof(uint32_t));
                        if (!ty.fields) return -1;
                        for (size_t k = 0; k < ty.nfields; k++) ty.fields[k] = (uint32_t)r->ops[k + 2];
                    }
                }
                break;
            default:
                ty.kind = TY_OTHER;
                break;
        }
        if (tt_push(tt, &ty) < 0) return -1;
    }
    return 0;
}

static int32_t tt_find_ptr(const TypeTable *tt, uint32_t elem_ty, uint32_t addrspace) {
    for (size_t i = 0; i < tt->ntypes; i++) {
        if (tt->types[i].kind == TY_PTR &&
            tt->types[i].elem_ty == elem_ty &&
            tt->types[i].addrspace == addrspace)
            return (int32_t)i;
    }
    return -1;
}

static int32_t tt_find_vec(const TypeTable *tt, uint64_t lanes, uint32_t elem_ty) {
    for (size_t i = 0; i < tt->ntypes; i++) {
        if (tt->types[i].kind == TY_VECTOR &&
            tt->types[i].num_elems == lanes &&
            tt->types[i].elem_ty == elem_ty)
            return (int32_t)i;
    }
    return -1;
}

typedef struct {
    uint32_t ty;
    int has_const_int;
    uint64_t const_int;
} ValInfo;

typedef struct {
    ValInfo *vals;
    size_t count;
    size_t cap;
} ValTable;

static int vt_push(ValTable *vt, uint32_t ty, int has_c, uint64_t cv) {
    if (vt->count == vt->cap) {
        size_t nc = vt->cap ? vt->cap * 2 : 64;
        ValInfo *nv = (ValInfo *)realloc(vt->vals, nc * sizeof(ValInfo));
        if (!nv) return -1;
        vt->vals = nv;
        vt->cap = nc;
    }
    vt->vals[vt->count].ty = ty;
    vt->vals[vt->count].has_const_int = has_c;
    vt->vals[vt->count].const_int = cv;
    vt->count++;
    return 0;
}

static uint64_t decode_svbr(uint64_t v) {
    return (v & 1ULL) ? ~(v >> 1) : (v >> 1);
}

static int track_constants_block(const BcBlock *cb, ValTable *vt) {
    uint32_t cur_ty = 0;
    for (size_t i = 0; i < cb->nitems; i++) {
        if (cb->items[i].is_block) continue;
        const BcRecord *r = &cb->items[i].rec;
        if (r->code == 1 /* CST_SETTYPE */) {
            if (r->nops >= 1) cur_ty = (uint32_t)r->ops[0];
        } else if (r->code == 2 /* CST_NULL */) {
            if (vt_push(vt, cur_ty, 1, 0) < 0) return -1;
        } else if (r->code == 4 /* CST_INTEGER */) {
            uint64_t v = r->nops >= 1 ? decode_svbr(r->ops[0]) : 0;
            if (vt_push(vt, cur_ty, 1, v) < 0) return -1;
        } else {
            if (vt_push(vt, cur_ty, 0, 0) < 0) return -1;
        }
    }
    return 0;
}

/* ==================== Bitcode AST Upgrading ==================== */

static int detect_needs_upgrade(const BcBlock *blk) {
    for (size_t i = 0; i < blk->nitems; i++) {
        if (blk->items[i].is_block) {
            if (detect_needs_upgrade(blk->items[i].blk)) return 1;
        } else {
            const BcRecord *r = &blk->items[i].rec;
            if (blk->id == 15 /* METADATA_BLOCK */) {
                if (r->code == 1 || r->code == 6 || r->code == 8 || r->code == 9) return 1;
            } else if (blk->id == 12 /* FUNCTION_BLOCK */) {
                if (r->code == 4 || r->code == 5 || r->code == 24 || r->code == 30) return 1;
                if (r->code == 34 && r->nops >= 2 && ((r->ops[1] & (1ULL << 15)) == 0)) return 1;
            }
        }
    }
    return 0;
}

typedef struct {
    uint32_t *map; /* old_md_id -> new_md_id */
    size_t count;
    size_t cap;
    uint32_t next_new_id;
} MdRemap;

static int md_remap_push(MdRemap *rm, uint32_t new_id) {
    if (rm->count == rm->cap) {
        size_t nc = rm->cap ? rm->cap * 2 : 64;
        uint32_t *nm = (uint32_t *)realloc(rm->map, nc * sizeof(uint32_t));
        if (!nm) return -1;
        rm->map = nm;
        rm->cap = nc;
    }
    rm->map[rm->count++] = new_id;
    return 0;
}

typedef struct {
    int is_string;
    uint8_t *str;
    size_t slen;
    BcRecord rec;
} UpgradedMdItem;

/* Emit METADATA_STRINGS (code 35) record with abbrev ID 4: [Lit(35), VBR6, VBR6, Blob] */
static void bw_emit_md_strings_abbrev(BitWriter *w, unsigned cl) {
    bw_write(w, 2 /* DEFINE_ABBREV */, cl);
    bw_vbr(w, 4, 5); /* 4 operands */
    /* op0: Literal(35 = METADATA_STRINGS) */
    bw_write(w, 1, 1); bw_vbr(w, 35, 8);
    /* op1: VBR(6) = count */
    bw_write(w, 0, 1); bw_write(w, ABV_VBR, 3); bw_vbr(w, 6, 5);
    /* op2: VBR(6) = offset */
    bw_write(w, 0, 1); bw_write(w, ABV_VBR, 3); bw_vbr(w, 6, 5);
    /* op3: Blob */
    bw_write(w, 0, 1); bw_write(w, ABV_BLOB, 3);
}

static void bw_emit_md_strings_batch(BitWriter *w, unsigned cl,
                                     const uint8_t *const *strs, const size_t *lens, size_t count) {
    BitWriter lbits;
    bw_init(&lbits, count * 2 + 16);
    size_t total_chars = 0;
    for (size_t i = 0; i < count; i++) {
        bw_vbr(&lbits, lens[i], 6);
        total_chars += lens[i];
    }
    size_t offset = (lbits.bit_pos + 7) / 8;
    size_t blob_len = offset + total_chars;
    uint8_t *blob = (uint8_t *)malloc(blob_len + 1);
    if (!blob || lbits.err) { bw_free(&lbits); free(blob); w->err = 1; return; }
    if (offset) memcpy(blob, lbits.data, offset);
    size_t p = offset;
    for (size_t i = 0; i < count; i++) {
        if (lens[i]) memcpy(blob + p, strs[i], lens[i]);
        p += lens[i];
    }
    bw_free(&lbits);

    bw_write(w, 4 /* abbrev 4 */, cl);
    bw_vbr(w, count, 6);
    bw_vbr(w, offset, 6);
    bw_vbr(w, blob_len, 6);
    bw_write_bytes_aligned(w, blob, blob_len);
    free(blob);
}

/* Upgrade one METADATA_BLOCK:
 * - Collects METADATA_KIND (6) records into kind_blk (for emitting as METADATA_KIND_BLOCK 22)
 * - Upgrades METADATA_STRING_OLD (1) -> METADATA_STRINGS (35)
 * - Upgrades METADATA_OLD_NODE (8)   -> METADATA_VALUE (2) + METADATA_NODE (3)
 * - Remaps all MdId references once the entire block's mapping is known!
 */
static int emit_upgraded_metadata_block(BitWriter *w, unsigned parent_cl,
                                        const BcBlock *mb, const TypeTable *tt,
                                        MdRemap *rm, BcBlock *kind_blk) {
    UpgradedMdItem *items = NULL;
    size_t nitems = 0, cap = 0;
    int has_non_kind = 0;

    /* Pass 1: assign new MdIds and build records (with temporary old MdIds for nodes/named_nodes) */
    for (size_t i = 0; i < mb->nitems; i++) {
        if (mb->items[i].is_block) continue;
        const BcRecord *r = &mb->items[i].rec;
        if (r->code == 6 /* METADATA_KIND */) {
            BcItem *ki = bc_block_add(kind_blk);
            if (!ki) goto fail;
            ki->rec.code = 6;
            ki->rec.nops = r->nops;
            if (r->nops) {
                ki->rec.ops = (uint64_t *)malloc(r->nops * sizeof(uint64_t));
                if (!ki->rec.ops) goto fail;
                memcpy(ki->rec.ops, r->ops, r->nops * sizeof(uint64_t));
            }
            continue;
        }
        has_non_kind = 1;
        if (r->code == 1 /* METADATA_STRING_OLD */) {
            if (md_remap_push(rm, rm->next_new_id++) < 0) goto fail;
            if (nitems == cap) {
                cap = cap ? cap * 2 : 64;
                UpgradedMdItem *ni = (UpgradedMdItem *)realloc(items, cap * sizeof(UpgradedMdItem));
                if (!ni) goto fail;
                items = ni;
            }
            UpgradedMdItem *u = &items[nitems++];
            memset(u, 0, sizeof(*u));
            u->is_string = 1;
            u->slen = r->nops;
            u->str = (uint8_t *)malloc(r->nops + 1);
            if (!u->str) goto fail;
            for (size_t k = 0; k < r->nops; k++) u->str[k] = (uint8_t)r->ops[k];
            u->str[r->nops] = 0;
        } else if (r->code == 8 /* METADATA_OLD_NODE */) {
            if (r->nops % 2 != 0) goto fail;
            size_t npairs = r->nops / 2;
            uint64_t *node_ops = (uint64_t *)malloc((npairs ? npairs : 1) * sizeof(uint64_t));
            if (!node_ops) goto fail;
            for (size_t k = 0; k < npairs; k++) {
                uint64_t ty = r->ops[k * 2];
                uint64_t val = r->ops[k * 2 + 1];
                if ((int32_t)ty == tt->void_ty) {
                    node_ops[k] = 0; /* null */
                } else if ((int32_t)ty == tt->md_ty) {
                    /* Mark with high bit so Pass 2 remaps old MdId -> new MdId */
                    node_ops[k] = (1ULL << 63) | val;
                } else {
                    /* Emit METADATA_VALUE (code 2) right before this node */
                    uint32_t val_md_id = rm->next_new_id++;
                    if (nitems == cap) {
                        cap = cap ? cap * 2 : 64;
                        UpgradedMdItem *ni = (UpgradedMdItem *)realloc(items, cap * sizeof(UpgradedMdItem));
                        if (!ni) { free(node_ops); goto fail; }
                        items = ni;
                    }
                    UpgradedMdItem *uv = &items[nitems++];
                    memset(uv, 0, sizeof(*uv));
                    uv->rec.code = 2; /* METADATA_VALUE */
                    uv->rec.nops = 2;
                    uv->rec.ops = (uint64_t *)malloc(2 * sizeof(uint64_t));
                    if (!uv->rec.ops) { free(node_ops); goto fail; }
                    uv->rec.ops[0] = ty;
                    uv->rec.ops[1] = val;
                    node_ops[k] = (uint64_t)val_md_id + 1ULL;
                }
            }
            if (md_remap_push(rm, rm->next_new_id++) < 0) { free(node_ops); goto fail; }
            if (nitems == cap) {
                cap = cap ? cap * 2 : 64;
                UpgradedMdItem *ni = (UpgradedMdItem *)realloc(items, cap * sizeof(UpgradedMdItem));
                if (!ni) { free(node_ops); goto fail; }
                items = ni;
            }
            UpgradedMdItem *un = &items[nitems++];
            memset(un, 0, sizeof(*un));
            un->rec.code = 3; /* METADATA_NODE */
            un->rec.nops = npairs;
            un->rec.ops = node_ops;
        } else {
            /* Other records: NAME(4), NAMED_NODE(10), NODE(3), DISTINCT_NODE(5), VALUE(2), etc. */
            if (r->code == 2 || r->code == 3 || r->code == 5) {
                if (md_remap_push(rm, rm->next_new_id++) < 0) goto fail;
            }
            if (nitems == cap) {
                cap = cap ? cap * 2 : 64;
                UpgradedMdItem *ni = (UpgradedMdItem *)realloc(items, cap * sizeof(UpgradedMdItem));
                if (!ni) goto fail;
                items = ni;
            }
            UpgradedMdItem *u = &items[nitems++];
            memset(u, 0, sizeof(*u));
            u->rec.code = r->code;
            u->rec.nops = r->nops;
            if (r->nops) {
                u->rec.ops = (uint64_t *)malloc(r->nops * sizeof(uint64_t));
                if (!u->rec.ops) goto fail;
                memcpy(u->rec.ops, r->ops, r->nops * sizeof(uint64_t));
            }
        }
    }

    if (!has_non_kind) {
        free(items);
        return 0;
    }

    /* Pass 2: resolve remapped MdIds in NODE(3), DISTINCT_NODE(5), NAMED_NODE(10) */
    for (size_t i = 0; i < nitems; i++) {
        if (items[i].is_string) continue;
        BcRecord *r = &items[i].rec;
        if (r->code == 3 || r->code == 5) {
            for (size_t k = 0; k < r->nops; k++) {
                if (r->ops[k] & (1ULL << 63)) {
                    uint64_t old_id = r->ops[k] & ~(1ULL << 63);
                    if (old_id >= rm->count) goto fail;
                    r->ops[k] = (uint64_t)rm->map[old_id] + 1ULL;
                }
            }
        } else if (r->code == 10 /* METADATA_NAMED_NODE */) {
            for (size_t k = 0; k < r->nops; k++) {
                uint64_t old_id = r->ops[k];
                if (old_id >= rm->count) goto fail;
                r->ops[k] = (uint64_t)rm->map[old_id];
            }
        }
    }

    /* Pass 3: emit METADATA_BLOCK (15) with abbrev 4 for METADATA_STRINGS */
    unsigned cl = 3;
    size_t lwo = bw_enter_subblock(w, parent_cl, 15, cl);
    bw_emit_md_strings_abbrev(w, cl);

    for (size_t i = 0; i < nitems; ) {
        if (items[i].is_string) {
            size_t j = i;
            while (j < nitems && items[j].is_string) j++;
            size_t cnt = j - i;
            const uint8_t **ptrs = (const uint8_t **)malloc(cnt * sizeof(uint8_t *));
            size_t *lens = (size_t *)malloc(cnt * sizeof(size_t));
            if (!ptrs || !lens) { free(ptrs); free(lens); goto fail; }
            for (size_t k = 0; k < cnt; k++) { ptrs[k] = items[i + k].str; lens[k] = items[i + k].slen; }
            bw_emit_md_strings_batch(w, cl, ptrs, lens, cnt);
            free(ptrs);
            free(lens);
            i = j;
        } else {
            bw_unabbrev(w, cl, items[i].rec.code, items[i].rec.ops, items[i].rec.nops);
            i++;
        }
    }
    bw_end_block(w, cl, lwo);

    for (size_t i = 0; i < nitems; i++) {
        free(items[i].str);
        free(items[i].rec.ops);
    }
    free(items);
    return w->err ? -1 : 0;

fail:
    for (size_t i = 0; i < nitems; i++) {
        free(items[i].str);
        free(items[i].rec.ops);
    }
    free(items);
    return -1;
}

static int emit_raw_block(BitWriter *w, unsigned parent_cl, const BcBlock *blk) {
    unsigned cl = 3;
    size_t lwo = bw_enter_subblock(w, parent_cl, blk->id, cl);
    for (size_t i = 0; i < blk->nitems; i++) {
        if (blk->items[i].is_block) {
            if (emit_raw_block(w, cl, blk->items[i].blk) < 0) return -1;
        } else {
            const BcRecord *r = &blk->items[i].rec;
            bw_unabbrev(w, cl, r->code, r->ops, r->nops);
        }
    }
    bw_end_block(w, cl, lwo);
    return w->err ? -1 : 0;
}

/* Read a (val_rel [, fwd_ty]) pair from ops[*pos] and resolve its type */
static int resolve_val_pair(const uint64_t *ops, size_t nops, size_t *pos,
                            const ValTable *vt, uint32_t *out_ty,
                            int *out_has_const, uint64_t *out_const) {
    if (*pos >= nops) return -1;
    uint32_t rel = (uint32_t)ops[(*pos)++];
    uint32_t id = (uint32_t)vt->count - rel;
    if (id < vt->count) {
        *out_ty = vt->vals[id].ty;
        if (out_has_const) *out_has_const = vt->vals[id].has_const_int;
        if (out_const) *out_const = vt->vals[id].const_int;
        return 0;
    }
    /* Forward ref: next op is explicit type */
    if (*pos >= nops) return -1;
    *out_ty = (uint32_t)ops[(*pos)++];
    if (out_has_const) *out_has_const = 0;
    if (out_const) *out_const = 0;
    return 0;
}

static int emit_upgraded_function_block(BitWriter *w, unsigned parent_cl,
                                        const BcBlock *fb, const TypeTable *tt,
                                        const ValTable *mod_vt, uint32_t fn_ty_id,
                                        const MdRemap *rm) {
    ValTable vt;
    vt.count = mod_vt->count;
    vt.cap = mod_vt->count + 128;
    vt.vals = (ValInfo *)malloc(vt.cap * sizeof(ValInfo));
    if (!vt.vals) return -1;
    if (mod_vt->count) memcpy(vt.vals, mod_vt->vals, mod_vt->count * sizeof(ValInfo));

    /* Push function parameters into value table */
    if (fn_ty_id < tt->ntypes && tt->types[fn_ty_id].kind == TY_FUNC) {
        const BcType *ft = &tt->types[fn_ty_id];
        for (size_t k = 0; k < ft->nfields; k++) {
            if (vt_push(&vt, ft->fields[k], 0, 0) < 0) goto fail;
        }
    }

    unsigned cl = 3;
    size_t lwo = bw_enter_subblock(w, parent_cl, 12 /* FUNCTION_BLOCK */, cl);

    for (size_t i = 0; i < fb->nitems; i++) {
        if (fb->items[i].is_block) {
            const BcBlock *sub = fb->items[i].blk;
            if (sub->id == 11 /* CONSTANTS_BLOCK */) {
                if (track_constants_block(sub, &vt) < 0) goto fail;
                if (emit_raw_block(w, cl, sub) < 0) goto fail;
            } else if (sub->id == 16 /* METADATA_ATTACHMENT_BLOCK */) {
                size_t slwo = bw_enter_subblock(w, cl, 16, 3);
                for (size_t j = 0; j < sub->nitems; j++) {
                    if (sub->items[j].is_block) continue;
                    const BcRecord *ar = &sub->items[j].rec;
                    if (ar->code == 11 /* METADATA_ATTACHMENT */ && ar->nops >= 2) {
                        uint64_t *nops = (uint64_t *)malloc(ar->nops * sizeof(uint64_t));
                        if (!nops) goto fail;
                        memcpy(nops, ar->ops, ar->nops * sizeof(uint64_t));
                        /* Format: [inst_idx, kind0, md0, kind1, md1, ...] (odd length)
                         * or function attachment: [kind0, md0, ...] (even length) */
                        size_t start = (ar->nops % 2 == 1) ? 1 : 0;
                        for (size_t k = start + 1; k < ar->nops; k += 2) {
                            if (nops[k] < rm->count) nops[k] = rm->map[nops[k]];
                        }
                        bw_unabbrev(w, 3, ar->code, nops, ar->nops);
                        free(nops);
                    } else {
                        bw_unabbrev(w, 3, ar->code, ar->ops, ar->nops);
                    }
                }
                bw_end_block(w, 3, slwo);
            } else {
                if (emit_raw_block(w, cl, sub) < 0) goto fail;
            }
            continue;
        }

        const BcRecord *r = &fb->items[i].rec;
        uint32_t code = r->code;

        if (code == 4 /* GEP_OLD */ || code == 30 /* INBOUNDS_GEP_OLD */) {
            size_t pos = 0;
            uint32_t base_ty = 0;
            if (resolve_val_pair(r->ops, r->nops, &pos, &vt, &base_ty, NULL, NULL) < 0) goto fail;
            if (base_ty >= tt->ntypes || tt->types[base_ty].kind != TY_PTR) goto fail;
            uint32_t src_ty = tt->types[base_ty].elem_ty;
            uint32_t addrspace = tt->types[base_ty].addrspace;

            /* Walk indices to compute GEP result pointee type */
            uint32_t cur_ty = src_ty;
            size_t idx_num = 0;
            while (pos < r->nops) {
                uint32_t ity = 0;
                int has_c = 0;
                uint64_t cv = 0;
                if (resolve_val_pair(r->ops, r->nops, &pos, &vt, &ity, &has_c, &cv) < 0) goto fail;
                if (idx_num > 0) {
                    if (cur_ty < tt->ntypes) {
                        const BcType *ct = &tt->types[cur_ty];
                        if (ct->kind == TY_ARRAY || ct->kind == TY_VECTOR) {
                            cur_ty = ct->elem_ty;
                        } else if (ct->kind == TY_STRUCT && has_c && cv < ct->nfields) {
                            cur_ty = ct->fields[cv];
                        }
                    }
                }
                idx_num++;
            }
            int32_t res_ptr_ty = tt_find_ptr(tt, cur_ty, addrspace);
            uint32_t res_ty = (res_ptr_ty >= 0) ? (uint32_t)res_ptr_ty : base_ty;

            /* Emit modern FUNC_GEP (43): [inbounds, src_ty, original ops...] */
            uint64_t *nops = (uint64_t *)malloc((r->nops + 2) * sizeof(uint64_t));
            if (!nops) goto fail;
            nops[0] = (code == 30) ? 1ULL : 0ULL;
            nops[1] = src_ty;
            memcpy(nops + 2, r->ops, r->nops * sizeof(uint64_t));
            bw_unabbrev(w, cl, 43 /* FUNC_GEP */, nops, r->nops + 2);
            free(nops);

            if (vt_push(&vt, res_ty, 0, 0) < 0) goto fail;
        } else if (code == 20 /* FUNC_LOAD */) {
            size_t pos = 0;
            uint32_t ptr_ty = 0;
            if (resolve_val_pair(r->ops, r->nops, &pos, &vt, &ptr_ty, NULL, NULL) < 0) goto fail;
            size_t rem = r->nops - pos;
            if (rem == 2) {
                /* Legacy LOAD without explicit result type -> insert pointee_ty! */
                if (ptr_ty >= tt->ntypes || tt->types[ptr_ty].kind != TY_PTR) goto fail;
                uint32_t res_ty = tt->types[ptr_ty].elem_ty;
                uint64_t *nops = (uint64_t *)malloc((r->nops + 1) * sizeof(uint64_t));
                if (!nops) goto fail;
                memcpy(nops, r->ops, pos * sizeof(uint64_t));
                nops[pos] = res_ty;
                nops[pos + 1] = r->ops[pos];
                nops[pos + 2] = r->ops[pos + 1];
                bw_unabbrev(w, cl, 20, nops, r->nops + 1);
                free(nops);
                if (vt_push(&vt, res_ty, 0, 0) < 0) goto fail;
            } else if (rem == 3) {
                uint32_t res_ty = (uint32_t)r->ops[pos];
                bw_unabbrev(w, cl, 20, r->ops, r->nops);
                if (vt_push(&vt, res_ty, 0, 0) < 0) goto fail;
            } else {
                goto fail;
            }
        } else if (code == 34 /* FUNC_CALL */) {
            if (r->nops < 3) goto fail;
            uint64_t cc_info = r->ops[1];
            size_t pos = 2;
            if (cc_info & (1ULL << 17)) pos++; /* CALL_FMF */
            uint32_t fn_ty = 0;
            if (cc_info & (1ULL << 15)) {
                /* Already explicit type */
                if (pos >= r->nops) goto fail;
                fn_ty = (uint32_t)r->ops[pos];
                bw_unabbrev(w, cl, 34, r->ops, r->nops);
            } else {
                /* Legacy CALL without CALL_EXPLICIT_TYPE -> resolve callee ptr -> fn_ty */
                size_t callee_pos = pos;
                uint32_t callee_ptr_ty = 0;
                if (resolve_val_pair(r->ops, r->nops, &callee_pos, &vt, &callee_ptr_ty, NULL, NULL) < 0)
                    goto fail;
                if (callee_ptr_ty >= tt->ntypes) goto fail;
                if (tt->types[callee_ptr_ty].kind == TY_PTR)
                    fn_ty = tt->types[callee_ptr_ty].elem_ty;
                else if (tt->types[callee_ptr_ty].kind == TY_FUNC)
                    fn_ty = callee_ptr_ty;
                else goto fail;

                uint64_t *nops = (uint64_t *)malloc((r->nops + 1) * sizeof(uint64_t));
                if (!nops) goto fail;
                memcpy(nops, r->ops, pos * sizeof(uint64_t));
                nops[1] = cc_info | (1ULL << 15); /* set CALL_EXPLICIT_TYPE */
                nops[pos] = fn_ty;
                memcpy(nops + pos + 1, r->ops + pos, (r->nops - pos) * sizeof(uint64_t));
                bw_unabbrev(w, cl, 34, nops, r->nops + 1);
                free(nops);
            }
            if (fn_ty < tt->ntypes && tt->types[fn_ty].kind == TY_FUNC) {
                uint32_t ret_ty = tt->types[fn_ty].elem_ty;
                if ((int32_t)ret_ty != tt->void_ty) {
                    if (vt_push(&vt, ret_ty, 0, 0) < 0) goto fail;
                }
            }
        } else if (code == 24 /* STORE_OLD */) {
            bw_unabbrev(w, cl, 44 /* FUNC_STORE */, r->ops, r->nops);
        } else if (code == 5 /* SELECT_OLD */) {
            size_t pos = 0;
            uint32_t t0 = 0;
            if (resolve_val_pair(r->ops, r->nops, &pos, &vt, &t0, NULL, NULL) < 0) goto fail;
            bw_unabbrev(w, cl, 29 /* FUNC_VSELECT */, r->ops, r->nops);
            if (vt_push(&vt, t0, 0, 0) < 0) goto fail;
        } else {
            /* Emit unchanged and track resulting value type in vt */
            bw_unabbrev(w, cl, code, r->ops, r->nops);
            switch (code) {
                case 2: /* BINOP */
                case 7: /* INSERTELT */
                case 27: /* INSERTVAL */
                case 29: /* VSELECT */ {
                    size_t pos = 0; uint32_t t0 = 0;
                    if (resolve_val_pair(r->ops, r->nops, &pos, &vt, &t0, NULL, NULL) < 0) goto fail;
                    if (vt_push(&vt, t0, 0, 0) < 0) goto fail;
                    break;
                }
                case 3: /* CAST */ {
                    size_t pos = 0; uint32_t t0 = 0;
                    if (resolve_val_pair(r->ops, r->nops, &pos, &vt, &t0, NULL, NULL) < 0) goto fail;
                    if (pos >= r->nops) goto fail;
                    uint32_t dst_ty = (uint32_t)r->ops[pos];
                    if (vt_push(&vt, dst_ty, 0, 0) < 0) goto fail;
                    break;
                }
                case 6: /* EXTRACTELT */ {
                    size_t pos = 0; uint32_t vty = 0;
                    if (resolve_val_pair(r->ops, r->nops, &pos, &vt, &vty, NULL, NULL) < 0) goto fail;
                    uint32_t ety = (vty < tt->ntypes && tt->types[vty].kind == TY_VECTOR) ? tt->types[vty].elem_ty : 0;
                    if (vt_push(&vt, ety, 0, 0) < 0) goto fail;
                    break;
                }
                case 8: /* SHUFFLEVEC */ {
                    size_t pos = 0; uint32_t v1ty = 0, v2ty = 0, mty = 0;
                    if (resolve_val_pair(r->ops, r->nops, &pos, &vt, &v1ty, NULL, NULL) < 0) goto fail;
                    if (resolve_val_pair(r->ops, r->nops, &pos, &vt, &v2ty, NULL, NULL) < 0) goto fail;
                    if (resolve_val_pair(r->ops, r->nops, &pos, &vt, &mty, NULL, NULL) < 0) goto fail;
                    uint32_t res_ty = v1ty;
                    if (v1ty < tt->ntypes && mty < tt->ntypes &&
                        tt->types[v1ty].kind == TY_VECTOR && tt->types[mty].kind == TY_VECTOR) {
                        int32_t found = tt_find_vec(tt, tt->types[mty].num_elems, tt->types[v1ty].elem_ty);
                        if (found >= 0) res_ty = (uint32_t)found;
                    }
                    if (vt_push(&vt, res_ty, 0, 0) < 0) goto fail;
                    break;
                }
                case 9: /* CMP */
                case 28: /* CMP2 */ {
                    size_t pos = 0; uint32_t t0 = 0;
                    if (resolve_val_pair(r->ops, r->nops, &pos, &vt, &t0, NULL, NULL) < 0) goto fail;
                    uint32_t res_ty = (tt->i1_ty >= 0) ? (uint32_t)tt->i1_ty : 0;
                    if (t0 < tt->ntypes && tt->types[t0].kind == TY_VECTOR && tt->i1_ty >= 0) {
                        int32_t found = tt_find_vec(tt, tt->types[t0].num_elems, (uint32_t)tt->i1_ty);
                        if (found >= 0) res_ty = (uint32_t)found;
                    }
                    if (vt_push(&vt, res_ty, 0, 0) < 0) goto fail;
                    break;
                }
                case 16: /* PHI */ {
                    uint32_t pty = r->nops >= 1 ? (uint32_t)r->ops[0] : 0;
                    if (vt_push(&vt, pty, 0, 0) < 0) goto fail;
                    break;
                }
                case 19: /* ALLOCA */ {
                    uint32_t aty = r->nops >= 1 ? (uint32_t)r->ops[0] : 0;
                    if (vt_push(&vt, aty, 0, 0) < 0) goto fail;
                    break;
                }
                case 26: /* EXTRACTVAL */ {
                    size_t pos = 0; uint32_t aty = 0;
                    if (resolve_val_pair(r->ops, r->nops, &pos, &vt, &aty, NULL, NULL) < 0) goto fail;
                    uint32_t cur = aty;
                    while (pos < r->nops) {
                        uint64_t idx = r->ops[pos++];
                        if (cur < tt->ntypes) {
                            const BcType *ct = &tt->types[cur];
                            if (ct->kind == TY_ARRAY) cur = ct->elem_ty;
                            else if (ct->kind == TY_STRUCT && idx < ct->nfields) cur = ct->fields[idx];
                        }
                    }
                    if (vt_push(&vt, cur, 0, 0) < 0) goto fail;
                    break;
                }
                case 43: /* modern FUNC_GEP */ {
                    if (r->nops < 3) goto fail;
                    size_t pos = 2; uint32_t bty = 0;
                    if (resolve_val_pair(r->ops, r->nops, &pos, &vt, &bty, NULL, NULL) < 0) goto fail;
                    if (vt_push(&vt, bty, 0, 0) < 0) goto fail;
                    break;
                }
                case 56: /* UNOP */
                case 58: /* FREEZE */ {
                    size_t pos = 0; uint32_t t0 = 0;
                    if (resolve_val_pair(r->ops, r->nops, &pos, &vt, &t0, NULL, NULL) < 0) goto fail;
                    if (vt_push(&vt, t0, 0, 0) < 0) goto fail;
                    break;
                }
                default:
                    /* DECLAREBLOCKS(1), RET(10), BR(11), SWITCH(12), UNREACHABLE(15),
                     * DEBUG_LOC(33/35), FENCE(36), STORE(44), etc. do not produce a value */
                    break;
            }
        }
    }

    bw_end_block(w, cl, lwo);
    free(vt.vals);
    return w->err ? -1 : 0;

fail:
    free(vt.vals);
    return -1;
}

int bc_upgrade_llvm35(const uint8_t *data, size_t len, uint8_t **out_buf, size_t *out_len) {
    if (!data || len < 16) return 0;
    int wrapped = 0;
    const uint8_t *bc = data;
    size_t bc_len = len;
    uint8_t wrap_hdr[20];

    if (rd32(data) == 0x0b17c0deU) {
        if (len < 20) return -1;
        uint32_t off = rd32(data + 8);
        uint32_t sz = rd32(data + 12);
        if ((size_t)off + sz > len) return -1;
        memcpy(wrap_hdr, data, 20);
        bc = data + off;
        bc_len = sz;
        wrapped = 1;
    }
    if (bc_len < 8 || bc[0] != 'B' || bc[1] != 'C' || bc[2] != 0xc0 || bc[3] != 0xde) return 0;

    BitReader r = { bc, bc_len, 32, 0 };
    BlockInfo bi = {0};
    BcBlock *mod = NULL;

    /* Parse top-level blocks (expect MODULE_BLOCK = 8) */
    while (r.bit_pos + 2 <= bc_len * 8) {
        uint64_t abv = br_read(&r, 2);
        if (r.err) break;
        if (abv != 1 /* ENTER_SUBBLOCK */) { r.err = 1; break; }
        uint32_t bid = (uint32_t)br_vbr(&r, 8);
        unsigned cl = (unsigned)br_vbr(&r, 4);
        br_align32(&r);
        uint32_t words = (uint32_t)br_read(&r, 32);
        (void)words;
        if (r.err || cl < 2 || cl > 32) { r.err = 1; break; }
        BcBlock *b = parse_block(&r, bid, cl, &bi);
        if (!b) { r.err = 1; break; }
        if (bid == 8 && !mod) mod = b;
        else bc_block_free(b);
    }
    bi_free(&bi);
    if (r.err || !mod) { bc_block_free(mod); return -1; }

    if (!detect_needs_upgrade(mod)) {
        bc_block_free(mod);
        return 0; /* Already modern bitcode */
    }

    /* Parse TYPE_BLOCK (17) and module-level value table */
    TypeTable tt;
    memset(&tt, 0, sizeof(tt));
    ValTable mod_vt = {0};
    uint32_t *defined_fn_tys = NULL;
    size_t n_defined_fns = 0, cap_defined_fns = 0;

    for (size_t i = 0; i < mod->nitems; i++) {
        if (mod->items[i].is_block && mod->items[i].blk->id == 17) {
            if (parse_type_block(mod->items[i].blk, &tt) < 0) goto fail;
            break;
        }
    }

    for (size_t i = 0; i < mod->nitems; i++) {
        if (mod->items[i].is_block) {
            if (mod->items[i].blk->id == 11 /* CONSTANTS_BLOCK */) {
                if (track_constants_block(mod->items[i].blk, &mod_vt) < 0) goto fail;
            }
            continue;
        }
        const BcRecord *rec = &mod->items[i].rec;
        if (rec->code == 7 /* GLOBALVAR */ && rec->nops >= 2) {
            uint32_t ty = (uint32_t)rec->ops[0];
            int is_explicit = (rec->ops[1] & 1) != 0;
            if (!is_explicit) {
                /* ty is already pointer type in LLVM 3.5 */
                if (vt_push(&mod_vt, ty, 0, 0) < 0) goto fail;
            } else {
                uint32_t as = (uint32_t)(rec->ops[1] >> 2);
                int32_t pty = tt_find_ptr(&tt, ty, as);
                if (vt_push(&mod_vt, pty >= 0 ? (uint32_t)pty : ty, 0, 0) < 0) goto fail;
            }
        } else if (rec->code == 8 /* FUNCTION */ && rec->nops >= 3) {
            uint32_t ty = (uint32_t)rec->ops[0];
            uint32_t fn_ty = ty;
            if (ty < tt.ntypes && tt.types[ty].kind == TY_PTR) {
                /* LLVM 3.5 MODULE_FUNCTION stores PointerType(FunctionType) */
                fn_ty = tt.types[ty].elem_ty;
                if (vt_push(&mod_vt, ty, 0, 0) < 0) goto fail;
            } else {
                int32_t pty = tt_find_ptr(&tt, ty, 0);
                if (vt_push(&mod_vt, pty >= 0 ? (uint32_t)pty : ty, 0, 0) < 0) goto fail;
            }
            int is_proto = (rec->ops[2] != 0);
            if (!is_proto) {
                if (n_defined_fns == cap_defined_fns) {
                    cap_defined_fns = cap_defined_fns ? cap_defined_fns * 2 : 8;
                    uint32_t *nf = (uint32_t *)realloc(defined_fn_tys, cap_defined_fns * sizeof(uint32_t));
                    if (!nf) goto fail;
                    defined_fn_tys = nf;
                }
                defined_fn_tys[n_defined_fns++] = fn_ty;
            }
        }
    }

    /* Emit upgraded bitstream */
    BitWriter w;
    bw_init(&w, bc_len * 2 + 4096);
    bw_write(&w, 'B', 8); bw_write(&w, 'C', 8);
    bw_write(&w, 0xc0, 8); bw_write(&w, 0xde, 8);

    unsigned mcl = 3;
    size_t mlwo = bw_enter_subblock(&w, 2, 8 /* MODULE_BLOCK */, mcl);

    MdRemap rm = {0};
    BcBlock *kind_blk = (BcBlock *)calloc(1, sizeof(BcBlock));
    if (!kind_blk) { bw_free(&w); goto fail; }
    kind_blk->id = 22; /* METADATA_KIND_BLOCK */
    size_t fn_idx = 0;

    for (size_t i = 0; i < mod->nitems; i++) {
        if (!mod->items[i].is_block) {
            const BcRecord *rec = &mod->items[i].rec;
            bw_unabbrev(&w, mcl, rec->code, rec->ops, rec->nops);
            continue;
        }
        const BcBlock *sub = mod->items[i].blk;
        if (sub->id == 15 /* METADATA_BLOCK */) {
            if (emit_upgraded_metadata_block(&w, mcl, sub, &tt, &rm, kind_blk) < 0) {
                bc_block_free(kind_blk); free(rm.map); bw_free(&w); goto fail;
            }
            if (kind_blk->nitems > 0) {
                if (emit_raw_block(&w, mcl, kind_blk) < 0) {
                    bc_block_free(kind_blk); free(rm.map); bw_free(&w); goto fail;
                }
                /* Clear kind_blk so we don't emit twice */
                for (size_t k = 0; k < kind_blk->nitems; k++) free(kind_blk->items[k].rec.ops);
                kind_blk->nitems = 0;
            }
        } else if (sub->id == 12 /* FUNCTION_BLOCK */) {
            uint32_t fty = (fn_idx < n_defined_fns) ? defined_fn_tys[fn_idx++] : 0;
            if (emit_upgraded_function_block(&w, mcl, sub, &tt, &mod_vt, fty, &rm) < 0) {
                bc_block_free(kind_blk); free(rm.map); bw_free(&w); goto fail;
            }
        } else {
            if (emit_raw_block(&w, mcl, sub) < 0) {
                bc_block_free(kind_blk); free(rm.map); bw_free(&w); goto fail;
            }
        }
    }
    bw_end_block(&w, mcl, mlwo);

    bc_block_free(kind_blk);
    free(rm.map);
    free(defined_fn_tys);
    free(mod_vt.vals);
    tt_free(&tt);
    bc_block_free(mod);

    if (w.err) { bw_free(&w); return -1; }

    size_t new_bc_len = w.bit_pos >> 3;
    if (wrapped) {
        uint8_t *final_buf = (uint8_t *)malloc(20 + new_bc_len);
        if (!final_buf) { bw_free(&w); return -1; }
        memcpy(final_buf, wrap_hdr, 20);
        wr32(final_buf + 8, 20);
        wr32(final_buf + 12, (uint32_t)new_bc_len);
        memcpy(final_buf + 20, w.data, new_bc_len);
        bw_free(&w);
        *out_buf = final_buf;
        *out_len = 20 + new_bc_len;
    } else {
        *out_buf = w.data;
        *out_len = new_bc_len;
    }
    return 1;

fail:
    free(defined_fn_tys);
    free(mod_vt.vals);
    tt_free(&tt);
    bc_block_free(mod);
    return -1;
}

/* ==================== MTLB Container Rewriter ==================== */

typedef struct {
    uint64_t pub_rel, priv_rel, bc_rel;
    uint64_t bc_start, bc_end;
    int has_mdsz;
    uint64_t mdsz;
    size_t entry_off, entry_len;
    uint8_t *new_bc;
    size_t new_bc_len;
    uint64_t new_bc_rel;
    uint8_t new_hash[32];
} MtlbFunc;

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

int mtlb_upgrade_llvm35(const uint8_t *data, size_t len, uint8_t **out_buf, size_t *out_len) {
    if (!data || len < 88 || memcmp(data, "MTLB", 4) != 0) return 0;
    /* the container's version, at 6 and 8: 2.1 and 2.2 hold LLVM 3.5 bitcode. Later ones (iOS 27's are 2.9) are left at once:
     * reading one whole takes some 30 ms a megabyte, at every start of every app. */
    if (rd16(data + 6) != 2 || rd16(data + 8) > 2) return 0;

    uint64_t fn_off   = rd64(data + 24), fn_sz   = rd64(data + 32);
    uint64_t pub_off  = rd64(data + 40), pub_sz  = rd64(data + 48);
    uint64_t priv_off = rd64(data + 56), priv_sz = rd64(data + 64);
    uint64_t bc_off   = rd64(data + 72), bc_sz   = rd64(data + 80);

    if (fn_off < 88 || fn_off + 4 + fn_sz > len || bc_off + bc_sz > len) return 0;
    if (pub_off + pub_sz > len || priv_off + priv_sz > len) return 0;
    if (fn_sz < 8) return 0;

    uint32_t nfuncs = rd32(data + fn_off);
    if (nfuncs == 0 || nfuncs > 4096) return 0;

    MtlbFunc *fns = (MtlbFunc *)calloc(nfuncs, sizeof(MtlbFunc));
    uint64_t *starts = (uint64_t *)calloc(nfuncs, sizeof(uint64_t));
    if (!fns || !starts) { free(fns); free(starts); return -1; }

    size_t pos = (size_t)fn_off + 4;
    size_t fn_end = (size_t)(fn_off + 4 + fn_sz);
    for (uint32_t i = 0; i < nfuncs; i++) {
        if (pos + 4 > fn_end) goto fail;
        uint32_t esz = rd32(data + pos);
        if (esz < 8 || pos + esz > fn_end) goto fail;
        fns[i].entry_off = pos;
        fns[i].entry_len = esz;
        size_t p = pos + 4;
        size_t eend = pos + esz;
        int got_offt = 0;
        while (p + 4 <= eend) {
            if (memcmp(data + p, "ENDT", 4) == 0) break;
            if (p + 6 > eend) goto fail;
            uint16_t tl = rd16(data + p + 4);
            if (p + 6 + tl > eend) goto fail;
            if (memcmp(data + p, "OFFT", 4) == 0 && tl == 24) {
                fns[i].pub_rel  = rd64(data + p + 6);
                fns[i].priv_rel = rd64(data + p + 14);
                fns[i].bc_rel   = rd64(data + p + 22);
                got_offt = 1;
            } else if (memcmp(data + p, "MDSZ", 4) == 0 && tl == 8) {
                fns[i].has_mdsz = 1;
                fns[i].mdsz = rd64(data + p + 6);
            }
            p += 6 + tl;
        }
        if (!got_offt || fns[i].bc_rel > bc_sz) goto fail;
        fns[i].bc_start = bc_off + fns[i].bc_rel;
        starts[i] = fns[i].bc_start;
        pos += esz;
    }

    qsort(starts, nfuncs, sizeof(uint64_t), cmp_u64);
    uint64_t bc_abs_end = bc_off + bc_sz;
    int any_upgraded = 0;

    for (uint32_t i = 0; i < nfuncs; i++) {
        if (fns[i].has_mdsz) {
            fns[i].bc_end = fns[i].bc_start + fns[i].mdsz;
        } else {
            uint64_t en = bc_abs_end;
            for (uint32_t k = 0; k < nfuncs; k++) {
                if (starts[k] > fns[i].bc_start) { en = starts[k]; break; }
            }
            fns[i].bc_end = en;
        }
        if (fns[i].bc_end <= fns[i].bc_start || fns[i].bc_end > bc_abs_end) goto fail;
        const uint8_t *orig_bc = data + fns[i].bc_start;
        size_t orig_len = (size_t)(fns[i].bc_end - fns[i].bc_start);

        uint8_t *up = NULL;
        size_t up_len = 0;
        int rc = bc_upgrade_llvm35(orig_bc, orig_len, &up, &up_len);
        if (rc < 0) goto fail;
        if (rc == 1) {
            fns[i].new_bc = up;
            fns[i].new_bc_len = up_len;
            any_upgraded = 1;
        } else {
            fns[i].new_bc = (uint8_t *)malloc(orig_len);
            if (!fns[i].new_bc) goto fail;
            memcpy(fns[i].new_bc, orig_bc, orig_len);
            fns[i].new_bc_len = orig_len;
        }
        sha256_calc(fns[i].new_bc, fns[i].new_bc_len, fns[i].new_hash);
    }

    if (!any_upgraded) {
        for (uint32_t i = 0; i < nfuncs; i++) free(fns[i].new_bc);
        free(fns); free(starts);
        return 0;
    }

    /* Compute new bitcode offsets and new function list body size (excluding 4B count) */
    uint64_t new_bc_total = 0;
    size_t new_fn_list_sz = 0;
    for (uint32_t i = 0; i < nfuncs; i++) {
        fns[i].new_bc_rel = new_bc_total;
        new_bc_total += fns[i].new_bc_len;
        /* Each entry grows by 14 bytes ("MDSZ" + u16(8) + u64) if it didn't have MDSZ */
        new_fn_list_sz += fns[i].entry_len + (fns[i].has_mdsz ? 0 : 14);
    }

    /* Ensure an extended-header terminator "ENDT" sits at entries_end before pub_off
     * if the original file had no extended header (e.g. MTLB v2.1 / early v2.2). */
    size_t post_fn_gap = (pub_off >= fn_off + 4 + fn_sz) ? (size_t)(pub_off - (fn_off + 4 + fn_sz)) : 0;
    int inject_ext_endt = (post_fn_gap < 4);
    size_t new_ext_sz = inject_ext_endt ? 4 : post_fn_gap;
    uint64_t new_fn_off   = fn_off;
    uint64_t new_pub_off  = new_fn_off + 4 + new_fn_list_sz + new_ext_sz;
    uint64_t new_priv_off = new_pub_off + pub_sz;
    uint64_t new_bc_off   = new_priv_off + priv_sz;
    uint64_t new_total_sz = new_bc_off + new_bc_total;

    uint8_t *out = (uint8_t *)calloc(1, (size_t)new_total_sz);
    if (!out) goto fail;

    /* Copy header + any extended header before fn_off */
    memcpy(out, data, (size_t)fn_off);
    wr64(out + 16, new_total_sz);
    wr64(out + 24, new_fn_off);
    wr64(out + 32, (uint64_t)new_fn_list_sz);
    wr64(out + 40, new_pub_off);
    wr64(out + 48, pub_sz);
    wr64(out + 56, new_priv_off);
    wr64(out + 64, priv_sz);
    wr64(out + 72, new_bc_off);
    wr64(out + 80, new_bc_total);

    /* Write function list entries with updated OFFT, HASH, and MDSZ */
    size_t wp = (size_t)new_fn_off;
    wr32(out + wp, nfuncs);
    wp += 4;
    for (uint32_t i = 0; i < nfuncs; i++) {
        size_t entry_start = wp;
        uint32_t new_esz = (uint32_t)(fns[i].entry_len + (fns[i].has_mdsz ? 0 : 14));
        wr32(out + wp, new_esz);
        wp += 4;

        size_t rp = fns[i].entry_off + 4;
        size_t rend = fns[i].entry_off + fns[i].entry_len;
        while (rp + 4 <= rend) {
            if (memcmp(data + rp, "ENDT", 4) == 0) {
                if (!fns[i].has_mdsz) {
                    memcpy(out + wp, "MDSZ", 4);
                    wr16(out + wp + 4, 8);
                    wr64(out + wp + 6, fns[i].new_bc_len);
                    wp += 14;
                }
                memcpy(out + wp, "ENDT", 4);
                wp += 4;
                break;
            }
            uint16_t tl = rd16(data + rp + 4);
            memcpy(out + wp, data + rp, 6 + tl);
            if (memcmp(data + rp, "OFFT", 4) == 0 && tl == 24) {
                wr64(out + wp + 22, fns[i].new_bc_rel);
            } else if (memcmp(data + rp, "HASH", 4) == 0 && tl == 32) {
                memcpy(out + wp + 6, fns[i].new_hash, 32);
            } else if (memcmp(data + rp, "MDSZ", 4) == 0 && tl == 8) {
                wr64(out + wp + 6, fns[i].new_bc_len);
            }
            wp += 6 + tl;
            rp += 6 + tl;
        }
        if (wp != entry_start + new_esz) { free(out); goto fail; }
    }

    /* Copy trailing list terminator gap, public metadata, private metadata */
    /* Copy or emit extended header terminator "ENDT", then public & private metadata */
    if (inject_ext_endt) {
        memcpy(out + wp, "ENDT", 4);
    } else if (post_fn_gap) {
        memcpy(out + wp, data + fn_off + 4 + fn_sz, post_fn_gap);
    }
    if (pub_sz) memcpy(out + new_pub_off, data + pub_off, (size_t)pub_sz);
    if (priv_sz) memcpy(out + new_priv_off, data + priv_off, (size_t)priv_sz);

    /* Copy upgraded bitcode payloads */
    for (uint32_t i = 0; i < nfuncs; i++) {
        memcpy(out + new_bc_off + fns[i].new_bc_rel, fns[i].new_bc, fns[i].new_bc_len);
        free(fns[i].new_bc);
    }
    free(fns);
    free(starts);

    *out_buf = out;
    *out_len = (size_t)new_total_sz;
    return 1;

fail:
    for (uint32_t i = 0; i < nfuncs; i++) free(fns[i].new_bc);
    free(fns);
    free(starts);
    return -1;
}
