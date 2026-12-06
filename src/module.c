/**
 * @file    module.c
 * @brief   hkernel 内核模块注册表、ELF64 (.hko) 动态重定位加载器与生命周期管理
 */
#include "module.h"
#include "smp.h"
#include "string.h"
#include "core/pmm.h"
#include "core/heap.h"
#include "vfs.h"
#include "pci.h"
#include "smbios.h"
#include "graphics/drm/evdev.h"
#include "graphics/drm/drm.h"
#include "graphics/graphics.h"
#include "gpu.h"
#include "drivers/virtio_gpu.h"

extern void console_puts(const char *text);

typedef struct {
    hbos_module_t *module;
    uint64_t backing_base;
    size_t backing_pages;
    int owns_desc;
    char *owned_name;
} hkernel_dyn_backing_t;

static hbos_module_t *g_modules[HKERNEL_MAX_MODULES];
static hkernel_dyn_backing_t g_dyn_backings[HKERNEL_MAX_MODULES];
static int g_module_count;
static spinlock_t g_module_lock;

static size_t mod_append(char *buf, size_t pos, size_t cap, const char *s) {
    if (!buf || cap == 0 || !s) return pos;
    while (*s && pos + 1 < cap) buf[pos++] = *s++;
    return pos;
}

static size_t mod_append_u32(char *buf, size_t pos, size_t cap, uint32_t v) {
    char tmp[16];
    int n = 0;
    do {
        tmp[n++] = (char)('0' + (v % 10U));
        v /= 10U;
    } while (v && n < (int)sizeof(tmp));
    while (n > 0 && pos + 1 < cap) buf[pos++] = tmp[--n];
    return pos;
}

static void dyn_backing_record(hbos_module_t *mod, uint64_t base, size_t pages,
                               int owns_desc, char *owned_name) {
    spinlock_acquire(&g_module_lock);
    for (int i = 0; i < HKERNEL_MAX_MODULES; i++) {
        if (!g_dyn_backings[i].module) {
            g_dyn_backings[i].module = mod;
            g_dyn_backings[i].backing_base = base;
            g_dyn_backings[i].backing_pages = pages;
            g_dyn_backings[i].owns_desc = owns_desc;
            g_dyn_backings[i].owned_name = owned_name;
            break;
        }
    }
    spinlock_release(&g_module_lock);
}

int hkernel_module_load(hbos_module_t *module) {
    if (!module || !module->name || !module->init) return -1;
    if (module->abi_version != 0 && module->abi_version != HKERNEL_ABI_VERSION)
        return -1;

    spinlock_acquire(&g_module_lock);
    int found = -1;
    for (int i = 0; i < g_module_count; i++) {
        if (g_modules[i] == module ||
            (g_modules[i] && strcmp(g_modules[i]->name, module->name) == 0)) {
            found = i;
            break;
        }
    }
    if (found < 0 && g_module_count >= HKERNEL_MAX_MODULES) {
        spinlock_release(&g_module_lock);
        return -1;
    }
    if (module->loaded) {
        if (found < 0) g_modules[g_module_count++] = module;
        spinlock_release(&g_module_lock);
        return 0;
    }
    spinlock_release(&g_module_lock);

    if (module->init() < 0) return -1;

    spinlock_acquire(&g_module_lock);
    module->loaded = 1;
    if (!module->abi_version) module->abi_version = HKERNEL_ABI_VERSION;
    if (!module->size_bytes) module->size_bytes = 16384U;
    found = -1;
    for (int i = 0; i < g_module_count; i++) {
        if (g_modules[i] == module ||
            (g_modules[i] && strcmp(g_modules[i]->name, module->name) == 0)) {
            found = i;
            break;
        }
    }
    if (found >= 0) g_modules[found] = module;
    else if (g_module_count < HKERNEL_MAX_MODULES)
        g_modules[g_module_count++] = module;
    spinlock_release(&g_module_lock);

    console_puts("[HKERNEL] loaded ");
    console_puts(module->name);
    console_puts(" ");
    console_puts(module->version ? module->version : "unknown");
    console_puts("\n");
    return 0;
}

int hbos_module_load(hbos_module_t *module) {
    return hkernel_module_load(module);
}

int hkernel_module_unload(const char *name) {
    if (!name) return -1;
    spinlock_acquire(&g_module_lock);
    hbos_module_t *target = NULL;
    int idx = -1;
    for (int i = 0; i < g_module_count; i++) {
        if (g_modules[i] && strcmp(g_modules[i]->name, name) == 0) {
            target = g_modules[i];
            idx = i;
            break;
        }
    }
    if (!target) {
        spinlock_release(&g_module_lock);
        return -1;
    }
    if (target->unload) {
        spinlock_release(&g_module_lock);
        target->unload();
        spinlock_acquire(&g_module_lock);
    }
    target->loaded = 0;
    for (int j = idx; j + 1 < g_module_count; j++)
        g_modules[j] = g_modules[j + 1];
    g_modules[--g_module_count] = NULL;

    hkernel_dyn_backing_t freed = {0};
    for (int i = 0; i < HKERNEL_MAX_MODULES; i++) {
        if (g_dyn_backings[i].module == target) {
            freed = g_dyn_backings[i];
            memset(&g_dyn_backings[i], 0, sizeof(g_dyn_backings[i]));
            break;
        }
    }
    spinlock_release(&g_module_lock);

    if (freed.owns_desc) {
        if (freed.owned_name) kfree(freed.owned_name);
        if (freed.module) kfree(freed.module);
    }
    if (freed.backing_base && freed.backing_pages)
        pmm_free_blocks(freed.backing_base, freed.backing_pages);
    return 0;
}

int hkernel_module_count(void) {
    return g_module_count;
}

const hbos_module_t *hkernel_module_get(int index) {
    if (index < 0 || index >= g_module_count) return NULL;
    return g_modules[index];
}

size_t hkernel_format_proc_modules(char *buf, size_t cap) {
    if (!buf || cap == 0) return 0;
    size_t pos = 0;
    spinlock_acquire(&g_module_lock);
    for (int i = 0; i < g_module_count && pos + 1 < cap; i++) {
        const hbos_module_t *m = g_modules[i];
        if (!m || !m->loaded || !m->name) continue;
        pos = mod_append(buf, pos, cap, m->name);
        pos = mod_append(buf, pos, cap, " ");
        pos = mod_append_u32(buf, pos, cap, m->size_bytes ? m->size_bytes : 16384U);
        pos = mod_append(buf, pos, cap, " 1 - Live 0xffffffff80000000\n");
    }
    spinlock_release(&g_module_lock);
    buf[pos < cap ? pos : cap - 1] = '\0';
    return pos;
}

/* ── ELF64 ET_REL (.hko) 动态内核模块加载器 ─────────────────────────────── */

#define HKO_ELF_MAX_SECS  64U
#define HKO_SHT_PROGBITS  1U
#define HKO_SHT_SYMTAB    2U
#define HKO_SHT_SYMTAB    2U
#define HKO_SHT_STRTAB    3U
#define HKO_SHT_RELA      4U
#define HKO_SHT_NOBITS    8U
#define HKO_SHT_DYNSYM    11U
#define HKO_SHF_ALLOC     2ULL
#define HKO_SHN_ABS       0xFFF1U
#define HKO_SHN_COMMON    0xFFF2U
#define HKO_R_X86_64_NONE      0U
#define HKO_R_X86_64_64        1U
#define HKO_R_X86_64_PC32      2U
#define HKO_R_X86_64_PLT32     4U
#define HKO_R_X86_64_GLOB_DAT  6U
#define HKO_R_X86_64_JUMP_SLOT 7U
#define HKO_R_X86_64_RELATIVE  8U
#define HKO_R_X86_64_32        10U
#define HKO_R_X86_64_32S       11U

#define HKO_PT_LOAD     1U
#define HKO_PT_DYNAMIC  2U

#define HKO_DT_NULL     0LL
#define HKO_DT_PLTRELSZ 2LL
#define HKO_DT_HASH     4LL
#define HKO_DT_STRTAB   5LL
#define HKO_DT_SYMTAB   6LL
#define HKO_DT_RELA     7LL
#define HKO_DT_RELASZ   8LL
#define HKO_DT_RELAENT  9LL
#define HKO_DT_STRSZ    10LL
#define HKO_DT_SYMENT   11LL
#define HKO_DT_PLTREL   20LL
#define HKO_DT_JMPREL   23LL

typedef struct {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} hko_elf64_phdr_t;

typedef struct {
    int64_t  d_tag;
    uint64_t d_val;
} hko_elf64_dyn_t;

_Static_assert(sizeof(hko_elf64_phdr_t) == 56, "ELF64 phdr must be 56B");
_Static_assert(sizeof(hko_elf64_dyn_t) == 16, "ELF64 dyn must be 16B");

typedef struct {
    uint8_t  e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} hko_elf64_ehdr_t;

typedef struct {
    uint32_t sh_name;
    uint32_t sh_type;
    uint64_t sh_flags;
    uint64_t sh_addr;
    uint64_t sh_offset;
    uint64_t sh_size;
    uint32_t sh_link;
    uint32_t sh_info;
    uint64_t sh_addralign;
    uint64_t sh_entsize;
} hko_elf64_shdr_t;

typedef struct {
    uint32_t st_name;
    uint8_t  st_info;
    uint8_t  st_other;
    uint16_t st_shndx;
    uint64_t st_value;
    uint64_t st_size;
} hko_elf64_sym_t;

typedef struct {
    uint64_t r_offset;
    uint64_t r_info;
    int64_t  r_addend;
} hko_elf64_rela_t;

_Static_assert(sizeof(hko_elf64_ehdr_t) == 64, "ELF64 ehdr must be 64B");
_Static_assert(sizeof(hko_elf64_shdr_t) == 64, "ELF64 shdr must be 64B");
_Static_assert(sizeof(hko_elf64_sym_t) == 24, "ELF64 sym must be 24B");
_Static_assert(sizeof(hko_elf64_rela_t) == 24, "ELF64 rela must be 24B");

typedef struct {
    const char *name;
    uint64_t addr;
} hkernel_export_t;

static uint64_t hkernel_lookup_export(const char *name) {
    if (!name || !name[0]) return 0;
    static const hkernel_export_t exports[] = {
        {"console_puts", (uint64_t)(uintptr_t)&console_puts},
        {"kmalloc", (uint64_t)(uintptr_t)&kmalloc},
        {"kfree", (uint64_t)(uintptr_t)&kfree},
        {"pmm_alloc_blocks", (uint64_t)(uintptr_t)&pmm_alloc_blocks},
        {"pmm_free_blocks", (uint64_t)(uintptr_t)&pmm_free_blocks},
        {"memcpy", (uint64_t)(uintptr_t)&memcpy},
        {"memset", (uint64_t)(uintptr_t)&memset},
        {"strlen", (uint64_t)(uintptr_t)&strlen},
        {"strcmp", (uint64_t)(uintptr_t)&strcmp},
        {"hkernel_module_load", (uint64_t)(uintptr_t)&hkernel_module_load},
        {"hkernel_module_unload", (uint64_t)(uintptr_t)&hkernel_module_unload},
        {"evdev_inject_key", (uint64_t)(uintptr_t)&evdev_inject_key},
        {"evdev_inject_rel", (uint64_t)(uintptr_t)&evdev_inject_rel},
        {"evdev_inject_btn", (uint64_t)(uintptr_t)&evdev_inject_btn},
        {"pci_enumerate_all", (uint64_t)(uintptr_t)&pci_enumerate_all},
        {"pci_read16", (uint64_t)(uintptr_t)&pci_read16},
        {"pci_read8", (uint64_t)(uintptr_t)&pci_read8},
        {"smbios_get", (uint64_t)(uintptr_t)&smbios_get},
        {"gpu_register_driver", (uint64_t)(uintptr_t)&gpu_register_driver},
        {"gpu_unregister_driver", (uint64_t)(uintptr_t)&gpu_unregister_driver},
        {"gpu_primary", (uint64_t)(uintptr_t)&gpu_primary},
        {"gpu_active_driver_name", (uint64_t)(uintptr_t)&gpu_active_driver_name},
        {"drm_card_ready", (uint64_t)(uintptr_t)&drm_card_ready},
        {"drm_card_status", (uint64_t)(uintptr_t)&drm_card_status},
        {"virtio_gpu_is_ready", (uint64_t)(uintptr_t)&virtio_gpu_is_ready},
        {"virtio_gpu_has_virgl", (uint64_t)(uintptr_t)&virtio_gpu_has_virgl},
        {"virtio_gpu_flush_2d", (uint64_t)(uintptr_t)&virtio_gpu_flush_2d},
        {"virtio_gpu_submit_3d", (uint64_t)(uintptr_t)&virtio_gpu_submit_3d},
        {"fb_get_info", (uint64_t)(uintptr_t)&fb_get_info},
        {"printk", (uint64_t)(uintptr_t)&console_puts},
        {"__kmalloc", (uint64_t)(uintptr_t)&kmalloc},
    };
    for (size_t i = 0; i < sizeof(exports) / sizeof(exports[0]); i++) {
        if (strcmp(exports[i].name, name) == 0)
            return exports[i].addr;
    }
    return 0;
}

static const char *hko_basename(const char *path) {
    if (!path || !path[0]) return "hkernel_ext";
    const char *last = path;
    for (const char *p = path; *p; p++) {
        if (*p == '/' && p[1]) last = p + 1;
    }
    return last;
}

static int register_loaded_module(uint64_t base, size_t pages,
                                  hbos_module_t *mod,
                                  hbos_module_init_fn init_fn,
                                  hbos_module_unload_fn exit_fn,
                                  const char *fallback_name) {
    int owns_desc = 0;
    char *owned_name = NULL;
    if (!mod) {
        if (!init_fn) {
            pmm_free_blocks(base, pages);
            return -1;
        }
        mod = (hbos_module_t *)kmalloc(sizeof(*mod));
        if (!mod) {
            pmm_free_blocks(base, pages);
            return -1;
        }
        memset(mod, 0, sizeof(*mod));
        const char *bn = hko_basename(fallback_name);
        size_t nlen = strlen(bn);
        owned_name = (char *)kmalloc(nlen + 1);
        if (!owned_name) {
            kfree(mod);
            pmm_free_blocks(base, pages);
            return -1;
        }
        memcpy(owned_name, bn, nlen + 1);
        mod->name = owned_name;
        mod->version = "1.0.0";
        mod->init = init_fn;
        mod->unload = exit_fn;
        mod->abi_version = HKERNEL_ABI_VERSION;
        owns_desc = 1;
    }

    if (!mod->size_bytes) mod->size_bytes = (uint32_t)(pages * 4096ULL);
    if (hkernel_module_load(mod) < 0) {
        if (owns_desc) {
            if (owned_name) kfree(owned_name);
            kfree(mod);
        }
        pmm_free_blocks(base, pages);
        return -1;
    }
    dyn_backing_record(mod, base, pages, owns_desc, owned_name);
    return 0;
}

static int apply_dyn_relas(uint64_t load_bias, uint64_t min_va, uint64_t max_va,
                           const hko_elf64_rela_t *relas, uint32_t nrelas,
                           const hko_elf64_sym_t *syms, uint32_t nsyms,
                           const char *strtab, uint64_t strsz) {
    for (uint32_t k = 0; k < nrelas; k++) {
        uint32_t rtype = (uint32_t)(relas[k].r_info & 0xFFFFFFFFU);
        uint32_t sym_idx = (uint32_t)(relas[k].r_info >> 32);
        uint64_t off = relas[k].r_offset;
        if (rtype == HKO_R_X86_64_NONE) continue;
        if (off < min_va || off + 8ULL > max_va) return -1;
        uint8_t *loc = (uint8_t *)(uintptr_t)(load_bias + off);

        if (rtype == HKO_R_X86_64_RELATIVE) {
            uint64_t v = (uint64_t)((int64_t)load_bias + relas[k].r_addend);
            memcpy(loc, &v, sizeof(v));
            continue;
        }
        if (!syms || sym_idx >= nsyms) return -1;
        const hko_elf64_sym_t *sym = &syms[sym_idx];
        uint64_t sym_val = 0;
        if (sym->st_shndx == 0) {
            const char *sname = (strtab && sym->st_name < strsz) ? (strtab + sym->st_name) : "";
            sym_val = hkernel_lookup_export(sname);
            if (!sym_val) {
                console_puts("[HKERNEL] .so unresolved symbol: ");
                console_puts(sname);
                console_puts("\n");
                return -1;
            }
        } else if (sym->st_shndx == HKO_SHN_ABS) {
            sym_val = sym->st_value;
        } else {
            sym_val = load_bias + sym->st_value;
        }

        if (rtype == HKO_R_X86_64_64) {
            uint64_t v = (uint64_t)((int64_t)sym_val + relas[k].r_addend);
            memcpy(loc, &v, sizeof(v));
        } else if (rtype == HKO_R_X86_64_GLOB_DAT || rtype == HKO_R_X86_64_JUMP_SLOT) {
            memcpy(loc, &sym_val, sizeof(sym_val));
        } else {
            return -1;
        }
    }
    return 0;
}

static int hkernel_load_dyn(const uint8_t *elf, size_t size,
                            const hko_elf64_ehdr_t *eh, const char *fallback_name) {
    if (eh->e_phentsize != sizeof(hko_elf64_phdr_t) || eh->e_phnum == 0 ||
        eh->e_phoff > size || (uint64_t)eh->e_phnum * sizeof(hko_elf64_phdr_t) > size - eh->e_phoff)
        return -1;

    const hko_elf64_phdr_t *ph = (const hko_elf64_phdr_t *)(elf + eh->e_phoff);
    uint64_t min_va = 0xFFFFFFFFFFFFFFFFULL;
    uint64_t max_va = 0;
    const hko_elf64_phdr_t *dyn_ph = NULL;

    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type == HKO_PT_DYNAMIC) dyn_ph = &ph[i];
        if (ph[i].p_type != HKO_PT_LOAD || ph[i].p_memsz == 0) continue;
        if (ph[i].p_filesz > ph[i].p_memsz ||
            ph[i].p_offset > size || ph[i].p_filesz > size - ph[i].p_offset)
            return -1;
        if (ph[i].p_vaddr < min_va) min_va = ph[i].p_vaddr;
        uint64_t end = ph[i].p_vaddr + ph[i].p_memsz;
        if (end > max_va) max_va = end;
    }
    if (min_va == 0xFFFFFFFFFFFFFFFFULL || max_va <= min_va) return -1;

    uint64_t base_va = min_va & ~4095ULL;
    uint64_t total_size = max_va - base_va;
    if (total_size > (8ULL * 1024ULL * 1024ULL)) return -1;

    size_t pages = (size_t)((total_size + 4095ULL) / 4096ULL);
    uint64_t base = pmm_alloc_blocks(pages);
    if (!base) return -1;
    memset((void *)(uintptr_t)base, 0, pages * 4096ULL);
    uint64_t load_bias = base - base_va;

    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type != HKO_PT_LOAD || ph[i].p_filesz == 0) continue;
        memcpy((void *)(uintptr_t)(load_bias + ph[i].p_vaddr),
               elf + ph[i].p_offset, (size_t)ph[i].p_filesz);
    }

    uint64_t dt_strtab = 0, dt_symtab = 0, dt_rela = 0, dt_relasz = 0;
    uint64_t dt_jmprel = 0, dt_pltrelsz = 0, dt_strsz = 0, dt_hash = 0;
    if (dyn_ph && dyn_ph->p_offset <= size && dyn_ph->p_filesz <= size - dyn_ph->p_offset) {
        const hko_elf64_dyn_t *dyn = (const hko_elf64_dyn_t *)(elf + dyn_ph->p_offset);
        uint32_t ndyn = (uint32_t)(dyn_ph->p_filesz / sizeof(hko_elf64_dyn_t));
        for (uint32_t i = 0; i < ndyn && dyn[i].d_tag != HKO_DT_NULL; i++) {
            switch (dyn[i].d_tag) {
                case HKO_DT_STRTAB:   dt_strtab = dyn[i].d_val; break;
                case HKO_DT_SYMTAB:   dt_symtab = dyn[i].d_val; break;
                case HKO_DT_RELA:     dt_rela = dyn[i].d_val; break;
                case HKO_DT_RELASZ:   dt_relasz = dyn[i].d_val; break;
                case HKO_DT_JMPREL:   dt_jmprel = dyn[i].d_val; break;
                case HKO_DT_PLTRELSZ: dt_pltrelsz = dyn[i].d_val; break;
                case HKO_DT_STRSZ:    dt_strsz = dyn[i].d_val; break;
                case HKO_DT_HASH:     dt_hash = dyn[i].d_val; break;
                default: break;
            }
        }
    }

    /* 尽量从节区头获取准确符号表大小；否则从 DT_HASH nchain 或 strtab-symtab 估算 */
    const hko_elf64_sym_t *syms = NULL;
    uint32_t nsyms = 0;
    const char *strtab = NULL;
    uint64_t strsz = dt_strsz ? dt_strsz : 65536ULL;
    if (dt_strtab >= base_va && dt_strtab < max_va) {
        strtab = (const char *)(uintptr_t)(load_bias + dt_strtab);
    }
    if (dt_symtab >= base_va && dt_symtab < max_va) {
        syms = (const hko_elf64_sym_t *)(uintptr_t)(load_bias + dt_symtab);
        if (dt_hash >= base_va && dt_hash + 8ULL <= max_va) {
            nsyms = ((const uint32_t *)(uintptr_t)(load_bias + dt_hash))[1];
        } else if (dt_strtab > dt_symtab) {
            nsyms = (uint32_t)((dt_strtab - dt_symtab) / sizeof(hko_elf64_sym_t));
        }
    }

    /* 若带 section headers，从 SHT_DYNSYM 覆盖准确 nsyms，并尝试读取 SHT_SYMTAB */
    const hko_elf64_shdr_t *sh = NULL;
    if (eh->e_shnum > 0 && eh->e_shentsize == sizeof(hko_elf64_shdr_t) &&
        eh->e_shnum <= HKO_ELF_MAX_SECS && eh->e_shoff <= size &&
        (uint64_t)eh->e_shnum * sizeof(hko_elf64_shdr_t) <= size - eh->e_shoff) {
        sh = (const hko_elf64_shdr_t *)(elf + eh->e_shoff);
        for (uint16_t i = 0; i < eh->e_shnum; i++) {
            if (sh[i].sh_type == HKO_SHT_DYNSYM && sh[i].sh_entsize == sizeof(hko_elf64_sym_t)) {
                if (sh[i].sh_addr >= base_va && sh[i].sh_addr < max_va) {
                    syms = (const hko_elf64_sym_t *)(uintptr_t)(load_bias + sh[i].sh_addr);
                    nsyms = (uint32_t)(sh[i].sh_size / sizeof(hko_elf64_sym_t));
                }
            }
        }
    }

    if (dt_rela >= base_va && dt_rela + dt_relasz <= max_va && dt_relasz > 0) {
        const hko_elf64_rela_t *r = (const hko_elf64_rela_t *)(uintptr_t)(load_bias + dt_rela);
        uint32_t nr = (uint32_t)(dt_relasz / sizeof(hko_elf64_rela_t));
        if (apply_dyn_relas(load_bias, base_va, max_va, r, nr, syms, nsyms, strtab, strsz) < 0) {
            pmm_free_blocks(base, pages);
            return -1;
        }
    }
    if (dt_jmprel >= base_va && dt_jmprel + dt_pltrelsz <= max_va && dt_pltrelsz > 0) {
        const hko_elf64_rela_t *r = (const hko_elf64_rela_t *)(uintptr_t)(load_bias + dt_jmprel);
        uint32_t nr = (uint32_t)(dt_pltrelsz / sizeof(hko_elf64_rela_t));
        if (apply_dyn_relas(load_bias, base_va, max_va, r, nr, syms, nsyms, strtab, strsz) < 0) {
            pmm_free_blocks(base, pages);
            return -1;
        }
    }

    hbos_module_t *mod = NULL;
    hbos_module_init_fn init_fn = NULL;
    hbos_module_unload_fn exit_fn = NULL;

    for (uint32_t i = 0; syms && i < nsyms; i++) {
        if (syms[i].st_shndx == 0 || !strtab || syms[i].st_name >= strsz) continue;
        const char *sname = strtab + syms[i].st_name;
        uint64_t addr = load_bias + syms[i].st_value;
        if (strcmp(sname, "hkernel_module_desc") == 0) mod = (hbos_module_t *)(uintptr_t)addr;
        else if (strcmp(sname, "hkernel_module_init") == 0) init_fn = (hbos_module_init_fn)(uintptr_t)addr;
        else if (strcmp(sname, "hkernel_module_exit") == 0) exit_fn = (hbos_module_unload_fn)(uintptr_t)addr;
    }

    /* 若导出为隐藏符号，仅存在 SHT_SYMTAB 里，再补查一遍 */
    if (!mod && !init_fn && sh) {
        for (uint16_t i = 0; i < eh->e_shnum; i++) {
            if (sh[i].sh_type != HKO_SHT_SYMTAB || sh[i].sh_link >= eh->e_shnum) continue;
            const hko_elf64_shdr_t *st_sh = &sh[sh[i].sh_link];
            if (sh[i].sh_offset > size || sh[i].sh_size > size - sh[i].sh_offset ||
                st_sh->sh_offset > size || st_sh->sh_size > size - st_sh->sh_offset)
                continue;
            const hko_elf64_sym_t *lsyms = (const hko_elf64_sym_t *)(elf + sh[i].sh_offset);
            uint32_t nls = (uint32_t)(sh[i].sh_size / sizeof(hko_elf64_sym_t));
            const char *lstr = (const char *)(elf + st_sh->sh_offset);
            for (uint32_t k = 0; k < nls; k++) {
                if (lsyms[k].st_shndx == 0 || lsyms[k].st_name >= st_sh->sh_size) continue;
                const char *sname = lstr + lsyms[k].st_name;
                uint64_t addr = load_bias + lsyms[k].st_value;
                if (strcmp(sname, "hkernel_module_desc") == 0) mod = (hbos_module_t *)(uintptr_t)addr;
                else if (strcmp(sname, "hkernel_module_init") == 0) init_fn = (hbos_module_init_fn)(uintptr_t)addr;
                else if (strcmp(sname, "hkernel_module_exit") == 0) exit_fn = (hbos_module_unload_fn)(uintptr_t)addr;
            }
        }
    }

    return register_loaded_module(base, pages, mod, init_fn, exit_fn, fallback_name);
}

int hkernel_load_elf(const uint8_t *elf, size_t size, const char *fallback_name) {
    if (!elf || size < sizeof(hko_elf64_ehdr_t)) return -1;
    const hko_elf64_ehdr_t *eh = (const hko_elf64_ehdr_t *)elf;
    if (eh->e_ident[0] != 0x7FU || eh->e_ident[1] != 'E' ||
        eh->e_ident[2] != 'L' || eh->e_ident[3] != 'F')
        return -1;
    if (eh->e_ident[4] != 2U || eh->e_ident[5] != 1U || eh->e_machine != 62U)
        return -1;
    if (eh->e_type == 3U) {
        return hkernel_load_dyn(elf, size, eh, fallback_name);
    }
    if (eh->e_type != 1U) return -1;
    if (eh->e_shentsize != sizeof(hko_elf64_shdr_t) ||
        eh->e_shnum == 0 || eh->e_shnum > HKO_ELF_MAX_SECS ||
        eh->e_shoff > size ||
        (uint64_t)eh->e_shnum * sizeof(hko_elf64_shdr_t) > size - eh->e_shoff)
        return -1;

    const hko_elf64_shdr_t *sh = (const hko_elf64_shdr_t *)(elf + eh->e_shoff);
    uint64_t sec_off[HKO_ELF_MAX_SECS];
    uint64_t sec_addr[HKO_ELF_MAX_SECS];
    memset(sec_off, 0, sizeof(sec_off));
    memset(sec_addr, 0, sizeof(sec_addr));

    uint64_t total_size = 0;
    int sym_shndx = -1;
    for (uint16_t i = 0; i < eh->e_shnum; i++) {
        if (sh[i].sh_type == HKO_SHT_SYMTAB) sym_shndx = (int)i;
        if (!(sh[i].sh_flags & HKO_SHF_ALLOC)) continue;
        if (sh[i].sh_type != HKO_SHT_NOBITS &&
            (sh[i].sh_offset > size || sh[i].sh_size > size - sh[i].sh_offset))
            return -1;
        uint64_t align = sh[i].sh_addralign > 1ULL ? sh[i].sh_addralign : 1ULL;
        if ((align & (align - 1ULL)) == 0)
            total_size = (total_size + align - 1ULL) & ~(align - 1ULL);
        sec_off[i] = total_size;
        total_size += sh[i].sh_size;
        if (total_size > (8ULL * 1024ULL * 1024ULL)) return -1;
    }
    if (total_size == 0 || sym_shndx < 0) return -1;

    const hko_elf64_shdr_t *sym_sh = &sh[sym_shndx];
    if (sym_sh->sh_entsize != sizeof(hko_elf64_sym_t) ||
        sym_sh->sh_offset > size ||
        sym_sh->sh_size > size - sym_sh->sh_offset ||
        sym_sh->sh_link >= eh->e_shnum)
        return -1;
    const hko_elf64_shdr_t *str_sh = &sh[sym_sh->sh_link];
    if (str_sh->sh_type != HKO_SHT_STRTAB || str_sh->sh_offset > size ||
        str_sh->sh_size > size - str_sh->sh_offset)
        return -1;

    const hko_elf64_sym_t *syms = (const hko_elf64_sym_t *)(elf + sym_sh->sh_offset);
    uint32_t nsyms = (uint32_t)(sym_sh->sh_size / sizeof(hko_elf64_sym_t));
    const char *strtab = (const char *)(elf + str_sh->sh_offset);
    uint64_t strtab_size = str_sh->sh_size;

    size_t pages = (size_t)((total_size + 4095ULL) / 4096ULL);
    uint64_t base = pmm_alloc_blocks(pages);
    if (!base) return -1;
    memset((void *)(uintptr_t)base, 0, pages * 4096ULL);

    for (uint16_t i = 0; i < eh->e_shnum; i++) {
        if (!(sh[i].sh_flags & HKO_SHF_ALLOC)) continue;
        sec_addr[i] = base + sec_off[i];
        if (sh[i].sh_type != HKO_SHT_NOBITS && sh[i].sh_size > 0) {
            memcpy((void *)(uintptr_t)sec_addr[i], elf + sh[i].sh_offset,
                   (size_t)sh[i].sh_size);
        }
    }

    for (uint16_t r = 0; r < eh->e_shnum; r++) {
        if (sh[r].sh_type != HKO_SHT_RELA) continue;
        uint32_t tsec = sh[r].sh_info;
        if (tsec >= eh->e_shnum || sec_addr[tsec] == 0) continue;
        if (sh[r].sh_link != (uint32_t)sym_shndx ||
            sh[r].sh_entsize != sizeof(hko_elf64_rela_t) ||
            sh[r].sh_offset > size || sh[r].sh_size > size - sh[r].sh_offset) {
            pmm_free_blocks(base, pages);
            return -1;
        }
        const hko_elf64_rela_t *relas =
            (const hko_elf64_rela_t *)(elf + sh[r].sh_offset);
        uint32_t nrelas = (uint32_t)(sh[r].sh_size / sizeof(hko_elf64_rela_t));
        for (uint32_t k = 0; k < nrelas; k++) {
            uint32_t sym_idx = (uint32_t)(relas[k].r_info >> 32);
            uint32_t rtype = (uint32_t)(relas[k].r_info & 0xFFFFFFFFU);
            if (rtype == HKO_R_X86_64_NONE) continue;
            if (sym_idx >= nsyms || relas[k].r_offset > sh[tsec].sh_size) {
                pmm_free_blocks(base, pages);
                return -1;
            }
            const hko_elf64_sym_t *sym = &syms[sym_idx];
            uint64_t sym_val = 0;
            if (sym->st_shndx == 0) {
                const char *sname = (sym->st_name < strtab_size)
                                  ? (strtab + sym->st_name) : "";
                sym_val = hkernel_lookup_export(sname);
                if (!sym_val) {
                    console_puts("[HKERNEL] unresolved symbol: ");
                    console_puts(sname);
                    console_puts("\n");
                    pmm_free_blocks(base, pages);
                    return -1;
                }
            } else if (sym->st_shndx == HKO_SHN_ABS) {
                sym_val = sym->st_value;
            } else if (sym->st_shndx < eh->e_shnum && sec_addr[sym->st_shndx]) {
                sym_val = sec_addr[sym->st_shndx] + sym->st_value;
            } else {
                pmm_free_blocks(base, pages);
                return -1;
            }

            uint64_t p_addr = sec_addr[tsec] + relas[k].r_offset;
            int64_t addend = relas[k].r_addend;
            uint8_t *loc = (uint8_t *)(uintptr_t)p_addr;
            if (rtype == HKO_R_X86_64_64) {
                if (relas[k].r_offset + 8ULL > sh[tsec].sh_size) {
                    pmm_free_blocks(base, pages);
                    return -1;
                }
                uint64_t v = (uint64_t)((int64_t)sym_val + addend);
                memcpy(loc, &v, sizeof(v));
            } else if (rtype == HKO_R_X86_64_PC32 || rtype == HKO_R_X86_64_PLT32) {
                if (relas[k].r_offset + 4ULL > sh[tsec].sh_size) {
                    pmm_free_blocks(base, pages);
                    return -1;
                }
                int64_t rel = (int64_t)sym_val + addend - (int64_t)p_addr;
                if (rel < -2147483648LL || rel > 2147483647LL) {
                    pmm_free_blocks(base, pages);
                    return -1;
                }
                int32_t rel32 = (int32_t)rel;
                memcpy(loc, &rel32, sizeof(rel32));
            } else if (rtype == HKO_R_X86_64_32) {
                if (relas[k].r_offset + 4ULL > sh[tsec].sh_size) {
                    pmm_free_blocks(base, pages);
                    return -1;
                }
                uint64_t v = (uint64_t)((int64_t)sym_val + addend);
                if (v > 0xFFFFFFFFULL) {
                    pmm_free_blocks(base, pages);
                    return -1;
                }
                uint32_t v32 = (uint32_t)v;
                memcpy(loc, &v32, sizeof(v32));
            } else if (rtype == HKO_R_X86_64_32S) {
                if (relas[k].r_offset + 4ULL > sh[tsec].sh_size) {
                    pmm_free_blocks(base, pages);
                    return -1;
                }
                int64_t v = (int64_t)sym_val + addend;
                if (v < -2147483648LL || v > 2147483647LL) {
                    pmm_free_blocks(base, pages);
                    return -1;
                }
                int32_t v32 = (int32_t)v;
                memcpy(loc, &v32, sizeof(v32));
            } else {
                pmm_free_blocks(base, pages);
                return -1;
            }
        }
    }

    hbos_module_t *mod = NULL;
    hbos_module_init_fn init_fn = NULL;
    hbos_module_unload_fn exit_fn = NULL;
    for (uint32_t i = 0; i < nsyms; i++) {
        if (syms[i].st_shndx == 0 || syms[i].st_shndx >= eh->e_shnum ||
            !sec_addr[syms[i].st_shndx] || syms[i].st_name >= strtab_size)
            continue;
        const char *sname = strtab + syms[i].st_name;
        uint64_t addr = sec_addr[syms[i].st_shndx] + syms[i].st_value;
        if (strcmp(sname, "hkernel_module_desc") == 0)
            mod = (hbos_module_t *)(uintptr_t)addr;
        else if (strcmp(sname, "hkernel_module_init") == 0)
            init_fn = (hbos_module_init_fn)(uintptr_t)addr;
        else if (strcmp(sname, "hkernel_module_exit") == 0)
            exit_fn = (hbos_module_unload_fn)(uintptr_t)addr;
    }

    return register_loaded_module(base, pages, mod, init_fn, exit_fn, fallback_name);
}

int hkernel_load_file(const char *path) {
    if (!path || !path[0]) return -1;
    vfs_node_t *node = vfs_lookup(path);
    if (!node || node->size == 0 || node->size > 4U * 1024U * 1024U)
        return -1;
    size_t fpages = ((size_t)node->size + 4095U) / 4096U;
    uint64_t fphys = pmm_alloc_blocks(fpages);
    if (!fphys) return -1;
    uint8_t *buf = (uint8_t *)(uintptr_t)fphys;
    int got = vfs_read(node, 0, buf, node->size);
    int rc = (got == (int)node->size)
           ? hkernel_load_elf(buf, (size_t)got, path)
           : -1;
    pmm_free_blocks(fphys, fpages);
    return rc;
}

int hkernel_update_file(const char *name, const char *path) {
    if (!name || !name[0] || !path || !path[0]) return -1;
    (void)hkernel_module_unload(name);
    return hkernel_load_file(path);
}

static int try_load_named_mod(const char *name) {
    if (!name || !name[0]) return -1;
    if (name[0] == '/') return hkernel_load_file(name);
    char cand[128];
    const char *exts[3] = {".so", ".hko", ""};
    for (int e = 0; e < 3; e++) {
        size_t pos = 0;
        const char *pfx = "/lib/modules/";
        for (size_t i = 0; pfx[i] && pos + 1 < sizeof(cand); i++) cand[pos++] = pfx[i];
        for (size_t i = 0; name[i] && pos + 1 < sizeof(cand); i++) {
            cand[pos++] = (name[i] == '-') ? '_' : name[i];
        }
        for (size_t i = 0; exts[e][i] && pos + 1 < sizeof(cand); i++) cand[pos++] = exts[e][i];
        cand[pos] = '\0';
        if (vfs_lookup(cand) && hkernel_load_file(cand) == 0) return 0;
    }
    return -1;
}

void hkernel_autoload_modules(void) {
    vfs_node_t *cfg = vfs_lookup("/etc/hkernel/autoload");
    if (cfg && cfg->size > 0 && cfg->size <= 2048U) {
        char buf[2049];
        int got = vfs_read(cfg, 0, buf, cfg->size);
        if (got > 0) {
            buf[got] = '\0';
            int i = 0;
            while (i < got) {
                while (i < got && (buf[i] == ' ' || buf[i] == '\t' || buf[i] == '\r' || buf[i] == '\n')) i++;
                if (i >= got) break;
                if (buf[i] == '#') { while (i < got && buf[i] != '\n') i++; continue; }
                int s = i;
                while (i < got && buf[i] != '\r' && buf[i] != '\n' && buf[i] != ' ' && buf[i] != '\t') i++;
                buf[i] = '\0';
                (void)try_load_named_mod(buf + s);
                i++;
            }
            return;
        }
    }
    if (virtio_gpu_is_ready()) (void)try_load_named_mod("linux_gpu_drm");
}
