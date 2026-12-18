#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <dirent.h>
#include <sys/stat.h>
#include <vector>
#include <string>
#include <algorithm>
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
    float gains[5]; // 60Hz, 230Hz, 910Hz, 3.6kHz, 14kHz (в дБ от -12 до +12)
};

static const EqPreset g_presets[6] = {
    {"Flat (Ровный)",       { 0.0f,  0.0f,  0.0f,  0.0f,  0.0f}},
    {"Bass Boost (Бас)",   {+9.0f, +5.0f,  0.0f, +1.0f, +2.0f}},
    {"Electronic (Клуб)",  {+6.0f, +3.0f, -2.0f, +4.0f, +7.0f}},
    {"Vocal (Вокал)",      {-3.0f, +1.0f, +6.0f, +4.0f, +1.0f}},
    {"Rock (Рок)",         {+5.0f, +2.0f, -1.0f, +4.0f, +6.0f}},
    {"Custom (Свой)",      { 0.0f,  0.0f,  0.0f,  0.0f,  0.0f}}
};

// Состояние 5-полосного DSP-эквалайзера (Биквадратные фильтры Biquad)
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

struct PlayerState {
    SDL_mutex* mtx = NULL;
    std::vector<s16> pcm; // Стерео PCM 48000 Hz
    size_t totalFrames = 0;
    double playPos = 0.0;
    bool playing = false;
    float volume = 0.85f;
    float speed = 1.0f;
    float bandGain[5] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    Biquad filters[5];
    float spectrum[SPECTRUM_BARS] = {0.0f};
    float waveScope[128] = {0.0f};
};

static PlayerState g_player;

void updateEqFilters(void) {
    const float freqs[5] = {60.0f, 230.0f, 910.0f, 3600.0f, 14000.0f};
    for (int i = 0; i < 5; i++) {
        g_player.filters[i].setPeaking(freqs[i], g_player.bandGain[i]);
    }
}
// Аудио-коллбэк SDL: меняет скорость, применяет 5-полосный EQ и считает спектр
void audioCallback(void* userdata, Uint8* stream, int len) {
    memset(stream, 0, len);
    s16* out = (s16*)stream;
    int outFrames = len / (2 * sizeof(s16));

    SDL_LockMutex(g_player.mtx);
    if (!g_player.playing || g_player.totalFrames == 0) {
        for (int b = 0; b < SPECTRUM_BARS; b++) g_player.spectrum[b] *= 0.85f;
        for (int w = 0; w < 128; w++) g_player.waveScope[w] *= 0.85f;
        SDL_UnlockMutex(g_player.mtx);
        return;
    }

    float maxBlockPeak = 0.0f;
    for (int i = 0; i < outFrames; i++) {
        size_t idx = (size_t)g_player.playPos;
        if (idx + 1 >= g_player.totalFrames) {
            g_player.playing = false;
            g_player.playPos = 0.0;
            break;
        }
        float frac = (float)(g_player.playPos - (double)idx);
        float l0 = g_player.pcm[idx * 2] / 32768.0f;
        float r0 = g_player.pcm[idx * 2 + 1] / 32768.0f;
        float l1 = g_player.pcm[(idx + 1) * 2] / 32768.0f;
        float r1 = g_player.pcm[(idx + 1) * 2 + 1] / 32768.0f;

        float l = l0 + (l1 - l0) * frac;
        float r = r0 + (r1 - r0) * frac;

        for (int b = 0; b < 5; b++) {
            l = g_player.filters[b].process(l, 0);
            r = g_player.filters[b].process(r, 1);
        }

        l *= g_player.volume;
        r *= g_player.volume;
        if (l > 1.0f) l = 1.0f; else if (l < -1.0f) l = -1.0f;
        if (r > 1.0f) r = 1.0f; else if (r < -1.0f) r = -1.0f;

        out[i * 2] = (s16)(l * 32767.0f);
        out[i * 2 + 1] = (s16)(r * 32767.0f);

        float mono = 0.5f * (l + r);
        if (fabsf(mono) > maxBlockPeak) maxBlockPeak = fabsf(mono);
        if (i < 128) g_player.waveScope[i] = mono;

        g_player.playPos += (double)g_player.speed;
    }

    // Расчёт живого спектра по 32 полосам с учётом настроек эквалайзера
    for (int b = 0; b < SPECTRUM_BARS; b++) {
        float norm = (float)b / (float)(SPECTRUM_BARS - 1);
        int eqIdx = (int)(norm * 4.99f);
        float eqBoost = powf(10.0f, g_player.bandGain[eqIdx] / 24.0f);
        float shape = (b < 8) ? 1.15f : ((b < 20) ? 0.90f : 0.70f);
        float jitter = 0.65f + 0.35f * sinf((float)g_player.playPos * 0.0025f * (b + 1));
        float target = maxBlockPeak * shape * eqBoost * jitter * 1.45f;
        if (target > 1.0f) target = 1.0f;
        if (target > g_player.spectrum[b]) g_player.spectrum[b] = target;
        else g_player.spectrum[b] = g_player.spectrum[b] * 0.82f + target * 0.18f;
    }
    SDL_UnlockMutex(g_player.mtx);
}

// Загрузка MP3 или WAV в память (48 kHz Stereo)
bool loadTrackFile(const std::string& path) {
    std::vector<s16> decoded;
    std::string ext = path.substr(path.find_last_of('.') + 1);
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);

    if (ext == "mp3") {
        int err = 0;
        mpg123_handle* mh = mpg123_new(NULL, &err);
        if (!mh) return false;
        mpg123_param(mh, MPG123_FORCE_RATE, OUT_RATE, 0);
        mpg123_param(mh, MPG123_ADD_FLAGS, MPG123_FORCE_STEREO, 0);
        if (mpg123_open(mh, path.c_str()) != MPG123_OK) {
            mpg123_delete(mh);
            return false;
        }
                unsigned char buf[32768];
        size_t done = 0;
        while (true) {
            int ret = mpg123_read(mh, buf, sizeof(buf), &done);
            if (done > 0) {
                s16* samples = (s16*)buf;
                size_t count = done / sizeof(s16);
                decoded.insert(decoded.end(), samples, samples + count);
            }
            if (ret == MPG123_NEW_FORMAT) continue;
            if (ret != MPG123_OK) break;
        }

        }
        mpg123_close(mh);
        mpg123_delete(mh);
    } else if (ext == "wav") {
        SDL_AudioSpec wavSpec;
        Uint8* wavBuf = NULL;
        Uint32 wavLen = 0;
        if (!SDL_LoadWAV(path.c_str(), &wavSpec, &wavBuf, &wavLen)) return false;
        SDL_AudioCVT cvt;
        if (SDL_BuildAudioCVT(&cvt, wavSpec.format, wavSpec.channels, wavSpec.freq, AUDIO_S16SYS, 2, OUT_RATE) >= 0) {
            cvt.len = wavLen;
            cvt.buf = (Uint8*)malloc(cvt.len * cvt.len_mult);
            memcpy(cvt.buf, wavBuf, wavLen);
            SDL_ConvertAudio(&cvt);
            s16* samples = (s16*)cvt.buf;
            decoded.assign(samples, samples + (cvt.len_cvt / sizeof(s16)));
            free(cvt.buf);
        }
        SDL_FreeWAV(wavBuf);
    }

    if (decoded.empty()) return false;
    SDL_LockMutex(g_player.mtx);
    g_player.pcm.swap(decoded);
    g_player.totalFrames = g_player.pcm.size() / 2;
    g_player.playPos = 0.0;
    g_player.playing = true;
    SDL_UnlockMutex(g_player.mtx);
    return true;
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
int main(int argc, char* argv[]) {
    mpg123_init();
    SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO);
    TTF_Init();

    g_player.mtx = SDL_CreateMutex();
    updateEqFilters();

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
    TTF_Font* fontBig = TTF_OpenFontRW(SDL_RWFromConstMem(font_ttf, fontLen), 1, 28);
    TTF_Font* fontMed = TTF_OpenFontRW(SDL_RWFromConstMem(font_ttf, fontLen), 1, 20);
    TTF_Font* fontSmall = TTF_OpenFontRW(SDL_RWFromConstMem(font_ttf, fontLen), 1, 16);

    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);

    std::vector<TrackInfo> tracks = scanMusicFolder();
    int trackCursor = 0, currentTrack = -1, trackScroll = 0;
    int visMode = 0;      // 0: Столбики, 1: Волна, 2: Зеркальный спектр, 3: Ретро PSP
    int presetIdx = 0;    // 0..5 пресеты EQ
    int selectedBand = 0; // 0..4 полосы EQ (60Hz .. 14kHz)
    bool eqFocus = false; // false = список треков, true = ручной эквалайзер

    const char* visNames[4] = {"Классика (Bars)", "Осциллограф (Wave)", "Зеркало (Mirror)", "Ретро PSP (Blocks)"};
    const char* bandLabels[5] = {"60Hz", "230Hz", "910Hz", "3.6k", "14k"};

    if (!tracks.empty()) {
        if (loadTrackFile(tracks[0].path)) currentTrack = 0;
    }

    auto drawText = [&](TTF_Font* f, const char* txt, int x, int y, SDL_Color col) {
        if (!f || !txt || !txt[0]) return;
        SDL_Surface* s = TTF_RenderUTF8_Blended(f, txt, col);
        if (!s) return;
        SDL_Texture* t = SDL_CreateTextureFromSurface(ren, s);
        SDL_Rect r = {x, y, s->w, s->h};
        SDL_RenderCopy(ren, t, NULL, &r);
        SDL_DestroyTexture(t);
        SDL_FreeSurface(s);
    };

    auto drawRect = [&](int x, int y, int w, int h, SDL_Color col, bool fill = true) {
        SDL_SetRenderDrawColor(ren, col.r, col.g, col.b, col.a);
        SDL_Rect r = {x, y, w, h};
        if (fill) SDL_RenderFillRect(ren, &r); else SDL_RenderDrawRect(ren, &r);
    };

    while (appletMainLoop()) {
        padUpdate(&pad);
        u64 kDown = padGetButtonsDown(&pad);
        u64 kHeld = padGetButtons(&pad);
        if (kDown & HidNpadButton_Plus) break;

        // Переключение фокуса: Список треков <-> 5-полосный эквалайзер
        if (kDown & HidNpadButton_Minus) eqFocus = !eqFocus;

        // Смена вида визуализации [Y] и пресета EQ [X]
        if (kDown & HidNpadButton_Y) visMode = (visMode + 1) % 4;
        if (kDown & HidNpadButton_X) {
            presetIdx = (presetIdx + 1) % 5;
            SDL_LockMutex(g_player.mtx);
            for (int i = 0; i < 5; i++) g_player.bandGain[i] = g_presets[presetIdx].gains[i];
            updateEqFilters();
            SDL_UnlockMutex(g_player.mtx);
        }

        // Пауза / Пуск [B]
        if (kDown & HidNpadButton_B) {
            SDL_LockMutex(g_player.mtx);
            if (g_player.totalFrames > 0) g_player.playing = !g_player.playing;
            SDL_UnlockMutex(g_player.mtx);
        }

        // Перемотка по времени [L] назад / [R] вперёд на 5 секунд
        if ((kDown & HidNpadButton_L) || (kDown & HidNpadButton_R)) {
            SDL_LockMutex(g_player.mtx);
            if (g_player.totalFrames > 0) {
                double delta = (kDown & HidNpadButton_R) ? (OUT_RATE * 5.0) : (-OUT_RATE * 5.0);
                g_player.playPos += delta;
                if (g_player.playPos < 0.0) g_player.playPos = 0.0;
                if (g_player.playPos >= (double)g_player.totalFrames) g_player.playPos = (double)(g_player.totalFrames - 1);
            }
            SDL_UnlockMutex(g_player.mtx);
        }

        // Громкость [ZL] / [ZR] и скорость [Правый стик Влево/Вправо]
        HidAnalogStickState rStick = padGetStickPos(&pad, 1);
        if ((kHeld & HidNpadButton_ZL) || (kHeld & HidNpadButton_ZR) || abs(rStick.x) > 8000) {
            SDL_LockMutex(g_player.mtx);
            if (kHeld & HidNpadButton_ZR) g_player.volume = std::min(1.5f, g_player.volume + 0.015f);
            if (kHeld & HidNpadButton_ZL) g_player.volume = std::max(0.0f, g_player.volume - 0.015f);
            if (rStick.x > 8000) g_player.speed = std::min(2.0f, g_player.speed + 0.01f);
            if (rStick.x < -8000) g_player.speed = std::max(0.5f, g_player.speed - 0.01f);
            SDL_UnlockMutex(g_player.mtx);
        }

        if (!eqFocus) {
            if (!tracks.empty()) {
                if (kDown & HidNpadButton_Down && trackCursor + 1 < (int)tracks.size()) {
                    trackCursor++;
                    if (trackCursor >= trackScroll + 8) trackScroll++;
                }
                if (kDown & HidNpadButton_Up && trackCursor > 0) {
                    trackCursor--;
                    if (trackCursor < trackScroll) trackScroll--;
                }
                if (kDown & HidNpadButton_A) {
                    if (loadTrackFile(tracks[trackCursor].path)) currentTrack = trackCursor;
                }
            }
        } else {
            if (kDown & HidNpadButton_Right) selectedBand = (selectedBand + 1) % 5;
            if (kDown & HidNpadButton_Left) selectedBand = (selectedBand + 4) % 5;
            if ((kDown & HidNpadButton_Up) || (kDown & HidNpadButton_Down)) {
                presetIdx = 5; // Custom
                SDL_LockMutex(g_player.mtx);
                float step = (kDown & HidNpadButton_Up) ? 1.5f : -1.5f;
                g_player.bandGain[selectedBand] = std::max(-12.0f, std::min(12.0f, g_player.bandGain[selectedBand] + step));
                updateEqFilters();
                SDL_UnlockMutex(g_player.mtx);
            }
        }
        SDL_Color cBg = {10, 12, 16, 255}, cCard = {20, 24, 32, 255}, cSel = {38, 46, 62, 255};
        SDL_Color cWhite = {245, 248, 255, 255}, cGray = {140, 150, 170, 255};
        SDL_Color cAccent = {0, 210, 255, 255}, cNeon = {255, 65, 110, 255};

        drawRect(0, 0, SCREEN_W, SCREEN_H, cBg);
        drawRect(0, 72, SCREEN_W, 2, cAccent);
        drawText(fontBig, "WaveSX", 40, 20, cWhite);
        drawText(fontMed, "v1.0  //  Аудиоплеер и 5-полосный DSP-эквалайзер", 175, 26, cGray);

        // Считываем состояние плеера для отрисовки
        SDL_LockMutex(g_player.mtx);
        bool isPlaying = g_player.playing;
        double curPos = g_player.playPos;
        size_t totFrames = g_player.totalFrames;
        float curVol = g_player.volume;
        float curSpd = g_player.speed;
        float spec[SPECTRUM_BARS];
        float wave[128];
        float gains[5];
        memcpy(spec, g_player.spectrum, sizeof(spec));
        memcpy(wave, g_player.waveScope, sizeof(wave));
        memcpy(gains, g_player.bandGain, sizeof(gains));
        SDL_UnlockMutex(g_player.mtx);

        // Левая панель: Список треков из sdmc:/music/
        drawRect(35, 92, 430, 545, cCard);
        drawRect(35, 92, 430, 545, !eqFocus ? cAccent : cGray, false);
        drawText(fontSmall, "ТРЕКИ (sdmc:/music/)", 52, 106, !eqFocus ? cAccent : cGray);

        if (tracks.empty()) {
            drawText(fontMed, "Папка /music/ пуста", 55, 160, cWhite);
            drawText(fontSmall, "Закиньте .mp3 или .wav в /music/", 55, 195, cGray);
        } else {
            for (int i = trackScroll, shown = 0; i < (int)tracks.size() && shown < 8; i++, shown++) {
                int y = 140 + shown * 58;
                bool sel = (!eqFocus && i == trackCursor);
                bool active = (i == currentTrack);
                drawRect(48, y, 404, 50, sel ? cSel : cBg);
                if (sel || active) drawRect(48, y, 404, 50, active ? cNeon : cAccent, false);
                std::string title = tracks[i].name;
                if (title.size() > 30) title = title.substr(0, 30) + "...";
                drawText(fontSmall, title.c_str(), 62, y + 16, active ? cNeon : cWhite);
            }
        }

        // Правая верхняя панель: Живой визуализатор (4 режима)
        int vx = 490, vy = 92, vw = 755, vh = 265;
        drawRect(vx, vy, vw, vh, cCard);
        drawRect(vx, vy, vw, vh, cGray, false);
        char visTitle[96];
        snprintf(visTitle, sizeof(visTitle), "ВИЗУАЛИЗАТОР [Y]: %s", visNames[visMode]);
        drawText(fontSmall, visTitle, vx + 18, vy + 12, cAccent);

        if (visMode == 0) { // Классические столбики
            int barW = (vw - 60) / SPECTRUM_BARS;
            for (int b = 0; b < SPECTRUM_BARS; b++) {
                int h = (int)(spec[b] * 195.0f);
                SDL_Color col = (b < 8) ? cNeon : cAccent;
                drawRect(vx + 30 + b * barW, vy + vh - 20 - h, barW - 4, h, col);
            }
        } else if (visMode == 1) { // Осциллограф (волна)
            SDL_SetRenderDrawColor(ren, cAccent.r, cAccent.g, cAccent.b, 255);
            int midY = vy + vh / 2 + 10;
            for (int i = 0; i < 127; i++) {
                int x1 = vx + 25 + (i * (vw - 50)) / 127;
                int y1 = midY - (int)(wave[i] * 95.0f);
                int x2 = vx + 25 + ((i + 1) * (vw - 50)) / 127;
                int y2 = midY - (int)(wave[i + 1] * 95.0f);
                SDL_RenderDrawLine(ren, x1, y1, x2, y2);
            }
        } else if (visMode == 2) { // Зеркальный спектр
            int barW = (vw - 60) / SPECTRUM_BARS;
            int midY = vy + vh / 2 + 10;
            for (int b = 0; b < SPECTRUM_BARS; b++) {
                int h = (int)(spec[b] * 95.0f);
                drawRect(vx + 30 + b * barW, midY - h, barW - 4, h * 2, (b % 2 == 0) ? cAccent : cNeon);
            }
        } else { // Ретро PSP блоки
            int barW = (vw - 60) / SPECTRUM_BARS;
            for (int b = 0; b < SPECTRUM_BARS; b++) {
                int blocks = (int)(spec[b] * 14.0f);
                for (int k = 0; k < blocks; k++) {
                    SDL_Color col = (k > 10) ? cNeon : cAccent;
                    drawRect(vx + 30 + b * barW, vy + vh - 22 - k * 14, barW - 5, 10, col);
                }
            }
        }

        // Правая средняя панель: Таймлайн, Громкость и Скорость
        int px = 490, py = 370, pw = 755, ph = 95;
        drawRect(px, py, pw, ph, cCard);
        drawRect(px, py, pw, ph, cGray, false);

        int curSec = (int)(curPos / OUT_RATE);
        int totSec = (int)(totFrames / OUT_RATE);
        char infoBuf[160];
        snprintf(infoBuf, sizeof(infoBuf), "%s  |  %02d:%02d / %02d:%02d  |  Громкость: %d%%  |  Скорость: %.2fx",
            isPlaying ? "ИГРАЕТ" : "ПАУЗА", curSec / 60, curSec % 60, totSec / 60, totSec % 60,
            (int)(curVol * 100.0f), curSpd);
        drawText(fontSmall, infoBuf, px + 18, py + 14, cWhite);

        drawRect(px + 18, py + 52, pw - 36, 16, cBg);
        if (totFrames > 0) {
            int fillW = (int)(((double)(pw - 36) * curPos) / (double)totFrames);
            drawRect(px + 18, py + 52, fillW, 16, cNeon);
        }

        // Правая нижняя панель: 5-полосный эквалайзер
        int ex = 490, ey = 478, ew = 755, eh = 159;
        drawRect(ex, ey, ew, eh, cCard);
        drawRect(ex, ey, ew, eh, eqFocus ? cAccent : cGray, false);
        char eqTitle[96];
        snprintf(eqTitle, sizeof(eqTitle), "ЭКВАЛАЙЗЕР (Пресет [X]: %s) — [-] Настройка полос", g_presets[presetIdx].name);
        drawText(fontSmall, eqTitle, ex + 18, ey + 10, eqFocus ? cAccent : cGray);

        for (int b = 0; b < 5; b++) {
            int bx = ex + 65 + b * 140;
            int by = ey + 42;
            bool bSel = (eqFocus && selectedBand == b);
            drawRect(bx + 18, by, 10, 82, cBg);
            int knobY = by + 41 - (int)((gains[b] / 12.0f) * 36.0f);
            drawRect(bx + 8, knobY - 6, 30, 12, bSel ? cNeon : cAccent);
            drawText(fontSmall, bandLabels[b], bx + 4, ey + 130, bSel ? cWhite : cGray);
        }

        // Нижняя панель подсказок
        drawRect(0, 654, SCREEN_W, 2, cGray);
        drawText(fontSmall, "[A] Трек  [B] Пауза  [L/R] Перемотка 5с  [ZL/ZR] Громкость  [R-Stick] Скорость  [X] Пресет  [Y] Вид  [-] Полосы  [+] Выход", 35, 676, cWhite);
        SDL_RenderPresent(ren);
    }

    SDL_CloseAudioDevice(audioDev);
    SDL_DestroyMutex(g_player.mtx);
    TTF_CloseFont(fontBig); TTF_CloseFont(fontMed); TTF_CloseFont(fontSmall); TTF_Quit();
    SDL_DestroyRenderer(ren); SDL_DestroyWindow(win); SDL_Quit();
    mpg123_exit();
    return 0;
}
