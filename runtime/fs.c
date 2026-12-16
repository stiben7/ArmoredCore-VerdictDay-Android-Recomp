// File system: PS3 paths (/dev_bdvd, /app_home, /dev_hdd0, /dev_hdd1) mapped to host folders.
#include "rt.h"
#include <stdlib.h>
#include <errno.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#define fseeko _fseeki64
#define ftello _ftelli64
#define mkdir_host(p) _mkdir(p)
#define stat _stat64  // files over 2 GB (the main .bdt archive is 5.5 GB)
#else
#include <dirent.h>
#include <unistd.h>
#define mkdir_host(p) mkdir(p, 0777)
#endif

char g_disc_root[512];
char g_hdd_root[512];
char g_sdata_root[512];  // decrypted copies of the disc's .sdat files (tools/unsdat.py --tree)

static int ends_with_sdat(const char *s) {
    size_t l = strlen(s);
    return l > 5 && (!strcmp(s + l - 5, ".sdat") || !strcmp(s + l - 5, ".SDAT"));
}

int path_to_host(const char *g, char *out, size_t n) {
    const char *rest = NULL, *root = NULL;
    char tmp[600];
    if (!strncmp(g, "/dev_bdvd", 9)) { root = g_disc_root; rest = g + 9; }
    else if (!strncmp(g, "/app_home", 9)) { snprintf(tmp, sizeof tmp, "%s/PS3_GAME/USRDIR", g_disc_root); root = tmp; rest = g + 9; }
    else if (!strncmp(g, "/host_root", 10)) { root = g_disc_root; rest = g + 10; }
    else if (!strncmp(g, "/dev_hdd0", 9)) { root = g_hdd_root; rest = g + 9; }
    else if (!strncmp(g, "/dev_hdd1", 9)) { snprintf(tmp, sizeof tmp, "%s/../hdd1", g_hdd_root); root = tmp; rest = g + 9; }
    else if (!strncmp(g, "/dev_flash/", 11)) { snprintf(tmp, sizeof tmp, "%s/../flash", g_hdd_root); root = tmp; rest = g; }   // firmware files: tools/unpup.py
    else { LOGW("[fs] unmapped path %s", g); return -1; }
    if (ends_with_sdat(g) && g_sdata_root[0] && (root == g_disc_root || !strncmp(g, "/app_home", 9))) {
        // read the decrypted copy instead of the encrypted disc file
        snprintf(out, n, "%s%s%s", g_sdata_root, !strncmp(g, "/app_home", 9) ? "/PS3_GAME/USRDIR" : "", rest);
        return 0;
    }
    snprintf(out, n, "%s%s", root, rest);
    return 0;
}

// Instant install. The HDD install only copies USRDIR/bind/* from the disc, unchanged (5.5 GB), to get around the PS3's
// slow Blu-ray drive. Instead, an installed file that is not on the HDD is read from the disc copy. The game copies even
// if the files are already there, so while it does, writes to the installed file are dropped and the disc handle it
// copies from skips its reads. ACVD_REAL_INSTALL=1 restores the real copy.
static int disc_original(const char *g, char *d, size_t n) {   // host path of the disc file an installed file copies
    static int real = -1;
    if (real < 0) real = getenv("ACVD_REAL_INSTALL") != NULL;
    if (real || strncmp(g, "/dev_hdd0/game/", 15)) return 0;
    const char *rest = strstr(g, "/USRDIR/bind/");
    if (!rest || !rest[13] || strstr(rest, "..")) return 0;
    struct stat st;
    snprintf(d, n, "%s/PS3_GAME%s", g_disc_root, rest);
    return !stat(d, &st) && !(st.st_mode & S_IFDIR);
}
static void installed_from_disc(const char *g, char *h, size_t n) {
    struct stat st;
    char d[600];
    if (strncmp(g, "/dev_hdd0/", 10) || !stat(h, &st)) return;
    if (disc_original(g, d, sizeof d)) snprintf(h, n, "%s", d);
}

typedef struct Fd { FILE *f; int is_dir; char path[600];
    int sink;            // install target: writes are dropped
    struct Fd *src;      // sink only: the disc handle being copied from
    volatile int skip;   // reads only move the position (contents are about to be dropped)
    u64 serial;
#ifdef _WIN32
    HANDLE dh; WIN32_FIND_DATAA fd; int first;
#else
    DIR *d;
#endif
} Fd;
#define MAX_FD 256
static Fd *fds[MAX_FD];
static plat_mutex fslock;
static int fsinit;
static void fs_init(void) { if (!fsinit) { plat_mutex_init(&fslock); fsinit = 1; } }

static s32 fd_new(Fd *f) {
    fs_init();
    plat_mutex_lock(&fslock);
    for (s32 i = 3; i < MAX_FD; i++) if (!fds[i]) { fds[i] = f; plat_mutex_unlock(&fslock); return i; }
    plat_mutex_unlock(&fslock);
    return -1;
}
static Fd *fd_get(s32 fd) { return (fd >= 3 && fd < MAX_FD) ? fds[fd] : NULL; }

static u64 fd_serial;
static int path_same(const char *a, const char *b) {   // equal, ignoring doubled slashes
    for (;; a++, b++) {
        while (*a == '/' && a[1] == '/') a++;
        while (*b == '/' && b[1] == '/') b++;
        if (*a != *b) return 0;
        if (!*a) return 1;
    }
}

// open an install target as a sink, paired with the most recent handle on the disc original
static s32 open_sink(const char *path, const char *disc, s32 *fd) {
    FILE *f = fopen(disc, "rb");
    if (!f) return -1;
    Fd *e = calloc(1, sizeof *e);
    e->f = f;
    e->sink = 1;
    snprintf(e->path, sizeof e->path, "%s", disc);
    fs_init();
    plat_mutex_lock(&fslock);
    for (int i = 3; i < MAX_FD; i++)
        if (fds[i] && fds[i]->f && !fds[i]->sink && path_same(fds[i]->path, disc) && (!e->src || fds[i]->serial > e->src->serial)) e->src = fds[i];
    if (e->src) e->src->skip = 1;
    plat_mutex_unlock(&fslock);
    *fd = fd_new(e);
    LOGW("[fs] instant install: %s stays on the disc%s", path, e->src ? "" : " (copy source not found)");
    return CELL_OK;
}

static s32 errno_to_cell(void) {
    switch (errno) {
    case ENOENT: return CELL_ENOENT;
    case EEXIST: return CELL_EEXIST;
    case EISDIR: return CELL_EISDIR;
    case ENOTDIR: return CELL_ENOTDIR;
    case EACCES: return CELL_EPERM;
    default: return CELL_EIO;
    }
}

static int host_is_dir(const char *h) {
    struct stat st;
    return !stat(h, &st) && (st.st_mode & S_IFDIR);
}

// flags: O_RDONLY 0, O_WRONLY 1, O_RDWR 2, O_CREAT 0100, O_EXCL 0200, O_TRUNC 01000, O_APPEND 02000
s32 fs_open(const char *path, s32 flags, s32 *fd) {
    char h[600];
    if (path_to_host(path, h, sizeof h)) return CELL_ENOENT;
    char d[600];
    if ((flags & 3) == 0) installed_from_disc(path, h, sizeof h);
    else if ((flags & 01100) && disc_original(path, d, sizeof d)) {
        remove(h);   // an older or partial real copy would otherwise shadow the disc file
        if (open_sink(path, d, fd) == CELL_OK) return CELL_OK;
    }
    if (host_is_dir(h)) return CELL_EISDIR;
    int acc = flags & 3, creat = flags & 0100, excl = flags & 0200, trunc = flags & 01000, app = flags & 02000;
    struct stat st;
    int exists = !stat(h, &st);
    if (excl && creat && exists) return CELL_EEXIST;
    if (!exists && !creat) { LOGI("[fs] open %s: not found", path); return CELL_ENOENT; }
    const char *mode = acc == 0 ? "rb" : (trunc || !exists) ? (acc == 1 ? "wb" : "w+b") : app ? "ab" : "r+b";
    FILE *f = fopen(h, mode);
    if (!f) { LOGW("[fs] open %s (%s) failed", path, h); return errno_to_cell(); }
    fs_init();
    Fd *e = calloc(1, sizeof *e);
    e->f = f;
    snprintf(e->path, sizeof e->path, "%s", h);
    plat_mutex_lock(&fslock);
    e->serial = ++fd_serial;
    plat_mutex_unlock(&fslock);
    *fd = fd_new(e);
    LOGI("[fs] open %s flags 0%o -> fd %d", path, flags, *fd);
    return CELL_OK;
}

s32 fs_read(s32 fd, u32 buf, u64 n, u64 *done) {
    Fd *e = fd_get(fd);
    if (!e || !e->f) return CELL_EBADF;
    mem_commit(buf, (u32)n);
    if (e->skip) {
        struct stat st;
        u64 pos = (u64)ftello(e->f);
        if (stat(e->path, &st)) return CELL_EIO;
        *done = pos >= (u64)st.st_size ? 0 : (u64)st.st_size - pos < n ? (u64)st.st_size - pos : n;
        return fseeko(e->f, (s64)(pos + *done), SEEK_SET) ? CELL_EIO : CELL_OK;
    }
    *done = fread(G + buf, 1, n, e->f);
    return CELL_OK;
}
s32 fs_write(s32 fd, u32 buf, u64 n, u64 *done) {
    Fd *e = fd_get(fd);
    if (!e || !e->f) return CELL_EBADF;
    if (e->sink) { *done = n; return fseeko(e->f, (s64)n, SEEK_CUR) ? CELL_EIO : CELL_OK; }
    *done = fwrite(G + buf, 1, n, e->f);
    return CELL_OK;
}
s32 fs_close(s32 fd) {
    Fd *e = fd_get(fd);
    if (!e) return CELL_EBADF;
    plat_mutex_lock(&fslock);
    if (e->sink && e->src) e->src->skip = 0;
    for (int i = 3; i < MAX_FD; i++) if (fds[i] && fds[i]->src == e) fds[i]->src = NULL;
    plat_mutex_unlock(&fslock);
    if (e->f) fclose(e->f);
#ifdef _WIN32
    if (e->is_dir && e->dh != INVALID_HANDLE_VALUE) FindClose(e->dh);
#else
    if (e->d) closedir(e->d);
#endif
    plat_mutex_lock(&fslock);
    fds[fd] = NULL;
    plat_mutex_unlock(&fslock);
    free(e);
    return CELL_OK;
}
s32 fs_lseek(s32 fd, s64 off, s32 whence, u64 *pos) {
    Fd *e = fd_get(fd);
    if (!e || !e->f) return CELL_EBADF;
    if (fseeko(e->f, off, whence)) return CELL_EINVAL;
    *pos = (u64)ftello(e->f);
    return CELL_OK;
}
s32 fs_rename(const char *a, const char *b) {
    char ha[600], hb[600];
    if (path_to_host(a, ha, sizeof ha) || path_to_host(b, hb, sizeof hb)) return CELL_ENOENT;
    return rename(ha, hb) ? errno_to_cell() : CELL_OK;
}
s32 fs_unlink(const char *p) {
    char h[600];
    if (path_to_host(p, h, sizeof h)) return CELL_ENOENT;
    return remove(h) ? errno_to_cell() : CELL_OK;
}
s32 fs_mkdir(const char *p) {
    char h[600];
    if (path_to_host(p, h, sizeof h)) return CELL_ENOENT;
    if (host_is_dir(h)) return CELL_EEXIST;
    return mkdir_host(h) ? errno_to_cell() : CELL_OK;
}
void fs_mkdirs_host(const char *h) {
    char t[600];
    snprintf(t, sizeof t, "%s", h);
    for (char *p = t + 1; *p; p++) if (*p == '/' || *p == '\\') { char c = *p; *p = 0; mkdir_host(t); *p = c; }
    mkdir_host(t);
}
s32 fs_rmdir(const char *p) {
    char h[600];
    if (path_to_host(p, h, sizeof h)) return CELL_ENOENT;
#ifdef _WIN32
    return _rmdir(h) ? errno_to_cell() : CELL_OK;
#else
    return rmdir(h) ? errno_to_cell() : CELL_OK;
#endif
}
s32 fs_ftruncate(s32 fd, u64 size) {
    Fd *e = fd_get(fd);
    if (!e || !e->f) return CELL_EBADF;
    if (e->sink) return CELL_OK;
    fflush(e->f);
#ifdef _WIN32
    return _chsize_s(_fileno(e->f), (s64)size) ? CELL_EIO : CELL_OK;
#else
    return ftruncate(fileno(e->f), (off_t)size) ? CELL_EIO : CELL_OK;
#endif
}

// CellFsStat (0x34 bytes, 64-bit fields only 4-byte aligned): s32 mode, uid, gid; s64 atime @0x0C, mtime @0x14,
// ctime @0x1C; u64 size @0x24; u64 blksize @0x2C
static void put_stat(u32 sb, struct stat *st) {
    int dir = (st->st_mode & S_IFDIR) != 0;
    memset(G + sb, 0, 0x34);
    wr32(sb, dir ? 040777 : 0100666);
    wr64(sb + 0x0C, (u64)st->st_atime);
    wr64(sb + 0x14, (u64)st->st_mtime);
    wr64(sb + 0x1C, (u64)st->st_ctime);
    wr64(sb + 0x24, dir ? 4096 : (u64)st->st_size);
    wr64(sb + 0x2C, 4096);
}
s32 fs_stat(const char *p, u32 sb) {
    char h[600];
    struct stat st;
    if (path_to_host(p, h, sizeof h)) return CELL_ENOENT;
    size_t l = strlen(h);
    while (l > 1 && (h[l - 1] == '/' || h[l - 1] == '\\')) h[--l] = 0;
    installed_from_disc(p, h, sizeof h);
    if (stat(h, &st)) { LOGI("[fs] stat %s: not found", p); return CELL_ENOENT; }
    put_stat(sb, &st);
    return CELL_OK;
}
s32 fs_fstat(s32 fd, u32 sb) {
    Fd *e = fd_get(fd);
    struct stat st;
    if (!e) return CELL_EBADF;
    if (stat(e->path, &st)) return CELL_EIO;
    put_stat(sb, &st);
    return CELL_OK;
}

s32 fs_opendir(const char *p, s32 *fd) {
    char h[600];
    if (path_to_host(p, h, sizeof h)) return CELL_ENOENT;
    if (!host_is_dir(h)) return CELL_ENOENT;
    Fd *e = calloc(1, sizeof *e);
    e->is_dir = 1;
    snprintf(e->path, sizeof e->path, "%s", h);
#ifdef _WIN32
    char pat[620];
    snprintf(pat, sizeof pat, "%s/*", h);
    e->dh = FindFirstFileA(pat, &e->fd);
    e->first = 1;
#else
    e->d = opendir(h);
#endif
    *fd = fd_new(e);
    return CELL_OK;
}
// CellFsDirent: u8 d_type (1 dir, 2 file), u8 d_namlen, char d_name[256]
s32 fs_readdir(s32 fd, u32 ent, u64 *nread) {
    Fd *e = fd_get(fd);
    if (!e || !e->is_dir) return CELL_EBADF;
    const char *name = NULL;
    int isdir = 0;
#ifdef _WIN32
    if (e->dh != INVALID_HANDLE_VALUE && (e->first || FindNextFileA(e->dh, &e->fd))) {
        e->first = 0;
        name = e->fd.cFileName;
        isdir = (e->fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    }
#else
    struct dirent *d = e->d ? readdir(e->d) : NULL;
    if (d) { name = d->d_name; isdir = d->d_type == DT_DIR; }
#endif
    if (!name) { *nread = 0; return CELL_OK; }
    size_t l = strlen(name);
    if (l > 255) l = 255;
    wr8(ent, isdir ? 1 : 2);
    wr8(ent + 1, (u8)l);
    memcpy(G + ent + 2, name, l);
    wr8(ent + 2 + l, 0);
    *nread = 0x102;
    return CELL_OK;
}

u64 fs_free_kb(void) { return 40ull << 20; }
