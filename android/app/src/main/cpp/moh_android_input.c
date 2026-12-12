/*
 * moh_android_input.c -- Android pad-state injection for the MOH port.
 * See moh_android_input.h. Own code (not copied from any third-party port).
 */
#include "moh_android_input.h"

#include <pthread.h>
#include <string.h>

static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static XBOX_GAMEPAD s_pad;
static int s_present;
static uint32_t s_packet;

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

void moh_android_pad_merge(XBOX_INPUT_STATE *state)
{
    XBOX_GAMEPAD snap;
    int present, contributed = 0;

    if (!state)
        return;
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
    if (contributed)
        state->dwPacketNumber = ++s_packet;
}
