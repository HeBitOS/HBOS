/**
 * @file    module.h
 * @brief   hkernel 核心内核模块化加载与注册表接口
 *
 * @layer   core
 * @owner   src/
 * @stable  internal
 *
 * 索引头文件
 *   宏    HKERNEL_ABI_VERSION          hkernel 模块 ABI 主版本号
 *         HKERNEL_MAX_MODULES          内核模块注册表最大槽位数
 *   类型  hbos_module_init_fn          模块初始化回调函数类型
 *         hbos_module_unload_fn        模块卸载回调函数类型
 *         hbos_module_t                hkernel 模块描述结构
 *   函数  hbos_module_load             兼容旧入口：加载并登记内核模块
 *         hkernel_module_load          加载并登记模块到 hkernel 注册表
 *         hkernel_module_unload        按名称卸载已登记的内核模块
 *         hkernel_module_count         查询当前已登记模块数量
 *         hkernel_module_get           按索引读取只读模块描述指针
 *         hkernel_format_proc_modules  按 Linux /proc/modules 格式序列化模块列表
 *         hkernel_load_elf             加载并重定位内存中的 ELF64 (.hko / .so) 内核模块
 *         hkernel_load_file            从 VFS 路径读取并加载 .hko/.so 内核模块
 *         hkernel_update_file          卸载同名旧模块并热更新加载新版模块
 *         hkernel_autoload_modules     按 /etc/hkernel/autoload 与 /lib/modules 自动加载驱动
 */
#ifndef HBOS_MODULE_H
#define HBOS_MODULE_H

#include <stddef.h>
#include <stdint.h>

#define HKERNEL_ABI_VERSION 1U
#define HKERNEL_MAX_MODULES 64

typedef int (*hbos_module_init_fn)(void);
typedef void (*hbos_module_unload_fn)(void);

typedef struct {
    const char *name;
    const char *version;
    hbos_module_init_fn init;
    volatile uint8_t loaded;
    const char *author;
    uint32_t abi_version;
    hbos_module_unload_fn unload;
    uint32_t size_bytes;
} hbos_module_t;

int hbos_module_load(hbos_module_t *module);
int hkernel_module_load(hbos_module_t *module);
int hkernel_module_unload(const char *name);
int hkernel_module_count(void);
const hbos_module_t *hkernel_module_get(int index);
size_t hkernel_format_proc_modules(char *buf, size_t cap);
int hkernel_load_elf(const uint8_t *elf, size_t size, const char *fallback_name);
int hkernel_load_file(const char *path);
int hkernel_update_file(const char *name, const char *path);
void hkernel_autoload_modules(void);

#endif
