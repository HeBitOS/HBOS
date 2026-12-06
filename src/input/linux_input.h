/**
 * @file    linux_input.h
 * @brief   Linux Input/HID 兼容层与多设备/绝对坐标指针输入适配器
 *
 * @layer   input
 * @owner   src/input/
 * @stable  internal
 *
 * 索引头文件
 *   类型  linux_input_absinfo_t       绝对坐标轴范围与当前状态
 *         linux_input_dev_t           注册到兼容层的输入设备描述符
 *   宏    LINUX_INPUT_MAX_DEVS        兼容层最大设备槽位数
 *   函数  linux_input_init            初始化兼容层并向 hkernel 注册模块
 *         linux_input_register_device 注册输入设备并返回设备句柄
 *         linux_input_set_abs_params  配置绝对坐标轴范围 [min, max]
 *         linux_input_report_key      上报按键或鼠标键按压/抬起事件
 *         linux_input_report_rel      上报相对位移或滚轮事件
 *         linux_input_report_abs      上报绝对坐标并标记同步转换
 *         linux_input_sync            提交累积输入帧至 evdev 与 GUI 队列
 *         linux_hid_usage_to_keycode  USB HID Usage Page 0x07 转 Linux KEY_*
 *         linux_hid_mod_to_keycode    USB HID 修饰键位 (0..7) 转 Linux KEY_*
 *         linux_input_abs_to_rel_delta 绝对坐标归一化并差分为屏幕像素位移
 */
#ifndef HBOS_LINUX_INPUT_H
#define HBOS_LINUX_INPUT_H

#include <stdint.h>

#define LINUX_INPUT_MAX_DEVS 16U

typedef struct {
    int32_t minimum;
    int32_t maximum;
    int32_t value;
    int valid;
} linux_input_absinfo_t;

typedef struct {
    int used;
    char name[64];
    uint16_t bustype;
    uint16_t vendor;
    uint16_t product;
    uint32_t evdev_slot;
    int is_pointer;
    linux_input_absinfo_t abs_x;
    linux_input_absinfo_t abs_y;
    int32_t last_fb_x;
    int32_t last_fb_y;
    int abs_seeded;
    int abs_dirty;
    int pending_dx;
    int pending_dy;
    int pending_wheel;
    int rel_dirty;
    uint32_t buttons;
    uint32_t last_buttons;
} linux_input_dev_t;

int linux_input_init(void);
int linux_input_register_device(const char *name, uint16_t bustype,
                                uint16_t vendor, uint16_t product,
                                int is_pointer, uint32_t evdev_slot);
void linux_input_set_abs_params(int dev_id, uint16_t axis,
                                int32_t min_val, int32_t max_val);
void linux_input_report_key(int dev_id, uint16_t code, int32_t value);
void linux_input_report_rel(int dev_id, uint16_t code, int32_t value);
void linux_input_report_abs(int dev_id, uint16_t axis, int32_t value);
void linux_input_sync(int dev_id);

uint16_t linux_hid_usage_to_keycode(uint8_t usage);
uint16_t linux_hid_mod_to_keycode(uint8_t mod_bit);
int linux_input_abs_to_rel_delta(int32_t raw_x, int32_t raw_y,
                                 int32_t min_x, int32_t max_x,
                                 int32_t min_y, int32_t max_y,
                                 uint32_t fb_w, uint32_t fb_h,
                                 int *seeded, int32_t *last_px, int32_t *last_py,
                                 int *out_dx, int *out_dy);

#endif /* HBOS_LINUX_INPUT_H */
