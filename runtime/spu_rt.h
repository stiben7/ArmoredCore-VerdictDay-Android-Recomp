// SPU runtime: compiled image table, SPU threads (local store + MFC channels).
#pragma once
#include "spu.h"
#include "platform.h"
#include <setjmp.h>

typedef struct {
    const char *name;
    u32 lo, hi, entry;        // text range and entry point as linked
    const u8 *text;           // text bytes, to recognise the image in local store
    void (*fn)(SPUContext *);
} SPUImage;

extern const SPUImage spu_images[];
extern const int spu_image_count;

typedef struct SPUThread SPUThread;
struct SPUThread {
    SPUContext ctx;
    const SPUImage *img;
    struct { const SPUImage *img; u32 base; } mod[8];   // position-independent modules last found in LS
    u32 mod_next;
    char name[48];
    // MFC
    u32 mfc_lsa, mfc_eah, mfc_eal, mfc_size, mfc_tag;
    u32 tag_mask, atomic_stat;
    u32 mfc_count, mfc_last;  // for spu_dump_all
    u32 rsv_addr;             // getllar reservation: line address | 1 (0 = none)
    u32 rsv_ver;              // version of that line (ppu.h line_ver)
    u8 rsv_data[128];
    // events / mailboxes
    u32 event_mask, out_mbox, in_mbox[4], in_mbox_n;
    // owner hooks: syscall at a magic LS address, stop-and-signal
    u32 syscall_addr;
    int kernel;                                // any branch below 0xA00 (the SPURS kernel) is a syscall
    int (*on_syscall)(SPUThread *t);           // nonzero ends the thread; else continues at $lr
    int (*on_stop)(SPUThread *t, u32 code);    // nonzero ends the thread
    void *owner;
    int done;
    jmp_buf exit_jb;
};

SPUThread *spu_thread_new(const char *name);
void spu_thread_free(SPUThread *t);
int  spu_load_elf(SPUThread *t, u32 ea_elf, u32 *entry);   // copies PT_LOAD segments into LS, finds the image
int  spu_find_image(SPUThread *t, u32 ls);                 // image already in LS, loaded at `ls`
void spu_run(SPUThread *t, u32 pc);                         // runs until exit / stop
_Noreturn void spu_thread_exit(SPUThread *t);
void spu_dump_all(const char *dir);
void spu_line_lock(void);       // PPU-side HLE that updates a 128-byte line SPU code handles with getllar/putllc
void spu_line_unlock(void);
extern u32 spu_watch_line;                                 // a putllc to this line calls spu_watch_cb
extern void (*spu_watch_cb)(void);
void spu_port_connect(u32 port, u32 queue);                  // SPU thread event port -> lv2 event queue
void spu_port_disconnect(u32 port);
int  spu_port_free(u32 port);
