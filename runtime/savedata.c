// cellSaveData (the *2 functions): saves live unencrypted in /dev_hdd0/home/00000001/savedata/<dir>/ with a PARAM.SFO.
// The calls are synchronous: the game's callbacks run on the calling thread. There is no save list UI: list loads take the
// game's focused entry (or the newest), list saves take the focused entry or the "new data" slot.
#include "rt.h"
#include <stdlib.h>
#include <sys/stat.h>
#ifdef _WIN32
#define stat _stat64
#else
#include <dirent.h>
#include <unistd.h>
#endif

void fs_mkdirs_host(const char *p);

#define ERR_CBRESULT 0x8002b401
#define ERR_ACCESS   0x8002b402
#define ERR_PARAM    0x8002b404
#define ERR_FAILURE  0x8002b407
#define ERR_BUSY     0x8002b408
#define ERR_NODATA   0x8002b40b

// guest structures, all in one scratch block
enum { CB = 0, LGET = 0x40, LSET = 0xC0, FXSET = 0x100, SGET = 0x200, SSET = 0xA00, FGET = 0xA40, FSET = 0xAC0, SCRATCH = 0x1000 };
static u32 blk;
static plat_mutex sd_lock;

typedef struct { char name[64]; u64 size; s64 mtime; int dir; } Ent;

static int list_dir(const char *h, Ent *out, int max) {
    int n = 0;
    char p[800];
    struct stat st;
#ifdef _WIN32
    WIN32_FIND_DATAA fd;
    snprintf(p, sizeof p, "%s/*", h);
    HANDLE d = FindFirstFileA(p, &fd);
    if (d == INVALID_HANDLE_VALUE) return 0;
    do {
        const char *nm = fd.cFileName;
#else
    DIR *d = opendir(h);
    struct dirent *de;
    if (!d) return 0;
    while ((de = readdir(d))) {
        const char *nm = de->d_name;
#endif
        snprintf(p, sizeof p, "%s/%s", h, nm);
        if (nm[0] != '.' && strlen(nm) < 64 && n < max && !stat(p, &st)) {
            snprintf(out[n].name, 64, "%s", nm);
            out[n].size = st.st_size;
            out[n].mtime = st.st_mtime;
            out[n++].dir = (st.st_mode & S_IFDIR) != 0;
        }
#ifdef _WIN32
    } while (FindNextFileA(d, &fd));
    FindClose(d);
#else
    }
    closedir(d);
#endif
    return n;
}

static void root_path(char *o, size_t n) { path_to_host("/dev_hdd0/home/00000001/savedata", o, n); }
static int name_ok(const char *s, size_t max) {
    size_t l = strlen(s);
    return l && l < max && !strpbrk(s, "/\\:") && s[0] != '.';
}

// ---- PARAM.SFO
typedef struct { char key[32]; int isint; u32 val, max; char str[1025]; } Psf;
#define PSF_MAX 140
typedef struct { Psf e[PSF_MAX]; int n; } PsfT;
static u32 le(const u8 *b, int n) { u32 v = 0; while (n--) v = v << 8 | b[n]; return v; }
static void ple(u8 *b, u32 v, int n) { for (; n--; v >>= 8) *b++ = (u8)v; }

static Psf *psf_key(PsfT *t, const char *k, int add) {
    int i = 0;
    for (; i < t->n; i++) { int c = strcmp(t->e[i].key, k); if (!c) return &t->e[i]; if (c > 0) break; }
    if (!add || t->n == PSF_MAX) return NULL;
    memmove(&t->e[i + 1], &t->e[i], (t->n - i) * sizeof(Psf));   // keys are kept sorted, as in real files
    t->n++;
    memset(&t->e[i], 0, sizeof(Psf));
    snprintf(t->e[i].key, 32, "%s", k);
    return &t->e[i];
}
static void psf_int(PsfT *t, const char *k, u32 v) { Psf *e = psf_key(t, k, 1); if (e) { e->isint = 1; e->val = v; e->max = 4; } }
static void psf_str(PsfT *t, const char *k, const char *s, u32 max) {
    Psf *e = psf_key(t, k, 1);
    if (e) { e->isint = 0; e->max = max; snprintf(e->str, max < 1025 ? max : 1025, "%s", s); }
}
static const char *psf_gets(PsfT *t, const char *k) { Psf *e = psf_key(t, k, 0); return e && !e->isint ? e->str : ""; }
static u32 psf_geti(PsfT *t, const char *k) { Psf *e = psf_key(t, k, 0); return e && e->isint ? e->val : 0; }

static void psf_read(PsfT *t, const char *path) {
    static u8 b[65536];
    t->n = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return;
    u32 n = (u32)fread(b, 1, sizeof b - 1, f);
    fclose(f);
    b[n] = 0;
    if (n < 20 || memcmp(b, "\0PSF", 4)) return;
    u32 kt = le(b + 8, 4), dt = le(b + 12, 4), cnt = le(b + 16, 4);
    for (u32 i = 0; i < cnt && 36 + i * 16 <= n; i++) {
        u8 *e = b + 20 + i * 16;
        u32 k = kt + le(e, 2), o = dt + le(e + 12, 4), len = le(e + 4, 4);
        if (k >= n || o >= n || len > n - o) continue;
        if (e[3] == 4) psf_int(t, (char *)b + k, le(b + o, 4));
        else { char s[1025]; snprintf(s, sizeof s, "%.*s", (int)len, b + o); psf_str(t, (char *)b + k, s, le(e + 8, 4)); }
    }
}
static int psf_write(PsfT *t, const char *path) {
    u32 ks = 0, ds = 0;
    for (int i = 0; i < t->n; i++) { ks += (u32)strlen(t->e[i].key) + 1; ds += (t->e[i].max + 3) & ~3u; }
    ks = (ks + 3) & ~3u;
    u32 kt = 20 + 16 * t->n, dt = kt + ks, k = 0, o = 0;
    u8 *b = calloc(1, dt + ds);
    memcpy(b, "\0PSF\x01\x01\0\0", 8);
    ple(b + 8, kt, 4); ple(b + 12, dt, 4); ple(b + 16, t->n, 4);
    for (int i = 0; i < t->n; i++) {
        Psf *p = &t->e[i];
        u8 *e = b + 20 + 16 * i;
        ple(e, k, 2); ple(e + 2, p->isint ? 0x0404 : 0x0204, 2);
        ple(e + 4, p->isint ? 4 : (u32)strlen(p->str) + 1, 4); ple(e + 8, p->max, 4); ple(e + 12, o, 4);
        strcpy((char *)b + kt + k, p->key);
        if (p->isint) ple(b + dt + o, p->val, 4); else memcpy(b + dt + o, p->str, strlen(p->str));
        k += (u32)strlen(p->key) + 1;
        o += (p->max + 3) & ~3u;
    }
    FILE *f = fopen(path, "wb");
    int ok = f && fwrite(b, 1, dt + ds, f) == dt + ds;
    if (f && fclose(f)) ok = 0;
    free(b);
    return ok ? 0 : -1;
}

static const struct { const char *name; u32 type; } content[] = {{"ICON0.PNG", 2}, {"ICON1.PAM", 3}, {"PIC1.PNG", 4}, {"SND0.AT3", 5}};

// ---- the callback sequence shared by every call once the directory is known
static u32 run(PPUContext *c, const char *dir, u32 setbuf, u32 fstat, u32 ffile, u32 user) {
    static PsfT psf;
    static Ent ents[256];
    char root[600], path[700], p[800];
    if (!name_ok(dir, 32)) return ERR_PARAM;
    root_path(root, sizeof root);
    snprintf(path, sizeof path, "%s/%s", root, dir);
    snprintf(p, sizeof p, "%s/PARAM.SFO", path);
    psf_read(&psf, p);
    int isnew = psf.n == 0;

    // --- stat callback
    u32 cb = blk + CB, g = blk + SGET, ss = blk + SSET;
    memset(P(cb), 0, 20);
    memset(P(g), 0, 1704);
    memset(P(ss), 0, 12);
    wr32(cb + 16, user);
    wr32(g, 40 * 1024 * 1024 - 256);   // free KB
    wr32(g + 4, isnew);
    struct stat st;
    if (!isnew && !stat(path, &st)) { wr64(g + 8, st.st_atime); wr64(g + 16, st.st_mtime); wr64(g + 24, st.st_ctime); }
    wrstr(g + 32, dir);
    if (!isnew) {
        wrstr(g + 64, psf_gets(&psf, "TITLE"));
        wrstr(g + 64 + 128, psf_gets(&psf, "SUB_TITLE"));
        wrstr(g + 64 + 256, psf_gets(&psf, "DETAIL"));
        wr32(g + 64 + 1280, psf_geti(&psf, "ATTRIBUTE"));
        wr32(g + 64 + 1284, psf_geti(&psf, "PARENTAL_LEVEL"));
        const char *lp = psf_gets(&psf, "SAVEDATA_LIST_PARAM");
        memcpy(P(g + 64 + 1288), lp, strnlen(lp, 8));
    }
    u32 max = rd32(setbuf + 4), buf = rd32(setbuf + 36), cap = rd32(setbuf + 32) / 56, nf = 0, nl = 0;
    if (max > cap) max = cap;
    u64 total = 0;
    int ne = isnew ? 0 : list_dir(path, ents, 256);
    for (int i = 0; i < ne; i++) {
        if (ents[i].dir || !strcmp(ents[i].name, "PARAM.SFO")) continue;
        total += ents[i].size;
        nf++;
        if (!buf || nl >= max) continue;
        u32 e = buf + 56 * nl++, type = 1;
        char key[40];
        snprintf(key, sizeof key, "*%.30s", ents[i].name);
        if (psf_geti(&psf, key)) type = 0;
        for (int k = 0; k < 4; k++) if (!strcmp(content[k].name, ents[i].name)) type = content[k].type;
        memset(P(e), 0, 56);
        wr32(e, type);
        wr64(e + 8, ents[i].size);
        wr64(e + 16, ents[i].mtime); wr64(e + 24, ents[i].mtime); wr64(e + 32, ents[i].mtime);
        snprintf((char *)P(e + 40), 13, "%.12s", ents[i].name);
    }
    wr32(g + 1620, isnew ? 0 : (u32)(total / 1024) + 35);
    wr32(g + 1624, 35);
    wr32(g + 1628, nf);
    wr32(g + 1632, nl);
    wr32(g + 1636, buf);
    hle_call_guest(c, fstat, 3, (u64)cb, (u64)g, (u64)ss);
    s32 r = (s32)rd32(cb);
    LOGW("[save] %s: %s, %u files; stat callback %d", dir, isnew ? "no data" : "found", nf, r);
    if (r < 0) return ERR_CBRESULT;

    u32 sp = rd32(ss), mode = rd32(ss + 4) & 0xfffeffff;
    if (sp) {
        char lp[9] = "";
        memcpy(lp, P(sp + 1288), 8);
        psf_str(&psf, "TITLE", rdstr(sp), 128);
        psf_str(&psf, "SUB_TITLE", rdstr(sp + 128), 128);
        psf_str(&psf, "DETAIL", rdstr(sp + 256), 1024);
        psf_int(&psf, "ATTRIBUTE", rd32(sp + 1280));
        psf_int(&psf, "PARENTAL_LEVEL", rd32(sp + 1284));
        psf_str(&psf, "SAVEDATA_LIST_PARAM", lp, 8 + 1);
        psf_str(&psf, "CATEGORY", "SD", 4);
        psf_str(&psf, "SAVEDATA_DIRECTORY", dir, 64);
    } else if (isnew || mode == 2 || mode == 3) {
        return r > 0 ? CELL_OK : ERR_PARAM;
    }
    if (sp || mode == 2 || mode == 3) fs_mkdirs_host(path);
    if ((mode == 2 || mode == 3) && !isnew) {
        for (int i = 0; i < ne; i++) if (!ents[i].dir) { snprintf(p, sizeof p, "%s/%s", path, ents[i].name); remove(p); }
        for (int i = psf.n - 1; i >= 0; i--)
            if (psf.e[i].key[0] == '*') { memmove(&psf.e[i], &psf.e[i + 1], (psf.n - i - 1) * sizeof(Psf)); psf.n--; }
    }

    // --- file callback loop
    int dirty = sp != 0;
    u32 fg = blk + FGET, fs = blk + FSET, res = CELL_OK;
    memset(P(fg), 0, 68);
    while (r == 0 && ffile) {
        memset(P(cb), 0, 16);
        memset(P(fs), 0, 48);
        hle_call_guest(c, ffile, 3, (u64)cb, (u64)fg, (u64)fs);
        r = (s32)rd32(cb);
        if (r < 0) { LOGW("[save] file callback %d", r); res = ERR_CBRESULT; break; }
        if (r > 0) break;
        u32 op = rd32(fs), type = rd32(fs + 8), off = rd32(fs + 32), size = rd32(fs + 36), bsz = rd32(fs + 40), b = rd32(fs + 44);
        const char *nm = type >= 2 && type <= 5 ? content[type - 2].name : rd32(fs + 28) ? rdstr(rd32(fs + 28)) : "";
        if (!name_ok(nm, 14) || type > 5 || (op != 2 && (!b || size > bsz))) { LOGW("[save] bad file request op %u type %u size %u/%u", op, type, size, bsz); res = ERR_PARAM; break; }
        snprintf(p, sizeof p, "%s/%s", path, nm);
        char key[40];
        snprintf(key, sizeof key, "*%s", nm);
        u32 done = 0;
        if (op == 0) {
            FILE *f = fopen(p, "rb");
            if (!f) { LOGW("[save] %s/%s not found", dir, nm); res = ERR_FAILURE; break; }
            fseek(f, off, SEEK_SET);
            done = (u32)fread(P(b), 1, size, f);
            fclose(f);
        } else if (op == 1 || op == 3) {
            // plain write replaces the file; NOTRUNC (or an offset) keeps what is there
            FILE *f = op == 1 && !off ? fopen(p, "wb") : fopen(p, "r+b");
            if (!f) f = fopen(p, "wb");
            if (!f) { res = ERR_ACCESS; break; }
            fseek(f, off, SEEK_SET);
            done = (u32)fwrite(P(b), 1, size, f);
            if (fclose(f) || done != size) { LOGE("[save] write failed: %s", p); res = ERR_ACCESS; break; }
            if (type < 2) psf_int(&psf, key, type == 0);
            dirty = 1;
        } else if (op == 2) {
            remove(p);
            dirty = 1;
        } else { res = ERR_PARAM; break; }
        LOGW("[save] %s %s/%s offset %u: %u bytes", op == 0 ? "read" : op == 2 ? "delete" : "write", dir, nm, off, done);
        wr32(fg, done);
    }
    snprintf(p, sizeof p, "%s/PARAM.SFO", path);
    if (dirty && psf_write(&psf, p) && !res) res = ERR_ACCESS;
    return res;
}

static int sd_enter(PPUContext *c) {
    plat_mutex_lock(&sd_lock);   // callers would get BUSY on the console; waiting is friendlier
    if (!blk) blk = mem_alloc(0, 0x10000, 0x10000);
    if (!blk) { plat_mutex_unlock(&sd_lock); RET(ERR_FAILURE); return -1; }
    return 0;
}
#define LEAVE(v) do { u32 rr_ = (v); if (rr_) LOGW("[save] result 0x%x", rr_); plat_mutex_unlock(&sd_lock); RET((s32)rr_); } while (0)

// (version, dirName, errDialog, setBuf, funcStat, funcFile, container, userdata)
static void auto2(PPUContext *c) {
    u32 dir = ARG32(1), sb = ARG32(3), st = ARG32(4), fl = ARG32(5), ud = ARG32(7);
    char d[40];
    if (!dir || !sb || !st) { RET((s32)ERR_PARAM); return; }
    snprintf(d, sizeof d, "%s", rdstr(dir));
    if (sd_enter(c)) return;
    LEAVE(run(c, d, sb, st, fl, ud));
}

// (version, setList, setBuf, funcList|funcFixed, funcStat, funcFile, container, userdata)
static void pick2(PPUContext *c, int fixed, int save) {
    u32 sl = ARG32(1), sb = ARG32(2), fp = ARG32(3), st = ARG32(4), fl = ARG32(5), ud = ARG32(7);
    static Ent ents[256];
    char root[600], p[800], d[40] = "";
    if (!sl || !sb || !fp || !st) { RET((s32)ERR_PARAM); return; }
    if (sd_enter(c)) return;
    root_path(root, sizeof root);
    const char *prefix = rd32(sl + 8) ? rdstr(rd32(sl + 8)) : "";
    u32 max = rd32(sb), cap = rd32(sb + 32) / 48, buf = rd32(sb + 36), n = 0;
    if (max > cap) max = cap;
    int ne = list_dir(root, ents, 256), newest = -1;
    for (int i = 0; i < ne; i++) {
        int hit = 0;
        for (const char *q = prefix; *q && !hit;) {   // prefixes are separated by '|'
            size_t l = strcspn(q, "|");
            hit = (l && !strncmp(ents[i].name, q, l)) || (l == 1 && *q == '*');
            q += l + (q[l] != 0);
        }
        struct stat s;
        snprintf(p, sizeof p, "%s/%s/PARAM.SFO", root, ents[i].name);
        if (!hit || !ents[i].dir || strlen(ents[i].name) > 31 || stat(p, &s)) continue;
        if (newest < 0 || ents[i].mtime > ents[newest].mtime) newest = i;
        if (buf && n < max) {
            static PsfT t;
            psf_read(&t, p);
            const char *lp = psf_gets(&t, "SAVEDATA_LIST_PARAM");
            memset(P(buf + 48 * n), 0, 48);
            wrstr(buf + 48 * n, ents[i].name);
            memcpy(P(buf + 48 * n + 32), lp, strnlen(lp, 8));
            n++;
        }
    }
    u32 cb = blk + CB, g = blk + LGET, s = blk + (fixed ? FXSET : LSET);
    memset(P(cb), 0, 20);
    memset(P(g), 0, 76);
    memset(P(s), 0, 24);
    wr32(cb + 16, ud);
    wr32(g, n); wr32(g + 4, n); wr32(g + 8, buf);
    hle_call_guest(c, fp, 3, (u64)cb, (u64)g, (u64)s);
    s32 r = (s32)rd32(cb);
    if (r < 0) { LEAVE(ERR_CBRESULT); return; }
    if (r > 0) { LEAVE(CELL_OK); return; }
    u32 nm = 0;
    if (fixed) nm = rd32(s);
    else {
        u32 pos = rd32(s), nd = rd32(s + 16);
        if (save && nd && (pos == 5 || !n)) nm = rd32(nd + 4);
        else if (pos == 0 && rd32(s + 4) && *rdstr(rd32(s + 4))) nm = rd32(s + 4);
        else if (newest >= 0) snprintf(d, sizeof d, "%s", ents[newest].name);
    }
    if (nm) snprintf(d, sizeof d, "%s", rdstr(nm));
    if (!d[0]) { LEAVE(ERR_NODATA); return; }
    LEAVE(run(c, d, sb, st, fl, ud));
}
static void fixed_load2(PPUContext *c) { pick2(c, 1, 0); }
static void fixed_save2(PPUContext *c) { pick2(c, 1, 1); }
static void list_load2(PPUContext *c) { pick2(c, 0, 0); }
static void list_save2(PPUContext *c) { pick2(c, 0, 1); }

void savedata_register(void) {
    plat_mutex_init(&sd_lock);
    hle_def("cellSaveDataAutoLoad2", auto2);
    hle_def("cellSaveDataAutoSave2", auto2);
    hle_def("cellSaveDataFixedLoad2", fixed_load2);
    hle_def("cellSaveDataFixedSave2", fixed_save2);
    hle_def("cellSaveDataListLoad2", list_load2);
    hle_def("cellSaveDataListSave2", list_save2);
}
