/**
 * @file    linux_input.c
 * @brief   Linux Input/HID 兼容层实现（键码映射、绝对指针差分、hkernel 模块注册）
 */

#include "linux_input.h"
#include "../graphics/drm/evdev_uapi.h"

#ifndef HBOS_HOST_TEST
#include "../graphics/drm/evdev.h"
#include "../graphics/graphics.h"
#include "../module.h"
#include "../string.h"
#include "../version.h"
#include "mouse.h"

extern int evdev_inject_mouse_frame(uint32_t dev, int32_t dx, int32_t dy,
                                    int32_t wheel, uint32_t buttons);
#else
#include <stddef.h>
#include <string.h>
#endif

static linux_input_dev_t g_linux_devs[LINUX_INPUT_MAX_DEVS];
static int g_linux_input_ready;

static const uint16_t hid_usage_key_table[256] = {
    [0x04] = KEY_A,          [0x05] = KEY_B,          [0x06] = KEY_C,
    [0x07] = KEY_D,          [0x08] = KEY_E,          [0x09] = KEY_F,
    [0x0A] = KEY_G,          [0x0B] = KEY_H,          [0x0C] = KEY_I,
    [0x0D] = KEY_J,          [0x0E] = KEY_K,          [0x0F] = KEY_L,
    [0x10] = KEY_M,          [0x11] = KEY_N,          [0x12] = KEY_O,
    [0x13] = KEY_P,          [0x14] = KEY_Q,          [0x15] = KEY_R,
    [0x16] = KEY_S,          [0x17] = KEY_T,          [0x18] = KEY_U,
    [0x19] = KEY_V,          [0x1A] = KEY_W,          [0x1B] = KEY_X,
    [0x1C] = KEY_Y,          [0x1D] = KEY_Z,
    [0x1E] = KEY_1,          [0x1F] = KEY_2,          [0x20] = KEY_3,
    [0x21] = KEY_4,          [0x22] = KEY_5,          [0x23] = KEY_6,
    [0x24] = KEY_7,          [0x25] = KEY_8,          [0x26] = KEY_9,
    [0x27] = KEY_0,
    [0x28] = KEY_ENTER,      [0x29] = KEY_ESC,        [0x2A] = KEY_BACKSPACE,
    [0x2B] = KEY_TAB,        [0x2C] = KEY_SPACE,      [0x2D] = KEY_MINUS,
    [0x2E] = KEY_EQUAL,      [0x2F] = KEY_LEFTBRACE,  [0x30] = KEY_RIGHTBRACE,
    [0x31] = KEY_BACKSLASH,  [0x32] = KEY_BACKSLASH,  [0x33] = KEY_SEMICOLON,
    [0x34] = KEY_APOSTROPHE, [0x35] = KEY_GRAVE,      [0x36] = KEY_COMMA,
    [0x37] = KEY_DOT,        [0x38] = KEY_SLASH,      [0x39] = KEY_CAPSLOCK,
    [0x3A] = KEY_F1,         [0x3B] = KEY_F2,         [0x3C] = KEY_F3,
    [0x3D] = KEY_F4,         [0x3E] = KEY_F5,         [0x3F] = KEY_F6,
    [0x40] = KEY_F7,         [0x41] = KEY_F8,         [0x42] = KEY_F9,
    [0x43] = KEY_F10,        [0x44] = KEY_F11,        [0x45] = KEY_F12,
    [0x47] = KEY_SCROLLLOCK, [0x49] = KEY_INSERT,     [0x4A] = KEY_HOME,
    [0x4B] = KEY_PAGEUP,     [0x4C] = KEY_DELETE,     [0x4D] = KEY_END,
    [0x4E] = KEY_PAGEDOWN,   [0x4F] = KEY_RIGHT,      [0x50] = KEY_LEFT,
    [0x51] = KEY_DOWN,       [0x52] = KEY_UP,         [0x53] = KEY_NUMLOCK,
    [0x55] = KEY_KPASTERISK,
    [0xE0] = KEY_LEFTCTRL,   [0xE1] = KEY_LEFTSHIFT,  [0xE2] = KEY_LEFTALT,
    [0xE3] = KEY_LEFTMETA,   [0xE4] = KEY_RIGHTCTRL,  [0xE5] = KEY_RIGHTSHIFT,
    [0xE6] = KEY_RIGHTALT,   [0xE7] = KEY_RIGHTMETA,
};

uint16_t linux_hid_usage_to_keycode(uint8_t usage) {
    return hid_usage_key_table[usage];
}

uint16_t linux_hid_mod_to_keycode(uint8_t mod_bit) {
    static const uint16_t mod_table[8] = {
        KEY_LEFTCTRL, KEY_LEFTSHIFT, KEY_LEFTALT, KEY_LEFTMETA,
        KEY_RIGHTCTRL, KEY_RIGHTSHIFT, KEY_RIGHTALT, KEY_RIGHTMETA,
    };
    return (mod_bit < 8U) ? mod_table[mod_bit] : 0;
}

int linux_input_abs_to_rel_delta(int32_t raw_x, int32_t raw_y,
                                 int32_t min_x, int32_t max_x,
                                 int32_t min_y, int32_t max_y,
                                 uint32_t fb_w, uint32_t fb_h,
                                 int *seeded, int32_t *last_px, int32_t *last_py,
                                 int *out_dx, int *out_dy) {
    if (!seeded || !last_px || !last_py || !out_dx || !out_dy) return -1;
    if (max_x <= min_x || max_y <= min_y || fb_w == 0 || fb_h == 0) return -1;

    if (raw_x < min_x) raw_x = min_x;
    if (raw_x > max_x) raw_x = max_x;
    if (raw_y < min_y) raw_y = min_y;
    if (raw_y > max_y) raw_y = max_y;

    int64_t span_x = (int64_t)max_x - (int64_t)min_x;
    int64_t span_y = (int64_t)max_y - (int64_t)min_y;
    int32_t px = (fb_w > 1U)
        ? (int32_t)((((int64_t)raw_x - (int64_t)min_x) * (int64_t)(fb_w - 1U) +
                     (span_x / 2)) / span_x)
        : 0;
    int32_t py = (fb_h > 1U)
        ? (int32_t)((((int64_t)raw_y - (int64_t)min_y) * (int64_t)(fb_h - 1U) +
                     (span_y / 2)) / span_y)
        : 0;

    if (!*seeded) {
        *seeded = 1;
        *last_px = px;
        *last_py = py;
        *out_dx = 0;
        *out_dy = 0;
        return 0;
    }

    *out_dx = (int)(px - *last_px);
    *out_dy = (int)(py - *last_py);
    *last_px = px;
    *last_py = py;
    return 0;
}

#ifndef HBOS_HOST_TEST
static int linux_input_mod_init(void) {
    g_linux_input_ready = 1;
    return 0;
}

static hbos_module_t g_hkernel_linux_input_mod = {
    .name = "hkernel_linux_input",
    .version = HBOS_VERSION_REL,
    .init = linux_input_mod_init,
    .author = "HBOS",
    .abi_version = HKERNEL_ABI_VERSION,
    .size_bytes = 24576U,
};
#endif

int linux_input_init(void) {
    if (g_linux_input_ready) return 0;
    memset(g_linux_devs, 0, sizeof(g_linux_devs));
    g_linux_input_ready = 1;
#ifndef HBOS_HOST_TEST
    (void)hkernel_module_load(&g_hkernel_linux_input_mod);
#endif
    return 0;
}

int linux_input_register_device(const char *name, uint16_t bustype,
                                uint16_t vendor, uint16_t product,
                                int is_pointer, uint32_t evdev_slot) {
    if (!g_linux_input_ready) (void)linux_input_init();
    for (uint32_t i = 0; i < LINUX_INPUT_MAX_DEVS; i++) {
        if (!g_linux_devs[i].used) {
            linux_input_dev_t *d = &g_linux_devs[i];
            memset(d, 0, sizeof(*d));
            d->used = 1;
            d->bustype = bustype;
            d->vendor = vendor;
            d->product = product;
            d->is_pointer = is_pointer;
            d->evdev_slot = evdev_slot;
            if (name) {
                size_t k = 0;
                while (name[k] && k + 1 < sizeof(d->name)) {
                    d->name[k] = name[k];
                    k++;
                }
                d->name[k] = '\0';
            }
            return (int)i;
        }
    }
    return -1;
}

void linux_input_set_abs_params(int dev_id, uint16_t axis,
                                int32_t min_val, int32_t max_val) {
    if (dev_id < 0 || (uint32_t)dev_id >= LINUX_INPUT_MAX_DEVS) return;
    linux_input_dev_t *d = &g_linux_devs[dev_id];
    if (!d->used) return;
    linux_input_absinfo_t *info = (axis == ABS_X) ? &d->abs_x
                                : (axis == ABS_Y) ? &d->abs_y : NULL;
    if (!info) return;
    info->minimum = min_val;
    info->maximum = (max_val > min_val) ? max_val : min_val + 32767;
    info->value = min_val;
    info->valid = 1;
}

void linux_input_report_key(int dev_id, uint16_t code, int32_t value) {
    if (dev_id < 0 || (uint32_t)dev_id >= LINUX_INPUT_MAX_DEVS) return;
    linux_input_dev_t *d = &g_linux_devs[dev_id];
    if (!d->used || code == 0) return;

    if (code >= BTN_MISC) {
        uint32_t mask = 0;
        if (code == BTN_LEFT) mask = 0x01U;
        else if (code == BTN_RIGHT) mask = 0x02U;
        else if (code == BTN_MIDDLE) mask = 0x04U;
        if (mask) {
            if (value) d->buttons |= mask;
            else d->buttons &= ~mask;
            d->rel_dirty = 1;
        }
        return;
    }

#ifndef HBOS_HOST_TEST
    (void)evdev_inject_key(d->evdev_slot, code, value ? 1 : 0);
#endif
}

void linux_input_report_rel(int dev_id, uint16_t code, int32_t value) {
    if (dev_id < 0 || (uint32_t)dev_id >= LINUX_INPUT_MAX_DEVS) return;
    linux_input_dev_t *d = &g_linux_devs[dev_id];
    if (!d->used) return;
    if (code == REL_X) d->pending_dx += (int)value;
    else if (code == REL_Y) d->pending_dy += (int)value;
    else if (code == REL_WHEEL) d->pending_wheel += (int)value;
    else return;
    d->rel_dirty = 1;
}

void linux_input_report_abs(int dev_id, uint16_t axis, int32_t value) {
    if (dev_id < 0 || (uint32_t)dev_id >= LINUX_INPUT_MAX_DEVS) return;
    linux_input_dev_t *d = &g_linux_devs[dev_id];
    if (!d->used) return;
    if (axis == ABS_X) {
        if (!d->abs_x.valid) {
            d->abs_x.minimum = 0;
            d->abs_x.maximum = 32767;
            d->abs_x.valid = 1;
        }
        d->abs_x.value = value;
        d->abs_dirty = 1;
    } else if (axis == ABS_Y) {
        if (!d->abs_y.valid) {
            d->abs_y.minimum = 0;
            d->abs_y.maximum = 32767;
            d->abs_y.valid = 1;
        }
        d->abs_y.value = value;
        d->abs_dirty = 1;
    }
}

void linux_input_sync(int dev_id) {
    if (dev_id < 0 || (uint32_t)dev_id >= LINUX_INPUT_MAX_DEVS) return;
    linux_input_dev_t *d = &g_linux_devs[dev_id];
    if (!d->used || !d->is_pointer) return;

    if (d->abs_dirty && d->abs_x.valid && d->abs_y.valid) {
        uint32_t fb_w = 1280U, fb_h = 800U;
#ifndef HBOS_HOST_TEST
        fb_info_t fb;
        if (fb_get_info(&fb) == 0 && fb.width > 0 && fb.height > 0) {
            fb_w = (uint32_t)fb.width;
            fb_h = (uint32_t)fb.height;
        }
#endif
        int dx = 0, dy = 0;
        if (linux_input_abs_to_rel_delta(d->abs_x.value, d->abs_y.value,
                                         d->abs_x.minimum, d->abs_x.maximum,
                                         d->abs_y.minimum, d->abs_y.maximum,
                                         fb_w, fb_h, &d->abs_seeded,
                                         &d->last_fb_x, &d->last_fb_y,
                                         &dx, &dy) == 0) {
            d->pending_dx += dx;
            d->pending_dy += dy;
            d->rel_dirty = 1;
        }
        d->abs_dirty = 0;
    }

    if (d->rel_dirty || d->buttons != d->last_buttons) {
        int dx = d->pending_dx;
        int dy = d->pending_dy;
        int dz = d->pending_wheel;
        uint32_t btns = d->buttons & 0x07U;
        d->pending_dx = 0;
        d->pending_dy = 0;
        d->pending_wheel = 0;
        d->rel_dirty = 0;
        d->last_buttons = d->buttons;
#ifndef HBOS_HOST_TEST
        if (dx != 0 || dy != 0 || dz != 0 || btns != 0 ||
            d->buttons == 0) {
            (void)evdev_inject_mouse_frame(d->evdev_slot, dx, dy, dz, btns);
            mouse_inject_external(dx, dy, dz, btns);
        }
#else
        (void)dx; (void)dy; (void)dz; (void)btns;
#endif
    }
}
