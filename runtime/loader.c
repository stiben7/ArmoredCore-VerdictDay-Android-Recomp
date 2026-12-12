// ELF loader: maps the decrypted EBOOT into guest memory, reads process params and TLS,
// and points every import stub at an HLE function descriptor.
#include "rt.h"
#include <stdlib.h>

u32 g_proc_sdk_version, g_proc_stacksize = 0x100000, g_proc_malloc_pagesize = 0x100000;
static s32 g_proc_prio = 1001;

typedef struct { const char *module; u32 fnid; const char *name; } NidEntry;
static const NidEntry nid_table[] = {
#include "nids.inc"
};

// import index -> name
#define MAX_IMPORTS 1024
const char *g_import_name[MAX_IMPORTS];
const char *g_import_module[MAX_IMPORTS];
u32 g_import_fnid[MAX_IMPORTS];
int g_import_count;

static const char *nid_name(const char *mod, u32 fnid) {
    for (size_t i = 0; i < sizeof nid_table / sizeof nid_table[0]; i++)
        if (nid_table[i].fnid == fnid && !strcmp(nid_table[i].module, mod)) return nid_table[i].name;
    return NULL;
}

u32 hle_make_opd(u32 code, u32 toc) {
    static u32 next = HLE_OPD_BASE + 0x10000;  // first 64 KB: import descriptors
    u32 a = next;
    next += 8;
    wr32(a, code);
    wr32(a + 4, toc);
    return a;
}

static void load_imports(u32 stub_start, u32 stub_end) {
    for (u32 p = stub_start; p < stub_end;) {
        u32 sz = rd8(p);
        u16 nfunc = rd16(p + 6), nvar = rd16(p + 8);
        u32 name_va = rd32(p + 0x10), fnid_va = rd32(p + 0x14), stub_va = rd32(p + 0x18);
        const char *mod = rdstr(name_va);
        for (u32 k = 0; k < nfunc; k++) {
            if (g_import_count >= MAX_IMPORTS) rt_fatal("too many imports");
            int i = g_import_count++;
            u32 fnid = rd32(fnid_va + 4 * k);
            const char *nm = nid_name(mod, fnid);
            if (!nm) {
                char *b = malloc(64);
                snprintf(b, 64, "%s_%08X", mod, fnid);
                nm = b;
            }
            g_import_name[i] = nm;
            g_import_module[i] = mod;
            g_import_fnid[i] = fnid;
            u32 opd = HLE_OPD_BASE + 8 * i;
            wr32(opd, HLE_CODE_BASE + 4 * i);
            wr32(opd + 4, 0);
            wr32(stub_va + 4 * k, opd);
        }
        if (nvar) LOGW("[loader] %s imports %u variables (ignored)", mod, nvar);
        p += sz ? sz : 0x2C;
    }
    LOGI("[loader] %d imported functions", g_import_count);
}

u32 g_entry_opd;

void load_elf(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) rt_fatal("cannot open %s", path);
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    u8 *d = malloc(n);
    if (fread(d, 1, n, f) != (size_t)n) rt_fatal("read %s", path);
    fclose(f);
#define B16(o) (u16)((d[o] << 8) | d[(o) + 1])
#define B32(o) (((u32)d[o] << 24) | ((u32)d[(o) + 1] << 16) | ((u32)d[(o) + 2] << 8) | d[(o) + 3])
#define B64(o) (((u64)B32(o) << 32) | B32((o) + 4))
    if (B32(0) != 0x7F454C46) rt_fatal("%s is not an ELF (decrypt it with tools/unself.py)", path);
    u64 entry = B64(0x18), phoff = B64(0x20);
    u16 phnum = B16(0x38);
    u32 prx_param = 0;
    for (u16 i = 0; i < phnum; i++) {
        u32 o = (u32)phoff + i * 56;
        u32 type = B32(o);
        u64 off = B64(o + 8), va = B64(o + 16), fsz = B64(o + 32), msz = B64(o + 40);
        if (type == 1 && msz) {
            mem_commit((u32)va, (u32)msz);
            memcpy(G + va, d + off, fsz);
            memset(G + va + fsz, 0, msz - fsz);
            LOGI("[loader] LOAD 0x%08x +0x%x", (u32)va, (u32)msz);
        } else if (type == 7) {
            g_tls_image = (u32)va; g_tls_filesz = (u32)fsz; g_tls_memsz = (u32)msz;
        } else if (type == 0x60000001 && fsz >= 0x20) {
            g_proc_sdk_version = B32(off + 12);
            g_proc_prio = (s32)B32(off + 16);
            g_proc_stacksize = B32(off + 20);
            g_proc_malloc_pagesize = B32(off + 24);
        } else if (type == 0x60000002) {
            prx_param = (u32)va;
        }
    }
    free(d);
    switch (g_proc_stacksize) {  // SYS_PROCESS_PRIMARY_STACK_SIZE_* codes
    case 0x10: g_proc_stacksize = 32 << 10; break;
    case 0x20: g_proc_stacksize = 64 << 10; break;
    case 0x30: g_proc_stacksize = 96 << 10; break;
    case 0x40: g_proc_stacksize = 128 << 10; break;
    case 0x50: g_proc_stacksize = 256 << 10; break;
    case 0x60: g_proc_stacksize = 512 << 10; break;
    case 0x70: g_proc_stacksize = 1 << 20; break;
    default: if (g_proc_stacksize < 0x10000 || g_proc_stacksize > 0x100000) g_proc_stacksize = 0x100000;
    }
    LOGI("[loader] sdk 0x%x prio %d stack 0x%x malloc page 0x%x tls 0x%x/%x/%x", g_proc_sdk_version, g_proc_prio,
         g_proc_stacksize, g_proc_malloc_pagesize, g_tls_image, g_tls_filesz, g_tls_memsz);
    mem_commit(HLE_OPD_BASE, 0x20000);
    if (prx_param) load_imports(rd32(prx_param + 24), rd32(prx_param + 28));
    g_entry_opd = (u32)entry;
}
