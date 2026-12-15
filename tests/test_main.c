/*
 * test_main.c - CPU tests for util, config, game profiles, markers, and the frame buffer
 */

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "clip_request.h"
#include "config.h"
#include "constants.h"
#include "frame_buffer.h"
#include "game_profile.h"
#include "markers.h"
#include "util.h"

/* frame_buffer.c's leak counters read g_config, which main.c defines in the app. */
AppConfig g_config;

static int g_failed = 0;
static int g_ran = 0;

#define EXPECT(cond) do { \
    g_ran++; \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failed++; \
    } \
} while (0)

static int join_path(char* out, size_t outSize, const char* dir, const char* leaf) {
    int n = snprintf(out, outSize, "%s\\%s", dir, leaf);
    return n > 0 && (size_t)n < outSize;
}

static int exe_dir(char* out, size_t outSize) {
    char path[MAX_PATH];
    DWORD n = GetModuleFileNameA(NULL, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return 0;
    char* slash = strrchr(path, '\\');
    if (!slash) return 0;
    *slash = '\0';
    if (strlen(path) + 1 > outSize) return 0;
    memcpy(out, path, strlen(path) + 1);
    return 1;
}

static int path_has_suffix_ci(const char* path, const char* suffix) {
    size_t pathLen = strlen(path);
    size_t suffixLen = strlen(suffix);
    if (pathLen < suffixLen) return 0;
    return _stricmp(path + pathLen - suffixLen, suffix) == 0;
}

static int setup_sandbox(char* exeDir, size_t exeDirSize, char* iniPath, size_t iniSize) {
    char marker[MAX_PATH];
    char fixture[32];

    if (!exe_dir(exeDir, exeDirSize)) {
        fprintf(stderr, "refusing to load config: cannot resolve the exe directory\n");
        return 0;
    }
    if (!join_path(iniPath, iniSize, exeDir, "lwsr_config.ini")) {
        fprintf(stderr, "refusing to load config: ini path does not fit\n");
        return 0;
    }
    if (path_has_suffix_ci(iniPath, "\\bin\\lwsr_config.ini")) {
        fprintf(stderr, "refusing to load config: %s is the owner's bin\\lwsr_config.ini\n", iniPath);
        return 0;
    }
    if (!join_path(marker, sizeof(marker), exeDir, "LWSR_TEST_SANDBOX") ||
        GetFileAttributesA(marker) == INVALID_FILE_ATTRIBUTES) {
        fprintf(stderr, "refusing to load config: sandbox marker missing beside %s\n", exeDir);
        return 0;
    }
    if (GetFileAttributesA(iniPath) == INVALID_FILE_ATTRIBUTES) {
        fprintf(stderr, "refusing to load config: fixture ini missing at %s\n", iniPath);
        return 0;
    }
    GetPrivateProfileStringA("Test", "Fixture", "", fixture, sizeof(fixture), iniPath);
    if (strcmp(fixture, "unit-tests") != 0) {
        fprintf(stderr, "refusing to load config: %s is not the unit-test fixture\n", iniPath);
        return 0;
    }
    return 1;
}

static void expect_bitrate_bounds(int width, int height, int fps, QualityPreset quality) {
    UINT32 bps = Util_VideoBitrateCeiling(width, height, fps, quality);
    EXPECT(bps >= (UINT32)MIN_BITRATE_BPS);
    EXPECT(bps <= (UINT32)MAX_BITRATE_BPS);
}

static void test_util(void) {
    static const int widths[] = {1280, 1920, 2560, 3840};
    static const int heights[] = {720, 1080, 1440, 2160};
    static const int fpsSteps[] = {30, 60, 120, 240};
    RECT source;
    RECT crop;
    RECT native;
    int cropW;
    int cropH;
    LARGE_INTEGER freq;
    LARGE_INTEGER start;
    LARGE_INTEGER end;
    LONGLONG ticks;
    LONGLONG hns;
    /* 26 hours is past the ~25.6 hour point where delta * 10000000 overflows
     * a signed 64-bit multiply at a 10 MHz counter. */
    const LONGLONG expectedHns = 26LL * 3600LL * 10000000LL;
    int i;

    for (i = 0; i < 4; i++) {
        expect_bitrate_bounds(widths[i], heights[i], 60, QUALITY_LOW);
        expect_bitrate_bounds(widths[i], heights[i], 60, QUALITY_MEDIUM);
        if (i > 0) {
            UINT32 prev = Util_VideoBitrateCeiling(widths[i - 1], heights[i - 1], 60, QUALITY_MEDIUM);
            UINT32 cur = Util_VideoBitrateCeiling(widths[i], heights[i], 60, QUALITY_MEDIUM);
            EXPECT(cur >= prev);
        }
    }
    for (i = 0; i < 4; i++) {
        expect_bitrate_bounds(1920, 1080, fpsSteps[i], QUALITY_MEDIUM);
        if (i > 0) {
            UINT32 prev = Util_VideoBitrateCeiling(1920, 1080, fpsSteps[i - 1], QUALITY_MEDIUM);
            UINT32 cur = Util_VideoBitrateCeiling(1920, 1080, fpsSteps[i], QUALITY_MEDIUM);
            EXPECT(cur >= prev);
        }
    }
    for (i = QUALITY_LOW + 1; i <= QUALITY_LOSSLESS; i++) {
        EXPECT(Util_VideoBitrateCeiling(3360, 1440, 60, (QualityPreset)i) >
               Util_VideoBitrateCeiling(3360, 1440, 60, (QualityPreset)(i - 1)));
        EXPECT(Util_QualityPresetQP((QualityPreset)i) < Util_QualityPresetQP((QualityPreset)(i - 1)));
    }
    expect_bitrate_bounds(1, 1, 1, QUALITY_LOW);
    expect_bitrate_bounds(7680, 4320, 240, QUALITY_LOSSLESS);

    source.left = 0;
    source.top = 0;
    source.right = 101;
    source.bottom = 100;
    crop = Util_CalculateAspectRect(source, 16, 9);
    cropW = crop.right - crop.left;
    cropH = crop.bottom - crop.top;
    EXPECT(cropW > 0);
    EXPECT(cropH > 0);
    EXPECT((cropW % 2) == 0);
    EXPECT((cropH % 2) == 0);
    EXPECT(crop.left >= source.left);
    EXPECT(crop.top >= source.top);
    EXPECT(crop.right <= source.right);
    EXPECT(crop.bottom <= source.bottom);

    native = Util_CalculateAspectRect(source, 0, 0);
    EXPECT(native.left == source.left);
    EXPECT(native.top == source.top);
    EXPECT(native.right == source.right);
    EXPECT(native.bottom == source.bottom);

    freq.QuadPart = 10000000LL;
    start.QuadPart = 5000000LL;
    ticks = 26LL * 3600LL * freq.QuadPart;
    end.QuadPart = start.QuadPart + ticks;
    hns = Util_QpcDeltaToHns(end, start, freq);
    EXPECT(hns > 0);
    EXPECT(hns == expectedHns);

    end.QuadPart = start.QuadPart + ticks + 1;
    hns = Util_QpcDeltaToHns(end, start, freq);
    EXPECT(hns == expectedHns + 1);
}

static int write_ini(const char* iniPath, const char* section, const char* key, const char* value) {
    return WritePrivateProfileStringA(section, key, value, iniPath) != 0;
}

static void test_config(const char* iniPath) {
    char temp[MAX_PATH];
    char savePath[MAX_PATH];
    AppConfig cfg;
    DWORD n;

    n = GetTempPathA(MAX_PATH, temp);
    EXPECT(n > 0 && n < MAX_PATH);
    snprintf(savePath, sizeof(savePath), "%slwsr-unit-test-saves", temp);
    EXPECT(write_ini(iniPath, "Recording", "SavePath", savePath));

    Config_Load(&cfg);
    EXPECT(cfg.replayShortSaveKey == VK_F7);
    EXPECT(cfg.replayShortClipSeconds == SHORT_CLIP_DEFAULT_SECS);
    EXPECT(cfg.replayFPS == DEFAULT_FPS);
    EXPECT(cfg.replayDuration == REPLAY_DURATION_MIN_SECS);
    EXPECT(cfg.quality == QUALITY_MEDIUM);
    EXPECT(cfg.replayAspectRatio == 0);
    EXPECT(cfg.audioVolume1 == 0);
    EXPECT(cfg.audioVolume2 == AUDIO_VOLUME_MAX);
    EXPECT(cfg.audioVolume3 == 100);
    EXPECT(cfg.frameTimingMode == FRAME_TIMING_VFR);
    EXPECT(strcmp(cfg.savePath, savePath) == 0);

    EXPECT(write_ini(iniPath, "ReplayBuffer", "FPS", "120"));
    EXPECT(write_ini(iniPath, "ReplayBuffer", "Duration", "30"));
    EXPECT(write_ini(iniPath, "Recording", "Quality", "0"));
    EXPECT(write_ini(iniPath, "ReplayBuffer", "AspectRatio", "7"));
    EXPECT(write_ini(iniPath, "Advanced", "FrameTiming", "1"));
    Config_Load(&cfg);
    EXPECT(cfg.replayFPS == 120);
    EXPECT(cfg.replayDuration == 30);
    EXPECT(cfg.quality == QUALITY_LOW);
    EXPECT(cfg.replayAspectRatio == 7);
    EXPECT(cfg.frameTimingMode == FRAME_TIMING_VFR);
    EXPECT(strcmp(cfg.savePath, savePath) == 0);

    EXPECT(write_ini(iniPath, "Advanced", "FrameTiming", "nope"));
    Config_Load(&cfg);
    EXPECT(cfg.frameTimingMode == FRAME_TIMING_CFR);

    EXPECT(write_ini(iniPath, "AutoClip", "CooldownSec", "99"));
    EXPECT(WritePrivateProfileStringA("AutoClip", "CooldownSec", NULL, iniPath));
    Config_Load(&cfg);
    Config_Save(&cfg);
    {
        char left[16];
        GetPrivateProfileStringA("AutoClip", "CooldownSec", "ABSENT", left, sizeof(left), iniPath);
        EXPECT(strcmp(left, "ABSENT") == 0);
    }

    EXPECT(cfg.barPlaced == FALSE);
    cfg.barPlaced = TRUE;
    cfg.barX = -1200;
    cfg.barY = -92;
    Config_Save(&cfg);
    cfg.barPlaced = FALSE;
    cfg.barX = 0;
    cfg.barY = 0;
    Config_Load(&cfg);
    EXPECT(cfg.barPlaced == TRUE);
    EXPECT(cfg.barX == -1200);
    EXPECT(cfg.barY == -92);
}

static int read_one_line(const char* path, char* buf, size_t bufSize, int* lineCount) {
    FILE* f = fopen(path, "r");
    char line[128];
    int count = 0;
    if (!f) return 0;
    buf[0] = '\0';
    while (fgets(line, sizeof(line), f)) {
        if (count == 0) {
            size_t len;
            strncpy(buf, line, bufSize - 1);
            buf[bufSize - 1] = '\0';
            len = strlen(buf);
            while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) {
                buf[--len] = '\0';
            }
        }
        count++;
    }
    fclose(f);
    *lineCount = count;
    return 1;
}

static void test_markers(void) {
    char temp[MAX_PATH];
    char root[MAX_PATH];
    char dottedDir[MAX_PATH];
    char videoPath[MAX_PATH];
    char sidecarPath[MAX_PATH];
    char wrongPath[MAX_PATH];
    char line[64] = "";
    int lineCount = 0;
    MarkerList list;
    FILE* video;
    DWORD n;

    n = GetTempPathA(MAX_PATH, temp);
    EXPECT(n > 0 && n < MAX_PATH);
    snprintf(root, sizeof(root), "%slwsr-marker-test", temp);
    snprintf(dottedDir, sizeof(dottedDir), "%s\\foo.bar", root);
    snprintf(videoPath, sizeof(videoPath), "%s\\clip", dottedDir);
    snprintf(sidecarPath, sizeof(sidecarPath), "%s\\clip.markers.txt", dottedDir);
    snprintf(wrongPath, sizeof(wrongPath), "%s\\foo.markers.txt", root);
    CreateDirectoryA(root, NULL);
    CreateDirectoryA(dottedDir, NULL);
    DeleteFileA(sidecarPath);
    DeleteFileA(wrongPath);

    video = fopen(videoPath, "wb");
    EXPECT(video != NULL);
    if (video) {
        EXPECT(fputc('V', video) == 'V');
        fclose(video);
    }

    Markers_Init(&list);
    EXPECT(Markers_Add(&list, 999) == TRUE);
    EXPECT(Markers_Add(&list, 3662001) == TRUE);
    EXPECT(Markers_Add(&list, 5000000) == TRUE);
    EXPECT(Markers_WriteSidecar(&list, videoPath, 1000, 3662001) == TRUE);
    EXPECT(read_one_line(sidecarPath, line, sizeof(line), &lineCount));
    EXPECT(lineCount == 1);
    EXPECT(strcmp(line, "01:01:01.001") == 0);
    EXPECT(GetFileAttributesA(wrongPath) == INVALID_FILE_ATTRIBUTES);

    video = fopen(videoPath, "rb");
    EXPECT(video != NULL);
    if (video) {
        EXPECT(fgetc(video) == 'V');
        fclose(video);
    }
}

static void test_profiles(const char* exeDir) {
    char marathonIni[MAX_PATH];
    char userIni[MAX_PATH];
    GameProfile* hit;
    GameProfile* disabled;

    EXPECT(join_path(marathonIni, sizeof(marathonIni), exeDir, "games\\marathon-test.ini"));
    EXPECT(GetFileAttributesA(marathonIni) != INVALID_FILE_ATTRIBUTES);

    EXPECT(GameProfile_LoadCatalog() == 4);
    hit = GameProfile_GetByIndex(0);
    EXPECT(hit != NULL && hit == GameProfile_Default());
    if (hit) {
        EXPECT(strcmp(hit->id, "default") == 0);
        EXPECT(strcmp(hit->displayName, "Everything else") == 0);
        EXPECT(hit->exeCount == 0);
        EXPECT(!hit->hasDetection);
    }
    hit = GameProfile_FindByExe("Destiny2.EXE");
    EXPECT(hit != NULL);
    if (hit) {
        EXPECT(strcmp(hit->id, "destiny2") == 0);
        EXPECT(strcmp(hit->displayName, "Destiny 2") == 0);
        EXPECT(!hit->hasDetection);
        EXPECT(hit->templateCount == 0);
        EXPECT(!hit->userAdded);
    }
    hit = GameProfile_FindByExe("Marathon.EXE");
    EXPECT(hit != NULL);
    if (hit) {
        EXPECT(strcmp(hit->id, "marathon-test") == 0);
        EXPECT(hit->templateCount == 4);
        EXPECT(strcmp(hit->templates[0], "runner_down") == 0);
        EXPECT(strcmp(hit->templates[1], "runner_down_assist") == 0);
        EXPECT(strcmp(hit->templates[2], "runner_elim") == 0);
        EXPECT(strcmp(hit->templates[3], "finisher") == 0);
        EXPECT(hit->hasDetection);
    }
    EXPECT(GameProfile_FindByExe("marathon") == hit);

    disabled = GameProfile_FindById("disabled-game");
    EXPECT(disabled != NULL);
    if (disabled) {
        EXPECT(disabled->userEnabled == FALSE);
    }
    /* Clip lengths and file names ignore the auto-clip switches. */
    EXPECT(disabled != NULL && GameProfile_FindByExe("disabledgame.exe") == disabled);
    EXPECT(disabled != NULL && GameProfile_FindByExe("disabledgame") == disabled);
    EXPECT(GameProfile_FindByExe("notepad.exe") == NULL);

    EXPECT(join_path(userIni, sizeof(userIni), exeDir, "lwsr_config.ini"));
    EXPECT(write_ini(userIni, "AutoClip", "CooldownSec", "5"));
    GameProfile_Shutdown();
    EXPECT(GameProfile_LoadCatalog() == 4);
    hit = GameProfile_FindById("marathon-test");
    EXPECT(hit != NULL);
    if (hit) {
        EXPECT(GameProfile_GetActiveCooldownSec(hit) == 30);
        hit->userCooldownSec = 12;
        hit->userHasCooldown = TRUE;
        GameProfile_SaveUserOverrides(hit);
    }
    GameProfile_Shutdown();
    EXPECT(GameProfile_LoadCatalog() == 4);
    hit = GameProfile_FindById("marathon-test");
    EXPECT(hit != NULL);
    if (hit) {
        EXPECT(hit->userHasCooldown == TRUE);
        EXPECT(hit->userCooldownSec == 12);
        EXPECT(GameProfile_GetActiveCooldownSec(hit) == 12);
    }
    EXPECT(GetPrivateProfileIntA("AutoClip.marathon-test", "CooldownSec", -1, userIni) == 12);
    EXPECT(GetPrivateProfileIntA("AutoClip", "CooldownSec", -1, userIni) == 5);
}

static const char* const k_catalogIds[] = { "default", "destiny2", "disabled-game", "marathon-test" };

static void clear_game_sections(const char* userIni) {
    char section[80];
    for (int i = 0; i < (int)ARRAYSIZE(k_catalogIds); i++) {
        snprintf(section, sizeof(section), "Game.%s", k_catalogIds[i]);
        WritePrivateProfileStringA(section, NULL, NULL, userIni);
    }
}

static void reload_catalog(void) {
    GameProfile_Shutdown();
    GameProfile_LoadCatalog();
}

static int clip_is(const char* id, int before, int after) {
    const GameProfile* p = GameProfile_FindById(id);
    if (!p) return 0;
    if (p->clipBeforeSec == before && p->clipAfterSec == after) return 1;
    fprintf(stderr, "  %s is %d/%d, want %d/%d\n", id, p->clipBeforeSec, p->clipAfterSec, before, after);
    return 0;
}

static int saved_clip_is(const char* userIni, const char* id, int before, int after) {
    char section[80];
    snprintf(section, sizeof(section), "Game.%s", id);
    return (int)GetPrivateProfileIntA(section, "BeforeSec", -1, userIni) == before &&
           (int)GetPrivateProfileIntA(section, "AfterSec", -1, userIni) == after;
}

/* The owner's 1.5.0 config: Duration=60, auto-clip on with a 30 s delay. */
static void test_profile_migration(const char* exeDir) {
    char userIni[MAX_PATH];
    const GameProfile* longest = NULL;

    EXPECT(join_path(userIni, sizeof(userIni), exeDir, "lwsr_config.ini"));
    clear_game_sections(userIni);
    EXPECT(write_ini(userIni, "ReplayBuffer", "Duration", "60"));
    EXPECT(write_ini(userIni, "AutoClip", "Enabled", "1"));
    EXPECT(write_ini(userIni, "AutoClip", "DelaySec", "30"));
    EXPECT(write_ini(userIni, "AutoClip.marathon-test", "Enabled", "1"));
    reload_catalog();

    EXPECT(clip_is("default", 60, 0));
    EXPECT(clip_is("marathon-test", 60, 30));
    EXPECT(clip_is("destiny2", 60, 0));
    EXPECT(clip_is("disabled-game", 60, 0));
    EXPECT(GameProfile_BufferSeconds(30, &longest) == 90);
    EXPECT(longest == GameProfile_FindById("marathon-test"));
    EXPECT(saved_clip_is(userIni, "default", 60, 0));
    EXPECT(saved_clip_is(userIni, "marathon-test", 60, 30));
    EXPECT(saved_clip_is(userIni, "destiny2", 60, 0));

    /* Runs once: the app then writes the derived length to Duration, and a
     * later start must not read it back into Default. */
    EXPECT(write_ini(userIni, "ReplayBuffer", "Duration", "140"));
    EXPECT(write_ini(userIni, "AutoClip", "DelaySec", "5"));
    reload_catalog();
    EXPECT(clip_is("default", 60, 0));
    EXPECT(clip_is("marathon-test", 60, 30));

    GameProfile_SetClip(GameProfile_FindById("marathon-test"), 120, 20);
    EXPECT(GameProfile_BufferSeconds(30, &longest) == 140);
    reload_catalog();
    EXPECT(clip_is("marathon-test", 120, 20));
    EXPECT(clip_is("default", 60, 0));
    GameProfile_SetClip(GameProfile_FindById("marathon-test"), 15, 15);
    EXPECT(GameProfile_BufferSeconds(30, &longest) == 60);
    EXPECT(longest == GameProfile_Default());

    /* A profile first seen after the migration takes Default's numbers. */
    GameProfile_SetClip(GameProfile_Default(), 20, 5);
    WritePrivateProfileStringA("Game.destiny2", NULL, NULL, userIni);
    reload_catalog();
    EXPECT(clip_is("destiny2", 20, 5));
    EXPECT(saved_clip_is(userIni, "destiny2", 20, 5));

    EXPECT(GameProfile_BufferSeconds(75, &longest) == 75);
    EXPECT(longest == NULL);
    EXPECT(GameProfile_BufferSeconds(5000, NULL) == REPLAY_DURATION_MAX_SECS);

    GameProfile_SetClip(GameProfile_Default(), 1, 999);
    EXPECT(clip_is("default", PROFILE_BEFORE_MIN_SECS, PROFILE_AFTER_MAX_SECS));
    GameProfile_SetClip(GameProfile_Default(), 1200, 300);
    EXPECT(clip_is("default", REPLAY_DURATION_MAX_SECS - 300, 300));
    EXPECT(GameProfile_BufferSeconds(30, NULL) == REPLAY_DURATION_MAX_SECS);

    /* Auto-clip off: nobody waits, and a 1 s buffer still keeps 5 s before. */
    clear_game_sections(userIni);
    EXPECT(write_ini(userIni, "ReplayBuffer", "Duration", "1"));
    EXPECT(write_ini(userIni, "AutoClip", "Enabled", "0"));
    EXPECT(write_ini(userIni, "AutoClip", "DelaySec", "30"));
    reload_catalog();
    EXPECT(clip_is("default", PROFILE_BEFORE_MIN_SECS, 0));
    EXPECT(clip_is("marathon-test", PROFILE_BEFORE_MIN_SECS, 0));

    clear_game_sections(userIni);
    WritePrivateProfileStringA("AutoClip", "Enabled", NULL, userIni);
    WritePrivateProfileStringA("AutoClip", "DelaySec", NULL, userIni);
    reload_catalog();
}

static void test_profile_user_games(const char* exeDir) {
    char userIni[MAX_PATH];
    char buf[64];
    GameProfile* marathon;
    GameProfile* added;
    GameProfile* extra[GAME_PROFILE_MAX_PROFILES];
    int extraCount = 0;
    int addedIndex = -1;

    EXPECT(join_path(userIni, sizeof(userIni), exeDir, "lwsr_config.ini"));
    reload_catalog();
    GameProfile_SetClip(GameProfile_Default(), 25, 3);
    marathon = GameProfile_FindById("marathon-test");

    added = GameProfile_AddUser("PioneerGame.exe");
    EXPECT(added != NULL);
    if (!added) return;
    EXPECT(strcmp(added->id, "pioneergame") == 0);
    EXPECT(strcmp(added->displayName, "PioneerGame") == 0);
    EXPECT(added->userAdded && !added->hasDetection);
    EXPECT(added->clipBeforeSec == 25 && added->clipAfterSec == 3);
    EXPECT(GameProfile_FindByExe("pioneergame.exe") == added);
    EXPECT(GameProfile_FindById("marathon-test") == marathon);
    GetPrivateProfileStringA("Game.pioneergame", "Name", "", buf, sizeof(buf), userIni);
    EXPECT(strcmp(buf, "PioneerGame") == 0);
    GetPrivateProfileStringA("Game.pioneergame", "Exes", "", buf, sizeof(buf), userIni);
    EXPECT(strcmp(buf, "pioneergame.exe") == 0);
    EXPECT(saved_clip_is(userIni, "pioneergame", 25, 3));

    EXPECT(GameProfile_AddUser("pioneergame") == NULL);
    EXPECT(GameProfile_AddUser("marathon.exe") == NULL);
    EXPECT(GameProfile_AddUser("default") == NULL);
    EXPECT(GameProfile_AddUser("") == NULL);

    reload_catalog();
    added = GameProfile_FindByExe("PioneerGame");
    EXPECT(added != NULL);
    if (!added) return;
    EXPECT(added->userAdded && !added->hasDetection);
    EXPECT(strcmp(added->displayName, "PioneerGame") == 0);
    EXPECT(added->clipBeforeSec == 25 && added->clipAfterSec == 3);
    for (int i = 0; i < GameProfile_GetCount(); i++) {
        if (GameProfile_GetByIndex(i) == added) addedIndex = i;
    }
    EXPECT(addedIndex > 0);

    GameProfile_SetClip(added, 600, 0);
    EXPECT(GameProfile_BufferSeconds(30, NULL) == 600);
    EXPECT(!GameProfile_Remove(GameProfile_FindById("marathon-test")));
    EXPECT(!GameProfile_Remove(GameProfile_Default()));
    EXPECT(GameProfile_Remove(added));
    EXPECT(!GameProfile_Remove(added));
    EXPECT(GameProfile_FindByExe("pioneergame") == NULL);
    EXPECT(GameProfile_FindById("pioneergame") == NULL);
    EXPECT(GameProfile_GetByIndex(addedIndex) == NULL);
    EXPECT(GameProfile_BufferSeconds(30, NULL) == 30);
    EXPECT(GetPrivateProfileIntA("Game.pioneergame", "BeforeSec", -1, userIni) == -1);
    EXPECT(strcmp(added->id, "pioneergame") == 0);

    /* The catalog is fixed-capacity: Add refuses when it is full and never
     * moves a slot. */
    for (int i = 0; i < GAME_PROFILE_MAX_PROFILES; i++) {
        char exe[32];
        snprintf(exe, sizeof(exe), "filler%d.exe", i);
        GameProfile* p = GameProfile_AddUser(exe);
        if (!p) break;
        extra[extraCount++] = p;
    }
    EXPECT(GameProfile_GetCount() == GAME_PROFILE_MAX_PROFILES);
    EXPECT(extraCount == GAME_PROFILE_MAX_PROFILES - addedIndex - 1);
    EXPECT(GameProfile_FindById("marathon-test") == marathon);
    for (int i = 0; i < extraCount; i++) GameProfile_Remove(extra[i]);
    reload_catalog();
    EXPECT(GameProfile_GetCount() == 4);
    clear_game_sections(userIni);
    reload_catalog();
}

static int write_text(const char* path, const char* text) {
    FILE* f = fopen(path, "wb");
    if (!f) return 0;
    fputs(text, f);
    fclose(f);
    return 1;
}

static int read_text(const char* path, char* buf, size_t bufSize) {
    FILE* f;
    size_t n;
    if (!buf || bufSize == 0) return 0;
    f = fopen(path, "rb");
    if (!f) return 0;
    n = fread(buf, 1, bufSize - 1, f);
    fclose(f);
    buf[n] = '\0';
    return 1;
}

static int file_exists(const char* path) {
    return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
}

static void test_clip_names(void) {
    char partial[MAX_PATH];
    char tiny[8];
    char longPath[MAX_PATH];

    EXPECT(Util_ClipInProgressPath("C:\\clips\\Game_20261214_153140.mp4",
                                   UTIL_CLIP_PARTIAL_SUFFIX, partial, sizeof(partial)));
    EXPECT(strcmp(partial, "C:\\clips\\Game_20261214_153140.lwsr-partial.mp4") == 0);
    EXPECT(Util_ClipHasSuffix(partial, UTIL_CLIP_PARTIAL_SUFFIX));
    EXPECT(Util_ClipHasSuffix(partial, ".mp4"));
    EXPECT(!Util_ClipHasSuffix("C:\\clips\\Game_20261214_153140.mp4", UTIL_CLIP_PARTIAL_SUFFIX));
    EXPECT(!Util_ClipHasSuffix("C:\\clips\\notes.lwsr-partial.mp4.txt", UTIL_CLIP_PARTIAL_SUFFIX));
    EXPECT(!Util_ClipHasSuffix("C:\\clips\\xlwsr-partial.mp4", UTIL_CLIP_PARTIAL_SUFFIX));

    EXPECT(Util_ClipInProgressPath("D:\\v\\Clip.MP4", UTIL_CLIP_PARTIAL_SUFFIX,
                                   partial, sizeof(partial)));
    EXPECT(strcmp(partial, "D:\\v\\Clip.lwsr-partial.mp4") == 0);

    EXPECT(Util_ClipInProgressPath("D:\\v\\Clip", UTIL_CLIP_RECORDING_SUFFIX,
                                   partial, sizeof(partial)));
    EXPECT(strcmp(partial, "D:\\v\\Clip.lwsr-recording.mp4") == 0);
    EXPECT(!Util_ClipInProgressPath("D:\\v\\Clip.mp4", ".tmp", partial, sizeof(partial)));
    EXPECT(partial[0] == '\0');

    tiny[0] = 'x';
    EXPECT(!Util_ClipInProgressPath("C:\\clips\\Game.mp4", UTIL_CLIP_PARTIAL_SUFFIX,
                                    tiny, sizeof(tiny)));
    EXPECT(tiny[0] == '\0');

    memset(longPath, 'a', sizeof(longPath) - 1);
    memcpy(longPath, "C:\\", 3);
    memcpy(longPath + MAX_PATH - 5, ".mp4", 4);
    longPath[MAX_PATH - 1] = '\0';
    EXPECT(!Util_ClipInProgressPath(longPath, UTIL_CLIP_PARTIAL_SUFFIX,
                                    partial, sizeof(partial)));
    EXPECT(partial[0] == '\0');
}

static void test_clip_publish(void) {
    char root[MAX_PATH];
    char game[MAX_PATH];
    char preferred[MAX_PATH];
    char partial[MAX_PATH];
    char taken[MAX_PATH];
    char used[MAX_PATH];
    char decoy[MAX_PATH];
    char recording[MAX_PATH];
    char body[16];
    DWORD n;

    n = GetTempPathA(MAX_PATH, root);
    EXPECT(n > 0 && n < MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return;
    if (root[strlen(root) - 1] != '\\') {
        EXPECT(0);
        return;
    }
    n = (DWORD)strlen(root);
    EXPECT(snprintf(root + n, sizeof(root) - n, "lwsr-atomic-%lu", GetCurrentProcessId()) > 0);
    CreateDirectoryA(root, NULL);
    EXPECT(join_path(game, sizeof(game), root, "Game"));
    CreateDirectoryA(game, NULL);
    EXPECT(join_path(preferred, sizeof(preferred), game, "clip.mp4"));
    EXPECT(join_path(partial, sizeof(partial), game, "clip.lwsr-partial.mp4"));
    EXPECT(join_path(decoy, sizeof(decoy), game, "notes.lwsr-partial.mp4.txt"));
    EXPECT(join_path(recording, sizeof(recording), root, "take.lwsr-recording.mp4"));

    EXPECT(write_text(partial, "new"));
    EXPECT(write_text(preferred, "old"));
    EXPECT(write_text(decoy, "keep"));
    EXPECT(write_text(recording, "recover"));
    EXPECT(!Util_ClipPublish(preferred, partial, used, sizeof(used)));
    EXPECT(file_exists(preferred));
    EXPECT(!Util_ClipDiscardPartial(preferred));
    EXPECT(file_exists(preferred));

    EXPECT(Util_ClipPublish(partial, preferred, used, sizeof(used)));
    EXPECT(strstr(used, "clip_2.mp4") != NULL);
    EXPECT(file_exists(preferred));
    EXPECT(file_exists(used));
    EXPECT(!file_exists(partial));
    EXPECT(read_text(preferred, body, sizeof(body)));
    EXPECT(strcmp(body, "old") == 0);
    EXPECT(read_text(used, body, sizeof(body)));
    EXPECT(strcmp(body, "new") == 0);

    EXPECT(write_text(partial, "third"));
    EXPECT(Util_ClipPublish(partial, preferred, used, sizeof(used)));
    EXPECT(strstr(used, "clip_3.mp4") != NULL);
    EXPECT(join_path(taken, sizeof(taken), game, "clip_2.mp4"));
    EXPECT(file_exists(taken));
    EXPECT(file_exists(used));

    DeleteFileA(preferred);
    DeleteFileA(taken);
    DeleteFileA(used);
    DeleteFileA(decoy);
    DeleteFileA(recording);
    DeleteFileA(partial);
    RemoveDirectoryA(game);
    RemoveDirectoryA(root);
}

/* A reader that opens the file without FILE_SHARE_DELETE, as fopen and most
 * scanners do, and closes it after holdMs. */
typedef struct {
    HANDLE file;
    DWORD holdMs;
} HeldReader;

static HANDLE open_without_delete_sharing(const char* path) {
    return CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                       OPEN_EXISTING, 0, NULL);
}

static DWORD WINAPI release_after(LPVOID param) {
    HeldReader* reader = (HeldReader*)param;
    Sleep(reader->holdMs);
    CloseHandle(reader->file);
    return 0;
}

static void test_clip_publish_with_reader(void) {
    char root[MAX_PATH];
    char preferred[MAX_PATH];
    char partial[MAX_PATH];
    char used[MAX_PATH];
    char body[16];
    HeldReader reader;
    HANDLE releaser;
    ULONGLONG startMs;
    DWORD n;

    n = GetTempPathA(MAX_PATH, root);
    EXPECT(n > 0 && n < MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return;
    EXPECT(snprintf(root + n, sizeof(root) - n, "lwsr-reader-%lu", GetCurrentProcessId()) > 0);
    CreateDirectoryA(root, NULL);
    EXPECT(join_path(preferred, sizeof(preferred), root, "clip.mp4"));
    EXPECT(join_path(partial, sizeof(partial), root, "clip.lwsr-partial.mp4"));

    EXPECT(write_text(partial, "released"));
    reader.file = open_without_delete_sharing(partial);
    reader.holdMs = 500;
    EXPECT(reader.file != INVALID_HANDLE_VALUE);
    releaser = CreateThread(NULL, 0, release_after, &reader, 0, NULL);
    EXPECT(releaser != NULL);
    EXPECT(Util_ClipPublish(partial, preferred, used, sizeof(used)));
    EXPECT(strcmp(used, preferred) == 0);
    EXPECT(!file_exists(partial));
    EXPECT(read_text(preferred, body, sizeof(body)));
    EXPECT(strcmp(body, "released") == 0);
    if (releaser) {
        WaitForSingleObject(releaser, INFINITE);
        CloseHandle(releaser);
    }
    DeleteFileA(preferred);

    EXPECT(write_text(partial, "held"));
    reader.file = open_without_delete_sharing(partial);
    EXPECT(reader.file != INVALID_HANDLE_VALUE);
    startMs = GetTickCount64();
    EXPECT(!Util_ClipPublish(partial, preferred, used, sizeof(used)));
    EXPECT(GetTickCount64() - startMs >= 2500);
    CloseHandle(reader.file);
    EXPECT(!file_exists(preferred));
    EXPECT(read_text(partial, body, sizeof(body)));
    EXPECT(strcmp(body, "held") == 0);

    DeleteFileA(partial);
    RemoveDirectoryA(root);
}

static void test_place_by_anchor(void) {
    /* The owner's ultrawide work area and the 596x44 control bar. */
    const RECT work = { 0, 0, 5120, 1392 };
    const RECT top = { 2262, 80, 2858, 124 };
    const RECT bottom = { 2262, 1300, 2858, 1344 };
    const RECT leftEdge = { 0, 80, 596, 124 };
    const RECT rightEdge = { 4524, 80, 5120, 124 };
    const RECT middle = { 2262, 400, 2858, 444 };
    const RECT above = { 0, -1080, 1920, -40 };
    const RECT barAbove = { 100, -200, 696, -156 };
    POINT at;

    at = Util_PlaceByAnchor(top, 620, 400, work, 5);
    EXPECT(at.x == 2250 && at.y == 129);
    at = Util_PlaceByAnchor(bottom, 620, 400, work, 5);
    EXPECT(at.x == 2250 && at.y == 1300 - 5 - 400);
    at = Util_PlaceByAnchor(leftEdge, 620, 400, work, 5);
    EXPECT(at.x == 0 && at.y == 129);
    at = Util_PlaceByAnchor(rightEdge, 620, 400, work, 5);
    EXPECT(at.x == 5120 - 620 && at.y == 129);
    /* Fits neither below nor above: stays below, where it opened before. */
    at = Util_PlaceByAnchor(middle, 620, 1000, work, 5);
    EXPECT(at.y == 449);
    /* A monitor above the primary has negative coordinates. */
    at = Util_PlaceByAnchor(barAbove, 620, 400, above, 5);
    EXPECT(at.x == 88 && at.y == -200 - 5 - 400);
}

static void test_create_directory_tree(void) {
    char root[MAX_PATH];
    char deep[MAX_PATH];
    char file[MAX_PATH];
    DWORD n = GetTempPathA(MAX_PATH, root);
    HANDLE h;

    EXPECT(n > 0 && n < MAX_PATH);
    snprintf(root + n, MAX_PATH - n, "lwsr-tests-%lu", GetCurrentProcessId());
    snprintf(deep, sizeof(deep), "%s\\a\\b\\c", root);
    snprintf(file, sizeof(file), "%s\\a\\file.txt", root);

    EXPECT(GetFileAttributesA(root) == INVALID_FILE_ATTRIBUTES);
    EXPECT(Util_CreateDirectoryTree(deep));
    EXPECT(GetFileAttributesA(deep) != INVALID_FILE_ATTRIBUTES &&
           (GetFileAttributesA(deep) & FILE_ATTRIBUTE_DIRECTORY));
    EXPECT(Util_CreateDirectoryTree(deep));

    h = CreateFileA(file, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    EXPECT(h != INVALID_HANDLE_VALUE);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    EXPECT(!Util_CreateDirectoryTree(file));
    EXPECT(!Util_CreateDirectoryTree(""));

    DeleteFileA(file);
    RemoveDirectoryA(deep);
    snprintf(deep, sizeof(deep), "%s\\a\\b", root);
    RemoveDirectoryA(deep);
    snprintf(deep, sizeof(deep), "%s\\a", root);
    RemoveDirectoryA(deep);
    RemoveDirectoryA(root);
    EXPECT(GetFileAttributesA(root) == INVALID_FILE_ATTRIBUTES);
}

typedef struct {
    const char* name;
    ClipWindow wins[4];
    int count;
    int want;
} ClipCase;

#define OWN_PID 100
#define FG   CLIP_WIN_FOREGROUND
#define VIS  CLIP_WIN_VISIBLE

static void test_clip_pick(void) {
    /* Owner's 21:9 crop of a 5120x1440 monitor. */
    const RECT crop = { 880, 0, 4240, 1440 };
    const ClipWindow game = { { 1000, 100, 3000, 1200 }, 11, VIS };
    const ClipWindow gameFg = { { 1000, 100, 3000, 1200 }, 11, VIS | FG };
    const ClipWindow chatInStrip = { { 4300, 100, 5000, 700 }, 22, VIS | FG };
    const ClipWindow desktop = { { 0, -1080, 5120, 1440 }, 33, VIS | FG | CLIP_WIN_SHELL };
    const ClipWindow taskbar = { { 0, 1392, 5120, 1440 }, 33,
                                 VIS | FG | CLIP_WIN_SHELL | CLIP_WIN_TOOL };
    const ClipWindow cloaked = { { 0, 0, 5120, 1392 }, 33, VIS | CLIP_WIN_CLOAKED };
    const ClipWindow tool = { { 1100, 200, 1800, 600 }, 44, VIS | CLIP_WIN_TOOL };
    const ClipWindow untitled = { { 900, 0, 4200, 1440 }, 77, VIS | CLIP_WIN_UNTITLED };
    const ClipWindow clickThrough = { { 900, 0, 4200, 1440 }, 88, VIS | CLIP_WIN_CLICKTHRU };
    const ClipWindow untitledGameFg = { { 1000, 100, 3000, 1200 }, 11, VIS | FG | CLIP_WIN_UNTITLED };
    const ClipWindow ownedGameFg = { { 1000, 100, 3000, 1200 }, 55,
                                     VIS | FG | CLIP_WIN_TOOL | CLIP_WIN_NOACTIVATE };
    const ClipWindow titledBehind = { { 900, 50, 3500, 1300 }, 66, VIS };
    const ClipWindow chatAtEdge = { { 4240, 100, 5000, 700 }, 22, VIS | FG };
    const ClipWindow ourBarFg = { { 2000, 0, 2600, 60 }, OWN_PID, VIS | FG };
    const ClipCase cases[] = {
        { "plain focused game", { gameFg }, 1, 0 },
        { "focused owned game", { ownedGameFg, titledBehind }, 2, 0 },
        { "focused chat in the side strip, game in the crop", { chatInStrip, game }, 2, 1 },
        { "desktop focused, game in the crop", { game, desktop }, 2, 0 },
        { "taskbar focused, game in the crop", { taskbar, game }, 2, 1 },
        { "cloaked untitled window above the game", { chatInStrip, cloaked, game }, 3, 2 },
        { "topmost tool window above the game", { chatInStrip, tool, game }, 3, 2 },
        { "focused frame ends exactly at the crop edge", { chatAtEdge, game }, 2, 1 },
        { "our own window focused over the game", { ourBarFg, game }, 2, 1 },
        { "untitled window above the game", { chatInStrip, untitled, game }, 3, 2 },
        { "click-through overlay above the game", { chatInStrip, clickThrough, game }, 3, 2 },
        { "focused game without a title", { untitledGameFg, titledBehind }, 2, 0 },
        { "nothing eligible", { chatInStrip, cloaked, desktop }, 3, -1 },
    };
    int i;
    for (i = 0; i < (int)(sizeof(cases) / sizeof(cases[0])); i++) {
        int got = Util_PickClipWindow(cases[i].wins, cases[i].count, crop, OWN_PID);
        g_ran++;
        if (got != cases[i].want) {
            fprintf(stderr, "FAIL clip case '%s': picked %d, want %d\n",
                    cases[i].name, got, cases[i].want);
            g_failed++;
        }
    }
}

#undef OWN_PID
#undef FG
#undef VIS

#define HNS_PER_SEC 10000000LL
#define TEST_FRAME_HNS 1000000LL   /* 10 fps */
#define TEST_T0 (7 * HNS_PER_SEC)  /* the ring's oldest frame is not at 0 */

/* Frame i is at TEST_T0 + i frames; a keyframe when i % gop == keyPhase, and
 * none when gop is 0. */
static int fill_ring(FrameBuffer* buf, int frames, int gop, int keyPhase) {
    if (!FrameBuffer_Init(buf, 60, 10, 64, 64, QUALITY_MEDIUM)) return 0;
    for (int i = 0; i < frames; i++) {
        EncodedFrame f;
        f.data = (BYTE*)malloc(4);
        f.size = 4;
        f.timestamp = TEST_T0 + i * TEST_FRAME_HNS;
        f.duration = TEST_FRAME_HNS;
        f.isKeyframe = gop > 0 && i % gop == keyPhase;
        if (!f.data || !FrameBuffer_Add(buf, &f)) return 0;
    }
    return 1;
}

static LONGLONG clip_hns(const BufferedFrame* frames, int count) {
    return frames[count - 1].timestamp + frames[count - 1].duration;
}

/* 60 frames over 6 s, a keyframe every 5 frames (0.5 s) at frames 2, 7, ..., 57. */
static void test_frame_buffer_trim(void) {
    FrameBuffer buf;
    BufferedFrame* frames = NULL;
    int count = 0;
    LONGLONG origin = 0;
    const LONGLONG gopHns = 5 * TEST_FRAME_HNS;

    EXPECT(fill_ring(&buf, 60, 5, 2));

    EXPECT(FrameBuffer_GetFramesForMuxing(&buf, 0, &frames, &count, &origin));
    EXPECT(count == 58);
    EXPECT(origin == TEST_T0 + 2 * TEST_FRAME_HNS);
    EXPECT(count > 0 && frames[0].isKeyframe);
    {
        int rebased = 1;
        for (int i = 0; i < count; i++) rebased &= frames[i].timestamp == i * TEST_FRAME_HNS;
        EXPECT(rebased);
    }
    FrameBuffer_ReleaseFrames(frames, count);

    EXPECT(FrameBuffer_GetFramesForMuxing(&buf, 2 * HNS_PER_SEC, &frames, &count, &origin));
    EXPECT(count == 23);
    EXPECT(origin == TEST_T0 + 37 * TEST_FRAME_HNS);
    EXPECT(count > 0 && frames[0].isKeyframe && frames[0].timestamp == 0);
    FrameBuffer_ReleaseFrames(frames, count);

    /* The newest frame ends at frame 60, so 1.8 s lands exactly on keyframe 42. */
    EXPECT(FrameBuffer_GetFramesForMuxing(&buf, 18 * TEST_FRAME_HNS, &frames, &count, &origin));
    EXPECT(count == 18);
    EXPECT(origin == TEST_T0 + 42 * TEST_FRAME_HNS);
    FrameBuffer_ReleaseFrames(frames, count);

    {
        int inRange = 1;
        int keyStart = 1;
        for (LONGLONG want = 5 * TEST_FRAME_HNS; want <= 58 * TEST_FRAME_HNS; want += TEST_FRAME_HNS) {
            if (!FrameBuffer_GetFramesForMuxing(&buf, want, &frames, &count, &origin)) {
                inRange = 0;
                continue;
            }
            LONGLONG got = clip_hns(frames, count);
            inRange &= got >= want && got < want + gopHns;
            keyStart &= frames[0].isKeyframe;
            FrameBuffer_ReleaseFrames(frames, count);
        }
        EXPECT(inRange);
        EXPECT(keyStart);
    }

    EXPECT(FrameBuffer_GetFramesForMuxing(&buf, 100 * HNS_PER_SEC, &frames, &count, &origin));
    EXPECT(count == 58);
    EXPECT(origin == TEST_T0 + 2 * TEST_FRAME_HNS);
    FrameBuffer_ReleaseFrames(frames, count);

    FrameBuffer_Shutdown(&buf);

    EXPECT(fill_ring(&buf, 3, 0, 0));
    frames = (BufferedFrame*)1;
    count = -1;
    EXPECT(!FrameBuffer_GetFramesForMuxing(&buf, 0, &frames, &count, &origin));
    EXPECT(frames == NULL && count == 0);
    EXPECT(!FrameBuffer_GetFramesForMuxing(&buf, HNS_PER_SEC, &frames, &count, &origin));
    FrameBuffer_Shutdown(&buf);
}

static void test_clip_length_config(const char* iniPath) {
    AppConfig cfg;

    EXPECT(write_ini(iniPath, "ReplayBuffer", "SaveKey", "116"));
    EXPECT(write_ini(iniPath, "Markers", "Key", "117"));
    EXPECT(write_ini(iniPath, "ReplayBuffer", "ShortSaveKey", "120"));
    EXPECT(write_ini(iniPath, "ReplayBuffer", "ShortClipSeconds", "45"));
    Config_Load(&cfg);
    EXPECT(cfg.replayShortSaveKey == 120);
    EXPECT(cfg.replayShortClipSeconds == 45);

    cfg.replayShortSaveKey = 0;
    cfg.replayShortClipSeconds = 600;
    Config_Save(&cfg);
    Config_Load(&cfg);
    EXPECT(cfg.replayShortSaveKey == 0);
    EXPECT(cfg.replayShortClipSeconds == 600);

    EXPECT(write_ini(iniPath, "ReplayBuffer", "ShortClipSeconds", "4"));
    EXPECT(write_ini(iniPath, "ReplayBuffer", "ShortSaveKey", "300"));
    Config_Load(&cfg);
    EXPECT(cfg.replayShortClipSeconds == SHORT_CLIP_MIN_SECS);
    EXPECT(cfg.replayShortSaveKey == VK_F7);

    EXPECT(write_ini(iniPath, "ReplayBuffer", "ShortClipSeconds", "601"));
    EXPECT(write_ini(iniPath, "ReplayBuffer", "ShortSaveKey", "116"));
    Config_Load(&cfg);
    EXPECT(cfg.replayShortClipSeconds == SHORT_CLIP_MAX_SECS);
    EXPECT(cfg.replayShortSaveKey == 0);

    EXPECT(write_ini(iniPath, "ReplayBuffer", "ShortSaveKey", "117"));
    Config_Load(&cfg);
    EXPECT(cfg.replayShortSaveKey == 0);

    /* DelaySec is the clip-length migration's source: Config_Save leaves it,
     * and no longer writes the removed BeforeSec. */
    EXPECT(write_ini(iniPath, "AutoClip", "DelaySec", "30"));
    EXPECT(WritePrivateProfileStringA("AutoClip", "BeforeSec", NULL, iniPath));
    Config_Load(&cfg);
    Config_Save(&cfg);
    EXPECT(GetPrivateProfileIntA("AutoClip", "DelaySec", -1, iniPath) == 30);
    EXPECT(GetPrivateProfileIntA("AutoClip", "BeforeSec", -1, iniPath) == (UINT)-1);
}

#define T0 5000000ULL  /* GetTickCount64 is not 0 at a press */

static ClipTarget make_target(const char* path, UINT msg) {
    ClipTarget t;
    memset(&t, 0, sizeof(t));
    strncpy(t.path, path, sizeof(t.path) - 1);
    t.notifyWnd = (HWND)(ULONG_PTR)0x1234;
    t.notifyMsg = msg;
    return t;
}

static void test_clip_request(void) {
    ClipRequest req;
    ClipTarget desktop = make_target("Desktop", 1);
    ClipTarget marathon = make_target("Marathon", 1);
    ClipTarget other = make_target("Other", 1);
    ClipTarget kill = make_target("Marathon_Kill", 2);
    ClipTarget otherKill = make_target("Other_Kill", 2);

    ClipRequest_Clear(&req);
    EXPECT(req.state == CLIP_IDLE);

    /* after 0: due at the press, length = before. */
    EXPECT(ClipRequest_OnTrigger(&req, CLIP_TRIGGER_SAVE_KEY, 60, 0, &desktop, T0) == CLIP_STARTED);
    EXPECT(req.state == CLIP_PENDING && req.manual);
    EXPECT(ClipRequest_MsLeft(&req, T0) == 0);
    EXPECT(ClipRequest_Seconds(&req, 90, T0) == 60);
    EXPECT(strcmp(req.target.path, "Desktop") == 0 && req.target.notifyMsg == 1);
    ClipRequest_Clear(&req);
    EXPECT(req.state == CLIP_IDLE);

    /* after is seconds; the due time is milliseconds. */
    EXPECT(ClipRequest_OnTrigger(&req, CLIP_TRIGGER_SAVE_KEY, 120, 20, &marathon, T0) == CLIP_STARTED);
    EXPECT(ClipRequest_MsLeft(&req, T0) == 20000);
    EXPECT(ClipRequest_MsLeft(&req, T0 + 19999) == 1);
    EXPECT(ClipRequest_MsLeft(&req, T0 + 20000) == 0);
    EXPECT(ClipRequest_MsLeft(&req, T0 + 25000) == 0);
    EXPECT(ClipRequest_Seconds(&req, 140, T0 + 20000) == 140);
    /* Rounded to the nearest second. */
    EXPECT(ClipRequest_Seconds(&req, 1000, T0 + 20499) == 140);
    EXPECT(ClipRequest_Seconds(&req, 1000, T0 + 20500) == 141);

    /* A second press extends the due time and the clip, still one request. */
    EXPECT(ClipRequest_OnTrigger(&req, CLIP_TRIGGER_SAVE_KEY, 120, 20, &other, T0 + 10000) == CLIP_EXTENDED);
    EXPECT(req.firstMs == T0);
    EXPECT(ClipRequest_MsLeft(&req, T0 + 10000) == 20000);
    EXPECT(strcmp(req.target.path, "Marathon") == 0);
    /* Capped to the buffer: the newest footage wins. */
    EXPECT(ClipRequest_Seconds(&req, 140, T0 + 30000) == 140);
    EXPECT(ClipRequest_Seconds(&req, 1000, T0 + 30000) == 150);

    /* A shorter after never pulls the due time in, and after 0 joins too. */
    EXPECT(ClipRequest_OnTrigger(&req, CLIP_TRIGGER_SAVE_KEY, 5, 0, &other, T0 + 11000) == CLIP_EXTENDED);
    EXPECT(ClipRequest_MsLeft(&req, T0 + 11000) == 19000);
    EXPECT(req.beforeSec == 120);
    ClipRequest_Clear(&req);

    /* An auto-clip pending, a press joins: the longer before wins, the press
     * names the file, takes the notification and makes it manual. */
    EXPECT(ClipRequest_OnTrigger(&req, CLIP_TRIGGER_AUTO_CLIP, 15, 15, &kill, T0) == CLIP_STARTED);
    EXPECT(!req.manual);
    EXPECT(ClipRequest_OnTrigger(&req, CLIP_TRIGGER_SAVE_KEY, 60, 5, &marathon, T0 + 2000) == CLIP_JOINED);
    EXPECT(req.manual);
    EXPECT(strcmp(req.target.path, "Marathon") == 0 && req.target.notifyMsg == 1);
    EXPECT(req.beforeSec == 60);
    EXPECT(ClipRequest_MsLeft(&req, T0 + 2000) == 13000);
    EXPECT(ClipRequest_Seconds(&req, 75, T0 + 15000) == 75);
    /* A later kill joins and keeps the press's target. */
    EXPECT(ClipRequest_OnTrigger(&req, CLIP_TRIGGER_AUTO_CLIP, 15, 15, &kill, T0 + 14000) == CLIP_EXTENDED);
    EXPECT(strcmp(req.target.path, "Marathon") == 0 && req.target.notifyMsg == 1);
    EXPECT(ClipRequest_MsLeft(&req, T0 + 14000) == 15000);
    ClipRequest_Clear(&req);

    /* Two kills: one clip named by the first. */
    EXPECT(ClipRequest_OnTrigger(&req, CLIP_TRIGGER_AUTO_CLIP, 30, 30, &kill, T0) == CLIP_STARTED);
    EXPECT(ClipRequest_OnTrigger(&req, CLIP_TRIGGER_AUTO_CLIP, 30, 30, &otherKill, T0 + 5000) == CLIP_JOINED);
    EXPECT(!req.manual && strcmp(req.target.path, "Marathon_Kill") == 0);
    EXPECT(ClipRequest_Seconds(&req, 90, T0 + 35000) == 65);
    ClipRequest_Clear(&req);

    /* A NULL target is empty. */
    EXPECT(ClipRequest_OnTrigger(&req, CLIP_TRIGGER_AUTO_CLIP, 6, 4, NULL, T0) == CLIP_STARTED);
    EXPECT(req.target.path[0] == '\0' && req.target.notifyWnd == NULL);
    EXPECT(ClipRequest_Seconds(&req, 10, T0 + 4000) == 10);
}

static void test_clip_queue(void) {
    ClipQueue q;
    ClipOrder order;
    ClipJoin join;
    ULONGLONG msLeft;
    ClipTarget profile = make_target("Replay_profile.mp4", 1);
    ClipTarget shortClip = make_target("Replay_short.mp4", 1);
    ClipTarget kill = make_target("AutoClip_kill.mp4", 2);

    memset(&q, 0, sizeof(q));
    /* Closed until the buffer loop opens it. */
    EXPECT(ClipQueue_Trigger(&q, CLIP_TRIGGER_SAVE_KEY, 6, 4, &profile, T0, &join, &msLeft) == CLIP_QUEUE_CLOSED);
    ClipQueue_Open(&q);

    /* A save with after 4 waits; nothing is due until then. */
    EXPECT(ClipQueue_Trigger(&q, CLIP_TRIGGER_SAVE_KEY, 6, 4, &profile, T0, &join, &msLeft) == CLIP_QUEUE_ACCEPTED);
    EXPECT(join == CLIP_STARTED && msLeft == 4000);
    EXPECT(!ClipQueue_TakeDue(&q, 60, T0 + 3999, &order));

    /* The short key during the wait is its own clip, due at once, with no after. */
    EXPECT(ClipQueue_Trigger(&q, CLIP_TRIGGER_SHORT_KEY, 8, 30, &shortClip, T0 + 1000, &join, &msLeft) == CLIP_QUEUE_ACCEPTED);
    EXPECT(join == CLIP_STARTED && msLeft == 0);
    EXPECT(ClipQueue_TakeDue(&q, 60, T0 + 1000, &order));
    EXPECT(order.seconds == 8 && strcmp(order.target.path, "Replay_short.mp4") == 0);
    EXPECT(q.jobs == 1);
    EXPECT(!ClipQueue_TakeDue(&q, 60, T0 + 1000, &order));

    /* One file writing and one clip waiting fill both places: a new clip is
     * refused at the trigger, a join is not. */
    EXPECT(ClipQueue_Trigger(&q, CLIP_TRIGGER_SHORT_KEY, 8, 0, &shortClip, T0 + 1500, &join, &msLeft) == CLIP_QUEUE_FULL);
    EXPECT(ClipQueue_Trigger(&q, CLIP_TRIGGER_AUTO_CLIP, 6, 4, &kill, T0 + 2000, &join, &msLeft) == CLIP_QUEUE_ACCEPTED);
    EXPECT(join == CLIP_EXTENDED && msLeft == 4000);

    /* Due at the joined time: before 6 plus 6 s since the press. */
    EXPECT(!ClipQueue_TakeDue(&q, 60, T0 + 5999, &order));
    EXPECT(ClipQueue_TakeDue(&q, 60, T0 + 6000, &order));
    EXPECT(order.seconds == 12 && strcmp(order.target.path, "Replay_profile.mp4") == 0);
    EXPECT(q.jobs == 2);

    /* Running and queued: every new clip is refused until one file closes. */
    EXPECT(ClipQueue_Trigger(&q, CLIP_TRIGGER_SAVE_KEY, 6, 4, &profile, T0 + 6500, &join, &msLeft) == CLIP_QUEUE_FULL);
    ClipQueue_JobDone(&q);
    EXPECT(q.jobs == 1);
    EXPECT(ClipQueue_Trigger(&q, CLIP_TRIGGER_SAVE_KEY, 6, 6, &profile, T0 + 7000, &join, &msLeft) == CLIP_QUEUE_ACCEPTED);

    /* Closing refuses triggers and makes every waiting clip due at its current length. */
    ClipQueue_Close(&q);
    EXPECT(ClipQueue_Trigger(&q, CLIP_TRIGGER_AUTO_CLIP, 6, 4, &kill, T0 + 9000, &join, &msLeft) == CLIP_QUEUE_CLOSED);
    EXPECT(ClipQueue_TakeDue(&q, 60, T0 + 9000, &order));
    EXPECT(order.seconds == 8 && strcmp(order.target.path, "Replay_profile.mp4") == 0);
    EXPECT(!ClipQueue_TakeDue(&q, 60, T0 + 9000, &order));
    EXPECT(q.jobs == 2);
    ClipQueue_JobDone(&q);
    ClipQueue_JobDone(&q);
    EXPECT(q.jobs == 0);

    /* Reopened for the next run with nothing waiting. */
    ClipQueue_Open(&q);
    EXPECT(q.open && !ClipQueue_TakeDue(&q, 60, T0 + 9000, &order));
}

#undef T0

int main(void) {
    char exeDir[MAX_PATH];
    char iniPath[MAX_PATH];

    if (!setup_sandbox(exeDir, sizeof(exeDir), iniPath, sizeof(iniPath))) {
        return 2;
    }

    printf("config ini: %s\n", iniPath);
    test_util();
    test_clip_request();
    test_clip_queue();
    test_clip_names();
    test_clip_publish();
    test_clip_publish_with_reader();
    test_config(iniPath);
    test_clip_length_config(iniPath);
    test_frame_buffer_trim();
    test_markers();
    test_profiles(exeDir);
    test_profile_migration(exeDir);
    test_profile_user_games(exeDir);
    test_clip_pick();
    test_create_directory_tree();
    test_place_by_anchor();
    printf("ran %d, failed %d\n", g_ran, g_failed);
    return g_failed ? 1 : 0;
}
