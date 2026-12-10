/**
 * @file input.c
 * @brief Input subsystem mapping PS Vita front touch, motion/gyro, analog stick, and buttons to iOS.
 * @details Captures front capacitive multitouch, SceMotion accelerometer, analog stick, and button state.
 *          Maps hardware coordinates into the guest game's virtual coordinate space.
 */
#include <psp2/ctrl.h>
#include <psp2/motion.h>
#include <psp2/touch.h>
#include <string.h>

#include "input.h"
#include "log.h"
#include "macho.h"
#ifndef HOSTTEST
#include "vita_menu.h"
#endif

touch_point touches[SCE_TOUCH_MAX_REPORT];
int touch_count = 0;
SceCtrlData pad;

static touch_point prev_touches[SCE_TOUCH_MAX_REPORT];
static int prev_count = 0;
static int motion_started = 0;

void input_init(void) {
    sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG);
    if (sceMotionStartSampling() >= 0) {
        motion_started = 1;
    }
    memset(touches, 0, sizeof(touches));
    memset(prev_touches, 0, sizeof(prev_touches));
    touch_count = 0;
    prev_count = 0;
    l_info("Input subsystem initialized (front touch + analog sticks + motion=%d).", motion_started);
}

void input_poll(void) {
    sceCtrlPeekBufferPositive(0, &pad, 1);

    SceTouchData t;
    if (sceTouchPeek(SCE_TOUCH_PORT_FRONT, &t, 1) < 1)
        t.reportNum = 0;

#ifndef HOSTTEST
    if (vita_menu_tick(&pad, &t)) {
        touch_count = 0;
        return;
    }
#endif

    memcpy(prev_touches, touches, sizeof(touches));
    prev_count = touch_count;

    touch_count = (int)t.reportNum;
    if (touch_count > SCE_TOUCH_MAX_REPORT)
        touch_count = SCE_TOUCH_MAX_REPORT;

    for (int i = 0; i < touch_count; i++) {
        touches[i].id = t.report[i].id;
        touches[i].x = t.report[i].x / 2;
        touches[i].y = t.report[i].y / 2;
        // Basic mapping to 480x320 landscape centered on 960x544 screen
        int gx = (touches[i].x - 72) * 480 / 816;
        int gy = touches[i].y * 320 / 544;
        touches[i].gx = gx < 0 ? 0 : gx > 479 ? 479 : gx;
        touches[i].gy = gy < 0 ? 0 : gy > 319 ? 319 : gy;
        touches[i].down = 1;
    }

    // Virtual touch for Brake button (SQUARE -> BRAKE_BUTTON_POS at 75, 250 in 480x320)
    if ((pad.buttons & SCE_CTRL_SQUARE) && touch_count < SCE_TOUCH_MAX_REPORT) {
        touches[touch_count].id = 100;
        touches[touch_count].x = 75;
        touches[touch_count].y = 250;
        touches[touch_count].gx = 75;
        touches[touch_count].gy = 250;
        touches[touch_count].down = 1;
        touch_count++;
    }
}

void input_get_accel(double *ax, double *ay, double *az) {
    double x = 0.0, y = 0.0, z = -1.0;

    if (motion_started) {
        SceMotionState ms;
        if (sceMotionGetState(&ms) >= 0) {
            x = (double)ms.acceleration.y;
            y = (double)(-ms.acceleration.x);
            z = (double)ms.acceleration.z;
        }
    }

    float stick_x = ((int)pad.lx - 128) / 127.0f;
    if (stick_x > -0.15f && stick_x < 0.15f)
        stick_x = 0.0f;

    float dpad_x = (float)(!!(pad.buttons & SCE_CTRL_RIGHT) - !!(pad.buttons & SCE_CTRL_LEFT));

    float steer_override = (dpad_x != 0.0f) ? dpad_x : stick_x;
    if (steer_override != 0.0f) {
        // CHumanController::Update multiplies accel.y by -4.0f and clamps to [-1.0, 1.0]
        y = (double)(-steer_override * 0.30f);
    }

    if (ax) *ax = x;
    if (ay) *ay = y;
    if (az) *az = z;
}
