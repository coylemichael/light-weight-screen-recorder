/*
 * game_profile.h - Per-game catalog: clip lengths and auto-clip detection
 *
 * Slot 0 is the Default profile ("Everything else"), used when no game
 * matches. Shipped profiles load from <exeDir>\games\*.ini; [Detection] is
 * optional. Games the user added live in lwsr_config.ini as [Game.<id>] with
 * Name= and Exes=. Every profile's clip lengths live in [Game.<id>] as
 * BeforeSec= and AfterSec=. Detection overrides (enable, calibrated region,
 * cooldown) live in [AutoClip.<id>].
 *
 * The catalog is shared (one instance per process). Lookups by foreground
 * exe basename are O(N * E) where N=profiles and E=exes-per-profile; both
 * small (~10 each), so a linear scan is fine.
 *
 * Threading: the catalog is built on the UI thread at startup. Slots never
 * move, so a GameProfile* stays valid until GameProfile_Shutdown. The UI
 * thread appends a user-added game by filling a free slot before raising
 * the count, and removes one by setting its removed flag; lookups on other
 * threads read the count once and skip removed slots. Clip lengths are
 * written by the UI thread only. lastTriggerMs is written by the scan worker
 * only.
 */

#ifndef GAME_PROFILE_H
#define GAME_PROFILE_H

#include <windows.h>

#define GAME_PROFILE_MAX_EXES         8
#define GAME_PROFILE_MAX_TEMPLATES    8
#define GAME_PROFILE_ID_LEN           64    /* INI filename without extension; also section suffix */
#define GAME_PROFILE_NAME_LEN         64    /* Display name */
#define GAME_PROFILE_EXE_LEN          64    /* Single exe basename */
#define GAME_PROFILE_TEMPLATE_LEN     64    /* Single template basename (no .png) */
#define GAME_PROFILE_LABEL_LEN        64    /* SaveLabel: clip filename prefix + save subfolder */
#define GAME_PROFILE_DIR_LEN          64    /* TemplatesDir: subfolder under static\ */
#define GAME_PROFILE_MAX_PROFILES     32    /* Default + shipped + user-added, including removed slots */
#define GAME_PROFILE_DEFAULT_ID       "default"

typedef struct {
    /* Identity */
    char id[GAME_PROFILE_ID_LEN];           /* e.g. "marathon" (from filename, lowercase) */
    char displayName[GAME_PROFILE_NAME_LEN];/* e.g. "Marathon" */

    /* Foreground matching */
    char exes[GAME_PROFILE_MAX_EXES][GAME_PROFILE_EXE_LEN]; /* basenames, case-insensitive */
    int  exeCount;

    /* Clip lengths in seconds: the save key and auto-clip keep clipBeforeSec
     * before the trigger and wait clipAfterSec after it. */
    int  clipBeforeSec;
    int  clipAfterSec;
    BOOL userAdded;                         /* from [Game.<id>] in lwsr_config.ini */
    volatile LONG removed;                  /* hidden from lookups until the next start */

    /* Detection (hasDetection is FALSE for a clip-only profile) */
    BOOL hasDetection;
    char templatesDir[GAME_PROFILE_DIR_LEN];                /* subfolder under static\ */
    char templates[GAME_PROFILE_MAX_TEMPLATES][GAME_PROFILE_TEMPLATE_LEN];
    int  templateCount;
    float templateThreshold;                /* NCC threshold (0..1) */
    int  defaultCooldownSec;                /* fallback if no user override */
    char saveLabel[GAME_PROFILE_LABEL_LEN]; /* clip filename prefix + save subfolder */

    /* Catalog default region (monitor-relative percentages). User calibration
     * in lwsr_config.ini overrides these when present. */
    float defaultRegionXPct;
    float defaultRegionYPct;
    float defaultRegionWPct;
    float defaultRegionHPct;

    /* ── User-override state (loaded from lwsr_config.ini) ── */
    BOOL  userEnabled;                       /* defaults to TRUE */
    BOOL  userHasRegion;                     /* TRUE if region keys exist in user config */
    float userRegionXPct;
    float userRegionYPct;
    float userRegionWPct;
    float userRegionHPct;
    BOOL  userHasCooldown;                   /* TRUE if user CooldownSec key exists */
    int   userCooldownSec;

    /* ── Runtime state (buffer thread only) ── */
    ULONGLONG lastTriggerMs;                 /* cooldown timestamp, persists across sampler restarts */
} GameProfile;

/* Resolve the active region (user override if present, else catalog default).
 * Returns FALSE if neither produces a usable rect (W or H <= 0). */
BOOL GameProfile_GetActiveRegion(const GameProfile* p, float* outX, float* outY,
                                 float* outW, float* outH);

/* Resolve the active cooldown in seconds (user override if present, else default). */
int GameProfile_GetActiveCooldownSec(const GameProfile* p);

/* ─── Catalog ─── */

/* Build the catalog: Default, then <exeDir>\games\*.ini, then [Game.<id>]
 * user games. On the first load that finds no [Game.default], every
 * profile's lengths are migrated from [ReplayBuffer] Duration and [AutoClip]
 * DelaySec and written. A profile with no saved lengths later gets Default's.
 * Idempotent. Returns the number of slots. */
int GameProfile_LoadCatalog(void);

/* Number of slots, including removed ones. */
int GameProfile_GetCount(void);

/* Profile in slot idx, or NULL if out of range or removed. */
GameProfile* GameProfile_GetByIndex(int idx);

/* The Default profile. Never NULL after LoadCatalog. */
GameProfile* GameProfile_Default(void);

/* Clamp and store a profile's clip lengths and write them to [Game.<id>]. */
void GameProfile_SetClip(GameProfile* p, int beforeSec, int afterSec);

/* Both clip lengths as one pair. Off the UI thread, read them only this way. */
void GameProfile_GetClip(const GameProfile* p, int* beforeSec, int* afterSec);

/* The replay buffer length the catalog needs: the longest before + after of
 * any profile, at least shortClipSeconds, clamped to the replay range.
 * *longest (optional) receives the profile that sets it, or NULL when the
 * short clip does. */
int GameProfile_BufferSeconds(int shortClipSeconds, const GameProfile** longest);

/* Add a clip-only profile for a running program, named by its basename
 * (with or without .exe), with Default's lengths. NULL when the catalog is
 * full or a profile already claims that exe or id. */
GameProfile* GameProfile_AddUser(const char* exeBasename);

/* Remove a user-added profile: delete its ini sections and hide its slot.
 * FALSE for a shipped profile or Default. */
BOOL GameProfile_Remove(GameProfile* p);

/* Look up profile by id (case-insensitive). NULL if not found. */
GameProfile* GameProfile_FindById(const char* id);

/* Look up profile by exe basename (case-insensitive, with or without .exe
 * suffix). NULL if no profile claims that exe. Ignores the auto-clip
 * switches: only detection honours them. */
GameProfile* GameProfile_FindByExe(const char* exeBasename);

/* Resolve the foreground process to a profile (or NULL).
 * Calls GetForegroundWindow + QueryFullProcessImageName internally.
 * Cheap enough to call per-frame on the buffer thread. */
GameProfile* GameProfile_GetForegroundMatch(void);

/* Returns TRUE if hwnd has changed since the last call (per-thread state
 * intended for use by the buffer thread's foreground-change polling).
 * On first call returns TRUE so callers re-resolve. */
BOOL GameProfile_ForegroundChanged(HWND* lastSeen);

/* Persist user override fields (Enabled, Region*, CooldownSec) to
 * lwsr_config.ini under [AutoClip.<id>]. Called when calibration finishes
 * or when the per-game enable checkbox toggles. */
void GameProfile_SaveUserOverrides(const GameProfile* p);

/* Free everything. Call at app shutdown. */
void GameProfile_Shutdown(void);

#endif /* GAME_PROFILE_H */
