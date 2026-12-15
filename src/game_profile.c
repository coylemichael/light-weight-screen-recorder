/*
 * game_profile.c - Catalog of game profiles: clip lengths and auto-clip detection
 *
 * Shipped profiles live in <exeDir>\games\*.ini. The filename (without
 * extension, lowercased) is the profile id and the section suffix in
 * lwsr_config.ini. Games the user added live in [Game.<id>] sections.
 *
 * Foreground-match lookup is O(profiles * exes) — linear is fine at this
 * scale and we only hit it on HWND changes from the buffer thread.
 */

#include "game_profile.h"
#include "logger.h"
#include "constants.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <psapi.h>

#pragma comment(lib, "psapi.lib")

/* Catalog (single instance per process). Slots never move; see the header. */
static GameProfile g_profiles[GAME_PROFILE_MAX_PROFILES];
static volatile LONG g_profileCount = 0;
static BOOL g_loaded = FALSE;

static int ClampInt(int v, int lo, int hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

/* ─── Helpers ─── */

/* Resolve the directory containing the running exe (with trailing backslash).
 * Returns FALSE on failure. */
static BOOL GetExeDir(char* out, size_t outSize)
{
    DWORD n = GetModuleFileNameA(NULL, out, (DWORD)outSize);
    if (n == 0 || n >= outSize) return FALSE;
    char* slash = strrchr(out, '\\');
    if (!slash) return FALSE;
    *(slash + 1) = '\0';
    return TRUE;
}

/* Build the path to lwsr_config.ini (where user overrides live). */
static void GetUserConfigPath(char* out, size_t outSize)
{
    if (!GetExeDir(out, outSize)) {
        strncpy(out, "lwsr_config.ini", outSize - 1);
        out[outSize - 1] = '\0';
        return;
    }
    strncat(out, "lwsr_config.ini", outSize - strlen(out) - 1);
}

/* lowercase in place (ASCII only — INI ids are ASCII). */
static void StrLowerAscii(char* s)
{
    for (; *s; s++) if (*s >= 'A' && *s <= 'Z') *s = (char)(*s + 32);
}

/* Trim leading/trailing whitespace in place. */
static void StrTrim(char* s)
{
    char* p = s;
    while (*p == ' ' || *p == '\t') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t len = strlen(s);
    while (len > 0 && (s[len-1] == ' ' || s[len-1] == '\t' ||
                       s[len-1] == '\r' || s[len-1] == '\n')) {
        s[--len] = '\0';
    }
}

/* Strip a trailing ".exe" (case-insensitive). Returns input length after strip. */
static void StripExeSuffix(char* s)
{
    size_t len = strlen(s);
    if (len >= 4 && _stricmp(s + len - 4, ".exe") == 0) {
        s[len - 4] = '\0';
    }
}

/* Build a profile id from an INI filename (lowercase, strip .ini). */
static void IdFromFilename(const char* filename, char* out, size_t outSize)
{
    strncpy(out, filename, outSize - 1);
    out[outSize - 1] = '\0';
    size_t len = strlen(out);
    if (len >= 4 && _stricmp(out + len - 4, ".ini") == 0) {
        out[len - 4] = '\0';
    }
    StrLowerAscii(out);
}

/* Parse a comma-separated list. Writes up to maxCount entries into out[][],
 * each truncated to entryLen-1 chars. Returns the number written. */
static int ParseCsvList(const char* csv, char (*out)[GAME_PROFILE_TEMPLATE_LEN],
                        int maxCount)
{
    int n = 0;
    const char* p = csv;
    while (*p && n < maxCount) {
        while (*p == ' ' || *p == ',') p++;
        if (!*p) break;
        const char* start = p;
        while (*p && *p != ',') p++;
        size_t len = (size_t)(p - start);
        while (len > 0 && (start[len-1] == ' ' || start[len-1] == '\t')) len--;
        if (len == 0) continue;
        if (len >= GAME_PROFILE_TEMPLATE_LEN) len = GAME_PROFILE_TEMPLATE_LEN - 1;
        memcpy(out[n], start, len);
        out[n][len] = '\0';
        n++;
    }
    return n;
}

/* GetPrivateProfileString wrapper that returns a float (atof). */
static float ReadFloat(const char* section, const char* key, float fallback,
                       const char* path)
{
    char buf[32];
    char defBuf[32];
    snprintf(defBuf, sizeof(defBuf), "%.6f", fallback);
    GetPrivateProfileStringA(section, key, defBuf, buf, sizeof(buf), path);
    return (float)atof(buf);
}

/* GetPrivateProfileString that distinguishes "missing" from "present with default". */
static BOOL ReadKeyExists(const char* section, const char* key, const char* path)
{
    char buf[16];  /* holds the whole sentinel, or the compare below never matches */
    /* Use a sentinel that no legit value will match. */
    DWORD n = GetPrivateProfileStringA(section, key, "\x01__missing__", buf, sizeof(buf), path);
    if (n == 0) return FALSE;
    return strcmp(buf, "\x01__missing__") != 0;
}

static void ParseExes(GameProfile* p, const char* csv)
{
    p->exeCount = ParseCsvList(csv, (char (*)[GAME_PROFILE_TEMPLATE_LEN])p->exes,
                               GAME_PROFILE_MAX_EXES);
    /* Strip .exe suffix and lowercase each exe for fast compare */
    for (int i = 0; i < p->exeCount; i++) {
        StrTrim(p->exes[i]);
        StripExeSuffix(p->exes[i]);
        StrLowerAscii(p->exes[i]);
    }
}

/* ─── Clip lengths ─── */

/* The UI thread writes a profile's clip pair and the scan worker reads it,
 * so a kill never pairs a new after with an old before. Leaf lock. */
static SRWLOCK g_clipLock = SRWLOCK_INIT;

static void StoreClip(GameProfile* p, int beforeSec, int afterSec)
{
    int after = ClampInt(afterSec, 0, PROFILE_AFTER_MAX_SECS);
    int before = ClampInt(beforeSec, PROFILE_BEFORE_MIN_SECS, REPLAY_DURATION_MAX_SECS - after);
    AcquireSRWLockExclusive(&g_clipLock);
    p->clipBeforeSec = before;
    p->clipAfterSec = after;
    ReleaseSRWLockExclusive(&g_clipLock);
}

void GameProfile_GetClip(const GameProfile* p, int* beforeSec, int* afterSec)
{
    LWSR_ASSERT(p != NULL && beforeSec != NULL && afterSec != NULL);
    AcquireSRWLockShared(&g_clipLock);
    *beforeSec = p->clipBeforeSec;
    *afterSec = p->clipAfterSec;
    ReleaseSRWLockShared(&g_clipLock);
}

static void WriteClip(const GameProfile* p, const char* userConfigPath)
{
    char section[GAME_PROFILE_ID_LEN + 8];
    char buf[16];
    snprintf(section, sizeof(section), "Game.%s", p->id);
    snprintf(buf, sizeof(buf), "%d", p->clipBeforeSec);
    WritePrivateProfileStringA(section, "BeforeSec", buf, userConfigPath);
    snprintf(buf, sizeof(buf), "%d", p->clipAfterSec);
    WritePrivateProfileStringA(section, "AfterSec", buf, userConfigPath);
}

/* Runs once: the first load that finds no [Game.default] gives every profile
 * the 1.5.0 Duration before the trigger, so no save key reaches back less
 * than before, and an after of DelaySec only where auto-clip was on, so an
 * auto-clip keeps its wait. Every later load reads the saved numbers, and a
 * profile without them takes Default's. Every profile ends with saved
 * numbers. */
static void LoadClipLengths(const char* userConfigPath)
{
    int count = (int)g_profileCount;
    BOOL migrate = !ReadKeyExists("Game." GAME_PROFILE_DEFAULT_ID, "BeforeSec", userConfigPath);
    int duration = GetPrivateProfileIntA("ReplayBuffer", "Duration", REPLAY_DURATION_DEFAULT, userConfigPath);
    int delay = ClampInt(GetPrivateProfileIntA("AutoClip", "DelaySec", AUTOCLIP_DELAY_DEFAULT_SEC, userConfigPath),
                         AUTOCLIP_DELAY_MIN_SEC, AUTOCLIP_DELAY_MAX_SEC);
    BOOL autoClipOn = GetPrivateProfileIntA("AutoClip", "Enabled", 0, userConfigPath) != 0;

    for (int i = 0; i < count; i++) {
        GameProfile* p = &g_profiles[i];
        char section[GAME_PROFILE_ID_LEN + 8];
        snprintf(section, sizeof(section), "Game.%s", p->id);
        if (migrate) {
            BOOL autoClipped = autoClipOn && p->hasDetection && p->userEnabled;
            StoreClip(p, duration, autoClipped ? delay : 0);
        } else if (ReadKeyExists(section, "BeforeSec", userConfigPath)) {
            StoreClip(p, GetPrivateProfileIntA(section, "BeforeSec", 0, userConfigPath),
                      GetPrivateProfileIntA(section, "AfterSec", 0, userConfigPath));
            continue;
        } else {
            StoreClip(p, g_profiles[0].clipBeforeSec, g_profiles[0].clipAfterSec);
        }
        WriteClip(p, userConfigPath);
    }
    if (migrate) {
        Logger_Log("GameProfile: migrated clip lengths (Duration=%d, DelaySec=%d, auto-clip %s)\n",
                   duration, delay, autoClipOn ? "on" : "off");
    }
}

/* ─── User overrides ─── */

static void LoadUserOverrides(GameProfile* p, const char* userConfigPath)
{
    char section[GAME_PROFILE_ID_LEN + 16];
    snprintf(section, sizeof(section), "AutoClip.%s", p->id);

    p->userEnabled = GetPrivateProfileIntA(section, "Enabled", 1, userConfigPath) ? TRUE : FALSE;

    if (ReadKeyExists(section, "RegionWPct", userConfigPath)) {
        p->userRegionXPct = ReadFloat(section, "RegionXPct", 0.0f, userConfigPath);
        p->userRegionYPct = ReadFloat(section, "RegionYPct", 0.0f, userConfigPath);
        p->userRegionWPct = ReadFloat(section, "RegionWPct", 0.0f, userConfigPath);
        p->userRegionHPct = ReadFloat(section, "RegionHPct", 0.0f, userConfigPath);
        if (p->userRegionWPct > 0.0f && p->userRegionHPct > 0.0f) {
            p->userHasRegion = TRUE;
        }
    }

    if (ReadKeyExists(section, "CooldownSec", userConfigPath)) {
        p->userCooldownSec = GetPrivateProfileIntA(section, "CooldownSec",
                                                   p->defaultCooldownSec, userConfigPath);
        if (p->userCooldownSec < AUTOCLIP_COOLDOWN_MIN_SEC) p->userCooldownSec = AUTOCLIP_COOLDOWN_MIN_SEC;
        if (p->userCooldownSec > AUTOCLIP_COOLDOWN_MAX_SEC) p->userCooldownSec = AUTOCLIP_COOLDOWN_MAX_SEC;
        p->userHasCooldown = TRUE;
    }
}

/* ─── Legacy migration ─── */

/* If the legacy single-region keys exist under [AutoClip] and the user has
 * no [AutoClip.marathon] overrides yet, migrate them. Then strip the legacy
 * keys so we never read them again. */
static void MigrateLegacyMarathonRegion(const char* userConfigPath)
{
    GameProfile* marathon = GameProfile_FindById("marathon");
    if (!marathon || marathon->userHasRegion) return;

    if (!ReadKeyExists("AutoClip", "killfeedWPct", userConfigPath)) return;

    float x = ReadFloat("AutoClip", "killfeedXPct", 0.0f, userConfigPath);
    float y = ReadFloat("AutoClip", "killfeedYPct", 0.0f, userConfigPath);
    float w = ReadFloat("AutoClip", "killfeedWPct", 0.0f, userConfigPath);
    float h = ReadFloat("AutoClip", "killfeedHPct", 0.0f, userConfigPath);

    if (w <= 0.0f || h <= 0.0f) return;

    marathon->userHasRegion = TRUE;
    marathon->userRegionXPct = x;
    marathon->userRegionYPct = y;
    marathon->userRegionWPct = w;
    marathon->userRegionHPct = h;

    GameProfile_SaveUserOverrides(marathon);

    /* Strip the legacy keys (write NULL → delete) */
    WritePrivateProfileStringA("AutoClip", "killfeedXPct", NULL, userConfigPath);
    WritePrivateProfileStringA("AutoClip", "killfeedYPct", NULL, userConfigPath);
    WritePrivateProfileStringA("AutoClip", "killfeedWPct", NULL, userConfigPath);
    WritePrivateProfileStringA("AutoClip", "killfeedHPct", NULL, userConfigPath);
    /* Also clean up other dead keys observed in lwsr_config.ini */
    WritePrivateProfileStringA("AutoClip", "badgeXPct", NULL, userConfigPath);
    WritePrivateProfileStringA("AutoClip", "badgeYPct", NULL, userConfigPath);
    WritePrivateProfileStringA("AutoClip", "badgeWPct", NULL, userConfigPath);
    WritePrivateProfileStringA("AutoClip", "badgeHPct", NULL, userConfigPath);
    WritePrivateProfileStringA("AutoClip", "PlayerName", NULL, userConfigPath);
    WritePrivateProfileStringA("AutoClip", "ShowName", NULL, userConfigPath);
    WritePrivateProfileStringA("AutoClip", "ShowProcessing", NULL, userConfigPath);

    Logger_Log("GameProfile: migrated legacy killfeed region to [AutoClip.marathon]\n");
}

/* ─── Profile parsing ─── */

static BOOL ParseProfileFile(const char* iniPath, const char* filename, GameProfile* p)
{
    memset(p, 0, sizeof(*p));
    p->userEnabled = TRUE;

    IdFromFilename(filename, p->id, sizeof(p->id));
    if (!p->id[0]) return FALSE;

    /* [Profile] */
    GetPrivateProfileStringA("Profile", "Name", p->id,
                             p->displayName, sizeof(p->displayName), iniPath);

    char exesBuf[GAME_PROFILE_MAX_EXES * GAME_PROFILE_EXE_LEN];
    GetPrivateProfileStringA("Profile", "Exes", "", exesBuf, sizeof(exesBuf), iniPath);
    if (!exesBuf[0]) {
        Logger_Log("GameProfile: '%s' has no Exes= entry, skipping\n", filename);
        return FALSE;
    }
    ParseExes(p, exesBuf);

    /* [Detection] is optional: without templates the profile sets clip lengths only. */
    char tmplsBuf[GAME_PROFILE_MAX_TEMPLATES * GAME_PROFILE_TEMPLATE_LEN];
    GetPrivateProfileStringA("Detection", "Templates", "", tmplsBuf, sizeof(tmplsBuf), iniPath);
    p->templateCount = ParseCsvList(tmplsBuf, p->templates, GAME_PROFILE_MAX_TEMPLATES);
    for (int i = 0; i < p->templateCount; i++) StrTrim(p->templates[i]);
    p->hasDetection = p->templateCount > 0;
    if (!p->hasDetection) return TRUE;

    char methodBuf[32];
    GetPrivateProfileStringA("Detection", "Method", "Template",
                             methodBuf, sizeof(methodBuf), iniPath);
    if (_stricmp(methodBuf, "Template") != 0) {
        Logger_Log("GameProfile: '%s' Method=%s not supported (only Template), skipping\n",
                   filename, methodBuf);
        return FALSE;
    }

    GetPrivateProfileStringA("Detection", "TemplatesDir", p->id,
                             p->templatesDir, sizeof(p->templatesDir), iniPath);

    p->templateThreshold = ReadFloat("Detection", "TemplateThreshold", 0.80f, iniPath);
    if (p->templateThreshold < 0.1f) p->templateThreshold = 0.1f;
    if (p->templateThreshold > 1.0f) p->templateThreshold = 1.0f;

    p->defaultCooldownSec = GetPrivateProfileIntA("Detection", "CooldownSec", 10, iniPath);
    if (p->defaultCooldownSec < AUTOCLIP_COOLDOWN_MIN_SEC) p->defaultCooldownSec = AUTOCLIP_COOLDOWN_MIN_SEC;
    if (p->defaultCooldownSec > AUTOCLIP_COOLDOWN_MAX_SEC) p->defaultCooldownSec = AUTOCLIP_COOLDOWN_MAX_SEC;

    /* SaveLabel defaults to "<DisplayName>_Kill" for backward compatibility */
    {
        char defaultLabel[GAME_PROFILE_LABEL_LEN];
        snprintf(defaultLabel, sizeof(defaultLabel), "%s_Kill", p->displayName);
        GetPrivateProfileStringA("Detection", "SaveLabel", defaultLabel,
                                 p->saveLabel, sizeof(p->saveLabel), iniPath);
    }

    /* [DefaultRegion] */
    p->defaultRegionXPct = ReadFloat("DefaultRegion", "XPct", 0.0f, iniPath);
    p->defaultRegionYPct = ReadFloat("DefaultRegion", "YPct", 0.0f, iniPath);
    p->defaultRegionWPct = ReadFloat("DefaultRegion", "WPct", 0.0f, iniPath);
    p->defaultRegionHPct = ReadFloat("DefaultRegion", "HPct", 0.0f, iniPath);

    return TRUE;
}

/* ─── Public API ─── */

static void LoadShippedProfiles(const char* exeDir)
{
    char glob[MAX_PATH];
    snprintf(glob, sizeof(glob), "%sgames\\*.ini", exeDir);

    WIN32_FIND_DATAA fd;
    HANDLE hFind = FindFirstFileA(glob, &fd);
    if (hFind == INVALID_HANDLE_VALUE) {
        Logger_Log("GameProfile: no games\\*.ini found at %s\n", glob);
        return;
    }

    do {
        if (g_profileCount >= GAME_PROFILE_MAX_PROFILES) {
            Logger_Log("GameProfile: catalog cap (%d) reached, ignoring '%s'\n",
                       GAME_PROFILE_MAX_PROFILES, fd.cFileName);
            break;
        }
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;

        char iniPath[MAX_PATH];
        snprintf(iniPath, sizeof(iniPath), "%sgames\\%s", exeDir, fd.cFileName);

        GameProfile* p = &g_profiles[g_profileCount];
        if (!ParseProfileFile(iniPath, fd.cFileName, p)) continue;
        if (GameProfile_FindById(p->id)) {
            Logger_Log("GameProfile: '%s' reuses id '%s', skipping\n", fd.cFileName, p->id);
            continue;
        }
        g_profileCount++;
    } while (FindNextFileA(hFind, &fd));
    FindClose(hFind);
}

/* [Game.<id>] sections with Exes= are games the user added. The others only
 * hold the lengths of a shipped profile or Default. */
static void LoadUserGames(const char* userConfigPath)
{
    char names[8192];
    DWORD n = GetPrivateProfileSectionNamesA(names, sizeof(names), userConfigPath);
    for (const char* s = names; n > 0 && *s; s += strlen(s) + 1) {
        char exesBuf[GAME_PROFILE_MAX_EXES * GAME_PROFILE_EXE_LEN];
        char id[GAME_PROFILE_ID_LEN];
        if (_strnicmp(s, "Game.", 5) != 0) continue;
        GetPrivateProfileStringA(s, "Exes", "", exesBuf, sizeof(exesBuf), userConfigPath);
        if (!exesBuf[0]) continue;
        strncpy(id, s + 5, sizeof(id) - 1);
        id[sizeof(id) - 1] = '\0';
        StrLowerAscii(id);
        if (!id[0] || GameProfile_FindById(id)) {
            Logger_Log("GameProfile: [%s] has no new id, skipping\n", s);
            continue;
        }
        if (g_profileCount >= GAME_PROFILE_MAX_PROFILES) {
            Logger_Log("GameProfile: catalog cap (%d) reached, ignoring [%s]\n",
                       GAME_PROFILE_MAX_PROFILES, s);
            break;
        }
        GameProfile* p = &g_profiles[g_profileCount];
        memset(p, 0, sizeof(*p));
        strncpy(p->id, id, sizeof(p->id) - 1);
        GetPrivateProfileStringA(s, "Name", p->id, p->displayName, sizeof(p->displayName), userConfigPath);
        ParseExes(p, exesBuf);
        p->userAdded = TRUE;
        p->userEnabled = TRUE;
        g_profileCount++;
    }
}

int GameProfile_LoadCatalog(void)
{
    char exeDir[MAX_PATH];
    char userConfigPath[MAX_PATH];

    if (g_loaded) return g_profileCount;
    g_loaded = TRUE;

    GameProfile* def = &g_profiles[0];
    memset(def, 0, sizeof(*def));
    strncpy(def->id, GAME_PROFILE_DEFAULT_ID, sizeof(def->id) - 1);
    strncpy(def->displayName, "Everything else", sizeof(def->displayName) - 1);
    def->userEnabled = TRUE;
    g_profileCount = 1;

    GetUserConfigPath(userConfigPath, sizeof(userConfigPath));
    if (GetExeDir(exeDir, sizeof(exeDir))) {
        LoadShippedProfiles(exeDir);
    } else {
        Logger_Log("GameProfile: cannot resolve exe dir, no shipped profiles\n");
    }
    LoadUserGames(userConfigPath);
    for (int i = 1; i < g_profileCount; i++) {
        LoadUserOverrides(&g_profiles[i], userConfigPath);
    }
    MigrateLegacyMarathonRegion(userConfigPath);
    LoadClipLengths(userConfigPath);

    for (int i = 0; i < g_profileCount; i++) {
        const GameProfile* p = &g_profiles[i];
        Logger_Log("GameProfile: loaded '%s' (id=%s, exes=%d, templates=%d, enabled=%d, user=%d, before=%d, after=%d)\n",
                   p->displayName, p->id, p->exeCount, p->templateCount, p->userEnabled,
                   p->userAdded, p->clipBeforeSec, p->clipAfterSec);
    }
    Logger_Log("GameProfile: catalog loaded with %d profile(s)\n", (int)g_profileCount);
    return g_profileCount;
}

int GameProfile_GetCount(void) { return g_profileCount; }

GameProfile* GameProfile_GetByIndex(int idx)
{
    if (idx < 0 || idx >= g_profileCount || g_profiles[idx].removed) return NULL;
    return &g_profiles[idx];
}

GameProfile* GameProfile_Default(void)
{
    return g_loaded ? &g_profiles[0] : NULL;
}

GameProfile* GameProfile_FindById(const char* id)
{
    int count = (int)g_profileCount;
    if (!id) return NULL;
    for (int i = 0; i < count; i++) {
        if (!g_profiles[i].removed && _stricmp(g_profiles[i].id, id) == 0) return &g_profiles[i];
    }
    return NULL;
}

void GameProfile_SetClip(GameProfile* p, int beforeSec, int afterSec)
{
    char userConfigPath[MAX_PATH];
    LWSR_ASSERT(p != NULL);
    if (!p) return;
    StoreClip(p, beforeSec, afterSec);
    GetUserConfigPath(userConfigPath, sizeof(userConfigPath));
    WriteClip(p, userConfigPath);
}

int GameProfile_BufferSeconds(int shortClipSeconds, const GameProfile** longest)
{
    int count = (int)g_profileCount;
    int best = shortClipSeconds;
    const GameProfile* who = NULL;
    for (int i = 0; i < count; i++) {
        const GameProfile* p = &g_profiles[i];
        if (p->removed || p->clipBeforeSec + p->clipAfterSec <= best) continue;
        best = p->clipBeforeSec + p->clipAfterSec;
        who = p;
    }
    if (longest) *longest = who;
    return ClampInt(best, REPLAY_DURATION_MIN_SECS, REPLAY_DURATION_MAX_SECS);
}

GameProfile* GameProfile_AddUser(const char* exeBasename)
{
    char name[GAME_PROFILE_NAME_LEN];
    char id[GAME_PROFILE_ID_LEN];
    char userConfigPath[MAX_PATH];
    char section[GAME_PROFILE_ID_LEN + 8];
    char exeValue[GAME_PROFILE_EXE_LEN + 8];

    if (!g_loaded || !exeBasename || !exeBasename[0]) return NULL;
    strncpy(name, exeBasename, sizeof(name) - 1);
    name[sizeof(name) - 1] = '\0';
    StripExeSuffix(name);
    strncpy(id, name, sizeof(id) - 1);
    id[sizeof(id) - 1] = '\0';
    StrLowerAscii(id);
    if (!id[0] || GameProfile_FindById(id) || GameProfile_FindByExe(id)) return NULL;
    if (g_profileCount >= GAME_PROFILE_MAX_PROFILES) {
        Logger_Log("GameProfile: catalog full (%d), cannot add '%s'\n", GAME_PROFILE_MAX_PROFILES, name);
        return NULL;
    }

    GameProfile* p = &g_profiles[g_profileCount];
    memset(p, 0, sizeof(*p));
    strncpy(p->id, id, sizeof(p->id) - 1);
    strncpy(p->displayName, name, sizeof(p->displayName) - 1);
    ParseExes(p, id);
    p->userAdded = TRUE;
    p->userEnabled = TRUE;
    StoreClip(p, g_profiles[0].clipBeforeSec, g_profiles[0].clipAfterSec);

    GetUserConfigPath(userConfigPath, sizeof(userConfigPath));
    snprintf(section, sizeof(section), "Game.%s", p->id);
    snprintf(exeValue, sizeof(exeValue), "%s.exe", p->exes[0]);
    WritePrivateProfileStringA(section, "Name", p->displayName, userConfigPath);
    WritePrivateProfileStringA(section, "Exes", exeValue, userConfigPath);
    WriteClip(p, userConfigPath);

    InterlockedIncrement(&g_profileCount);
    Logger_Log("GameProfile: added '%s' (id=%s, before=%d, after=%d)\n",
               p->displayName, p->id, p->clipBeforeSec, p->clipAfterSec);
    return p;
}

BOOL GameProfile_Remove(GameProfile* p)
{
    char userConfigPath[MAX_PATH];
    char section[GAME_PROFILE_ID_LEN + 16];

    if (!p || !p->userAdded || p->removed) return FALSE;
    InterlockedExchange(&p->removed, 1);
    GetUserConfigPath(userConfigPath, sizeof(userConfigPath));
    snprintf(section, sizeof(section), "Game.%s", p->id);
    WritePrivateProfileStringA(section, NULL, NULL, userConfigPath);
    snprintf(section, sizeof(section), "AutoClip.%s", p->id);
    WritePrivateProfileStringA(section, NULL, NULL, userConfigPath);
    Logger_Log("GameProfile: removed '%s' (id=%s)\n", p->displayName, p->id);
    return TRUE;
}

GameProfile* GameProfile_FindByExe(const char* exeBasename)
{
    if (!exeBasename || !exeBasename[0]) return NULL;

    char needle[GAME_PROFILE_EXE_LEN];
    strncpy(needle, exeBasename, sizeof(needle) - 1);
    needle[sizeof(needle) - 1] = '\0';
    StripExeSuffix(needle);
    StrLowerAscii(needle);

    int count = (int)g_profileCount;
    for (int i = 0; i < count; i++) {
        GameProfile* p = &g_profiles[i];
        if (p->removed) continue;
        for (int e = 0; e < p->exeCount; e++) {
            if (strcmp(needle, p->exes[e]) == 0) return p;
        }
    }
    return NULL;
}

GameProfile* GameProfile_GetForegroundMatch(void)
{
    HWND fg = GetForegroundWindow();
    if (!fg) return NULL;

    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (!pid) return NULL;

    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) return NULL;

    char exePath[MAX_PATH];
    DWORD pathSize = MAX_PATH;
    BOOL ok = QueryFullProcessImageNameA(hProc, 0, exePath, &pathSize);
    CloseHandle(hProc);
    if (!ok) return NULL;

    const char* slash = strrchr(exePath, '\\');
    const char* base = slash ? slash + 1 : exePath;
    return GameProfile_FindByExe(base);
}

BOOL GameProfile_ForegroundChanged(HWND* lastSeen)
{
    if (!lastSeen) return FALSE;
    HWND cur = GetForegroundWindow();
    if (cur == *lastSeen) return FALSE;
    *lastSeen = cur;
    return TRUE;
}

void GameProfile_SaveUserOverrides(const GameProfile* p)
{
    if (!p) return;

    char userConfigPath[MAX_PATH];
    GetUserConfigPath(userConfigPath, sizeof(userConfigPath));

    char section[GAME_PROFILE_ID_LEN + 16];
    snprintf(section, sizeof(section), "AutoClip.%s", p->id);

    char buf[32];
    snprintf(buf, sizeof(buf), "%d", p->userEnabled ? 1 : 0);
    WritePrivateProfileStringA(section, "Enabled", buf, userConfigPath);

    if (p->userHasRegion) {
        snprintf(buf, sizeof(buf), "%.4f", p->userRegionXPct);
        WritePrivateProfileStringA(section, "RegionXPct", buf, userConfigPath);
        snprintf(buf, sizeof(buf), "%.4f", p->userRegionYPct);
        WritePrivateProfileStringA(section, "RegionYPct", buf, userConfigPath);
        snprintf(buf, sizeof(buf), "%.4f", p->userRegionWPct);
        WritePrivateProfileStringA(section, "RegionWPct", buf, userConfigPath);
        snprintf(buf, sizeof(buf), "%.4f", p->userRegionHPct);
        WritePrivateProfileStringA(section, "RegionHPct", buf, userConfigPath);
    }

    if (p->userHasCooldown) {
        snprintf(buf, sizeof(buf), "%d", p->userCooldownSec);
        WritePrivateProfileStringA(section, "CooldownSec", buf, userConfigPath);
    }
}

BOOL GameProfile_GetActiveRegion(const GameProfile* p, float* outX, float* outY,
                                 float* outW, float* outH)
{
    if (!p) return FALSE;
    float x, y, w, h;
    if (p->userHasRegion) {
        x = p->userRegionXPct; y = p->userRegionYPct;
        w = p->userRegionWPct; h = p->userRegionHPct;
    } else {
        x = p->defaultRegionXPct; y = p->defaultRegionYPct;
        w = p->defaultRegionWPct; h = p->defaultRegionHPct;
    }
    if (w <= 0.0f || h <= 0.0f) return FALSE;
    if (outX) *outX = x;
    if (outY) *outY = y;
    if (outW) *outW = w;
    if (outH) *outH = h;
    return TRUE;
}

int GameProfile_GetActiveCooldownSec(const GameProfile* p)
{
    if (!p) return AUTOCLIP_COOLDOWN_MIN_SEC;
    return p->userHasCooldown ? p->userCooldownSec : p->defaultCooldownSec;
}

void GameProfile_Shutdown(void)
{
    g_profileCount = 0;
    g_loaded = FALSE;
    memset(g_profiles, 0, sizeof(g_profiles));
}
