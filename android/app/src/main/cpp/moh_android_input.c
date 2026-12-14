/*
 * moh_android_input.c -- Android pad-state injection for the MOH port.
 * See moh_android_input.h. Own code (not copied from any third-party port).
 */
#include "moh_android_input.h"

#include <pthread.h>
#include <string.h>
#include <stdio.h>

extern void moh_android_log(const char *message);

static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static XBOX_GAMEPAD s_pad;
static int s_present;
static uint32_t s_packet;
/* Lote E: guest poll vs delivery. merge() runs on every guest poll of
 * port 0 (USB interrupt report via usb_gamepad_report, or the kernel
 * XInput ordinal -- both funnel into xbox_InputGetState). The old
 * "guest read" log only fired when a button was contributed, so zero
 * lines could not distinguish "guest never polls" (frozen before the
 * title) from "polls at rest". Count both, log the first poll. */
static uint64_t s_reads, s_delivered;

void moh_android_pad_set(uint16_t buttons, const uint8_t analog[8],
                         int16_t lx, int16_t ly, int16_t rx, int16_t ry)
{
    pthread_mutex_lock(&s_lock);
    s_pad.wButtons = buttons;
    if (analog)
        memcpy(s_pad.bAnalogButtons, analog, sizeof s_pad.bAnalogButtons);
    s_pad.sThumbLX = lx;
    s_pad.sThumbLY = ly;
    s_pad.sThumbRX = rx;
    s_pad.sThumbRY = ry;
    s_present = 1;
    s_packet++;
    pthread_mutex_unlock(&s_lock);
    /* Lote D: name every button edge (touch/autopilot -> native) so the
     * log proves whether Start ever arrived; guest delivery is counted
     * in moh_android_pad_merge below. */
    {
        static uint16_t last_buttons;
        static uint8_t last_analog[8];
        if (buttons != last_buttons ||
            (analog && memcmp(analog, last_analog, 8) != 0)) {
            char line[160];
            snprintf(line, sizeof(line),
                     "[PAD] set buttons=0x%04X A=%u B=%u X=%u Y=%u LT=%u RT=%u",
                     buttons, analog ? analog[0] : 0, analog ? analog[1] : 0,
                     analog ? analog[2] : 0, analog ? analog[3] : 0,
                     analog ? analog[6] : 0, analog ? analog[7] : 0);
            moh_android_log(line);
            last_buttons = buttons;
            if (analog) memcpy(last_analog, analog, 8);
        }
    }
}

void moh_android_pad_clear(void)
{
    pthread_mutex_lock(&s_lock);
    memset(&s_pad, 0, sizeof s_pad);
    s_present = 0;
    pthread_mutex_unlock(&s_lock);
}

int moh_android_pad_present(void)
{
    int present;
    pthread_mutex_lock(&s_lock);
    present = s_present;
    pthread_mutex_unlock(&s_lock);
    return present;
}

static int stick_mag_sq(int16_t x, int16_t y)
{
    int ix = (int)x, iy = (int)y;
    return ix * ix + iy * iy;
}

void moh_android_pad_stats(uint64_t *reads, uint64_t *delivered)
{
    if (reads) *reads = __atomic_load_n(&s_reads, __ATOMIC_RELAXED);
    if (delivered) *delivered = __atomic_load_n(&s_delivered, __ATOMIC_RELAXED);
}

void moh_android_pad_merge(XBOX_INPUT_STATE *state)
{
    XBOX_GAMEPAD snap;
    int present, contributed = 0;

    if (!state)
        return;
    if (__atomic_add_fetch(&s_reads, 1, __ATOMIC_RELAXED) == 1)
        moh_android_log("[PAD] guest poll #1 (report path vivo; botoes entregues contam em pad_delivered)");
    pthread_mutex_lock(&s_lock);
    snap = s_pad;
    present = s_present;
    pthread_mutex_unlock(&s_lock);
    if (!present)
        return;

    if (snap.wButtons) {
        state->Gamepad.wButtons |= snap.wButtons;
        contributed = 1;
    }
    for (int i = 0; i < 8; i++) {
        if (snap.bAnalogButtons[i] > state->Gamepad.bAnalogButtons[i]) {
            state->Gamepad.bAnalogButtons[i] = snap.bAnalogButtons[i];
            contributed = 1;
        }
    }
    if (stick_mag_sq(snap.sThumbLX, snap.sThumbLY) >
        stick_mag_sq(state->Gamepad.sThumbLX, state->Gamepad.sThumbLY)) {
        state->Gamepad.sThumbLX = snap.sThumbLX;
        state->Gamepad.sThumbLY = snap.sThumbLY;
        contributed = 1;
    }
    if (stick_mag_sq(snap.sThumbRX, snap.sThumbRY) >
        stick_mag_sq(state->Gamepad.sThumbRX, state->Gamepad.sThumbRY)) {
        state->Gamepad.sThumbRX = snap.sThumbRX;
        state->Gamepad.sThumbRY = snap.sThumbRY;
        contributed = 1;
    }
    if (contributed) {
        __atomic_add_fetch(&s_delivered, 1, __ATOMIC_RELAXED);
        state->dwPacketNumber = ++s_packet;
        /* Lote D: first guest reads carrying buttons prove delivery. */
        static unsigned delivered;
        if (delivered < 8) {
            char line[128];
            snprintf(line, sizeof(line),
                     "[PAD] guest read #%u buttons=0x%04X (report entregue)",
                     ++delivered, state->Gamepad.wButtons);
            moh_android_log(line);
        }
    }
}
