/**
 * @file    module.h
 * @brief   内核模块加载接口（1 类型 / 1 函数）
 *
 * @layer   core
 * @owner   src/
 * @stable  internal
 *
 * 索引头文件
 *   类型  hbos_module_t     内核模块描述结构
 *   函数  hbos_module_load  初始化并加载内核模块
 */
#ifndef HBOS_MODULE_H
#define HBOS_MODULE_H

#include <stdint.h>

typedef int (*hbos_module_init_fn)(void);

typedef struct {
    const char *name;
    const char *version;
    hbos_module_init_fn init;
    volatile uint8_t loaded;
} hbos_module_t;

int hbos_module_load(hbos_module_t *module);

#endif
