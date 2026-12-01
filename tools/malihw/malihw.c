/* malihw: lê os contadores de hardware da Mali-G76 (kbase hwcnt reader) e mostra onde está o
 * gargalo da GPU, uma linha por intervalo. Rodar como root, com o jogo aberto.
 * Fórmulas: libGPUCounters (Arm, MIT), via mesa src/panfrost/perf/database.
 * Uso: malihw [intervalo_ms=1000] [segundos=0 (infinito)] [arquivo.csv] */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

struct vc { uint16_t major, minor; };
struct sf { uint32_t flags; };
struct rs { uint32_t buffer_count, fe_bm, shader_bm, tiler_bm, mmu_l2_bm; };
struct md { uint64_t timestamp; uint32_t event_id, buffer_idx; };
#define KT 0x80
#define IOC_VC _IOWR(KT, 0, struct vc)
#define IOC_SF _IOW(KT, 1, struct sf)
#define IOC_RS _IOW(KT, 8, struct rs)
#define RT 0xBE
#define R_HWVER _IOR(RT, 0x00, uint32_t)
#define R_BUFSZ _IOR(RT, 0x01, uint32_t)
#define R_DUMP _IOW(RT, 0x10, uint32_t)
#define R_CLEAR _IOW(RT, 0x11, uint32_t)
#define R_GETBUF _IOC(_IOC_READ, RT, 0x20, sizeof(struct md))
#define R_PUTBUF _IOC(_IOC_WRITE, RT, 0x21, sizeof(struct md))

/* índices G76 (Mali-G76.xml) */
enum { GPU_ACTIVE = 6, JS0_ACTIVE = 10, JS0_TASKS = 9, JS1_ACTIVE = 18 };
enum { TILER_ACTIVE = 4, PRIM_VISIBLE = 11, PRIM_CULLED = 12, PRIM_CLIPPED = 13, PRIM_SAT_CULLED = 14 };
enum { FRAG_ACTIVE = 4, FRAG_WARPS = 9, FRAG_QUADS_RAST = 11, FRAG_QUADS_EZS_KILL = 14, COMPUTE_ACTIVE = 22,
       EXEC_CORE_ACTIVE = 26, EXEC_INSTR_COUNT = 28, EXEC_INSTR_DIVERGED = 29, EXEC_INSTR_STARVING = 30,
       TEX_MSGI_NUM_QUADS = 35, TEX_DFCH_NUM_PASSES = 36, TEX_DFCH_NUM_PASSES_MIP_MAP = 38, TEX_TIDX_NUM_SPLIT_MIP_MAP = 39,
       TEX_TFCH_NUM_LINES_FETCHED = 40, TEX_TFCH_NUM_LINES_FETCHED_BC = 41, TEX_TFCH_NUM_OPERATIONS = 42,
       TEX_FILT_NUM_OPERATIONS = 43, LS_MEM_READ_FULL = 44, LS_MEM_READ_SHORT = 45, LS_MEM_WRITE_FULL = 46,
       LS_MEM_WRITE_SHORT = 47, LS_MEM_ATOMIC = 48, VARY_SLOT_32 = 50, VARY_SLOT_16 = 51 };
enum { L2_READ_LOOKUP = 26, L2_EXT_READ = 29, L2_EXT_READ_BEATS = 32, L2_EXT_AR_STALL = 33,
       L2_EXT_WRITE_BEATS = 47, L2_EXT_W_STALL = 48 };
#define BEAT 16 /* bytes por beat do barramento externo (AXI 128 bits) */

static volatile int parar;
static void sig(int s) { (void)s; parar = 1; }
static double agora(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static long ler_int(const char *p) { FILE *f = fopen(p, "r"); long v = -1; if (f) { if (fscanf(f, "%ld", &v) != 1) v = -1; fclose(f); } return v; }
static long freq_khz(void) { /* GED: "<opp> <kHz>" */
    FILE *f = fopen("/sys/kernel/ged/hal/current_freqency", "r"); int i; long k = -1;
    if (f) { if (fscanf(f, "%d %ld", &i, &k) != 2) k = -1; fclose(f); }
    return k;
}
static long temp_gpu(void) {
    for (int i = 0; i < 64; i++) {
        char p[96], t[64]; snprintf(p, sizeof p, "/sys/class/thermal/thermal_zone%d/type", i);
        FILE *f = fopen(p, "r"); if (!f) continue;
        int ok = fgets(t, sizeof t, f) && (strstr(t, "mfg") || strstr(t, "gpu") || !strcmp(t, "mtktscpu\n")); fclose(f);
        if (ok) { snprintf(p, sizeof p, "/sys/class/thermal/thermal_zone%d/temp", i); return ler_int(p); }
    }
    return -1;
}

int main(int c, char **v) {
    int ms = c > 1 ? atoi(v[1]) : 1000; double dur = c > 2 ? atof(v[2]) : 0; const char *csv = c > 3 ? v[3] : NULL;
    if (ms < 50) ms = 50;
    int fd = open("/dev/mali0", O_RDWR | O_CLOEXEC); if (fd < 0) { perror("/dev/mali0"); return 1; }
    struct vc ver = { 11, 0 }; if (ioctl(fd, IOC_VC, &ver)) { perror("version_check"); return 1; }
    struct sf f = { 0 }; if (ioctl(fd, IOC_SF, &f)) { perror("set_flags"); return 1; }
    struct rs s = { 4, ~0u, ~0u, ~0u, ~0u };
    int rd = ioctl(fd, IOC_RS, &s); if (rd < 0) { perror("hwcnt_reader_setup"); return 1; }
    uint32_t hwver = 0, sz = 0; ioctl(rd, R_HWVER, &hwver); ioctl(rd, R_BUFSZ, &sz);
    int nb = sz / 256;
    uint8_t *map = mmap(NULL, (size_t)sz * s.buffer_count, PROT_READ, MAP_PRIVATE, rd, 0);
    if (map == MAP_FAILED) { perror("mmap"); return 1; }
    /* FE, tiler, memsys x nL2, shader x ncores. MC4 = 4 cores. */
    int ncores = 4, nl2 = nb - 2 - ncores; if (nl2 < 1) { nl2 = 1; ncores = nb - 3; }
    fprintf(stderr, "malihw: hwcnt v%u, %u bytes = %d blocos (1 FE, 1 tiler, %d L2, %d núcleos)\n", hwver, sz, nb, nl2, ncores);
    FILE *out = csv ? fopen(csv, "w") : NULL;
    if (out) fprintf(out, "t,mhz,temp,gpu_ativo,nucleo,frag,comp,alu,tex,ls,vary,rd_mbs,wr_mbs,rd_stall,tiler,prims_vis,prims_cull,overdraw,ezs_kill,tex_cpi,tex_mip,tex_tri,tex_bc,diverg,gargalo\n");
    signal(SIGINT, sig); signal(SIGTERM, sig);
    ioctl(rd, R_CLEAR, 0);
    double t0 = agora(), tp = t0;
    printf("  t   MHz  °C  GPU%% núc%% frag comp | ALU%% TEX%% LS%% VAR%% | lê MB/s escr MB/s stall%% | tiler%% prim/s  cull%% overdraw | gargalo\n");
    while (!parar) {
        /* integra a frequência a cada 50 ms: GPU% = ciclos ativos / ciclos possíveis no intervalo */
        double ciclos = 0, ta = agora(), soma_khz = 0; int na = 0;
        for (int passo = 0; passo < ms / 50 && !parar; passo++) {
            long k = freq_khz(); usleep(50000);
            double tb = agora(); if (k > 0) { ciclos += k * 1e3 * (tb - ta); soma_khz += k; na++; } ta = tb;
        }
        if (ioctl(rd, R_DUMP, 0)) { perror("dump"); break; }
        struct md m; if (ioctl(rd, R_GETBUF, &m)) { perror("get_buffer"); break; }
        const uint32_t *b = (const uint32_t *)(map + (size_t)m.buffer_idx * sz);
        double tn = agora(), dt = tn - tp; tp = tn;
        const uint32_t *fe = b, *ti = b + 64;
        double L[64] = { 0 }, S[64] = { 0 };
        for (int i = 0; i < nl2; i++) for (int k = 0; k < 64; k++) L[k] += b[64 * (2 + i) + k];
        for (int i = 0; i < ncores; i++) for (int k = 0; k < 64; k++) S[k] += b[64 * (2 + nl2 + i) + k];
        ioctl(rd, R_PUTBUF, &m);
        double gact = fe[GPU_ACTIVE]; long khz = na ? (long)(soma_khz / na) : -1;
        double gpu = ciclos > 0 ? 100 * gact / ciclos : 0; if (gpu > 100) gpu = 100;
        double core = S[EXEC_CORE_ACTIVE] > 0 ? S[EXEC_CORE_ACTIVE] : 1;
        double nucleo = gact ? 100 * S[EXEC_CORE_ACTIVE] / ncores / gact : 0;
        double frag = gact ? 100 * S[FRAG_ACTIVE] / ncores / gact : 0, comp = gact ? 100 * S[COMPUTE_ACTIVE] / ncores / gact : 0;
        double alu = 100 * S[EXEC_INSTR_COUNT] / core;
        double texf = 100 * S[TEX_FILT_NUM_OPERATIONS] / core, texc = 100 * S[TEX_TFCH_NUM_OPERATIONS] / core;
        double tex = texf > texc ? texf : texc; /* filtragem ou cache de textura, o que estiver mais cheio */
        double ls = 100 * (S[LS_MEM_READ_FULL] + S[LS_MEM_READ_SHORT] + S[LS_MEM_WRITE_FULL] + S[LS_MEM_WRITE_SHORT] + S[LS_MEM_ATOMIC]) / core;
        double var = 100 * (S[VARY_SLOT_32] + S[VARY_SLOT_16]) / core;
        double rdm = L[L2_EXT_READ_BEATS] * BEAT / dt / 1e6, wrm = L[L2_EXT_WRITE_BEATS] * BEAT / dt / 1e6;
        double stall = gact ? 100 * L[L2_EXT_AR_STALL] / nl2 / gact : 0;
        double tiler = gact ? 100 * ti[TILER_ACTIVE] / gact : 0;
        double pvis = ti[PRIM_VISIBLE], pcul = (double)ti[PRIM_CULLED] + ti[PRIM_CLIPPED] + ti[PRIM_SAT_CULLED];
        double pix = (double)fe[JS0_TASKS] * 32 * 32;
        double over = pix ? S[FRAG_WARPS] * 8 / pix : 0;
        double ezs = S[FRAG_QUADS_RAST] ? 100 * S[FRAG_QUADS_EZS_KILL] / S[FRAG_QUADS_RAST] : 0;
        double texs = S[TEX_MSGI_NUM_QUADS] * 4;
        double cpi = texs ? S[TEX_FILT_NUM_OPERATIONS] / texs : 0;
        double mip = S[TEX_DFCH_NUM_PASSES] ? 100 * S[TEX_DFCH_NUM_PASSES_MIP_MAP] / S[TEX_DFCH_NUM_PASSES] : 0;
        double tri = S[TEX_MSGI_NUM_QUADS] ? 100 * S[TEX_TIDX_NUM_SPLIT_MIP_MAP] / S[TEX_MSGI_NUM_QUADS] : 0;
        double bc = S[TEX_TFCH_NUM_LINES_FETCHED] ? 100 * S[TEX_TFCH_NUM_LINES_FETCHED_BC] / S[TEX_TFCH_NUM_LINES_FETCHED] : 0;
        double div = S[EXEC_INSTR_COUNT] ? 100 * S[EXEC_INSTR_DIVERGED] / S[EXEC_INSTR_COUNT] : 0;
        /* gargalo: unidade mais cheia; abaixo de 50% com núcleos ocupados = espera por memória/latência */
        const char *g = "-"; static char gb[64];
        double mx = alu; const char *u = "ALU (aritmética)";
        if (tex > mx) { mx = tex; u = "textura"; }
        if (ls > mx) { mx = ls; u = "load/store"; }
        if (var > mx) { mx = var; u = "varyings"; }
        if (gpu < 70) g = "GPU folgada (CPU/sincronia)";
        else if (stall > 20) g = "memória (barramento)";
        else if (tiler > 80 && frag < 50) g = "geometria (tiler)";
        else if (mx >= 50) g = u;
        else if (nucleo >= 80) { snprintf(gb, sizeof gb, "%s + latência de memória", u); g = gb; }
        else if (gpu >= 70) g = "GPU ocupada fora dos shaders (passes/memória)";
        else g = "ocupação baixa (pouco trabalho por quadro)";
        long tc = temp_gpu(); double tt = tn - t0;
        printf("%4.0f %4ld %3ld %4.0f %4.0f %4.0f %4.0f | %4.0f %4.0f %4.0f %4.0f | %7.0f %8.0f %6.1f | %5.0f %7.0f %5.1f %6.2f | %s\n",
               tt, khz / 1000, tc / 1000, gpu, nucleo, frag, comp, alu, tex, ls, var, rdm, wrm, stall, tiler, (pvis + pcul) / dt,
               (pvis + pcul) ? 100 * pcul / (pvis + pcul) : 0, over, g);
        fflush(stdout);
        if (out) { fprintf(out, "%.1f,%ld,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.0f,%.0f,%.1f,%.1f,%.0f,%.0f,%.2f,%.1f,%.2f,%.1f,%.1f,%.1f,%.1f,%s\n",
                           tt, khz / 1000, tc / 1000.0, gpu, nucleo, frag, comp, alu, tex, ls, var, rdm, wrm, stall, tiler, pvis / dt, pcul / dt,
                           over, ezs, cpi, mip, tri, bc, div, g); fflush(out); }
        if (dur > 0 && tt >= dur) break;
    }
    if (out) fclose(out);
    return 0;
}
