#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "graphics/drm/evdev_uapi.h"
#include "input/linux_input.h"

int main(void) {
    assert(linux_hid_usage_to_keycode(0x04) == KEY_A);
    assert(linux_hid_usage_to_keycode(0x0D) == KEY_J);
    assert(linux_hid_usage_to_keycode(0x1D) == KEY_Z);
    assert(linux_hid_usage_to_keycode(0x1E) == KEY_1);
    assert(linux_hid_usage_to_keycode(0x27) == KEY_0);
    assert(linux_hid_usage_to_keycode(0x28) == KEY_ENTER);
    assert(linux_hid_usage_to_keycode(0x29) == KEY_ESC);
    assert(linux_hid_usage_to_keycode(0x2A) == KEY_BACKSPACE);
    assert(linux_hid_usage_to_keycode(0x2B) == KEY_TAB);
    assert(linux_hid_usage_to_keycode(0x2C) == KEY_SPACE);
    assert(linux_hid_usage_to_keycode(0x3A) == KEY_F1);
    assert(linux_hid_usage_to_keycode(0x45) == KEY_F12);
    assert(linux_hid_usage_to_keycode(0x4F) == KEY_RIGHT);
    assert(linux_hid_usage_to_keycode(0x50) == KEY_LEFT);
    assert(linux_hid_usage_to_keycode(0x51) == KEY_DOWN);
    assert(linux_hid_usage_to_keycode(0x52) == KEY_UP);
    assert(linux_hid_usage_to_keycode(0xFE) == 0);

    assert(linux_hid_mod_to_keycode(0) == KEY_LEFTCTRL);
    assert(linux_hid_mod_to_keycode(1) == KEY_LEFTSHIFT);
    assert(linux_hid_mod_to_keycode(2) == KEY_LEFTALT);
    assert(linux_hid_mod_to_keycode(3) == KEY_LEFTMETA);
    assert(linux_hid_mod_to_keycode(4) == KEY_RIGHTCTRL);
    assert(linux_hid_mod_to_keycode(5) == KEY_RIGHTSHIFT);
    assert(linux_hid_mod_to_keycode(6) == KEY_RIGHTALT);
    assert(linux_hid_mod_to_keycode(7) == KEY_RIGHTMETA);
    assert(linux_hid_mod_to_keycode(8) == 0);

    int seeded = 0;
    int32_t last_px = 0, last_py = 0;
    int dx = -1, dy = -1;

    assert(linux_input_abs_to_rel_delta(0, 0, 0, 32767, 0, 32767,
                                        1920, 1080, &seeded,
                                        &last_px, &last_py, &dx, &dy) == 0);
    assert(seeded == 1 && last_px == 0 && last_py == 0 && dx == 0 && dy == 0);

    assert(linux_input_abs_to_rel_delta(16384, 16384, 0, 32767, 0, 32767,
                                        1920, 1080, &seeded,
                                        &last_px, &last_py, &dx, &dy) == 0);
    assert(dx > 900 && dx < 1000);
    assert(dy > 500 && dy < 600);

    int sum_x = last_px + dx; /* last_px already updated inside helper */
    (void)sum_x;
    assert(linux_input_abs_to_rel_delta(32767, 32767, 0, 32767, 0, 32767,
                                        1920, 1080, &seeded,
                                        &last_px, &last_py, &dx, &dy) == 0);
    assert(last_px == 1919 && last_py == 1079);

    assert(linux_input_abs_to_rel_delta(-100, 99999, 0, 32767, 0, 32767,
                                        1920, 1080, &seeded,
                                        &last_px, &last_py, &dx, &dy) == 0);
    assert(last_px == 0 && last_py == 1079);

    assert(linux_input_abs_to_rel_delta(10, 10, 100, 100, 0, 32767,
                                        1920, 1080, &seeded,
                                        &last_px, &last_py, &dx, &dy) < 0);

    int kdev = linux_input_register_device("test-kbd", 0x03, 0x1234, 0x5678, 0, 0);
    int pdev = linux_input_register_device("test-tablet", 0x03, 0x0627, 0x0001, 1, 1);
    assert(kdev >= 0 && pdev >= 0 && kdev != pdev);
    linux_input_set_abs_params(pdev, ABS_X, 0, 32767);
    linux_input_set_abs_params(pdev, ABS_Y, 0, 32767);
    linux_input_report_abs(pdev, ABS_X, 16384);
    linux_input_report_abs(pdev, ABS_Y, 16384);
    linux_input_report_key(pdev, BTN_LEFT, 1);
    linux_input_sync(pdev);
    linux_input_report_key(kdev, KEY_A, 1);
    linux_input_report_key(kdev, KEY_A, 0);

    puts("linux_input_test PASS");
    return 0;
}
