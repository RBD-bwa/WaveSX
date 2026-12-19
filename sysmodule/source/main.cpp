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
#include <switch.h>

#define OUT_RATE 48000
#define BUF_FRAMES 2048

extern "C" {
    u32 __nx_applet_type = AppletType_None;
    u32 __nx_fs_num_sessions = 1;
    void __libnx_initheap(void) {
        static char inner_heap[0x180000];
        extern char* fake_heap_start;
        extern char* fake_heap_end;
        fake_heap_start = inner_heap;
        fake_heap_end   = inner_heap + sizeof(inner_heap);
    }
    void __appInit(void) {
        smInitialize();
        fsInitialize();
        fsdevMountSdmc();
        audoutInitialize();
        audoutStartAudioOut();
        hidInitialize();
    }
    void __appExit(void) {
        hidExit();
        audoutStopAudioOut();
        audoutExit();
        fsdevUnmountAll();
        fsExit();
        smExit();
    }
}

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

struct BgConfig {
    bool bg = false;
    bool playing = false;
    size_t frame = 0;
    float vol = 1.65f;
    float spd = 1.0f;
    int mode = 0;
    float eq[5] = {0};
    std::string path;
};

static bool loadBgConfig(BgConfig& cfg) {
    FILE* f = fopen("sdmc:/config/WaveSX/state.ini", "r");
    if (!f) return false;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        int iv = 0; float fv = 0; size_t sv = 0;
        if (sscanf(line, "bg=%d", &iv) == 1) cfg.bg = (iv != 0);
        else if (sscanf(line, "playing=%d", &iv) == 1) cfg.playing = (iv != 0);
        else if (sscanf(line, "frame=%zu", &sv) == 1) cfg.frame = sv;
        else if (sscanf(line, "vol=%f", &fv) == 1) cfg.vol = fv;
        else if (sscanf(line, "spd=%f", &fv) == 1) cfg.spd = fv;
        else if (sscanf(line, "mode=%d", &iv) == 1) cfg.mode = iv;
        else if (sscanf(line, "eq=%f,%f,%f,%f,%f", &cfg.eq[0], &cfg.eq[1], &cfg.eq[2], &cfg.eq[3], &cfg.eq[4]) == 5) {}
        else if (strncmp(line, "path=", 5) == 0) {
            cfg.path = line + 5;
            while (!cfg.path.empty() && (cfg.path.back() == '\n' || cfg.path.back() == '\r')) cfg.path.pop_back();
        }
    }
    fclose(f);
    return true;
}

static std::vector<std::string> listTracks(void) {
    std::vector<std::string> res;
    DIR* d = opendir("sdmc:/music");
    if (!d) return res;
    struct dirent* e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        std::string n = e->d_name;
        if (n.size() > 4 && strcasecmp(n.c_str() + n.size() - 4, ".mp3") == 0) {
            res.push_back(std::string("sdmc:/music/") + n);
        }
    }
    closedir(d);
    std::sort(res.begin(), res.end());
    return res;
}

static u64 readGlobalButtons(void) {
    HidNpadHandheldState hh = {0};
    if (hidGetNpadStatesHandheld(HidNpadIdType_Handheld, &hh, 1) > 0 && (hh.attributes & HidNpadAttribute_IsConnected)) return hh.buttons;
    HidNpadFullKeyState fk = {0};
    if (hidGetNpadStatesFullKey(HidNpadIdType_No1, &fk, 1) > 0 && (fk.attributes & HidNpadAttribute_IsConnected)) return fk.buttons;
    return 0;
}


int main(int argc, char* argv[]) {
    mkdir("sdmc:/config", 0777);
    mkdir("sdmc:/config/WaveSX", 0777);
    FILE* logf = fopen("sdmc:/config/WaveSX/bg.log", "w");
    if (logf) { fprintf(logf, "WaveSX BG started OK\n"); fclose(logf); }

    mpg123_init();

    size_t bufSize = (BUF_FRAMES * 2 * sizeof(s16) + 0xFFF) & ~0xFFF;
    s16* outBuf[2];
    AudioOutBuffer audBuf[2];
    for (int i = 0; i < 2; i++) {
        outBuf[i] = (s16*)aligned_alloc(0x1000, bufSize);
        memset(outBuf[i], 0, bufSize);
        audBuf[i].next = NULL;
        audBuf[i].buffer = outBuf[i];
        audBuf[i].buffer_size = bufSize;
        audBuf[i].data_size = BUF_FRAMES * 2 * sizeof(s16);
        audBuf[i].data_offset = 0;
    }

    mpg123_handle* mh = NULL;
    Biquad filters[5];
    const float freqs[5] = {60.0f, 230.0f, 910.0f, 3600.0f, 14000.0f};
    BgConfig cfg;
    std::string activePath;
    int curBuf = 0;
    bool pausedByCombo = false;
    u64 prevKeys = 0;

    while (appletMainLoop()) {
        u64 kHeld = readGlobalButtons();
        u64 kDown = kHeld & ~prevKeys;
        prevKeys = kHeld;

        if ((kHeld & HidNpadButton_L) && (kHeld & HidNpadButton_R) && (kDown & HidNpadButton_Down)) {
            pausedByCombo = !pausedByCombo;
        }

        FILE* lockCheck = fopen("sdmc:/config/WaveSX/active.lock", "r");
        bool appRunning = (lockCheck != NULL);
        if (lockCheck) fclose(lockCheck);

        if (appRunning) {
            if (mh) { mpg123_close(mh); mpg123_delete(mh); mh = NULL; activePath.clear(); }
            svcSleepThread(300000000ULL);
            continue;
        }

        if (!loadBgConfig(cfg) || !cfg.bg || !cfg.playing || pausedByCombo || cfg.path.empty()) {
            if (mh && (!cfg.bg || !cfg.playing)) { mpg123_close(mh); mpg123_delete(mh); mh = NULL; activePath.clear(); }
            svcSleepThread(250000000ULL);
            continue;
        }

        if (!mh || activePath != cfg.path) {
            if (mh) { mpg123_close(mh); mpg123_delete(mh); mh = NULL; }
            int err = 0;
            mh = mpg123_new(NULL, &err);
            if (mh) {
                mpg123_param(mh, MPG123_FORCE_RATE, OUT_RATE, 0);
                mpg123_param(mh, MPG123_ADD_FLAGS, MPG123_FORCE_STEREO, 0);
                if (mpg123_open(mh, cfg.path.c_str()) == MPG123_OK) {
                    mpg123_seek(mh, (off_t)cfg.frame, SEEK_SET);
                    activePath = cfg.path;
                    for (int b = 0; b < 5; b++) filters[b].setPeaking(freqs[b], cfg.eq[b]);
                } else {
                    mpg123_delete(mh); mh = NULL;
                    svcSleepThread(500000000ULL);
                    continue;
                }
            }
        }

        bool skipNext = ((kHeld & HidNpadButton_L) && (kHeld & HidNpadButton_R) && (kDown & HidNpadButton_Right));

        int needed = (int)(BUF_FRAMES * cfg.spd) + 4;
        std::vector<s16> raw(needed * 2, 0);
        size_t totalRead = 0, targetBytes = needed * 2 * sizeof(s16);
        unsigned char* dst = (unsigned char*)raw.data();
        bool trackDone = skipNext;

        while (!trackDone && totalRead < targetBytes) {
            size_t done = 0;
            int ret = mpg123_read(mh, dst + totalRead, targetBytes - totalRead, &done);
            totalRead += done;
            if (ret == MPG123_NEW_FORMAT) continue;
            if (ret != MPG123_OK) { trackDone = true; break; }
        }

        int gotFrames = (int)(totalRead / (2 * sizeof(s16)));
        s16* out = outBuf[curBuf];
        memset(out, 0, bufSize);

        if (gotFrames > 1) {
            double step = (double)(gotFrames - 1) / (double)BUF_FRAMES;
            double pos = 0.0;
            for (int i = 0; i < BUF_FRAMES; i++) {
                int idx = (int)pos;
                if (idx + 1 >= gotFrames) idx = gotFrames - 2;
                float frac = (float)(pos - idx);
                float l = (raw[idx * 2] + (raw[(idx + 1) * 2] - raw[idx * 2]) * frac) / 32768.0f;
                float r = (raw[idx * 2 + 1] + (raw[(idx + 1) * 2 + 1] - raw[idx * 2 + 1]) * frac) / 32768.0f;
                for (int b = 0; b < 5; b++) {
                    l = filters[b].process(l, 0);
                    r = filters[b].process(r, 1);
                }
                out[i * 2]     = (s16)(tanhf(l * cfg.vol) * 32767.0f);
                out[i * 2 + 1] = (s16)(tanhf(r * cfg.vol) * 32767.0f);
                pos += step;
            }
            AudioOutBuffer* released = NULL;
            audoutPlayBuffer(&audBuf[curBuf], &released);
            curBuf = (curBuf + 1) % 2;
        }

        if (trackDone) {
            auto list = listTracks();
            if (!list.empty()) {
                if (cfg.mode == 1) {
                    mpg123_seek(mh, 0, SEEK_SET);
                } else {
                    int idx = 0;
                    for (int i = 0; i < (int)list.size(); i++) if (list[i] == cfg.path) idx = i;
                    idx = (cfg.mode == 2 && list.size() > 1) ? ((idx + 1 + (rand() % (list.size() - 1))) % list.size()) : ((idx + 1) % list.size());
                    cfg.path = list[idx];
                    cfg.frame = 0;
                    FILE* wf = fopen("sdmc:/config/WaveSX/state.ini", "w");
                    if (wf) {
                        fprintf(wf, "bg=1\nplaying=1\nframe=0\nvol=%.2f\nspd=%.2f\nmode=%d\neq=%.1f,%.1f,%.1f,%.1f,%.1f\npath=%s\n",
                            cfg.vol, cfg.spd, cfg.mode, cfg.eq[0], cfg.eq[1], cfg.eq[2], cfg.eq[3], cfg.eq[4], cfg.path.c_str());
                        fclose(wf);
                    }
                    mpg123_close(mh); mpg123_delete(mh); mh = NULL; activePath.clear();
                }
            }
        }
    }
    mpg123_exit();
    return 0;
}
