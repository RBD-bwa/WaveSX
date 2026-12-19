#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <dirent.h>
#include <sys/stat.h>
#include <vector>
#include <string>
#include <algorithm>
#include <ctime>
#include <mpg123.h>
#include <SDL2/SDL.h>
#include <SDL2/SDL_ttf.h>
#include <switch.h>
#include "font_ttf.h"

#define SCREEN_W 1280
#define SCREEN_H 720
#define OUT_RATE 48000
#define SPECTRUM_BARS 32

struct TrackInfo {
    std::string name;
    std::string path;
};

struct EqPreset {
    const char* name;
    float gains[5];
};

static const EqPreset g_presets[6] = {
    {"Flat",       { 0.0f,  0.0f,  0.0f,  0.0f,  0.0f}},
    {"Bass Boost", {+9.0f, +5.0f,  0.0f, +1.0f, +2.0f}},
    {"Electronic", {+6.0f, +3.0f, -2.0f, +4.0f, +7.0f}},
    {"Vocal",      {-3.0f, +1.0f, +6.0f, +4.0f, +1.0f}},
    {"Rock",       {+5.0f, +2.0f, -1.0f, +4.0f, +6.0f}},
    {"Custom",     { 0.0f,  0.0f,  0.0f,  0.0f,  0.0f}}
};

struct Biquad {
    float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    float x1[2] = {0}, x2[2] = {0}, y1[2] = {0}, y2[2] = {0};

    void setPeaking(float freq, float gainDb, float Q = 1.1f) {
        float A = powf(10.0f, gainDb / 40.0f);
        float w0 = 2.0f * (float)M_PI * freq / OUT_RATE;
        float alpha = sinf(w0) / (2.0f * Q);
        float cosw0 = cosf(w0);
        float a0 = 1.0f + alpha / A;
        b0 = (1.0f + alpha * A) / a0;
        b1 = (-2.0f * cosw0) / a0;
        b2 = (1.0f - alpha * A) / a0;
        a1 = (-2.0f * cosw0) / a0;
        a2 = (1.0f - alpha / A) / a0;
    }

    float process(float in, int ch) {
        float out = b0 * in + b1 * x1[ch] + b2 * x2[ch] - a1 * y1[ch] - a2 * y2[ch];
        x2[ch] = x1[ch]; x1[ch] = in;
        y2[ch] = y1[ch]; y1[ch] = out;
        return out;
    }
};

struct StreamPlayer {
    SDL_mutex* mtx = NULL;
    mpg123_handle* mh = NULL;
    bool isWav = false;
    std::vector<s16> wavPcm;
    size_t wavFrames = 0;
    size_t curFrame = 0;
    size_t totalFrames = 0;

    bool playing = false;
    bool trackEnded = false;
    float volume = 1.65f;
    float speed = 1.0f;
    int playMode = 0;
    bool bgEnabled = true;

    float bandGain[5] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    Biquad filters[5];
    float spectrum[SPECTRUM_BARS] = {0.0f};
    float waveScope[128] = {0.0f};
    std::vector<s16> tempBuf;
};

static StreamPlayer g_player;

void updateEqFilters(void) {
    const float freqs[5] = {60.0f, 230.0f, 910.0f, 3600.0f, 14000.0f};
    for (int i = 0; i < 5; i++) {
        g_player.filters[i].setPeaking(freqs[i], g_player.bandGain[i]);
    }
}

void closeStreamLocked(void) {
    if (g_player.mh) {
        mpg123_close(g_player.mh);
        mpg123_delete(g_player.mh);
        g_player.mh = NULL;
    }
    g_player.wavPcm.clear();
    g_player.isWav = false;
    g_player.totalFrames = 0;
    g_player.curFrame = 0;
    g_player.playing = false;
}

void audioCallback(void* userdata, Uint8* stream, int len) {
    memset(stream, 0, len);
    s16* out = (s16*)stream;
    int outFrames = len / (2 * sizeof(s16));

    SDL_LockMutex(g_player.mtx);
    if (!g_player.playing || (!g_player.mh && !g_player.isWav)) {
        for (int b = 0; b < SPECTRUM_BARS; b++) g_player.spectrum[b] *= 0.85f;
        for (int w = 0; w < 128; w++) g_player.waveScope[w] *= 0.85f;
        SDL_UnlockMutex(g_player.mtx);
        return;
    }

    int neededInFrames = (int)(outFrames * g_player.speed) + 4;
    if ((int)g_player.tempBuf.size() < neededInFrames * 2) {
        g_player.tempBuf.resize(neededInFrames * 2);
    }

    int gotFrames = 0;
    if (g_player.isWav) {
        int avail = (int)(g_player.wavFrames - g_player.curFrame);
        gotFrames = std::min(neededInFrames, avail);
        if (gotFrames > 0) {
            memcpy(g_player.tempBuf.data(), &g_player.wavPcm[g_player.curFrame * 2], gotFrames * 2 * sizeof(s16));
            g_player.curFrame += gotFrames;
        }
        if (g_player.curFrame >= g_player.wavFrames) g_player.trackEnded = true;
    } else if (g_player.mh) {
        size_t bytesToRead = neededInFrames * 2 * sizeof(s16);
        size_t totalRead = 0;
        unsigned char* dst = (unsigned char*)g_player.tempBuf.data();
        while (totalRead < bytesToRead) {
            size_t done = 0;
            int ret = mpg123_read(g_player.mh, dst + totalRead, bytesToRead - totalRead, &done);
            totalRead += done;
            if (ret == MPG123_NEW_FORMAT) continue;
            if (ret != MPG123_OK) {
                g_player.trackEnded = true;
                break;
            }
        }
        gotFrames = (int)(totalRead / (2 * sizeof(s16)));
        off_t pos = mpg123_tell(g_player.mh);
        if (pos >= 0) g_player.curFrame = (size_t)pos;
    }

    float maxBlockPeak = 0.0f;
    if (gotFrames > 1) {
        double step = (double)(gotFrames - 1) / (double)outFrames;
        double srcPos = 0.0;
        for (int i = 0; i < outFrames; i++) {
            int idx = (int)srcPos;
            if (idx + 1 >= gotFrames) idx = gotFrames - 2;
            float frac = (float)(srcPos - idx);

            float l = (g_player.tempBuf[idx * 2] + (g_player.tempBuf[(idx + 1) * 2] - g_player.tempBuf[idx * 2]) * frac) / 32768.0f;
            float r = (g_player.tempBuf[idx * 2 + 1] + (g_player.tempBuf[(idx + 1) * 2 + 1] - g_player.tempBuf[idx * 2 + 1]) * frac) / 32768.0f;

            for (int b = 0; b < 5; b++) {
                l = g_player.filters[b].process(l, 0);
                r = g_player.filters[b].process(r, 1);
            }

            l = tanhf(l * g_player.volume);
            r = tanhf(r * g_player.volume);

            out[i * 2] = (s16)(l * 32767.0f);
            out[i * 2 + 1] = (s16)(r * 32767.0f);

            float mono = 0.5f * (l + r);
            if (fabsf(mono) > maxBlockPeak) maxBlockPeak = fabsf(mono);
            if (i < 128) g_player.waveScope[i] = mono;
            srcPos += step;
        }
    }

    for (int b = 0; b < SPECTRUM_BARS; b++) {
        float norm = (float)b / (float)(SPECTRUM_BARS - 1);
        int eqIdx = (int)(norm * 4.99f);
        float eqBoost = powf(10.0f, g_player.bandGain[eqIdx] / 24.0f);
        float shape = (b < 8) ? 1.15f : ((b < 20) ? 0.90f : 0.70f);
        float jitter = 0.65f + 0.35f * sinf((float)g_player.curFrame * 0.0025f * (b + 1));
        float target = std::min(1.0f, maxBlockPeak * shape * eqBoost * jitter * 1.45f);
        g_player.spectrum[b] = (target > g_player.spectrum[b]) ? target : (g_player.spectrum[b] * 0.82f + target * 0.18f);
    }

    if (g_player.trackEnded && gotFrames == 0) g_player.playing = false;
    SDL_UnlockMutex(g_player.mtx);
}
bool openTrackStream(const std::string& path) {
    std::string ext = path.substr(path.find_last_of('.') + 1);
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);

    SDL_LockMutex(g_player.mtx);
    closeStreamLocked();
    g_player.trackEnded = false;

    if (ext == "mp3") {
        int err = 0;
        mpg123_handle* mh = mpg123_new(NULL, &err);
        if (!mh) { SDL_UnlockMutex(g_player.mtx); return false; }
        mpg123_param(mh, MPG123_FORCE_RATE, OUT_RATE, 0);
        mpg123_param(mh, MPG123_ADD_FLAGS, MPG123_FORCE_STEREO, 0);
        if (mpg123_open(mh, path.c_str()) != MPG123_OK) {
            mpg123_delete(mh);
            SDL_UnlockMutex(g_player.mtx);
            return false;
        }
        long rate = 0; int channels = 0, enc = 0;
        mpg123_getformat(mh, &rate, &channels, &enc);
        off_t len = mpg123_length(mh);
        g_player.mh = mh;
        g_player.isWav = false;
        g_player.totalFrames = (len > 0) ? (size_t)len : 0;
        g_player.curFrame = 0;
        g_player.playing = true;
        SDL_UnlockMutex(g_player.mtx);
        return true;
    } else if (ext == "wav") {
        SDL_AudioSpec wavSpec;
        Uint8* wavBuf = NULL;
        Uint32 wavLen = 0;
        if (!SDL_LoadWAV(path.c_str(), &wavSpec, &wavBuf, &wavLen)) {
            SDL_UnlockMutex(g_player.mtx);
            return false;
        }
        SDL_AudioCVT cvt;
        if (SDL_BuildAudioCVT(&cvt, wavSpec.format, wavSpec.channels, wavSpec.freq, AUDIO_S16SYS, 2, OUT_RATE) >= 0) {
            cvt.len = wavLen;
            cvt.buf = (Uint8*)malloc(cvt.len * cvt.len_mult);
            memcpy(cvt.buf, wavBuf, wavLen);
            SDL_ConvertAudio(&cvt);
            s16* samples = (s16*)cvt.buf;
            g_player.wavPcm.assign(samples, samples + (cvt.len_cvt / sizeof(s16)));
            free(cvt.buf);
            g_player.isWav = true;
            g_player.wavFrames = g_player.wavPcm.size() / 2;
            g_player.totalFrames = g_player.wavFrames;
            g_player.curFrame = 0;
            g_player.playing = true;
            SDL_FreeWAV(wavBuf);
            SDL_UnlockMutex(g_player.mtx);
            return true;
        }
        SDL_FreeWAV(wavBuf);
    }
    SDL_UnlockMutex(g_player.mtx);
    return false;
}

std::vector<TrackInfo> scanMusicFolder(void) {
    mkdir("sdmc:/music", 0777);
    std::vector<TrackInfo> list;
    DIR* dir = opendir("sdmc:/music");
    if (!dir) return list;
    struct dirent* ent;
    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        std::string name = ent->d_name;
        size_t dot = name.find_last_of('.');
        if (dot == std::string::npos) continue;
        std::string ext = name.substr(dot + 1);
        std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
        if (ext == "mp3" || ext == "wav") {
            list.push_back({name, std::string("sdmc:/music/") + name});
        }
    }
    closedir(dir);
    std::sort(list.begin(), list.end(), [](const TrackInfo& a, const TrackInfo& b) { return a.name < b.name; });
    return list;
}

void saveStateForBg(const std::string& trackPath, int themeIdx, int visMode, int presetIdx, int langIdx) {
    mkdir("sdmc:/config", 0777);
    mkdir("sdmc:/config/WaveSX", 0777);
    FILE* f = fopen("sdmc:/config/WaveSX/state.ini", "w");
    if (!f) return;
    SDL_LockMutex(g_player.mtx);
    fprintf(f, "bg=%d\nplaying=%d\nframe=%zu\nvol=%.2f\nspd=%.2f\nmode=%d\ntheme=%d\nvis=%d\npreset=%d\nlang=%d\neq=%.1f,%.1f,%.1f,%.1f,%.1f\npath=%s\n",
        g_player.bgEnabled ? 1 : 0,
        g_player.playing ? 1 : 0,
        g_player.curFrame,
        g_player.volume,
        g_player.speed,
        g_player.playMode,
        themeIdx,
        visMode,
        presetIdx,
        langIdx,
        g_player.bandGain[0], g_player.bandGain[1], g_player.bandGain[2], g_player.bandGain[3], g_player.bandGain[4],
        trackPath.c_str());
    SDL_UnlockMutex(g_player.mtx);
    fclose(f);
}

void loadStateOnStart(int& themeIdx, int& visMode, int& presetIdx, int& langIdx, std::string& lastPath) {
    FILE* f = fopen("sdmc:/config/WaveSX/state.ini", "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        int iv = 0; float fv = 0, eq[5] = {0};
        if (sscanf(line, "bg=%d", &iv) == 1) g_player.bgEnabled = (iv != 0);
        else if (sscanf(line, "vol=%f", &fv) == 1) g_player.volume = std::max(0.1f, std::min(2.5f, fv));
        else if (sscanf(line, "spd=%f", &fv) == 1) g_player.speed = std::max(0.5f, std::min(2.0f, fv));
        else if (sscanf(line, "mode=%d", &iv) == 1) g_player.playMode = iv % 3;
        else if (sscanf(line, "theme=%d", &iv) == 1) themeIdx = iv % 6;
        else if (sscanf(line, "vis=%d", &iv) == 1) visMode = iv % 5;
        else if (sscanf(line, "preset=%d", &iv) == 1) presetIdx = iv % 6;
        else if (sscanf(line, "lang=%d", &iv) == 1) langIdx = iv % 2;
        else if (sscanf(line, "eq=%f,%f,%f,%f,%f", &eq[0], &eq[1], &eq[2], &eq[3], &eq[4]) == 5) {
            for (int i = 0; i < 5; i++) g_player.bandGain[i] = eq[i];
            updateEqFilters();
        } else if (strncmp(line, "path=", 5) == 0) {
            lastPath = line + 5;
            while (!lastPath.empty() && (lastPath.back() == '\n' || lastPath.back() == '\r')) lastPath.pop_back();
        }
    }
    fclose(f);
}

struct Theme {
    const char* name;
    SDL_Color bg, panel, card, accent, secondary, text, muted;
};

static const Theme g_themes[6] = {
    {"Cyber Cyan",     {11, 14, 20, 255}, {18, 23, 33, 255}, {28, 36, 52, 255}, {0, 220, 255, 255},  {255, 65, 130, 255}, {245, 248, 255, 255}, {130, 145, 170, 255}},
    {"Walkman Orange", {14, 12, 10, 255}, {24, 20, 17, 255}, {38, 31, 26, 255}, {255, 135, 20, 255}, {255, 200, 60, 255}, {252, 246, 240, 255}, {165, 145, 130, 255}},
    {"Emerald Matrix", {8, 16, 12, 255},  {14, 28, 21, 255}, {22, 44, 33, 255}, {30, 240, 130, 255}, {160, 255, 80, 255}, {240, 255, 245, 255}, {120, 165, 140, 255}},
    {"Crimson OLED",   {8, 8, 10, 255},   {20, 18, 22, 255}, {36, 28, 34, 255}, {255, 45, 85, 255},  {255, 150, 170, 255},{255, 250, 252, 255}, {160, 140, 148, 255}},
    {"Royal Violet",   {15, 11, 24, 255}, {25, 19, 38, 255}, {40, 31, 60, 255}, {185, 95, 255, 255}, {255, 205, 75, 255}, {248, 244, 255, 255}, {150, 138, 175, 255}},
    {"Monochrome B&W", {0, 0, 0, 255},    {16, 16, 16, 255}, {34, 34, 34, 255}, {255, 255, 255, 255},{185, 185, 185, 255},{255, 255, 255, 255}, {135, 135, 135, 255}}
};
int main(int argc, char* argv[]) {
    mkdir("sdmc:/config", 0777);
    mkdir("sdmc:/config/WaveSX", 0777);
    FILE* lf = fopen("sdmc:/config/WaveSX/active.lock", "w");
    if (lf) fclose(lf);

    srand((unsigned int)time(NULL));
    mpg123_init();
    SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO);
    TTF_Init();

    g_player.mtx = SDL_CreateMutex();
    updateEqFilters();

    int themeIdx = 0, visMode = 0, presetIdx = 0, langIdx = 1;
    std::string lastPath;
    loadStateOnStart(themeIdx, visMode, presetIdx, langIdx, lastPath);

    SDL_AudioSpec want, have;
    memset(&want, 0, sizeof(want));
    want.freq = OUT_RATE;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    want.samples = 2048;
    want.callback = audioCallback;
    SDL_AudioDeviceID audioDev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    SDL_PauseAudioDevice(audioDev, 0);

    SDL_Window* win = SDL_CreateWindow("WaveSX", 0, 0, SCREEN_W, SCREEN_H, 0);
    SDL_Renderer* ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);

    int fontLen = (int)(font_ttf_end - font_ttf);
    TTF_Font* fontHero = TTF_OpenFontRW(SDL_RWFromConstMem(font_ttf, fontLen), 1, 26);
    TTF_Font* fontMed  = TTF_OpenFontRW(SDL_RWFromConstMem(font_ttf, fontLen), 1, 19);
    TTF_Font* fontTiny = TTF_OpenFontRW(SDL_RWFromConstMem(font_ttf, fontLen), 1, 15);

    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);

    std::vector<TrackInfo> tracks = scanMusicFolder();
    int trackCursor = 0, currentTrack = -1, trackScroll = 0;
    int activeTab = 0;
    int selectedBand = 0;
    int fxCursor = 0;
    bool zenMode = false;

    const char* visNamesEn[5]  = {"Spectrum Bars", "Oscilloscope", "Mirror Wave", "Retro Blocks", "Neon Ring"};
    const char* visNamesRu[5]  = {"Столбики", "Осциллограф", "Зеркало", "Ретро-блоки", "Неоновое кольцо"};
    const char* modeNamesEn[3] = {"Next Track", "Loop Track", "Shuffle"};
    const char* modeNamesRu[3] = {"По очереди", "Повтор трека", "Случайно"};
    const char* bandNames[5]   = {"60 Hz", "230 Hz", "910 Hz", "3.6 kHz", "14 kHz"};

    if (!tracks.empty()) {
        int startIdx = 0;
        for (int i = 0; i < (int)tracks.size(); i++) {
            if (tracks[i].path == lastPath) { startIdx = i; break; }
        }
        if (openTrackStream(tracks[startIdx].path)) {
            currentTrack = startIdx;
            trackCursor = startIdx;
        }
    }

    auto playTrackAt = [&](int idx) {
        if (idx < 0 || idx >= (int)tracks.size()) return;
        if (openTrackStream(tracks[idx].path)) {
            currentTrack = idx;
            trackCursor = idx;
            if (trackCursor < trackScroll) trackScroll = trackCursor;
            if (trackCursor >= trackScroll + 5) trackScroll = trackCursor - 4;
            saveStateForBg(tracks[currentTrack].path, themeIdx, visMode, presetIdx, langIdx);
        }
    };

    auto drawText = [&](TTF_Font* f, const char* txt, int x, int y, SDL_Color col, bool center = false) {
        if (!f || !txt || !txt[0]) return;
        SDL_Surface* s = TTF_RenderUTF8_Blended(f, txt, col);
        if (!s) return;
        SDL_Texture* t = SDL_CreateTextureFromSurface(ren, s);
        SDL_Rect r = {center ? (x - s->w / 2) : x, y, s->w, s->h};
        SDL_RenderCopy(ren, t, NULL, &r);
        SDL_DestroyTexture(t);
        SDL_FreeSurface(s);
    };

    auto drawRect = [&](int x, int y, int w, int h, SDL_Color col, bool fill = true) {
        SDL_SetRenderDrawColor(ren, col.r, col.g, col.b, col.a);
        SDL_Rect r = {x, y, w, h};
        if (fill) SDL_RenderFillRect(ren, &r); else SDL_RenderDrawRect(ren, &r);
    };

    auto lerpCol = [](SDL_Color a, SDL_Color b, float t) -> SDL_Color {
        if (t < 0.0f) t = 0.0f; else if (t > 1.0f) t = 1.0f;
        return {
            (Uint8)(a.r + (b.r - a.r) * t),
            (Uint8)(a.g + (b.g - a.g) * t),
            (Uint8)(a.b + (b.b - a.b) * t),
            255
        };
    };

    while (appletMainLoop()) {
        padUpdate(&pad);
        u64 kDown = padGetButtonsDown(&pad);
        u64 kHeld = padGetButtons(&pad);
        if (kDown & HidNpadButton_Plus) break;

        if (((kHeld & HidNpadButton_ZL) && (kDown & HidNpadButton_ZR)) ||
            ((kHeld & HidNpadButton_ZR) && (kDown & HidNpadButton_ZL))) {
            zenMode = !zenMode;
        }

        if (!tracks.empty() && (zenMode || activeTab == 0)) {
            if (kDown & HidNpadButton_Right) playTrackAt((currentTrack + 1) % (int)tracks.size());
            if (kDown & HidNpadButton_Left)  playTrackAt((currentTrack + (int)tracks.size() - 1) % (int)tracks.size());
        }

        bool ended = false;
        SDL_LockMutex(g_player.mtx);
        if (g_player.trackEnded) {
            g_player.trackEnded = false;
            ended = true;
        }
        SDL_UnlockMutex(g_player.mtx);

        if (ended && !tracks.empty()) {
            if (g_player.playMode == 1 && currentTrack >= 0) {
                playTrackAt(currentTrack);
            } else if (g_player.playMode == 2 && tracks.size() > 1) {
                int rnd = currentTrack;
                while (rnd == currentTrack) rnd = rand() % (int)tracks.size();
                playTrackAt(rnd);
            } else {
                playTrackAt((currentTrack + 1) % (int)tracks.size());
            }
        }

        if ((kDown & HidNpadButton_ZR) && !(kHeld & HidNpadButton_ZL)) activeTab = (activeTab + 1) % 3;
        if ((kDown & HidNpadButton_ZL) && !(kHeld & HidNpadButton_ZR)) activeTab = (activeTab + 2) % 3;
        if (kDown & HidNpadButton_Minus) themeIdx = (themeIdx + 1) % 6;
        if (kDown & HidNpadButton_Y) visMode = (visMode + 1) % 5;

        if (kDown & HidNpadButton_X) {
            SDL_LockMutex(g_player.mtx);
            g_player.playMode = (g_player.playMode + 1) % 3;
            SDL_UnlockMutex(g_player.mtx);
        }

        if (kDown & HidNpadButton_B) {
            SDL_LockMutex(g_player.mtx);
            if (g_player.totalFrames > 0) g_player.playing = !g_player.playing;
            SDL_UnlockMutex(g_player.mtx);
        }

        if ((kDown & HidNpadButton_L) || (kDown & HidNpadButton_R)) {
            SDL_LockMutex(g_player.mtx);
            long delta = (kDown & HidNpadButton_R) ? (OUT_RATE * 5) : (-OUT_RATE * 5);
            if (g_player.isWav) {
                long np = (long)g_player.curFrame + delta;
                g_player.curFrame = (size_t)std::max(0L, std::min((long)g_player.wavFrames - 1, np));
            } else if (g_player.mh) {
                off_t np = mpg123_tell(g_player.mh) + delta;
                if (np < 0) np = 0;
                mpg123_seek(g_player.mh, np, SEEK_SET);
                g_player.curFrame = (size_t)np;
            }
            SDL_UnlockMutex(g_player.mtx);
        }

        HidAnalogStickState rStick = padGetStickPos(&pad, 1);
        if (abs(rStick.y) > 8000 || abs(rStick.x) > 8000) {
            SDL_LockMutex(g_player.mtx);
            if (rStick.y > 8000)  g_player.volume = std::min(2.5f, g_player.volume + 0.02f);
            if (rStick.y < -8000) g_player.volume = std::max(0.1f, g_player.volume - 0.02f);
            if (rStick.x > 8000)  g_player.speed  = std::min(2.0f, g_player.speed + 0.01f);
            if (rStick.x < -8000) g_player.speed  = std::max(0.5f, g_player.speed - 0.01f);
            SDL_UnlockMutex(g_player.mtx);
        }
        if (!zenMode) {
            if (activeTab == 0 && !tracks.empty()) {
                if (kDown & HidNpadButton_Down && trackCursor + 1 < (int)tracks.size()) {
                    trackCursor++;
                    if (trackCursor >= trackScroll + 5) trackScroll++;
                }
                if (kDown & HidNpadButton_Up && trackCursor > 0) {
                    trackCursor--;
                    if (trackCursor < trackScroll) trackScroll--;
                }
                if (kDown & HidNpadButton_A) playTrackAt(trackCursor);
            } else if (activeTab == 1) {
                if (kDown & HidNpadButton_Right) selectedBand = (selectedBand + 1) % 5;
                if (kDown & HidNpadButton_Left)  selectedBand = (selectedBand + 4) % 5;
                if ((kDown & HidNpadButton_Up) || (kDown & HidNpadButton_Down)) {
                    presetIdx = 5;
                    SDL_LockMutex(g_player.mtx);
                    float step = (kDown & HidNpadButton_Up) ? 1.5f : -1.5f;
                    g_player.bandGain[selectedBand] = std::max(-12.0f, std::min(12.0f, g_player.bandGain[selectedBand] + step));
                    updateEqFilters();
                    SDL_UnlockMutex(g_player.mtx);
                }
                if (kDown & HidNpadButton_A) {
                    presetIdx = (presetIdx + 1) % 5;
                    SDL_LockMutex(g_player.mtx);
                    for (int i = 0; i < 5; i++) g_player.bandGain[i] = g_presets[presetIdx].gains[i];
                    updateEqFilters();
                    SDL_UnlockMutex(g_player.mtx);
                }
            } else if (activeTab == 2) {
                if (kDown & HidNpadButton_Down) fxCursor = (fxCursor + 1) % 6;
                if (kDown & HidNpadButton_Up)   fxCursor = (fxCursor + 5) % 6;
                if ((kDown & HidNpadButton_A) || (kDown & HidNpadButton_Right) || (kDown & HidNpadButton_Left)) {
                    int dir = (kDown & HidNpadButton_Left) ? -1 : 1;
                    SDL_LockMutex(g_player.mtx);
                    if (fxCursor == 0) g_player.playMode = (g_player.playMode + 3 + dir) % 3;
                    else if (fxCursor == 1) g_player.speed = std::max(0.5f, std::min(2.0f, g_player.speed + dir * 0.05f));
                    else if (fxCursor == 2) g_player.volume = std::max(0.1f, std::min(2.5f, g_player.volume + dir * 0.10f));
                    else if (fxCursor == 3) themeIdx = (themeIdx + 6 + dir) % 6;
                    else if (fxCursor == 4) g_player.bgEnabled = !g_player.bgEnabled;
                    else if (fxCursor == 5) langIdx = 1 - langIdx;
                    SDL_UnlockMutex(g_player.mtx);
                }
            }
        }

        const Theme& T = g_themes[themeIdx];
        drawRect(0, 0, SCREEN_W, SCREEN_H, T.bg);

        SDL_LockMutex(g_player.mtx);
        bool isPlaying = g_player.playing;
        size_t curF = g_player.curFrame;
        size_t totF = g_player.totalFrames;
        float curVol = g_player.volume;
        float curSpd = g_player.speed;
        int curMode = g_player.playMode;
        bool bgOn = g_player.bgEnabled;
        float spec[SPECTRUM_BARS], wave[128], gains[5];
        memcpy(spec, g_player.spectrum, sizeof(spec));
        memcpy(wave, g_player.waveScope, sizeof(wave));
        memcpy(gains, g_player.bandGain, sizeof(gains));
        SDL_UnlockMutex(g_player.mtx);

        auto getBarColor = [&](int b, int totalBars, int levelPct) -> SDL_Color {
            static const SDL_Color pal[6][3] = {
                {{20, 75, 195, 255},  {0, 220, 255, 255},  {255, 65, 175, 255}},
                {{140, 45, 5, 255},   {255, 135, 20, 255}, {255, 225, 70, 255}},
                {{12, 85, 35, 255},   {85, 210, 60, 255},  {185, 255, 75, 255}},
                {{110, 10, 30, 255},  {255, 45, 85, 255},  {255, 165, 185, 255}},
                {{65, 25, 140, 255},  {185, 95, 255, 255}, {255, 210, 80, 255}},
                {{65, 65, 65, 255},   {165, 165, 165, 255},{255, 255, 255, 255}}
            };
            float pos = (float)b / (float)(totalBars - 1);
            float mix = pos * 0.65f + (levelPct / 100.0f) * 0.35f;
            if (mix < 0.5f) return lerpCol(pal[themeIdx][0], pal[themeIdx][1], mix * 2.0f);
            return lerpCol(pal[themeIdx][1], pal[themeIdx][2], (mix - 0.5f) * 2.0f);
        };

        if (zenMode) {
            if (visMode == 0) {
                int barW = 1200 / SPECTRUM_BARS;
                for (int b = 0; b < SPECTRUM_BARS; b++) {
                    int h = (int)(spec[b] * 560.0f);
                    drawRect(40 + b * barW, 650 - h, barW - 8, h, getBarColor(b, SPECTRUM_BARS, (int)(spec[b] * 100.0f)));
                }
            } else if (visMode == 1) {
                for (int i = 0; i < 127; i++) {
                    SDL_Color lc = getBarColor(i / 4, SPECTRUM_BARS, 85);
                    SDL_SetRenderDrawColor(ren, lc.r, lc.g, lc.b, 255);
                    int x1 = 40 + (i * 1200) / 127, y1 = 350 - (int)(wave[i] * 260.0f);
                    int x2 = 40 + ((i + 1) * 1200) / 127, y2 = 350 - (int)(wave[i + 1] * 260.0f);
                    SDL_RenderDrawLine(ren, x1, y1, x2, y2);
                }
            } else if (visMode == 2) {
                int barW = 1200 / SPECTRUM_BARS;
                for (int b = 0; b < SPECTRUM_BARS; b++) {
                    int h = (int)(spec[b] * 270.0f);
                    drawRect(40 + b * barW, 350 - h, barW - 8, h * 2, getBarColor(b, SPECTRUM_BARS, (int)(spec[b] * 100.0f)));
                }
            } else if (visMode == 3) {
                int barW = 1200 / SPECTRUM_BARS;
                for (int b = 0; b < SPECTRUM_BARS; b++) {
                    int blocks = (int)(spec[b] * 28.0f);
                    for (int k = 0; k < blocks; k++) {
                        drawRect(40 + b * barW, 650 - k * 21, barW - 10, 15, getBarColor(b, SPECTRUM_BARS, (k * 100) / 28));
                    }
                }
            } else {
                int cx = 640, cy = 345, baseR = 135, rays = 96;
                for (int i = 0; i < rays; i++) {
                    int b = (i * SPECTRUM_BARS) / rays;
                    float ang = (2.0f * (float)M_PI * i) / rays, val = spec[b];
                    SDL_Color rc = getBarColor(b, SPECTRUM_BARS, (int)(val * 100.0f));
                    SDL_SetRenderDrawColor(ren, rc.r, rc.g, rc.b, 255);
                    float rIn = baseR - val * 18.0f, rOut = baseR + 12.0f + val * 155.0f;
                    int x1 = cx + (int)(cosf(ang) * rIn), y1 = cy + (int)(sinf(ang) * rIn);
                    int x2 = cx + (int)(cosf(ang) * rOut), y2 = cy + (int)(sinf(ang) * rOut);
                    SDL_RenderDrawLine(ren, x1, y1, x2, y2);
                    SDL_RenderDrawLine(ren, x1 + 1, y1, x2 + 1, y2);
                }
                for (int ring = -2; ring <= 2; ring++) {
                    for (int s = 0; s < 120; s++) {
                        float a1 = (2.0f * (float)M_PI * s) / 120.0f, a2 = (2.0f * (float)M_PI * (s + 1)) / 120.0f;
                        SDL_Color cc = getBarColor((s * SPECTRUM_BARS) / 120, SPECTRUM_BARS, 90);
                        SDL_SetRenderDrawColor(ren, cc.r, cc.g, cc.b, 255);
                        int r = baseR + ring;
                        SDL_RenderDrawLine(ren, cx + (int)(cosf(a1) * r), cy + (int)(sinf(a1) * r), cx + (int)(cosf(a2) * r), cy + (int)(sinf(a2) * r));
                    }
                }
            }
            std::string zTitle = (currentTrack >= 0 && currentTrack < (int)tracks.size()) ? tracks[currentTrack].name : "WaveSX";
            drawText(fontTiny, zTitle.c_str(), 640, 678, T.muted, true);
            SDL_RenderPresent(ren);
            continue;
        }
        drawRect(30, 18, 1220, 225, T.panel);
        drawRect(30, 18, 1220, 225, T.card, false);
        drawText(fontTiny, "WAVESX // BY P747", 50, 28, T.muted);
        char topBadges[160];
        snprintf(topBadges, sizeof(topBadges), "%s: %s [-]  |  %s: %s [Y]  |  %s [X]  |  [ZL+ZR] Zen",
            langIdx ? "ТЕМА" : "THEME", T.name,
            langIdx ? "ВИД" : "VIS", langIdx ? visNamesRu[visMode] : visNamesEn[visMode],
            langIdx ? modeNamesRu[curMode] : modeNamesEn[curMode]);
        drawText(fontTiny, topBadges, 390, 28, T.accent);

        if (visMode == 0) {
            int barW = 1160 / SPECTRUM_BARS;
            for (int b = 0; b < SPECTRUM_BARS; b++) {
                int h = (int)(spec[b] * 165.0f);
                drawRect(60 + b * barW, 232 - h, barW - 6, h, getBarColor(b, SPECTRUM_BARS, (int)(spec[b] * 100.0f)));
            }
        } else if (visMode == 1) {
            for (int i = 0; i < 127; i++) {
                SDL_Color lc = getBarColor(i / 4, SPECTRUM_BARS, 85);
                SDL_SetRenderDrawColor(ren, lc.r, lc.g, lc.b, 255);
                int x1 = 55 + (i * 1170) / 127, y1 = 142 - (int)(wave[i] * 78.0f);
                int x2 = 55 + ((i + 1) * 1170) / 127, y2 = 142 - (int)(wave[i + 1] * 78.0f);
                SDL_RenderDrawLine(ren, x1, y1, x2, y2);
            }
        } else if (visMode == 2) {
            int barW = 1160 / SPECTRUM_BARS;
            for (int b = 0; b < SPECTRUM_BARS; b++) {
                int h = (int)(spec[b] * 82.0f);
                drawRect(60 + b * barW, 142 - h, barW - 6, h * 2, getBarColor(b, SPECTRUM_BARS, (int)(spec[b] * 100.0f)));
            }
        } else if (visMode == 3) {
            int barW = 1160 / SPECTRUM_BARS;
            for (int b = 0; b < SPECTRUM_BARS; b++) {
                int blocks = (int)(spec[b] * 12.0f);
                for (int k = 0; k < blocks; k++) {
                    drawRect(60 + b * barW, 232 - k * 14, barW - 8, 10, getBarColor(b, SPECTRUM_BARS, (k * 100) / 12));
                }
            }
        } else {
            int cx = 640, cy = 135, baseR = 54, rays = 72;
            for (int i = 0; i < rays; i++) {
                int b = (i * SPECTRUM_BARS) / rays;
                float ang = (2.0f * (float)M_PI * i) / rays, val = spec[b];
                SDL_Color rc = getBarColor(b, SPECTRUM_BARS, (int)(val * 100.0f));
                SDL_SetRenderDrawColor(ren, rc.r, rc.g, rc.b, 255);
                float rIn = baseR - val * 8.0f, rOut = baseR + 6.0f + val * 44.0f;
                SDL_RenderDrawLine(ren, cx + (int)(cosf(ang) * rIn), cy + (int)(sinf(ang) * rIn), cx + (int)(cosf(ang) * rOut), cy + (int)(sinf(ang) * rOut));
            }
            for (int ring = -1; ring <= 1; ring++) {
                for (int s = 0; s < 90; s++) {
                    float a1 = (2.0f * (float)M_PI * s) / 90.0f, a2 = (2.0f * (float)M_PI * (s + 1)) / 90.0f;
                    SDL_Color cc = getBarColor((s * SPECTRUM_BARS) / 90, SPECTRUM_BARS, 90);
                    SDL_SetRenderDrawColor(ren, cc.r, cc.g, cc.b, 255);
                    int r = baseR + ring;
                    SDL_RenderDrawLine(ren, cx + (int)(cosf(a1) * r), cy + (int)(sinf(a1) * r), cx + (int)(cosf(a2) * r), cy + (int)(sinf(a2) * r));
                }
            }
        }

        drawRect(30, 254, 1220, 108, T.panel);
        std::string nowTitle = (currentTrack >= 0 && currentTrack < (int)tracks.size())
            ? tracks[currentTrack].name
            : (langIdx ? "Нет треков в папке sdmc:/music/" : "No tracks in sdmc:/music/");
        if (nowTitle.size() > 64) nowTitle = nowTitle.substr(0, 64) + "...";
        drawText(fontHero, nowTitle.c_str(), 640, 264, T.text, true);

        int curSec = (int)(curF / OUT_RATE), totSec = (int)(totF / OUT_RATE);
        char statLine[180];
        snprintf(statLine, sizeof(statLine), "%s  |  %02d:%02d / %02d:%02d  |  %s: %d%%  |  %s: %.2fx  |  BG: %s",
            isPlaying ? (langIdx ? "ИГРАЕТ" : "PLAYING") : (langIdx ? "ПАУЗА" : "PAUSED"),
            curSec / 60, curSec % 60, totSec / 60, totSec % 60,
            langIdx ? "ЗВУК" : "VOL", (int)(curVol * 100.0f),
            langIdx ? "СКОРОСТЬ" : "SPEED", curSpd,
            bgOn ? "ON" : "OFF");
        drawText(fontTiny, statLine, 640, 302, T.accent, true);

        drawRect(70, 332, 1140, 14, T.card);
        if (totF > 0) {
            int fillW = (int)(((double)1140 * curF) / (double)totF);
            if (fillW > 1140) fillW = 1140;
            drawRect(70, 332, fillW, 14, T.secondary);
        }

        const char* tabTitles[3] = {
            langIdx ? "[ZL/ZR]  1. ПЛЕЙЛИСТ" : "[ZL/ZR]  1. PLAYLIST",
            langIdx ? "2. ЭКВАЛАЙЗЕР (5 ПОЛОС)" : "2. 5-BAND EQUALIZER",
            langIdx ? "3. ЭФФЕКТЫ И ФОН" : "3. FX & BACKGROUND"
        };
        for (int t = 0; t < 3; t++) {
            int tx = 30 + t * 410;
            bool sel = (activeTab == t);
            drawRect(tx, 374, 400, 38, sel ? T.accent : T.panel);
            drawText(fontTiny, tabTitles[t], tx + 200, 384, sel ? T.bg : T.muted, true);
        }

        drawRect(30, 416, 1220, 260, T.panel);
        if (activeTab == 0) {
            if (tracks.empty()) {
                drawText(fontMed, langIdx ? "Закиньте .mp3 или .wav в sdmc:/music/ и перезапустите WaveSX" : "Put .mp3 or .wav files into sdmc:/music/ and restart WaveSX", 640, 520, T.muted, true);
            } else {
                for (int i = trackScroll, shown = 0; i < (int)tracks.size() && shown < 5; i++, shown++) {
                    int y = 428 + shown * 46;
                    bool sel = (i == trackCursor), act = (i == currentTrack);
                    drawRect(50, y, 1180, 40, sel ? T.card : T.bg);
                    if (sel || act) drawRect(50, y, 1180, 40, act ? T.secondary : T.accent, false);
                    char rowBuf[256];
                    snprintf(rowBuf, sizeof(rowBuf), "%s  %02d. %s", act ? ">" : " ", i + 1, tracks[i].name.c_str());
                    drawText(fontMed, rowBuf, 70, y + 9, act ? T.secondary : T.text);
                }
            }
        } else if (activeTab == 1) {
            char eqHdr[160];
            snprintf(eqHdr, sizeof(eqHdr), langIdx ? "ПРЕСЕТ: %s ([A] сменить пресет, Влево/Вправо выбор полосы, Вверх/Вниз дБ)" : "PRESET: %s (Press [A] to cycle presets, Left/Right select band, Up/Down dB)", g_presets[presetIdx].name);
            drawText(fontTiny, eqHdr, 640, 428, T.accent, true);
            for (int b = 0; b < 5; b++) {
                int bx = 160 + b * 225, by = 466;
                bool bSel = (selectedBand == b);
                drawRect(bx + 22, by, 12, 150, T.card);
                int knobY = by + 75 - (int)((gains[b] / 12.0f) * 65.0f);
                drawRect(bx + 6, knobY - 8, 44, 16, bSel ? T.secondary : T.accent);
                char dbTxt[32];
                snprintf(dbTxt, sizeof(dbTxt), "%+.1f dB", gains[b]);
                drawText(fontTiny, dbTxt, bx + 28, by + 158, bSel ? T.text : T.muted, true);
                drawText(fontTiny, bandNames[b], bx + 28, by + 178, bSel ? T.accent : T.muted, true);
            }
        } else {
            const char* fxLabels[6] = {
                langIdx ? "Режим (По очереди / Повтор / Случайно)" : "Playback Mode (Next / Loop Track / Shuffle)",
                langIdx ? "Скорость воспроизведения (0.50x - 2.00x)" : "Playback Speed (0.50x - 2.00x)",
                langIdx ? "Усиление громкости (до 250%)" : "Master Volume Boost (up to 250%)",
                langIdx ? "Цветовая тема оформления" : "UI Color Theme",
                langIdx ? "Фоновый модуль при выходе (WaveSX BG)" : "Keep Playing in Background (WaveSX BG)",
                langIdx ? "Язык интерфейса (Русский / English)" : "Interface Language (English / Русский)"
            };
            char fxVals[6][64];
            snprintf(fxVals[0], 64, "%s", langIdx ? modeNamesRu[curMode] : modeNamesEn[curMode]);
            snprintf(fxVals[1], 64, "%.2fx", curSpd);
            snprintf(fxVals[2], 64, "%d%%", (int)(curVol * 100.0f));
            snprintf(fxVals[3], 64, "%s", T.name);
            snprintf(fxVals[4], 64, "%s", bgOn ? "ON" : "OFF");
            snprintf(fxVals[5], 64, "%s", langIdx ? "РУССКИЙ" : "ENGLISH");

            for (int k = 0; k < 6; k++) {
                int y = 424 + k * 41;
                bool sel = (fxCursor == k);
                drawRect(50, y, 1180, 36, sel ? T.card : T.bg);
                if (sel) drawRect(50, y, 1180, 36, T.accent, false);
                drawText(fontMed, fxLabels[k], 75, y + 6, T.text);
                drawText(fontMed, fxVals[k], 1030, y + 6, sel ? T.secondary : T.accent);
            }
        }

        drawText(fontTiny,
            langIdx ? "[A] Выбор  [B] Пауза  [<-/->] Пред/След трек  [L/R] Мотать 5с  [ZL+ZR] Только спектр  [-] Тема  [+] Выход"
                    : "[A] Select  [B] Pause  [<-/->] Prev/Next Track  [L/R] Seek 5s  [ZL+ZR] Pure EQ  [-] Theme  [+] Exit",
            640, 688, T.muted, true);
        SDL_RenderPresent(ren);
    }

    if (!tracks.empty() && currentTrack >= 0) {
        saveStateForBg(tracks[currentTrack].path, themeIdx, visMode, presetIdx, langIdx);
    }
    SDL_CloseAudioDevice(audioDev);
    SDL_LockMutex(g_player.mtx);
    closeStreamLocked();
    SDL_UnlockMutex(g_player.mtx);
    SDL_DestroyMutex(g_player.mtx);
    TTF_CloseFont(fontHero); TTF_CloseFont(fontMed); TTF_CloseFont(fontTiny); TTF_Quit();
    SDL_DestroyRenderer(ren); SDL_DestroyWindow(win); SDL_Quit();
    mpg123_exit();
    remove("sdmc:/config/WaveSX/active.lock");
    return 0;
}
