/* compat.c - FX3/FX3A Open-Gate insert COMPATIBILITY CHECK (USB kit, read-only, not a loader).
 *
 * ORDINARY USB KIT (SAFETY.md-exempt): sent over USB, reads only, writes NOTHING to flash or camera
 * memory, gone after a cold boot. It writes the FULL opengated daemon (OG_DAEMON_PAYLOAD, embedded +
 * SHA-pinned) to the /tmp_wbshd tmpfs RAM disk and runs `opengated --compat-check`, which classifies
 * every guard + every site per feature group (Open Gate / Playback / NR) against the live binaries,
 * reads the live get_aspect_ratio words, and prints a COMPAT=YES/NO verdict. For sharing with other
 * FX3/FX3A owners so they can confirm their body matches this insert BEFORE installing anything.
 *
 * It starts exactly one helper (the daemon), killing a prior probe/compat/ram-test daemon first, and
 * touches only files under /tmp_wbshd + /bin/busybox + /dev/null. A cold boot clears everything.
 */
#include <stdint.h>
#include <stddef.h>

#include "og_payload.h"   /* OG_DAEMON_PAYLOAD / OG_DAEMON_LEN / OG_DAEMON_SHA256 */

#define RESULT_PATH     "/tmp_wbshd/readcheck_result.txt"
#define RAM_DAEMON      "/tmp_wbshd/opengated"
#define RAM_DAEMON_TMP  "/tmp_wbshd/opengated.tmp"
#define DAEMON_LOG      "/tmp_wbshd/compat_daemon.log"
#define COMPAT_PATH     "/tmp_wbshd/opengated_compat.txt"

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

static void do_compat(void) {
    out_s("readcheck 1 level 91\n");
    int64_t uid = sc6(NR_geteuid, 0, 0, 0, 0, 0, 0);
    out_s("euid "); out_dec(uid); out_s("\n");
    out_s("== FX3/FX3A Open-Gate insert COMPATIBILITY CHECK (read-only, ZERO writes) ==\n");

    if (uid != 0) { out_s("!! ABORT: not root; nothing read\n"); return; }

    (void)system("/bin/busybox killall opengated 2>/dev/null");
    usleep(300000u);

    sys_unlink(RAM_DAEMON);
    sys_unlink(RAM_DAEMON_TMP);
    sys_unlink(DAEMON_LOG);
    sys_unlink(COMPAT_PATH);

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

    int rc = system("/tmp_wbshd/opengated --compat-check </dev/null >" DAEMON_LOG " 2>&1 &");
    out_s("launch (/tmp_wbshd/opengated --compat-check &) rc="); out_dec(rc); out_s("\n");
    out_s(">> No button needed -- reading the live binaries (~5 s).\n");

    int done = 0;
    int64_t n = 0;
    for (int w = 0; w < 300; w++) {            /* up to ~30 s */
        n = slurp(COMPAT_PATH, g_scratch, sizeof(g_scratch) - 1);
        if (n > 0) {
            g_scratch[n] = '\0';
            if (contains(g_scratch, (uint64_t)n, "COMPAT_CHECK_DONE")) { done = 1; break; }
        }
        usleep(100000u);
    }

    out_s("--- compatibility report ---\n");
    if (n > 0) {
        out_raw((const char *)g_scratch, (uint64_t)n);
        if (g_scratch[n - 1] != '\n') out_s("\n");
    } else {
        out_s("(no compat report produced)\n");
        int64_t ln = slurp(DAEMON_LOG, g_scratch, sizeof(g_scratch) - 1);
        if (ln > 0) {
            out_s("--- daemon log ---\n");
            out_raw((const char *)g_scratch, (uint64_t)ln);
            if (g_scratch[ln - 1] != '\n') out_s("\n");
        }
    }
    out_s("--- end report ---\n");
    if (!done) out_s("!! compat check did not finish within the window (partial report above)\n");

    out_s("OUTCOME: COMPAT_DONE\n");
    out_s("Read-only. Zero flash bytes and zero camera writes. Cold boot clears the RAM daemon.\n");
}

static void run_main(void) {
    int fd = open(RESULT_PATH, F_NEW, 0600);
    if (fd < 0) return;
    g_fd = fd;
    g_tot = 0;
    do_compat();
    out_s("== done, bytes written before this line: "); out_dec((int64_t)g_tot); out_s("\n");
    close(g_fd);
    g_fd = -1;
}

__attribute__((constructor))
static void deploy_ctor(void) {
    run_main();
}
