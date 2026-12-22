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
#include <cctype>
#include <mpg123.h>
#include <SDL2/SDL.h>
#include <SDL2/SDL_ttf.h>
#include <switch.h>
#include "font_ttf.h"

#define SCREEN_W 1280
#define SCREEN_H 720
#define OUT_RATE 48000
#define SPECTRUM_BARS 32
#define FFT_SIZE 2048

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
    float b0 = 1.0f, b1 = 0.0f, b2 = 0.0f, a1 = 0.0f, a2 = 0.0f;
    float x1[2] = {0.0f}, x2[2] = {0.0f}, y1[2] = {0.0f}, y2[2] = {0.0f};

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
    float bandGain[5] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    Biquad filters[5];
    float spectrum[SPECTRUM_BARS] = {0.0f};
    float waveScope[128] = {0.0f};
    float waveLeft[128] = {0.0f};
    float waveRight[128] = {0.0f};
    float fftInput[FFT_SIZE] = {0.0f};
    float fftReal[FFT_SIZE] = {0.0f};
    float fftImag[FFT_SIZE] = {0.0f};
    int fftWritePos = 0;
    int fftSamplesSinceUpdate = 0;
    std::vector<s16> tempBuf;
};

static StreamPlayer g_player;
static float g_fftWindow[FFT_SIZE];

static void initSpectrumAnalyzer(void) {
    for (int i = 0; i < FFT_SIZE; ++i) {
        g_fftWindow[i] = 0.5f - 0.5f * cosf((2.0f * (float)M_PI * i) / (FFT_SIZE - 1));
    }
}

// Called with g_player.mtx held. This is a real 2048-point FFT over the
// post-EQ PCM signal, split into logarithmic frequency bands.
static void updateSpectrumFromFFTLocked(void) {
    for (int i = 0; i < FFT_SIZE; ++i) {
        int src = (g_player.fftWritePos + i) % FFT_SIZE;
        g_player.fftReal[i] = g_player.fftInput[src] * g_fftWindow[i];
        g_player.fftImag[i] = 0.0f;
    }

    // Bit-reversal permutation.
    int j = 0;
    for (int i = 1; i < FFT_SIZE; ++i) {
        int bit = FFT_SIZE >> 1;
        while (j & bit) {
            j ^= bit;
            bit >>= 1;
        }
        j ^= bit;
        if (i < j) {
            std::swap(g_player.fftReal[i], g_player.fftReal[j]);
            std::swap(g_player.fftImag[i], g_player.fftImag[j]);
        }
    }

    // Iterative radix-2 Cooley-Tukey FFT.
    for (int len = 2; len <= FFT_SIZE; len <<= 1) {
        const float angle = -2.0f * (float)M_PI / (float)len;
        const float wLenR = cosf(angle);
        const float wLenI = sinf(angle);
        for (int base = 0; base < FFT_SIZE; base += len) {
            float wR = 1.0f;
            float wI = 0.0f;
            const int half = len >> 1;
            for (int k = 0; k < half; ++k) {
                const int even = base + k;
                const int odd = even + half;
                const float vR = g_player.fftReal[odd] * wR - g_player.fftImag[odd] * wI;
                const float vI = g_player.fftReal[odd] * wI + g_player.fftImag[odd] * wR;
                const float uR = g_player.fftReal[even];
                const float uI = g_player.fftImag[even];
                g_player.fftReal[even] = uR + vR;
                g_player.fftImag[even] = uI + vI;
                g_player.fftReal[odd] = uR - vR;
                g_player.fftImag[odd] = uI - vI;
                const float nextWR = wR * wLenR - wI * wLenI;
                wI = wR * wLenI + wI * wLenR;
                wR = nextWR;
            }
        }
    }

    const float minFreq = 35.0f;
    const float maxFreq = 17000.0f;
    const float logRange = logf(maxFreq / minFreq);
    for (int band = 0; band < SPECTRUM_BARS; ++band) {
        const float lo = minFreq * expf(logRange * ((float)band / SPECTRUM_BARS));
        const float hi = minFreq * expf(logRange * ((float)(band + 1) / SPECTRUM_BARS));
        int firstBin = std::max(1, (int)floorf(lo * FFT_SIZE / OUT_RATE));
        int lastBin = std::min(FFT_SIZE / 2, (int)ceilf(hi * FFT_SIZE / OUT_RATE));
        if (lastBin < firstBin) lastBin = firstBin;

        float amplitude = 0.0f;
        for (int bin = firstBin; bin <= lastBin; ++bin) {
            const float re = g_player.fftReal[bin];
            const float im = g_player.fftImag[bin];
            const float magnitude = sqrtf(re * re + im * im) * (4.0f / FFT_SIZE);
            amplitude = std::max(amplitude, magnitude);
        }
        const float db = 20.0f * log10f(std::max(0.000001f, amplitude));
        float target = (db + 60.0f) / 48.0f;
        target = std::max(0.0f, std::min(1.0f, target));
        target = powf(target, 0.82f);

        const float current = g_player.spectrum[band];
        const float response = (target > current) ? 0.72f : 0.24f;
        g_player.spectrum[band] = current + (target - current) * response;
    }
}

static float limitOutputSample(float sample) {
    const float magnitude = fabsf(sample);
    const float threshold = 0.88f;
    if (magnitude <= threshold) return sample;
    const float compressed = threshold + 0.115f * (1.0f - expf(-(magnitude - threshold) / 0.115f));
    const float limited = std::min(0.995f, compressed);
    return (sample < 0.0f) ? -limited : limited;
}

static void updateEqFilters(void) {
    const float freqs[5] = {60.0f, 230.0f, 910.0f, 3600.0f, 14000.0f};
    for (int i = 0; i < 5; i++) {
        g_player.filters[i].setPeaking(freqs[i], g_player.bandGain[i]);
    }
}

static void closeStreamLocked(void) {
    if (g_player.mh) {
        mpg123_close(g_player.mh);
        mpg123_delete(g_player.mh);
        g_player.mh = NULL;
    }
    g_player.wavPcm.clear();
    g_player.isWav = false;
    g_player.wavFrames = 0;
    g_player.totalFrames = 0;
    g_player.curFrame = 0;
    g_player.playing = false;
    g_player.trackEnded = false;
    g_player.fftWritePos = 0;
    g_player.fftSamplesSinceUpdate = 0;
    memset(g_player.spectrum, 0, sizeof(g_player.spectrum));
    memset(g_player.waveScope, 0, sizeof(g_player.waveScope));
    memset(g_player.waveLeft, 0, sizeof(g_player.waveLeft));
    memset(g_player.waveRight, 0, sizeof(g_player.waveRight));
}

static void audioCallback(void* userdata, Uint8* stream, int len) {
    (void)userdata;
    memset(stream, 0, (size_t)len);
    s16* out = (s16*)stream;
    int outFrames = len / (2 * (int)sizeof(s16));

    SDL_LockMutex(g_player.mtx);
    if (!g_player.playing || (!g_player.mh && !g_player.isWav)) {
        g_player.fftSamplesSinceUpdate = 0;
        for (int b = 0; b < SPECTRUM_BARS; b++) g_player.spectrum[b] *= 0.78f;
        for (int w = 0; w < 128; w++) {
            g_player.waveScope[w] *= 0.85f;
            g_player.waveLeft[w] *= 0.85f;
            g_player.waveRight[w] *= 0.85f;
        }
        SDL_UnlockMutex(g_player.mtx);
        return;
    }

    int neededInFrames = (int)(outFrames * g_player.speed) + 4;
    if ((int)g_player.tempBuf.size() < neededInFrames * 2) {
        g_player.tempBuf.resize((size_t)neededInFrames * 2);
    }

    int gotFrames = 0;
    if (g_player.isWav) {
        int avail = (int)(g_player.wavFrames - g_player.curFrame);
        gotFrames = std::min(neededInFrames, std::max(0, avail));
        if (gotFrames > 0) {
            memcpy(g_player.tempBuf.data(), &g_player.wavPcm[g_player.curFrame * 2], (size_t)gotFrames * 2 * sizeof(s16));
            g_player.curFrame += (size_t)gotFrames;
        }
        if (g_player.curFrame >= g_player.wavFrames) g_player.trackEnded = true;
    } else if (g_player.mh) {
        size_t bytesToRead = (size_t)neededInFrames * 2 * sizeof(s16);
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
            if (done == 0) break;
        }
        gotFrames = (int)(totalRead / (2 * sizeof(s16)));
        off_t pos = mpg123_tell(g_player.mh);
        if (pos >= 0) g_player.curFrame = (size_t)pos;
    }

    bool fftReady = false;
    float recentLeft[1024];
    float recentRight[1024];
    const int recentCount = std::min(1024, outFrames);
    const int recentStart = std::max(0, outFrames - recentCount);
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
            // Analyze the actual post-EQ signal before master gain. This keeps
            // frequency response tied to the music, not to an animated formula.
            const float analysisMono = 0.5f * (l + r);
            g_player.fftInput[g_player.fftWritePos] = analysisMono;
            g_player.fftWritePos = (g_player.fftWritePos + 1) % FFT_SIZE;
            ++g_player.fftSamplesSinceUpdate;
            if (g_player.fftSamplesSinceUpdate >= FFT_SIZE) {
                g_player.fftSamplesSinceUpdate = 0;
                fftReady = true;
            }

            // Slightly stronger clean gain than the previous build. A soft
            // limiter only touches peaks, avoiding the constant tanh saturation.
            const float outputGain = g_player.volume * 2.35f;
            l = limitOutputSample(l * outputGain);
            r = limitOutputSample(r * outputGain);
            out[i * 2] = (s16)(l * 32767.0f);
            out[i * 2 + 1] = (s16)(r * 32767.0f);

            if (i >= recentStart) {
                const int recentIndex = i - recentStart;
                if (recentIndex < 1024) {
                    recentLeft[recentIndex] = l;
                    recentRight[recentIndex] = r;
                }
            }
            srcPos += step;
        }

        // Reduce the newest 1024 output samples into 128 points. This preserves
        // a real short waveform window instead of aliasing the whole callback.
        for (int point = 0; point < 128; ++point) {
            int begin = (point * recentCount) / 128;
            int end = ((point + 1) * recentCount) / 128;
            end = std::max(begin + 1, end);
            end = std::min(recentCount, end);
            float sumL = 0.0f, sumR = 0.0f;
            int n = 0;
            for (int j = begin; j < end; ++j) {
                sumL += recentLeft[j];
                sumR += recentRight[j];
                ++n;
            }
            const float avgL = (n > 0) ? sumL / n : 0.0f;
            const float avgR = (n > 0) ? sumR / n : 0.0f;
            g_player.waveLeft[point] = avgL;
            g_player.waveRight[point] = avgR;
            g_player.waveScope[point] = 0.5f * (avgL + avgR);
        }
    }

    if (fftReady) updateSpectrumFromFFTLocked();

    if (g_player.trackEnded && gotFrames == 0) g_player.playing = false;
    SDL_UnlockMutex(g_player.mtx);
}

static bool openTrackStream(const std::string& path) {
    size_t dot = path.find_last_of('.');
    if (dot == std::string::npos) return false;
    std::string ext = path.substr(dot + 1);
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return (char)tolower(c); });

    SDL_LockMutex(g_player.mtx);
    closeStreamLocked();

    if (ext == "mp3") {
        int err = 0;
        mpg123_handle* mh = mpg123_new(NULL, &err);
        if (!mh) {
            SDL_UnlockMutex(g_player.mtx);
            return false;
        }
        mpg123_param(mh, MPG123_FORCE_RATE, OUT_RATE, 0);
        mpg123_param(mh, MPG123_ADD_FLAGS, MPG123_FORCE_STEREO, 0);
        if (mpg123_open(mh, path.c_str()) != MPG123_OK) {
            mpg123_delete(mh);
            SDL_UnlockMutex(g_player.mtx);
            return false;
        }
        long rate = 0;
        int channels = 0, enc = 0;
        mpg123_getformat(mh, &rate, &channels, &enc);
        off_t len = mpg123_length(mh);
        g_player.mh = mh;
        g_player.isWav = false;
        g_player.totalFrames = (len > 0) ? (size_t)len : 0;
        g_player.curFrame = 0;
        g_player.trackEnded = false;
        g_player.playing = true;
        SDL_UnlockMutex(g_player.mtx);
        return true;
    }

    if (ext == "wav") {
        SDL_AudioSpec wavSpec;
        Uint8* wavBuf = NULL;
        Uint32 wavLen = 0;
        if (!SDL_LoadWAV(path.c_str(), &wavSpec, &wavBuf, &wavLen)) {
            SDL_UnlockMutex(g_player.mtx);
            return false;
        }
        SDL_AudioCVT cvt;
        int cvtResult = SDL_BuildAudioCVT(&cvt, wavSpec.format, wavSpec.channels, wavSpec.freq, AUDIO_S16SYS, 2, OUT_RATE);
        if (cvtResult >= 0) {
            cvt.len = (int)wavLen;
            cvt.buf = (Uint8*)malloc((size_t)cvt.len * (size_t)cvt.len_mult);
            if (!cvt.buf) {
                SDL_FreeWAV(wavBuf);
                SDL_UnlockMutex(g_player.mtx);
                return false;
            }
            memcpy(cvt.buf, wavBuf, wavLen);
            SDL_ConvertAudio(&cvt);
            s16* samples = (s16*)cvt.buf;
            g_player.wavPcm.assign(samples, samples + (cvt.len_cvt / (int)sizeof(s16)));
            free(cvt.buf);
            g_player.isWav = true;
            g_player.wavFrames = g_player.wavPcm.size() / 2;
            g_player.totalFrames = g_player.wavFrames;
            g_player.curFrame = 0;
            g_player.trackEnded = false;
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

static std::vector<TrackInfo> scanMusicFolder(void) {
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
        std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return (char)tolower(c); });
        if (ext == "mp3" || ext == "wav") {
            list.push_back({name, std::string("sdmc:/music/") + name});
        }
    }
    closedir(dir);
    std::sort(list.begin(), list.end(), [](const TrackInfo& a, const TrackInfo& b) { return a.name < b.name; });
    return list;
}

static void saveState(const std::string& trackPath, int themeIdx, int visMode, int presetIdx, int langIdx) {
    mkdir("sdmc:/config", 0777);
    mkdir("sdmc:/config/WaveSX", 0777);
    FILE* f = fopen("sdmc:/config/WaveSX/state.ini", "w");
    if (!f) return;

    SDL_LockMutex(g_player.mtx);
    fprintf(f, "vol=%.2f\nspd=%.2f\nmode=%d\ntheme=%d\nvis=%d\npreset=%d\nlang=%d\neq=%.1f,%.1f,%.1f,%.1f,%.1f\npath=%s\n",
        g_player.volume, g_player.speed, g_player.playMode, themeIdx, visMode, presetIdx, langIdx,
        g_player.bandGain[0], g_player.bandGain[1], g_player.bandGain[2], g_player.bandGain[3], g_player.bandGain[4],
        trackPath.c_str());
    SDL_UnlockMutex(g_player.mtx);
    fclose(f);
}

static void loadStateOnStart(int& themeIdx, int& visMode, int& presetIdx, int& langIdx, std::string& lastPath) {
    FILE* f = fopen("sdmc:/config/WaveSX/state.ini", "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        int iv = 0;
        float fv = 0.0f, eq[5] = {0.0f};
        if (sscanf(line, "vol=%f", &fv) == 1) g_player.volume = std::max(0.1f, std::min(2.5f, fv));
        else if (sscanf(line, "spd=%f", &fv) == 1) g_player.speed = std::max(0.5f, std::min(2.0f, fv));
        else if (sscanf(line, "mode=%d", &iv) == 1) g_player.playMode = ((iv % 3) + 3) % 3;
        else if (sscanf(line, "theme=%d", &iv) == 1) themeIdx = ((iv % 6) + 6) % 6;
        else if (sscanf(line, "vis=%d", &iv) == 1) visMode = ((iv % 6) + 6) % 6;
        else if (sscanf(line, "preset=%d", &iv) == 1) presetIdx = ((iv % 6) + 6) % 6;
        else if (sscanf(line, "lang=%d", &iv) == 1) langIdx = ((iv % 2) + 2) % 2;
        else if (sscanf(line, "eq=%f,%f,%f,%f,%f", &eq[0], &eq[1], &eq[2], &eq[3], &eq[4]) == 5) {
            for (int i = 0; i < 5; i++) g_player.bandGain[i] = std::max(-12.0f, std::min(12.0f, eq[i]));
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

// The first theme is the new P747 identity. The other five themes remain available.
static const Theme g_themes[6] = {
    {"Analog Studio", {12, 16, 19, 255}, {20, 27, 31, 255}, {31, 40, 45, 255}, {124, 167, 181, 255}, {195, 60, 52, 255}, {238, 239, 232, 255}, {133, 148, 151, 255}},
    {"Walkman Orange",   {14, 12, 10, 255}, {24, 20, 17, 255}, {38, 31, 26, 255}, {255, 135, 20, 255}, {255, 200, 60, 255}, {252, 246, 240, 255}, {165, 145, 130, 255}},
    {"Emerald Matrix",   {8, 16, 12, 255},  {14, 28, 21, 255}, {22, 44, 33, 255}, {30, 240, 130, 255}, {160, 255, 80, 255}, {240, 255, 245, 255}, {120, 165, 140, 255}},
    {"Crimson OLED",     {8, 8, 10, 255},   {20, 18, 22, 255}, {36, 28, 34, 255}, {255, 45, 85, 255}, {255, 150, 170, 255}, {255, 250, 252, 255}, {160, 140, 148, 255}},
    {"Royal Violet",     {15, 11, 24, 255}, {25, 19, 38, 255}, {40, 31, 60, 255}, {185, 95, 255, 255}, {255, 205, 75, 255}, {248, 244, 255, 255}, {150, 138, 175, 255}},
    {"Monochrome B&W",   {0, 0, 0, 255},    {16, 16, 16, 255}, {34, 34, 34, 255}, {255, 255, 255, 255}, {185, 185, 185, 255}, {255, 255, 255, 255}, {135, 135, 135, 255}}
};

int main(int argc, char* argv[]) {
    (void)argc;
    (void)argv;
    mkdir("sdmc:/config", 0777);
    mkdir("sdmc:/config/WaveSX", 0777);
    mkdir("sdmc:/music", 0777);

    srand((unsigned int)time(NULL));
    if (mpg123_init() != MPG123_OK) return 1;
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO) != 0) {
        mpg123_exit();
        return 1;
    }
    if (TTF_Init() != 0) {
        SDL_Quit();
        mpg123_exit();
        return 1;
    }

    g_player.mtx = SDL_CreateMutex();
    if (!g_player.mtx) {
        TTF_Quit(); SDL_Quit(); mpg123_exit();
        return 1;
    }
    updateEqFilters();
    initSpectrumAnalyzer();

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

    SDL_Window* win = SDL_CreateWindow("WaveSX", 0, 0, SCREEN_W, SCREEN_H, 0);
    SDL_Renderer* ren = win ? SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC) : NULL;
    if (!audioDev || !win || !ren) {
        if (audioDev) SDL_CloseAudioDevice(audioDev);
        if (ren) SDL_DestroyRenderer(ren);
        if (win) SDL_DestroyWindow(win);
        SDL_DestroyMutex(g_player.mtx);
        TTF_Quit(); SDL_Quit(); mpg123_exit();
        return 1;
    }
    SDL_PauseAudioDevice(audioDev, 0);

    int fontLen = (int)(font_ttf_end - font_ttf);
    TTF_Font* fontHero = TTF_OpenFontRW(SDL_RWFromConstMem(font_ttf, fontLen), 1, 25);
    TTF_Font* fontMed  = TTF_OpenFontRW(SDL_RWFromConstMem(font_ttf, fontLen), 1, 18);
    TTF_Font* fontTiny = TTF_OpenFontRW(SDL_RWFromConstMem(font_ttf, fontLen), 1, 14);
    if (fontHero) TTF_SetFontStyle(fontHero, TTF_STYLE_BOLD);
    if (fontMed)  TTF_SetFontStyle(fontMed, TTF_STYLE_NORMAL);
    if (fontTiny) TTF_SetFontStyle(fontTiny, TTF_STYLE_NORMAL);
    if (!fontHero || !fontMed || !fontTiny) {
        SDL_CloseAudioDevice(audioDev);
        if (fontHero) TTF_CloseFont(fontHero);
        if (fontMed) TTF_CloseFont(fontMed);
        if (fontTiny) TTF_CloseFont(fontTiny);
        SDL_DestroyRenderer(ren); SDL_DestroyWindow(win);
        SDL_DestroyMutex(g_player.mtx);
        TTF_Quit(); SDL_Quit(); mpg123_exit();
        return 1;
    }

    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);

    std::vector<TrackInfo> tracks = scanMusicFolder();
    int trackCursor = 0, currentTrack = -1, trackScroll = 0;
    int activeTab = 0;
    int selectedBand = 0;
    int fxCursor = 0;
    bool zenMode = false;
    std::string marqueeTrackTitle;
    Uint32 marqueeTrackStart = SDL_GetTicks();

    const char* visNamesEn[6] = {"Spectrum Bars", "Oscilloscope", "Mirror Wave", "Retro Blocks", "Neon Ring", "Stereo Ribbon"};
    const char* visNamesRu[6] = {"Столбики", "Осциллограф", "Зеркало", "Ретро-блоки", "Неоновое кольцо", "Стереолента"};
    const char* themeNamesRu[6] = {"Аналоговая студия", "Оранжевый Walkman", "Изумрудная матрица", "Красный OLED", "Королевский фиолетовый", "Чёрно-белая"};
    const char* presetNamesRu[6] = {"Ровный", "Усиление баса", "Электроника", "Вокал", "Рок", "Ручной"};
    const char* modeNamesEn[3] = {"Next Track", "Loop Track", "Shuffle"};
    const char* modeNamesRu[3] = {"По очереди", "Повтор трека", "Случайно"};
    const char* bandNames[5] = {"60 Hz", "230 Hz", "910 Hz", "3.6 kHz", "14 kHz"};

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
            saveState(tracks[currentTrack].path, themeIdx, visMode, presetIdx, langIdx);
        }
    };

    // Text textures are cached instead of being rasterized and recreated every frame.
    // This removes a large amount of avoidable CPU work and allocation churn on Switch.
    struct CachedText {
        TTF_Font* font;
        std::string text;
        SDL_Color color;
        SDL_Texture* texture;
        int width;
        int height;
        unsigned int lastUsedFrame;
    };
    std::vector<CachedText> textCache;
    unsigned int renderFrameCounter = 0;

    auto sameColor = [](SDL_Color a, SDL_Color b) {
        return a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a;
    };

    auto drawText = [&](TTF_Font* f, const char* txt, int x, int y, SDL_Color col, bool center = false) {
        if (!f || !txt || !txt[0]) return;

        for (CachedText& entry : textCache) {
            if (entry.font == f && entry.text == txt && sameColor(entry.color, col)) {
                entry.lastUsedFrame = renderFrameCounter;
                SDL_Rect dst = {center ? (x - entry.width / 2) : x, y, entry.width, entry.height};
                SDL_RenderCopy(ren, entry.texture, NULL, &dst);
                return;
            }
        }

        SDL_Surface* surface = TTF_RenderUTF8_Blended(f, txt, col);
        if (!surface) return;
        SDL_Texture* texture = SDL_CreateTextureFromSurface(ren, surface);
        const int textW = surface->w;
        const int textH = surface->h;
        SDL_FreeSurface(surface);
        if (!texture) return;

        SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);

        // Keep memory bounded when the playlist contains many different track names.
        const size_t maxCachedTexts = 192;
        if (textCache.size() >= maxCachedTexts) {
            auto oldest = std::min_element(textCache.begin(), textCache.end(),
                [](const CachedText& a, const CachedText& b) {
                    return a.lastUsedFrame < b.lastUsedFrame;
                });
            if (oldest != textCache.end()) {
                SDL_DestroyTexture(oldest->texture);
                textCache.erase(oldest);
            }
        }

        textCache.push_back({f, txt, col, texture, textW, textH, renderFrameCounter});
        SDL_Rect dst = {center ? (x - textW / 2) : x, y, textW, textH};
        SDL_RenderCopy(ren, texture, NULL, &dst);
    };

    auto fitText = [&](TTF_Font* f, std::string txt, int maxWidth) -> std::string {
        if (!f || maxWidth <= 0) return std::string();
        int w = 0, h = 0;
        if (TTF_SizeUTF8(f, txt.c_str(), &w, &h) == 0 && w <= maxWidth) return txt;

        const std::string ellipsis = "...";
        while (!txt.empty()) {
            size_t cut = txt.size() - 1;
            while (cut > 0 && (((unsigned char)txt[cut] & 0xC0) == 0x80)) cut--;
            txt.erase(cut);
            std::string candidate = txt + ellipsis;
            if (TTF_SizeUTF8(f, candidate.c_str(), &w, &h) == 0 && w <= maxWidth) return candidate;
        }
        if (TTF_SizeUTF8(f, ellipsis.c_str(), &w, &h) == 0 && w <= maxWidth) return ellipsis;
        return std::string();
    };

    auto drawTextFit = [&](TTF_Font* f, std::string txt, int x, int y, int maxWidth, SDL_Color col) {
        std::string fitted = fitText(f, txt, maxWidth);
        if (!fitted.empty()) drawText(f, fitted.c_str(), x, y, col);
    };

    auto drawTextFitRight = [&](TTF_Font* f, std::string txt, int rightX, int y, int maxWidth, SDL_Color col) {
        std::string fitted = fitText(f, txt, maxWidth);
        if (fitted.empty()) return;
        int w = 0, h = 0;
        if (TTF_SizeUTF8(f, fitted.c_str(), &w, &h) != 0) return;
        drawText(f, fitted.c_str(), rightX - w, y, col);
    };

    auto drawTextFitCentered = [&](TTF_Font* f, std::string txt, int centerX, int y, int maxWidth, SDL_Color col) {
        std::string fitted = fitText(f, txt, maxWidth);
        if (!fitted.empty()) drawText(f, fitted.c_str(), centerX, y, col, true);
    };

    auto drawTextMarquee = [&](TTF_Font* f, const std::string& txt, int x, int y, int maxWidth, SDL_Color col, Uint32 trackStart) {
        if (!f || txt.empty() || maxWidth <= 0) return;
        int textW = 0, textH = 0;
        if (TTF_SizeUTF8(f, txt.c_str(), &textW, &textH) != 0) return;
        if (textW <= maxWidth) {
            drawText(f, txt.c_str(), x, y, col);
            return;
        }

        SDL_Rect clip = {x, y, maxWidth, textH + 2};
        SDL_RenderSetClipRect(ren, &clip);
        const Uint32 elapsed = SDL_GetTicks() - trackStart;
        const Uint32 pauseMs = 900;
        const int gap = 54;
        int offset = 0;
        if (elapsed > pauseMs) {
            const Uint32 travel = (elapsed - pauseMs) / 30; // about 33 px per second
            offset = (int)(travel % (Uint32)(textW + gap));
        }
        drawText(f, txt.c_str(), x - offset, y, col);
        drawText(f, txt.c_str(), x - offset + textW + gap, y, col);
        SDL_RenderSetClipRect(ren, NULL);
    };

    auto drawRect = [&](int x, int y, int w, int h, SDL_Color col, bool fill = true) {
        SDL_SetRenderDrawColor(ren, col.r, col.g, col.b, col.a);
        SDL_Rect r = {x, y, w, h};
        if (fill) SDL_RenderFillRect(ren, &r); else SDL_RenderDrawRect(ren, &r);
    };

    auto drawLine = [&](int x1, int y1, int x2, int y2, SDL_Color col) {
        SDL_SetRenderDrawColor(ren, col.r, col.g, col.b, col.a);
        SDL_RenderDrawLine(ren, x1, y1, x2, y2);
    };

    auto lerpCol = [](SDL_Color a, SDL_Color b, float t) -> SDL_Color {
        t = std::max(0.0f, std::min(1.0f, t));
        return {
            (Uint8)(a.r + (b.r - a.r) * t),
            (Uint8)(a.g + (b.g - a.g) * t),
            (Uint8)(a.b + (b.b - a.b) * t),
            255
        };
    };

    Uint32 previousFrameTicks = SDL_GetTicks();
    float smoothedSpectrum[SPECTRUM_BARS] = {0.0f};
    float smoothedWave[128] = {0.0f};
    float smoothedWaveL[128] = {0.0f};
    float smoothedWaveR[128] = {0.0f};

    while (appletMainLoop()) {
        ++renderFrameCounter;
        const Uint32 frameTicks = SDL_GetTicks();
        float frameDt = (float)(frameTicks - previousFrameTicks) * 0.001f;
        previousFrameTicks = frameTicks;
        // Clamp unusually long frames so the visual smoothing does not jump after stalls.
        frameDt = std::max(0.001f, std::min(0.050f, frameDt));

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
        if (kDown & HidNpadButton_Y) visMode = (visMode + 1) % 6;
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
                long maxFrame = (long)g_player.wavFrames - 1;
                g_player.curFrame = (size_t)std::max(0L, std::min(maxFrame, np));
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
                if ((kDown & HidNpadButton_Down) && trackCursor + 1 < (int)tracks.size()) {
                    trackCursor++;
                    if (trackCursor >= trackScroll + 5) trackScroll++;
                }
                if ((kDown & HidNpadButton_Up) && trackCursor > 0) {
                    trackCursor--;
                    if (trackCursor < trackScroll) trackScroll--;
                }
                if (kDown & HidNpadButton_A) playTrackAt(trackCursor);
            } else if (activeTab == 1) {
                if (kDown & HidNpadButton_Right) selectedBand = (selectedBand + 1) % 5;
                if (kDown & HidNpadButton_Left) selectedBand = (selectedBand + 4) % 5;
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
                if (kDown & HidNpadButton_Down) fxCursor = (fxCursor + 1) % 5;
                if (kDown & HidNpadButton_Up)   fxCursor = (fxCursor + 4) % 5;
                if ((kDown & HidNpadButton_A) || (kDown & HidNpadButton_Right) || (kDown & HidNpadButton_Left)) {
                    int dir = (kDown & HidNpadButton_Left) ? -1 : 1;
                    SDL_LockMutex(g_player.mtx);
                    if (fxCursor == 0) g_player.playMode = (g_player.playMode + 3 + dir) % 3;
                    else if (fxCursor == 1) g_player.speed = std::max(0.5f, std::min(2.0f, g_player.speed + dir * 0.05f));
                    else if (fxCursor == 2) g_player.volume = std::max(0.1f, std::min(2.5f, g_player.volume + dir * 0.10f));
                    else if (fxCursor == 3) themeIdx = (themeIdx + 6 + dir) % 6;
                    else if (fxCursor == 4) langIdx = 1 - langIdx;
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
        float spec[SPECTRUM_BARS], wave[128], waveL[128], waveR[128], gains[5];
        memcpy(spec, g_player.spectrum, sizeof(spec));
        memcpy(wave, g_player.waveScope, sizeof(wave));
        memcpy(waveL, g_player.waveLeft, sizeof(waveL));
        memcpy(waveR, g_player.waveRight, sizeof(waveR));
        memcpy(gains, g_player.bandGain, sizeof(gains));
        SDL_UnlockMutex(g_player.mtx);

        // Smooth audio-analysis updates at the display frame rate.
        // Audio callbacks update in blocks; this interpolation hides visible stepping.
        const float spectrumAttackAlpha = 1.0f - expf(-frameDt * 40.0f);
        const float spectrumReleaseAlpha = 1.0f - expf(-frameDt * 16.0f);
        const float waveAlpha = 1.0f - expf(-frameDt * 42.0f);
        for (int i = 0; i < SPECTRUM_BARS; ++i) {
            const float alpha = (spec[i] > smoothedSpectrum[i]) ? spectrumAttackAlpha : spectrumReleaseAlpha;
            smoothedSpectrum[i] += (spec[i] - smoothedSpectrum[i]) * alpha;
            spec[i] = smoothedSpectrum[i];
        }
        for (int i = 0; i < 128; ++i) {
            smoothedWave[i] += (wave[i] - smoothedWave[i]) * waveAlpha;
            smoothedWaveL[i] += (waveL[i] - smoothedWaveL[i]) * waveAlpha;
            smoothedWaveR[i] += (waveR[i] - smoothedWaveR[i]) * waveAlpha;
            wave[i] = smoothedWave[i];
            waveL[i] = smoothedWaveL[i];
            waveR[i] = smoothedWaveR[i];
        }

        auto getBarColor = [&](int b, int totalBars, int levelPct) -> SDL_Color {
            static const SDL_Color palettes[6][3] = {
                {{74, 105, 117, 255}, {195, 60, 52, 255}, {226, 214, 14, 255}},
                {{140, 45, 5, 255}, {255, 135, 20, 255}, {255, 225, 70, 255}},
                {{12, 85, 35, 255}, {85, 210, 60, 255}, {185, 255, 75, 255}},
                {{110, 10, 30, 255}, {255, 45, 85, 255}, {255, 165, 185, 255}},
                {{65, 25, 140, 255}, {185, 95, 255, 255}, {255, 210, 80, 255}},
                {{65, 65, 65, 255}, {165, 165, 165, 255}, {255, 255, 255, 255}}
            };
            float pos = (float)b / (float)std::max(1, totalBars - 1);
            float mix = pos * 0.65f + (levelPct / 100.0f) * 0.35f;
            if (mix < 0.5f) return lerpCol(palettes[themeIdx][0], palettes[themeIdx][1], mix * 2.0f);
            return lerpCol(palettes[themeIdx][1], palettes[themeIdx][2], (mix - 0.5f) * 2.0f);
        };

        if (zenMode) {
            const int left = 44, right = 1236, top = 72, bottom = 638;
            SDL_Color grid = T.card;
            for (int g = 0; g <= 4; g++) drawLine(left, top + g * 141, right, top + g * 141, grid);
            if (visMode == 0) {
                int barW = (right - left) / SPECTRUM_BARS;
                for (int b = 0; b < SPECTRUM_BARS; b++) {
                    int h = (int)(spec[b] * 520.0f);
                    drawRect(left + b * barW + 4, bottom - h, barW - 8, h, getBarColor(b, SPECTRUM_BARS, (int)(spec[b] * 100.0f)));
                }
            } else if (visMode == 1) {
                for (int i = 0; i < 127; i++) {
                    SDL_Color lc = getBarColor(i / 4, SPECTRUM_BARS, 80);
                    int x1 = left + (i * (right - left)) / 127;
                    int y1 = 355 - (int)(wave[i] * 250.0f);
                    int x2 = left + ((i + 1) * (right - left)) / 127;
                    int y2 = 355 - (int)(wave[i + 1] * 250.0f);
                    drawLine(x1, y1, x2, y2, lc);
                }
            } else if (visMode == 2) {
                // Mirror Wave is a mirrored time-domain waveform, not another spectrum display.
                const int midY = 355;
                drawLine(left, midY, right, midY, T.muted);
                for (int i = 0; i < 127; ++i) {
                    int x1 = left + (i * (right - left)) / 127;
                    int x2 = left + ((i + 1) * (right - left)) / 127;
                    int amp1 = (int)(fabsf(wave[i]) * 245.0f);
                    int amp2 = (int)(fabsf(wave[i + 1]) * 245.0f);
                    drawLine(x1, midY - amp1, x2, midY - amp2, T.accent);
                    drawLine(x1, midY + amp1, x2, midY + amp2, T.secondary);
                }
            } else if (visMode == 3) {
                int barW = (right - left) / SPECTRUM_BARS;
                for (int b = 0; b < SPECTRUM_BARS; b++) {
                    int blocks = (int)(spec[b] * 25.0f);
                    for (int k = 0; k < blocks; k++) {
                        drawRect(left + b * barW + 4, bottom - k * 21, barW - 8, 14, getBarColor(b, SPECTRUM_BARS, (k * 100) / 25));
                    }
                }
            } else if (visMode == 4) {
                int cx = 640, cy = 355, baseR = 132, rays = 128;
                for (int i = 0; i < rays; i++) {
                    int b = (i * SPECTRUM_BARS) / rays;
                    float ang = (2.0f * (float)M_PI * i) / rays;
                    float val = spec[b];
                    SDL_Color rc = getBarColor(b, SPECTRUM_BARS, (int)(val * 100.0f));
                    float rIn = baseR - val * 18.0f;
                    float rOut = baseR + 12.0f + val * 155.0f;
                    drawLine(cx + (int)(cosf(ang) * rIn), cy + (int)(sinf(ang) * rIn), cx + (int)(cosf(ang) * rOut), cy + (int)(sinf(ang) * rOut), rc);
                }
                for (int ring = -2; ring <= 2; ring++) {
                    for (int s = 0; s < 144; s++) {
                        float a1 = (2.0f * (float)M_PI * s) / 144.0f;
                        float a2 = (2.0f * (float)M_PI * (s + 1)) / 144.0f;
                        SDL_Color cc = getBarColor((s * SPECTRUM_BARS) / 144, SPECTRUM_BARS, 90);
                        int r = baseR + ring;
                        drawLine(cx + (int)(cosf(a1) * r), cy + (int)(sinf(a1) * r), cx + (int)(cosf(a2) * r), cy + (int)(sinf(a2) * r), cc);
                    }
                }
            } else {
                const int midY = 355;
                drawLine(left, midY, right, midY, T.muted);
                drawText(fontTiny, "L", left + 2, 92, T.accent);
                drawText(fontTiny, "R", left + 2, 606, T.secondary);
                for (int i = 0; i < 127; ++i) {
                    int x1 = left + (i * (right - left)) / 127;
                    int x2 = left + ((i + 1) * (right - left)) / 127;
                    int y1L = midY - (int)(waveL[i] * 258.0f);
                    int y2L = midY - (int)(waveL[i + 1] * 258.0f);
                    int y1R = midY + (int)(waveR[i] * 258.0f);
                    int y2R = midY + (int)(waveR[i + 1] * 258.0f);
                    drawLine(x1, y1L, x2, y2L, T.accent);
                    drawLine(x1, y1R, x2, y2R, T.secondary);
                }
            }
            std::string zTitle = (currentTrack >= 0 && currentTrack < (int)tracks.size()) ? tracks[currentTrack].name : "WaveSX";
            if (zTitle != marqueeTrackTitle) {
                marqueeTrackTitle = zTitle;
                marqueeTrackStart = SDL_GetTicks();
            }
            drawTextMarquee(fontTiny, zTitle, 54, 668, 1120, T.muted, marqueeTrackStart);
            SDL_RenderPresent(ren);
            continue;
        }

        // Header: a restrained instrument-style identity strip.
        drawText(fontMed, "WAVESX", 42, 16, T.text);
        int brandTextW = 0, brandTextH = 0;
        TTF_SizeUTF8(fontMed, "WAVESX", &brandTextW, &brandTextH);
        drawText(fontMed, "/ P747 AUDIO DECK", 42 + brandTextW + 14, 16, T.accent);
        char headerInfo[180];
        snprintf(headerInfo, sizeof(headerInfo), "%s  /  %s  /  %s",
            langIdx ? themeNamesRu[themeIdx] : T.name,
            langIdx ? visNamesRu[visMode] : visNamesEn[visMode],
            langIdx ? modeNamesRu[curMode] : modeNamesEn[curMode]);
        drawTextFit(fontTiny, headerInfo, 520, 25, 690, T.muted);
        drawLine(40, 55, 1240, 55, T.card);
        drawRect(40, 53, 82, 3, T.accent);

        // Main signal field.
        drawRect(40, 78, 770, 250, T.panel);
        drawRect(40, 78, 770, 250, T.card, false);
        drawText(fontTiny,
            visMode == 5 ? (langIdx ? "СТЕРЕОСИГНАЛ / L-R" : "STEREO WAVEFORM / L-R")
                         : (langIdx ? "СИГНАЛ / В РЕАЛЬНОМ ВРЕМЕНИ" : "SIGNAL / REALTIME"),
            58, 91, T.muted);
        if (visMode == 5) {
            const int midY = 205;
            drawLine(82, midY, 792, midY, T.muted);
            for (int g = 1; g < 4; ++g) drawLine(82, 118 + g * 43, 792, 118 + g * 43, T.card);
            for (int g = 0; g < 9; ++g) {
                int gx = 92 + g * 86;
                drawLine(gx, 118, gx, 312, T.card);
            }
            drawText(fontTiny, "L", 58, 119, T.accent);
            drawText(fontTiny, "R", 58, 298, T.secondary);
        } else {
            drawText(fontTiny, "L", 58, 119, T.muted);
            drawText(fontTiny, "R", 58, 298, T.muted);
            for (int g = 0; g < 5; g++) {
                int gy = 128 + g * 43;
                drawLine(82, gy, 792, gy, T.card);
            }
            for (int g = 0; g < 9; g++) {
                int gx = 92 + g * 86;
                drawLine(gx, 118, gx, 312, T.card);
            }
            drawText(fontTiny, "60", 92, 309, T.muted);
            drawText(fontTiny, "230", 248, 309, T.muted);
            drawText(fontTiny, "910", 425, 309, T.muted);
            drawText(fontTiny, "3.6K", 595, 309, T.muted);
            drawText(fontTiny, "14K", 755, 309, T.muted);
        }

        if (visMode == 0) {
            int barW = 700 / SPECTRUM_BARS;
            for (int b = 0; b < SPECTRUM_BARS; b++) {
                int h = (int)(spec[b] * 155.0f);
                SDL_Color c = getBarColor(b, SPECTRUM_BARS, (int)(spec[b] * 100.0f));
                drawRect(91 + b * barW + 2, 300 - h, barW - 5, h, c);
                drawRect(91 + b * barW + 2, 300 - h, barW - 5, 3, T.text);
            }
        } else if (visMode == 1) {
            for (int i = 0; i < 127; i++) {
                SDL_Color c = getBarColor(i / 4, SPECTRUM_BARS, 82);
                int x1 = 88 + (i * 710) / 127;
                int y1 = 220 - (int)(wave[i] * 80.0f);
                int x2 = 88 + ((i + 1) * 710) / 127;
                int y2 = 220 - (int)(wave[i + 1] * 80.0f);
                drawLine(x1, y1, x2, y2, c);
            }
        } else if (visMode == 2) {
            // Mirror Wave uses the actual waveform mirrored around its center line.
            const int midY = 205;
            drawLine(88, midY, 798, midY, T.muted);
            for (int i = 0; i < 127; ++i) {
                int x1 = 88 + (i * 710) / 127;
                int x2 = 88 + ((i + 1) * 710) / 127;
                int amp1 = (int)(fabsf(wave[i]) * 88.0f);
                int amp2 = (int)(fabsf(wave[i + 1]) * 88.0f);
                drawLine(x1, midY - amp1, x2, midY - amp2, T.accent);
                drawLine(x1, midY + amp1, x2, midY + amp2, T.secondary);
            }
        } else if (visMode == 3) {
            int barW = 700 / SPECTRUM_BARS;
            for (int b = 0; b < SPECTRUM_BARS; b++) {
                int blocks = (int)(spec[b] * 12.0f);
                for (int k = 0; k < blocks; k++) {
                    drawRect(91 + b * barW + 2, 300 - k * 14, barW - 5, 9, getBarColor(b, SPECTRUM_BARS, (k * 100) / 12));
                }
            }
        } else if (visMode == 4) {
            int cx = 425, cy = 218, baseR = 44, rays = 84;
            for (int i = 0; i < rays; i++) {
                int b = (i * SPECTRUM_BARS) / rays;
                float ang = (2.0f * (float)M_PI * i) / rays;
                float val = spec[b];
                SDL_Color c = getBarColor(b, SPECTRUM_BARS, (int)(val * 100.0f));
                float rIn = baseR - val * 7.0f;
                float rOut = baseR + 5.0f + val * 43.0f;
                drawLine(cx + (int)(cosf(ang) * rIn), cy + (int)(sinf(ang) * rIn), cx + (int)(cosf(ang) * rOut), cy + (int)(sinf(ang) * rOut), c);
            }
            for (int ring = -1; ring <= 1; ring++) {
                for (int s = 0; s < 90; s++) {
                    float a1 = (2.0f * (float)M_PI * s) / 90.0f;
                    float a2 = (2.0f * (float)M_PI * (s + 1)) / 90.0f;
                    SDL_Color c = getBarColor((s * SPECTRUM_BARS) / 90, SPECTRUM_BARS, 85);
                    int r = baseR + ring;
                    drawLine(cx + (int)(cosf(a1) * r), cy + (int)(sinf(a1) * r), cx + (int)(cosf(a2) * r), cy + (int)(sinf(a2) * r), c);
                }
            }
        } else {
            const int midY = 205;
            for (int i = 0; i < 127; ++i) {
                int x1 = 88 + (i * 710) / 127;
                int x2 = 88 + ((i + 1) * 710) / 127;
                int y1L = midY - (int)(waveL[i] * 92.0f);
                int y2L = midY - (int)(waveL[i + 1] * 92.0f);
                int y1R = midY + (int)(waveR[i] * 92.0f);
                int y2R = midY + (int)(waveR[i + 1] * 92.0f);
                drawLine(x1, y1L, x2, y2L, T.accent);
                drawLine(x1, y1R, x2, y2R, T.secondary);
            }
        }

        // Track deck: the title and playback state get the visual priority.
        drawRect(830, 78, 410, 250, T.panel);
        drawRect(830, 78, 410, 250, T.card, false);
        char nowPlayingLabel[80];
        int trackNumber = (currentTrack >= 0) ? (currentTrack + 1) : 0;
        snprintf(nowPlayingLabel, sizeof(nowPlayingLabel), langIdx ? "СЕЙЧАС ИГРАЕТ  /  %d" : "NOW PLAYING  /  %d", trackNumber);
        drawText(fontTiny, nowPlayingLabel, 850, 91, T.muted);
        drawRect(1195, 92, 10, 10, isPlaying ? T.accent : T.secondary);
        drawText(fontTiny, isPlaying ? (langIdx ? "ИГРАЕТ" : "PLAYING") : (langIdx ? "ПАУЗА" : "PAUSED"), 1182, 108, isPlaying ? T.accent : T.secondary, true);

        std::string nowTitle = (currentTrack >= 0 && currentTrack < (int)tracks.size())
            ? tracks[currentTrack].name
            : (langIdx ? "Нет треков в sdmc:/music/" : "No tracks in sdmc:/music/");
        if (nowTitle != marqueeTrackTitle) {
            marqueeTrackTitle = nowTitle;
            marqueeTrackStart = SDL_GetTicks();
        }
        drawTextMarquee(fontHero, nowTitle, 850, 143, 365, T.text, marqueeTrackStart);
        int curSec = (int)(curF / OUT_RATE);
        int totSec = (int)(totF / OUT_RATE);
        char timeLine[64];
        snprintf(timeLine, sizeof(timeLine), "%02d:%02d     /     %02d:%02d", curSec / 60, curSec % 60, totSec / 60, totSec % 60);
        drawText(fontTiny, timeLine, 850, 182, T.accent);
        drawRect(850, 211, 365, 6, T.card);
        if (totF > 0) {
            int fillW = (int)(((double)365 * (double)curF) / (double)totF);
            fillW = std::max(0, std::min(365, fillW));
            drawRect(850, 211, fillW, 6, T.secondary);
            drawRect(850 + std::max(0, fillW - 2), 207, 3, 14, T.text);
        }
        drawLine(850, 239, 1220, 239, T.card);
        char deckStats[160];
        if (langIdx) snprintf(deckStats, sizeof(deckStats), "ГРОМКОСТЬ  %d%%     СКОРОСТЬ  %.2fx", (int)(curVol * 100.0f), curSpd);
        else snprintf(deckStats, sizeof(deckStats), "VOLUME  %d%%     SPEED  %.2fx", (int)(curVol * 100.0f), curSpd);
        drawTextFit(fontTiny, deckStats, 850, 252, 365, T.text);
        drawText(fontTiny, langIdx ? "X  РЕЖИМ ПОВТОРА" : "X  PLAY MODE", 850, 283, T.muted);
        drawText(fontTiny, langIdx ? "Y  СМЕНИТЬ ВИЗУАЛИЗАТОР" : "Y  CHANGE VISUALIZER", 850, 303, T.muted);

        // Navigation strip.
        const char* tabTitles[3] = {
            langIdx ? "01  /  ФОНОТЕКА" : "01  /  LIBRARY",
            langIdx ? "02  /  ЭКВАЛАЙЗЕР" : "02  /  EQUALIZER",
            langIdx ? "03  /  НАСТРОЙКИ" : "03  /  SETTINGS"
        };
        for (int t = 0; t < 3; t++) {
            int tx = 40 + t * 400;
            bool selected = (activeTab == t);
            drawLine(tx, 356, tx + 380, 356, selected ? T.accent : T.card);
            if (selected) drawRect(tx, 354, 72, 4, T.secondary);
            drawText(fontTiny, tabTitles[t], tx + 2, 371, selected ? T.text : T.muted);
            char keyHint[20];
            snprintf(keyHint, sizeof(keyHint), "[%s]", t == 0 ? "ZL" : (t == 1 ? "ZR" : "ZR"));
            drawText(fontTiny, keyHint, tx + 330, 371, T.muted);
        }
        drawLine(40, 397, 1240, 397, T.card);

        if (activeTab == 0) {
            drawText(fontTiny, langIdx ? "ТРЕКИ НА SD-КАРТЕ" : "TRACKS ON SD CARD", 58, 410, T.muted);
            drawTextFitRight(fontTiny, langIdx ? "A  ВОСПРОИЗВЕСТИ" : "A  PLAY SELECTED", 1222, 410, 300, T.muted);
            if (tracks.empty()) {
                drawText(fontMed, langIdx ? "Добавь MP3 или WAV в папку sdmc:/music/" : "Add MP3 or WAV files to sdmc:/music/", 640, 535, T.muted, true);
            } else {
                for (int i = trackScroll, shown = 0; i < (int)tracks.size() && shown < 5; i++, shown++) {
                    int y = 438 + shown * 44;
                    bool selected = (i == trackCursor);
                    bool active = (i == currentTrack);
                    if (selected) {
                        drawRect(56, y, 1168, 36, T.card);
                        drawRect(56, y, 4, 36, T.accent);
                    }
                    if (active) drawRect(68, y + 7, 3, 22, T.secondary);
                    char number[12];
                    snprintf(number, sizeof(number), "%02d", i + 1);
                    drawText(fontTiny, number, 84, y + 9, active ? T.secondary : T.muted);
                    drawTextFit(fontMed, tracks[i].name, 128, y + 7, 890, selected ? T.text : T.muted);
                    if (active) drawTextFitRight(fontTiny, langIdx ? "СЕЙЧАС" : "NOW", 1210, y + 10, 78, T.accent);
                    drawLine(84, y + 37, 1220, y + 37, T.card);
                }
            }
        } else if (activeTab == 1) {
            char eqHdr[150];
            snprintf(eqHdr, sizeof(eqHdr), "%s  /  %s", langIdx ? "ПРЕСЕТ" : "PRESET", langIdx ? presetNamesRu[presetIdx] : g_presets[presetIdx].name);
            drawText(fontTiny, eqHdr, 58, 410, T.muted);
            drawTextFitRight(fontTiny, langIdx ? "A  ПРЕСЕТ    ← →  ПОЛОСА    ↑ ↓  УРОВЕНЬ" : "A  PRESET    LEFT / RIGHT  BAND    UP / DOWN  GAIN", 1222, 410, 650, T.muted);

            const int baseY = 540;
            const int railTop = 470;
            const int railBottom = 610;
            const int centers[5] = {165, 400, 635, 870, 1105};
            for (int b = 0; b < 5; b++) {
                int cx = centers[b];
                bool selected = (selectedBand == b);
                drawText(fontTiny, bandNames[b], cx, 442, selected ? T.accent : T.muted, true);
                drawLine(cx, railTop, cx, railBottom, T.card);
                for (int tick = 0; tick <= 8; tick++) {
                    int ty = railTop + tick * ((railBottom - railTop) / 8);
                    int tickW = (tick == 4) ? 26 : 12;
                    drawLine(cx - tickW, ty, cx + tickW, ty, tick == 4 ? T.muted : T.card);
                }
                int knobY = baseY - (int)((gains[b] / 12.0f) * 58.0f);
                drawRect(cx - 27, knobY - 7, 54, 14, selected ? T.secondary : T.accent);
                drawRect(cx - 3, knobY - 3, 6, 6, T.text);
                char dbTxt[32];
                snprintf(dbTxt, sizeof(dbTxt), "%+.1f dB", gains[b]);
                drawText(fontTiny, dbTxt, cx, 626, selected ? T.text : T.muted, true);
            }
            drawText(fontTiny, "+12", 58, 464, T.muted);
            drawText(fontTiny, "0", 68, 531, T.muted);
            drawText(fontTiny, "-12", 58, 602, T.muted);
        } else {
            const char* fxLabels[5] = {
                "Playback mode",
                "Playback speed",
                "Master volume",
                "Color theme",
                "Interface language"
            };
            const char* fxLabelsRu[5] = {
                "Режим воспроизведения",
                "Скорость воспроизведения",
                "Усиление громкости",
                "Цветовая тема",
                "Язык интерфейса"
            };
            char fxValues[5][72];
            snprintf(fxValues[0], sizeof(fxValues[0]), "%s", langIdx ? modeNamesRu[curMode] : modeNamesEn[curMode]);
            snprintf(fxValues[1], sizeof(fxValues[1]), "%.2fx", curSpd);
            snprintf(fxValues[2], sizeof(fxValues[2]), "%d%%", (int)(curVol * 100.0f));
            snprintf(fxValues[3], sizeof(fxValues[3]), "%s", langIdx ? themeNamesRu[themeIdx] : T.name);
            snprintf(fxValues[4], sizeof(fxValues[4]), "%s", langIdx ? "РУССКИЙ" : "ENGLISH");
            for (int k = 0; k < 5; k++) {
                int y = 425 + k * 47;
                bool selected = (fxCursor == k);
                if (selected) {
                    drawRect(56, y, 1168, 38, T.card);
                    drawRect(56, y, 4, 38, T.accent);
                }
                drawText(fontMed, langIdx ? fxLabelsRu[k] : fxLabels[k], 82, y + 8, selected ? T.text : T.muted);
                drawTextFitRight(fontMed, fxValues[k], 1218, y + 8, 350, selected ? T.secondary : T.accent);
                drawLine(82, y + 40, 1218, y + 40, T.card);
            }
            drawTextFitCentered(fontTiny, langIdx ? "↑ / ↓  ПЕРЕМЕЩЕНИЕ    A / ← / →  ИЗМЕНИТЬ" : "UP / DOWN  MOVE    A / LEFT / RIGHT  CHANGE", 640, 657, 1120, T.muted);
        }

        // Compact control legend. Items wrap to a second row instead of leaving the screen.
        drawLine(40, 676, 1240, 676, T.card);
        std::vector<std::pair<std::string, std::string>> hints;
        if (langIdx) {
            hints.push_back({"A", "Выбор"});
            hints.push_back({"B", "Пауза"});
            hints.push_back({"ZL/ZR", "Разделы"});
            hints.push_back({"← →", activeTab == 1 ? "Полоса" : "Трек"});
            hints.push_back({"L/R", "±5 сек"});
            hints.push_back({"RS", "Звук/скорость"});
            hints.push_back({"Y", "Визуализатор"});
            hints.push_back({"−", "Тема"});
            hints.push_back({"ZL+ZR", "Чистый экран"});
            hints.push_back({"+", "Выход"});
        } else {
            hints.push_back({"A", "Select"});
            hints.push_back({"B", "Pause"});
            hints.push_back({"ZL/ZR", "Tabs"});
            hints.push_back({"← →", activeTab == 1 ? "Band" : "Track"});
            hints.push_back({"L/R", "±5 sec"});
            hints.push_back({"RS", "Volume/Speed"});
            hints.push_back({"Y", "Visualizer"});
            hints.push_back({"−", "Theme"});
            hints.push_back({"ZL+ZR", "Clean screen"});
            hints.push_back({"+", "Exit"});
        }

        int hintX = 52;
        int hintY = 681;
        const int hintBoxH = 17;
        for (const auto& item : hints) {
            int keyW = 0, keyH = 0, actionW = 0, actionH = 0;
            TTF_SizeUTF8(fontTiny, item.first.c_str(), &keyW, &keyH);
            TTF_SizeUTF8(fontTiny, item.second.c_str(), &actionW, &actionH);
            const int boxW = keyW + 10;
            const int itemW = boxW + 5 + actionW + 14;
            if (hintX + itemW > 1230) {
                hintX = 52;
                hintY += 19;
            }
            drawRect(hintX, hintY, boxW, hintBoxH, T.panel);
            drawRect(hintX, hintY, boxW, hintBoxH, T.card, false);
            drawText(fontTiny, item.first.c_str(), hintX + 5, hintY + 1, T.accent);
            drawText(fontTiny, item.second.c_str(), hintX + boxW + 5, hintY + 1, T.muted);
            hintX += itemW;
        }

        SDL_RenderPresent(ren);
    }

    if (!tracks.empty() && currentTrack >= 0) {
        saveState(tracks[currentTrack].path, themeIdx, visMode, presetIdx, langIdx);
    }

    SDL_CloseAudioDevice(audioDev);
    SDL_LockMutex(g_player.mtx);
    closeStreamLocked();
    SDL_UnlockMutex(g_player.mtx);
    SDL_DestroyMutex(g_player.mtx);
    for (CachedText& entry : textCache) {
        if (entry.texture) SDL_DestroyTexture(entry.texture);
    }
    textCache.clear();
    TTF_CloseFont(fontHero);
    TTF_CloseFont(fontMed);
    TTF_CloseFont(fontTiny);
    TTF_Quit();
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    mpg123_exit();
    return 0;
}
