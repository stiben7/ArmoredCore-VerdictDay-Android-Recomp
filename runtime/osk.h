// On-screen keyboard: hle.c asks the platform for text, the platform answers with osk_done (any thread).
#pragma once
#include <stdint.h>
#define OSK_MAX 512
void osk_open(const uint16_t *title, const uint16_t *init, int limit);   // zero-terminated UTF-16, host byte order
void osk_close(void);                                                    // the game aborts the dialog
void osk_done(int cancelled, const uint16_t *text, int len);
