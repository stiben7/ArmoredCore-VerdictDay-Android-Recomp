// cellAudio: ports of 256-sample float blocks at 48 kHz, read by a paced mixer thread that also sends the notify events.
// The mix goes to the host device (AAudio on Android, waveOut on Windows) through a small ring buffer. ACVD_AUDIO=0 = silent.
#include "rt.h"
#include <stdlib.h>
#include <math.h>

#define PORTS 8
#define BLOCK 256
#define ERR_ALREADY_INIT 0x80310701
#define ERR_NOT_INIT     0x80310703
#define ERR_PARAM        0x80310704
#define ERR_PORT_FULL    0x80310705
#define ERR_ALREADY_RUN  0x80310706
#define ERR_NOT_OPEN     0x80310707
#define ERR_NOT_RUN      0x80310708
#define ERR_EVENT_QUEUE  0x8031070d
#define ERR_TAG          0x8031070f

typedef struct { int open, started; u32 nch, nblk, addr, size, cap, pos; u64 count, stamp; float level; } Port;
static Port port[PORTS];
static u32 index_area;       // u64 read index per port
static u64 keys[8];
static int inited, running;
static plat_mutex lock;

// ---------------------------------------------------------------- ring buffer to the device (stereo s16 frames)
#define RING 8192            // frames, power of two
#define LATENCY 2048         // frames kept queued: about 43 ms
static s16 ring[RING * 2];
static volatile u32 ring_w, ring_r;
static int primed;

static FILE *dump;           // ACVD_AUDIO_DUMP=file: raw stereo s16 48 kHz copy of everything mixed
static void ring_push(const float *mix) {
    if (dump) {
        s16 b[BLOCK * 2];
        for (int i = 0; i < BLOCK * 2; i++) { float v = mix[i] * 32767.0f; b[i] = (s16)(v > 32767.0f ? 32767 : v < -32768.0f ? -32768 : v); }
        fwrite(b, 1, sizeof b, dump);
    }
    u32 w = ring_w, fill = w - __atomic_load_n(&ring_r, __ATOMIC_ACQUIRE);
    if (fill > RING - BLOCK) return;      // device clock slower than ours, or no device: drop
    for (int i = 0; i < BLOCK * 2; i++) {
        float v = mix[i] * 32767.0f;
        ring[(w * 2 + i) & (RING * 2 - 1)] = (s16)(v > 32767.0f ? 32767 : v < -32768.0f ? -32768 : lrintf(v));
    }
    __atomic_store_n(&ring_w, w + BLOCK, __ATOMIC_RELEASE);
}
static void ring_pull(s16 *out, int frames) {
    u32 r = ring_r, fill = __atomic_load_n(&ring_w, __ATOMIC_ACQUIRE) - r;
    if (!primed && fill >= LATENCY) primed = 1;
    if (primed && fill > LATENCY * 2) { r += fill - LATENCY; fill = LATENCY; }   // fell behind: catch up
    int n = !primed ? 0 : fill < (u32)frames ? (int)fill : frames;
    for (int i = 0; i < n * 2; i++) out[i] = ring[(r * 2 + i) & (RING * 2 - 1)];
    memset(out + n * 2, 0, (frames - n) * 4);
    if (n < frames) primed = 0;           // ran dry: fill up again before continuing
    __atomic_store_n(&ring_r, r + n, __ATOMIC_RELEASE);
}

#ifdef _WIN32
#include <mmsystem.h>
static void *device_main(void *arg) {
    enum { N = 6, FR = 480 };
    static s16 buf[N][FR * 2];
    static WAVEHDR h[N];
    (void)arg;
    WAVEFORMATEX f = {WAVE_FORMAT_PCM, 2, 48000, 48000 * 4, 4, 16, 0};
    HWAVEOUT o;
    if (waveOutOpen(&o, WAVE_MAPPER, &f, 0, 0, CALLBACK_NULL)) { LOGW("[audio] no output device"); return NULL; }
    for (int i = 0; i < N; i++) {
        h[i].lpData = (LPSTR)buf[i];
        h[i].dwBufferLength = sizeof buf[i];
        waveOutPrepareHeader(o, &h[i], sizeof h[i]);
        waveOutWrite(o, &h[i], sizeof h[i]);
    }
    for (;;) {
        for (int i = 0; i < N; i++)
            if (h[i].dwFlags & WHDR_DONE) { ring_pull(buf[i], FR); waveOutWrite(o, &h[i], sizeof h[i]); }
        plat_usleep(2000);
    }
    return NULL;
}
static void device_start(void) { static plat_thread t; plat_thread_create(&t, device_main, NULL, 1 << 20); }
#else
#include <aaudio/AAudio.h>
static volatile int device_lost;
static aaudio_data_callback_result_t on_data(AAudioStream *s, void *u, void *data, int32_t frames) {
    (void)s; (void)u;
    ring_pull(data, frames);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}
static void on_error(AAudioStream *s, void *u, aaudio_result_t e) { (void)s; (void)u; (void)e; device_lost = 1; }   // e.g. headphones plugged in
static void *device_main(void *arg) {
    (void)arg;
    for (;;) {
        AAudioStreamBuilder *b;
        AAudioStream *s = NULL;
        device_lost = 0;
        if (AAudio_createStreamBuilder(&b) == AAUDIO_OK) {
            AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
            AAudioStreamBuilder_setChannelCount(b, 2);
            AAudioStreamBuilder_setSampleRate(b, 48000);
            AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
            AAudioStreamBuilder_setUsage(b, AAUDIO_USAGE_GAME);
            AAudioStreamBuilder_setDataCallback(b, on_data, NULL);
            AAudioStreamBuilder_setErrorCallback(b, on_error, NULL);
            aaudio_result_t r = AAudioStreamBuilder_openStream(b, &s);
            if (r == AAUDIO_OK) r = AAudioStream_requestStart(s);
            AAudioStreamBuilder_delete(b);
            LOGW("[audio] output: %s", r == AAUDIO_OK ? "started" : AAudio_convertResultToText(r));
            if (r != AAUDIO_OK) device_lost = 1;
        } else device_lost = 1;
        while (!device_lost) plat_usleep(200000);
        if (s) AAudioStream_close(s);
        plat_usleep(500000);
    }
    return NULL;
}
static void device_start(void) { static plat_thread t; plat_thread_create(&t, device_main, NULL, 1 << 20); }
#endif

// ---------------------------------------------------------------- mixer
static inline float rdf(u32 a) { u32 v = rd32(a); float f; memcpy(&f, &v, 4); return f == f ? f : 0.0f; }
static void mix_port(Port *p, float *mix) {
    u32 a = p->addr + p->pos * p->nch * BLOCK * 4;
    for (int i = 0; i < BLOCK; i++, a += p->nch * 4) {
        float l = rdf(a), r = rdf(a + 4);
        if (p->nch == 8) {   // L R C LFE Ls Rs Lb Rb
            float c = rdf(a + 8) * 0.7071f;
            l += c + (rdf(a + 16) + rdf(a + 24)) * 0.7071f;
            r += c + (rdf(a + 20) + rdf(a + 28)) * 0.7071f;
        }
        mix[i * 2] += l * p->level;
        mix[i * 2 + 1] += r * p->level;
    }
    memset(G + p->addr + p->pos * p->nch * BLOCK * 4, 0, p->nch * BLOCK * 4);   // silence, not a stutter, if the game is late
}
static void *mixer_main(void *arg) {
    (void)arg;
    u64 t0 = plat_usec(), n = 0;
    float peak = 0;
    for (;;) {
        n++;
        u64 next = t0 + n * BLOCK * 1000000ull / 48000, now = plat_usec();
        if (next > now) plat_usleep(next - now);
        else if (now - next > 200000) { t0 = now; n = 0; }   // the process was suspended
        float mix[BLOCK * 2] = {0};
        u64 ks[8];
        plat_mutex_lock(&lock);
        now = plat_usec();
        for (int i = 0; i < PORTS; i++) {
            Port *p = &port[i];
            if (!p->started) continue;
            mix_port(p, mix);
            p->pos = (p->pos + 1) % p->nblk;
            p->count++;
            p->stamp = now;
            wr64(index_area + 8 * i, p->pos);
        }
        memcpy(ks, keys, sizeof ks);
        plat_mutex_unlock(&lock);
        ring_push(mix);
        for (int i = 0; i < BLOCK * 2; i++) if (fabsf(mix[i]) > peak) peak = fabsf(mix[i]);
        if (n % 1875 == 0 && peak > 0) { LOGI("[audio] peak %.3f in the last 10 s", peak); peak = 0; }
        for (int k = 0; k < 8; k++) if (ks[k]) {
            u32 q = equeue_find_key(ks[k]);
            if (q) equeue_send(q, 0, 0, 0, 0);
        }
    }
    return NULL;
}

// ---------------------------------------------------------------- API
#define H(n) static void n(PPUContext *c)
#define BEGIN(cond, err) plat_mutex_lock(&lock); s32 rv = CELL_OK; if (!inited) rv = (s32)ERR_NOT_INIT; else if (cond) rv = (s32)(err); else {
#define END } plat_mutex_unlock(&lock); RET(rv)

H(cellAudioInit) {
    plat_mutex_lock(&lock);
    s32 rv = inited ? (s32)ERR_ALREADY_INIT : CELL_OK;
    inited = 1;
    if (!index_area) index_area = gmalloc(8 * PORTS, 128);
    if (!running) {
        static plat_thread t;
        const char *e = getenv("ACVD_AUDIO");
        running = 1;
        if (getenv("ACVD_AUDIO_DUMP")) dump = fopen(getenv("ACVD_AUDIO_DUMP"), "wb");
        plat_thread_create(&t, mixer_main, NULL, 1 << 20);
        if (!e || atoi(e)) device_start();
    }
    plat_mutex_unlock(&lock);
    RET(rv);
}
H(cellAudioQuit) {
    BEGIN(0, 0)
        for (int i = 0; i < PORTS; i++) port[i].open = port[i].started = 0;
        inited = 0;
    END;
}
H(cellAudioPortOpen) {
    u32 prm = ARG32(0), out = ARG32(1);
    BEGIN(!prm || !out, ERR_PARAM)
        u32 nch = (u32)rd64(prm), nblk = (u32)rd64(prm + 8);
        int i = 0;
        while (i < PORTS && port[i].open) i++;
        if ((nch != 2 && nch != 8) || nblk < 2 || nblk > 32) rv = (s32)ERR_PARAM;
        else if (i == PORTS) rv = (s32)ERR_PORT_FULL;
        else {
            Port *p = &port[i];
            p->nch = nch; p->nblk = nblk;
            p->size = nch * nblk * BLOCK * 4;
            if (p->cap < p->size) { p->addr = gmalloc(p->size, 0x100); p->cap = p->size; }
            p->pos = 0; p->count = 1; p->stamp = plat_usec(); p->started = 0;
            p->level = rd64(prm + 16) & 0x1000 ? rdf(prm + 24) : 1.0f;   // ATTR_INITLEVEL
            wr64(index_area + 8 * i, 0);
            p->open = 1;
            wr32(out, i);
            LOGW("[audio] port %d: %u channels, %u blocks, level %.2f", i, nch, nblk, p->level);
        }
    END;
}
H(cellAudioGetPortConfig) {
    u32 i = ARG32(0), cfg = ARG32(1);
    BEGIN(i >= PORTS || !cfg, ERR_PARAM)
        Port *p = &port[i];
        wr32(cfg, index_area + 8 * i);
        wr32(cfg + 4, !p->open ? 0x1010 : p->started ? 2 : 1);
        wr64(cfg + 8, p->nch);
        wr64(cfg + 16, p->nblk);
        wr32(cfg + 24, p->size);
        wr32(cfg + 28, p->addr);
    END;
}
H(cellAudioPortStart) {
    u32 i = ARG32(0);
    BEGIN(i >= PORTS, ERR_PARAM)
        if (!port[i].open) rv = (s32)ERR_NOT_OPEN;
        else if (port[i].started) rv = (s32)ERR_ALREADY_RUN;
        else { memset(G + port[i].addr, 0, port[i].size); port[i].started = 1; }
    END;
}
H(cellAudioPortStop) {
    u32 i = ARG32(0);
    BEGIN(i >= PORTS, ERR_PARAM)
        if (!port[i].started) rv = (s32)ERR_NOT_RUN;
        port[i].started = 0;
    END;
}
H(cellAudioPortClose) {
    u32 i = ARG32(0);
    BEGIN(i >= PORTS, ERR_PARAM)
        if (!port[i].open) rv = (s32)ERR_NOT_OPEN;
        port[i].open = port[i].started = 0;
    END;
}
H(cellAudioSetPortLevel) {
    u32 i = ARG32(0);
    BEGIN(i >= PORTS, ERR_PARAM)
        if (!port[i].open) rv = (s32)ERR_NOT_OPEN;
        else if (c->f[1].f >= 0) port[i].level = (float)c->f[1].f;
    END;
}
H(cellAudioGetPortTimestamp) {
    u32 i = ARG32(0), out = ARG32(2);
    u64 tag = ARG(1);
    BEGIN(i >= PORTS, ERR_PARAM)
        if (!port[i].open) rv = (s32)ERR_NOT_OPEN;
        else if (port[i].count < tag) rv = (s32)ERR_TAG;
        else wr64(out, port[i].stamp - (port[i].count - tag) * BLOCK * 1000000ull / 48000);
    END;
}
H(cellAudioGetPortBlockTag) {
    u32 i = ARG32(0), out = ARG32(2);
    u64 blk = ARG(1);
    BEGIN(i >= PORTS, ERR_PARAM)
        if (!port[i].open) rv = (s32)ERR_NOT_OPEN;
        else if (blk >= port[i].nblk) rv = (s32)ERR_PARAM;
        else wr64(out, port[i].count + blk - port[i].pos);
    END;
}
H(cellAudioCreateNotifyEventQueue) {
    u64 key = 0x80004d494f323221ull;
    while (equeue_find_key(key)) key++;
    wr32(ARG32(0), equeue_create_host(8, key));
    wr64(ARG32(1), key);
    RET(CELL_OK);
}
H(cellAudioSetNotifyEventQueue) {
    BEGIN(0, 0)
        int i = 0;
        while (i < 8 && keys[i]) i++;
        if (i < 8) keys[i] = ARG(0); else rv = (s32)ERR_EVENT_QUEUE;
    END;
}
H(cellAudioRemoveNotifyEventQueue) {
    BEGIN(0, 0)
        for (int i = 0; i < 8; i++) if (keys[i] == ARG(0)) keys[i] = 0;
    END;
}

void audio_register(void) {
    plat_mutex_init(&lock);
#define D(n) hle_def(#n, n)
    D(cellAudioInit); D(cellAudioQuit); D(cellAudioPortOpen); D(cellAudioGetPortConfig); D(cellAudioPortStart); D(cellAudioPortStop);
    D(cellAudioPortClose); D(cellAudioSetPortLevel); D(cellAudioGetPortTimestamp); D(cellAudioGetPortBlockTag);
    D(cellAudioCreateNotifyEventQueue); D(cellAudioSetNotifyEventQueue); D(cellAudioRemoveNotifyEventQueue);
}
