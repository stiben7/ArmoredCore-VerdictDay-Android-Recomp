// Entry point: acvd <EBOOT.elf> <disc folder> [hdd folder]
// Loads the decrypted executable, resolves imports to HLE and runs the game's main thread.
#include "rt.h"
#include "input.h"
#include <stdlib.h>

void hle_init(void);

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s <EBOOT.elf> <disc folder containing PS3_GAME> [hdd0 folder] [decrypted sdata folder]\n", argv[0]);
        return 1;
    }
    const char *lv = getenv("ACVD_LOG");
    if (lv) g_log_level = atoi(lv);
    snprintf(g_disc_root, sizeof g_disc_root, "%s", argv[2]);
    snprintf(g_hdd_root, sizeof g_hdd_root, "%s", argc > 3 ? argv[3] : "hdd0");
    snprintf(g_sdata_root, sizeof g_sdata_root, "%s", argc > 4 ? argv[4] : "sdata");
    mem_init();
    load_elf(argv[1]);
    hle_init();
    input_ctl_init();
    LOGW("[main] starting game, entry descriptor 0x%x", g_entry_opd);
    // r3..r10: argc, argv, envp, envc, thread id, TLS address, TLS file size, TLS memory size
    u64 args[8] = {0, 0, 0, 0, 0, g_tls_image, g_tls_filesz, g_tls_memsz};
    thread_run_main(g_entry_opd, rd32(g_entry_opd + 4), args, 8);
    return 0;
}
