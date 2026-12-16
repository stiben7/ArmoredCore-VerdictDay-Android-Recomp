// cellSail movie player: a stand-in without a decoder. It reports the events of a real player (opened, running, ended,
// closed), so the game's movie wrapper goes through its normal states; the picture stays black. Movies that loop (menu
// and loading backgrounds) "play" until the game stops them, others end shortly after the start.
#include "rt.h"

#define H(name) static void name(PPUContext *c)
#define OK() RET(CELL_OK)
#define SAIL_EMPTY 0x80610705u
#define PLAY_USEC 300000

enum { EV_CALL_COMPLETED = 2, EV_STATE = 3, EV_STREAM_CLOSED = 5, EV_EOS = 8, EV_ES_OPENED = 9 };
enum { CALL_BOOT = 1, CALL_OPEN_STREAM = 2, CALL_CLOSE_STREAM = 3, CALL_START = 10, CALL_STOP = 11 };
enum { ST_INIT = 0, ST_BOOTING, ST_CLOSED, ST_OPENING, ST_OPENED, ST_STARTING, ST_RUNNING, ST_STOPPING, ST_CLOSING };

typedef struct { u32 addr, handler, arg, adapter, desc, state; int repeat; u64 started; } Player;
static Player players[8];

static Player *find(u32 addr) {
    for (int i = 0; i < 8; i++) if (addr && players[i].addr == addr) return &players[i];
    return NULL;
}
static void event(PPUContext *c, Player *p, u32 major, u32 minor, u64 a0, u64 a1) {
    if (p->handler) hle_call_guest(c, p->handler, 4, (u64)p->arg, (u64)major << 32 | minor, a0, a1);
}
static void state(PPUContext *c, Player *p, u32 s) { p->state = s; event(c, p, EV_STATE, 0, s, 0); }

H(cellSailPlayerInitialize2) {     // (player, allocator, handler, handlerArg, attribute, resource)
    Player *p = find(ARG32(0));
    for (int i = 0; !p && i < 8; i++) if (!players[i].addr) p = &players[i];
    if (!p) { LOGE("[movie] too many players"); RET(0x80610703u); return; }
    memset(p, 0, sizeof *p);
    p->addr = ARG32(0); p->handler = ARG32(2); p->arg = ARG32(3);
    OK();
}
H(cellSailPlayerFinalize) { Player *p = find(ARG32(0)); if (p) p->addr = 0; OK(); }
H(cellSailPlayerReplaceEventHandler) {   // (player, handler, arg, old handler**, old arg**)
    Player *p = find(ARG32(0));
    if (p) {
        if (ARG32(3)) wr32(ARG32(3), p->handler);
        if (ARG32(4)) wr32(ARG32(4), p->arg);
        p->handler = ARG32(1); p->arg = ARG32(2);
    }
    OK();
}
H(cellSailPlayerSetGraphicsAdapter) { Player *p = find(ARG32(0)); if (p) p->adapter = ARG32(2); OK(); }
H(cellSailPlayerBoot) {            // (player, user argument)
    Player *p = find(ARG32(0));
    u64 user = ARG(1);
    if (p) { state(c, p, ST_BOOTING); event(c, p, EV_CALL_COMPLETED, CALL_BOOT, 0, user); state(c, p, ST_CLOSED); }
    OK();
}
H(cellSailFutureGet) { if (ARG32(2)) wr32(ARG32(2), 0); OK(); }
H(cellSailPlayerCreateDescriptor) {   // (player, streamType, mediaInfo, uri, descriptor**)
    u32 uri = ARG32(3);
    LOGW("[movie] \"%s\": no decoder, shown black", uri ? rdstr(uri) : "");
    wr32(ARG32(4), ARG32(0) + 4);     // opaque to the game
    OK();
}
H(cellSailPlayerAddDescriptor) { Player *p = find(ARG32(0)); if (p) p->desc = ARG32(1); OK(); }
H(cellSailPlayerOpenStream) {
    Player *p = find(ARG32(0));
    if (p) {
        state(c, p, ST_OPENING);
        event(c, p, EV_ES_OPENED, 0, 0, 0);   // the last elementary stream (audio) is open: ready to start
        event(c, p, EV_CALL_COMPLETED, CALL_OPEN_STREAM, 0, 0);
        state(c, p, ST_OPENED);
    }
    OK();
}
H(cellSailPlayerCloseStream) {
    Player *p = find(ARG32(0));
    if (p) {
        state(c, p, ST_CLOSING);
        event(c, p, EV_STREAM_CLOSED, 0, p->desc, 0);
        event(c, p, EV_CALL_COMPLETED, CALL_CLOSE_STREAM, 0, 0);
        state(c, p, ST_CLOSED);
    }
    OK();
}
H(cellSailPlayerStart) {
    Player *p = find(ARG32(0));
    if (p) {
        p->started = plat_usec();
        p->repeat = 0;
        state(c, p, ST_STARTING);
        event(c, p, EV_CALL_COMPLETED, CALL_START, 0, 0);
        state(c, p, ST_RUNNING);
    }
    OK();
}
H(cellSailPlayerSetRepeatMode) { Player *p = find(ARG32(0)); if (p) p->repeat = ARG32(1) != 0; RET(ARG32(1)); }
static void stop(PPUContext *c, Player *p) {
    state(c, p, ST_STOPPING);
    event(c, p, EV_CALL_COMPLETED, CALL_STOP, 0, 0);
    state(c, p, ST_OPENED);
}
H(cellSailPlayerStop) { Player *p = find(ARG32(0)); if (p) stop(c, p); OK(); }
H(cellSailGraphicsAdapterGetFrame) {   // (adapter, frame info*): polled by the game every frame
    for (int i = 0; i < 8; i++) {
        Player *p = &players[i];
        if (!p->addr || p->adapter != ARG32(0) || p->state != ST_RUNNING || p->repeat || plat_usec() - p->started < PLAY_USEC) continue;
        event(c, p, EV_EOS, 0, 0, 0);
        stop(c, p);
    }
    RET(SAIL_EMPTY);
}
H(cellSailSoundAdapterGetFrame) { RET(SAIL_EMPTY); }
H(cellSailGraphicsAdapterPtsToTimePosition) { if (ARG32(2)) wr64(ARG32(2), 0); OK(); }

void movie_register(void) {
#define D(n) hle_def(#n, n)
    D(cellSailPlayerInitialize2); D(cellSailPlayerFinalize); D(cellSailPlayerReplaceEventHandler); D(cellSailPlayerSetGraphicsAdapter);
    D(cellSailPlayerBoot); D(cellSailFutureGet); D(cellSailPlayerCreateDescriptor); D(cellSailPlayerAddDescriptor);
    D(cellSailPlayerOpenStream); D(cellSailPlayerCloseStream); D(cellSailPlayerStart); D(cellSailPlayerSetRepeatMode);
    D(cellSailPlayerStop); D(cellSailGraphicsAdapterGetFrame); D(cellSailSoundAdapterGetFrame);
    D(cellSailGraphicsAdapterPtsToTimePosition);
#undef D
}
