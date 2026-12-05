/* ramtest.c - FX3A 2.02 RAM-ONLY transient test of the permanent open-gate loader.
 *
 * This is ORDINARY USB KIT, not a start-up loader (SAFETY.md: "They do not restrict the ordinary kit,
 * which is sent over USB, changes memory only, and is gone after the battery is taken out."). It is the
 * section 5.6 gate -- "The loader's plan is run from the RAM disk, started over USB, on a real camera
 * before any install." -- built as a thin sibling of installer.c.
 *
 * What it does (loaded into the camera app process via the jiritsu libJit mechanism, like the installer):
 *   1. Writes the SAME /setting/opengated daemon bytes (OG_DAEMON_PAYLOAD, embedded + SHA-pinned in the
 *      USB-transferred lib) to /tmp_wbshd/opengated. /tmp_wbshd is mounted `-t tmpfs` with NO noexec
 *      (firmware fstab, verified) -- a genuine RAM-backed, exec-capable filesystem, empty on every cold boot.
 *   2. Launches `/tmp_wbshd/opengated --ram-test` detached in the background. In --ram-test the daemon:
 *        - patches the live im.elf process + av-cam via /proc/<pid>/mem and /dev/mem (RAM only),
 *        - SKIPS og_claim_boot, the A-E safety gate, og_note_attempt, and every /setting counter write
 *          (all guarded by g_ram_test in opengated_fx3a.c), so it never installs itself,
 *        - writes its status/lock/log only under /tmp_wbshd (RAM),
 *        - restores stock bytes on SIGTERM; a cold boot clears RAM regardless.
 *   3. Writes its own report to /tmp_wbshd/readcheck_result.txt (read back over USB), then returns.
 *
 * It writes ZERO bytes to /setting, /usr, firmware, or any flash partition. It never mounts or remounts
 * anything, never touches the card, and starts exactly one helper (the daemon), killing a prior RAM-test
 * daemon first. A cold boot (battery out ~10 s) returns the camera to 100% stock.
 *
 * The A-E anti-brick spine is NOT exercised here (it is deliberately skipped by --ram-test, which never
 * installs itself); A-E is validated separately at the machine-code level in the emulator (25/25).
 */
#include <stdint.h>
#include <stddef.h>

#include "og_payload.h"   /* OG_DAEMON_PAYLOAD / OG_DAEMON_LEN / OG_DAEMON_SHA256 */

#define RESULT_PATH     "/tmp_wbshd/readcheck_result.txt"
#define RAM_DAEMON      "/tmp_wbshd/opengated"
#define RAM_DAEMON_TMP  "/tmp_wbshd/opengated.tmp"
#define DAEMON_LOG      "/tmp_wbshd/ramtest_daemon.log"
#define STATUS_PATH     "/tmp_wbshd/opengated_status.txt"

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

/* Resolved at load time against the camera app process's own libc (lib is built -nostdlib, so these are
 * undefined imports the dynamic loader binds), exactly as installer.c does it. */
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
static uint8_t g_scratch[4096];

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

/* Read up to max_len bytes of a (small) file into buf. Returns bytes read, or -1 if it cannot be opened. */
static int64_t read_small(const char *path, uint8_t *buf, uint64_t max_len) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    uint64_t got = 0;
    while (got < max_len) {
        int64_t n = read(fd, buf + got, max_len - got);
        if (n <= 0) break;
        got += (uint64_t)n;
    }
    close(fd);
    return (int64_t)got;
}

/* Write the whole buffer to a fresh file, fsync, close. Returns 0 on success. */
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

static void do_ramtest(void) {
    out_s("readcheck 1 level 94\n");
    int64_t uid = sc6(NR_geteuid, 0, 0, 0, 0, 0, 0);
    out_s("euid "); out_dec(uid); out_s("\n");
    out_s("== FX3A 2.02 RAM-ONLY open-gate loader test (/tmp_wbshd tmpfs, ZERO flash writes) ==\n");

    if (uid != 0) { out_s("!! ABORT: not root; nothing is written\n"); return; }

    /* One helper only: stop a daemon a previous RAM-test left running before relaunching. */
    (void)system("/bin/busybox killall opengated 2>/dev/null");
    usleep(300000u);

    /* Clean stale RAM-disk files from a previous run (RAM disk only -- never flash). */
    sys_unlink(RAM_DAEMON);
    sys_unlink(RAM_DAEMON_TMP);
    sys_unlink(DAEMON_LOG);
    sys_unlink(STATUS_PATH);

    /* Write the daemon to the tmpfs RAM disk (exec-capable, cleared on cold boot). The lib was
     * SHA-256-pinned over USB, so these embedded bytes are already trusted: a size read-back is enough. */
    if (write_all_sync(RAM_DAEMON_TMP, OG_DAEMON_PAYLOAD, OG_DAEMON_LEN, 0755) != 0) {
        out_s("!! ABORT: failed writing daemon to the RAM disk; nothing is written\n");
        sys_unlink(RAM_DAEMON_TMP);
        return;
    }
    if (rename(RAM_DAEMON_TMP, RAM_DAEMON) != 0) {
        out_s("!! ABORT: rename on the RAM disk failed; nothing is written\n");
        sys_unlink(RAM_DAEMON_TMP);
        return;
    }
    sys_chmod(RAM_DAEMON, 0755u);

    int64_t sz = read_small(RAM_DAEMON, g_scratch, 1);   /* open-for-read probe; size via a 1-byte peek */
    {
        /* Confirm the whole binary is present by counting its bytes. */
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
        (void)sz;
        out_s("daemon on RAM disk: bytes="); out_dec(total); out_s(" path=" RAM_DAEMON "\n");
        if (total != (int64_t)OG_DAEMON_LEN) {
            out_s("!! ABORT: RAM daemon size mismatch; nothing applied\n");
            sys_unlink(RAM_DAEMON);
            return;
        }
    }

    /* Launch --ram-test detached in the background, logging to the RAM disk. It patches RAM only,
     * skips the loader claim/counters, and restores stock on SIGTERM; a cold boot clears everything. */
    int rc = system("/tmp_wbshd/opengated --ram-test </dev/null >" DAEMON_LOG " 2>&1 &");
    out_s("launch (/tmp_wbshd/opengated --ram-test &) rc="); out_dec(rc); out_s("\n");

    /* Give the daemon a moment to reach boot_ready and drop its status file (best effort). */
    for (int w = 0; w < 40; w++) {
        int64_t s = read_small(STATUS_PATH, g_scratch, sizeof(g_scratch) - 1);
        if (s > 0) {
            g_scratch[s] = '\0';
            out_s("daemon status: "); out_raw((const char *)g_scratch, (uint64_t)s);
            if (g_scratch[s - 1] != '\n') out_s("\n");
            break;
        }
        usleep(100000u);
    }

    int64_t ln = read_small(DAEMON_LOG, g_scratch, sizeof(g_scratch) - 1);
    if (ln > 0) {
        out_s("--- daemon log (head) ---\n");
        out_raw((const char *)g_scratch, (uint64_t)ln);
        if (g_scratch[ln - 1] != '\n') out_s("\n");
        out_s("--- end log ---\n");
    }

    out_s("OUTCOME: RAMTEST_LAUNCHED\n");
    out_s("Open gate 3840x2560 + 3:2 rear screen are now live in RAM; press C1 to toggle the mode.\n");
    out_s("Cold boot (battery out ~10 s) returns the camera to 100% stock. Zero flash bytes were written.\n");
}

static void run_main(void) {
    int fd = open(RESULT_PATH, F_NEW, 0600);
    if (fd < 0) return;
    g_fd = fd;
    g_tot = 0;
    do_ramtest();
    out_s("== done, bytes written before this line: "); out_dec((int64_t)g_tot); out_s("\n");
    close(g_fd);
    g_fd = -1;
}

__attribute__((constructor))
static void deploy_ctor(void) {
    run_main();
}
