/* og_safety.h — FX3A permanent open-gate loader: anti-brick boot-safety gate (SAFETY.md Rules A–E).
 *
 * Why this exists: a start-up loader that re-applies a bad patch every boot can wedge the camera
 * into a restart loop that never reaches USB mass-storage (the 2026-11-28 brick). This module is the
 * mandatory safety spine: it runs BEFORE any patch step and guarantees the camera becomes recoverable
 * (boots 100% stock) after two crashes or two no-card boots, and that only one helper applies per boot.
 *
 * Design invariants (from SAFETY.md §2/§3):
 *   - Counters are EMPTY FILES created and deleted, never numbers rewritten (a 0-byte file can't be
 *     a damaged number).
 *   - The only permanent writes this module makes are: create/delete its counter files on the
 *     persistent settings partition, and (on removal) unlink the daemon binary + its own state files
 *     — all on the writable settings partition. It NEVER remounts or writes /usr, never touches
 *     firmware, never reads a path/arg from a card.
 *   - "Removal" = unlink the daemon binary on /setting. The /usr boot-hook line is guarded
 *     (`[ -x /setting/opengated ] && ...`), so with the binary gone the next boot is 100% stock with
 *     zero writes to /usr. Pristine restore of /usr/bin/startBTCore.sh is the USB installer's job.
 *
 * The module is filesystem-path-parameterised so the whole state machine is unit-tested on the host
 * (Rules A–E, the storm test, the broken-claim test, the power-on sequences) before any camera.
 */
#ifndef OG_SAFETY_H
#define OG_SAFETY_H

/* Action the gate decides for this boot. */
enum og_action {
    OG_ACT_PROCEED   = 0,  /* safe to apply the open-gate patch this boot */
    OG_ACT_RUN_STOCK = 1,  /* apply nothing this boot; camera runs stock; loader stays installed */
    OG_ACT_REMOVE    = 2,  /* self-remove now (unlink daemon), apply nothing; camera will boot stock */
};

/* Rule D claim result. */
enum og_claim {
    OG_CLAIM_WON  = 0,     /* this process is the one helper for this boot */
    OG_CLAIM_LOST = 1,     /* another process already claimed this boot; do nothing (Rule E) */
};

struct og_safety_cfg {
    const char *setting_dir;  /* persistent, writable, survives power-cycle (camera: "/setting") */
    const char *ram_dir;      /* RAM disk, empty every cold boot (camera: "/tmp_wbshd") */
    const char *daemon_path;  /* the loader binary to unlink on removal (camera: "/setting/opengated") */
};

/* Rule D: try to claim this boot by creating a file that must not yet exist (O_CREAT|O_EXCL) on the
 * RAM disk. Never compares clocks/uptimes/counts. Returns OG_CLAIM_WON or OG_CLAIM_LOST. On any error
 * other than "already exists" it returns WON (fail toward removal: if several wrongly win, the attempt
 * counter trips Rule C within two program starts). */
int og_claim_boot(const struct og_safety_cfg *cfg);

/* Rules A/B/C, in the Rule-E order (read counters before deciding; nothing applied here). Call ONLY
 * when the claim was WON. `card_present` = 1 if any SD/CFexpress card is mounted, else 0.
 * Returns an enum og_action. On REMOVE the caller must call og_remove_self() and apply nothing. */
int og_safety_gate(const struct og_safety_cfg *cfg, int card_present);

/* Rule B: note an attempt immediately before the first patch step. Call ONLY after the gate returned
 * PROCEED and only when about to actually write the camera (open-gate / playback). Returns 0 on
 * success; <0 means the counter could not be written (a doubt) — the caller must remove and not apply. */
int og_note_attempt(const struct og_safety_cfg *cfg);

/* Rule B: clear the attempt note(s). Call ONLY after the camera application has stayed up (same
 * process) for one minute after the last patch step. Deletes every attempt marker. */
void og_clear_attempts(const struct og_safety_cfg *cfg);

/* Removal: unlink the daemon binary (the guarded /usr hook then becomes a no-op) and delete this
 * module's own counter/state files on the settings partition. Returns 0 if the daemon binary is gone
 * afterwards (removal effective), <0 otherwise. Touches nothing on /usr. */
int og_remove_self(const struct og_safety_cfg *cfg);

#endif /* OG_SAFETY_H */
