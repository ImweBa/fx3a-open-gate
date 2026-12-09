/* Standalone Sony ILME-FX3 (Ver. 7.02) permanent Open-Gate + 3:2 Playback daemon (/usr/bin/opengated)
 * FX3A 2.02 build. Launched in the background from /usr/bin/startBTCore.sh (guarded line
 * `[ -x /setting/opengated ] && ...`) on every cold boot & hibernation wake. The SAFETY.md
 * anti-brick gate (Rules A-E) in og_safety.{c,h} runs before any apply.
 * Zero Sony ELF binaries modified on flash (/usr/lib/libIMDB.so stays 100% factory stock).
 *
 * Capabilities:
 *   - Full 3:2 Open Gate recording + hardware-verified avdec32_fx3_v1 3:2 playback (598 sites, 38 guards)
 *   - Safe Movie-mode gate (*sysmode == 3) read directly from im.elf (/proc/<im_pid>/mem)
 *   - Hardware C1 (0x000000a7) 1.5s Photo-mode hold toggle read from im.elf's live InfraInput table
 *   - Red Tally / REC LED blink feedback (0x6a, 0x83, 0x67, 0xd2) via kernel osal_uipc (0x807e002f)
 *   - SD-card / /setting overrides: OPENGATE.OFF > OPENGATE.PB > OPENGATE.ON
 *   - Persistent mode state in /setting/open_gate.dat
 *   - --self-check mode: read-only live verification of all 7 hardware subsystems before hooking fserr.sh
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <dirent.h>
#include <dlfcn.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/ioctl.h>

#include "../emu/build/fx3_sites.h"
#include "fx3_l5_records.h"
#include "og_safety.h"

enum {
    OG_OK                  = 0,
    OG_ERR_BAD_MODE        = -1,
    OG_ERR_IN_MOVIE        = -2,
    OG_ERR_DLSYM           = -3,
    OG_ERR_MAPS            = -4,
    OG_ERR_DMM_ALLOC       = -5,
    OG_ERR_OPEN            = -6,
    OG_ERR_MMAP            = -7,
    OG_ERR_FOREIGN         = -8,
    OG_ERR_IO              = -9,
    OG_ERR_ROLLBACK_FAILED = -10,
    OG_ERR_PERSIST         = -11,
    OG_ERR_ICACHE          = -12,
    OG_ERR_NO_IM           = -13,
};

enum {
    OG_MODE_OFF           = 0,   /* Normal (stock 16:9): no groups                         */
    OG_MODE_OPEN_GATE     = 1,   /* Open Gate 3:2 recording + 3:2 playback   {REC,PB}       */
    OG_MODE_OPEN_GATE_NR  = 2,   /* Open Gate + NR off (temporal+spatial)    {REC,PB,NR}    */
    OG_MODE_NR_OFF        = 3,   /* NR off only, normal 16:9                 {NR}           */
    OG_MODE_COUNT         = 4,
};

/* Verified Sony FX3 Ver. 7.02 addresses */
#define FX3_APPFW_SYSMODE_OFF     0x08226d90ULL  /* appFw.so native_mode() -> adrp 0x821c000 + 0x538 + 0xa858 */
#define FX3_LIBOBJ_INFRA_PTR_OFF  0x002cde48ULL  /* libObj.so InfraInput::GetInstance() -> adrp 0x2cd000 + 0xe48 */
#define FX3_LIBOBJ_GRM_PTR_OFF    0x002ce528ULL  /* libObj.so GRM screen manager singleton */
#define FX3_OSD_W                 640u
#define FX3_OSD_H                 480u
#define FX3_OSD_PIXELS            (FX3_OSD_W * FX3_OSD_H)
#define FX3_OSD_BYTES             (FX3_OSD_PIXELS * 2u)
#define FX3_SYSMODE_MOVIE         3u
#define FX3_KEY_CUSTOM1           0x00000066u    /* Hardware-captured FX3 physical C1 button (0->1 on live press!) */
#define FX3_AVCAM_PHYS_BASE       0x401000000ULL
#define FX3_AVCAM_KVA             0xffffffc001000000ULL
#define FX3_AVCAM_SENTINEL_OFF    0x00bf8e70ULL  /* 0x08701000 = stock 16:9, 0x10e01e0a = patched 3:2 */
#define FX3_AVCAM_SENTINEL_STOCK  0x08701000u
#define FX3_VIPT_ALIGN            0x200000ULL
#define FX3_PAGE_SIZE             4096ULL
#define FX3_DMM_BUF_SIZE          0x1000u
#define FX3_DMA_LINE              64u

#define OG_POLL_US                100000u        /* 100 ms poll interval */
#define OG_C1_HOLD_TICKS          15u            /* V8: 1.5 s continuous hold to toggle (debounced) */
#define OG_PERSIST_MAGIC          0x3346474fu    /* 'OGF3' */
#define OG_PERSIST_SCHEMA         2u
#define OG_PERSIST_PATH           "/setting/open_gate.dat"
#define OG_PERSIST_TMP            "/setting/open_gate.dat.tmp"
#define OG_DSQ_MAGIC              0x3144474fu    /* 'OGD1' */
#define OG_DSQ_PATH               "/setting/open_gate_dsq.dat"
#define OG_DSQ_TMP                "/setting/open_gate_dsq.dat.tmp"
#define OG_DSQ_COUNT              7u
#define OG_LOCK_PATH              "/tmp_wbshd/opengated.lock"
#define OG_STATUS_PATH            "/tmp_wbshd/opengated_status.txt"
#define OG_BOOT_PATH              "/setting/opengated_boot.txt"     /* DIAG: boot-progress trace on flash (persists through the USB service-mode switch, unlike /tmp_wbshd) */
#define OG_SELFCHECK_PATH         "/tmp_wbshd/opengated_selfcheck.txt"
#define OG_COMPAT_PATH            "/tmp_wbshd/opengated_compat.txt"

typedef int (*osal_valloc_fn)(uint32_t qid, void **out_msg, uint32_t size, uint32_t flag);
typedef int (*osal_set_src_fn)(void *msg, uint32_t src_qid);
typedef int (*osal_snd_msg_fn)(uint32_t qid, void *msg);
typedef int (*osal_snd_sync_fn)(uint32_t qid, void *msg);
typedef int (*osal_rcv_tmo_fn)(uint32_t qid, void **out_msg, uint32_t tmo_ms);
typedef int (*osal_free_msg_fn)(uint32_t qid, void *msg);
typedef int (*osal_dyn_id_fn)(uint32_t cmd, uint32_t arg1, uintptr_t arg2);

struct og_persist {
    uint32_t magic;
    uint32_t schema;
    uint32_t mode;
    uint32_t inv_mode;
};

struct og_libs {
    void             *h_uipc;
    osal_valloc_fn    osal_valloc;
    osal_set_src_fn   osal_set_src;
    osal_snd_msg_fn   osal_snd_msg;
    osal_snd_sync_fn  osal_snd_sync;
    osal_rcv_tmo_fn   osal_rcv_tmo;
    osal_free_msg_fn  osal_free_msg;
    osal_dyn_id_fn    osal_dyn_id;
};

struct og_im {
    int      pid;
    uint64_t libmpr_base;
    uint64_t appfw_base;
    uint64_t libobj_base;
    uint64_t c1_addrs[8];
    int      c1_count;
};

struct og_ctx {
    struct og_libs *libs;
    struct og_im   *im;
    uint64_t        dmm_phys;
    uint32_t        dmm_id;
    int             dmm_held;
    int             fd_mem_sync;
    int             fd_mem;
    int             fd_im_mem;
    uint8_t        *dmm_map;
    uint32_t        cp_cache_line;
    int             cp_cache_valid;
    uint8_t         cp_cache[FX3_DMA_LINE];
};

static uint8_t  g_start_state[FX3_SITE_COUNT];
static uint16_t g_touched[FX3_SITE_COUNT];
static uint32_t g_cur_mode = OG_MODE_OFF;
static uint32_t g_want_mode = OG_MODE_OPEN_GATE;
static int      g_applied_once = 0;
__attribute__((unused)) static int g_movie_in_pb = 0;  /* retained (diagnostic), no longer read */
static int      g_splash_shown = 0; /* 1 once OPENGATE_BOOT.BMP has displayed on this boot/wake */
static long long g_last_boot_time = -1; /* last /proc/snsc_boot_time value: a backwards jump = warm resume */
static uint32_t g_dsq_idx = 0;      /* 0=1.00x(3:2), 1=1.33x, 2=1.50x, 3=1.60x, 4=1.65x, 5=1.80x, 6=2.00x */
static char     g_splash_diag[192] = "none";
static int      g_last_rc = 0;
static uint32_t g_toggle_count = 0;
static uint32_t g_apply_count = 0;
static int      g_ae_inert = 0;        /* A-E: this boot must apply nothing (Rule A first no-card boot) */
static int      g_ae_noted = 0;        /* A-E: an uncleared crash note is outstanding this boot */
static uint32_t g_last_apply_tick = 0; /* A-E: loop tick of the last successful write-apply */
static uint32_t g_note_tick = 0;       /* A-E: loop tick when the outstanding crash note was written */
static int      g_note_im_pid = 0;     /* A-E: im.elf pid that was alive when that note was written */

/* --ram-test mode: USB-kit-style transient run. Changes RAM only (im.elf process + av-cam via
 * /dev/mem), writes NOTHING to /setting flash, and on SIGINT/SIGTERM restores stock bytes and
 * exits. A cold boot (battery out) also clears everything. This path never touches the loader
 * rules' flash counters -- it is the "ordinary kit" the SAFETY.md rules explicitly exempt. */
static volatile sig_atomic_t g_ram_test = 0;
static volatile sig_atomic_t g_stop = 0;
static void ram_test_signal(int sig) { (void)sig; g_stop = 1; }

static uint64_t read_ctr_el0(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(v));
    return v;
}

static uint32_t load_le32(const uint8_t *b) {
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
           ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static int file_exists(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    close(fd);
    return 1;
}

static int find_sd_or_setting_file(const char *filename, char *out_path, size_t cap) {
    /* 1. Dynamically scan /proc/mounts for any mounted SD card (vfat/exfat/msdos/fuse/mmc) */
    FILE *mf = fopen("/proc/mounts", "r");
    if (mf) {
        char line[512];
        while (fgets(line, sizeof(line), mf)) {
            char dev[128], mnt[192], fstype[64];
            if (sscanf(line, "%127s %191s %63s", dev, mnt, fstype) == 3) {
                if (strcmp(fstype, "vfat") == 0 || strcmp(fstype, "exfat") == 0 ||
                    strcmp(fstype, "msdos") == 0 || strncmp(fstype, "fuse", 4) == 0 ||
                    strncmp(dev, "/dev/mmc", 8) == 0 || strncmp(mnt, "/image_ms", 9) == 0 ||
                    strncmp(mnt, "/mnt/sd", 7) == 0) {
                    int n = snprintf(out_path, cap, "%s/%s", mnt, filename);
                    if (n > 0 && (size_t)n < cap && file_exists(out_path)) {
                        fclose(mf);
                        return 1;
                    }
                }
            }
        }
        fclose(mf);
    }
    /* 2. Static Sony SD mount fallbacks + /setting fallback */
    static const char *const dirs[] = {
        "/image_msa", "/image_msb", "/mnt/sd0", "/mnt/sd1", "/setting"
    };
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        int n = snprintf(out_path, cap, "%s/%s", dirs[i], filename);
        if (n > 0 && (size_t)n < cap && file_exists(out_path)) return 1;
    }
    return 0;
}

static int check_override(uint32_t *out_mode) {
    char p[256];
    if (find_sd_or_setting_file("OPENGATE.OFF",  p, sizeof(p))) { *out_mode = OG_MODE_OFF; return 1; }
    if (find_sd_or_setting_file("OPENGATE.NR",   p, sizeof(p))) { *out_mode = OG_MODE_NR_OFF; return 1; }
    if (find_sd_or_setting_file("OPENGATE.OGNR", p, sizeof(p))) { *out_mode = OG_MODE_OPEN_GATE_NR; return 1; }
    if (find_sd_or_setting_file("OPENGATE.ON",   p, sizeof(p))) { *out_mode = OG_MODE_OPEN_GATE; return 1; }
    return 0;
}

/* persist_load/persist_save are retained for the SD-override and future use, but the normal-boot
 * design no longer persists the C1 toggle to flash (boot is always stock; see main()). */
__attribute__((unused))
static void persist_load(uint32_t *out_mode) {
    *out_mode = OG_MODE_OPEN_GATE; /* default ON when installed */
    int fd = open(OG_PERSIST_PATH, O_RDONLY);
    if (fd < 0) return;
    struct og_persist rec;
    ssize_t r = read(fd, &rec, sizeof(rec));
    close(fd);
    if (r == (ssize_t)sizeof(rec) &&
        rec.magic == OG_PERSIST_MAGIC &&
        (rec.schema == OG_PERSIST_SCHEMA || rec.schema == 1u) &&
        rec.inv_mode == ~rec.mode &&
        rec.mode < OG_MODE_COUNT) {
        *out_mode = rec.mode;
    }
}

__attribute__((unused))
static int persist_save(uint32_t mode) {
    if (g_ram_test) return OG_OK;   /* RAM-test: no flash writes, ever */
    struct og_persist rec;
    rec.magic = OG_PERSIST_MAGIC;
    rec.schema = OG_PERSIST_SCHEMA;
    rec.mode = mode;
    rec.inv_mode = ~mode;

    int fd = open(OG_PERSIST_TMP, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return OG_ERR_PERSIST;
    ssize_t w = pwrite(fd, &rec, sizeof(rec), 0);
    int f = fsync(fd);
    close(fd);
    if (w != (ssize_t)sizeof(rec) || f != 0) return OG_ERR_PERSIST;
    return (rename(OG_PERSIST_TMP, OG_PERSIST_PATH) == 0) ? OG_OK : OG_ERR_PERSIST;
}

static int load_sony_libs(struct og_libs *libs) {
    memset(libs, 0, sizeof(*libs));
    libs->h_uipc = dlopen("/usr/lib/libosal_uipc.so", RTLD_NOW | RTLD_GLOBAL);
    if (!libs->h_uipc) return OG_ERR_DLSYM;
    libs->osal_valloc   = (osal_valloc_fn)dlsym(libs->h_uipc, "osal_valloc_msg_wait");
    libs->osal_set_src  = (osal_set_src_fn)dlsym(libs->h_uipc, "osal_set_msg_src");
    libs->osal_snd_msg  = (osal_snd_msg_fn)dlsym(libs->h_uipc, "osal_snd_msg");
    libs->osal_snd_sync = (osal_snd_sync_fn)dlsym(libs->h_uipc, "osal_snd_sync_msg");
    libs->osal_rcv_tmo  = (osal_rcv_tmo_fn)dlsym(libs->h_uipc, "osal_rcv_msg_tmo");
    libs->osal_free_msg = (osal_free_msg_fn)dlsym(libs->h_uipc, "osal_free_msg");
    libs->osal_dyn_id   = (osal_dyn_id_fn)dlsym(libs->h_uipc, "osal_dynamic_id");
    if (!libs->osal_valloc || !libs->osal_set_src || !libs->osal_snd_msg ||
        !libs->osal_snd_sync || !libs->osal_rcv_tmo || !libs->osal_free_msg || !libs->osal_dyn_id) {
        return OG_ERR_DLSYM;
    }
    return OG_OK;
}

/* Exact pure-UIPC implementation of libsencore.so _Z9dmm_allocjPj (0xecd0..0xeed4) */
static uint64_t og_dmm_alloc(struct og_libs *libs, uint32_t size, uint32_t *out_id) {
    uint32_t reply_qid = 0;
    if (libs->osal_dyn_id(42u, 0x3du, (uintptr_t)&reply_qid) != 0) return 0;

    void *msg = NULL;
    if (libs->osal_valloc(0x0061003cu, &msg, 40u, 1u) != 0 || !msg) {
        (void)libs->osal_dyn_id(74u, 0u, (uintptr_t)reply_qid);
        return 0;
    }
    (void)libs->osal_set_src(msg, reply_qid);
    uint8_t *m = (uint8_t *)msg;
    *(uint16_t *)(m + 0x00) = 0x20u;
    *(uint32_t *)(m + 0x04) = 0x192u;
    *(uint32_t *)(m + 0x0c) = 10000u;
    *(uint16_t *)(m + 0x14) = (uint16_t)size;
    *(uint16_t *)(m + 0x16) = 1u;

    if (libs->osal_snd_msg(0x0061003cu, msg) != 0) {
        (void)libs->osal_free_msg(0x0061003cu, msg);
        (void)libs->osal_dyn_id(74u, 0u, (uintptr_t)reply_qid);
        return 0;
    }

    void *rep = NULL;
    uint64_t phys = 0;
    if (libs->osal_rcv_tmo(reply_qid, &rep, 10000u) == 0 && rep) {
        uint8_t *r = (uint8_t *)rep;
        int16_t status = *(int16_t *)(r + 0x02);
        uint32_t got_sz = *(uint32_t *)(r + 0x20);
        if (status == 0 && size <= got_sz) {
            if (out_id) *out_id = *(uint32_t *)(r + 0x0c);
            phys = *(uint64_t *)(r + 0x18);
        }
        (void)libs->osal_free_msg(reply_qid, rep);
    }
    (void)libs->osal_dyn_id(74u, 0u, (uintptr_t)reply_qid);
    return phys;
}

/* Exact pure-UIPC implementation of libsencore.so _Z8dmm_freej (0xeed4..0xf038) */
static void og_dmm_free(struct og_libs *libs, uint32_t id) {
    uint32_t reply_qid = 0;
    if (libs->osal_dyn_id(42u, 0x3du, (uintptr_t)&reply_qid) != 0) return;

    void *msg = NULL;
    if (libs->osal_valloc(0x0061003cu, &msg, 40u, 1u) != 0 || !msg) {
        (void)libs->osal_dyn_id(74u, 0u, (uintptr_t)reply_qid);
        return;
    }
    (void)libs->osal_set_src(msg, reply_qid);
    uint8_t *m = (uint8_t *)msg;
    *(uint16_t *)(m + 0x00) = 0x23u;
    *(uint32_t *)(m + 0x08) = id;
    *(uint16_t *)(m + 0x16) = 2u;

    if (libs->osal_snd_msg(0x0061003cu, msg) != 0) {
        (void)libs->osal_free_msg(0x0061003cu, msg);
        (void)libs->osal_dyn_id(74u, 0u, (uintptr_t)reply_qid);
        return;
    }
    void *rep = NULL;
    if (libs->osal_rcv_tmo(reply_qid, &rep, 10000u) == 0 && rep) {
        (void)libs->osal_free_msg(reply_qid, rep);
    }
    (void)libs->osal_dyn_id(74u, 0u, (uintptr_t)reply_qid);
}

/* Exact pure-UIPC implementation of libsencore.so _Z20sen_control_cache_cpimj (0x13a30) */
static int og_sen_control_cache_cp(struct og_libs *libs, uint32_t dir, uint64_t cp_addr, uint32_t size) {
    void *msg = NULL;
    if (libs->osal_valloc(0x928a0770u, &msg, 0x150u, 1u) != 0 || !msg) return -1;
    uint8_t *m = (uint8_t *)msg;
    *(uint64_t *)(m + 0x18) = cp_addr;
    *(uint32_t *)(m + 0x20) = size;
    *(uint16_t *)(m + 0x26) = (dir != 0u) ? 1u : 0u;
    int rc = libs->osal_snd_sync(0x928a0770u, msg);
    int ok = (rc == 0 && m[1] == 1u);
    (void)libs->osal_free_msg(0x928a0770u, msg);
    return ok ? 0 : -1;
}

/* Exact pure-UIPC implementation of libsencore.so _Z18sen_control_dmm_cpiiPmj (0x13b14) */
static int og_sen_control_dmm_cp(struct og_libs *libs, uint32_t dir, uint8_t mode, uint64_t *addr, uint32_t size) {
    void *msg = NULL;
    if (libs->osal_valloc(0x928a0770u, &msg, 0x150u, 1u) != 0 || !msg) return -1;
    uint8_t *m = (uint8_t *)msg;
    m[0] = mode;
    *(uint64_t *)(m + 0x18) = *addr;
    *(uint32_t *)(m + 0x20) = size;
    *(uint16_t *)(m + 0x26) = (dir == 0u) ? 0x10u : 0x11u;
    int rc = libs->osal_snd_sync(0x928a0770u, msg);
    int ok = (rc == 0 && m[1] == 1u);
    if (ok && mode == 1u) {
        *addr = *(uint64_t *)(m + 0x10);
    }
    (void)libs->osal_free_msg(0x928a0770u, msg);
    return ok ? 0 : -1;
}

/* Exact implementation of libsencore.so sen_dma_transfer (0x13c24..0x13e5c) using /dev/pcidma */
static uint32_t og_sen_dma_transfer(struct og_libs *libs, uint32_t dir, uint64_t src, uint64_t dst, uint32_t size) {
    uint64_t cp_addr = (dir == 0u) ? src : dst;
    if (og_sen_control_cache_cp(libs, dir, cp_addr, size) != 0) return 1u;

    uint64_t mapped = cp_addr;
    int need_dmm_cp = (cp_addr >= 0xf0000000ULL && cp_addr <= 0xffffffffULL);
    if (need_dmm_cp) {
        if (og_sen_control_dmm_cp(libs, dir, 1u, &mapped, size) != 0) return 2u;
        if (dir == 0u) src = mapped;
        else           dst = mapped;
    }

    int fd = open("/dev/pcidma", O_RDWR);
    if (fd < 0) return 3u;

    struct {
        uint8_t  b0;
        uint8_t  b1;
        uint8_t  dir;
        uint8_t  b3;
        uint32_t size;
        uint64_t src;
        uint64_t dst;
    } req;
    memset(&req, 0, sizeof(req));
    req.b0   = 0u;
    req.b1   = 5u;
    req.dir  = (uint8_t)dir;
    req.size = size;
    req.src  = src;
    req.dst  = dst;

    int rc = ioctl(fd, 0x40185001UL, &req);
    close(fd);
    if (rc != 0) return 4u;

    if (cp_addr > 0xefffffffULL) {
        if (og_sen_control_dmm_cp(libs, dir, 8u, &mapped, size) != 0) return 5u;
    }
    return 0u;
}

/* Direct UIPC indicator send — exact match to libObj.so CIFInfraIndctr::SetState (0xc3e78 -> 0xc3cd4) */
static int indctr_set_led(struct og_libs *libs, uint32_t led_id, int on) {
    if (!libs->osal_valloc || !libs->osal_set_src || !libs->osal_snd_msg) return -1;
    void *msg = NULL;
    int rc = libs->osal_valloc(0x807e002fU, &msg, 36, 1);
    if (rc != 0 || !msg) return -2;
    libs->osal_set_src(msg, 0x807e0030U);
    uint32_t *m = (uint32_t *)msg;
    memset(m, 0, 36);
    m[0] = 1u;                 /* SetState cmd */
    m[1] = led_id;             /* 0x6a, 0x83, 0x67, 0xd2 */
    m[2] = 0u;
    m[3] = on ? 1u : 0u;       /* TState.on */
    m[4] = 0xffffffffu;        /* TState.ptn = -1 (wildcard, required by indctr.ko!) */
    m[5] = 0xffffffffu;        /* TState.kind = -1 (wildcard, required by indctr.ko!) */
    rc = libs->osal_snd_msg(0x807e002fU, msg);
    if (rc != 0 && libs->osal_free_msg) {
        libs->osal_free_msg(0x807e002fU, msg);
    }
    return rc;
}

static void tally_blink(struct og_libs *libs, uint32_t count, uint32_t on_ms, uint32_t off_ms) {
    static const uint32_t leds[4] = { 0x6a, 0x83, 0x67, 0xd2 };
    for (uint32_t k = 0; k < count; k++) {
        for (int i = 0; i < 4; i++) (void)indctr_set_led(libs, leds[i], 1);
        usleep(on_ms * 1000u);
        for (int i = 0; i < 4; i++) (void)indctr_set_led(libs, leds[i], 0);
        if (k + 1u < count) usleep(off_ms * 1000u);
    }
}

static int find_im_pid(void) {
    DIR *d = opendir("/proc");
    if (!d) return -1;
    struct dirent *de;
    int found = -1;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
        char path[64], comm[64];
        snprintf(path, sizeof(path), "/proc/%s/comm", de->d_name);
        int fd = open(path, O_RDONLY);
        if (fd < 0) continue;
        ssize_t n = read(fd, comm, sizeof(comm) - 1);
        close(fd);
        if (n > 0) {
            comm[n] = '\0';
            if (strncmp(comm, "im.elf", 6) == 0 && (comm[6] == '\n' || comm[6] == '\0')) {
                found = atoi(de->d_name);
                break;
            }
        }
    }
    closedir(d);
    return found;
}

static int find_im_maps(struct og_im *im) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/maps", im->pid);
    FILE *fp = fopen(path, "r");
    if (!fp) return OG_ERR_MAPS;

    im->libmpr_base = 0;
    im->appfw_base  = 0;
    im->libobj_base = 0;
    char line[512];
    while (fgets(line, sizeof(line), fp) != NULL) {
        if (!strstr(line, " 00000000 ")) continue;
        unsigned long long start = 0;
        if (sscanf(line, "%llx-", &start) != 1) continue;
        if (!im->libmpr_base && strstr(line, "libmpr.so")) im->libmpr_base = (uint64_t)start;
        if (!im->appfw_base  && strstr(line, "appFw.so"))  im->appfw_base  = (uint64_t)start;
        if (!im->libobj_base && strstr(line, "libObj.so")) im->libobj_base = (uint64_t)start;
        if (im->libmpr_base && im->appfw_base && im->libobj_base) break;
    }
    fclose(fp);
    return (im->libmpr_base && im->appfw_base && im->libobj_base) ? OG_OK : OG_ERR_MAPS;
}

static int im_read_u32(int fd_mem, uint64_t addr, uint32_t *out) {
    return (pread(fd_mem, out, 4, (off_t)addr) == 4) ? 0 : -1;
}

static int im_read_u64(int fd_mem, uint64_t addr, uint64_t *out) {
    return (pread(fd_mem, out, 8, (off_t)addr) == 8) ? 0 : -1;
}

/* Locate live C1 (0x000000a7) event-value address(es) inside im.elf's InfraInput subscriber list.
 * Verified in libObj.so 0xc8bb4 (g_InfraInput = +0x2cde48), 0xc9508 (head = [infra+0xf0]),
 * 0xc90e8..0xc9118 (count = [node+0x40], arr = [node+0x48], stride 0x50, key = [e+0x04], val = [e+0x14]).
 */
static int find_c1_addrs(int fd_mem, struct og_im *im) {
    im->c1_count = 0;
    uint64_t infra = 0;
    if (im_read_u64(fd_mem, im->libobj_base + FX3_LIBOBJ_INFRA_PTR_OFF, &infra) != 0 || infra < 0x10000ULL) {
        return 0;
    }
    uint64_t node = 0;
    if (im_read_u64(fd_mem, infra + 0xf0ULL, &node) != 0) return 0;

    for (int hop = 0; hop < 64 && node >= 0x10000ULL; hop++) {
        uint32_t cnt = 0;
        uint64_t arr = 0, next = 0;
        if (im_read_u64(fd_mem, node + 0x00ULL, &next) != 0) break;
        if (im_read_u32(fd_mem, node + 0x40ULL, &cnt)  != 0) break;
        if (im_read_u64(fd_mem, node + 0x48ULL, &arr)  != 0) break;
        if (cnt > 0 && cnt <= 4096 && arr >= 0x10000ULL) {
            /* Bulk-read key table entries in 32-entry (2560 B) chunks for speed */
            uint8_t chunk[32 * 0x50];
            uint32_t i = 0;
            while (i < cnt) {
                uint32_t take = cnt - i;
                if (take > 32) take = 32;
                ssize_t got = pread(fd_mem, chunk, take * 0x50u, (off_t)(arr + (uint64_t)i * 0x50ULL));
                if (got != (ssize_t)(take * 0x50u)) break;
                for (uint32_t j = 0; j < take; j++) {
                    uint32_t kc = load_le32(chunk + j * 0x50u + 0x04u);
                    if (kc == FX3_KEY_CUSTOM1 && im->c1_count < 8) {
                        im->c1_addrs[im->c1_count++] = arr + (uint64_t)(i + j) * 0x50ULL + 0x14ULL;
                    }
                }
                i += take;
            }
        }
        node = next;
    }
    return im->c1_count;
}

static int read_c1_pressed(int fd_mem, struct og_im *im) {
    if (im->c1_count == 0) {
        find_c1_addrs(fd_mem, im);
    }
    for (int i = 0; i < im->c1_count; i++) {
        uint32_t v = 0;
        if (im_read_u32(fd_mem, im->c1_addrs[i], &v) == 0 && (v == 1u || v == 2u)) {
            return 1;
        }
    }
    return 0;
}

static int ctx_open(struct og_ctx *ctx, struct og_libs *libs, struct og_im *im) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->libs = libs;
    ctx->im = im;
    ctx->fd_mem_sync = -1;
    ctx->fd_mem = -1;
    ctx->fd_im_mem = -1;

    ctx->dmm_phys = og_dmm_alloc(libs, FX3_DMM_BUF_SIZE, &ctx->dmm_id);
    if (ctx->dmm_phys < 0x400000000ULL || ctx->dmm_phys >= 0x500000000ULL) {
        return OG_ERR_DMM_ALLOC;
    }
    ctx->dmm_held = 1;

    ctx->fd_mem_sync = open("/dev/mem", O_RDWR | O_SYNC);
    if (ctx->fd_mem_sync < 0) return OG_ERR_OPEN;
    void *m = mmap(NULL, FX3_DMM_BUF_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED,
                   ctx->fd_mem_sync, (off_t)(ctx->dmm_phys & ~0xFFFULL));
    if (m == MAP_FAILED) return OG_ERR_MMAP;
    ctx->dmm_map = (uint8_t *)m + (ctx->dmm_phys & 0xFFFULL);

    ctx->fd_mem = open("/dev/mem", O_RDWR);
    if (ctx->fd_mem < 0) return OG_ERR_OPEN;

    char p[64];
    snprintf(p, sizeof(p), "/proc/%d/mem", im->pid);
    ctx->fd_im_mem = open(p, O_RDWR);
    if (ctx->fd_im_mem < 0) return OG_ERR_OPEN;
    return OG_OK;
}

static void ctx_close(struct og_ctx *ctx) {
    if (ctx->fd_im_mem >= 0) close(ctx->fd_im_mem);
    if (ctx->fd_mem >= 0) close(ctx->fd_mem);
    if (ctx->dmm_map) {
        munmap((void *)((uintptr_t)ctx->dmm_map & ~(uintptr_t)0xFFFULL), FX3_DMM_BUF_SIZE);
    }
    if (ctx->fd_mem_sync >= 0) close(ctx->fd_mem_sync);
    if (ctx->dmm_held && ctx->libs && ctx->libs->osal_dyn_id) {
        og_dmm_free(ctx->libs, ctx->dmm_id);
    }
    ctx->dmm_held = 0;
}

static int cp_read(struct og_ctx *ctx, uint32_t cp_addr, uint8_t *out, uint32_t len) {
    uint32_t done = 0;
    while (done < len) {
        uint32_t cur = cp_addr + done;
        uint32_t line = cur & ~(FX3_DMA_LINE - 1u);
        uint32_t loff = cur - line;
        uint32_t chunk = FX3_DMA_LINE - loff;
        if (chunk > len - done) chunk = len - done;
        if (!ctx->cp_cache_valid || ctx->cp_cache_line != line) {
            if (og_sen_dma_transfer(ctx->libs, 0, (uint64_t)line, ctx->dmm_phys, FX3_DMA_LINE) != 0) {
                ctx->cp_cache_valid = 0;
                return OG_ERR_IO;
            }
            memcpy(ctx->cp_cache, ctx->dmm_map, FX3_DMA_LINE);
            ctx->cp_cache_line = line;
            ctx->cp_cache_valid = 1;
        }
        memcpy(out + done, ctx->cp_cache + loff, chunk);
        done += chunk;
    }
    return OG_OK;
}

static int cp_write(struct og_ctx *ctx, uint32_t cp_addr, const uint8_t *data, uint32_t len) {
    uint32_t done = 0;
    while (done < len) {
        uint32_t cur = cp_addr + done;
        uint32_t line = cur & ~(FX3_DMA_LINE - 1u);
        uint32_t loff = cur - line;
        uint32_t chunk = FX3_DMA_LINE - loff;
        if (chunk > len - done) chunk = len - done;
        if (og_sen_dma_transfer(ctx->libs, 0, (uint64_t)line, ctx->dmm_phys, FX3_DMA_LINE) != 0) {
            ctx->cp_cache_valid = 0;
            return OG_ERR_IO;
        }
        memcpy(ctx->dmm_map + loff, data + done, chunk);
        if (og_sen_dma_transfer(ctx->libs, 1, ctx->dmm_phys, (uint64_t)line, FX3_DMA_LINE) != 0) {
            ctx->cp_cache_valid = 0;
            return OG_ERR_IO;
        }
        ctx->cp_cache_valid = 0;
        done += chunk;
    }
    return OG_OK;
}

/* ------------------------------------------------------------------------------------------------
 * L5 stored drive-parameter records (the piece the kit's L5 writes besides the sensor cells).
 * Faithful port of helper/readcheck.c find_record() (MULTI_REC): follow the live pointer chain
 * IMAGER -> +CTRL_DRVPARAM -> {count,ids,base} -> record = base + index*REC for each rec_mode,
 * then pick the ONE timing variant (NTSC/PAL) whose stock-or-new design bytes every record holds,
 * and write that variant's NEW design bytes at rec_offs only (run-time bytes left as they are).
 * All coprocessor access is the same cp_read/cp_write (sen_dma_transfer) as the cells. ---------- */
struct l5_rec_loc { uint32_t addr[N_RECS]; int variant; };

static int l5_chain_read(struct og_ctx *ctx, uint32_t addr, uint32_t len, uint8_t *out) {
    if (addr < L5_CP_LO || (uint64_t)addr + len > (uint64_t)L5_CP_HI) return 0;
    return cp_read(ctx, addr, out, len) == OG_OK;
}
static int l5_bad_ptr(uint32_t v) { return (v & 3u) || v < L5_CP_LO || v >= L5_CP_HI; }

/* 0 = resolved (loc filled); 1 = a record not found where the pointers lead; 2 = no single variant fits. */
static int l5_resolve_records(struct og_ctx *ctx, struct l5_rec_loc *loc) {
    uint8_t b[64], idbuf[64 * 4];
    if (!l5_chain_read(ctx, L5_IMAGER, 4, b)) return 1;
    uint32_t ctrl = load_le32(b);
    if (l5_bad_ptr(ctrl) || !l5_chain_read(ctx, ctrl + L5_CTRL_DRVPARAM, 4, b)) return 1;
    uint32_t obj = load_le32(b);
    if (l5_bad_ptr(obj) || !l5_chain_read(ctx, obj, 0x18, b)) return 1;
    uint32_t count = load_le32(b + 4), ids = load_le32(b + 8), base = load_le32(b + 0x10);
    if (count == 0 || count > 64 || l5_bad_ptr(ids) || l5_bad_ptr(base)) return 1;
    if (!l5_chain_read(ctx, ids, count * 4u, idbuf)) return 1;
    for (uint32_t r = 0; r < N_RECS; r++) {
        uint32_t index = 0xffu;
        for (uint32_t i = 0; i < count; i++)
            if (load_le32(idbuf + 4u * i) == rec_modes[r] && index == 0xffu) index = i;
        if (index == 0xffu) return 1;
        uint64_t a = (uint64_t)base + (uint64_t)index * L5_REC;
        if (a + L5_REC > (uint64_t)L5_CP_HI) return 1;
        loc->addr[r] = (uint32_t)a;
    }
    int fits = 0, which = 0;
    for (int v = 0; v < REC_VARIANTS; v++) {
        int all = 1;
        for (uint32_t r = 0; r < N_RECS && all; r++) {
            uint8_t rec[L5_REC];
            if (cp_read(ctx, loc->addr[r], rec, L5_REC) != OG_OK) return 1;
            int s_ok = 1, n_ok = 1;
            for (int k = 0; k < REC_BYTES; k++) {
                uint8_t cur = rec[rec_offs[k]];
                if (cur != rec_stock[r][v][k]) s_ok = 0;
                if (cur != rec_new[r][v][k])   n_ok = 0;
            }
            if (!s_ok && !n_ok) all = 0;
        }
        if (all) { fits++; which = v; }
    }
    if (fits != 1) return 2;
    loc->variant = which;
    return 0;
}

/* Write record r to its OPEN-GATE (want_new=1) or STOCK (want_new=0) design bytes, preserving every
 * run-time byte. On entry `save` (>= L5_REC bytes) receives the pre-write record for rollback.
 * Verifies the design bytes read back. OG_OK / OG_ERR_IO. */
static int l5_write_record(struct og_ctx *ctx, const struct l5_rec_loc *loc, uint32_t r,
                           int want_new, uint8_t *save) {
    uint8_t rec[L5_REC];
    if (cp_read(ctx, loc->addr[r], rec, L5_REC) != OG_OK) return OG_ERR_IO;
    memcpy(save, rec, L5_REC);
    const uint8_t *want = want_new ? rec_new[r][loc->variant] : rec_stock[r][loc->variant];
    for (int k = 0; k < REC_BYTES; k++) rec[rec_offs[k]] = want[k];
    if (cp_write(ctx, loc->addr[r], rec, L5_REC) != OG_OK) return OG_ERR_IO;
    uint8_t chk[L5_REC];
    if (cp_read(ctx, loc->addr[r], chk, L5_REC) != OG_OK) return OG_ERR_IO;
    for (int k = 0; k < REC_BYTES; k++) if (chk[rec_offs[k]] != want[k]) return OG_ERR_IO;
    return OG_OK;
}
static int l5_restore_record(struct og_ctx *ctx, const struct l5_rec_loc *loc, uint32_t r,
                             const uint8_t *save) {
    return cp_write(ctx, loc->addr[r], save, L5_REC);
}

static int avcam_code_write_verify(struct og_ctx *ctx, uint32_t file_off, const uint8_t *data, uint32_t len) {
    if (len != 4u || (file_off & 3u) != 0u) return OG_ERR_IO;
    uint32_t l1ip = (uint32_t)(read_ctr_el0() >> 14) & 3u;
    if (l1ip < 2u) return OG_ERR_ICACHE;

    uint64_t page = (uint64_t)file_off & ~(FX3_PAGE_SIZE - 1ULL);
    uint64_t poff = (uint64_t)file_off - page;
    void *res = mmap(NULL, FX3_VIPT_ALIGN + FX3_PAGE_SIZE, PROT_NONE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (res == MAP_FAILED) return OG_ERR_MMAP;

    uint64_t want = (FX3_AVCAM_KVA + page) & (FX3_VIPT_ALIGN - 1ULL);
    uint64_t va = (uint64_t)(uintptr_t)res + ((want - (uint64_t)(uintptr_t)res) & (FX3_VIPT_ALIGN - 1ULL));
    void *m = mmap((void *)(uintptr_t)va, FX3_PAGE_SIZE, PROT_READ | PROT_WRITE,
                   MAP_SHARED | MAP_FIXED, ctx->fd_mem, (off_t)(FX3_AVCAM_PHYS_BASE + page));
    if (m == MAP_FAILED || (uint64_t)(uintptr_t)m != va) {
        munmap(res, FX3_VIPT_ALIGN + FX3_PAGE_SIZE);
        return OG_ERR_MMAP;
    }

    volatile uint32_t *slot = (volatile uint32_t *)((uintptr_t)m + (uintptr_t)poff);
    uint32_t word = load_le32(data);
    *slot = word;
    uint64_t addr_va = (uint64_t)(uintptr_t)slot;
    __asm__ volatile(
        "dc cvau, %0\n"
        "dsb ish\n"
        "ic ivau, %0\n"
        "dsb ish\n"
        "isb\n"
        :: "r"(addr_va) : "memory"
    );
    uint32_t rb = *slot;
    munmap(res, FX3_VIPT_ALIGN + FX3_PAGE_SIZE);
    if (rb != word) return OG_ERR_IO;

    uint8_t kv[4];
    ssize_t r = pread(ctx->fd_mem, kv, 4, (off_t)(FX3_AVCAM_PHYS_BASE + file_off));
    if (r != 4 || memcmp(kv, data, 4) != 0) return OG_ERR_IO;
    return OG_OK;
}

static int dom_read(struct og_ctx *ctx, uint8_t dom, uint32_t addr, uint8_t *out, uint32_t len) {
    if (dom == DOM_CP || dom == DOM_CP_STORED) {
        return cp_read(ctx, addr, out, len);
    } else if (dom == DOM_AVCAM || dom == DOM_AVCAM_CODE) {
        ssize_t r = pread(ctx->fd_mem, out, len, (off_t)(FX3_AVCAM_PHYS_BASE + addr));
        return (r == (ssize_t)len) ? OG_OK : OG_ERR_IO;
    } else if (dom == DOM_LIBMPR) {
        ssize_t r = pread(ctx->fd_im_mem, out, len, (off_t)(ctx->im->libmpr_base + addr));
        return (r == (ssize_t)len) ? OG_OK : OG_ERR_IO;
    }
    return OG_ERR_IO;
}

static int dom_write_verify(struct og_ctx *ctx, uint8_t dom, uint32_t addr, const uint8_t *data, uint32_t len) {
    if (dom == DOM_AVCAM_CODE) {
        return avcam_code_write_verify(ctx, addr, data, len);
    }
    int rc;
    if (dom == DOM_CP || dom == DOM_CP_STORED) {
        rc = cp_write(ctx, addr, data, len);
    } else if (dom == DOM_AVCAM) {
        uint64_t start = FX3_AVCAM_PHYS_BASE + (uint64_t)addr;
        uint64_t page = start & ~(FX3_PAGE_SIZE - 1ULL);
        uint64_t end_p = (start + (uint64_t)len + FX3_PAGE_SIZE - 1ULL) & ~(FX3_PAGE_SIZE - 1ULL);
        uint64_t map_len = end_p - page;
        void *m = mmap(NULL, map_len, PROT_READ | PROT_WRITE, MAP_SHARED, ctx->fd_mem, (off_t)page);
        if (m == MAP_FAILED) return OG_ERR_MMAP;
        memcpy((uint8_t *)m + (start - page), data, len);
        __asm__ volatile("dsb ish" ::: "memory");
        munmap(m, map_len);
        rc = OG_OK;
    } else if (dom == DOM_LIBMPR) {
        ssize_t w = pwrite(ctx->fd_im_mem, data, len, (off_t)(ctx->im->libmpr_base + addr));
        rc = (w == (ssize_t)len) ? OG_OK : OG_ERR_IO;
    } else {
        return OG_ERR_IO;
    }
    if (rc != OG_OK) return rc;

    uint8_t check[64];
    rc = dom_read(ctx, dom, addr, check, len);
    if (rc != OG_OK) return rc;
    return (memcmp(check, data, len) == 0) ? OG_OK : OG_ERR_IO;
}

/* Group bitmask applied by each mode. On the real FX3A body the 3:2 playback fix (GRP_PB) acts per
 * MODE, not per clip: while it is applied, in-camera review is 3:2; with it off, review is 16:9 --
 * independently of what the clip actually is (the get_aspect_ratio AND-gate does not switch per clip
 * on this body). So GRP_PB is carried ONLY by the modes that actually record 3:2 (the two Open Gate
 * modes), to keep review consistent with what was recorded. NR off records 16:9, so it does NOT carry
 * PB (it would otherwise review 16:9 clips as 3:2). OG_MODE_OFF stays 100% stock. */
static uint32_t mode_group_mask(uint32_t m) {
    switch (m) {
        case OG_MODE_OPEN_GATE:    return (1u << GRP_REC) | (1u << GRP_PB);
        case OG_MODE_OPEN_GATE_NR: return (1u << GRP_REC) | (1u << GRP_PB) | (1u << GRP_NR);
        case OG_MODE_NR_OFF:       return (1u << GRP_NR);
        default:                   return 0u;   /* OG_MODE_OFF = Normal (stock) */
    }
}

static uint8_t want_site_on(uint32_t target_mode, uint8_t grp) {
    return (uint8_t)((mode_group_mask(target_mode) >> grp) & 1u);
}

/* True for the modes that engage Open Gate recording (and thus the live De-Squeeze screen ratio). */
static int mode_has_open_gate(uint32_t m) {
    return (m == OG_MODE_OPEN_GATE || m == OG_MODE_OPEN_GATE_NR);
}

/* Read-only: after a mode carrying the playback fix is applied, record the live state of the three
 * get_aspect_ratio words to /tmp_wbshd/opengated_aspect.txt so the RAM test shows the fix took and is
 * 16:9-safe (3:2 is returned ONLY for an exactly-3840x2560 clip; 16:9 clips take the stock path).
 * Diagnostic only: compiled into the FULL daemon (RAM test / compat), never the flashed lean daemon. */
#ifndef OG_LEAN
#define OG_ASPECT_PATH "/tmp_wbshd/opengated_aspect.txt"
static void log_aspect_state(struct og_ctx *ctx, uint32_t target_mode) {
    static const struct { uint32_t off; uint32_t stock; uint32_t patched; const char *what; } asp[3] = {
        {0x23fbfcu, 0x52821c08u, 0x52814008u, "rows==2560 gate"},
        {0x23fc0cu, 0x32170fe9u, 0x5281e009u, "cols==3840 gate"},
        {0x23fc18u, 0x321f03e9u, 0x52800029u, "return 3:2 code"},
    };
    FILE *fp = fopen(OG_ASPECT_PATH, "w");
    if (!fp) return;
    int pb_on = (mode_group_mask(target_mode) >> GRP_PB) & 1u;
    fprintf(fp, "aspect get_aspect_ratio (mode=%u, playback_fix=%s): 3:2 ONLY if clip==3840x2560, else stock (16:9 safe)\n",
            target_mode, pb_on ? "ON" : "off");
    for (int k = 0; k < 3; k++) {
        uint8_t b4[4];
        int r = dom_read(ctx, DOM_AVCAM_CODE, asp[k].off, b4, 4);
        uint32_t w = (r == OG_OK) ? load_le32(b4) : 0xffffffffu;
        const char *st = (r != OG_OK) ? "read_err"
                       : (w == asp[k].stock)   ? "STOCK(off)"
                       : (w == asp[k].patched) ? "PATCHED(on)" : "FOREIGN";
        fprintf(fp, "   0x%06x %-16s live=0x%08x -> %s\n", asp[k].off, asp[k].what, w, st);
    }
    fclose(fp);
}
#endif /* !OG_LEAN */

static int reconcile(struct og_libs *libs, struct og_im *im, uint32_t target_mode) {
    if (target_mode >= OG_MODE_COUNT) return OG_ERR_BAD_MODE;

    struct og_ctx ctx;
    int rc = ctx_open(&ctx, libs, im);
    if (rc != OG_OK) { ctx_close(&ctx); return rc; }

    /* Safety gate: read im.elf appFw.so *sysmode directly. Refuse in Movie mode (the live video
     * pipeline). Re-read periodically in the write loop too -- the dial can move to Movie mid-apply. */
    uint32_t sysmode = FX3_SYSMODE_MOVIE;
    if (im_read_u32(ctx.fd_im_mem, im->appfw_base + FX3_APPFW_SYSMODE_OFF, &sysmode) != 0 ||
        sysmode == FX3_SYSMODE_MOVIE) { ctx_close(&ctx); return OG_ERR_IN_MOVIE; }

    uint8_t cur[64];
    for (uint32_t i = 0; i < FX3_GUARD_COUNT; i++) {
        const struct fx3_guard *g = &FX3_GUARDS[i];
        rc = dom_read(&ctx, g->dom, g->addr, cur, g->len);
        if (rc != OG_OK) { ctx_close(&ctx); return rc; }
        if (memcmp(cur, FX3_POOL + g->off, g->len) != 0) {
            ctx_close(&ctx);
            return OG_ERR_FOREIGN;
        }
    }

    for (uint32_t i = 0; i < FX3_SITE_COUNT; i++) {
        const struct fx3_site *s = &FX3_SITES[i];
        rc = dom_read(&ctx, s->dom, s->addr, cur, s->len);
        if (rc != OG_OK) { ctx_close(&ctx); return rc; }
        if (memcmp(cur, FX3_POOL + s->old_off, s->len) == 0) {
            g_start_state[i] = 0;
        } else if (memcmp(cur, FX3_POOL + s->new_off, s->len) == 0) {
            g_start_state[i] = 1;
        } else {
            ctx_close(&ctx);
            return OG_ERR_FOREIGN;
        }
    }

    /* L5 stored drive-parameter records: resolve via the live pointer chain, exactly as the kit's
     * L5. These are GRP_REC sites that are NOT at fixed addresses, so they live here, not in the
     * site table. If the chain leads nowhere or no single variant fits, nothing is written. */
    struct l5_rec_loc l5loc; memset(&l5loc, 0, sizeof(l5loc));
    static uint8_t l5save[N_RECS][L5_REC];
    int l5_written[N_RECS]; for (uint32_t r = 0; r < N_RECS; r++) l5_written[r] = 0;
    int fr = l5_resolve_records(&ctx, &l5loc);
    if (fr != 0) { ctx_close(&ctx); return OG_ERR_FOREIGN; }
    uint8_t want_rec = want_site_on(target_mode, GRP_REC);

    uint32_t n_touched = 0;
    for (uint32_t i = 0; i < FX3_SITE_COUNT; i++) {
        /* The mode dial can move to Movie mid-apply. Writing the imaging tables while the live video
         * pipeline starts crashes the camera, so re-read sysmode periodically and bail (with a full
         * rollback) the moment we see Movie -- not just once at the top of reconcile(). */
        if ((i & 31u) == 0u) {
            uint32_t sm = FX3_SYSMODE_MOVIE;
            if (im_read_u32(ctx.fd_im_mem, im->appfw_base + FX3_APPFW_SYSMODE_OFF, &sm) != 0 ||
                sm == FX3_SYSMODE_MOVIE) { rc = OG_ERR_IN_MOVIE; goto rb_sites; }
        }
        const struct fx3_site *s = &FX3_SITES[i];
        uint8_t want = want_site_on(target_mode, s->grp);
        if (g_start_state[i] == want) continue;
        const uint8_t *bytes = FX3_POOL + (want ? s->new_off : s->old_off);
        /* Record the site as touched BEFORE the write, so a write that fails mid-way (a partial
         * 64-byte line) is restored to its start-state bytes by the ordered, verified rollback too. */
        g_touched[n_touched++] = (uint16_t)i;
        rc = dom_write_verify(&ctx, s->dom, s->addr, bytes, s->len);
        if (rc != OG_OK) goto rb_sites;
    }

    /* The stored records come right after the loop, whose periodic Movie check ran within the last
     * 32 sites, so the window before these two 0x15c-byte writes is already small. */

    /* Then the stored records (NEW design bytes for open gate, STOCK for off; run-time preserved). */
    for (uint32_t r = 0; r < N_RECS; r++) {
        rc = l5_write_record(&ctx, &l5loc, r, want_rec ? 1 : 0, l5save[r]);
        if (rc != OG_OK) goto rb_records;   /* undo the records already written, then the sites */
        l5_written[r] = 1;
    }

#ifndef OG_LEAN
    log_aspect_state(&ctx, target_mode);
#endif
    ctx_close(&ctx);
    return OG_OK;

rb_records:
    /* Undo the records we wrote, verifying each restore -- a failed restore is a hard error. */
    for (uint32_t rr = 0; rr < N_RECS; rr++) {
        if (l5_written[rr] && l5_restore_record(&ctx, &l5loc, rr, l5save[rr]) != OG_OK) {
            ctx_close(&ctx);
            return OG_ERR_ROLLBACK_FAILED;
        }
    }
rb_sites:
    /* Undo the fixed-address sites we wrote, in reverse order. */
    for (int32_t k = (int32_t)n_touched - 1; k >= 0; k--) {
        uint16_t idx = g_touched[k];
        const struct fx3_site *rs = &FX3_SITES[idx];
        const uint8_t *rb = FX3_POOL + (g_start_state[idx] ? rs->new_off : rs->old_off);
        if (dom_write_verify(&ctx, rs->dom, rs->addr, rb, rs->len) != OG_OK) {
            ctx_close(&ctx);
            return OG_ERR_ROLLBACK_FAILED;
        }
    }
    ctx_close(&ctx);
    return rc;
}

/* Optional user-replaceable 640x480 24-bit Windows BMP boot splash (OPENGATE_BOOT.BMP).
 * Checks any mounted SD card first, then /setting/OPENGATE_BOOT.BMP. If absent, does nothing.
 * Paints both GRM OSD front+back buffers (phys via /dev/mem O_SYNC + im.elf VA via /proc/pid/mem)
 * for ~2.5s (aborts/restores immediately if Movie mode is entered), then restores original OSD.
 */
static int load_bmp_rgba4444(const char *path, uint16_t *out_fb) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    uint8_t hdr[54];
    if (read(fd, hdr, sizeof(hdr)) != (ssize_t)sizeof(hdr)) { close(fd); return -2; }
    if (hdr[0] != 'B' || hdr[1] != 'M') { close(fd); return -3; }

    uint32_t pix_off = load_le32(hdr + 10);
    int32_t  w_raw   = (int32_t)load_le32(hdr + 18);
    int32_t  h_raw   = (int32_t)load_le32(hdr + 22);
    uint16_t bpp     = (uint16_t)(hdr[28] | ((uint16_t)hdr[29] << 8));
    uint32_t comp    = load_le32(hdr + 30);
    int      topdown = (h_raw < 0);
    uint32_t w       = (w_raw > 0) ? (uint32_t)w_raw : 0u;
    uint32_t h       = (h_raw < 0) ? (uint32_t)(-h_raw) : (uint32_t)h_raw;

    if (bpp != 24u || comp != 0u || w == 0u || h == 0u || w > FX3_OSD_W || h > FX3_OSD_H) {
        close(fd);
        return -4;
    }

    /* Fill solid black opaque background (RGBA4444 = 0x000f) */
    for (uint32_t i = 0; i < FX3_OSD_PIXELS; i++) out_fb[i] = 0x000fu;

    uint32_t stride = ((w * 3u) + 3u) & ~3u;
    uint8_t row[FX3_OSD_W * 3u + 4u];
    uint32_t x0 = (FX3_OSD_W - w) / 2u;
    uint32_t y0 = (FX3_OSD_H - h) / 2u;

    if (lseek(fd, (off_t)pix_off, SEEK_SET) < 0) { close(fd); return -5; }
    for (uint32_t r = 0; r < h; r++) {
        uint32_t got = 0;
        while (got < stride) {
            ssize_t n = read(fd, row + got, stride - got);
            if (n <= 0) { close(fd); return -6; }
            got += (uint32_t)n;
        }
        uint32_t dy = y0 + (topdown ? r : (h - 1u - r));
        uint16_t *dst = out_fb + dy * FX3_OSD_W + x0;
        for (uint32_t x = 0; x < w; x++) {
            uint16_t b4 = (uint16_t)(row[x * 3u + 0u] >> 4);
            uint16_t g4 = (uint16_t)(row[x * 3u + 1u] >> 4);
            uint16_t r4 = (uint16_t)(row[x * 3u + 2u] >> 4);
            dst[x] = (uint16_t)((r4 << 12) | (g4 << 8) | (b4 << 4) | 0x000fu);
        }
    }
    close(fd);
    return 0;
}

static int load_rle_rgba4444(const char *path, uint16_t *out_fb) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    uint8_t hdr[8];
    if (read(fd, hdr, 8) != 8) { close(fd); return -2; }
    if (hdr[0] != 'O' || hdr[1] != 'G' || hdr[2] != 'B' || hdr[3] != '1') { close(fd); return -3; }
    uint32_t runs = load_le32(hdr + 4);
    if (runs == 0u || runs > FX3_OSD_PIXELS) { close(fd); return -4; }

    uint16_t buf[512]; /* 256 (cnt, val) pairs per read */
    uint32_t pos = 0, done = 0;
    while (done < runs && pos < FX3_OSD_PIXELS) {
        uint32_t take = runs - done;
        if (take > 256u) take = 256u;
        size_t need = (size_t)take * 4u;
        uint8_t *dst = (uint8_t *)buf;
        size_t got = 0;
        while (got < need) {
            ssize_t n = read(fd, dst + got, need - got);
            if (n <= 0) { close(fd); return -5; }
            got += (size_t)n;
        }
        for (uint32_t i = 0; i < take && pos < FX3_OSD_PIXELS; i++) {
            uint16_t cnt = buf[i * 2u];
            uint16_t val = buf[i * 2u + 1u];
            while (cnt-- > 0 && pos < FX3_OSD_PIXELS) out_fb[pos++] = val;
        }
        done += take;
    }
    close(fd);
    while (pos < FX3_OSD_PIXELS) out_fb[pos++] = 0x000fu;
    return 0;
}

static void dcache_clean_range(const void *ptr, size_t len) {
    uintptr_t p = (uintptr_t)ptr & ~(uintptr_t)63u;
    uintptr_t end = (uintptr_t)ptr + len;
    while (p < end) {
        __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
        p += 64u;
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static void *map_osd_phys(int mfd, uint64_t phys, uint16_t **out_fb, size_t *out_len) {
    if (phys < 0x400000000ULL || phys >= 0x500000000ULL) return NULL;
    uint64_t pbase = phys & ~0xFFFULL;
    uint64_t poff  = phys - pbase;
    size_t   mlen  = (size_t)((poff + FX3_OSD_BYTES + 0xFFFULL) & ~0xFFFULL);
    void *m = mmap(NULL, mlen, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, (off_t)pbase);
    if (m == MAP_FAILED) return NULL;
    *out_fb  = (uint16_t *)((uintptr_t)m + (uintptr_t)poff);
    *out_len = mlen;
    return m;
}

static void show_boot_splash(const struct og_im *im, int fd_im_ro) {
    char src_path[256];
    int mode = 0; /* 1 = RLE (/setting/opengate_boot.rle), 2 = BMP */
    if (file_exists("/setting/opengate_boot.rle")) {
        snprintf(src_path, sizeof(src_path), "/setting/opengate_boot.rle");
        mode = 1;
    } else if (find_sd_or_setting_file("OPENGATE_BOOT.BMP", src_path, sizeof(src_path))) {
        mode = 2;
    } else {
        snprintf(g_splash_diag, sizeof(g_splash_diag), "no_logo");
        return;
    }

    uint16_t *splash = (uint16_t *)malloc(FX3_OSD_BYTES);
    uint16_t *saved0 = (uint16_t *)malloc(FX3_OSD_BYTES);
    uint16_t *saved1 = (uint16_t *)malloc(FX3_OSD_BYTES);
    if (!splash || !saved0 || !saved1) {
        free(splash); free(saved0); free(saved1);
        snprintf(g_splash_diag, sizeof(g_splash_diag), "oom");
        return;
    }

    int lrc = (mode == 1) ? load_rle_rgba4444(src_path, splash) : load_bmp_rgba4444(src_path, splash);
    if (lrc != 0) {
        snprintf(g_splash_diag, sizeof(g_splash_diag), "bad_logo rc=%d path=%s", lrc, src_path);
        free(splash); free(saved0); free(saved1);
        return;
    }

    uint64_t grm = 0, scr = 0, sl0 = 0, sl1 = 0;
    uint64_t p0 = 0, p1 = 0;
    if (im->libobj_base &&
        im_read_u64(fd_im_ro, im->libobj_base + FX3_LIBOBJ_GRM_PTR_OFF, &grm) == 0 && grm >= 0x10000ULL &&
        im_read_u64(fd_im_ro, grm + 0x08ULL, &scr) == 0 && scr >= 0x10000ULL) {
        if (im_read_u64(fd_im_ro, scr + 0x60ULL, &sl0) == 0 && sl0 >= 0x10000ULL) {
            (void)im_read_u64(fd_im_ro, sl0 + 0x18ULL, &p0);
        }
        if (im_read_u64(fd_im_ro, scr + 0x68ULL, &sl1) == 0 && sl1 >= 0x10000ULL) {
            (void)im_read_u64(fd_im_ro, sl1 + 0x18ULL, &p1);
        }
    }

    /* Use cached /dev/mem (O_RDWR without O_SYNC) + explicit ARM64 dc cvac (~1.2 ms/frame vs 60 ms uncached!) */
    int mfd = open("/dev/mem", O_RDWR);

    uint16_t *fb0 = NULL, *fb1 = NULL;
    size_t len0 = 0, len1 = 0;
    void *m0 = (mfd >= 0) ? map_osd_phys(mfd, p0, &fb0, &len0) : NULL;
    void *m1 = (mfd >= 0 && p1 != p0) ? map_osd_phys(mfd, p1, &fb1, &len1) : NULL;

    if (fb0) memcpy(saved0, fb0, FX3_OSD_BYTES);
    if (fb1) memcpy(saved1, fb1, FX3_OSD_BYTES);

    if (fb0 || fb1) {
        /* Fast ~200 Hz cached memcpy + dc cvac for ~2.0s so im.elf's 30 Hz HUD redraw cannot flicker through */
        for (int t = 0; t < 400; t++) {
            if ((t & 7) == 0) {
                uint32_t sm = 0;
                if (im_read_u32(fd_im_ro, im->appfw_base + FX3_APPFW_SYSMODE_OFF, &sm) == 0 &&
                    sm == FX3_SYSMODE_MOVIE) {
                    break; /* user entered Movie mode: restore immediately */
                }
            }
            if (fb0) { memcpy(fb0, splash, FX3_OSD_BYTES); dcache_clean_range(fb0, FX3_OSD_BYTES); }
            if (fb1) { memcpy(fb1, splash, FX3_OSD_BYTES); dcache_clean_range(fb1, FX3_OSD_BYTES); }
            usleep(4000u);
        }
        /* Restore original OSD buffers cleanly */
        if (fb0) { memcpy(fb0, saved0, FX3_OSD_BYTES); dcache_clean_range(fb0, FX3_OSD_BYTES); }
        if (fb1) { memcpy(fb1, saved1, FX3_OSD_BYTES); dcache_clean_range(fb1, FX3_OSD_BYTES); }
        snprintf(g_splash_diag, sizeof(g_splash_diag),
                 "ok p0=0x%llx p1=0x%llx src=%s",
                 (unsigned long long)p0, (unsigned long long)p1, src_path);
    } else {
        snprintf(g_splash_diag, sizeof(g_splash_diag),
                 "no_fb p0=0x%llx p1=0x%llx", (unsigned long long)p0, (unsigned long long)p1);
    }

    if (m0) munmap(m0, len0);
    if (m1) munmap(m1, len1);
    if (mfd >= 0) close(mfd);
    free(splash); free(saved0); free(saved1);
}

/* Unicorn-verified (0x1df794 / 0x1df458 / 0x128438 AF frame-check PASS [1,1,1]) anamorphic
 * de-squeeze ratios for 3:2 Open Gate with Sony menu De-Squeeze OFF (keeps AF-C + Eye AF + IBIS active!).
 */
struct og_dsq_preset {
    uint8_t  num;
    uint8_t  den;
    uint16_t y43, h43;
    uint16_t y32, h32;
    const char *banner;
};

/* De-squeeze is disabled (g_dsq_idx is always 0; use the camera's native anamorphic display instead),
 * so only preset [0] is ever referenced and its banner only appears in diagnostics. The other rows'
 * banners are dead data -- left empty to keep the flashed lean daemon under the USB LIB_MAX cap. */
static const struct og_dsq_preset g_dsq_presets[OG_DSQ_COUNT] = {
    {  2u,  3u,  26u, 428u,   0u, 480u, "dsq off" }, /* exact S16 bytes */
    {  1u,  2u,  80u, 320u,  60u, 360u, "" },
    {  4u,  9u,  98u, 283u,  80u, 320u, "" },
    {  5u, 12u, 107u, 266u,  90u, 300u, "" },
    { 40u, 99u, 111u, 258u,  95u, 290u, "" },
    { 10u, 27u, 122u, 237u, 107u, 266u, "" },
    {  1u,  3u, 134u, 213u, 120u, 240u, "" },
};

static void dsq_load(uint32_t *out_idx) __attribute__((unused));
static void dsq_load(uint32_t *out_idx) {
    *out_idx = 0u;
    int fd = open(OG_DSQ_PATH, O_RDONLY);
    if (fd < 0) return;
    struct og_persist rec;
    ssize_t r = read(fd, &rec, sizeof(rec));
    close(fd);
    if (r == (ssize_t)sizeof(rec) &&
        rec.magic == OG_DSQ_MAGIC &&
        rec.schema == 1u &&
        rec.inv_mode == ~rec.mode &&
        rec.mode < OG_DSQ_COUNT) {
        *out_idx = rec.mode;
    }
}

static int dsq_save(uint32_t idx) __attribute__((unused));
static int dsq_save(uint32_t idx) {
    if (g_ram_test) return OG_OK;   /* RAM-test: no flash writes, ever */
    if (idx >= OG_DSQ_COUNT) return OG_ERR_BAD_MODE;
    struct og_persist rec = { OG_DSQ_MAGIC, 1u, idx, ~idx };
    int fd = open(OG_DSQ_TMP, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return OG_ERR_PERSIST;
    ssize_t w = write(fd, &rec, sizeof(rec));
    int f = fsync(fd);
    close(fd);
    if (w != (ssize_t)sizeof(rec) || f != 0) { unlink(OG_DSQ_TMP); return OG_ERR_PERSIST; }
    if (rename(OG_DSQ_TMP, OG_DSQ_PATH) != 0) { unlink(OG_DSQ_TMP); return OG_ERR_PERSIST; }
    return OG_OK;
}

static int apply_desqueeze_ratio(struct og_libs *libs, struct og_im *im, uint32_t idx) {
    if (idx >= OG_DSQ_COUNT) return OG_ERR_BAD_MODE;
    struct og_ctx ctx;
    int rc = ctx_open(&ctx, libs, im);
    if (rc != OG_OK) { ctx_close(&ctx); return rc; }

    uint32_t sysmode = FX3_SYSMODE_MOVIE;
    if (im_read_u32(ctx.fd_im_mem, im->appfw_base + FX3_APPFW_SYSMODE_OFF, &sysmode) != 0 ||
        sysmode == FX3_SYSMODE_MOVIE) {
        ctx_close(&ctx);
        return OG_ERR_IN_MOVIE;
    }

    uint8_t cur[8];
    if (dom_read(&ctx, DOM_CP, 0x1df7b8u, cur, 8) != OG_OK ||
        cur[0] != 0x4fu || cur[1] != 0xf0u || cur[3] != 0x0eu ||
        cur[5] != 0x20u || cur[6] != 0x07u || cur[7] != 0xe0u) {
        ctx_close(&ctx);
        return OG_ERR_FOREIGN;
    }

    const struct og_dsq_preset *p = &g_dsq_presets[idx];
    uint8_t w_ratio[8] = { 0x4fu, 0xf0u, p->num, 0x0eu, p->den, 0x20u, 0x07u, 0xe0u };
    uint8_t r43[8] = {
        0u, 0u, (uint8_t)(p->y43 & 0xffu), (uint8_t)(p->y43 >> 8),
        0x80u, 0x02u, (uint8_t)(p->h43 & 0xffu), (uint8_t)(p->h43 >> 8)
    };
    uint8_t r32[8] = {
        0u, 0u, (uint8_t)(p->y32 & 0xffu), (uint8_t)(p->y32 >> 8),
        0x80u, 0x02u, (uint8_t)(p->h32 & 0xffu), (uint8_t)(p->h32 >> 8)
    };

    rc = dom_write_verify(&ctx, DOM_CP, 0x1df7b8u, w_ratio, 8);
    static const uint32_t tbls[3] = { 0xd2e510u, 0xd2e588u, 0xd2e600u };
    for (int t = 0; rc == OG_OK && t < 3; t++) {
        rc = dom_write_verify(&ctx, DOM_CP, tbls[t] + 0x18u, r43, 8);
        if (rc == OG_OK) rc = dom_write_verify(&ctx, DOM_CP, tbls[t] + 0x40u, r32, 8);
        if (rc == OG_OK) rc = dom_write_verify(&ctx, DOM_CP, tbls[t] + 0x68u, r43, 8);
    }
    ctx_close(&ctx);
    return rc;
}

/* Compact 5x7 uppercase bitmap font (only chars needed for clean OSD status pills) */
static const uint8_t *font5x7_glyph(char c) {
    static const struct { char ch; uint8_t rows[7]; } tbl[] = {
        {'A',{0x0e,0x11,0x11,0x1f,0x11,0x11,0x11}}, {'B',{0x1e,0x11,0x11,0x1e,0x11,0x11,0x1e}},
        {'C',{0x0e,0x11,0x10,0x10,0x10,0x11,0x0e}}, {'D',{0x1c,0x12,0x11,0x11,0x11,0x12,0x1c}},
        {'E',{0x1f,0x10,0x10,0x1e,0x10,0x10,0x1f}}, {'F',{0x1f,0x10,0x10,0x1e,0x10,0x10,0x10}},
        {'G',{0x0e,0x11,0x10,0x17,0x11,0x11,0x0f}}, {'K',{0x11,0x12,0x14,0x18,0x14,0x12,0x11}},
        {'L',{0x10,0x10,0x10,0x10,0x10,0x10,0x1f}}, {'M',{0x11,0x1b,0x15,0x15,0x11,0x11,0x11}},
        {'N',{0x11,0x19,0x15,0x13,0x11,0x11,0x11}}, {'O',{0x0e,0x11,0x11,0x11,0x11,0x11,0x0e}},
        {'P',{0x1e,0x11,0x11,0x1e,0x10,0x10,0x10}}, {'Q',{0x0e,0x11,0x11,0x11,0x15,0x12,0x0d}},
        {'R',{0x1e,0x11,0x11,0x1e,0x14,0x12,0x11}}, {'S',{0x0f,0x10,0x10,0x0e,0x01,0x01,0x1e}},
        {'T',{0x1f,0x04,0x04,0x04,0x04,0x04,0x04}}, {'U',{0x11,0x11,0x11,0x11,0x11,0x11,0x0e}},
        {'X',{0x11,0x11,0x0a,0x04,0x0a,0x11,0x11}}, {'Z',{0x1f,0x01,0x02,0x04,0x08,0x10,0x1f}},
        {'0',{0x0e,0x11,0x13,0x15,0x19,0x11,0x0e}}, {'1',{0x04,0x0c,0x04,0x04,0x04,0x04,0x0e}},
        {'2',{0x0e,0x11,0x01,0x06,0x08,0x10,0x1f}}, {'3',{0x1e,0x01,0x01,0x0e,0x01,0x01,0x1e}},
        {'4',{0x02,0x06,0x0a,0x12,0x1f,0x02,0x02}}, {'5',{0x1f,0x10,0x1e,0x01,0x01,0x11,0x0e}},
        {'6',{0x06,0x08,0x10,0x1e,0x11,0x11,0x0e}}, {'7',{0x1f,0x01,0x02,0x04,0x08,0x08,0x08}},
        {'8',{0x0e,0x11,0x11,0x0e,0x11,0x11,0x0e}}, {'9',{0x0e,0x11,0x11,0x0f,0x01,0x02,0x0c}},
        {'.',{0x00,0x00,0x00,0x00,0x00,0x0c,0x0c}}, {':',{0x00,0x0c,0x0c,0x00,0x0c,0x0c,0x00}},
        {'-',{0x00,0x00,0x00,0x1f,0x00,0x00,0x00}}, {'+',{0x00,0x04,0x04,0x1f,0x04,0x04,0x00}},
        {'(',{0x02,0x04,0x08,0x08,0x08,0x04,0x02}}, {')',{0x08,0x04,0x02,0x02,0x02,0x04,0x08}},
        {' ',{0x00,0x00,0x00,0x00,0x00,0x00,0x00}},
    };
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    for (size_t i = 0; i < sizeof(tbl) / sizeof(tbl[0]); i++) {
        if (tbl[i].ch == c) return tbl[i].rows;
    }
    return tbl[sizeof(tbl) / sizeof(tbl[0]) - 1].rows;
}

/* Draw a crisp, flicker-free centered OSD toast pill (~1.0s) over the live 640x480 RGBA4444 OSD,
 * saving and restoring only the pill band (64 rows) cleanly. Aborts immediately on Movie mode.
 */
static void show_osd_pill(const struct og_im *im, int fd_im_ro, const char *text, uint16_t border_px, int ms) {
    uint64_t grm = 0, scr = 0, sl0 = 0, sl1 = 0, p0 = 0, p1 = 0;
    if (!im->libobj_base ||
        im_read_u64(fd_im_ro, im->libobj_base + FX3_LIBOBJ_GRM_PTR_OFF, &grm) != 0 || grm < 0x10000ULL ||
        im_read_u64(fd_im_ro, grm + 0x08ULL, &scr) != 0 || scr < 0x10000ULL) return;
    if (im_read_u64(fd_im_ro, scr + 0x60ULL, &sl0) == 0 && sl0 >= 0x10000ULL)
        (void)im_read_u64(fd_im_ro, sl0 + 0x18ULL, &p0);
    if (im_read_u64(fd_im_ro, scr + 0x68ULL, &sl1) == 0 && sl1 >= 0x10000ULL)
        (void)im_read_u64(fd_im_ro, sl1 + 0x18ULL, &p1);

    int mfd = open("/dev/mem", O_RDWR);
    if (mfd < 0) return;
    uint16_t *fb0 = NULL, *fb1 = NULL;
    size_t len0 = 0, len1 = 0;
    void *m0 = map_osd_phys(mfd, p0, &fb0, &len0);
    void *m1 = (p1 != p0) ? map_osd_phys(mfd, p1, &fb1, &len1) : NULL;
    if (!fb0 && !fb1) { close(mfd); return; }

    const uint32_t band_y = 208u, band_h = 64u;
    const uint32_t pill_x = 60u, pill_w = 520u;
    const size_t band_bytes = (size_t)band_h * FX3_OSD_W * 2u;
    uint16_t *saved0 = (uint16_t *)malloc(band_bytes);
    uint16_t *saved1 = (uint16_t *)malloc(band_bytes);
    uint16_t *band   = (uint16_t *)malloc(band_bytes);
    if (!saved0 || !saved1 || !band) {
        free(saved0); free(saved1); free(band);
        if (m0) munmap(m0, len0);
        if (m1) munmap(m1, len1);
        close(mfd);
        return;
    }

    if (fb0) memcpy(saved0, fb0 + band_y * FX3_OSD_W, band_bytes);
    if (fb1) memcpy(saved1, fb1 + band_y * FX3_OSD_W, band_bytes);
    memcpy(band, fb0 ? saved0 : saved1, band_bytes);

    /* Render pill background + 3px colored border */
    for (uint32_t y = 0; y < band_h; y++) {
        for (uint32_t x = pill_x; x < pill_x + pill_w; x++) {
            int is_bdr = (y < 3u || y >= band_h - 3u || x < pill_x + 3u || x >= pill_x + pill_w - 3u);
            band[y * FX3_OSD_W + x] = is_bdr ? border_px : 0x111eu;
        }
    }

    /* Render centered 3x-scaled 5x7 crisp white text */
    uint32_t tlen = (uint32_t)strlen(text);
    const uint32_t scale = 3u;
    const uint32_t adv = 6u * scale; /* 18 px per char */
    uint32_t total_w = (tlen > 0u) ? (tlen * adv - scale) : 0u;
    uint32_t tx0 = (total_w < pill_w) ? (pill_x + (pill_w - total_w) / 2u) : (pill_x + 8u);
    uint32_t ty0 = (band_h - 7u * scale) / 2u;
    for (uint32_t i = 0; i < tlen; i++) {
        const uint8_t *g = font5x7_glyph(text[i]);
        uint32_t cx = tx0 + i * adv;
        if (cx + 5u * scale >= pill_x + pill_w - 4u) break;
        for (uint32_t ry = 0; ry < 7u; ry++) {
            for (uint32_t rx = 0; rx < 5u; rx++) {
                if (g[ry] & (0x10u >> rx)) {
                    for (uint32_t sy = 0; sy < scale; sy++)
                        for (uint32_t sx = 0; sx < scale; sx++)
                            band[(ty0 + ry * scale + sy) * FX3_OSD_W + (cx + rx * scale + sx)] = 0xffffu;
                }
            }
        }
    }

    int iters = ms / 5;
    if (iters < 20) iters = 20;
    for (int t = 0; t < iters; t++) {
        if ((t & 7) == 0) {
            uint32_t sm = 0;
            if (im_read_u32(fd_im_ro, im->appfw_base + FX3_APPFW_SYSMODE_OFF, &sm) == 0 &&
                sm == FX3_SYSMODE_MOVIE) break;
        }
        if (fb0) { memcpy(fb0 + band_y * FX3_OSD_W, band, band_bytes); dcache_clean_range(fb0 + band_y * FX3_OSD_W, band_bytes); }
        if (fb1) { memcpy(fb1 + band_y * FX3_OSD_W, band, band_bytes); dcache_clean_range(fb1 + band_y * FX3_OSD_W, band_bytes); }
        usleep(5000u);
    }

    if (fb0) { memcpy(fb0 + band_y * FX3_OSD_W, saved0, band_bytes); dcache_clean_range(fb0 + band_y * FX3_OSD_W, band_bytes); }
    if (fb1) { memcpy(fb1 + band_y * FX3_OSD_W, saved1, band_bytes); dcache_clean_range(fb1 + band_y * FX3_OSD_W, band_bytes); }

    free(saved0); free(saved1); free(band);
    if (m0) munmap(m0, len0);
    if (m1) munmap(m1, len1);
    close(mfd);
}

static void write_status_file(const struct og_im *im, uint32_t sysmode, int c1_val, const char *note) {
    char tmp[128];
    snprintf(tmp, sizeof(tmp), "%s.tmp", OG_STATUS_PATH);
    FILE *fp = fopen(tmp, "w");
    if (!fp) return;
    fprintf(fp,
        "pid=%d im_pid=%d applied=%d cur_mode=%u want_mode=%u dsq=%u(%s) last_rc=%d\n"
        "sysmode=%u c1_count=%d c1_addr0=0x%llx c1_val=%d toggles=%u applies=%u\n"
        "libmpr=0x%llx appfw=0x%llx libobj=0x%llx\n"
        "splash=%s\n"
        "note=%s\n",
        (int)getpid(), im->pid, g_applied_once, g_cur_mode, g_want_mode, g_dsq_idx,
        g_dsq_presets[g_dsq_idx < OG_DSQ_COUNT ? g_dsq_idx : 0u].banner, g_last_rc,
        sysmode, im->c1_count, (unsigned long long)(im->c1_count > 0 ? im->c1_addrs[0] : 0ULL),
        c1_val, g_toggle_count, g_apply_count,
        (unsigned long long)im->libmpr_base, (unsigned long long)im->appfw_base,
        (unsigned long long)im->libobj_base, g_splash_diag, note ? note : "");
    fclose(fp);
    (void)rename(tmp, OG_STATUS_PATH);
}

/* Append one boot-progress line to the RAM-disk trace so a later status check shows exactly how far
 * boot init got (launch -> ram-disk ready -> claim -> libs -> im.elf -> armed). RAM only, cleared by
 * a cold boot; works in the lean flashed daemon too. */
static void boot_mark(const char *stage) {
    int fd = open(OG_BOOT_PATH, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) return;
    (void)write(fd, stage, strlen(stage));
    (void)write(fd, "\n", 1);
    close(fd);
}

/* Start a fresh trace at the very beginning of a boot run (truncate any previous one). */
static void boot_mark_reset(void) {
    int fd = open(OG_BOOT_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) close(fd);
}

/* Is the RAM disk (/tmp_wbshd) mounted and writable yet? At cold boot startBTCore.sh can launch us
 * before tmpfs is mounted, so the claim and every log would silently fail. 1 = writable. */
static int ram_dir_writable(const char *dir) {
    char p[256];
    snprintf(p, sizeof(p), "%s/.og_probe", dir);
    int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return 0;
    close(fd);
    (void)unlink(p);
    return 1;
}

/* Read-only live verification of all 7 hardware subsystems (0 memory/flash writes). Present in
 * BOTH builds: the flashed LEAN daemon must answer --self-check, because the installer's live gate
 * copies it to the exec-capable /tmp_wbshd tmpfs and runs --self-check there (the real boot run
 * path) before writing a single byte to /usr. */
static int run_self_check(void) {
    FILE *fp = fopen(OG_SELFCHECK_PATH, "w");
    if (!fp) return 10;
    fprintf(fp, "opengated self-check start pid=%d euid=%u\n", (int)getpid(), (unsigned)geteuid());

    struct og_libs libs;
    int rc = load_sony_libs(&libs);
    fprintf(fp, "1_libs: rc=%d osal_valloc=%p osal_snd_sync=%p osal_dyn_id=%p\n",
            rc, (void *)libs.osal_valloc, (void *)libs.osal_snd_sync, (void *)libs.osal_dyn_id);
    if (rc != OG_OK) { fclose(fp); return 11; }

    struct og_im im;
    memset(&im, 0, sizeof(im));
    im.pid = find_im_pid();
    fprintf(fp, "2_im_pid: %d\n", im.pid);
    if (im.pid <= 0) { fclose(fp); return 12; }

    rc = find_im_maps(&im);
    fprintf(fp, "3_im_maps: rc=%d libmpr=0x%llx appfw=0x%llx libobj=0x%llx\n",
            rc, (unsigned long long)im.libmpr_base,
            (unsigned long long)im.appfw_base, (unsigned long long)im.libobj_base);
    if (rc != OG_OK) { fclose(fp); return 13; }

    struct og_ctx ctx;
    rc = ctx_open(&ctx, &libs, &im);
    fprintf(fp, "4_ctx_open: rc=%d dmm_phys=0x%llx\n", rc, (unsigned long long)ctx.dmm_phys);
    if (rc != OG_OK) { ctx_close(&ctx); fclose(fp); return 14; }

    uint32_t sysmode = 0xdeadbeefu;
    int sm_ok = (im_read_u32(ctx.fd_im_mem, im.appfw_base + FX3_APPFW_SYSMODE_OFF, &sysmode) == 0);
    int c1_n = find_c1_addrs(ctx.fd_im_mem, &im);
    uint32_t c1_v0 = 0xdeadbeefu;
    if (c1_n > 0) (void)im_read_u32(ctx.fd_im_mem, im.c1_addrs[0], &c1_v0);
    fprintf(fp, "5_im_state: sm_ok=%d sysmode=%u c1_count=%d c1_addr0=0x%llx c1_val0=%u\n",
            sm_ok, sysmode, c1_n,
            (unsigned long long)(c1_n > 0 ? im.c1_addrs[0] : 0ULL), c1_v0);

    /* Verify ALL 38 guards across cpapp-b.bin, av-cam.bin, and libmpr.so (read-only!) */
    uint8_t cur[64];
    int g_ok = 0, g_fail = 0;
    for (uint32_t i = 0; i < FX3_GUARD_COUNT; i++) {
        const struct fx3_guard *g = &FX3_GUARDS[i];
        int r = dom_read(&ctx, g->dom, g->addr, cur, g->len);
        if (r == OG_OK && memcmp(cur, FX3_POOL + g->off, g->len) == 0) g_ok++;
        else g_fail++;
    }
    fprintf(fp, "6_guards: ok=%d/%u fail=%d\n", g_ok, (unsigned)FX3_GUARD_COUNT, g_fail);

    /* Quick 1-pulse Tally LED test (0x6a ON 120ms -> OFF) */
    int led_rc = indctr_set_led(&libs, 0x6a, 1);
    usleep(120000);
    (void)indctr_set_led(&libs, 0x6a, 0);
    fprintf(fp, "7_tally_uipc: rc=%d\n", led_rc);

    ctx_close(&ctx);
    int pass = (sm_ok && c1_n > 0 && g_fail == 0 && g_ok == (int)FX3_GUARD_COUNT && led_rc == 0);
    fprintf(fp, "SELF_CHECK_PASS=%d\n", pass);
    fclose(fp);
    return pass ? 0 : 15;
}

#ifndef OG_LEAN
/* Diagnostic-only entry points (--probe, --ram-apply, --compat-check): compiled OUT of the
 * permanently-flashed LEAN daemon (-DOG_LEAN) so the install/uninstall libs stay under LIB_MAX. The
 * USB test launchers embed the FULL daemon that keeps them; the boot path, --self-check above, and
 * the shared reconcile/dom_write logic are identical in both builds. */

/* --compat-check: READ-ONLY body-compatibility verdict, to share with other FX3/FX3A owners so they
 * can confirm BEFORE installing that their body's live binaries match the exact firmware this insert
 * targets. Writes NOTHING to flash or camera memory. Classifies every guard and every site per
 * feature group (Open Gate / Playback / NR), reads the live get_aspect_ratio words, and prints a
 * clear COMPAT=YES/NO verdict to /tmp_wbshd/opengated_compat.txt. A cold boot clears the RAM daemon. */
static int run_compat_check(void) {
    FILE *fp = fopen(OG_COMPAT_PATH, "w");
    if (!fp) return 10;
    fprintf(fp, "== FX3/FX3A Open-Gate insert COMPATIBILITY CHECK (read-only, 0 writes) ==\n");
    fprintf(fp, "euid=%u\n", (unsigned)geteuid());

    struct og_libs libs;
    int rc = load_sony_libs(&libs);
    fprintf(fp, "sony_libs: rc=%d\n", rc);
    if (rc != OG_OK) { fprintf(fp, "COMPAT=NO reason=sony_libs_unresolved (wrong firmware or not in service mode)\nCOMPAT_CHECK_DONE\n"); fclose(fp); return 11; }

    struct og_im im; memset(&im, 0, sizeof(im));
    im.pid = find_im_pid();
    if (im.pid <= 0) { fprintf(fp, "COMPAT=NO reason=im.elf_not_found\nCOMPAT_CHECK_DONE\n"); fclose(fp); return 12; }
    rc = find_im_maps(&im);
    if (rc != OG_OK) { fprintf(fp, "COMPAT=NO reason=im.elf_maps_unresolved\nCOMPAT_CHECK_DONE\n"); fclose(fp); return 13; }

    struct og_ctx ctx;
    rc = ctx_open(&ctx, &libs, &im);
    fprintf(fp, "coprocessor ctx_open: rc=%d dmm_phys=0x%llx\n", rc, (unsigned long long)ctx.dmm_phys);
    if (rc != OG_OK) { fprintf(fp, "COMPAT=NO reason=coprocessor_unreachable\nCOMPAT_CHECK_DONE\n"); ctx_close(&ctx); fclose(fp); return 14; }

    uint32_t sysmode = 0xffffffffu;
    int sm_ok = (im_read_u32(ctx.fd_im_mem, im.appfw_base + FX3_APPFW_SYSMODE_OFF, &sysmode) == 0);
    int c1_n = find_c1_addrs(ctx.fd_im_mem, &im);
    fprintf(fp, "sysmode_readable=%d sysmode=%u  c1_key=0x%x c1_found=%d\n",
            sm_ok, sysmode, FX3_KEY_CUSTOM1, c1_n);

    uint8_t cur[64];
    int g_ok = 0, g_fail = 0;
    for (uint32_t i = 0; i < FX3_GUARD_COUNT; i++) {
        const struct fx3_guard *g = &FX3_GUARDS[i];
        int r = dom_read(&ctx, g->dom, g->addr, cur, g->len);
        if (r == OG_OK && memcmp(cur, FX3_POOL + g->off, g->len) == 0) g_ok++; else g_fail++;
    }
    fprintf(fp, "guards (firmware fingerprint): ok=%d/%u fail=%d\n", g_ok, (unsigned)FX3_GUARD_COUNT, g_fail);

    int st[4] = {0,0,0,0}, ap[4] = {0,0,0,0}, fo[4] = {0,0,0,0}, er[4] = {0,0,0,0};
    for (uint32_t i = 0; i < FX3_SITE_COUNT; i++) {
        const struct fx3_site *s = &FX3_SITES[i];
        uint8_t grp = (s->grp <= 3) ? s->grp : 0u;
        int r = dom_read(&ctx, s->dom, s->addr, cur, s->len);
        if (r != OG_OK) { er[grp]++; continue; }
        if (memcmp(cur, FX3_POOL + s->old_off, s->len) == 0) st[grp]++;
        else if (memcmp(cur, FX3_POOL + s->new_off, s->len) == 0) ap[grp]++;
        else fo[grp]++;
    }
    static const char *const gname[4] = {"?", "OPEN_GATE(REC)", "PLAYBACK(PB)", "NR_OFF(NR)"};
    int grp_ready[4] = {1,1,1,1};
    for (int g = 1; g <= 3; g++) {
        grp_ready[g] = (fo[g] == 0 && er[g] == 0);
        fprintf(fp, "group %-15s: stock=%d applied=%d foreign=%d read_err=%d -> %s\n",
                gname[g], st[g], ap[g], fo[g], er[g], grp_ready[g] ? "READY" : "NOT-READY");
    }

    struct asp_s { uint32_t off; uint32_t stock; uint32_t patched; const char *what; };
    static const struct asp_s asp[3] = {
        {0x23fbfcu, 0x52821c08u, 0x52814008u, "rows==2560 gate"},
        {0x23fc0cu, 0x32170fe9u, 0x5281e009u, "cols==3840 gate"},
        {0x23fc18u, 0x321f03e9u, 0x52800029u, "return 3:2 code"},
    };
    fprintf(fp, "aspect get_aspect_ratio (returns 3:2 ONLY when a clip is exactly 3840x2560; 16:9 untouched):\n");
    for (int k = 0; k < 3; k++) {
        uint8_t b4[4];
        int r = dom_read(&ctx, DOM_AVCAM_CODE, asp[k].off, b4, 4);
        uint32_t w = (r == OG_OK) ? load_le32(b4) : 0xffffffffu;
        const char *state = (r != OG_OK) ? "read_err"
                          : (w == asp[k].stock)   ? "STOCK(fix off)"
                          : (w == asp[k].patched) ? "PATCHED(fix on)" : "FOREIGN";
        fprintf(fp, "   0x%06x %-16s live=0x%08x -> %s\n", asp[k].off, asp[k].what, w, state);
    }

    ctx_close(&ctx);
    int compat = (sm_ok && c1_n > 0 && g_fail == 0 && grp_ready[1] && grp_ready[2] && grp_ready[3]);
    fprintf(fp, "COMPAT=%s\n", compat ? "YES" : "NO");
    if (!compat)
        fprintf(fp, "reason=guard/group mismatch above (foreign or read_err => firmware differs from this insert's target)\n");
    fprintf(fp, "COMPAT_CHECK_DONE\n");
    fclose(fp);
    return compat ? 0 : 20;
}

/* --probe: READ-ONLY FX3A 2.02 offset validation. Writes NOTHING (no camera writes, no flash,
 * no loader counters). Reuses the daemon's proven coprocessor DMA/UIPC read path (ctx_open +
 * dom_read) to check every guard at the FX3A-corrected coprocessor addresses, dump the two
 * coprocessor-RAM regions, sample the recording sites, and capture the live C1 keycode. Its full
 * report is written to /tmp_wbshd/opengated_probe.txt for the USB launcher to read back. */
#define OG_PROBE_PATH   "/tmp_wbshd/opengated_probe.txt"
#define FX3A_CP_RELOC   0x108000u   /* FX3A 2.02 coprocessor image relocated -0x108000 vs FX3 7.02 */
#define FX3A_CP_MAIN_LO 0x001df000u
#define FX3A_CP_MAIN_HI 0x00e00000u

static int probe_region(uint8_t dom, uint32_t addr) {
    /* 0=cp_main 1=cfg_ram 2=stored_ram 3=avcam 4=libmpr */
    if (dom == DOM_AVCAM || dom == DOM_AVCAM_CODE) return 3;
    if (dom == DOM_LIBMPR) return 4;
    if (dom == DOM_CP_STORED) return 2;
    if (addr >= FX3A_CP_MAIN_LO && addr < FX3A_CP_MAIN_HI) return 0;
    return 1;
}

static int run_probe(void) {
    FILE *fp = fopen(OG_PROBE_PATH, "w");
    if (!fp) return 20;
    fprintf(fp, "FX3A 2.02 READ-ONLY probe (cp_main reloc -0x%x). pid=%d euid=%u\n",
            FX3A_CP_RELOC, (int)getpid(), (unsigned)geteuid());

    struct og_libs libs;
    int rc = load_sony_libs(&libs);
    fprintf(fp, "1_libs: rc=%d\n", rc);
    if (rc != OG_OK) { fclose(fp); return 21; }

    struct og_im im;
    memset(&im, 0, sizeof(im));
    im.pid = find_im_pid();
    if (im.pid <= 0) { fprintf(fp, "2_im: no im.elf\n"); fclose(fp); return 22; }
    rc = find_im_maps(&im);
    fprintf(fp, "2_im: pid=%d maps_rc=%d libmpr=0x%llx appfw=0x%llx libobj=0x%llx\n",
            im.pid, rc, (unsigned long long)im.libmpr_base,
            (unsigned long long)im.appfw_base, (unsigned long long)im.libobj_base);
    if (rc != OG_OK) { fclose(fp); return 23; }

    struct og_ctx ctx;
    rc = ctx_open(&ctx, &libs, &im);
    fprintf(fp, "3_ctx_open(DMM/coproc): rc=%d dmm_phys=0x%llx -> %s\n",
            rc, (unsigned long long)ctx.dmm_phys,
            (rc == OG_OK) ? "coprocessor DMA read path LIVE" : "coproc reads UNAVAILABLE in this mode");
    if (rc != OG_OK) {
        /* CPU-side reads (av-cam /dev/mem, libmpr /proc) still possible; report what we can, no coproc. */
        fprintf(fp, "   (skipping all DOM_CP guard/site checks: need the coprocessor DMA path)\n");
        ctx_close(&ctx);
        fclose(fp);
        return 24;
    }

    uint32_t sysmode = 0xdeadbeefu;
    int sm_ok = (im_read_u32(ctx.fd_im_mem, im.appfw_base + FX3_APPFW_SYSMODE_OFF, &sysmode) == 0);
    fprintf(fp, "4_sysmode: ok=%d value=%u (3==MOVIE; apply only when !=3)\n", sm_ok, sysmode);

    uint8_t cur[64];

    /* The static -0x108000 (file-layout) shift did NOT hold for the live coprocessor DMA address
     * space. Derive the live cp_main delta EMPIRICALLY: for the cp_main guards, try each candidate
     * delta and keep the one with the most stock-byte matches. (deltas: unshifted, -0x108000 file
     * shift, +0x108000, +/-0x80000 as fallbacks.) */
    static const int64_t CP_DELTAS[] = {
        0, -(int64_t)0x108000, (int64_t)0x108000, -(int64_t)0x80000, (int64_t)0x80000,
    };
    const int NDELTA = (int)(sizeof(CP_DELTAS) / sizeof(CP_DELTAS[0]));
    int dmatch[8] = {0,0,0,0,0,0,0,0};
    int cpmain_guards = 0;
    for (uint32_t i = 0; i < FX3_GUARD_COUNT; i++) {
        const struct fx3_guard *g = &FX3_GUARDS[i];
        if (probe_region(g->dom, g->addr) != 0) continue;   /* cp_main only */
        cpmain_guards++;
        for (int di = 0; di < NDELTA; di++) {
            uint32_t a = (uint32_t)((int64_t)g->addr + CP_DELTAS[di]);
            if (dom_read(&ctx, g->dom, a, cur, g->len) == OG_OK &&
                memcmp(cur, FX3_POOL + g->off, g->len) == 0) dmatch[di]++;
        }
    }
    int best = 0;
    for (int di = 1; di < NDELTA; di++) if (dmatch[di] > dmatch[best]) best = di;
    int64_t cp_delta = CP_DELTAS[best];
    fprintf(fp, "5_cp_delta_scan (cp_main guards=%d):", cpmain_guards);
    for (int di = 0; di < NDELTA; di++) {
        int64_t d = CP_DELTAS[di];
        fprintf(fp, " [%s0x%llx]=%d", d < 0 ? "-" : "+",
                (unsigned long long)(d < 0 ? -d : d), dmatch[di]);
    }
    fprintf(fp, "  => BEST delta = %s0x%llx (%d/%d)\n",
            cp_delta < 0 ? "-" : "+", (unsigned long long)(cp_delta < 0 ? -cp_delta : cp_delta),
            dmatch[best], cpmain_guards);

    /* Guards at the winning cp_main delta (RAM regions + av-cam unshifted). */
    int gok[5] = {0,0,0,0,0}, gn[5] = {0,0,0,0,0};
    for (uint32_t i = 0; i < FX3_GUARD_COUNT; i++) {
        const struct fx3_guard *g = &FX3_GUARDS[i];
        int reg = probe_region(g->dom, g->addr);
        uint32_t a = (reg == 0) ? (uint32_t)((int64_t)g->addr + cp_delta) : g->addr;
        int r = dom_read(&ctx, g->dom, a, cur, g->len);
        int ok = (r == OG_OK && memcmp(cur, FX3_POOL + g->off, g->len) == 0);
        gn[reg]++; if (ok) gok[reg]++;
        if (reg == 1) {
            fprintf(fp, "   cfg_ram guard addr=0x%08x len=%u read_rc=%d match=%d\n", a, g->len, r, ok);
        }
    }
    fprintf(fp, "6_guards(best delta): cp_main=%d/%d cfg_ram=%d/%d avcam=%d/%d\n",
            gok[0], gn[0], gok[1], gn[1], gok[3], gn[3]);

    /* Sites: classify each as stock(OLD) / applied(NEW) / foreign, per region, at the winning delta. */
    int s_old[5] = {0,0,0,0,0}, s_new[5] = {0,0,0,0,0}, s_for[5] = {0,0,0,0,0}, s_err[5] = {0,0,0,0,0};
    int foreign_shown = 0;
    for (uint32_t i = 0; i < FX3_SITE_COUNT; i++) {
        const struct fx3_site *s = &FX3_SITES[i];
        int reg = probe_region(s->dom, s->addr);
        uint32_t a = (reg == 0) ? (uint32_t)((int64_t)s->addr + cp_delta) : s->addr;
        int r = dom_read(&ctx, s->dom, a, cur, s->len);
        if (r != OG_OK) { s_err[reg]++; continue; }
        if (memcmp(cur, FX3_POOL + s->old_off, s->len) == 0) s_old[reg]++;
        else if (memcmp(cur, FX3_POOL + s->new_off, s->len) == 0) s_new[reg]++;
        else {
            s_for[reg]++;
            if ((reg == 0 || reg == 2) && foreign_shown < 6) {
                foreign_shown++;
                fprintf(fp, "   FOREIGN %s site addr=0x%08x len=%u got=",
                        reg == 0 ? "cp_main" : "stored_ram", a, s->len);
                for (uint32_t k = 0; k < s->len; k++) fprintf(fp, "%02x", cur[k]);
                fprintf(fp, "\n");
            }
        }
    }
    static const char *rn[5] = {"cp_main", "cfg_ram", "stored_ram", "avcam", "libmpr"};
    for (int reg = 0; reg < 5; reg++) {
        if (gn[reg] == 0 && s_old[reg] + s_new[reg] + s_for[reg] + s_err[reg] == 0) continue;
        fprintf(fp, "7_sites[%-10s]: stock=%d applied=%d foreign=%d read_err=%d\n",
                rn[reg], s_old[reg], s_new[reg], s_for[reg], s_err[reg]);
    }

    /* Full dump of the body-specific stored-rec region (DOM_CP_STORED): every site's live 2.02
     * bytes, so the FX3A open-gate values can be derived (new_2.02 = live_old + 7.02 delta). */
    fprintf(fp, "7b_stored_dump (addr len live2.02):\n");
    for (uint32_t i = 0; i < FX3_SITE_COUNT; i++) {
        const struct fx3_site *s = &FX3_SITES[i];
        if (s->dom != DOM_CP_STORED) continue;
        int r = dom_read(&ctx, s->dom, s->addr, cur, s->len);
        fprintf(fp, "   0x%08x len=%u live=", s->addr, s->len);
        if (r == OG_OK) { for (uint32_t k = 0; k < s->len; k++) fprintf(fp, "%02x", cur[k]); }
        else fprintf(fp, "read_err%d", r);
        fprintf(fp, "\n");
    }

    /* C1: the InfraInput offset is confirmed; report the daemon's keycode 0x66 presence. */
    int c1 = find_c1_addrs(ctx.fd_im_mem, &im);
    uint32_t c1v = 0xffffffffu;
    if (c1 > 0) (void)im_read_u32(ctx.fd_im_mem, im.c1_addrs[0], &c1v);
    fprintf(fp, "8_c1: key=0x%x count=%d addr0=0x%llx val0=%u\n",
            FX3_KEY_CUSTOM1, c1, (unsigned long long)(c1 > 0 ? im.c1_addrs[0] : 0ULL), c1v);

    /* Snapshot EVERY key's value slot (addr + baseline), then watch for CHANGES during the hold
     * window. Change-based (not value==1), so resting states don't create false C1 candidates. */
    {
        static uint64_t vaddr[1024];
        static uint32_t vkey[1024];
        static uint32_t vbase[1024];
        int nv = 0;
        uint32_t keys[96]; int nk = 0;
        uint64_t infra = 0, node = 0;
        if (im_read_u64(ctx.fd_im_mem, im.libobj_base + FX3_LIBOBJ_INFRA_PTR_OFF, &infra) == 0 &&
            infra >= 0x10000ULL && im_read_u64(ctx.fd_im_mem, infra + 0xf0ULL, &node) == 0) {
            for (int hop = 0; hop < 64 && node >= 0x10000ULL; hop++) {
                uint32_t cnt = 0; uint64_t arr = 0, next = 0;
                if (im_read_u64(ctx.fd_im_mem, node + 0x00ULL, &next) != 0) break;
                if (im_read_u32(ctx.fd_im_mem, node + 0x40ULL, &cnt) != 0) break;
                if (im_read_u64(ctx.fd_im_mem, node + 0x48ULL, &arr) != 0) break;
                if (cnt > 0 && cnt <= 4096 && arr >= 0x10000ULL) {
                    for (uint32_t j = 0; j < cnt; j++) {
                        uint64_t ka = arr + (uint64_t)j * 0x50ULL;
                        uint32_t kc = 0, val = 0;
                        if (im_read_u32(ctx.fd_im_mem, ka + 0x04ULL, &kc) != 0) break;
                        (void)im_read_u32(ctx.fd_im_mem, ka + 0x14ULL, &val);
                        int seen = 0;
                        for (int t = 0; t < nk; t++) if (keys[t] == kc) { seen = 1; break; }
                        if (!seen && nk < 96) keys[nk++] = kc;
                        if (nv < 1024) { vaddr[nv] = ka + 0x14ULL; vkey[nv] = kc; vbase[nv] = val; nv++; }
                    }
                }
                node = next;
            }
        }
        fprintf(fp, "9_infra_keys(%d distinct):", nk);
        for (int t = 0; t < nk; t++) fprintf(fp, " 0x%x", keys[t]);
        fprintf(fp, "\n");

        fprintf(fp, "10_press_capture: snapshot %d key slots (optional: 0x66 already confirmed)...\n", nv);
        fflush(fp);
        int changed = 0;
        for (int t = 0; t < 30 && changed < 24; t++) {   /* ~3 s window */
            for (int k = 0; k < nv; k++) {
                uint32_t v = 0;
                if (im_read_u32(ctx.fd_im_mem, vaddr[k], &v) == 0 && v != vbase[k]) {
                    fprintf(fp, "   CHANGED key=0x%x  %u -> %u%s\n", vkey[k], vbase[k], v,
                            (vkey[k] == FX3_KEY_CUSTOM1) ? "   <== this is daemon C1 (0x66)" : "   <== CANDIDATE C1 keycode");
                    vbase[k] = v;
                    changed++;
                    fflush(fp);
                }
            }
            usleep(100000u);
        }
        if (changed == 0)
            fprintf(fp, "   (no key value changed during the window -- was C1 held? buttons may be inert in USB mode)\n");
    }

    ctx_close(&ctx);
    fprintf(fp, "PROBE_COMPLETE\n");   /* completion marker the USB launcher polls for */
    fclose(fp);
    return 0;
}

/* --ram-apply: TRANSIENT, RAM-only open-gate apply TEST (reversible, zero flash). Replicates the
 * kit's working apply EXACTLY: the SAME five step libraries in the SAME order
 *   L5 (sensor, ogsq_fx3_v2) -> L16 (output size, outsz2560) -> L19 (encoder, ogfile2560_hs_s_v3)
 *   -> S16 (rear screen / de-squeeze, lcd32dsq) -> I19 (XAVC S-I, ogfilesi2560_v2)
 * applied in ONE session after the read-only guard check, writing each site's open-gate NEW bytes
 * to the live coprocessor + av-cam + libmpr. The ONLY addition over the kit is read-only
 * instrumentation: after each step the daemon re-reads im.elf sysmode + one coprocessor guard to
 * confirm the camera is still responsive, and flushes the report, so if a step destabilises the
 * body we learn WHICH one in a single run. No loader claim, no A-E counters, no flash, no persist.
 * Reads sites at s->addr (the probe proved the live cp delta is +0x0). Refuses in Movie mode. On
 * any write failure, or if a liveness check fails, it rolls back every site it touched this run.
 * max_step limits the apply to steps 1..max_step (default STEP_MAX = all), for isolating a step.
 * Report -> OG_RAMAPPLY_PATH. */
#define OG_RAMAPPLY_PATH "/tmp_wbshd/opengated_ramapply.txt"

static const char *ra_step_name(int step) {
    switch (step) {
        case STEP_L5:  return "L5(sensor)";
        case STEP_L16: return "L16(out-size)";
        case STEP_L19: return "L19(encoder)";
        case STEP_S16: return "S16(rear-screen)";
        case STEP_I19: return "I19(XAVC-S-I)";
        default:       return "?";
    }
}

/* Read-only liveness probe: im.elf sysmode must still read, and the coprocessor DMA must still
 * answer a guard read. Returns 1 if both respond, 0 if either stopped (im.elf or coprocessor died). */
static int ra_liveness(struct og_ctx *ctx, const struct og_im *im) {
    uint32_t sm = 0xdeadbeefu;
    if (im_read_u32(ctx->fd_im_mem, im->appfw_base + FX3_APPFW_SYSMODE_OFF, &sm) != 0) return 0;
    if (sm == 0xdeadbeefu) return 0;
    if (FX3_GUARD_COUNT > 0) {
        uint8_t buf[64];
        const struct fx3_guard *g = &FX3_GUARDS[0];
        if (dom_read(ctx, g->dom, g->addr, buf, g->len) != OG_OK) return 0;
    }
    return 1;
}

static uint8_t  g_ra_save[FX3_SITE_COUNT][24];
static uint16_t g_ra_touch[FX3_SITE_COUNT];

static int run_ram_apply(int max_step) {
    if (max_step < STEP_L5)  max_step = STEP_MAX;
    if (max_step > STEP_MAX) max_step = STEP_MAX;
    FILE *fp = fopen(OG_RAMAPPLY_PATH, "w");
    if (!fp) return 30;
    fprintf(fp, "FX3A 2.02 RAM-ONLY open-gate APPLY TEST  pid=%d euid=%u\n",
            (int)getpid(), (unsigned)geteuid());
    fprintf(fp, "(faithful kit replica: L5->L16->L19->S16->I19, in order, one session; up to step %s)\n",
            ra_step_name(max_step));
    fprintf(fp, "(reversible, zero flash: coprocessor/im.elf RAM writes persist until a cold boot)\n");

    struct og_libs libs;
    int rc = load_sony_libs(&libs);
    fprintf(fp, "1_libs: rc=%d\n", rc);
    if (rc != OG_OK) { fclose(fp); return 31; }

    struct og_im im;
    memset(&im, 0, sizeof(im));
    im.pid = find_im_pid();
    if (im.pid <= 0) { fprintf(fp, "2_im: no im.elf\n"); fclose(fp); return 32; }
    rc = find_im_maps(&im);
    fprintf(fp, "2_im: pid=%d maps_rc=%d libmpr=0x%llx appfw=0x%llx libobj=0x%llx\n",
            im.pid, rc, (unsigned long long)im.libmpr_base,
            (unsigned long long)im.appfw_base, (unsigned long long)im.libobj_base);
    if (rc != OG_OK) { fclose(fp); return 33; }

    struct og_ctx ctx;
    rc = ctx_open(&ctx, &libs, &im);
    fprintf(fp, "3_ctx_open(DMM/coproc): rc=%d dmm_phys=0x%llx\n",
            rc, (unsigned long long)ctx.dmm_phys);
    if (rc != OG_OK) { ctx_close(&ctx); fclose(fp); return 34; }

    uint32_t sysmode = FX3_SYSMODE_MOVIE;
    int sm_ok = (im_read_u32(ctx.fd_im_mem, im.appfw_base + FX3_APPFW_SYSMODE_OFF, &sysmode) == 0);
    fprintf(fp, "4_sysmode: ok=%d value=%u\n", sm_ok, sysmode);
    if (!sm_ok || sysmode == FX3_SYSMODE_MOVIE) {
        fprintf(fp, "!! ABORT: in Movie mode (or sysmode unreadable); cannot write coprocessor tables now\n");
        fprintf(fp, "RAMAPPLY_COMPLETE\n");
        ctx_close(&ctx); fclose(fp); return 35;
    }

    /* Guards: every one must be stock, exactly like reconcile(). Abort WITHOUT writing if any fails. */
    uint8_t cur[64];
    int g_bad = 0;
    for (uint32_t i = 0; i < FX3_GUARD_COUNT; i++) {
        const struct fx3_guard *g = &FX3_GUARDS[i];
        rc = dom_read(&ctx, g->dom, g->addr, cur, g->len);
        if (rc != OG_OK || memcmp(cur, FX3_POOL + g->off, g->len) != 0) {
            g_bad++;
            if (g_bad <= 4)
                fprintf(fp, "   GUARD FAIL dom=%u addr=0x%08x len=%u rc=%d\n", g->dom, g->addr, g->len, rc);
        }
    }
    fprintf(fp, "5_guards: fail=%d/%u\n", g_bad, (unsigned)FX3_GUARD_COUNT);
    if (g_bad != 0) {
        fprintf(fp, "!! ABORT: guard mismatch; nothing written\n");
        fprintf(fp, "RAMAPPLY_COMPLETE\n");
        ctx_close(&ctx); fclose(fp); return 36;
    }
    fflush(fp);

    /* Staged apply: step by step, in kit order. Each site: stock -> NEW; already-open -> skip;
     * foreign -> safety abort + rollback. Track every touched site for rollback. */
    static const char *rn[5] = {"cp_main", "cfg_ram", "stored_ram", "avcam", "libmpr"};
    int wr[5] = {0,0,0,0,0}, already[5] = {0,0,0,0,0};
    uint32_t n_touched = 0;
    int write_fail = 0, crashed_after = 0;

    /* L5's stored drive-parameter records (resolved via the live pointer chain; see l5_* above). */
    struct l5_rec_loc l5loc; memset(&l5loc, 0, sizeof(l5loc));
    static uint8_t l5save[N_RECS][L5_REC];
    int l5_written[N_RECS]; for (uint32_t r = 0; r < N_RECS; r++) l5_written[r] = 0;
    int l5_recs_done = 0;

    for (int step = STEP_L5; step <= max_step && !write_fail; step++) {
        int step_wrote = 0, step_already = 0, step_sites = 0;

        /* Before L5's cells: resolve the stored records exactly as the kit's L5 does. If the chain
         * leads nowhere or no single timing variant fits, the kit writes NOTHING -> we abort L5. */
        if (step == STEP_L5) {
            int fr = l5_resolve_records(&ctx, &l5loc);
            if (fr == 1) {
                fprintf(fp, "!! L5 stored records not found where the pointers lead "
                            "(IMAGER=0x%08x +0x%x); nothing written\n", L5_IMAGER, L5_CTRL_DRVPARAM);
                write_fail = 1; break;
            }
            if (fr == 2) {
                fprintf(fp, "!! L5 stored records hold neither timing variant (NTSC/PAL) throughout; "
                            "nothing written\n");
                write_fail = 1; break;
            }
            fprintf(fp, "   L5 records: variant=%s  0x820@0x%08x  0x8c0@0x%08x\n",
                    l5loc.variant == 0 ? "NTSC" : "PAL", l5loc.addr[0], l5loc.addr[1]);
            fflush(fp);
        }

        for (uint32_t i = 0; i < FX3_SITE_COUNT && !write_fail; i++) {
            const struct fx3_site *s = &FX3_SITES[i];
            if ((int)s->step != step) continue;
            step_sites++;
            int reg = probe_region(s->dom, s->addr);
            const uint8_t *oldb = FX3_POOL + s->old_off;
            const uint8_t *newb = FX3_POOL + s->new_off;
            rc = dom_read(&ctx, s->dom, s->addr, cur, s->len);
            if (rc != OG_OK) {
                fprintf(fp, "!! read_err step=%s dom=%u addr=0x%08x rc=%d -> abort\n",
                        ra_step_name(step), s->dom, s->addr, rc);
                write_fail = 1; break;
            }
            if (memcmp(cur, newb, s->len) == 0) { already[reg]++; step_already++; continue; }
            if (memcmp(cur, oldb, s->len) != 0) {
                fprintf(fp, "!! FOREIGN step=%s dom=%u addr=0x%08x (neither stock nor open) -> abort\n",
                        ra_step_name(step), s->dom, s->addr);
                write_fail = 1; break;
            }
            memcpy(g_ra_save[n_touched], cur, s->len);   /* original bytes for rollback */
            g_ra_touch[n_touched] = (uint16_t)i;
            rc = dom_write_verify(&ctx, s->dom, s->addr, newb, s->len);
            if (rc != OG_OK) {
                fprintf(fp, "!! WRITE FAIL step=%s dom=%u addr=0x%08x len=%u rc=%d -> rolling back\n",
                        ra_step_name(step), s->dom, s->addr, s->len, rc);
                /* the failed site is not yet counted in n_touched, so restore it here (a partial
                 * 64-byte line may be half-written) before the ordered rollback below. */
                (void)dom_write_verify(&ctx, s->dom, s->addr, oldb, s->len);
                write_fail = 1; break;
            }
            wr[reg]++; step_wrote++; n_touched++;
        }
        if (write_fail) break;

        /* L5, after its cells: write the two stored records (open-gate NEW design bytes, run-time
         * bytes preserved), exactly as the kit's L5 does in the same pass. */
        if (step == STEP_L5) {
            for (uint32_t r = 0; r < N_RECS && !write_fail; r++) {
                rc = l5_write_record(&ctx, &l5loc, r, 1 /*new*/, l5save[r]);
                if (rc != OG_OK) {
                    fprintf(fp, "!! L5 record write FAIL mode=%s addr=0x%08x rc=%d -> rolling back\n",
                            r == 0 ? "0x820" : "0x8c0", l5loc.addr[r], rc);
                    /* l5save[r] already holds record r's pre-write bytes; restore the failed record
                     * too (it is not flagged in l5_written[], so the rollback below would skip it). */
                    (void)l5_restore_record(&ctx, &l5loc, r, l5save[r]);
                    write_fail = 1; break;
                }
                l5_written[r] = 1; step_wrote++;
            }
            l5_recs_done = 1;
            if (write_fail) break;
        }

        fprintf(fp, "STEP %-14s sites=%d wrote=%d already_open=%d (cumulative touched=%u)\n",
                ra_step_name(step), step_sites, step_wrote, step_already, (unsigned)n_touched);
        fflush(fp);
        /* read-only liveness check AFTER this step's writes settle */
        usleep(250 * 1000);
        if (!ra_liveness(&ctx, &im)) {
            fprintf(fp, "!! LIVENESS FAIL after %s: im.elf/coprocessor stopped responding.\n",
                    ra_step_name(step));
            fprintf(fp, "   -> This step destabilised the camera. Rolling back what is still reachable.\n");
            crashed_after = step; write_fail = 1; break;
        }
        fprintf(fp, "   liveness OK after %s (sysmode + coprocessor responsive)\n", ra_step_name(step));
        fflush(fp);
    }

    if (write_fail) {
        int rb_bad = 0;
        (void)l5_recs_done;
        for (uint32_t r = 0; r < N_RECS; r++)                 /* restore any stored record first */
            if (l5_written[r] && l5_restore_record(&ctx, &l5loc, r, l5save[r]) != OG_OK) rb_bad++;
        for (int32_t k = (int32_t)n_touched - 1; k >= 0; k--) {
            const struct fx3_site *rs = &FX3_SITES[g_ra_touch[k]];
            if (dom_write_verify(&ctx, rs->dom, rs->addr, g_ra_save[k], rs->len) != OG_OK) rb_bad++;
        }
        fprintf(fp, "6_ROLLED_BACK %u sites + %d record(s) (restore_fail=%d). %s\n",
                n_touched, l5_written[0] + l5_written[1], rb_bad,
                rb_bad ? "COLD BOOT (battery out ~10s) to be safe"
                       : "camera returned to its pre-test state");
        if (crashed_after)
            fprintf(fp, "   CULPRIT STEP = %s (apply got through the earlier steps; this one broke it)\n",
                    ra_step_name(crashed_after));
        fprintf(fp, "OUTCOME: RAMAPPLY_ABORTED\nRAMAPPLY_COMPLETE\n");
        ctx_close(&ctx); fclose(fp); return 37;
    }

    for (int reg = 0; reg < 5; reg++) {
        if (wr[reg] + already[reg] == 0) continue;
        fprintf(fp, "6_region[%-10s]: wrote=%d already_open=%d\n", rn[reg], wr[reg], already[reg]);
    }
    fprintf(fp, "7_total: wrote=%u sites across steps L5..%s\n",
            (unsigned)n_touched, ra_step_name(max_step));
    ctx_close(&ctx);

    fprintf(fp, ">> Now UNPLUG USB and switch the camera to Movie mode. Look for the taller open-gate\n"
                ">> frame (3:2 / full-height, rear screen de-squeezed). Cold boot (battery out ~10s) reverts.\n");
    fprintf(fp, "OUTCOME: RAMAPPLY_DONE\nRAMAPPLY_COMPLETE\n");
    fclose(fp);
    return 0;
}
#endif /* !OG_LEAN */

static void daemonize(void) {
    pid_t p = fork();
    if (p < 0) _exit(1);
    if (p > 0) _exit(0);
    (void)setsid();
    p = fork();
    if (p < 0) _exit(1);
    if (p > 0) _exit(0);
    (void)chdir("/");
    int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
        (void)dup2(devnull, 0);
        (void)dup2(devnull, 1);
        (void)dup2(devnull, 2);
        if (devnull > 2) close(devnull);
    }
}

/* A-E anti-brick gate config: persistent settings partition, RAM disk, the loader binary. */
static const struct og_safety_cfg OG_CFG = { "/setting", "/tmp_wbshd", "/setting/opengated" };

/* Rule A input: is any SD/CFexpress card mounted right now? (never counts /setting, a vfat too) */
/* Read-only probe of a raw card block device. 1 if a card is present and its first sector reads.
 * On this body the removable card is NOT auto-mounted (im.elf uses the raw device) and -- verified
 * live on the FX3A 2.02 -- it enumerates as an NVMe device (/dev/nvme0n1p1), CFexpress being
 * NVMe-over-PCIe; SD may appear as mmc*. Strictly O_RDONLY (SAFETY.md s1 "Read anything"); the device
 * is NEVER opened for writing (s2). One sector is read and discarded, so no footage is retained. */
static int card_dev_readable(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    unsigned char sec[512];
    int64_t n = read(fd, sec, sizeof(sec));
    close(fd);
    return (n > 0) ? 1 : 0;
}

/* Is this /proc/partitions device name a removable card slot? The card shows as nvme0n1[p1]
 * (CFexpress/NVMe) or mmc-prefixed (SD). Internal flash (pnflasha, cnflasha, nflasha, ram) is
 * NOT a card and is excluded by the nvme/mmc name test below. */
static int name_is_card(const char *n) {
    if (n[0] == 'm' && n[1] == 'm' && n[2] == 'c') return 1;                 /* mmc* (SD) */
    for (int i = 0; n[i] && n[i+1] && n[i+2] && n[i+3]; i++)
        if (n[i]=='n' && n[i+1]=='v' && n[i+2]=='m' && n[i+3]=='e') return 1; /* nvme* (CFexpress) */
    return 0;
}

/* /proc/partitions lists the card's block device with a real (>1 MiB) size when a card is inserted.
 * Read-only proc; touches no footage. */
static int card_in_partitions(void) {
    FILE *pf = fopen("/proc/partitions", "r");
    if (!pf) return 0;
    char line[256];
    int found = 0;
    while (fgets(line, sizeof(line), pf)) {
        unsigned long major = 0, minor = 0, blocks = 0;
        char name[64] = {0};
        if (sscanf(line, "%lu %lu %lu %63s", &major, &minor, &blocks, name) == 4) {
            if (blocks > 1024UL && name_is_card(name)) { found = 1; break; }
        }
    }
    fclose(pf);
    return found;
}

/* "card" = the removable slot medium, detected by the signals that actually work on this body.
 * Order: /proc/partitions (no footage touched) -> raw-device read probe -> legacy mount scan.
 * g_card_diag records which signal fired, for the boot card-probe log. */
static char g_card_diag[192] = {0};

static int card_present(void) {
    if (card_in_partitions()) { snprintf(g_card_diag, sizeof(g_card_diag), "partitions=1"); return 1; }

    int nv1 = card_dev_readable("/dev/nvme0n1p1"), nv0 = card_dev_readable("/dev/nvme0n1");
    int mb1 = card_dev_readable("/dev/mmcb1"),      ma1 = card_dev_readable("/dev/mmca1");
    if (nv1 || nv0 || mb1 || ma1) {
        snprintf(g_card_diag, sizeof(g_card_diag),
                 "partitions=0 dev:nvme0n1p1=%d nvme0n1=%d mmcb1=%d mmca1=%d", nv1, nv0, mb1, ma1);
        return 1;
    }

    int mnt_hit = 0;
    FILE *mf = fopen("/proc/mounts", "r");
    if (mf) {
        char line[512];
        while (fgets(line, sizeof(line), mf)) {
            char dev[128], mnt[192], fstype[64];
            if (sscanf(line, "%127s %191s %63s", dev, mnt, fstype) == 3) {
                if (strncmp(dev, "/dev/mmc", 8) == 0 || strncmp(dev, "/dev/nvme", 9) == 0 ||
                    strncmp(mnt, "/image_ms", 9) == 0 || strncmp(mnt, "/mnt/sd", 7) == 0) { mnt_hit = 1; break; }
            }
        }
        fclose(mf);
    }
    snprintf(g_card_diag, sizeof(g_card_diag),
             "partitions=0 dev:nvme0n1p1=%d nvme0n1=%d mmcb1=%d mmca1=%d mount=%d", nv1, nv0, mb1, ma1, mnt_hit);
    return mnt_hit;
}

/* Boot diagnostic: record the live card-detection signals + /proc/partitions to a RAM-disk log the
 * read-only status kit can read back, so a misdetection can be seen rather than guessed. */
static void dump_card_probe(int present) {
    FILE *fp = fopen("/tmp_wbshd/card_probe.log", "w");
    if (!fp) return;
    fprintf(fp, "card_present=%d (%s)\n", present, g_card_diag);
    FILE *pf = fopen("/proc/partitions", "r");
    if (pf) {
        char line[256];
        fprintf(fp, "--- /proc/partitions ---\n");
        while (fgets(line, sizeof(line), pf)) fputs(line, fp);
        fclose(pf);
    }
    fclose(fp);
}

/* Rule B: note one crash-attempt per boot, just before the first camera write. 0 ok; <0 => remove. */
static int ae_pre_write(uint32_t tick, int im_pid) {
    if (g_ram_test) return 0;   /* RAM-test: no loader counters, no flash writes */
    if (g_ae_noted) return 0;
    if (og_note_attempt(&OG_CFG) < 0) return -1;
    g_ae_noted = 1;
    g_note_tick = tick;         /* Rule B countdown starts at the write, not at the last apply */
    g_note_im_pid = im_pid;     /* and is tied to the im.elf that was alive for this write */
    return 0;
}

/* /proc/snsc_boot_time counts time since the CURRENT boot and RESETS on every boot, INCLUDING a warm
 * hibernation resume (hardware-proven: the libIMDB slot-51 GetVersion_res fires at ~400 ms into every
 * warm boot per this exact file). The daemon process survives the resume (it is restored from the
 * nflasha5 snapshot and keeps running), so a BACKWARDS jump in this value is a reliable "we just
 * resumed" signal -- even when im.elf kept its pid and the open-gate RAM patch survived in the
 * snapshot (the case the im.elf-restart check below cannot see). Returns the value, or -1.0. */
static long long read_boot_time(void) {
    int fd = open("/proc/snsc_boot_time", O_RDONLY);
    if (fd < 0) return -1;
    char buf[64];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = 0;
    /* Parse the leading integer part only (digits up to a '.' or space) -- no libc float parsing. */
    long long v = 0; int seen = 0;
    for (ssize_t i = 0; i < n; i++) {
        char c = buf[i];
        if (c >= '0' && c <= '9') { v = v * 10 + (c - '0'); seen = 1; }
        else if (seen) break;
        else if (c == ' ' || c == '\t' || c == '\n' || c == '\r') continue;
        else break;
    }
    return seen ? v : -1;
}

int main(int argc, char **argv) {
    /* Minimal exec canary (BOTH builds): proves this binary can be execve'd from whatever
     * filesystem it currently lives on. Writes "EXEC_OK ..." to argv[2] and exits 0 -- no boot
     * claim, no Sony libs, no /proc/mem, no camera or flash writes. Used by probe.c (to test
     * /setting vs /tmp_wbshd) and conceptually by the installer gate to prove the runtime FS is
     * exec-capable before anything is wired. */
    if (argc >= 3 && strcmp(argv[1], "--exec-probe") == 0) {
        int fd = open(argv[2], O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            char line[80];
            int L = snprintf(line, sizeof(line), "EXEC_OK euid=%u pid=%d\n",
                             (unsigned)geteuid(), (int)getpid());
            if (L > 0) (void)write(fd, line, (size_t)L);
            close(fd);
        }
        return 0;
    }

    /* --self-check: read-only 7-subsystem live verification. Present in BOTH builds (see run_self_check
     * above): the installer's live gate copies the flashed lean daemon to /tmp_wbshd and runs it there. */
    if (argc >= 2 && strcmp(argv[1], "--self-check") == 0) {
        return run_self_check();
    }

#ifndef OG_LEAN
    if (argc >= 2 && strcmp(argv[1], "--compat-check") == 0) {
        return run_compat_check();  /* read-only body-compatibility verdict; writes nothing */
    }

    if (argc >= 2 && strcmp(argv[1], "--probe") == 0) {
        return run_probe();   /* read-only FX3A 2.02 offset validation; writes nothing */
    }

    if (argc >= 2 && strcmp(argv[1], "--ram-apply") == 0) {
        /* transient RAM-only open-gate apply TEST (reversible, zero flash). Faithful kit replica:
         * applies L5->L16->L19->S16->I19 in order, one session, with per-step liveness checks.
         * argv[2]: optional step limit 1..5 (default 5 = full apply). 1=L5 only, 2=+L16, 3=+L19,
         * 4=+S16, 5=+I19; used to isolate a step if the full apply destabilises the body. */
        int max_step = STEP_MAX;
        if (argc >= 3 && argv[2][0] >= '1' && argv[2][0] <= '5') max_step = argv[2][0] - '0';
        return run_ram_apply(max_step);
    }
#endif /* !OG_LEAN */

    /* --ram-test: transient, RAM-only, foreground. No flash writes, no loader-rule counters, no
     * self-install. Applies open gate to the live im.elf process + av-cam.bin via /dev/mem, watches
     * C1, and on Ctrl-C / SIGTERM restores stock bytes and exits. Reversible; cold boot also clears. */
    g_ram_test = (argc >= 2 && strcmp(argv[1], "--ram-test") == 0);

    int from_fserr = (argc >= 2 && strcmp(argv[1], "--from-fserr") == 0);

    /* SINGLE-INSTANCE (slot-51 launch path): the libIMDB slot-51 shim re-execs us on GetVersion_init
     * (cold boot) AND GetVersion_res (every warm boot). On a warm boot the previous daemon process is
     * resumed from the nflasha5 snapshot and is still alive, so the shim's launch must be a clean
     * no-op. A lifetime advisory flock on /setting is robust regardless of RAM-disk/snapshot state:
     * the kernel releases it automatically when the holder dies, so a stale lock never blocks a real
     * relaunch. Scoped to --from-fserr only: RAM test (foreground, user-initiated) must not write
     * flash and is never double-launched. Held for the process lifetime (fd intentionally kept open). */
    if (from_fserr) {
        int lock_fd = open("/setting/opengated.lock", O_WRONLY | O_CREAT, 0600);
        if (lock_fd >= 0 && flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
            _exit(0);   /* another daemon already holds the camera: benign duplicate, exit silently */
        }
        /* lock_fd deliberately left open: the lock is held until this process exits. */
    }

    /* DIAG: on the real boot/daemon run (never in RAM test -- that must not write flash) start a
     * fresh trace on /setting and record progress, so a USB status read sees exactly how far boot
     * init got even if /tmp_wbshd was wiped by the service-mode switch. */
    if (!g_ram_test) { boot_mark_reset(); boot_mark("exec"); }

    if (from_fserr) {
        boot_mark("pre_daemonize");
        daemonize();
        boot_mark("post_daemonize");
    }

    /* V5.3: at a cold boot startBTCore.sh can launch us BEFORE the RAM disk (/tmp_wbshd) is mounted,
     * so the Rule-D claim and every log would silently fail and we'd race the camera app and lose.
     * Wait (bounded) for the RAM disk to appear first, so the claim and all tracing actually land. */
    if (!g_ram_test) {
        for (int t = 0; t < 300 && !ram_dir_writable(OG_CFG.ram_dir); t++) usleep(200000); /* <=60s */
    }
    boot_mark("launch");

    /* Rule D (SAFETY.md): one helper per boot, by a claim only one program can win -- an
     * O_CREAT|O_EXCL file on the RAM disk, never a clock/uptime/count comparison. On a warm
     * hibernation resume the snapshotted daemon keeps running and this relaunch correctly loses.
     * The RAM-test path is the USB-kit-exempt "ordinary kit": it skips the claim so it can be
     * started and stopped repeatably by hand, and never writes a loader counter. */
    if (!g_ram_test && og_claim_boot(&OG_CFG) != OG_CLAIM_WON) {
        boot_mark("claim_lost");
        return 0; /* another helper already owns this boot */
    }
    boot_mark("claimed");

    signal(SIGPIPE, SIG_IGN);
    signal(SIGHUP, SIG_IGN);
    if (g_ram_test) {
        signal(SIGINT, ram_test_signal);
        signal(SIGTERM, ram_test_signal);
    }

    /* Wait briefly for post-hibernation resume to finish settling */
    if (from_fserr) usleep(1000000);

    /* Drop stale nflasha5 dentry/inode cache once on wake so /usr reflects on-disk files cleanly */
    {
        int dcfd = open("/proc/sys/vm/drop_caches", O_WRONLY);
        if (dcfd >= 0) { (void)write(dcfd, "3\n", 2); close(dcfd); }
    }

    /* V5.3: be patient at a cold boot -- we are launched early and must WIN the race against the
     * camera app coming up, not give up after a few seconds (that was why C1 did nothing once the
     * boot timing shifted). The daemon only polls quietly while it waits, applies nothing, and exits
     * cleanly if the app genuinely never appears, so a long wait is safe. */
    struct og_libs libs;
    for (int tries = 0; tries < 300; tries++) {   /* <=60 s for the Sony libs to be loadable */
        if (load_sony_libs(&libs) == OG_OK) break;
        usleep(200000);
    }
    if (!libs.osal_valloc || !libs.osal_dyn_id) { boot_mark("giveup_libs"); return 2; }
    boot_mark("libs_ok");

    struct og_im im;
    memset(&im, 0, sizeof(im));
    for (int tries = 0; tries < 900; tries++) {   /* <=180 s for im.elf (the camera app) to start */
        im.pid = find_im_pid();
        if (im.pid > 0 && find_im_maps(&im) == OG_OK) break;
        usleep(200000);
    }
    if (im.pid <= 0 || !im.libmpr_base) { boot_mark("giveup_im"); return 3; }
    boot_mark("im_ok");

    char mem_path[64];
    snprintf(mem_path, sizeof(mem_path), "/proc/%d/mem", im.pid);
    int fd_im_ro = open(mem_path, O_RDONLY);
    if (fd_im_ro < 0) return 4;
    int fd_devmem_ro = open("/dev/mem", O_RDONLY);

    /* Boot NORMAL (stock 16:9): the loader applies NOTHING at power-on. Open gate is turned on only
     * by a C1 long-hold in Photo mode (see the toggle below); a reboot always returns to normal. An
     * SD override card (OPENGATE.*) can still force a mode for that one boot. */
    uint32_t boot_mode = OG_MODE_OFF;
    int has_override = check_override(&boot_mode);
    boot_mark(has_override ? "override=1" : "override=0");
    /* V5.2: de-squeeze fully disabled. g_dsq_idx stays 0 forever -- we never load a saved ratio
     * (a stale /setting/open_gate_dsq.dat is ignored) and never apply any stretch on open-gate
     * entry. This removes the "enter open gate -> magenta frame -> power-off" crash caused by a
     * leftover de-squeeze ratio being written on top of the 3:2 crop. Use the camera's own native
     * anamorphic de-squeeze display for anamorphic lenses. */
    g_dsq_idx = 0u;
    g_want_mode = boot_mode;
    write_status_file(&im, 99, 0, "boot_ready_normal");

    /* Rules A/B/C (SAFETY.md), in Rule-E order: read the counters and decide BEFORE any apply.
     * RAM-test is the USB-kit-exempt transient path -- it never installs itself, so the
     * self-removal / crash-counter gate does not apply and is skipped entirely. */
    if (!g_ram_test) {
        int card = card_present();
        dump_card_probe(card);               /* record live card signals BEFORE the gate decides */
        boot_mark(card ? "card=yes" : "card=no");
        int ae = og_safety_gate(&OG_CFG, card);
        if (ae == OG_ACT_REMOVE) {
            og_remove_self(&OG_CFG);                 /* unlink /setting/opengated: next boot is stock */
            write_status_file(&im, 99, 0, "ae_self_remove");
            return 0;
        }
        if (ae == OG_ACT_RUN_STOCK) {
            g_ae_inert = 1;                          /* first no-card boot: apply nothing, stay installed */
            g_want_mode = OG_MODE_OFF;
            boot_mark("inert_nocard_C1_disabled");
            write_status_file(&im, 99, 0, "ae_nocard");
        }
    }

    uint32_t hold_ticks = 0;
    int toggled_while_held = 0;
    uint32_t tick = 0;

    boot_mark("armed");   /* reached the C1 poll loop: the daemon is live and listening */
    for (;;) {
        /* RAM-test: Ctrl-C / SIGTERM -> restore stock bytes (OFF reconcile) and exit cleanly.
         * If the restore fails for any reason, a cold boot (battery out) still clears RAM. */
        if (g_ram_test && g_stop) {
            if (g_applied_once && g_cur_mode != OG_MODE_OFF) {
                if (g_dsq_idx != 0u) (void)apply_desqueeze_ratio(&libs, &im, 0u);
                int rc = reconcile(&libs, &im, OG_MODE_OFF);
                write_status_file(&im, 0, 0, (rc == OG_OK) ? "ramtest_restored_stock"
                                                           : "ramtest_restore_err_coldboot_clears");
            } else {
                write_status_file(&im, 0, 0, "ramtest_exit_nothing_applied");
            }
            break;
        }

        /* Warm-boot / hibernation-resume -> return to Normal. On a warm resume im.elf keeps its pid
         * and the open-gate RAM patch survives in the snapshot, so the im.elf-restart check below never
         * fires and the camera would wake still in Open Gate. Detect the resume by a BACKWARDS jump in
         * /proc/snsc_boot_time (it resets to ~0 at every boot), then reconcile OFF (restore stock 16:9
         * in im.elf) and reset our state to Normal. A reboot therefore always lands in Normal; hold C1
         * to re-enter Open Gate. */
        if (!g_ram_test) {
            long long bt = read_boot_time();
            if (bt >= 0) {
                if (g_last_boot_time >= 0 && bt + 2 < g_last_boot_time && !has_override) {
                    if (g_cur_mode != OG_MODE_OFF) {
                        if (g_dsq_idx != 0u) (void)apply_desqueeze_ratio(&libs, &im, 0u);
                        (void)reconcile(&libs, &im, OG_MODE_OFF);  /* im.elf still patched from snapshot */
                    }
                    g_want_mode = OG_MODE_OFF;
                    g_cur_mode  = OG_MODE_OFF;
                    g_applied_once = 0;        /* re-arm the Normal/C1 path (OFF writes nothing more) */
                    hold_ticks = 0;
                    toggled_while_held = 0;
                    write_status_file(&im, 99, 0, "resume_normal");
                }
                g_last_boot_time = bt;
            }
        }

        uint32_t sysmode = FX3_SYSMODE_MOVIE;
        if (im_read_u32(fd_im_ro, im.appfw_base + FX3_APPFW_SYSMODE_OFF, &sysmode) != 0) {
            /* im.elf restarted (a restart / sleep-wake / quick power cycle while the daemon process
             * itself survived). On the way back the imaging pipeline reloads stock, so our RAM patch is
             * gone and the camera is 100% stock again. Reset OUR state to Normal too, so every restart
             * lands in a coherent Normal (never "films 16:9 while still claiming Open Gate"). A full
             * cold boot already boots Normal (boot_mode=OFF, no mode persistence); this covers the
             * survive-the-wake case so it behaves the same. State-only: we write NOTHING to the camera
             * (it already reverted). Hold C1 to re-enter a mode. */
            int old_pid = im.pid;
            close(fd_im_ro);
            usleep(500000);
            im.pid = find_im_pid();
            if (im.pid > 0 && find_im_maps(&im) == OG_OK) {
                im.c1_count = 0;
                snprintf(mem_path, sizeof(mem_path), "/proc/%d/mem", im.pid);
                fd_im_ro = open(mem_path, O_RDONLY);
            }
            if (fd_im_ro < 0) { usleep(500000); continue; }
            if (im.pid != old_pid && !has_override) {
                g_want_mode = OG_MODE_OFF;   /* every restart -> Normal */
                g_cur_mode  = OG_MODE_OFF;
                g_applied_once = 0;          /* re-arm the Normal/C1 path (OFF writes nothing) */
                hold_ticks = 0;
                toggled_while_held = 0;
                write_status_file(&im, 99, 0, "restart_normal");
            }
            continue;
        }

        /* Re-check SD overrides every 2s so inserting an OPENGATE.OFF card takes effect cleanly */
        if ((tick % 20u) == 0u) {
            uint32_t ov = 0;
            if (check_override(&ov)) {
                has_override = 1;
                if (ov != g_want_mode) {
                    g_want_mode = ov;
                    g_applied_once = 0;
                }
            }
        }

        /* NOTE: the old av-cam sentinel (0xbf8e70) auto-re-apply loop was REMOVED. On the FX3A 2.02
         * body that sentinel reads "stock" even while open gate is correctly applied, so the daemon
         * re-applied every ~1 s (tally blinking in a loop) and a re-apply colliding with the Movie
         * pipeline init crashed the camera. The kit applies ONCE and never re-applies; we do the
         * same -- apply on the C1 hold, then leave the camera alone. If a sleep/wake ever drops the
         * patch, the user simply holds C1 again. (fd_devmem_ro kept only for diagnostics.) */
        (void)fd_devmem_ro;

        /* Refresh InfraInput C1 address every 2s when idle in Photo mode so it can never go stale */
        if (sysmode != FX3_SYSMODE_MOVIE && hold_ticks == 0 && (tick % 20u) == 0u) {
            find_c1_addrs(fd_im_ro, &im);
        }

        /* Initial / pending mode apply whenever NOT in Movie mode */
        if (!g_applied_once && sysmode != FX3_SYSMODE_MOVIE && !g_ae_inert && g_want_mode == OG_MODE_OFF) {
            /* Normal mode: write nothing; the camera stays 100% stock. Just arm C1 so a long-hold
             * can turn open gate on. */
            g_cur_mode = OG_MODE_OFF;
            g_applied_once = 1;
            g_last_apply_tick = tick;
            find_c1_addrs(fd_im_ro, &im);
            write_status_file(&im, sysmode, 0, "boot_normal");
        } else if (!g_applied_once && sysmode != FX3_SYSMODE_MOVIE && !g_ae_inert) {
            if (g_want_mode != OG_MODE_OFF && ae_pre_write(tick, im.pid) != 0) {  /* Rule B/C note before first write */
                og_remove_self(&OG_CFG);
                write_status_file(&im, sysmode, 0, "ae_note_fail");
                return 0;
            }
            if (g_dsq_idx != 0u) (void)apply_desqueeze_ratio(&libs, &im, 0u); /* normalize S16 before reconcile */
            int rc = reconcile(&libs, &im, g_want_mode);
            g_last_rc = rc;
            if (rc == OG_OK) {
                g_last_apply_tick = tick;
                g_cur_mode = g_want_mode;
                g_applied_once = 1;
                g_apply_count++;
                if (mode_has_open_gate(g_cur_mode) && g_dsq_idx != 0u) {
                    (void)apply_desqueeze_ratio(&libs, &im, g_dsq_idx);
                }
                find_c1_addrs(fd_im_ro, &im);
                write_status_file(&im, sysmode, 0, "applied_boot");
                /* tally per mode: OG = 2 quick, OG+NRoff = 3 quick, NRoff = 1 long */
                if (g_cur_mode == OG_MODE_OPEN_GATE)         tally_blink(&libs, 2, 120, 120);
                else if (g_cur_mode == OG_MODE_OPEN_GATE_NR) tally_blink(&libs, 3, 120, 120);
                else if (g_cur_mode == OG_MODE_NR_OFF)       tally_blink(&libs, 1, 450, 0);
                if (!g_splash_shown) {
                    g_splash_shown = 1;
                    show_boot_splash(&im, fd_im_ro);
                    write_status_file(&im, sysmode, 0, "applied_splash");
                }
            } else {
                write_status_file(&im, sysmode, 0, "apply_retry");
                usleep(500000);
            }
        }

        /* V8: 2-mode toggle, the validated V3 1.5 s-hold pattern. Hold C1 in Photo for
         * OG_C1_HOLD_TICKS consecutive "pressed" reads (~1.5 s) to
         * toggle Normal 16:9 <-> Open Gate 3:2. Fires ONCE per press (must release and re-press to
         * toggle again) -- this strong consecutive-read debounce + one-shot is what rate-limits the
         * heavy reconcile() write and keeps the imaging pipeline stable. A spurious blip or a quick
         * double-tap can NOT fire back-to-back reconciles. (The old V5 release-branch tap had weak
         * debounce and could fire rapid/spurious reconciles -> crash.) No de-squeeze gesture: it
         * collided with the short tap and was unused; the ratio stays at 1.00x (no-op calls below). */
        int c1_down = 0;
        if (!has_override && sysmode != FX3_SYSMODE_MOVIE && !g_ae_inert) {
            c1_down = read_c1_pressed(fd_im_ro, &im);
            if (c1_down) {
                if (!toggled_while_held) {
                    hold_ticks++;
                    if (hold_ticks >= OG_C1_HOLD_TICKS) {
                        uint32_t next_mode = mode_has_open_gate(g_cur_mode) ? OG_MODE_OFF : OG_MODE_OPEN_GATE;
                        /* restore the screen ratio before LEAVING open gate (no-op: ratio stays 1.00x) */
                        if (mode_has_open_gate(g_cur_mode) && !mode_has_open_gate(next_mode) && g_dsq_idx != 0u) {
                            (void)apply_desqueeze_ratio(&libs, &im, 0u);
                        }
                        if (next_mode != OG_MODE_OFF && ae_pre_write(tick, im.pid) != 0) { /* Rule B/C note before a write */
                            og_remove_self(&OG_CFG);
                            write_status_file(&im, sysmode, 1, "ae_note_fail");
                            return 0;
                        }
                        int rc = reconcile(&libs, &im, next_mode);
                        g_last_rc = rc;
                        if (rc == OG_OK) {
                            g_last_apply_tick = tick;
                            g_cur_mode = next_mode;
                            g_want_mode = next_mode;
                            g_applied_once = 1;
                            g_toggle_count++;
                            g_apply_count++;
                            if (mode_has_open_gate(next_mode) && g_dsq_idx != 0u) {
                                (void)apply_desqueeze_ratio(&libs, &im, g_dsq_idx);
                            }
                            if (next_mode == OG_MODE_OPEN_GATE) {
                                tally_blink(&libs, 2, 120, 120);
                                show_osd_pill(&im, fd_im_ro, "OPEN GATE 3:2", 0x3f6fu, 1100);
                            } else {
                                tally_blink(&libs, 1, 450, 0);
                                show_osd_pill(&im, fd_im_ro, "NORMAL 16:9", 0x49ffu, 1100);
                            }
                            write_status_file(&im, sysmode, 1, "c1_toggled");
                        } else {
                            write_status_file(&im, sysmode, 1, "c1_toggle_err");
                        }
                        toggled_while_held = 1;
                        hold_ticks = 0;
                    }
                }
            } else {
                hold_ticks = 0;
                toggled_while_held = 0;
            }
        } else {
            hold_ticks = 0;
            toggled_while_held = 0;
        }

        /* Rule B: clear the crash note only once the SAME im.elf that was alive when the note was
         * written has stayed up ~60 s SINCE THE NOTE (not since some older apply). If im.elf restarted
         * (crash / wake), its pid changes, so the note is kept and counts as a strike on the next boot:
         * a crash is never silently forgiven, and a failed toggle's fresh note is not wiped in the same
         * loop pass by a stale apply tick. */
        if (g_ae_noted && im.pid == g_note_im_pid && (uint32_t)(tick - g_note_tick) >= 600u) {
            og_clear_attempts(&OG_CFG);
            g_ae_noted = 0;
        }

        if ((tick % 50u) == 0u) {
            write_status_file(&im, sysmode, c1_down, "running");
        }
        tick++;
        usleep(OG_POLL_US);
    }
    return 0;
}
