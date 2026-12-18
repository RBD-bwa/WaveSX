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
