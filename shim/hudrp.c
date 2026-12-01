// Telemetria de render passes do HUD (v6): numa GPU de tiles (Mali), cada render pass carrega da RAM
// os anexos com loadOp=LOAD e grava de volta os com storeOp=STORE. Muitos passes por quadro com
// LOAD/STORE gastam banda e tempo de GPU fora dos shaders. Aqui contamos, por quadro:
//   passes, anexos carregados/gravados e MB estimados (área x bytes por pixel x amostras),
//   cópias/blits/resolves de imagem e barreiras.
// A contagem é feita na GRAVAÇÃO dos command buffers (vale para jogos que regravam a cada quadro,
// o caso comum). A cada 10 s grava em vkshim_rp.txt as configurações de pass mais frequentes.
#include "hud.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

volatile unsigned hud_copies, hud_barriers;
static volatile unsigned rp_n, rp_loads, rp_stores, rp_clears;
static volatile unsigned long long rp_load_b, rp_store_b;

/* ---- mapa simples handle -> dados (encadeado, protegido por mutex) ---- */
#define NB 1024
typedef struct Ent { uint64_t k; struct Ent *nx; uint32_t n, w, h, nv; VkFormat f; uint64_t img, v[10]; HudAtt a[]; } Ent;
typedef struct { Ent *b[NB]; } Map;
static Map m_rp, m_fb, m_view, m_img;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static unsigned hsh(uint64_t k) { k ^= k >> 33; k *= 0xff51afd7ed558ccdULL; k ^= k >> 33; return (unsigned)k & (NB - 1); }
static void put(Map *m, Ent *e) {
    unsigned h = hsh(e->k);
    pthread_mutex_lock(&mu);
    for (Ent **p = &m->b[h]; *p; p = &(*p)->nx) if ((*p)->k == e->k) { Ent *o = *p; *p = o->nx; free(o); break; }
    e->nx = m->b[h]; m->b[h] = e;
    pthread_mutex_unlock(&mu);
}
static void del(Map *m, uint64_t k) {
    if (!k) return;
    unsigned h = hsh(k);
    pthread_mutex_lock(&mu);
    for (Ent **p = &m->b[h]; *p; p = &(*p)->nx) if ((*p)->k == k) { Ent *o = *p; *p = o->nx; free(o); break; }
    pthread_mutex_unlock(&mu);
}
/* chamar com mu travado */
static Ent *get(Map *m, uint64_t k) { for (Ent *e = m->b[hsh(k)]; e; e = e->nx) if (e->k == k) return e; return NULL; }

static unsigned bpp(VkFormat f) {
    switch ((int)f) {
    case VK_FORMAT_R8_UNORM: case VK_FORMAT_R8_UINT: case VK_FORMAT_R8_SINT: case VK_FORMAT_R8_SNORM: case VK_FORMAT_S8_UINT: return 1;
    case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R16_SFLOAT: case VK_FORMAT_R16_UNORM: case VK_FORMAT_R16_UINT:
    case VK_FORMAT_R5G6B5_UNORM_PACK16: case VK_FORMAT_B5G6R5_UNORM_PACK16: case VK_FORMAT_R4G4B4A4_UNORM_PACK16:
    case VK_FORMAT_A1R5G5B5_UNORM_PACK16: case VK_FORMAT_R5G5B5A1_UNORM_PACK16: case VK_FORMAT_D16_UNORM: return 2;
    case VK_FORMAT_D16_UNORM_S8_UINT: return 3;
    case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R16G16B16A16_UNORM: case VK_FORMAT_R16G16B16A16_UINT:
    case VK_FORMAT_R32G32_SFLOAT: case VK_FORMAT_R32G32_UINT: case VK_FORMAT_D32_SFLOAT_S8_UINT: return 8;
    case VK_FORMAT_R32G32B32A32_SFLOAT: case VK_FORMAT_R32G32B32A32_UINT: return 16;
    default: return 4;  /* RGBA8/BGRA8/A2B10G10R10/B10G11R11/R32/D24S8/D32/X8D24 etc. */
    }
}
static int is_ds(VkFormat f) { return f >= VK_FORMAT_D16_UNORM && f <= VK_FORMAT_D32_SFLOAT_S8_UINT; }

/* ---- assinaturas de pass (ranking) ---- */
#define RP_NSIG 256
static struct { char s[160]; unsigned n; } sig[RP_NSIG];
static unsigned nsig;
static char rp_path[300];
static long long rp_t0;

static void count_sig(const char *s) {
    pthread_mutex_lock(&mu);
    unsigned i;
    for (i = 0; i < nsig; i++) if (!strcmp(sig[i].s, s)) break;
    if (i == nsig && nsig < RP_NSIG) { snprintf(sig[i].s, sizeof sig[i].s, "%s", s); sig[i].n = 0; nsig++; }
    if (i < nsig) sig[i].n++;
    pthread_mutex_unlock(&mu);
}

/* conta um pass: área + anexos */
static void count_pass(uint32_t w, uint32_t h, uint32_t n, const HudAtt *a) {
    char s[160]; int o = snprintf(s, sizeof s, "%ux%u", w, h);
    unsigned long long px = (unsigned long long)w * h;
    unsigned ld = 0, st = 0, cl = 0; unsigned long long lb = 0, sb = 0;
    for (uint32_t i = 0; i < n; i++) {
        unsigned b = bpp(a[i].f) * (a[i].samples ? a[i].samples : 1);
        int L = a[i].load == 1 || a[i].sload == 1, S = a[i].store || a[i].sstore, C = a[i].load == 2;
        if (L) { ld++; lb += px * b; }
        if (S) { st++; sb += px * b; }
        if (C) cl++;
        if (o < (int)sizeof s - 12)
            o += snprintf(s + o, sizeof s - o, " %s%u%s:%c%c", is_ds(a[i].f) ? "Z" : "C", bpp(a[i].f) * 8,
                          a[i].samples > 1 ? "ms" : "", L ? 'L' : C ? 'C' : '-', S ? 'S' : '-');
    }
    __sync_fetch_and_add(&rp_n, 1);
    __sync_fetch_and_add(&rp_loads, ld); __sync_fetch_and_add(&rp_stores, st); __sync_fetch_and_add(&rp_clears, cl);
    __sync_fetch_and_add(&rp_load_b, lb); __sync_fetch_and_add(&rp_store_b, sb);
    count_sig(s);
}

void hudrp_init(const char *csv_path) {
    const char *sl = strrchr(csv_path, '/');
    if (!sl) return;
    snprintf(rp_path, sizeof rp_path, "%.*s/vkshim_rp.txt", (int)(sl - csv_path), csv_path);
}

void hudrp_renderpass(VkRenderPass rp, uint32_t n, const HudAtt *a) {
    if (!rp) return;
    Ent *e = malloc(sizeof *e + n * sizeof *a);
    if (!e) return;
    e->k = (uint64_t)rp; e->n = n; memcpy(e->a, a, n * sizeof *a);
    put(&m_rp, e);
}
void hudrp_renderpass_destroy(VkRenderPass rp) { del(&m_rp, (uint64_t)rp); }
void hudrp_framebuffer(VkFramebuffer fb, uint32_t w, uint32_t h, uint32_t nv, const VkImageView *v) {
    if (!fb) return;
    Ent *e = calloc(1, sizeof *e); if (!e) return;
    e->k = (uint64_t)fb; e->w = w; e->h = h;
    e->nv = v ? (nv < 10 ? nv : 10) : 0;
    for (uint32_t i = 0; i < e->nv; i++) e->v[i] = (uint64_t)v[i];
    put(&m_fb, e);
}
void hudrp_framebuffer_destroy(VkFramebuffer fb) { del(&m_fb, (uint64_t)fb); }
void hudrp_view(VkImageView v, VkFormat f, VkImage img) {
    if (!v) return;
    Ent *e = calloc(1, sizeof *e); if (!e) return;
    e->k = (uint64_t)v; e->f = f; e->img = (uint64_t)img; put(&m_view, e);
}
void hudrp_image(VkImage img, uint32_t w, uint32_t h, VkFormat f) {
    if (!img) return;
    Ent *e = calloc(1, sizeof *e); if (!e) return;
    e->k = (uint64_t)img; e->w = w; e->h = h; e->f = f; put(&m_img, e);
}
void hudrp_image_destroy(VkImage img) { del(&m_img, (uint64_t)img); }
void hudrp_view_destroy(VkImageView v) { del(&m_view, (uint64_t)v); }

void hudrp_begin(VkRenderPass rp, VkFramebuffer fb, const VkRect2D *area) {
    HudAtt a[16]; uint32_t n = 0, w = area ? area->extent.width : 0, h = area ? area->extent.height : 0;
    pthread_mutex_lock(&mu);
    Ent *e = get(&m_rp, (uint64_t)rp);
    if (e) { n = e->n < 16 ? e->n : 16; memcpy(a, e->a, n * sizeof *a); }
    if (!w || !h) { Ent *f = get(&m_fb, (uint64_t)fb); if (f) { w = f->w; h = f->h; } }
    pthread_mutex_unlock(&mu);
    count_pass(w, h, n, a);
}

static void att_dyn(HudAtt *x, const VkRenderingAttachmentInfo *ai, int stencil) {
    memset(x, 0, sizeof *x);
    x->f = VK_FORMAT_R8G8B8A8_UNORM;
    pthread_mutex_lock(&mu);
    Ent *e = get(&m_view, (uint64_t)ai->imageView);
    if (e) x->f = e->f;
    pthread_mutex_unlock(&mu);
    uint8_t L = ai->loadOp == VK_ATTACHMENT_LOAD_OP_LOAD ? 1 : ai->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR ? 2 : 0;
    uint8_t S = ai->storeOp == VK_ATTACHMENT_STORE_OP_STORE;
    if (stencil) { x->sload = L; x->sstore = S; } else { x->load = L; x->store = S; }
    x->samples = 1;
}
void hudrp_rendering(const VkRenderingInfo *ri) {
    HudAtt a[16]; uint32_t n = 0;
    for (uint32_t i = 0; i < ri->colorAttachmentCount && n < 14; i++)
        if (ri->pColorAttachments[i].imageView) att_dyn(&a[n++], &ri->pColorAttachments[i], 0);
    const VkRenderingAttachmentInfo *d = ri->pDepthAttachment, *s = ri->pStencilAttachment;
    if (d && d->imageView) att_dyn(&a[n++], d, 0);
    if (s && s->imageView) {
        if (d && d->imageView == s->imageView) { HudAtt t; att_dyn(&t, s, 1); a[n - 1].sload = t.sload; a[n - 1].sstore = t.sstore; }
        else att_dyn(&a[n++], s, 1);
    }
    count_pass(ri->renderArea.extent.width, ri->renderArea.extent.height, n, a);
}

static int cmp_sig(const void *x, const void *y) {
    unsigned a = ((const unsigned *)x)[1], b = ((const unsigned *)y)[1];
    return a < b ? 1 : a > b ? -1 : 0;
}

void hudrp_second(unsigned frames, long long now_ns, HudRp *o) {
    unsigned fr = frames ? frames : 1;
    o->passes = (double)__sync_lock_test_and_set(&rp_n, 0) / fr;
    o->loads = (double)__sync_lock_test_and_set(&rp_loads, 0) / fr;
    o->stores = (double)__sync_lock_test_and_set(&rp_stores, 0) / fr;
    o->clears = (double)__sync_lock_test_and_set(&rp_clears, 0) / fr;
    o->load_mb = (double)__sync_lock_test_and_set(&rp_load_b, 0) / fr / 1e6;
    o->store_mb = (double)__sync_lock_test_and_set(&rp_store_b, 0) / fr / 1e6;
    o->copies = (double)__sync_lock_test_and_set(&hud_copies, 0) / fr;
    o->barriers = (double)__sync_lock_test_and_set(&hud_barriers, 0) / fr;
    o->merges = (double)__sync_lock_test_and_set(&rpm_merges, 0) / fr;
    o->splits = (double)__sync_lock_test_and_set(&rpm_splits, 0) / fr;
    static unsigned long long fr_acc;
    fr_acc += frames;
    if (!rp_t0) rp_t0 = now_ns;
    if (now_ns - rp_t0 < 10000000000LL || !rp_path[0]) return;
    /* ranking dos últimos ~10 s */
    pthread_mutex_lock(&mu);
    unsigned idx[RP_NSIG][2]; unsigned n = nsig;
    for (unsigned i = 0; i < n; i++) { idx[i][0] = i; idx[i][1] = sig[i].n; }
    qsort(idx, n, sizeof idx[0], cmp_sig);
    FILE *f = fopen(rp_path, "w");
    if (f) {
        fprintf(f, "# vkshim: render passes mais frequentes nos últimos %.0f s (%llu quadros)\n",
                (now_ns - rp_t0) / 1e9, fr_acc);
        fprintf(f, "# por anexo: C=cor Z=profundidade, bits/pixel, ms=multisample; L=carrega da RAM, C=clear, -=não carrega; S=grava na RAM, -=descarta\n");
        fprintf(f, "# por_quadro  configuração\n");
        for (unsigned i = 0; i < n && i < 40; i++)
            fprintf(f, "%10.2f  %s\n", fr_acc ? (double)idx[i][1] / fr_acc : 0, sig[idx[i][0]].s);
        fclose(f);
    }
    nsig = 0; fr_acc = 0; rp_t0 = now_ns;
    pthread_mutex_unlock(&mu);
}

/* ======================================================================
 * Trace de 1 quadro (v6). Disparo: setprop debug.vkshim.trace <n>; cada valor novo captura os
 * comandos gravados entre duas apresentações e escreve vkshim_trace.txt ao lado do CSV.
 * Fora da captura o custo é só testar tr_on.
 * ====================================================================== */
#include <stdarg.h>
#include <sys/system_properties.h>
#include <unistd.h>
#include <sys/syscall.h>

volatile int tr_on;
static int tr_state;                 /* 0 parado, 1 armado, 2 capturando */
static char tr_last[PROP_VALUE_MAX];
static unsigned tr_check;
static pthread_mutex_t tmu = PTHREAD_MUTEX_INITIALIZER;
typedef struct {
    VkCommandBuffer cb; unsigned id; int tid;
    int in_pass, npass; unsigned draws, pipes, bar_in;
    int sc_ok; VkRect2D sc; int32_t bx0, by0, bx1, by1; int bbox_any, bbox_unk;
    uint64_t att[10]; int natt;
    uint64_t patt[10]; int npatt;        /* anexos do pass anterior */
    uint64_t bound[8];                   /* sets gráficos ligados */
    uint64_t rd[48]; int nrd, rd_over;   /* imagens lidas como textura no pass atual */
    char *buf; size_t len, cap;
} CbT;
#define TR_MAXCB 512
static CbT tcb[TR_MAXCB];
static unsigned ntcb;
static char *gbuf; static size_t glen, gcap;     /* submits */
static uint64_t timg[2048]; static unsigned ntimg;

static void ap(char **b, size_t *l, size_t *c, const char *fmt, va_list va) {
    char tmp[512]; int n = vsnprintf(tmp, sizeof tmp, fmt, va);
    if (n < 0) return; if (n >= (int)sizeof tmp) n = sizeof tmp - 1;
    if (*l + n + 1 > *c) { size_t nc = (*c ? *c * 2 : 8192); while (nc < *l + n + 1) nc *= 2; char *x = realloc(*b, nc); if (!x) return; *b = x; *c = nc; }
    memcpy(*b + *l, tmp, n); *l += n; (*b)[*l] = 0;
}
static void cbp(CbT *t, const char *fmt, ...) { va_list va; va_start(va, fmt); ap(&t->buf, &t->len, &t->cap, fmt, va); va_end(va); }
static void gp(const char *fmt, ...) { va_list va; va_start(va, fmt); ap(&gbuf, &glen, &gcap, fmt, va); va_end(va); }

/* chamar com tmu travado */
static CbT *tget(VkCommandBuffer cb, int create) {
    for (unsigned i = 0; i < ntcb; i++) if (tcb[i].cb == cb) return &tcb[i];
    if (!create || ntcb >= TR_MAXCB) return NULL;
    CbT *t = &tcb[ntcb]; memset(t, 0, sizeof *t);
    t->cb = cb; t->id = ++ntcb; t->tid = (int)syscall(SYS_gettid);
    return t;
}
static unsigned img_id(uint64_t img) {
    if (!img) return 0;
    for (unsigned i = 0; i < ntimg; i++) if (timg[i] == img) return i + 1;
    if (ntimg < 2048) { timg[ntimg++] = img; return ntimg; }
    return 0;
}
static const char *fmtn(VkFormat f) {
    switch ((int)f) {
    case VK_FORMAT_R8G8B8A8_UNORM: return "RGBA8"; case VK_FORMAT_B8G8R8A8_UNORM: return "BGRA8"; case VK_FORMAT_R8G8B8A8_SRGB: return "RGBA8s";
    case VK_FORMAT_R8_UNORM: return "R8"; case VK_FORMAT_R8_UINT: return "R8u"; case VK_FORMAT_R16_UNORM: return "R16"; case VK_FORMAT_R32_UINT: return "R32u";
    case VK_FORMAT_R32_SFLOAT: return "R32f"; case VK_FORMAT_R16G16B16A16_SFLOAT: return "RGBA16f"; case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return "A2BGR10";
    case VK_FORMAT_D16_UNORM: return "D16"; case VK_FORMAT_D24_UNORM_S8_UINT: return "D24S8"; case VK_FORMAT_D32_SFLOAT: return "D32f";
    case VK_FORMAT_D32_SFLOAT_S8_UINT: return "D32fS8"; case VK_FORMAT_X8_D24_UNORM_PACK32: return "X8D24";
    }
    static __thread char b[16]; snprintf(b, sizeof b, "fmt%d", (int)f); return b;
}
static const char *layn(VkImageLayout l) {
    switch ((int)l) {
    case 0: return "UNDEF"; case 1: return "GENERAL"; case 2: return "COLOR_ATT"; case 3: return "DS_ATT"; case 4: return "DS_RO";
    case 5: return "SHADER_RO"; case 6: return "XFER_SRC"; case 7: return "XFER_DST"; case 8: return "PREINIT";
    case 1000001002: return "PRESENT"; case 1000241000: return "DEPTH_ATT"; case 1000241001: return "DEPTH_RO";
    case 1000314000: return "RO"; case 1000314001: return "ATT"; case 1000339000: return "FEEDBACK_LOOP";
    }
    static __thread char b[16]; snprintf(b, sizeof b, "L%d", (int)l); return b;
}
/* nome curto de imagem: I<n> WxH fmt (registro na 1a vez em que aparece) */
static void iname(uint64_t img, char *o, size_t n) {
    unsigned id = img_id(img);
    pthread_mutex_lock(&mu); Ent *e = get(&m_img, img);
    if (e) snprintf(o, n, "I%u(%ux%u %s)", id, e->w, e->h, fmtn(e->f)); else snprintf(o, n, "I%u", id);
    pthread_mutex_unlock(&mu);
}
static uint64_t view_img(uint64_t v, VkFormat *f) {
    pthread_mutex_lock(&mu); Ent *e = get(&m_view, v);
    uint64_t r = e ? e->img : 0; if (f) *f = e ? e->f : VK_FORMAT_UNDEFINED;
    pthread_mutex_unlock(&mu); return r;
}

static const char *trace_path(void) {
    static char p[300];
    if (!p[0] && rp_path[0]) { snprintf(p, sizeof p, "%s", rp_path); char *x = strrchr(p, '/'); if (x) snprintf(x, sizeof p - (x - p), "/vkshim_trace.txt"); }
    return p;
}

static void tr_write(void) {
    const char *path = trace_path();
    FILE *f = path[0] ? fopen(path, "w") : NULL;
    if (f) {
        fprintf(f, "# vkshim trace de 1 quadro: %u command buffers gravados; imagens I<n>(LxA formato)\n", ntcb);
        fprintf(f, "# ops de anexo: L=carrega da RAM C=clear -=não carrega / S=grava na RAM -=descarta\n");
        fprintf(f, "# barreira: src/dst = máscaras de estágio (hex); [Ixx layout_antigo->novo acesso src->dst *ANEXO=anexo do pass atual/anterior]\n\n");
        fprintf(f, "== ordem de execução (submits)\n%s\n", gbuf ? gbuf : "(nenhum submit no quadro)\n");
        for (unsigned i = 0; i < ntcb; i++) {
            fprintf(f, "== cb#%u (thread %d)\n%s\n", tcb[i].id, tcb[i].tid, tcb[i].buf ? tcb[i].buf : "");
        }
        fclose(f);
    }
    for (unsigned i = 0; i < ntcb; i++) free(tcb[i].buf);
    free(gbuf); gbuf = NULL; glen = gcap = 0; ntcb = 0; ntimg = 0;
}

void tr_present(void) {
    if (tr_state == 2) {                    /* fim do quadro capturado */
        pthread_mutex_lock(&tmu); tr_on = 0; tr_write(); tr_state = 0; pthread_mutex_unlock(&tmu);
        return;
    }
    if (tr_state == 1) { pthread_mutex_lock(&tmu); ntcb = 0; ntimg = 0; tr_on = 1; tr_state = 2; pthread_mutex_unlock(&tmu); return; }
    if (++tr_check % 30) return;            /* lê a propriedade ~1x por segundo */
    char v[PROP_VALUE_MAX] = "";
    __system_property_get("debug.vkshim.trace", v);
    if (strcmp(v, tr_last)) {
        int first = !tr_last[0] && tr_check <= 30;
        snprintf(tr_last, sizeof tr_last, "%s", v);
        if (v[0] && strcmp(v, "0") && !first) tr_state = 1;   /* valor já existente na abertura não dispara */
    }
}

static int is_att(CbT *t, uint64_t img);
static int is_patt(CbT *t, uint64_t img);
#define TR_BEGIN(cb) if (!tr_on) return; pthread_mutex_lock(&tmu); CbT *t = tget(cb, 1); if (!t) { pthread_mutex_unlock(&tmu); return; }
#define TR_END pthread_mutex_unlock(&tmu)

void tr_bcb(VkCommandBuffer cb) { TR_BEGIN(cb) memset(t->bound, 0, sizeof t->bound); cbp(t, "BEGIN_CB\n"); TR_END; }
void tr_ecb(VkCommandBuffer cb) { TR_BEGIN(cb) cbp(t, "END_CB (%d passes)\n", t->npass); TR_END; }
void tr_submit(VkQueue q, uint32_t n, const VkCommandBuffer *c) {
    if (!tr_on) return;
    pthread_mutex_lock(&tmu);
    gp("SUBMIT fila %p:", (void *)q);
    for (uint32_t i = 0; i < n; i++) { CbT *t = tget(c[i], 0); if (t) gp(" cb#%u", t->id); else gp(" cb?(gravado antes da captura)"); }
    gp("\n");
    pthread_mutex_unlock(&tmu);
}
static void pass_head(CbT *t, uint32_t w, uint32_t h, int32_t x, int32_t y, uint32_t ah, uint32_t aw) {
    (void)aw; (void)ah;
    if (t->natt) { memcpy(t->patt, t->att, sizeof t->att); t->npatt = t->natt; }
    t->in_pass = 1; t->npass++; t->draws = t->pipes = t->bar_in = 0; t->bbox_any = t->bbox_unk = 0; t->natt = 0;
    t->nrd = 0; t->rd_over = 0;
    cbp(t, "BEGIN_PASS #%d área %ux%u@%d,%d:", t->npass, w, h, x, y);
}
static void att_line(CbT *t, uint64_t img, VkFormat f, int L, int S) {
    char nm[64]; iname(img, nm, sizeof nm);
    if (t->natt < 10) t->att[t->natt++] = img;
    cbp(t, " [%s %s %c%c]", nm, fmtn(f), L == 1 ? 'L' : L == 2 ? 'C' : '-', S ? 'S' : '-');
}
void tr_rp_begin(VkCommandBuffer cb, VkRenderPass rp, VkFramebuffer fb, const VkRect2D *a) {
    TR_BEGIN(cb)
    pass_head(t, a->extent.width, a->extent.height, a->offset.x, a->offset.y, 0, 0);
    HudAtt at[10]; uint64_t vw[10]; uint32_t n = 0, nv = 0;
    pthread_mutex_lock(&mu);
    Ent *r = get(&m_rp, (uint64_t)rp), *fe = get(&m_fb, (uint64_t)fb);
    if (r) { n = r->n < 10 ? r->n : 10; memcpy(at, r->a, n * sizeof *at); }
    if (fe) { nv = fe->nv; memcpy(vw, fe->v, nv * sizeof *vw); }
    pthread_mutex_unlock(&mu);
    for (uint32_t i = 0; i < n; i++) {
        uint64_t img = i < nv ? view_img(vw[i], NULL) : 0;
        att_line(t, img, at[i].f, at[i].load ? at[i].load : at[i].sload, at[i].store || at[i].sstore);
    }
    cbp(t, "\n");
    TR_END;
}
void tr_rendering(VkCommandBuffer cb, const VkRenderingInfo *ri) {
    TR_BEGIN(cb)
    pass_head(t, ri->renderArea.extent.width, ri->renderArea.extent.height, ri->renderArea.offset.x, ri->renderArea.offset.y, 0, 0);
    const VkRenderingAttachmentInfo *list[12]; int n = 0;
    for (uint32_t i = 0; i < ri->colorAttachmentCount && n < 10; i++) if (ri->pColorAttachments[i].imageView) list[n++] = &ri->pColorAttachments[i];
    if (ri->pDepthAttachment && ri->pDepthAttachment->imageView) list[n++] = ri->pDepthAttachment;
    if (ri->pStencilAttachment && ri->pStencilAttachment->imageView && (!ri->pDepthAttachment || ri->pStencilAttachment->imageView != ri->pDepthAttachment->imageView)) list[n++] = ri->pStencilAttachment;
    for (int i = 0; i < n; i++) {
        VkFormat f; uint64_t img = view_img((uint64_t)list[i]->imageView, &f);
        att_line(t, img, f, list[i]->loadOp == VK_ATTACHMENT_LOAD_OP_LOAD ? 1 : list[i]->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR ? 2 : 0,
                 list[i]->storeOp == VK_ATTACHMENT_STORE_OP_STORE);
    }
    cbp(t, "\n");
    TR_END;
}
void tr_rp_end(VkCommandBuffer cb) {
    TR_BEGIN(cb)
    if (t->bbox_any) cbp(t, "  %u draws, %u pipelines, região desenhada (scissor) %d,%d-%d,%d%s, %u barreiras dentro\n",
                         t->draws, t->pipes, t->bx0, t->by0, t->bx1, t->by1, t->bbox_unk ? " (+draws sem scissor conhecido)" : "", t->bar_in);
    else cbp(t, "  %u draws, %u pipelines, região desenhada %s, %u barreiras dentro\n", t->draws, t->pipes, t->draws ? "desconhecida (scissor estático)" : "-", t->bar_in);
    if (t->nrd) {
        int own = 0, prev = 0;
        cbp(t, "  lê como textura:");
        for (int i = 0; i < t->nrd; i++) {
            char nm[64]; iname(t->rd[i], nm, sizeof nm);
            int a = is_att(t, t->rd[i]), p = is_patt(t, t->rd[i]);
            own |= a; prev |= p;
            cbp(t, " %s%s%s", nm, a ? "*ANEXO" : "", p ? "*ANT" : "");
        }
        cbp(t, "%s\n", t->rd_over ? " (+mais)" : "");
        if (own) cbp(t, "  !! lê o PRÓPRIO anexo (feedback)\n");
        if (prev) cbp(t, "  lê anexo do pass anterior (*ANT)\n");
    } else if (t->draws) cbp(t, "  lê como textura: nada\n");
    cbp(t, "END_PASS\n");
    t->in_pass = 0;
    TR_END;
}
static void rd_collect(CbT *t);
void tr_draw(VkCommandBuffer cb, uint32_t n) {
    TR_BEGIN(cb)
    t->draws += n;
    if (t->in_pass) rd_collect(t);
    if (!t->in_pass) cbp(t, "DRAW fora de pass?\n");
    else if (t->sc_ok) {
        int32_t x0 = t->sc.offset.x, y0 = t->sc.offset.y, x1 = x0 + (int32_t)t->sc.extent.width, y1 = y0 + (int32_t)t->sc.extent.height;
        if (!t->bbox_any) { t->bx0 = x0; t->by0 = y0; t->bx1 = x1; t->by1 = y1; t->bbox_any = 1; }
        else { if (x0 < t->bx0) t->bx0 = x0; if (y0 < t->by0) t->by0 = y0; if (x1 > t->bx1) t->bx1 = x1; if (y1 > t->by1) t->by1 = y1; }
    } else t->bbox_unk = 1;
    TR_END;
}
void tr_pipe(VkCommandBuffer cb) { TR_BEGIN(cb) t->pipes++; TR_END; }
void tr_scissor(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkRect2D *r) {
    TR_BEGIN(cb) if (first == 0 && n) { t->sc = r[0]; t->sc_ok = 1; } TR_END;
}
static int is_att(CbT *t, uint64_t img) { for (int i = 0; i < t->natt; i++) if (t->att[i] == img) return 1; return 0; }
static int is_patt(CbT *t, uint64_t img) { for (int i = 0; i < t->npatt; i++) if (t->patt[i] == img) return 1; return 0; }
void tr_barrier(VkCommandBuffer cb, uint32_t src, uint32_t dst, uint32_t nm, uint32_t nb, uint32_t ni, const VkImageMemoryBarrier *im) {
    TR_BEGIN(cb)
    if (t->in_pass) t->bar_in++;
    cbp(t, "%sBARRIER src=%x dst=%x mem=%u buf=%u img=%u", t->in_pass ? "  " : "", src, dst, nm, nb, ni);
    for (uint32_t i = 0; i < ni && i < 4; i++) {
        char nmb[64]; iname((uint64_t)im[i].image, nmb, sizeof nmb);
        cbp(t, " [%s %s->%s %x->%x%s]", nmb, layn(im[i].oldLayout), layn(im[i].newLayout), im[i].srcAccessMask, im[i].dstAccessMask, is_att(t, (uint64_t)im[i].image) ? " *ANEXO" : "");
    }
    cbp(t, "\n");
    TR_END;
}
void tr_barrier2(VkCommandBuffer cb, const VkDependencyInfo *di) {
    TR_BEGIN(cb)
    if (t->in_pass) t->bar_in++;
    cbp(t, "%sBARRIER2 mem=%u buf=%u img=%u", t->in_pass ? "  " : "", di->memoryBarrierCount, di->bufferMemoryBarrierCount, di->imageMemoryBarrierCount);
    for (uint32_t i = 0; i < di->memoryBarrierCount && i < 2; i++)
        cbp(t, " {mem %llx->%llx %llx->%llx}", (unsigned long long)di->pMemoryBarriers[i].srcStageMask, (unsigned long long)di->pMemoryBarriers[i].dstStageMask,
            (unsigned long long)di->pMemoryBarriers[i].srcAccessMask, (unsigned long long)di->pMemoryBarriers[i].dstAccessMask);
    for (uint32_t i = 0; i < di->imageMemoryBarrierCount && i < 4; i++) {
        const VkImageMemoryBarrier2 *b = &di->pImageMemoryBarriers[i];
        char nmb[64]; iname((uint64_t)b->image, nmb, sizeof nmb);
        cbp(t, " [%s %s->%s st %llx->%llx ac %llx->%llx%s]", nmb, layn(b->oldLayout), layn(b->newLayout),
            (unsigned long long)b->srcStageMask, (unsigned long long)b->dstStageMask, (unsigned long long)b->srcAccessMask, (unsigned long long)b->dstAccessMask,
            is_att(t, (uint64_t)b->image) ? " *ANEXO" : "");
    }
    cbp(t, "\n");
    TR_END;
}
void tr_copy(VkCommandBuffer cb, const char *kind, uint64_t src, uint64_t dst) {
    TR_BEGIN(cb)
    char a[64] = "-", b[64] = "-";
    if (src) iname(src, a, sizeof a);
    if (dst) iname(dst, b, sizeof b);
    cbp(t, "%s %s -> %s%s%s\n", kind, a, b, is_att(t, src) ? " (origem=anexo)" : "", is_att(t, dst) ? " (destino=anexo)" : "");
    TR_END;
}
void tr_note(VkCommandBuffer cb, const char *what, uint32_t n) { TR_BEGIN(cb) cbp(t, "%s%s %u\n", t->in_pass ? "  " : "", what, n); TR_END; }

/* ======================================================================
 * Conteúdo dos descriptor sets (v6): só as imagens, para o trace dizer o que cada pass lê.
 * Guardado sempre que o HUD está ligado (os sets costumam ser escritos antes da captura).
 * ====================================================================== */
#define DS_NB 16384
#define DS_MAXE 256
typedef struct DSe { uint32_t b, e; uint64_t img; } DSe;
typedef struct DS { uint64_t k; struct DS *nx; uint32_t n, cap; DSe *x; } DS;
static DS *ds_b[DS_NB];
static unsigned ds_count;
static pthread_mutex_t dmu = PTHREAD_MUTEX_INITIALIZER;

static void ds_clear_all(void) {
    for (unsigned i = 0; i < DS_NB; i++) { DS *d = ds_b[i]; while (d) { DS *n = d->nx; free(d->x); free(d); d = n; } ds_b[i] = NULL; }
    ds_count = 0;
}
/* chamar com dmu travado */
static DS *ds_get(uint64_t k, int create) {
    uint64_t x = k ^ (k >> 33); x *= 0xff51afd7ed558ccdULL; x ^= x >> 29;
    unsigned h = (unsigned)x & (DS_NB - 1);
    for (DS *d = ds_b[h]; d; d = d->nx) if (d->k == k) return d;
    if (!create) return NULL;
    if (ds_count >= 8192) ds_clear_all();   /* só importam os sets do quadro atual: limpa e recomeça */
    DS *d = calloc(1, sizeof *d); if (!d) return NULL;
    d->k = k; d->nx = ds_b[h]; ds_b[h] = d; ds_count++;
    return d;
}
static void ds_set(DS *d, uint32_t b, uint32_t e, uint64_t img) {
    for (uint32_t i = 0; i < d->n; i++) if (d->x[i].b == b && d->x[i].e == e) { d->x[i].img = img; return; }
    if (!img || d->n >= DS_MAXE) return;
    if (d->n == d->cap) { uint32_t nc = d->cap ? d->cap * 2 : 8; DSe *x = realloc(d->x, nc * sizeof *x); if (!x) return; d->x = x; d->cap = nc; }
    d->x[d->n].b = b; d->x[d->n].e = e; d->x[d->n].img = img; d->n++;
}
static int ds_is_img(VkDescriptorType t) {
    return t == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || t == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
           t == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE || t == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
}
/* imagens que são anexo de algum framebuffer: fora do modo trace só sets com elas são guardados
 * (perfil do BT3: guardar todos custava ~13% da CPU da thread do motor) */
static uint64_t attimg[512]; static volatile unsigned n_attimg;
static int is_attimg(uint64_t img) { unsigned n = n_attimg; for (unsigned i = 0; i < n; i++) if (attimg[i] == img) return 1; return 0; }
static void att_add(uint64_t img) {
    if (!img || is_attimg(img)) return;
    pthread_mutex_lock(&dmu);
    if (!is_attimg(img) && n_attimg < 512) { attimg[n_attimg] = img; __sync_synchronize(); n_attimg++; }
    pthread_mutex_unlock(&dmu);
}
static int ds_mode = -1;   /* 1 = guarda tudo (texturas lidas no trace): debug.vkshim.tracefull=1 ao abrir o jogo */
static int ds_full(void) {
    if (ds_mode < 0) { char v[PROP_VALUE_MAX] = ""; __system_property_get("debug.vkshim.tracefull", v); ds_mode = v[0] == '1'; }
    return ds_mode;
}
/* cache por thread view -> imagem (sem lock); handle reaproveitado só erra a checagem da junção
 * (desfaz à toa ou deixa de desfazer um caso que já é feedback inválido) */
static __thread struct { uint64_t v, img; } vc[1024];
static uint64_t vimg(VkImageView v);
static uint64_t vimg_fast(VkImageView v) {
    if (!v) return 0;
    uint64_t k = (uint64_t)v; unsigned i = (unsigned)((k >> 4) ^ (k >> 14)) & 1023;
    if (vc[i].v == k) return vc[i].img;
    uint64_t r = vimg(v); vc[i].v = k; vc[i].img = r; return r;
}
static uint64_t vimg(VkImageView v) {
    if (!v) return 0;
    pthread_mutex_lock(&mu); Ent *e = get(&m_view, (uint64_t)v); uint64_t r = e ? e->img : 0; pthread_mutex_unlock(&mu);
    return r;
}
void hudds_write(uint32_t n, const VkWriteDescriptorSet *w, VkDescriptorSet over) {
    if (!hud_on && !merge_on) return;
    for (uint32_t i = 0; i < n; i++) {
        if (!ds_is_img(w[i].descriptorType) || !w[i].pImageInfo) continue;
        uint64_t imgs[64]; uint32_t c = w[i].descriptorCount < 64 ? w[i].descriptorCount : 64;
        int keep = ds_full();
        for (uint32_t j = 0; j < c; j++) { imgs[j] = vimg_fast(w[i].pImageInfo[j].imageView); if (!keep && is_attimg(imgs[j])) keep = 1; }
        if (!keep) continue;      /* sem anexo: nem procura (marca velha só faz desfazer à toa) */
        pthread_mutex_lock(&dmu);
        DS *d = ds_get((uint64_t)(over ? over : w[i].dstSet), 1);
        if (d) for (uint32_t j = 0; j < c; j++) ds_set(d, w[i].dstBinding, w[i].dstArrayElement + j, imgs[j]);
        pthread_mutex_unlock(&dmu);
    }
}
void hudds_copy(uint32_t n, const VkCopyDescriptorSet *c) {
    if ((!hud_on && !merge_on) || !ds_count) return;
    pthread_mutex_lock(&dmu);
    for (uint32_t i = 0; i < n; i++) {
        DS *s = ds_get((uint64_t)c[i].srcSet, 0);
        DS *d = ds_get((uint64_t)c[i].dstSet, s != NULL || ds_full());
        if (!d) continue;
        for (uint32_t j = 0; j < c[i].descriptorCount; j++) {
            uint64_t img = 0;
            if (s) for (uint32_t k = 0; k < s->n; k++) if (s->x[k].b == c[i].srcBinding && s->x[k].e == c[i].srcArrayElement + j) { img = s->x[k].img; break; }
            ds_set(d, c[i].dstBinding, c[i].dstArrayElement + j, img);
        }
    }
    pthread_mutex_unlock(&dmu);
}
void hudds_tmpl(VkDescriptorSet set, uint32_t n, const VkDescriptorUpdateTemplateEntry *e, const void *data) {
    if ((!hud_on && !merge_on) || !data || !e) return;
    for (uint32_t i = 0; i < n; i++) {
        if (!ds_is_img(e[i].descriptorType)) continue;
        uint32_t c = e[i].descriptorCount < 64 ? e[i].descriptorCount : 64;
        uint64_t imgs[64];
        for (uint32_t j = 0; j < c; j++)
            imgs[j] = vimg_fast(((const VkDescriptorImageInfo *)((const char *)data + e[i].offset + (size_t)e[i].stride * j))->imageView);
        int keep = ds_full();
        for (uint32_t j = 0; j < c && !keep; j++) keep = is_attimg(imgs[j]);
        if (!keep) continue;
        pthread_mutex_lock(&dmu);
        DS *d = ds_get((uint64_t)set, 1);
        if (d) for (uint32_t j = 0; j < c; j++) ds_set(d, e[i].dstBinding, e[i].dstArrayElement + j, imgs[j]);
        pthread_mutex_unlock(&dmu);
    }
}
void tr_bind(VkCommandBuffer cb, VkPipelineBindPoint bp, uint32_t first, uint32_t n, const VkDescriptorSet *s) {
    if (bp != VK_PIPELINE_BIND_POINT_GRAPHICS) return;
    TR_BEGIN(cb)
    for (uint32_t i = 0; i < n && first + i < 8; i++) t->bound[first + i] = (uint64_t)s[i];
    TR_END;
}
/* chamar com tmu travado: junta as imagens dos sets ligados ao conjunto lido pelo pass */
static void rd_collect(CbT *t) {
    pthread_mutex_lock(&dmu);
    for (int k = 0; k < 8; k++) {
        if (!t->bound[k]) continue;
        DS *d = ds_get(t->bound[k], 0);
        if (!d) continue;
        for (uint32_t i = 0; i < d->n; i++) {
            uint64_t img = d->x[i].img; int f = 0;
            for (int j = 0; j < t->nrd; j++) if (t->rd[j] == img) { f = 1; break; }
            if (f) continue;
            if (t->nrd < 48) t->rd[t->nrd++] = img; else t->rd_over = 1;
        }
    }
    pthread_mutex_unlock(&dmu);
}

/* a junção passou a valer neste framebuffer: vigia os sets que leem os anexos dele */
void hudds_watch(const uint64_t *imgs, int n) { for (int i = 0; i < n; i++) att_add(imgs[i]); }
uint64_t hudrp_view_image(uint64_t v) { return vimg((VkImageView)v); }
/* o set tem alguma destas imagens? (junção de passes) */
int hudds_has_image(uint64_t set, const uint64_t *imgs, int n) {
    int hit = 0;
    pthread_mutex_lock(&dmu);
    DS *d = ds_get(set, 0);
    if (d) for (uint32_t i = 0; i < d->n && !hit; i++) for (int j = 0; j < n; j++) if (d->x[i].img == imgs[j]) { hit = 1; break; }
    pthread_mutex_unlock(&dmu);
    return hit;
}
