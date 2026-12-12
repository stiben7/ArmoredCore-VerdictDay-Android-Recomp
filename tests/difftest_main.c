// Host side of the differential test: runs recompiled leaf functions on cases written by
// tests/difftest.py and writes resulting state for comparison with Unicorn.
// usage: difftest.exe EBOOT.elf cases.bin results.bin
#include "ppu.h"
#include <stdio.h>
#include <stdlib.h>
#include <windows.h>

extern const u32 ppu_func_addr[];
extern const ppu_fn ppu_func_ptr[];
extern const u32 ppu_func_count;

#define STACK_BASE 0x30000000u
#define STACK_SIZE 0x10000u
#define SCR_BASE   0x40000000u
#define SCR_SIZE   0x100000u

typedef struct { u32 va, size; u8 *init; } Region;
static Region regs[8];
static int nregs;

static void map(u32 va, u32 size) {
    if (!VirtualAlloc(G + va, size, MEM_COMMIT, PAGE_READWRITE)) { fprintf(stderr, "commit %x failed\n", va); exit(1); }
}

static u32 crc_tab[256];
static u64 fnv(const u8 *p, size_t n) {  // CRC-32 (zlib), widened to 64 bits
    if (!crc_tab[1]) for (u32 i = 0; i < 256; i++) { u32 c = i; for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1; crc_tab[i] = c; }
    u32 c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) c = crc_tab[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

static ppu_fn lookup(u32 addr) {
    for (u32 i = 0; i < ppu_func_count; i++) if (ppu_func_addr[i] == addr) return ppu_func_ptr[i];
    return NULL;
}

// The recompiled leaf functions call none of these; they only satisfy the linker.
void ppu_syscall(PPUContext *c) { exit(3); }

int main(int argc, char **argv) {
    G = VirtualAlloc(NULL, 0x100000000ull, MEM_RESERVE, PAGE_NOACCESS);
    FILE *f = fopen(argv[1], "rb");
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    u8 *elf = malloc(n); fread(elf, 1, n, f); fclose(f);
    // ELF64 BE program headers: load PT_LOAD segments, whole memsz, as resettable regions
    u64 phoff = __builtin_bswap64(*(u64 *)(elf + 0x20));
    u16 phnum = __builtin_bswap16(*(u16 *)(elf + 0x38));
    for (int i = 0; i < phnum; i++) {
        u8 *p = elf + phoff + i * 0x38;
        if (__builtin_bswap32(*(u32 *)p) != 1) continue;
        u64 off = __builtin_bswap64(*(u64 *)(p + 8)), va = __builtin_bswap64(*(u64 *)(p + 16));
        u64 fsz = __builtin_bswap64(*(u64 *)(p + 32)), msz = __builtin_bswap64(*(u64 *)(p + 40));
        if (!msz) continue;
        u32 lo = (u32)va & ~0xFFFu, hi = ((u32)(va + msz) + 0xFFF) & ~0xFFFu;
        map(lo, hi - lo);
        memcpy(G + va, elf + off, fsz);
        regs[nregs].va = lo; regs[nregs].size = hi - lo;
        regs[nregs].init = malloc(hi - lo); memcpy(regs[nregs].init, G + lo, hi - lo); nregs++;
    }
    map(STACK_BASE, STACK_SIZE);
    map(SCR_BASE, SCR_SIZE);
    u8 *scr_init = malloc(SCR_SIZE);
    FILE *cf = fopen(argv[2], "rb"), *rf = fopen(argv[3], "wb");
    fread(scr_init, 1, SCR_SIZE, cf);
    for (;;) {
        u32 fa;
        if (fread(&fa, 4, 1, cf) != 1) break;
        PPUContext c; memset(&c, 0, sizeof c);
        fread(c.r, 8, 32, cf);
        fread(c.f, 8, 32, cf);
        for (int i = 0; i < 32; i++) { u8 be[16]; fread(be, 1, 16, cf); for (int k = 0; k < 16; k++) c.v[i].u8[15 - k] = be[k]; }
        u32 cr; fread(&cr, 4, 1, cf); cr_set(&c, cr, 0xFF);
        fread(&c.xer_ca, 1, 1, cf);
        fread(&c.lr, 8, 1, cf);
        fread(&c.ctr, 8, 1, cf);
        for (int i = 0; i < nregs; i++) memcpy(G + regs[i].va, regs[i].init, regs[i].size);
        memset(G + STACK_BASE, 0, STACK_SIZE);
        memcpy(G + SCR_BASE, scr_init, SCR_SIZE);
        ppu_fn fn = lookup(fa);
        if (!fn) { fprintf(stderr, "no function %x\n", fa); return 2; }
        fn(&c);
        fwrite(&fa, 4, 1, rf);
        fwrite(c.r, 8, 32, rf);
        fwrite(c.f, 8, 32, rf);
        for (int i = 0; i < 32; i++) { u8 be[16]; for (int k = 0; k < 16; k++) be[k] = c.v[i].u8[15 - k]; fwrite(be, 1, 16, rf); }
        cr = cr_get(&c); fwrite(&cr, 4, 1, rf);
        fwrite(&c.xer_ca, 1, 1, rf);
        fwrite(&c.ctr, 8, 1, rf);
        // page hashes of every writable region
        for (int i = 0; i < nregs; i++)
            for (u32 o = 0; o < regs[i].size; o += 0x1000) { u64 h = fnv(G + regs[i].va + o, 0x1000); fwrite(&h, 8, 1, rf); }
        for (u32 o = 0; o < STACK_SIZE; o += 0x1000) { u64 h = fnv(G + STACK_BASE + o, 0x1000); fwrite(&h, 8, 1, rf); }
        for (u32 o = 0; o < SCR_SIZE; o += 0x1000) { u64 h = fnv(G + SCR_BASE + o, 0x1000); fwrite(&h, 8, 1, rf); }
        if (getenv("DT_DUMP")) { FILE *d = fopen(getenv("DT_DUMP"), "wb"); fwrite(G + SCR_BASE, 1, SCR_SIZE, d); fwrite(G + STACK_BASE, 1, STACK_SIZE, d); fclose(d); }
        fflush(rf);
    }
    fclose(rf);
    return 0;
}
