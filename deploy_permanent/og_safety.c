/* og_safety.c — implementation of the FX3A loader anti-brick boot-safety gate (SAFETY.md Rules A–E).
 * POSIX-only (open/O_CREAT/O_EXCL, unlink, stat): compiles for the camera (zig aarch64) and for the
 * host test harness unchanged. No dynamic allocation, no card reads, no /usr access, no mounts. */
#include "og_safety.h"

#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <sys/stat.h>

/* Counter file leaf names. Empty files, created and deleted — never rewritten (SAFETY.md §3). */
#define OG_ATTEMPT_1 "og_attempt.1"   /* Rule B: crash-counter notes */
#define OG_ATTEMPT_2 "og_attempt.2"
#define OG_ATTEMPT_3 "og_attempt.3"   /* must never exist; its presence is a doubt -> Rule C */
#define OG_NOCARD_1  "og_nocard.1"    /* Rule A: "previous boot had no card" marker */
#define OG_NOCARD_2  "og_nocard.2"    /* must never exist; presence is a doubt -> Rule C */
#define OG_CLAIM     "opengated.boot.claim"  /* Rule D: one-helper-per-boot claim, on RAM disk */
/* Persistent data files the loader may create on /setting. Removal must delete these too, so an
 * auto-removal (2 crashes) leaves ZERO stale state behind -- the manual uninstaller already does. */
#define OG_DATA_MODE "open_gate.dat"
#define OG_DATA_DSQ  "open_gate_dsq.dat"
#define OG_DATA_RLE  "opengate_boot.rle"
#define OG_DATA_BOOT "opengated_boot.txt"   /* DIAG boot trace */

static int join(char *out, int cap, const char *dir, const char *leaf) {
    int n = snprintf(out, (size_t)cap, "%s/%s", dir, leaf);
    return (n > 0 && n < cap) ? 0 : -1;
}

/* Does `leaf` exist under `dir`?  1 = yes, 0 = no, -1 = cannot tell (a doubt). */
static int exists(const char *dir, const char *leaf) {
    char p[256];
    if (join(p, sizeof(p), dir, leaf) != 0) return -1;
    struct stat st;
    if (stat(p, &st) == 0) return 1;
    if (errno == ENOENT) return 0;
    return -1;
}

/* Create an empty marker. 0 = created or already present, -1 = cannot write (a doubt). */
static int mark(const char *dir, const char *leaf) {
    char p[256];
    if (join(p, sizeof(p), dir, leaf) != 0) return -1;
    int fd = open(p, O_WRONLY | O_CREAT, 0600);
    if (fd < 0) return (errno == EEXIST) ? 0 : -1;
    /* Persist the crash note to flash before returning: the known failure is a power-off right after
     * the magenta frame, and a note that never reached flash would silently lose that strike. */
    (void)fsync(fd);
    close(fd);
    return 0;
}

static void unmark(const char *dir, const char *leaf) {
    char p[256];
    if (join(p, sizeof(p), dir, leaf) == 0) (void)unlink(p);  /* ENOENT is fine */
}

int og_claim_boot(const struct og_safety_cfg *cfg) {
    char p[256];
    if (join(p, sizeof(p), cfg->ram_dir, OG_CLAIM) != 0) return OG_CLAIM_WON; /* fail toward removal */
    int fd = open(p, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd >= 0) { close(fd); return OG_CLAIM_WON; }
    if (errno == EEXIST) return OG_CLAIM_LOST;
    /* Rule D: any other fault fails toward removal — act as first; the attempt counter (Rule C)
     * trips if several processes wrongly do the same. */
    return OG_CLAIM_WON;
}

/* Rule C helper: any doubt about the counters removes. */
static int attempts_or_doubt(const struct og_safety_cfg *cfg, int *out_remove) {
    int e3 = exists(cfg->setting_dir, OG_ATTEMPT_3);
    int e1 = exists(cfg->setting_dir, OG_ATTEMPT_1);
    int e2 = exists(cfg->setting_dir, OG_ATTEMPT_2);
    if (e1 < 0 || e2 < 0 || e3 < 0 || e3 == 1) { *out_remove = 1; return -1; } /* unreadable or >2 */
    *out_remove = 0;
    return (e1 ? 1 : 0) + (e2 ? 1 : 0);
}

int og_safety_gate(const struct og_safety_cfg *cfg, int card_present) {
    /* Rule B/C: two uncleared crash notes (or any counter doubt) -> remove, before anything else. */
    int remove_flag = 0;
    int na = attempts_or_doubt(cfg, &remove_flag);
    if (remove_flag) return OG_ACT_REMOVE;        /* Rule C */
    if (na >= 2)     return OG_ACT_REMOVE;         /* Rule B: two crashes in a row */

    /* Rule A: card presence drives the no-card removal streak. */
    if (!card_present) {
        int nc2 = exists(cfg->setting_dir, OG_NOCARD_2);
        int nc1 = exists(cfg->setting_dir, OG_NOCARD_1);
        if (nc1 < 0 || nc2 < 0 || nc2 == 1) return OG_ACT_REMOVE;   /* Rule C */
        if (nc1 == 1) return OG_ACT_REMOVE;                          /* second no-card boot in a row */
        if (mark(cfg->setting_dir, OG_NOCARD_1) != 0) return OG_ACT_REMOVE; /* can't write -> doubt */
        return OG_ACT_RUN_STOCK;    /* first no-card boot: apply nothing, stay installed */
    }
    /* Any card-present power-on clears the no-card streak (with or without a settings file). */
    unmark(cfg->setting_dir, OG_NOCARD_1);
    unmark(cfg->setting_dir, OG_NOCARD_2);
    return OG_ACT_PROCEED;
}

int og_note_attempt(const struct og_safety_cfg *cfg) {
    int e1 = exists(cfg->setting_dir, OG_ATTEMPT_1);
    int e2 = exists(cfg->setting_dir, OG_ATTEMPT_2);
    if (e1 < 0 || e2 < 0) return -1;                 /* doubt */
    if (!e1) return mark(cfg->setting_dir, OG_ATTEMPT_1) == 0 ? 0 : -1;
    if (!e2) return mark(cfg->setting_dir, OG_ATTEMPT_2) == 0 ? 0 : -1;
    return -1; /* both already present: the gate should have removed; never note a third */
}

void og_clear_attempts(const struct og_safety_cfg *cfg) {
    unmark(cfg->setting_dir, OG_ATTEMPT_1);
    unmark(cfg->setting_dir, OG_ATTEMPT_2);
    unmark(cfg->setting_dir, OG_ATTEMPT_3);
}

int og_remove_self(const struct og_safety_cfg *cfg) {
    /* 1) Make the next boot stock: unlink the daemon binary. The /usr hook line is guarded, so a
     *    missing binary means a 100% stock boot with zero writes to /usr. This is the single safe
     *    operation that SAFETY.md §3 requires first. */
    (void)unlink(cfg->daemon_path);
    /* 2) Delete this module's own counter/state files (persistent partition only). */
    unmark(cfg->setting_dir, OG_ATTEMPT_1);
    unmark(cfg->setting_dir, OG_ATTEMPT_2);
    unmark(cfg->setting_dir, OG_ATTEMPT_3);
    unmark(cfg->setting_dir, OG_NOCARD_1);
    unmark(cfg->setting_dir, OG_NOCARD_2);
    /* Also delete the persistent data files, so a crash-removal can't leave a stale mode or
     * de-squeeze ratio that a later install would re-read and re-apply. */
    unmark(cfg->setting_dir, OG_DATA_MODE);
    unmark(cfg->setting_dir, OG_DATA_DSQ);
    unmark(cfg->setting_dir, OG_DATA_RLE);
    unmark(cfg->setting_dir, OG_DATA_BOOT);
    /* Effective only if the binary is actually gone. */
    struct stat st;
    return (stat(cfg->daemon_path, &st) != 0 && errno == ENOENT) ? 0 : -1;
}
