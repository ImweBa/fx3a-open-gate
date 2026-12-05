/* ramapply.c - FX3A 2.02 RAM-ONLY open-gate APPLY TEST launcher (USB kit, not a start-up loader).
 *
 * This is ORDINARY USB KIT (SAFETY.md-exempt), like ramtest.c: sent over USB, runs the open-gate
 * daemon from the /tmp_wbshd tmpfs RAM disk with `--ram-apply <step>`, and is gone after a cold
 * boot. It writes NOTHING to flash, /setting, firmware, the loader counters, or the on-disk daemon.
 * The daemon's --ram-apply path replicates the kit's working apply EXACTLY: the five step libraries
 * L5->L16->L19->S16->I19 in order, one session, writing open-gate bytes ONLY to live coprocessor /
 * av-cam / libmpr RAM (not flash). A cold boot (battery out ~10 s) fully reverts them, and the
 * daemon also rolls back every site it touched if any single write (or per-step liveness check) fails.
 *
 * The RA_STEP compile macro limits the apply to steps 1..N (default "5" = the full faithful apply):
 *   "5" (default): L5+L16+L19+S16+I19 = the complete kit apply.
 *   "1".."4": apply only the first N steps, to isolate which step destabilises the body if the full
 *        apply crashes. 1=L5(sensor) 2=+L16(out-size) 3=+L19(encoder) 4=+S16(rear-screen).
 *
 * It starts exactly one helper (the daemon), killing a prior probe/ram-test/ram-apply daemon first,
 * and touches only files under /tmp_wbshd + /bin/busybox + /dev/null. A cold boot clears all.
 */
#include <stdint.h>
#include <stddef.h>

#include "og_payload.h"   /* OG_DAEMON_PAYLOAD / OG_DAEMON_LEN / OG_DAEMON_SHA256 */

#ifndef RA_STEP
#define RA_STEP "5"
#endif

#define RESULT_PATH     "/tmp_wbshd/readcheck_result.txt"
#define RAM_DAEMON      "/tmp_wbshd/opengated"
#define RAM_DAEMON_TMP  "/tmp_wbshd/opengated.tmp"
#define DAEMON_LOG      "/tmp_wbshd/ramapply_daemon.log"
#define RAMAPPLY_PATH   "/tmp_wbshd/opengated_ramapply.txt"

#define O_RDONLY  0
#define O_WRONLY  1
#define O_CREAT   0x40
#define O_EXCL    0x80
#define O_TRUNC   0x200
#define F_NEW     (O_WRONLY | O_CREAT | O_EXCL)

#define NR_fchmodat   53
#define NR_unlinkat   35
#define NR_geteuid    175
#define AT_FDCWD      (-100)

extern int     open(const char *path, int flags, ...);
extern int     close(int fd);
extern int64_t read(int fd, void *buf, uint64_t count);
extern int64_t write(int fd, const void *buf, uint64_t count);
extern int     fsync(int fd);
extern int     rename(const char *oldpath, const char *newpath);
extern int     usleep(uint32_t usec);
extern int     system(const char *cmd);

static inline int64_t sc6(int64_t nr, int64_t a0, int64_t a1, int64_t a2, int64_t a3, int64_t a4, int64_t a5) {
    register int64_t x8 __asm__("x8") = nr;
    register int64_t x0 __asm__("x0") = a0;
    register int64_t x1 __asm__("x1") = a1;
    register int64_t x2 __asm__("x2") = a2;
    register int64_t x3 __asm__("x3") = a3;
    register int64_t x4 __asm__("x4") = a4;
    register int64_t x5 __asm__("x5") = a5;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory");
    return x0;
}
static int64_t sys_chmod(const char *path, uint32_t mode) {
    return sc6(NR_fchmodat, AT_FDCWD, (int64_t)path, (int64_t)mode, 0, 0, 0);
}
static int64_t sys_unlink(const char *path) {
    return sc6(NR_unlinkat, AT_FDCWD, (int64_t)path, 0, 0, 0, 0);
}

static int g_fd = -1;
static uint64_t g_tot = 0;
static uint8_t g_scratch[8192];

static void out_raw(const char *p, uint64_t n) {
    if (g_fd < 0) return;
    while (n > 0) {
        int64_t w = write(g_fd, p, n);
        if (w <= 0) { g_fd = -1; return; }
        p += w; n -= (uint64_t)w; g_tot += (uint64_t)w;
    }
}
static void out_s(const char *s) { uint64_t n = 0; while (s[n]) n++; out_raw(s, n); }
static void out_dec(int64_t v) {
    char b[32]; int i = 0; uint64_t u;
    if (v < 0) { out_raw("-", 1); u = (uint64_t)(-(v + 1)) + 1ULL; } else u = (uint64_t)v;
    if (u == 0) { out_raw("0", 1); return; }
    while (u > 0) { b[i++] = (char)('0' + (u % 10)); u /= 10; }
    while (i > 0) out_raw(&b[--i], 1);
}

static int contains(const uint8_t *buf, uint64_t n, const char *needle) {
    uint64_t nl = 0; while (needle[nl]) nl++;
    if (nl == 0 || n < nl) return 0;
    for (uint64_t i = 0; i + nl <= n; i++) {
        uint64_t j = 0;
        while (j < nl && buf[i + j] == (uint8_t)needle[j]) j++;
        if (j == nl) return 1;
    }
    return 0;
}

static int64_t slurp(const char *path, uint8_t *buf, uint64_t cap) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    uint64_t got = 0;
    while (got < cap) {
        int64_t n = read(fd, buf + got, cap - got);
        if (n <= 0) break;
        got += (uint64_t)n;
    }
    close(fd);
    return (int64_t)got;
}

static int write_all_sync(const char *path, const uint8_t *buf, uint64_t len, uint32_t mode) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, (int)mode);
    if (fd < 0) return -1;
    uint64_t pos = 0;
    while (pos < len) {
        int64_t w = write(fd, buf + pos, len - pos);
        if (w <= 0) { close(fd); return -2; }
        pos += (uint64_t)w;
    }
    int f = fsync(fd);
    close(fd);
    if (f != 0) return -3;
    sys_chmod(path, mode);
    return 0;
}

static void do_ramapply(void) {
    out_s("readcheck 1 level 92\n");
    int64_t uid = sc6(NR_geteuid, 0, 0, 0, 0, 0, 0);
    out_s("euid "); out_dec(uid); out_s("\n");
    out_s("== FX3A 2.02 RAM-ONLY open-gate APPLY TEST (steps L5..#" RA_STEP ", reversible, ZERO flash) ==\n");

    if (uid != 0) { out_s("!! ABORT: not root; nothing written\n"); return; }

    (void)system("/bin/busybox killall opengated 2>/dev/null");
    usleep(300000u);

    sys_unlink(RAM_DAEMON);
    sys_unlink(RAM_DAEMON_TMP);
    sys_unlink(DAEMON_LOG);
    sys_unlink(RAMAPPLY_PATH);

    if (write_all_sync(RAM_DAEMON_TMP, OG_DAEMON_PAYLOAD, OG_DAEMON_LEN, 0755) != 0) {
        out_s("!! ABORT: failed writing daemon to the RAM disk\n");
        sys_unlink(RAM_DAEMON_TMP);
        return;
    }
    if (rename(RAM_DAEMON_TMP, RAM_DAEMON) != 0) {
        out_s("!! ABORT: rename on the RAM disk failed\n");
        sys_unlink(RAM_DAEMON_TMP);
        return;
    }
    sys_chmod(RAM_DAEMON, 0755u);

    {
        int fd = open(RAM_DAEMON, O_RDONLY);
        int64_t total = 0;
        if (fd >= 0) {
            for (;;) {
                int64_t n = read(fd, g_scratch, sizeof(g_scratch));
                if (n <= 0) break;
                total += n;
            }
            close(fd);
        }
        out_s("daemon on RAM disk: bytes="); out_dec(total); out_s("\n");
        if (total != (int64_t)OG_DAEMON_LEN) {
            out_s("!! ABORT: RAM daemon size mismatch\n");
            sys_unlink(RAM_DAEMON);
            return;
        }
    }

    /* Launch the apply test detached; poll its report for the RAMAPPLY_COMPLETE marker. */
    int rc = system("/tmp_wbshd/opengated --ram-apply " RA_STEP " </dev/null >" DAEMON_LOG " 2>&1 &");
    out_s("launch (/tmp_wbshd/opengated --ram-apply " RA_STEP " &) rc="); out_dec(rc); out_s("\n");
    out_s(">> Camera must NOT be in Movie mode while this runs (it refuses in Movie). Wait ~10 s.\n");

    int done = 0;
    int64_t n = 0;
    for (int w = 0; w < 300; w++) {            /* up to ~30 s */
        n = slurp(RAMAPPLY_PATH, g_scratch, sizeof(g_scratch) - 1);
        if (n > 0) {
            g_scratch[n] = '\0';
            if (contains(g_scratch, (uint64_t)n, "RAMAPPLY_COMPLETE")) { done = 1; break; }
        }
        usleep(100000u);
    }

    out_s("--- ram-apply report ---\n");
    if (n > 0) {
        out_raw((const char *)g_scratch, (uint64_t)n);
        if (g_scratch[n - 1] != '\n') out_s("\n");
    } else {
        out_s("(no ram-apply report produced)\n");
        int64_t ln = slurp(DAEMON_LOG, g_scratch, sizeof(g_scratch) - 1);
        if (ln > 0) {
            out_s("--- daemon log ---\n");
            out_raw((const char *)g_scratch, (uint64_t)ln);
            if (g_scratch[ln - 1] != '\n') out_s("\n");
        }
    }
    out_s("--- end report ---\n");
    if (!done) out_s("!! ram-apply did not reach RAMAPPLY_COMPLETE within the window (partial report above)\n");

    out_s("OUTCOME: RAMAPPLY_DONE\n");
    out_s("RAM-only: zero flash bytes. UNPLUG then check Movie mode. Cold boot (battery out ~10s) reverts.\n");
}

static void run_main(void) {
    int fd = open(RESULT_PATH, F_NEW, 0600);
    if (fd < 0) return;
    g_fd = fd;
    g_tot = 0;
    do_ramapply();
    out_s("== done, bytes written before this line: "); out_dec((int64_t)g_tot); out_s("\n");
    close(g_fd);
    g_fd = -1;
}

__attribute__((constructor))
static void deploy_ctor(void) {
    run_main();
}
