// Junção de render passes (v6, chave merge=1, desligada por padrão).
//
// Em GPU de tiles (Mali) cada render pass com LOAD/STORE carrega os anexos da RAM no começo e grava
// de volta no fim. Jogos recompilados (ex.: PS2) fecham e reabrem o mesmo framebuffer muitas vezes por
// quadro, com só barreiras de "ida e volta" no meio (COLOR_ATT -> SHADER_RO -> COLOR_ATT). Aqui:
//   1. vkCmdEndRenderPass de um pass elegível é ADIADO (o pass real continua aberto);
//   2. barreiras que só mexem nos anexos desse framebuffer são guardadas;
//   3. se o próximo comando é um Begin compatível (mesmo framebuffer, render pass equivalente, tudo LOAD,
//      área contida, barreiras que levam cada anexo ao layout inicial do novo pass sem UNDEFINED),
//      o Begin é engolido: os draws continuam no mesmo pass real;
//   4. qualquer outro comando que não pode rodar dentro de um pass força o End real e reenvia as barreiras;
//   5. se um draw do pass juntado lê como textura um anexo do framebuffer, a junção é desfeita ali:
//      End real, barreiras guardadas, Begin real do pass do app (o estado ligado sobrevive a passes).
// Passes com tudo LOAD+STORE e área >= 80% do framebuffer começam com a área inteira, para que o
// próximo pass (às vezes com área um pouco maior) caiba nele.
#include "hud.h"
#include <android/log.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

int merge_on;
volatile unsigned rpm_merges, rpm_splits;
static int logged_m, logged_s;

/* ---- wrappers das funções reais (shim.c) ---- */
void shim_real_begin(VkCommandBuffer cb, const VkRenderPassBeginInfo *bi, VkSubpassContents c, int v2);
void shim_real_end(VkCommandBuffer cb);
void shim_real_barrier(VkCommandBuffer cb, VkPipelineStageFlags s, VkPipelineStageFlags d, VkDependencyFlags df,
                       uint32_t n, const VkImageMemoryBarrier *ib);
void shim_real_barrier2(VkCommandBuffer cb, const VkDependencyInfo *di);
uint64_t hudrp_view_image(uint64_t view);
int hudds_has_image(uint64_t set, const uint64_t *imgs, int n);
void hudds_watch(const uint64_t *imgs, int n);

/* ---- mapa genérico handle -> ponteiro ---- */
typedef struct ME { uint64_t k; void *v; struct ME *nx; } ME;
typedef struct { ME *b[512]; pthread_mutex_t mu; } MMap;
static unsigned mh(uint64_t k) { k ^= k >> 31; k *= 0x9e3779b97f4a7c15ULL; k ^= k >> 29; return (unsigned)k & 511; }
static void *mget(MMap *m, uint64_t k) {
    void *v = NULL; pthread_mutex_lock(&m->mu);
    for (ME *e = m->b[mh(k)]; e; e = e->nx) if (e->k == k) { v = e->v; break; }
    pthread_mutex_unlock(&m->mu); return v;
}
static void mput(MMap *m, uint64_t k, void *v) {
    ME *n = malloc(sizeof *n); if (!n) { free(v); return; }
    pthread_mutex_lock(&m->mu);
    for (ME **p = &m->b[mh(k)]; *p; p = &(*p)->nx) if ((*p)->k == k) { ME *o = *p; *p = o->nx; free(o->v); free(o); break; }
    n->k = k; n->v = v; n->nx = m->b[mh(k)]; m->b[mh(k)] = n;
    pthread_mutex_unlock(&m->mu);
}
static void mdel(MMap *m, uint64_t k) {
    pthread_mutex_lock(&m->mu);
    for (ME **p = &m->b[mh(k)]; *p; p = &(*p)->nx) if ((*p)->k == k) { ME *o = *p; *p = o->nx; free(o->v); free(o); break; }
    pthread_mutex_unlock(&m->mu);
}

/* ---- render passes e framebuffers ---- */
#define MAXA 8
typedef struct { VkFormat f; VkSampleCountFlagBits s; VkImageLayout il, fl; } RAtt;
typedef struct { uint32_t n; int ok, all_load, all_store; RAtt a[MAXA]; } RInfo;
typedef struct { uint32_t w, h; int n; uint64_t img[MAXA]; } FInfo;
static MMap m_rp = { {0}, PTHREAD_MUTEX_INITIALIZER }, m_fb = { {0}, PTHREAD_MUTEX_INITIALIZER }, m_cb = { {0}, PTHREAD_MUTEX_INITIALIZER };

static int has_depth(VkFormat f) { return f >= VK_FORMAT_D16_UNORM && f <= VK_FORMAT_D32_SFLOAT_S8_UINT && f != VK_FORMAT_S8_UINT; }
static int has_stencil(VkFormat f) { return f >= VK_FORMAT_S8_UINT && f <= VK_FORMAT_D32_SFLOAT_S8_UINT; }

static void rp_common(VkRenderPass rp, uint32_t nsub, uint32_t n, const RAtt *a, const int *ld, const int *st, const int *sld, const int *sst) {
    if (!merge_on || !rp) return;
    RInfo *r = calloc(1, sizeof *r); if (!r) return;
    r->n = n; r->ok = nsub == 1 && n >= 1 && n <= MAXA; r->all_load = r->all_store = 1;
    for (uint32_t i = 0; i < n && i < MAXA; i++) {
        r->a[i] = a[i];
        int col = !has_depth(a[i].f) && !has_stencil(a[i].f), dep = has_depth(a[i].f), stn = has_stencil(a[i].f);
        if ((col || dep) && !ld[i]) r->all_load = 0;
        if ((col || dep) && !st[i]) r->all_store = 0;
        if (stn && !sld[i]) r->all_load = 0;
        if (stn && !sst[i]) r->all_store = 0;
        if (a[i].s != VK_SAMPLE_COUNT_1_BIT) r->ok = 0;            /* resolve/multisample: fora */
    }
    mput(&m_rp, (uint64_t)rp, r);
}
void rpm_rp1(VkRenderPass rp, const VkRenderPassCreateInfo *ci) {
    if (!merge_on) return;
    RAtt a[MAXA]; int ld[MAXA], st[MAXA], sld[MAXA], sst[MAXA];
    uint32_t n = ci->attachmentCount < MAXA ? ci->attachmentCount : MAXA;
    for (uint32_t i = 0; i < n; i++) {
        const VkAttachmentDescription *x = &ci->pAttachments[i];
        a[i] = (RAtt){ x->format, x->samples, x->initialLayout, x->finalLayout };
        ld[i] = x->loadOp == VK_ATTACHMENT_LOAD_OP_LOAD; st[i] = x->storeOp == VK_ATTACHMENT_STORE_OP_STORE;
        sld[i] = x->stencilLoadOp == VK_ATTACHMENT_LOAD_OP_LOAD; sst[i] = x->stencilStoreOp == VK_ATTACHMENT_STORE_OP_STORE;
    }
    int resolve = 0;
    for (uint32_t s = 0; s < ci->subpassCount; s++) if (ci->pSubpasses[s].pResolveAttachments || ci->pSubpasses[s].inputAttachmentCount) resolve = 1;
    rp_common(rp, resolve || ci->attachmentCount > MAXA || ci->pNext ? 0 : ci->subpassCount, n, a, ld, st, sld, sst);
}
void rpm_rp2(VkRenderPass rp, const VkRenderPassCreateInfo2 *ci) {
    if (!merge_on) return;
    RAtt a[MAXA]; int ld[MAXA], st[MAXA], sld[MAXA], sst[MAXA];
    uint32_t n = ci->attachmentCount < MAXA ? ci->attachmentCount : MAXA;
    for (uint32_t i = 0; i < n; i++) {
        const VkAttachmentDescription2 *x = &ci->pAttachments[i];
        a[i] = (RAtt){ x->format, x->samples, x->initialLayout, x->finalLayout };
        ld[i] = x->loadOp == VK_ATTACHMENT_LOAD_OP_LOAD; st[i] = x->storeOp == VK_ATTACHMENT_STORE_OP_STORE;
        sld[i] = x->stencilLoadOp == VK_ATTACHMENT_LOAD_OP_LOAD; sst[i] = x->stencilStoreOp == VK_ATTACHMENT_STORE_OP_STORE;
        if (x->pNext) sld[i] = 0;                                   /* layouts de stencil separados: fora */
    }
    int resolve = 0;
    for (uint32_t s = 0; s < ci->subpassCount; s++) if (ci->pSubpasses[s].pResolveAttachments || ci->pSubpasses[s].inputAttachmentCount || ci->pSubpasses[s].viewMask || ci->pSubpasses[s].pNext) resolve = 1;
    rp_common(rp, resolve || ci->attachmentCount > MAXA || ci->pNext ? 0 : ci->subpassCount, n, a, ld, st, sld, sst);
}
void rpm_rp_destroy(VkRenderPass rp) { if (merge_on && rp) mdel(&m_rp, (uint64_t)rp); }
void rpm_fb(VkFramebuffer fb, const VkFramebufferCreateInfo *ci) {
    if (!merge_on || !fb || (ci->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT) || ci->attachmentCount > MAXA || ci->layers != 1) return;
    FInfo *f = calloc(1, sizeof *f); if (!f) return;
    f->w = ci->width; f->h = ci->height; f->n = (int)ci->attachmentCount;
    for (int i = 0; i < f->n; i++) { f->img[i] = hudrp_view_image((uint64_t)ci->pAttachments[i]); if (!f->img[i]) { free(f); return; } }
    mput(&m_fb, (uint64_t)fb, f);
}
void rpm_fb_destroy(VkFramebuffer fb) { if (merge_on && fb) mdel(&m_fb, (uint64_t)fb); }

/* ---- estado por command buffer ---- */
typedef struct {
    int v2; VkPipelineStageFlags s, d; VkDependencyFlags df; uint32_t n;
    VkDependencyFlags df2;
    union { VkImageMemoryBarrier ib[MAXA * 2]; VkImageMemoryBarrier2 ib2[MAXA * 2]; };
} Bar;
#define MAXB 16
typedef struct {
    int state;                  /* 0 fora de pass, 1 pass real aberto, 2 End adiado (pass real ainda aberto) */
    int elig;                   /* o pass real pode ser continuado */
    VkSubpassContents contents;
    VkRenderPass rp; VkFramebuffer fb; VkRect2D area;    /* pass real */
    FInfo fi; RInfo ri;
    int merged;                 /* os draws atuais são de um pass do app juntado */
    VkRenderPassBeginInfo bB; int bB_v2; VkSubpassContents cB; RInfo riB;
    Bar pend[MAXB]; int npend;  /* barreiras desde o End adiado */
    Bar split[MAXB]; int nsplit;/* barreiras engolidas na última junção (para desfazer) */
    uint64_t bound[8];
} MCb;

static volatile unsigned cb_gen;                 /* muda a cada command buffer liberado */
static __thread struct { VkCommandBuffer cb; MCb *s; unsigned gen; } tc;
static MCb *cbst(VkCommandBuffer cb, int create) {
    if (tc.cb == cb && tc.gen == cb_gen && tc.s) return tc.s;
    MCb *s = mget(&m_cb, (uint64_t)cb);
    if (!s && create) { s = calloc(1, sizeof *s); if (s) { mput(&m_cb, (uint64_t)cb, s); s = mget(&m_cb, (uint64_t)cb); } }
    if (s) { tc.cb = cb; tc.s = s; tc.gen = cb_gen; }
    return s;
}
void rpm_cb_free(VkCommandBuffer cb) { if (merge_on) { __sync_fetch_and_add(&cb_gen, 1); mdel(&m_cb, (uint64_t)cb); } }

static void replay(VkCommandBuffer cb, Bar *b, int n) {
    for (int i = 0; i < n; i++) {
        if (!b[i].v2) shim_real_barrier(cb, b[i].s, b[i].d, b[i].df, b[i].n, b[i].ib);
        else {
            VkDependencyInfo di = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO, NULL, b[i].df2, 0, NULL, 0, NULL, b[i].n, b[i].ib2 };
            shim_real_barrier2(cb, &di);
        }
    }
}
/* fecha de verdade o pass adiado e reenvia as barreiras guardadas */
static void flush(VkCommandBuffer cb, MCb *s) {
    if (s->state != 2) return;
    shim_real_end(cb);
    replay(cb, s->pend, s->npend);
    s->npend = 0; s->nsplit = 0; s->merged = 0; s->state = 0;
}
void rpm_flush(VkCommandBuffer cb) {
    MCb *s = cbst(cb, 0);
    if (s && s->state == 2) flush(cb, s);
}

void rpm_cb_begin(VkCommandBuffer cb) {
    MCb *s = cbst(cb, 0);
    if (s) memset(s, 0, sizeof *s);
}
void rpm_cb_end(VkCommandBuffer cb) { rpm_flush(cb); }

static int fb_has(const FInfo *f, uint64_t img) { for (int i = 0; i < f->n; i++) if (f->img[i] == img) return i; return -1; }

static void real_begin_tracked(VkCommandBuffer cb, MCb *s, const VkRenderPassBeginInfo *bi, VkSubpassContents c, int v2) {
    RInfo *r = mget(&m_rp, (uint64_t)bi->renderPass);
    FInfo *f = mget(&m_fb, (uint64_t)bi->framebuffer);
    s->state = 1; s->merged = 0; s->npend = s->nsplit = 0;
    s->rp = bi->renderPass; s->fb = bi->framebuffer; s->area = bi->renderArea; s->contents = c;
    s->elig = r && f && r->ok && r->all_store && (int)r->n == f->n && !bi->pNext && c == VK_SUBPASS_CONTENTS_INLINE;
    if (s->elig) { s->ri = *r; s->fi = *f; }
    VkRenderPassBeginInfo b2 = *bi;
    /* área quase cheia com tudo LOAD+STORE: abre com o framebuffer inteiro (o conteúdo de fora é
     * carregado e gravado igual), para o próximo pass caber */
    if (s->elig && r->all_load) {
        unsigned long long a = (unsigned long long)bi->renderArea.extent.width * bi->renderArea.extent.height;
        unsigned long long t = (unsigned long long)f->w * f->h;
        if (a < t && a * 5 >= t * 4) { b2.renderArea.offset.x = b2.renderArea.offset.y = 0; b2.renderArea.extent.width = f->w; b2.renderArea.extent.height = f->h; s->area = b2.renderArea; }
    }
    shim_real_begin(cb, &b2, c, v2);
}

static int rect_in(const VkRect2D *a, const VkRect2D *o) {
    return a->offset.x >= o->offset.x && a->offset.y >= o->offset.y &&
           (int64_t)a->offset.x + a->extent.width <= (int64_t)o->offset.x + o->extent.width &&
           (int64_t)a->offset.y + a->extent.height <= (int64_t)o->offset.y + o->extent.height;
}

/* as barreiras guardadas levam cada anexo do layout final do pass real até o inicial do novo pass? */
static int chain_ok(MCb *s, const RInfo *rb) {
    VkImageLayout cur[MAXA];
    for (int i = 0; i < s->fi.n; i++) cur[i] = s->ri.a[i].fl;
    for (int k = 0; k < s->npend; k++) {
        Bar *b = &s->pend[k];
        for (uint32_t j = 0; j < b->n; j++) {
            uint64_t img = b->v2 ? (uint64_t)b->ib2[j].image : (uint64_t)b->ib[j].image;
            VkImageLayout ol = b->v2 ? b->ib2[j].oldLayout : b->ib[j].oldLayout, nl = b->v2 ? b->ib2[j].newLayout : b->ib[j].newLayout;
            int i = fb_has(&s->fi, img);
            if (i < 0 || ol == VK_IMAGE_LAYOUT_UNDEFINED || ol != cur[i]) return 0;
            cur[i] = nl;
        }
    }
    for (int i = 0; i < s->fi.n; i++) if (cur[i] != rb->a[i].il) return 0;
    return 1;
}

void rpm_begin(VkCommandBuffer cb, const VkRenderPassBeginInfo *bi, VkSubpassContents c, int v2) {
    MCb *s = cbst(cb, 1);
    if (!s) { shim_real_begin(cb, bi, c, v2); return; }
    if (s->state == 2 && s->elig && bi->framebuffer == s->fb && !bi->pNext && c == VK_SUBPASS_CONTENTS_INLINE &&
        rect_in(&bi->renderArea, &s->area)) {
        RInfo *rb = mget(&m_rp, (uint64_t)bi->renderPass);
        int ok = rb && rb->ok && rb->all_load && rb->n == s->ri.n;
        for (uint32_t i = 0; ok && i < rb->n; i++)
            if (rb->a[i].f != s->ri.a[i].f || rb->a[i].s != s->ri.a[i].s || rb->a[i].fl != s->ri.a[i].fl) ok = 0;
        if (ok && chain_ok(s, rb)) {
            /* junta: o pass real continua; guarda o necessário para desfazer */
            memcpy(s->split, s->pend, s->npend * sizeof *s->pend); s->nsplit = s->npend; s->npend = 0;
            s->bB = *bi; s->bB.pClearValues = NULL; s->bB.clearValueCount = 0; s->bB_v2 = v2; s->cB = c; s->riB = *rb;
            s->merged = 1; s->state = 1;
            hudds_watch(s->fi.img, s->fi.n);
            if (__sync_fetch_and_add(&rpm_merges, 1) < 2 && !logged_m++) __android_log_print(ANDROID_LOG_INFO, "vkshim", "merge: passes juntados (área %ux%u)", bi->renderArea.extent.width, bi->renderArea.extent.height);
            return;
        }
    }
    flush(cb, s);
    real_begin_tracked(cb, s, bi, c, v2);
}

void rpm_end(VkCommandBuffer cb) {
    MCb *s = cbst(cb, 0);
    if (s && s->state == 1 && s->elig) { s->state = 2; s->npend = 0; return; }
    if (s) { s->state = 0; s->merged = 0; }
    shim_real_end(cb);
}

/* 1 = guardada (não chamar a real) */
static int bar_ok(MCb *s, uint64_t img, uint32_t sq, uint32_t dq) {
    return fb_has(&s->fi, img) >= 0 && (sq == dq || sq == VK_QUEUE_FAMILY_IGNORED || dq == VK_QUEUE_FAMILY_IGNORED);
}
int rpm_barrier(VkCommandBuffer cb, VkPipelineStageFlags sm, VkPipelineStageFlags dm, VkDependencyFlags df,
                uint32_t nm, uint32_t nb, uint32_t ni, const VkImageMemoryBarrier *ib) {
    MCb *s = cbst(cb, 0);
    if (!s || s->state != 2) return 0;
    int ok = !nm && !nb && ni && ni <= MAXA * 2 && s->npend < MAXB;
    for (uint32_t i = 0; ok && i < ni; i++) ok = !ib[i].pNext && bar_ok(s, (uint64_t)ib[i].image, ib[i].srcQueueFamilyIndex, ib[i].dstQueueFamilyIndex);
    if (!ok) { flush(cb, s); return 0; }
    Bar *b = &s->pend[s->npend++];
    b->v2 = 0; b->s = sm; b->d = dm; b->df = df; b->n = ni; memcpy(b->ib, ib, ni * sizeof *ib);
    return 1;
}
int rpm_barrier2(VkCommandBuffer cb, const VkDependencyInfo *di) {
    MCb *s = cbst(cb, 0);
    if (!s || s->state != 2) return 0;
    uint32_t ni = di->imageMemoryBarrierCount;
    int ok = !di->pNext && !di->memoryBarrierCount && !di->bufferMemoryBarrierCount && ni && ni <= MAXA * 2 && s->npend < MAXB;
    for (uint32_t i = 0; ok && i < ni; i++) {
        const VkImageMemoryBarrier2 *x = &di->pImageMemoryBarriers[i];
        ok = !x->pNext && bar_ok(s, (uint64_t)x->image, x->srcQueueFamilyIndex, x->dstQueueFamilyIndex);
    }
    if (!ok) { flush(cb, s); return 0; }
    Bar *b = &s->pend[s->npend++];
    b->v2 = 1; b->df2 = di->dependencyFlags; b->n = ni; memcpy(b->ib2, di->pImageMemoryBarriers, ni * sizeof *b->ib2);
    return 1;
}

void rpm_bind(VkCommandBuffer cb, VkPipelineBindPoint bp, uint32_t first, uint32_t n, const VkDescriptorSet *sets) {
    if (bp != VK_PIPELINE_BIND_POINT_GRAPHICS) return;
    MCb *s = cbst(cb, 1);
    if (!s) return;
    for (uint32_t i = 0; i < n && first + i < 8; i++) s->bound[first + i] = (uint64_t)sets[i];
}

/* antes de cada draw: no pass juntado, se algum set ligado tem um anexo como textura, desfaz */
void rpm_draw(VkCommandBuffer cb) {
    MCb *s = cbst(cb, 0);
    if (!s || !s->merged || s->state != 1) return;
    int hit = 0;
    for (int k = 0; k < 8 && !hit; k++) if (s->bound[k]) hit = hudds_has_image(s->bound[k], s->fi.img, s->fi.n);
    if (!hit) return;
    shim_real_end(cb);
    replay(cb, s->split, s->nsplit);
    VkRenderPassBeginInfo b = s->bB;
    if (__sync_fetch_and_add(&rpm_splits, 1) < 2 && !logged_s++) __android_log_print(ANDROID_LOG_INFO, "vkshim", "merge: junção desfeita (draw lê anexo como textura)");
    real_begin_tracked(cb, s, &b, s->cB, s->bB_v2);
}
