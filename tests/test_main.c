/*
 * test_main.c - CPU tests for util, config, game profiles, and markers
 */

#include <windows.h>
#include <stdio.h>
#include <string.h>

#include "config.h"
#include "constants.h"
#include "game_profile.h"
#include "markers.h"
#include "util.h"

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
    GameProfile* hit;
    GameProfile* disabled;

    EXPECT(join_path(marathonIni, sizeof(marathonIni), exeDir, "games\\marathon-test.ini"));
    EXPECT(GetFileAttributesA(marathonIni) != INVALID_FILE_ATTRIBUTES);

    EXPECT(GameProfile_LoadCatalog() == 2);
    hit = GameProfile_FindByExe("Marathon.EXE");
    EXPECT(hit != NULL);
    if (hit) {
        EXPECT(strcmp(hit->id, "marathon-test") == 0);
        EXPECT(hit->templateCount == 4);
        EXPECT(strcmp(hit->templates[0], "runner_down") == 0);
        EXPECT(strcmp(hit->templates[1], "runner_down_assist") == 0);
        EXPECT(strcmp(hit->templates[2], "runner_elim") == 0);
        EXPECT(strcmp(hit->templates[3], "finisher") == 0);
    }
    EXPECT(GameProfile_FindByExe("marathon") == hit);

    disabled = GameProfile_FindById("disabled-game");
    EXPECT(disabled != NULL);
    if (disabled) {
        EXPECT(disabled->userEnabled == FALSE);
    }
    EXPECT(GameProfile_FindByExe("disabledgame.exe") == NULL);
    EXPECT(GameProfile_FindByExe("disabledgame") == NULL);
    EXPECT(GameProfile_FindByExe("notepad.exe") == NULL);
}

static ClipWindow clip_win(LONG left, LONG top, LONG right, LONG bottom,
                             unsigned pid, unsigned flags) {
    ClipWindow win;
    win.rect.left = left;
    win.rect.top = top;
    win.rect.right = right;
    win.rect.bottom = bottom;
    win.processId = pid;
    win.flags = flags;
    return win;
}

static void test_clip_pick(void) {
    /* Owner's crop: centre 3360 of a 5120-wide monitor, x 880 to 4240. */
    RECT crop;
    ClipWindow behind;
    ClipWindow ownedFg;
    ClipWindow sideFg;
    ClipWindow inside;
    ClipWindow tool;
    ClipWindow edgeTouch;
    ClipWindow overlap;
    ClipWindow ours;
    ClipPick pick;
    crop.left = 880;
    crop.top = 0;
    crop.right = 4240;
    crop.bottom = 1440;

    behind = clip_win(1000, 100, 2800, 1200, 22, CLIP_WIN_VISIBLE);
    ownedFg = clip_win(1100, 80, 2600, 1100, 11,
                       CLIP_WIN_VISIBLE | CLIP_WIN_TOOL | CLIP_WIN_FALLBACK_SKIP);
    pick = Util_PickClipProcess(&ownedFg, &behind, 1, &crop);
    EXPECT(pick.processId == 11);
    EXPECT(pick.source == CLIP_SOURCE_FOREGROUND);

    sideFg = clip_win(4300, 100, 5000, 700, 33, CLIP_WIN_VISIBLE);
    inside = clip_win(1200, 100, 3000, 1000, 44, CLIP_WIN_VISIBLE);
    pick = Util_PickClipProcess(&sideFg, &inside, 1, &crop);
    EXPECT(pick.processId == 44);
    EXPECT(pick.source == CLIP_SOURCE_VISIBLE);

    tool = clip_win(1000, 100, 1800, 600, 55, CLIP_WIN_VISIBLE | CLIP_WIN_TOOL);
    {
        ClipWindow zOrder[2];
        zOrder[0] = tool;
        zOrder[1] = inside;
        pick = Util_PickClipProcess(&sideFg, zOrder, 2, &crop);
        EXPECT(pick.processId == 44);
        EXPECT(pick.source == CLIP_SOURCE_VISIBLE);
    }

    ours = clip_win(1000, 100, 2000, 800, 1, CLIP_WIN_VISIBLE | CLIP_WIN_OURS);
    pick = Util_PickClipProcess(&ours, &inside, 1, &crop);
    EXPECT(pick.processId == 44);
    EXPECT(pick.source == CLIP_SOURCE_VISIBLE);

    /* Centre sits in the side strip, but the body crosses the crop. */
    overlap = clip_win(4000, 100, 4500, 700, 66, CLIP_WIN_VISIBLE);
    pick = Util_PickClipProcess(&overlap, &inside, 1, &crop);
    EXPECT(pick.processId == 66);
    EXPECT(pick.source == CLIP_SOURCE_FOREGROUND);

    edgeTouch = clip_win(4240, 100, 5000, 700, 77, CLIP_WIN_VISIBLE);
    pick = Util_PickClipProcess(&edgeTouch, &inside, 1, &crop);
    EXPECT(pick.processId == 44);
    EXPECT(pick.source == CLIP_SOURCE_VISIBLE);

    pick = Util_PickClipProcess(&tool, &inside, 1, &crop);
    EXPECT(pick.processId == 55);
    EXPECT(pick.source == CLIP_SOURCE_FOREGROUND);

    {
        ClipWindow unreadable = clip_win(1000, 100, 2000, 800, 0, CLIP_WIN_VISIBLE);
        pick = Util_PickClipProcess(&unreadable, &inside, 1, &crop);
        EXPECT(pick.processId == 44);
        EXPECT(pick.source == CLIP_SOURCE_VISIBLE);
    }

    pick = Util_PickClipProcess(&sideFg, &sideFg, 1, &crop);
    EXPECT(pick.processId == 0);
    EXPECT(pick.source == CLIP_SOURCE_NONE);

    pick = Util_PickClipProcess(&ownedFg, NULL, 0, NULL);
    EXPECT(pick.processId == 0);
    EXPECT(pick.source == CLIP_SOURCE_NONE);

    {
        ClipWindow plain = clip_win(1000, 100, 2000, 800, 11, CLIP_WIN_VISIBLE);
        pick = Util_PickClipProcess(&plain, NULL, 0, NULL);
        EXPECT(pick.processId == 11);
        EXPECT(pick.source == CLIP_SOURCE_FALLBACK);
    }
}

int main(void) {
    char exeDir[MAX_PATH];
    char iniPath[MAX_PATH];

    test_clip_pick();

    if (!setup_sandbox(exeDir, sizeof(exeDir), iniPath, sizeof(iniPath))) {
        printf("ran %d, failed %d\n", g_ran, g_failed);
        return g_failed ? 1 : 2;
    }

    printf("config ini: %s\n", iniPath);
    test_util();
    test_config(iniPath);
    test_markers();
    test_profiles(exeDir);
    printf("ran %d, failed %d\n", g_ran, g_failed);
    return g_failed ? 1 : 0;
}
