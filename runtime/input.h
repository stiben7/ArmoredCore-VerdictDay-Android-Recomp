// Host input -> PS3 pad state.
#pragma once
#include <stdint.h>

// digital bits, as in CellPadData button[2] (low byte) and button[3] (high byte << 8)
enum {
    PAD_SELECT = 0x0001, PAD_L3 = 0x0002, PAD_R3 = 0x0004, PAD_START = 0x0008,
    PAD_UP = 0x0010, PAD_RIGHT = 0x0020, PAD_DOWN = 0x0040, PAD_LEFT = 0x0080,
    PAD_L2 = 0x0100, PAD_R2 = 0x0200, PAD_L1 = 0x0400, PAD_R1 = 0x0800,
    PAD_TRIANGLE = 0x1000, PAD_CIRCLE = 0x2000, PAD_CROSS = 0x4000, PAD_SQUARE = 0x8000,
};

typedef struct {
    int connected;
    uint16_t buttons;            // PAD_* bits
    uint8_t lx, ly, rx, ry;      // 0..255, 128 = centre, y down = 255
    uint8_t l2, r2;              // analog triggers 0..255
} PadState;

void input_poll(int port, PadState *s);
void input_feed(const PadState *s);   // Android: latest gamepad state from the activity
void input_ctl_init(void);            // debug commands from the ACVD_CTL file
