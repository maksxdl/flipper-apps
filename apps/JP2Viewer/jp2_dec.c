/*
 * JPEG 2000 Part 1 subset: JP2 or raw codestream, tiles, quality layers,
 * precincts, 5/3 and 9/7 wavelets. Only the resolution levels needed for the
 * requested size are decoded. Not supported: arithmetic bypass, termination on
 * every pass, ROI, POC, packed packet headers.
 */
#include "jp2_dec.h"

#include <stdlib.h>
#include <string.h>

#define MAX_COMP 4
#define MAX_LEVEL 12
#define MAX_PARTS 256
#define MAX_BLOCK_BYTES 8400
#define EXTEND 5

#define ERR_FORMAT "Not a JP2 file"
#define ERR_BROKEN "File is damaged"
#define ERR_UNSUP "Unsupported JP2 type"
static const char err_mem[] = "Image too big";
#define ERR_MEM err_mem
#define ERR_CANCEL "Cancelled"

/* ---------- structures ---------- */

typedef struct {
    uint8_t levels, xcb, ycb, style, reversible;
    uint8_t ppx[MAX_LEVEL + 1], ppy[MAX_LEVEL + 1];
} Coding;

typedef struct {
    uint8_t style, guard;
    uint16_t val[3 * MAX_LEVEL + 1];
} Quant;

typedef struct {
    Coding cod[MAX_COMP];
    Quant qcd[MAX_COMP];
    uint8_t order, mct, sop, eph;
    uint16_t layers;
} Params;

typedef struct {
    uint16_t tile;
    uint32_t off, len;
} Part;

typedef struct Seg {
    struct Seg* next;
    uint32_t off, len;
} Seg;

typedef struct {
    uint8_t included, zbp, lblock, passes;
    uint32_t pending; /* body bytes in the current packet */
    Seg *first, *last;
} Block;

typedef struct {
    uint8_t value, low;
} Node;

typedef struct {
    uint16_t nx, ny; /* code blocks */
    int32_t cx0, cy0; /* index of the first code block */
    Block* blk;
    Node *incl, *zero;
} PrecBand;

typedef struct {
    PrecBand band[3];
} Precinct;

typedef struct {
    int32_t x0, y0, x1, y1;
    uint16_t npx, npy;
    Precinct** prec;
} Res;

typedef struct Chunk {
    struct Chunk* next;
    size_t used, size;
} Chunk;

typedef struct {
    const Jp2Io* io;
    uint32_t pos; /* logical position */
    uint8_t cache[256];
    uint32_t cache_pos;
    size_t cache_len;

    size_t mem_left;
    Chunk* chunks;
    const char* err;

    uint32_t xsiz, ysiz, xosiz, yosiz, xtsiz, ytsiz, xtosiz, ytosiz;
    uint8_t ncomp, prec[MAX_COMP], sgnd[MAX_COMP], dx[MAX_COMP], dy[MAX_COMP];

    Params main;
    Part* parts;
    int nparts;

    /* packet header bit reader */
    uint32_t end; /* end of the current tile part */
    uint8_t bitbuf;
    int bitcount;
} Dec;

/* ---------- memory: everything per tile lives in chunks ---------- */

static void* dec_alloc(Dec* d, size_t n) {
    if(n + 16 > d->mem_left || (d->io->max_block && n + 32 > d->io->max_block(d->io->ctx))) {
        d->err = ERR_MEM;
        return NULL;
    }
    void* p = malloc(n);
    if(!p) {
        d->err = ERR_MEM;
        return NULL;
    }
    d->mem_left -= n + 16;
    memset(p, 0, n);
    return p;
}

static void dec_free(Dec* d, void* p, size_t n) {
    if(!p) return;
    free(p);
    d->mem_left += n + 16;
}

static void* pool_alloc(Dec* d, size_t n) {
    n = (n + 7) & ~(size_t)7;
    Chunk* c = d->chunks;
    if(!c || c->used + n > c->size) {
        size_t size = n > 2000 ? n : 2000;
        c = dec_alloc(d, sizeof(Chunk) + 8 + size);
        if(!c) return NULL;
        c->size = size;
        c->next = d->chunks;
        d->chunks = c;
    }
    uint8_t* base = (uint8_t*)c + ((sizeof(Chunk) + 7) & ~(size_t)7);
    void* p = base + c->used;
    c->used += n;
    return p;
}

static void pool_reset(Dec* d) {
    while(d->chunks) {
        Chunk* next = d->chunks->next;
        dec_free(d, d->chunks, sizeof(Chunk) + 8 + d->chunks->size);
        d->chunks = next;
    }
}

/* ---------- file access ---------- */

static int rd_byte(Dec* d) {
    if(d->pos >= d->io->size) return -1;
    if(d->pos < d->cache_pos || d->pos >= d->cache_pos + d->cache_len) {
        if(!d->io->seek(d->io->ctx, d->pos)) return -1;
        d->cache_pos = d->pos;
        d->cache_len = d->io->read(d->io->ctx, d->cache, sizeof(d->cache));
        if(!d->cache_len) return -1;
    }
    return d->cache[d->pos++ - d->cache_pos];
}

static uint32_t rd_n(Dec* d, int n) {
    uint32_t v = 0;
    while(n--) {
        int b = rd_byte(d);
        if(b < 0) {
            d->err = ERR_BROKEN;
            return 0;
        }
        v = (v << 8) | (uint32_t)b;
    }
    return v;
}

#define U8(d) ((uint8_t)rd_n(d, 1))
#define U16(d) ((uint16_t)rd_n(d, 2))
#define U32(d) rd_n(d, 4)

/* ---------- markers ---------- */

static bool parse_coding(Dec* d, Coding* c, bool precincts) {
    c->levels = U8(d);
    c->xcb = (U8(d) & 15) + 2;
    c->ycb = (U8(d) & 15) + 2;
    c->style = U8(d);
    c->reversible = U8(d) == 1;
    if(c->levels > MAX_LEVEL || (c->style & 0x05)) return false;
    if(c->xcb > 6 || c->ycb > 6) return false;
    for(int r = 0; r <= c->levels; r++) {
        uint8_t v = precincts ? U8(d) : 0xFF;
        c->ppx[r] = v & 15;
        c->ppy[r] = v >> 4;
        if(r && (!c->ppx[r] || !c->ppy[r])) return false;
    }
    return true;
}

static void parse_quant(Dec* d, Quant* q, uint32_t end) {
    uint8_t s = U8(d);
    q->style = s & 31;
    q->guard = s >> 5;
    for(int i = 0; i < 3 * MAX_LEVEL + 1 && d->pos < end && !d->err; i++) {
        q->val[i] = q->style == 0 ? (uint16_t)(U8(d) >> 3) : U16(d);
    }
}

/* COD, COC, QCD, QCC. qcc_mask remembers components with their own QCC. */
static bool
    parse_param(Dec* d, Params* p, uint16_t marker, uint32_t end, uint8_t* coc, uint8_t* qcc) {
    if(marker == 0xFF52) {
        uint8_t s = U8(d);
        p->sop = (s >> 1) & 1;
        p->eph = (s >> 2) & 1;
        p->order = U8(d);
        p->layers = U16(d);
        p->mct = U8(d);
        Coding c;
        if(!parse_coding(d, &c, s & 1)) return false;
        for(int i = 0; i < MAX_COMP; i++)
            if(!(*coc & (1 << i))) p->cod[i] = c;
    } else if(marker == 0xFF53) {
        uint8_t i = U8(d);
        if(i >= MAX_COMP) return false;
        uint8_t s = U8(d);
        if(!parse_coding(d, &p->cod[i], s & 1)) return false;
        *coc |= 1 << i;
    } else if(marker == 0xFF5C) {
        Quant q;
        memset(&q, 0, sizeof(q));
        parse_quant(d, &q, end);
        for(int i = 0; i < MAX_COMP; i++)
            if(!(*qcc & (1 << i))) p->qcd[i] = q;
    } else if(marker == 0xFF5D) {
        uint8_t i = U8(d);
        if(i >= MAX_COMP) return false;
        parse_quant(d, &p->qcd[i], end);
        *qcc |= 1 << i;
    } else if(marker == 0xFF5E || marker == 0xFF5F || marker == 0xFF60 || marker == 0xFF61) {
        return false; /* RGN, POC, PPM, PPT */
    }
    return true;
}

static bool find_codestream(Dec* d) {
    d->pos = 0;
    if(U16(d) == 0xFF4F) {
        d->pos = 0;
        return true;
    }
    d->pos = 0;
    if(U32(d) != 12 || U32(d) != 0x6A502020) return false;
    d->pos = 12;
    while(d->pos + 8 <= d->io->size && !d->err) {
        uint32_t start = d->pos;
        uint32_t len = U32(d);
        uint32_t type = U32(d);
        if(len == 1) {
            if(U32(d)) return false;
            len = U32(d);
        }
        if(type == 0x6A703263) return true; /* jp2c */
        if(len < 8 || len > d->io->size - start) return false;
        d->pos = start + len;
    }
    return false;
}

static const char* parse_headers(Dec* d) {
    if(!find_codestream(d) || U16(d) != 0xFF4F) return ERR_FORMAT;
    uint8_t coc = 0, qcc = 0;
    bool have_siz = false, have_cod = false;
    for(;;) {
        uint16_t marker = U16(d);
        if(d->err) return d->err;
        if(marker == 0xFF90) break;
        uint32_t start = d->pos;
        uint16_t len = U16(d);
        if(len < 2) return ERR_BROKEN;
        if(marker == 0xFF51) {
            rd_n(d, 2);
            d->xsiz = U32(d);
            d->ysiz = U32(d);
            d->xosiz = U32(d);
            d->yosiz = U32(d);
            d->xtsiz = U32(d);
            d->ytsiz = U32(d);
            d->xtosiz = U32(d);
            d->ytosiz = U32(d);
            uint16_t n = U16(d);
            if(n < 1 || n > MAX_COMP) return ERR_UNSUP;
            d->ncomp = (uint8_t)n;
            for(int i = 0; i < n; i++) {
                uint8_t s = U8(d);
                d->prec[i] = (s & 127) + 1;
                d->sgnd[i] = s >> 7;
                d->dx[i] = U8(d);
                d->dy[i] = U8(d);
                if(!d->dx[i] || !d->dy[i] || d->prec[i] > 16) return ERR_UNSUP;
            }
            if(d->xsiz <= d->xosiz || d->ysiz <= d->yosiz || !d->xtsiz || !d->ytsiz ||
               d->xsiz > 40000 || d->ysiz > 40000 || d->xtosiz > d->xosiz ||
               d->ytosiz > d->yosiz)
                return ERR_UNSUP;
            have_siz = true;
        } else {
            if(marker == 0xFF52) have_cod = true;
            if(!parse_param(d, &d->main, marker, start + len, &coc, &qcc)) return ERR_UNSUP;
        }
        d->pos = start + len;
    }
    if(!have_siz || !have_cod || !d->main.layers || d->main.order > 4) return ERR_BROKEN;

    /* index all tile parts */
    d->pos -= 2;
    while(d->nparts < MAX_PARTS && d->pos + 12 <= d->io->size) {
        uint32_t start = d->pos;
        if(U16(d) != 0xFF90) break;
        rd_n(d, 2);
        uint16_t tile = U16(d);
        uint32_t psot = U32(d);
        if(!psot || psot > d->io->size - start) psot = d->io->size - start;
        d->parts[d->nparts].tile = tile;
        d->parts[d->nparts].off = start;
        d->parts[d->nparts].len = psot;
        d->nparts++;
        d->pos = start + psot;
    }
    return d->nparts ? NULL : ERR_BROKEN;
}

/* ---------- geometry ---------- */

static int32_t cdiv(int32_t a, int32_t b) {
    return a >= 0 ? (a + b - 1) / b : -(-a / b);
}

static int32_t cdivp(int32_t a, int shift) {
    return (int32_t)(((int64_t)a + ((int64_t)1 << shift) - 1) >> shift);
}

static void band_bounds(
    const int32_t tc[4],
    int levels,
    int r,
    int b, /* 0 LL, 1 HL, 2 LH, 3 HH */
    int32_t out[4]) {
    int nb = r ? levels - r + 1 : levels;
    int32_t ox = (b == 1 || b == 3) && nb ? (int32_t)1 << (nb - 1) : 0;
    int32_t oy = (b == 2 || b == 3) && nb ? (int32_t)1 << (nb - 1) : 0;
    out[0] = cdivp(tc[0] - ox, nb);
    out[1] = cdivp(tc[1] - oy, nb);
    out[2] = cdivp(tc[2] - ox, nb);
    out[3] = cdivp(tc[3] - oy, nb);
}

/* ---------- tag trees ---------- */

static size_t tree_size(int w, int h) {
    size_t n = 0;
    for(;;) {
        n += (size_t)w * h;
        if(w == 1 && h == 1) return n;
        w = (w + 1) / 2;
        h = (h + 1) / 2;
    }
}

static Node* tree_new(Dec* d, int w, int h) {
    size_t n = tree_size(w, h);
    Node* t = pool_alloc(d, n * sizeof(Node));
    if(t)
        for(size_t i = 0; i < n; i++) {
            t[i].value = 0xFF;
            t[i].low = 0;
        }
    return t;
}

static int pkt_bit(Dec* d) {
    if(!d->bitcount) {
        bool stuffed = d->bitbuf == 0xFF;
        int b = d->pos < d->end ? rd_byte(d) : -1;
        if(b < 0) {
            d->err = ERR_BROKEN;
            return 0;
        }
        d->bitbuf = (uint8_t)b;
        d->bitcount = stuffed ? 7 : 8;
    }
    d->bitcount--;
    return (d->bitbuf >> d->bitcount) & 1;
}

static uint32_t pkt_bits(Dec* d, int n) {
    uint32_t v = 0;
    while(n--)
        v = (v << 1) | (uint32_t)pkt_bit(d);
    return v;
}

/* returns true when the value of leaf (x, y) is below the threshold */
static bool tree_decode(Dec* d, Node* t, int w, int h, int x, int y, int threshold) {
    Node* path[20];
    int depth = 0;
    size_t base = 0;
    for(;;) {
        path[depth++] = &t[base + (size_t)y * w + x];
        if(w == 1 && h == 1) break;
        base += (size_t)w * h;
        w = (w + 1) / 2;
        h = (h + 1) / 2;
        x /= 2;
        y /= 2;
    }
    int low = 0;
    Node* n = NULL;
    while(depth--) {
        n = path[depth];
        if(low > n->low)
            n->low = (uint8_t)low;
        else
            low = n->low;
        while(low < threshold && low < n->value && !d->err) {
            if(pkt_bit(d))
                n->value = (uint8_t)low;
            else
                low++;
        }
        n->low = (uint8_t)low;
    }
    return n->value < threshold;
}

/* ---------- tier 2 ---------- */

static Precinct* precinct_get(
    Dec* d,
    const Coding* c,
    const int32_t tc[4],
    Res* res,
    int r,
    int p) {
    if(res->prec[p]) return res->prec[p];
    Precinct* pr = pool_alloc(d, sizeof(Precinct));
    if(!pr) return NULL;
    memset(pr, 0, sizeof(Precinct));
    int px = c->ppx[r] - (r ? 1 : 0);
    int py = c->ppy[r] - (r ? 1 : 0);
    int xcb = c->xcb < px ? c->xcb : px;
    int ycb = c->ycb < py ? c->ycb : py;
    int32_t gx = (res->x0 >> c->ppx[r]) + p % res->npx;
    int32_t gy = (res->y0 >> c->ppy[r]) + p / res->npx;
    for(int i = 0; i < (r ? 3 : 1); i++) {
        PrecBand* pb = &pr->band[i];
        int32_t bb[4];
        band_bounds(tc, c->levels, r, r ? i + 1 : 0, bb);
        int32_t x0 = gx << px, x1 = (gx + 1) << px;
        int32_t y0 = gy << py, y1 = (gy + 1) << py;
        if(x0 < bb[0]) x0 = bb[0];
        if(y0 < bb[1]) y0 = bb[1];
        if(x1 > bb[2]) x1 = bb[2];
        if(y1 > bb[3]) y1 = bb[3];
        if(x1 <= x0 || y1 <= y0) continue;
        pb->cx0 = x0 >> xcb;
        pb->cy0 = y0 >> ycb;
        pb->nx = (uint16_t)(cdivp(x1, xcb) - pb->cx0);
        pb->ny = (uint16_t)(cdivp(y1, ycb) - pb->cy0);
        pb->blk = pool_alloc(d, (size_t)pb->nx * pb->ny * sizeof(Block));
        pb->incl = tree_new(d, pb->nx, pb->ny);
        pb->zero = tree_new(d, pb->nx, pb->ny);
        if(!pb->blk || !pb->incl || !pb->zero) return NULL;
        memset(pb->blk, 0, (size_t)pb->nx * pb->ny * sizeof(Block));
    }
    res->prec[p] = pr;
    return pr;
}

static bool skip_marker(Dec* d, uint8_t code, uint32_t len) {
    uint32_t at = d->pos;
    if(at + len > d->end) return false;
    if(rd_byte(d) == 0xFF && rd_byte(d) == code) {
        d->pos = at + len;
        return true;
    }
    d->pos = at;
    return false;
}

static bool
    read_packet(Dec* d, const Params* pm, Precinct* pr, int nbands, int layer, bool keep) {
    if(pm->sop) skip_marker(d, 0x91, 6);
    d->bitbuf = 0;
    d->bitcount = 0;
    if(pkt_bit(d)) {
        for(int b = 0; b < nbands; b++) {
            PrecBand* pb = &pr->band[b];
            for(int i = 0; i < pb->nx * pb->ny && !d->err; i++) {
                Block* k = &pb->blk[i];
                int x = i % pb->nx, y = i / pb->nx;
                k->pending = 0;
                bool in;
                if(k->included)
                    in = pkt_bit(d);
                else
                    in = tree_decode(d, pb->incl, pb->nx, pb->ny, x, y, layer + 1);
                if(!in) continue;
                if(!k->included) {
                    int t = 1;
                    while(!tree_decode(d, pb->zero, pb->nx, pb->ny, x, y, t) && !d->err) {
                        if(++t > 40) return false;
                    }
                    k->zbp = (uint8_t)(t - 1);
                    k->included = 1;
                    k->lblock = 3;
                }
                uint32_t passes;
                if(!pkt_bit(d))
                    passes = 1;
                else if(!pkt_bit(d))
                    passes = 2;
                else if((passes = pkt_bits(d, 2)) < 3)
                    passes += 3;
                else if((passes = pkt_bits(d, 5)) < 31)
                    passes += 6;
                else
                    passes = 37 + pkt_bits(d, 7);
                while(pkt_bit(d) && !d->err) {
                    if(++k->lblock > 30) return false;
                }
                int bits = k->lblock;
                for(uint32_t v = passes; v > 1; v >>= 1)
                    bits++;
                if(bits > 31) return false;
                k->pending = pkt_bits(d, bits);
                if(k->passes + passes > 164) return false;
                k->passes = (uint8_t)(k->passes + passes);
            }
        }
    } else {
        for(int b = 0; b < nbands; b++)
            for(int i = 0; i < pr->band[b].nx * pr->band[b].ny; i++)
                pr->band[b].blk[i].pending = 0;
    }
    if(d->err) return false;
    if(d->bitbuf == 0xFF) d->pos++; /* stuffed byte after the header */
    if(pm->eph) skip_marker(d, 0x92, 2);

    for(int b = 0; b < nbands; b++) {
        PrecBand* pb = &pr->band[b];
        for(int i = 0; i < pb->nx * pb->ny; i++) {
            Block* k = &pb->blk[i];
            if(!k->pending) continue;
            if(k->pending > d->end - d->pos) return false;
            if(keep) {
                Seg* s = pool_alloc(d, sizeof(Seg));
                if(!s) return false;
                s->next = NULL;
                s->off = d->pos;
                s->len = k->pending;
                if(k->last)
                    k->last->next = s;
                else
                    k->first = s;
                k->last = s;
            }
            d->pos += k->pending;
        }
    }
    return true;
}

/* ---------- tier 1: MQ coder and bit plane passes ---------- */

typedef struct {
    uint16_t qe;
    uint8_t nmps, nlps, sw;
} MqState;

static const MqState mq_tab[47] = {
    {0x5601, 1, 1, 1},    {0x3401, 2, 6, 0},    {0x1801, 3, 9, 0},    {0x0AC1, 4, 12, 0},
    {0x0521, 5, 29, 0},   {0x0221, 38, 33, 0},  {0x5601, 7, 6, 1},    {0x5401, 8, 14, 0},
    {0x4801, 9, 14, 0},   {0x3801, 10, 14, 0},  {0x3001, 11, 17, 0},  {0x2401, 12, 18, 0},
    {0x1C01, 13, 20, 0},  {0x1601, 29, 21, 0},  {0x5601, 15, 14, 1},  {0x5401, 16, 14, 0},
    {0x5101, 17, 15, 0},  {0x4801, 18, 16, 0},  {0x3801, 19, 17, 0},  {0x3401, 20, 18, 0},
    {0x3001, 21, 19, 0},  {0x2801, 22, 19, 0},  {0x2401, 23, 20, 0},  {0x2201, 24, 21, 0},
    {0x1C01, 25, 22, 0},  {0x1801, 26, 23, 0},  {0x1601, 27, 24, 0},  {0x1401, 28, 25, 0},
    {0x1201, 29, 26, 0},  {0x1101, 30, 27, 0},  {0x0AC1, 31, 28, 0},  {0x09C1, 32, 29, 0},
    {0x08A1, 33, 30, 0},  {0x0521, 34, 31, 0},  {0x0441, 35, 32, 0},  {0x02A1, 36, 33, 0},
    {0x0221, 37, 34, 0},  {0x0141, 38, 35, 0},  {0x0111, 39, 36, 0},  {0x0085, 40, 37, 0},
    {0x0049, 41, 38, 0},  {0x0025, 42, 39, 0},  {0x0015, 43, 40, 0},  {0x0009, 44, 41, 0},
    {0x0005, 45, 42, 0},  {0x0001, 45, 43, 0},  {0x5601, 46, 46, 0},
};

#define F_SIG 1
#define F_NEG 2
#define F_VIS 4
#define F_REF 8

#define CX_SC 9
#define CX_MR 14
#define CX_RL 17
#define CX_UNI 18

typedef struct {
    const uint8_t* data;
    size_t bp;
    uint32_t c, a;
    int ct;
    uint8_t state[19], mps[19];

    int w, h, stride, orient;
    bool vcausal;
    uint8_t flags[66 * 66];
    int32_t mag[64 * 64];
} Block1;

static void mq_bytein(Block1* t) {
    if(t->data[t->bp] == 0xFF) {
        if(t->data[t->bp + 1] > 0x8F) {
            t->c += 0xFF00;
            t->ct = 8;
        } else {
            t->bp++;
            t->c += (uint32_t)t->data[t->bp] << 9;
            t->ct = 7;
        }
    } else {
        t->bp++;
        t->c += (uint32_t)t->data[t->bp] << 8;
        t->ct = 8;
    }
}

static void mq_reset_contexts(Block1* t) {
    memset(t->state, 0, sizeof(t->state));
    memset(t->mps, 0, sizeof(t->mps));
    t->state[0] = 4;
    t->state[CX_RL] = 3;
    t->state[CX_UNI] = 46;
}

static void mq_init(Block1* t, const uint8_t* data) {
    t->data = data;
    t->bp = 0;
    t->c = (uint32_t)data[0] << 16;
    mq_bytein(t);
    t->c <<= 7;
    t->ct -= 7;
    t->a = 0x8000;
    mq_reset_contexts(t);
}

static int mq(Block1* t, int cx) {
    const MqState* s = &mq_tab[t->state[cx]];
    int d = t->mps[cx];
    t->a -= s->qe;
    bool lps;
    if((t->c >> 16) < s->qe) {
        lps = t->a >= s->qe;
        t->a = s->qe;
    } else {
        t->c -= (uint32_t)s->qe << 16;
        if(t->a & 0x8000) return d;
        lps = t->a < s->qe;
    }
    if(lps) {
        d ^= 1;
        if(s->sw) t->mps[cx] ^= 1;
        t->state[cx] = s->nlps;
    } else {
        t->state[cx] = s->nmps;
    }
    do {
        if(!t->ct) mq_bytein(t);
        t->a <<= 1;
        t->c <<= 1;
        t->ct--;
    } while(!(t->a & 0x8000));
    return d;
}

/* neighbour counts of sample (x, y) */
static void neigh(const Block1* t, int x, int y, int* h, int* v, int* diag) {
    const uint8_t* f = &t->flags[(y + 1) * t->stride + x + 1];
    int s = t->stride;
    bool below = !(t->vcausal && (y & 3) == 3);
    *h = (f[-1] & F_SIG) + (f[1] & F_SIG);
    *v = (f[-s] & F_SIG) + (below ? (f[s] & F_SIG) : 0);
    *diag = (f[-s - 1] & F_SIG) + (f[-s + 1] & F_SIG) +
            (below ? (f[s - 1] & F_SIG) + (f[s + 1] & F_SIG) : 0);
}

static int zc_context(const Block1* t, int x, int y) {
    int h, v, d;
    neigh(t, x, y, &h, &v, &d);
    if(t->orient == 3) {
        int hv = h + v;
        if(d >= 3) return 8;
        if(d == 2) return hv ? 7 : 6;
        if(d == 1) return hv >= 2 ? 5 : hv ? 4 : 3;
        return hv >= 2 ? 2 : hv;
    }
    if(t->orient == 1) {
        int tmp = h;
        h = v;
        v = tmp;
    }
    if(h == 2) return 8;
    if(h == 1) return v ? 7 : d ? 6 : 5;
    if(v) return v == 2 ? 4 : 3;
    return d >= 2 ? 2 : d;
}

static int sign_part(uint8_t a, uint8_t b) {
    int v = 0;
    if(a & F_SIG) v += (a & F_NEG) ? -1 : 1;
    if(b & F_SIG) v += (b & F_NEG) ? -1 : 1;
    return v > 0 ? 1 : v < 0 ? -1 : 0;
}

static void become_significant(Block1* t, int x, int y, int bp) {
    uint8_t* f = &t->flags[(y + 1) * t->stride + x + 1];
    int s = t->stride;
    bool below = !(t->vcausal && (y & 3) == 3);
    int h = sign_part(f[-1], f[1]);
    int v = sign_part(f[-s], below ? f[s] : 0);
    int flip = h < 0 || (h == 0 && v < 0);
    if(flip) {
        h = -h;
        v = -v;
    }
    int cx = h ? CX_SC + 3 + v : CX_SC + (v ? 1 : 0);
    int neg = mq(t, cx) ^ flip;
    *f |= F_SIG | (neg ? F_NEG : 0);
    t->mag[y * t->w + x] |= (int32_t)1 << bp;
}

static void pass_significance(Block1* t, int bp) {
    for(int y0 = 0; y0 < t->h; y0 += 4) {
        for(int x = 0; x < t->w; x++) {
            for(int y = y0; y < y0 + 4 && y < t->h; y++) {
                uint8_t* f = &t->flags[(y + 1) * t->stride + x + 1];
                if(*f & F_SIG) continue;
                int cx = zc_context(t, x, y);
                if(!cx) continue;
                if(mq(t, cx)) become_significant(t, x, y, bp);
                *f |= F_VIS;
            }
        }
    }
}

static void pass_refinement(Block1* t, int bp) {
    for(int y0 = 0; y0 < t->h; y0 += 4) {
        for(int x = 0; x < t->w; x++) {
            for(int y = y0; y < y0 + 4 && y < t->h; y++) {
                uint8_t* f = &t->flags[(y + 1) * t->stride + x + 1];
                if((*f & (F_SIG | F_VIS)) != F_SIG) continue;
                int cx = CX_MR + 2;
                if(!(*f & F_REF)) {
                    int h, v, d;
                    neigh(t, x, y, &h, &v, &d);
                    cx = CX_MR + ((h + v + d) ? 1 : 0);
                }
                if(mq(t, cx)) t->mag[y * t->w + x] |= (int32_t)1 << bp;
                *f |= F_REF;
            }
        }
    }
}

static void pass_cleanup(Block1* t, int bp) {
    for(int y0 = 0; y0 < t->h; y0 += 4) {
        for(int x = 0; x < t->w; x++) {
            int y = y0;
            if(y0 + 4 <= t->h) {
                bool run = true;
                for(int k = 0; k < 4 && run; k++) {
                    if(t->flags[(y0 + k + 1) * t->stride + x + 1] & (F_SIG | F_VIS)) run = false;
                    if(run && zc_context(t, x, y0 + k)) run = false;
                }
                if(run) {
                    if(!mq(t, CX_RL)) continue;
                    int r = mq(t, CX_UNI) << 1;
                    r |= mq(t, CX_UNI);
                    become_significant(t, x, y0 + r, bp);
                    y = y0 + r + 1;
                }
            }
            for(; y < y0 + 4 && y < t->h; y++) {
                uint8_t* f = &t->flags[(y + 1) * t->stride + x + 1];
                if(!(*f & (F_SIG | F_VIS))) {
                    if(mq(t, zc_context(t, x, y))) become_significant(t, x, y, bp);
                }
                *f &= (uint8_t)~F_VIS;
            }
        }
    }
}

/* decode one code block into t->mag / t->flags, returns the lowest plane reached */
static int block_decode(Block1* t, const uint8_t* data, int planes, int passes, uint8_t style) {
    memset(t->flags, 0, sizeof(t->flags));
    memset(t->mag, 0, (size_t)t->w * t->h * sizeof(int32_t));
    t->stride = t->w + 2;
    t->vcausal = style & 0x08;
    mq_init(t, data);
    int bp = planes - 1;
    int type = 2;
    int last = bp;
    for(int i = 0; i < passes && bp >= 0; i++) {
        last = bp;
        if(type == 0)
            pass_significance(t, bp);
        else if(type == 1)
            pass_refinement(t, bp);
        else {
            pass_cleanup(t, bp);
            if(style & 0x20)
                for(int k = 0; k < 4; k++)
                    mq(t, CX_UNI);
        }
        if(style & 0x02) mq_reset_contexts(t);
        if(++type == 3) {
            type = 0;
            bp--;
        }
    }
    return last;
}

/* ---------- wavelet ---------- */

typedef union {
    int32_t i;
    float f;
} Coef;

/* line holds n interleaved samples starting at coordinate parity odd0 */
static void extend_line(Coef* x, int n) {
    int period = 2 * (n - 1);
    for(int k = 1; k <= EXTEND; k++) {
        int l = k % period;
        if(l >= n) l = period - l;
        int r = (n - 1 + k) % period;
        if(r >= n) r = period - r;
        x[-k] = x[l];
        x[n - 1 + k] = x[r];
    }
}

static void synth_line(Coef* x, int n, int odd0, bool reversible) {
    if(n == 1) {
        if(odd0) {
            if(reversible)
                x[0].i >>= 1;
            else
                x[0].f *= 0.5f;
        }
        return;
    }
    extend_line(x, n);
    int lo = -EXTEND + 1, hi = n + EXTEND - 1;
    /* index k has coordinate parity (k + odd0) & 1 */
    int even = lo + ((lo + odd0) & 1);
    int odd = lo + ((lo + odd0 + 1) & 1);
    if(reversible) {
        for(int k = even; k < hi; k += 2)
            x[k].i -= (x[k - 1].i + x[k + 1].i + 2) >> 2;
        for(int k = odd; k < hi; k += 2)
            x[k].i += (x[k - 1].i + x[k + 1].i) >> 1;
    } else {
        static const float step[4] = {0.443506852f, 0.882911075f, -0.052980118f, -1.586134342f};
        for(int k = -EXTEND; k < n + EXTEND; k++)
            x[k].f *= ((k + odd0) & 1) ? 0.812893066f : 1.230174105f;
        for(int s = 0; s < 4; s++)
            for(int k = (s & 1) ? odd : even; k < hi; k += 2)
                x[k].f -= step[s] * (x[k - 1].f + x[k + 1].f);
    }
}

/*
 * The tile buffer is 16 bit to save RAM: integers for 5/3, fixed point with
 * 4 fraction bits for 9/7. The line being filtered uses full 32 bit values.
 */
static int16_t clamp16(int32_t v) {
    return v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v;
}

static void coef_load(Coef* dst, int16_t v, bool reversible) {
    if(reversible)
        dst->i = v;
    else
        dst->f = (float)v * 0.0625f;
}

static int16_t coef_store(const Coef* src, bool reversible) {
    if(reversible) return clamp16(src->i);
    float f = src->f * 16.0f;
    if(f > 32767.0f) f = 32767.0f;
    if(f < -32768.0f) f = -32768.0f;
    return (int16_t)(f < 0.0f ? f - 0.5f : f + 0.5f);
}

/* one level: buffer holds LL HL / LH HH of the w x h resolution */
static void synth_level(
    int16_t* buf,
    int stride,
    int w,
    int h,
    int32_t x0,
    int32_t y0,
    Coef* line,
    bool reversible) {
    Coef* x = line + EXTEND;
    int ox = x0 & 1, oy = y0 & 1;
    int nl = (int)(cdivp(x0 + w, 1) - cdivp(x0, 1));
    for(int row = 0; row < h; row++) {
        int16_t* p = buf + (size_t)row * stride;
        for(int k = 0; k < nl; k++)
            coef_load(&x[2 * k + ox], p[k], reversible);
        for(int k = 0; k < w - nl; k++)
            coef_load(&x[2 * k + 1 - ox], p[nl + k], reversible);
        synth_line(x, w, ox, reversible);
        for(int k = 0; k < w; k++)
            p[k] = coef_store(&x[k], reversible);
    }
    int nlv = (int)(cdivp(y0 + h, 1) - cdivp(y0, 1));
    for(int col = 0; col < w; col++) {
        int16_t* p = buf + col;
        for(int k = 0; k < nlv; k++)
            coef_load(&x[2 * k + oy], p[(size_t)k * stride], reversible);
        for(int k = 0; k < h - nlv; k++)
            coef_load(&x[2 * k + 1 - oy], p[(size_t)(nlv + k) * stride], reversible);
        synth_line(x, h, oy, reversible);
        for(int k = 0; k < h; k++)
            p[(size_t)k * stride] = coef_store(&x[k], reversible);
    }
}

/* ---------- one tile component ---------- */

typedef struct {
    int32_t tc[4];
    int32_t tx0, ty0, tx1, ty1; /* tile on the reference grid */
} TileGeo;

static void tile_geo(const Dec* d, int tile, int comp, TileGeo* g) {
    int across = (int)cdiv((int32_t)(d->xsiz - d->xtosiz), (int32_t)d->xtsiz);
    int32_t p = tile % across, q = tile / across;
    int32_t x0 = (int32_t)(d->xtosiz + (uint32_t)p * d->xtsiz);
    int32_t y0 = (int32_t)(d->ytosiz + (uint32_t)q * d->ytsiz);
    int64_t x1 = (int64_t)x0 + d->xtsiz, y1 = (int64_t)y0 + d->ytsiz;
    g->tx0 = x0 > (int32_t)d->xosiz ? x0 : (int32_t)d->xosiz;
    g->ty0 = y0 > (int32_t)d->yosiz ? y0 : (int32_t)d->yosiz;
    g->tx1 = x1 < (int64_t)d->xsiz ? (int32_t)x1 : (int32_t)d->xsiz;
    g->ty1 = y1 < (int64_t)d->ysiz ? (int32_t)y1 : (int32_t)d->ysiz;
    g->tc[0] = cdiv(g->tx0, d->dx[comp]);
    g->tc[1] = cdiv(g->ty0, d->dy[comp]);
    g->tc[2] = cdiv(g->tx1, d->dx[comp]);
    g->tc[3] = cdiv(g->ty1, d->dy[comp]);
}

/* parse the packets of one tile, keeping the data of the wanted blocks */
static const char* tile_packets(
    Dec* d,
    int tile,
    const Params* pm,
    Res* res[MAX_COMP],
    const TileGeo geo[MAX_COMP],
    const int top[MAX_COMP],
    uint8_t wanted_comps) {
    uint32_t remaining = 0;
    int max_res = 0;
    for(int c = 0; c < d->ncomp; c++) {
        int levels = pm->cod[c].levels;
        if(levels + 1 > max_res) max_res = levels + 1;
        for(int r = 0; r <= levels; r++) {
            int n = res[c][r].npx * res[c][r].npy;
            if(pm->order >= 2 && n > 1) return ERR_UNSUP;
            if((wanted_comps & (1 << c)) && r <= top[c]) remaining += (uint32_t)n * pm->layers;
        }
    }

    int part = -1;
    d->pos = d->end = 0;

    /* the three nesting levels depend on the progression order */
    int n0, n1, n2;
    switch(pm->order) {
    case 0: /* LRCP */
        n0 = pm->layers, n1 = max_res, n2 = d->ncomp;
        break;
    case 1: /* RLCP */
        n0 = max_res, n1 = pm->layers, n2 = d->ncomp;
        break;
    case 2: /* RPCL */
        n0 = max_res, n1 = d->ncomp, n2 = pm->layers;
        break;
    default: /* PCRL, CPRL with one precinct */
        n0 = d->ncomp, n1 = max_res, n2 = pm->layers;
        break;
    }

    for(int i = 0; i < n0 && remaining; i++) {
        for(int j = 0; j < n1 && remaining; j++) {
            for(int k = 0; k < n2 && remaining; k++) {
                int l, r, c;
                if(pm->order == 0)
                    l = i, r = j, c = k;
                else if(pm->order == 1)
                    r = i, l = j, c = k;
                else if(pm->order == 2)
                    r = i, c = j, l = k;
                else
                    c = i, r = j, l = k;
                if(r > pm->cod[c].levels) continue;
                Res* rs = &res[c][r];
                for(int p = 0; p < rs->npx * rs->npy && remaining; p++) {
                    while(d->pos >= d->end) {
                        /* next tile part of this tile: skip its header */
                        do {
                            if(++part >= d->nparts) return NULL; /* truncated */
                        } while(d->parts[part].tile != tile);
                        d->end = d->parts[part].off + d->parts[part].len;
                        d->pos = d->parts[part].off + 12;
                        while(d->pos < d->end) {
                            uint16_t marker = U16(d);
                            if(d->err) return d->err;
                            if(marker == 0xFF93) break;
                            uint32_t start = d->pos;
                            uint16_t len = U16(d);
                            if(len < 2) return ERR_BROKEN;
                            d->pos = start + len;
                        }
                    }
                    Precinct* pr = precinct_get(d, &pm->cod[c], geo[c].tc, rs, r, p);
                    if(!pr) return d->err;
                    bool want = (wanted_comps & (1 << c)) && r <= top[c];
                    if(!read_packet(d, pm, pr, r ? 3 : 1, l, want)) {
                        /* damaged or cut file: show what has been read */
                        return d->err == ERR_MEM ? ERR_MEM : NULL;
                    }
                    if(want) remaining--;
                }
            }
        }
    }
    return NULL;
}

static float pow2f(int e) {
    float v = 1.0f;
    for(; e > 0; e--)
        v *= 2.0f;
    for(; e < 0; e++)
        v *= 0.5f;
    return v;
}

/* decode the blocks of one component up to resolution top and run the DWT */
static const char* tile_component(
    Dec* d,
    const Params* pm,
    int comp,
    Res* res,
    const TileGeo* g,
    int top,
    int16_t* buf,
    Coef* line,
    Block1* t,
    uint8_t* data) {
    const Coding* c = &pm->cod[comp];
    const Quant* q = &pm->qcd[comp];
    int w = res[top].x1 - res[top].x0;
    int h = res[top].y1 - res[top].y0;
    memset(buf, 0, (size_t)w * h * sizeof(int16_t));
    /* very deep images are scaled down to fit into 16 bit */
    int drop = d->prec[comp] > 12 ? d->prec[comp] - 12 : 0;

    for(int r = 0; r <= top; r++) {
        Res* rs = &res[r];
        int lw = r ? res[r - 1].x1 - res[r - 1].x0 : 0;
        int lh = r ? res[r - 1].y1 - res[r - 1].y0 : 0;
        int px = c->ppx[r] - (r ? 1 : 0), py = c->ppy[r] - (r ? 1 : 0);
        int xcb = c->xcb < px ? c->xcb : px;
        int ycb = c->ycb < py ? c->ycb : py;
        for(int p = 0; p < rs->npx * rs->npy; p++) {
            Precinct* pr = rs->prec[p];
            if(!pr) continue;
            for(int bi = 0; bi < (r ? 3 : 1); bi++) {
                int orient = r ? bi + 1 : 0;
                int idx = r ? 3 * (r - 1) + 1 + bi : 0;
                int eps, mu = 0;
                if(q->style == 0) {
                    eps = q->val[idx];
                } else if(q->style == 1) { /* derived from LL */
                    eps = (q->val[0] >> 11) - (r ? r - 1 : 0);
                    mu = q->val[0] & 0x7FF;
                } else {
                    eps = q->val[idx] >> 11;
                    mu = q->val[idx] & 0x7FF;
                }
                int planes = q->guard + eps - 1;
                int gain = orient == 0 ? 0 : orient == 3 ? 2 : 1;
                float step = pow2f(d->prec[comp] + gain - eps) * (1.0f + (float)mu / 2048.0f);
                int32_t bb[4];
                band_bounds(g->tc, c->levels, r, orient, bb);
                PrecBand* pb = &pr->band[bi];
                for(int n = 0; n < pb->nx * pb->ny; n++) {
                    Block* k = &pb->blk[n];
                    if(!k->first) continue;
                    if(d->io->progress && !d->io->progress(d->io->ctx, -1, 0)) return ERR_CANCEL;

                    size_t len = 0;
                    for(Seg* s = k->first; s; s = s->next) {
                        size_t take = s->len;
                        if(take > MAX_BLOCK_BYTES - len) take = MAX_BLOCK_BYTES - len;
                        if(!d->io->seek(d->io->ctx, s->off) ||
                           d->io->read(d->io->ctx, data + len, take) != take)
                            return ERR_BROKEN;
                        len += take;
                    }
                    d->cache_len = 0;
                    data[len] = 0xFF;
                    data[len + 1] = 0xFF;

                    int32_t x0 = (pb->cx0 + n % pb->nx) << xcb;
                    int32_t y0 = (pb->cy0 + n / pb->nx) << ycb;
                    int32_t x1 = x0 + (1 << xcb), y1 = y0 + (1 << ycb);
                    if(x0 < bb[0]) x0 = bb[0];
                    if(y0 < bb[1]) y0 = bb[1];
                    if(x1 > bb[2]) x1 = bb[2];
                    if(y1 > bb[3]) y1 = bb[3];
                    t->w = x1 - x0;
                    t->h = y1 - y0;
                    t->orient = orient;
                    int bits = planes - k->zbp;
                    if(t->w <= 0 || t->h <= 0 || bits <= 0 || bits > 30) continue;
                    int low = block_decode(t, data, bits, k->passes, c->style);

                    int ox = x0 - bb[0] + ((orient & 1) ? lw : 0);
                    int oy = y0 - bb[1] + ((orient & 2) ? lh : 0);
                    for(int y = 0; y < t->h; y++) {
                        int16_t* dst = buf + (size_t)(oy + y) * w + ox;
                        const uint8_t* f = &t->flags[(y + 1) * t->stride + 1];
                        const int32_t* m = &t->mag[y * t->w];
                        for(int x = 0; x < t->w; x++) {
                            int32_t v = m[x];
                            if(v && low > 0) v += (int32_t)1 << (low - 1);
                            if(f[x] & F_NEG) v = -v;
                            if(c->reversible) {
                                dst[x] = clamp16(v >> drop);
                            } else {
                                Coef value = {.f = (float)v * step * pow2f(-drop)};
                                dst[x] = coef_store(&value, false);
                            }
                        }
                    }
                }
            }
        }
        if(r) {
            synth_level(
                buf,
                w,
                rs->x1 - rs->x0,
                rs->y1 - rs->y0,
                rs->x0,
                rs->y0,
                line,
                c->reversible);
        }
    }
    return NULL;
}

/* ---------- whole image ---------- */

typedef struct {
    int top; /* resolution level to decode */
    int32_t rx0, ry0, rw, rh; /* reduced image of this component */
} Plan;

static void plan_component(const Dec* d, int comp, int levels, int discard, Plan* p) {
    if(discard > levels) discard = levels;
    p->top = levels - discard;
    p->rx0 = cdivp(cdiv((int32_t)d->xosiz, d->dx[comp]), discard);
    p->ry0 = cdivp(cdiv((int32_t)d->yosiz, d->dy[comp]), discard);
    p->rw = cdivp(cdiv((int32_t)d->xsiz, d->dx[comp]), discard) - p->rx0;
    p->rh = cdivp(cdiv((int32_t)d->ysiz, d->dy[comp]), discard) - p->ry0;
}

static const char* decode_tile(
    Dec* d,
    int tile,
    int discard,
    uint8_t comps,
    Jp2Image* out,
    Block1* t,
    uint8_t* data) {
    Params* pm = dec_alloc(d, sizeof(Params));
    if(!pm) return ERR_MEM;
    *pm = d->main;
    const char* err = NULL;

    /* COD / QCD overrides in the tile part headers */
    uint8_t coc = 0, qcc = 0;
    for(int i = 0; i < d->nparts && !err; i++) {
        if(d->parts[i].tile != tile) continue;
        uint32_t end = d->parts[i].off + d->parts[i].len;
        d->pos = d->parts[i].off + 12;
        while(d->pos < end && !d->err) {
            uint16_t marker = U16(d);
            if(marker == 0xFF93) break;
            uint32_t start = d->pos;
            uint16_t len = U16(d);
            if(len < 2) {
                err = ERR_BROKEN;
                break;
            }
            if(!parse_param(d, pm, marker, start + len, &coc, &qcc)) {
                err = ERR_UNSUP;
                break;
            }
            d->pos = start + len;
        }
    }

    Res* res[MAX_COMP] = {0};
    TileGeo geo[MAX_COMP];
    int top[MAX_COMP] = {0};
    for(int c = 0; c < d->ncomp && !err; c++) {
        const Coding* cd = &pm->cod[c];
        tile_geo(d, tile, c, &geo[c]);
        int dis = discard > cd->levels ? cd->levels : discard;
        top[c] = cd->levels - dis;
        res[c] = pool_alloc(d, (cd->levels + 1) * sizeof(Res));
        if(!res[c]) {
            err = ERR_MEM;
            break;
        }
        for(int r = 0; r <= cd->levels; r++) {
            Res* rs = &res[c][r];
            int nb = cd->levels - r;
            rs->x0 = cdivp(geo[c].tc[0], nb);
            rs->y0 = cdivp(geo[c].tc[1], nb);
            rs->x1 = cdivp(geo[c].tc[2], nb);
            rs->y1 = cdivp(geo[c].tc[3], nb);
            rs->npx = rs->x1 > rs->x0 ?
                          (uint16_t)(cdivp(rs->x1, cd->ppx[r]) - (rs->x0 >> cd->ppx[r])) :
                          0;
            rs->npy = rs->y1 > rs->y0 ?
                          (uint16_t)(cdivp(rs->y1, cd->ppy[r]) - (rs->y0 >> cd->ppy[r])) :
                          0;
            size_t n = (size_t)rs->npx * rs->npy;
            rs->prec = pool_alloc(d, (n ? n : 1) * sizeof(Precinct*));
            if(!rs->prec) {
                err = ERR_MEM;
                break;
            }
            memset(rs->prec, 0, (n ? n : 1) * sizeof(Precinct*));
        }
    }

    if(!err) err = tile_packets(d, tile, pm, res, geo, top, comps);

    for(int c = 0; c < d->ncomp && !err; c++) {
        if(!(comps & (1 << c))) continue;
        Res* rs = &res[c][top[c]];
        int w = rs->x1 - rs->x0, h = rs->y1 - rs->y0;
        if(w <= 0 || h <= 0) continue;
        if((uint64_t)w * h > 0x10000) {
            err = ERR_MEM;
            break;
        }
        size_t bytes = (size_t)w * h * sizeof(int16_t);
        size_t line_bytes = (size_t)((w > h ? w : h) + 2 * EXTEND + 2) * sizeof(Coef);
        int16_t* buf = dec_alloc(d, bytes);
        Coef* line = dec_alloc(d, line_bytes);
        if(!buf || !line)
            err = ERR_MEM;
        else
            err = tile_component(d, pm, c, res[c], &geo[c], top[c], buf, line, t, data);

        if(!err) {
            Plan p;
            plan_component(d, c, pm->cod[c].levels, discard, &p);
            int weight = 256;
            if(comps == 7) weight = c == 0 ? 77 : c == 1 ? 150 : 29;
            int prec = d->prec[c] > 12 ? 12 : d->prec[c];
            int shift = prec - 8;
            int32_t dc = d->sgnd[c] ? 0 : (int32_t)1 << (prec - 1);
            int32_t bias = d->sgnd[c] ? 128 : 0;
            /* source samples per output pixel, used for a 2x2 average */
            bool avg_x = p.rw >= 2 * out->w, avg_y = p.rh >= 2 * out->h;
            for(int oy = 0; oy < out->h; oy++) {
                int32_t sy = (int32_t)(((int64_t)oy * 2 + 1) * p.rh / (2 * out->h)) + p.ry0 -
                             rs->y0;
                if(sy < 0 || sy >= h) continue;
                for(int ox = 0; ox < out->w; ox++) {
                    int32_t sx = (int32_t)(((int64_t)ox * 2 + 1) * p.rw / (2 * out->w)) + p.rx0 -
                                 rs->x0;
                    if(sx < 0 || sx >= w) continue;
                    int32_t x2 = avg_x && sx + 1 < w ? sx + 1 : sx;
                    int32_t y2 = avg_y && sy + 1 < h ? sy + 1 : sy;
                    int32_t sum = 0;
                    sum = buf[(size_t)sy * w + sx] + buf[(size_t)sy * w + x2] +
                          buf[(size_t)y2 * w + sx] + buf[(size_t)y2 * w + x2];
                    /* 9/7 samples carry 4 fraction bits */
                    if(!pm->cod[c].reversible) sum = (sum + 8) >> 4;
                    int32_t v = ((sum + 2) >> 2) + dc;
                    v = shift >= 0 ? v >> shift : v * (1 << -shift);
                    v += bias;
                    if(v < 0) v = 0;
                    if(v > 255) v = 255;
                    size_t o = (size_t)oy * out->w + ox;
                    int total = (c == 0 ? 0 : out->pix[o]) + ((v * weight + 128) >> 8);
                    out->pix[o] = (uint8_t)(total > 255 ? 255 : total);
                }
            }
        }
        dec_free(d, buf, bytes);
        dec_free(d, line, line_bytes);
    }

    pool_reset(d);
    dec_free(d, pm, sizeof(Params));
    return err;
}

static const char* decode_image(
    const Jp2Io* io,
    uint16_t max_w,
    uint16_t max_h,
    size_t mem_limit,
    Jp2Image* out) {
    memset(out, 0, sizeof(*out));
    if(mem_limit < sizeof(Dec) + sizeof(Block1) + 24000) return ERR_MEM;
    Dec* d = malloc(sizeof(Dec));
    memset(d, 0, sizeof(Dec));
    d->io = io;
    d->mem_left = mem_limit - sizeof(Dec);
    Block1* t = NULL;
    uint8_t* data = NULL;
    const char* err = NULL;

    d->parts = dec_alloc(d, MAX_PARTS * sizeof(Part));
    if(!d->parts) err = ERR_MEM;
    if(!err) err = parse_headers(d);

    if(!err) {
        uint32_t w = d->xsiz - d->xosiz, h = d->ysiz - d->yosiz;
        out->full_w = w;
        out->full_h = h;
        uint32_t ow = w, oh = h;
        if(ow > max_w) {
            oh = (uint32_t)((uint64_t)oh * max_w / ow);
            ow = max_w;
        }
        if(oh > max_h) {
            ow = (uint32_t)((uint64_t)ow * max_h / oh);
            oh = max_h;
        }
        out->w = (uint16_t)(ow ? ow : 1);
        out->h = (uint16_t)(oh ? oh : 1);
        out->pix = dec_alloc(d, (size_t)out->w * out->h);
        t = dec_alloc(d, sizeof(Block1));
        data = dec_alloc(d, MAX_BLOCK_BYTES + 2);
        if(!out->pix || !t || !data) err = ERR_MEM;
    }

    if(!err) {
        uint8_t comps = (d->ncomp >= 3 && !d->main.mct) ? 7 : 1;
        int levels = d->main.cod[0].levels;
        /* smallest resolution that still covers the output */
        int discard = 0;
        for(int k = 1; k <= levels; k++) {
            Plan p;
            plan_component(d, 0, levels, k, &p);
            if(p.rw * 4 < out->w * 3 || p.rh * 4 < out->h * 3) break;
            discard = k;
        }
        /* go lower if one tile would not fit into memory */
        for(;;) {
            uint32_t tw = d->xtsiz < out->full_w ? d->xtsiz : out->full_w;
            uint32_t th = d->ytsiz < out->full_h ? d->ytsiz : out->full_h;
            tw = (tw >> discard) / d->dx[0] + 1;
            th = (th >> discard) / d->dy[0] + 1;
            if((uint64_t)tw * th * sizeof(int16_t) <= d->mem_left * 2 / 3) break;
            if(discard >= levels) {
                err = ERR_MEM;
                break;
            }
            discard++;
        }
        int across = (int)cdiv((int32_t)(d->xsiz - d->xtosiz), (int32_t)d->xtsiz);
        int down = (int)cdiv((int32_t)(d->ysiz - d->ytosiz), (int32_t)d->ytsiz);
        if(across * down > MAX_PARTS) err = ERR_MEM;
        for(int i = 0; i < across * down && !err; i++) {
            if(io->progress && !io->progress(io->ctx, i, across * down)) {
                err = ERR_CANCEL;
                break;
            }
            err = decode_tile(d, i, discard, comps, out, t, data);
        }
    }

    pool_reset(d);
    free(data);
    free(t);
    free(d->parts);
    free(d);
    if(err) {
        free(out->pix);
        out->pix = NULL;
    }
    return err;
}

const char*
    jp2_decode(const Jp2Io* io, uint16_t max_w, uint16_t max_h, size_t mem_limit, Jp2Image* out) {
    const char* err = decode_image(io, max_w, max_h, mem_limit, out);
    /* short of memory: try again with a screen sized result */
    if(err == ERR_MEM && max_w > 128) err = decode_image(io, 128, 64, mem_limit, out);
    return err;
}
