/**
 * @file    vmm.c
 * @brief   虚拟内存管理器 (Virtual Memory Manager) — 4-level 分页
 *
 * 管理 x86_64 的 4 级页表结构:
 *   PML4 (Level 4) → PDPT (Level 3) → PD (Level 2) → PT (Level 1) → 4KB 页
 *
 * 当前实现使用恒等映射（虚拟地址 = 物理地址），由 boot.asm 在启动时
 * 建立 0-4GB 的 2MB 大页映射。VMM 接管后支持按需分配 4KB 页。
 *
 * 页表遍历:
 *   VMM_IDX(virt, level) 提取对应级别的 9-bit 索引
 *   level 0=PML4, 1=PDPT, 2=PD, 3=PT
 *
 * 关键设计决策:
 *   - 所有页表使用物理地址直接访问（恒等映射）
 *   - 按需创建中间页表（create=true 时自动分配）
 *   - 遇到 2MB 大页时 vmm_get_pte 返回 NULL（不支持分裂大页）
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "vmm.h"
#include "pmm.h"
#include "task.h"
#include "../smp.h"
#include "../string.h"
#include "../graphics/graphics.h"

// ============================================================
// 类型与常量定义
// ============================================================

typedef uint64_t pte_t;              /**< 页表条目类型 (64-bit) */

#define PT_ENTRIES 512               /**< 每个页表 512 个条目 (9-bit 索引) */
#define VMM_PHYS_MASK 0x000FFFFFFFFFF000ULL

/**
 * 从虚拟地址提取指定页表级别的索引
 * @param virt   虚拟地址
 * @param level  页表级别: 0=PML4, 1=PDPT, 2=PD, 3=PT
 * @return 9-bit 索引 (0-511)
 */
#define VMM_IDX(virt, level) (((virt) >> (39 - (level) * 9)) & 0x1FF)

// ============================================================
// 内部状态
// ============================================================

static uint64_t g_kernel_pml4_phys = 0; /**< 内核初始 PML4 表物理地址 */
static bool g_nx_enabled;

static inline uint64_t vmm_active_pml4_phys(void) {
    if (!g_kernel_pml4_phys) return 0;
    uint64_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    return cr3 & ~0xFFFULL;
}

static inline pte_t *vmm_active_pml4(void) {
    return (pte_t *)(uintptr_t)vmm_active_pml4_phys();
}

// ============================================================
// 页表遍历 — 获取指定虚拟地址的 PTE 指针
// ============================================================

/**
 * 遍历 4 级页表，返回指向最终 PTE 的指针
 *
 * 遍历路径: PML4 → PDPT → PD → PT → PTE
 * 如果中间级别不存在且 create=true，则自动分配新的页表。
 * 如果遇到 2MB 大页（PD 条目设置了 PS 位），返回 NULL。
 *
 * @param virt_addr  虚拟地址
 * @param create     是否在缺失时创建中间页表
 * @param flags      新页表的访问权限标志
 * @return PTE 指针，失败返回 NULL
 */
static pte_t *vmm_get_pte(uint64_t virt_addr, bool create, uint64_t flags) {
    pte_t *pml4 = vmm_active_pml4();
    if (!pml4) return NULL;

    // ---- Level 4: PML4 ----
    pte_t *pml4e = &pml4[VMM_IDX(virt_addr, VMM_PML4)];
    if (!(*pml4e & VMM_P)) {
        if (!create) return NULL;
        uint64_t phys = pmm_alloc_page();
        if (!phys) return NULL;
        pte_t *new_pt = (pte_t *)(uintptr_t)phys;
        for (int i = 0; i < PT_ENTRIES; i++) new_pt[i] = 0;
        *pml4e = phys | (flags & 0xFFF) | VMM_P | VMM_W;
    } else if (create) {
        *pml4e |= (flags & (VMM_W | VMM_U));
    }
    pte_t *pdpt = (pte_t *)(uintptr_t)(*pml4e & ~0xFFFULL);

    // ---- Level 3: PDPT ----
    pte_t *pdpte = &pdpt[VMM_IDX(virt_addr, VMM_PDPT)];
    if (!(*pdpte & VMM_P)) {
        if (!create) return NULL;
        uint64_t phys = pmm_alloc_page();
        if (!phys) return NULL;
        pte_t *new_pt = (pte_t *)(uintptr_t)phys;
        for (int i = 0; i < PT_ENTRIES; i++) new_pt[i] = 0;
        *pdpte = phys | (flags & 0xFFF) | VMM_P | VMM_W;
    } else if (create) {
        *pdpte |= (flags & (VMM_W | VMM_U));
    }
    pte_t *pd = (pte_t *)(uintptr_t)(*pdpte & ~0xFFFULL);

    // ---- Level 2: PD (Page Directory) ----
    pte_t *pde = &pd[VMM_IDX(virt_addr, VMM_PD)];
    if (*pde & VMM_P) {
        // 如果设置了 PS 位，这是 2MB 大页 — 不支持分裂
        if (*pde & VMM_PS) return NULL;
        if (create) *pde |= (flags & (VMM_W | VMM_U));
    } else {
        if (!create) return NULL;
        uint64_t phys = pmm_alloc_page();
        if (!phys) return NULL;
        pte_t *new_pt = (pte_t *)(uintptr_t)phys;
        for (int i = 0; i < PT_ENTRIES; i++) new_pt[i] = 0;
        *pde = phys | (flags & 0xFFF) | VMM_P | VMM_W;
    }

    // ---- Level 1: PT (Page Table) ----
    pte_t *pt = (pte_t *)(uintptr_t)(*pde & ~0xFFFULL);
    return &pt[VMM_IDX(virt_addr, VMM_PT)];
}

// ============================================================
// TLB 刷新
// ============================================================

/**
 * 通过重新加载 CR3 刷新整个 TLB
 * 注意: 这会刷新所有 TLB 条目，包括全局页。
 * 仅在页表结构发生跨页/全局性变化（如拆分大页、克隆地址空间）时使用；
 * 单页映射/解除映射请用 vmm_invlpg()，避免把整个 TLB 冲掉。
 */
static void vmm_flush_tlb(void) {
    uint64_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    __asm__ volatile("mov %0, %%cr3" : : "r"(cr3) : "memory");
}

static void vmm_sync_shared_tlb(void) {
    task_t *self = task_current();
    if (self && self->mm && self->mm->refs > 1 &&
        self->mm->pml4_phys == vmm_active_pml4_phys())
        smp_tlb_shootdown_mm(self->mm->pml4_phys);
}

/**
 * 精确刷新单个虚拟地址的 TLB 条目（invlpg）。
 * 单页 map/unmap/protect 只影响一个线性地址，无需全量刷新；
 * 这是缺页密集路径（ELF 装载、用户堆扩展、mmap）上的关键优化。
 */
static inline void vmm_invlpg(uint64_t virt_addr) {
    __asm__ volatile("invlpg (%0)" :: "r"((void *)(uintptr_t)virt_addr)
                     : "memory");
}

// ============================================================
// 公共 API
// ============================================================

/**
 * 初始化 VMM，接管 boot.asm 创建的页表
 * @param p4_phys  PML4 表的物理地址（从 CR3 读取）
 */
void vmm_init(uint64_t p4_phys) {
    g_kernel_pml4_phys = p4_phys;
}

/**
 * 将物理页映射到虚拟地址
 * @param virt_addr  虚拟地址（必须页对齐）
 * @param phys_addr  物理地址（必须页对齐）
 * @param flags      页标志 (VMM_P | VMM_W | VMM_U 等)
 * @return 0 成功, -1 失败
 */
static int vmm_split_large_page(uint64_t virt_2mb_aligned);

static pte_t *vmm_get_pde(uint64_t virt_addr) {
    pte_t *pml4 = vmm_active_pml4();
    if (!pml4) return NULL;
    pte_t *pml4e = &pml4[VMM_IDX(virt_addr, VMM_PML4)];
    if (!(*pml4e & VMM_P)) return NULL;
    pte_t *pdpt = (pte_t *)(uintptr_t)(*pml4e & ~0xFFFULL);
    pte_t *pdpte = &pdpt[VMM_IDX(virt_addr, VMM_PDPT)];
    if (!(*pdpte & VMM_P) || (*pdpte & VMM_PS)) return NULL;
    pte_t *pd = (pte_t *)(uintptr_t)(*pdpte & ~0xFFFULL);
    return &pd[VMM_IDX(virt_addr, VMM_PD)];
}

bool vmm_pde_present(uint64_t virt_2mb_aligned) {
    pte_t *pde = vmm_get_pde(virt_2mb_aligned);
    return pde && (*pde & VMM_P);
}

int vmm_map_huge_2mb(uint64_t virt_addr, uint64_t phys_addr, uint64_t flags) {
    if (!phys_addr || (virt_addr & 0x1FFFFFULL) || (phys_addr & 0x1FFFFFULL))
        return -1;
    pte_t *pml4 = vmm_active_pml4();
    if (!pml4) return -1;

    pte_t *pml4e = &pml4[VMM_IDX(virt_addr, VMM_PML4)];
    if (!(*pml4e & VMM_P)) {
        uint64_t pt = pmm_alloc_page();
        if (!pt) return -1;
        memset((void *)(uintptr_t)pt, 0, PAGE_SIZE);
        *pml4e = pt | VMM_P | VMM_W | (flags & VMM_U);
    } else {
        *pml4e |= (flags & (VMM_W | VMM_U));
    }
    pte_t *pdpt = (pte_t *)(uintptr_t)(*pml4e & ~0xFFFULL);

    pte_t *pdpte = &pdpt[VMM_IDX(virt_addr, VMM_PDPT)];
    if (!(*pdpte & VMM_P)) {
        uint64_t pt = pmm_alloc_page();
        if (!pt) return -1;
        memset((void *)(uintptr_t)pt, 0, PAGE_SIZE);
        *pdpte = pt | VMM_P | VMM_W | (flags & VMM_U);
    } else {
        if (*pdpte & VMM_PS) return -1;
        *pdpte |= (flags & (VMM_W | VMM_U));
    }
    pte_t *pd = (pte_t *)(uintptr_t)(*pdpte & ~0xFFFULL);

    pte_t *pde = &pd[VMM_IDX(virt_addr, VMM_PD)];
    if (*pde & VMM_P) return -1;
    uint64_t permitted = flags & (0xFFFULL & ~(uint64_t)VMM_PS);
    if (g_nx_enabled) permitted |= (flags & VMM_NX);
    *pde = (phys_addr & ~0x1FFFFFULL) | permitted | VMM_PS | VMM_P;
    vmm_invlpg(virt_addr);
    return 0;
}

int vmm_map_page(uint64_t virt_addr, uint64_t phys_addr, uint64_t flags) {
    /* 物理地址 0 是非法映射目标：PMM 的空闲页链表不会把 0 当有效页返回，
     * 任何映射到物理 0 的页表项都是 bug。这里直接拒绝并留一行日志。
     *
     * 注意（更正一条曾经的误判）：曾据 `[PF] ... pte=0x8000000000000267`
     * 判定"页表项物理地址=0"，那是**错的** —— vmm_get_page_flags() 只把
     * 低 12 位与 NX 返回给调用者，物理地址位被它自己屏蔽掉了，打印出来的
     * 那个值本来就不含物理页号。真正的用户态写故障原因在别处（见
     * mmap 的 memfd/共享内存路径）。这条守卫保留，但不要拿它当那次故障
     * 的解释。 */
    if (!phys_addr) {
        console_puts("[VMM] map_page: phys=0 (bad mapping rejected)\n");
        return -1;
    }
    pte_t *pte = vmm_get_pte(virt_addr, true, flags);
    if (!pte) return -1;
    uint64_t permitted = flags & 0xFFFULL;
    if (g_nx_enabled) permitted |= flags & VMM_NX;
    *pte = (phys_addr & ~0xFFFULL) | permitted | VMM_P;
    vmm_invlpg(virt_addr);          /* 单页精确刷新，不冲掉整个 TLB */
    return 0;
}

int vmm_identity_map_2m(uint64_t start, uint64_t end, uint64_t flags) {
    const uint64_t HUGE = 2ULL * 1024 * 1024;
    pte_t *pml4 = vmm_active_pml4();
    if (!pml4) return -1;
    if (start & (HUGE - 1)) return -1;
    end = (end + HUGE - 1) & ~(HUGE - 1);
    if (end <= start) return 0;

    uint64_t permitted = flags & 0xFFFULL;
    for (uint64_t va = start; va < end; va += HUGE) {
        pte_t *pml4e = &pml4[VMM_IDX(va, VMM_PML4)];
        if (!(*pml4e & VMM_P)) {
            uint64_t phys = pmm_alloc_page();
            if (!phys) return -1;
            memset((void *)(uintptr_t)phys, 0, PAGE_SIZE);
            *pml4e = phys | VMM_P | VMM_W;
        }
        pte_t *pdpt = (pte_t *)(uintptr_t)(*pml4e & ~0xFFFULL);
        pte_t *pdpte = &pdpt[VMM_IDX(va, VMM_PDPT)];
        if (!(*pdpte & VMM_P)) {
            uint64_t phys = pmm_alloc_page();
            if (!phys) return -1;
            memset((void *)(uintptr_t)phys, 0, PAGE_SIZE);
            *pdpte = phys | VMM_P | VMM_W;
        }
        if (*pdpte & VMM_PS) continue;   /* 已被 1 GiB 大页覆盖 */
        pte_t *pd = (pte_t *)(uintptr_t)(*pdpte & ~0xFFFULL);
        pte_t *pde = &pd[VMM_IDX(va, VMM_PD)];
        if (!(*pde & VMM_P))
            *pde = (va & ~(HUGE - 1)) | permitted | VMM_PS | VMM_P;
    }

    uint64_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    __asm__ volatile("mov %0, %%cr3" :: "r"(cr3) : "memory");
    return 0;
}

void vmm_set_nx_enabled(bool enabled) {
    g_nx_enabled = enabled;
}

uint64_t vmm_get_page_flags(uint64_t virt_addr) {
    pte_t *pde = vmm_get_pde(virt_addr);
    if (pde && (*pde & VMM_P) && (*pde & VMM_PS))
        return *pde & (0xFFFULL | VMM_NX);
    pte_t *pte = vmm_get_pte(virt_addr, false, 0);
    if (!pte || !(*pte & VMM_P)) return 0;
    return *pte & (0xFFFULL | VMM_NX);
}

static int vmm_resolve_cow(uint64_t virt_addr, bool force) {
    uint64_t page_addr = virt_addr & ~(uint64_t)(PAGE_SIZE - 1);
    pte_t *pte = vmm_get_pte(page_addr, false, 0);
    if (!pte || !(*pte & VMM_P) || !(*pte & VMM_U) ||
        !(*pte & VMM_OWNED) || !(*pte & VMM_COW))
        return 0;
    if (!force && !(*pte & VMM_COW_W)) return 0;

    uint64_t old_entry = *pte;
    uint64_t old_phys = old_entry & VMM_PHYS_MASK;
    uint16_t references = pmm_page_refcount(old_phys);
    if (!references) return -1;

    if (references == 1) {
        *pte = (old_entry & ~(VMM_COW | VMM_COW_W)) | VMM_W;
    } else {
        uint64_t new_phys = pmm_alloc_page();
        if (!new_phys) return -1;
        memcpy((void *)(uintptr_t)new_phys,
               (const void *)(uintptr_t)old_phys, PAGE_SIZE);
        *pte = (old_entry & ~(VMM_PHYS_MASK | VMM_COW | VMM_COW_W)) |
               new_phys | VMM_W | VMM_OWNED;
        /* Other threads in this mm must stop reading the old physical page
         * before its reference can be returned to the allocator. */
        vmm_invlpg(page_addr);
        vmm_sync_shared_tlb();
        pmm_free_page(old_phys);
    }
    __asm__ volatile("invlpg (%0)" :: "r"((void *)(uintptr_t)page_addr) :
                     "memory");
    return 1;
}

int vmm_handle_cow_fault(uint64_t virt_addr) {
    task_mm_t *locked_mm __attribute__((cleanup(task_mm_unlock))) =
        task_mm_lock_current();
    /* A peer may already have resolved this fault while we waited. */
    pte_t *pte = vmm_get_pte(virt_addr, false, 0);
    if (pte && (*pte & (VMM_P | VMM_U | VMM_W)) == (VMM_P | VMM_U | VMM_W)) {
        vmm_invlpg(virt_addr);
        return 1;
    }
    return vmm_resolve_cow(virt_addr, false);
}

int vmm_make_page_private(uint64_t virt_addr) {
    return vmm_resolve_cow(virt_addr, true);
}

int vmm_protect_page(uint64_t virt_addr, uint64_t flags) {
    pte_t *pde = vmm_get_pde(virt_addr);
    if (pde && (*pde & VMM_P) && (*pde & VMM_PS)) {
        if (vmm_split_large_page(virt_addr & ~0x1FFFFFULL) < 0) return -1;
    }
    pte_t *pte = vmm_get_pte(virt_addr, false, 0);
    if (!pte || !(*pte & VMM_P)) return -1;
    if ((flags & VMM_W) && (*pte & VMM_COW)) {
        if (vmm_make_page_private(virt_addr) < 0) return -1;
        pte = vmm_get_pte(virt_addr, false, 0);
        if (!pte || !(*pte & VMM_P)) return -1;
    }
    uint64_t permissions = flags & (VMM_W | VMM_U);
    if (g_nx_enabled) permissions |= flags & VMM_NX;
    *pte = (*pte & ~(VMM_W | VMM_U | VMM_NX)) | permissions;
    if (!(flags & VMM_W)) *pte &= ~VMM_COW_W;
    __asm__ volatile("invlpg (%0)" :: "r"((void *)(uintptr_t)virt_addr) :
                     "memory");
    vmm_sync_shared_tlb();
    return 0;
}

void vmm_protect_range(uint64_t virt_addr, uint64_t length, uint64_t flags) {
    uint64_t permissions = flags & (VMM_W | VMM_U);
    if (g_nx_enabled) permissions |= flags & VMM_NX;
    int changed = 0;
    for (uint64_t offset = 0; offset < length; ) {
        uint64_t va = virt_addr + offset;
        pte_t *pde = vmm_get_pde(va);
        if (pde && (*pde & VMM_P) && (*pde & VMM_PS)) {
            if ((va & 0x1FFFFFULL) == 0 && (length - offset) >= 0x200000ULL) {
                *pde = (*pde & ~(VMM_W | VMM_U | VMM_NX)) | permissions;
                if (!(flags & VMM_W)) *pde &= ~VMM_COW_W;
                vmm_invlpg(va);
                changed = 1;
                offset += 0x200000ULL;
                continue;
            }
            if (vmm_split_large_page(va & ~0x1FFFFFULL) < 0) {
                offset += PAGE_SIZE;
                continue;
            }
        }
        pte_t *pte = vmm_get_pte(va, false, 0);
        if (pte && (*pte & VMM_P)) {
            *pte = (*pte & ~(VMM_W | VMM_U | VMM_NX)) | permissions;
            if (!(flags & VMM_W)) *pte &= ~VMM_COW_W;
            vmm_invlpg(va);
            changed = 1;
        }
        offset += PAGE_SIZE;
    }
    if (changed) vmm_sync_shared_tlb();
}

/**
 * 取消虚拟地址的映射
 */
void vmm_unmap_page(uint64_t virt_addr) {
    pte_t *pde = vmm_get_pde(virt_addr);
    if (pde && (*pde & VMM_P) && (*pde & VMM_PS)) {
        if (vmm_split_large_page(virt_addr & ~0x1FFFFFULL) < 0) return;
    }
    pte_t *pte = vmm_get_pte(virt_addr, false, 0);
    if (!pte) return;
    *pte = 0;
    vmm_invlpg(virt_addr);          /* 单页精确刷新 */
    vmm_sync_shared_tlb();
}

void vmm_release_page(uint64_t virt_addr) {
    pte_t *pde = vmm_get_pde(virt_addr);
    if (pde && (*pde & VMM_P) && (*pde & VMM_PS)) {
        if (vmm_split_large_page(virt_addr & ~0x1FFFFFULL) < 0) return;
    }
    pte_t *pte = vmm_get_pte(virt_addr, false, 0);
    if (!pte || !(*pte & VMM_P)) return;
    uint64_t entry = *pte;
    *pte = 0;
    __asm__ volatile("invlpg (%0)" :: "r"((void *)(uintptr_t)virt_addr) :
                     "memory");
    vmm_sync_shared_tlb();
    /* Each owned PTE contributes one PMM reference. pmm_free_page drops
     * that reference and frees only at zero, including shared COW pages. */
    if (entry & VMM_OWNED)
        pmm_free_page(entry & VMM_PHYS_MASK);
}

size_t vmm_release_range(uint64_t virt_addr, size_t pages) {
    if (!pages) return 0;
    size_t freed_owned = 0;
    uint64_t batch[64];
    size_t i = 0;
    while (i < pages) {
        uint64_t va_chk = virt_addr + i * PAGE_SIZE;
        pte_t *pde = vmm_get_pde(va_chk);
        if (pde && (*pde & VMM_P) && (*pde & VMM_PS)) {
            if ((va_chk & 0x1FFFFFULL) == 0 && (pages - i) >= 512) {
                uint64_t entry = *pde;
                *pde = 0;
                vmm_invlpg(va_chk);
                vmm_sync_shared_tlb();
                if (entry & VMM_OWNED) {
                    pmm_free_blocks(entry & VMM_PHYS_MASK & ~0x1FFFFFULL, 512);
                    freed_owned += 512;
                }
                i += 512;
                continue;
            }
            if (vmm_split_large_page(va_chk & ~0x1FFFFFULL) < 0) {
                i++;
                continue;
            }
        }
        size_t n_owned = 0;
        int unmapped = 0;
        while (i < pages && n_owned < 64) {
            uint64_t va = virt_addr + i * PAGE_SIZE;
            if ((va & 0x1FFFFFULL) == 0 && (pages - i) >= 512) {
                pte_t *hp = vmm_get_pde(va);
                if (hp && (*hp & VMM_P) && (*hp & VMM_PS)) break;
            }
            pte_t *hp = vmm_get_pde(va);
            if (hp && (*hp & VMM_P) && (*hp & VMM_PS)) {
                if (vmm_split_large_page(va & ~0x1FFFFFULL) < 0) {
                    i++;
                    continue;
                }
            }
            i++;
            pte_t *pte = vmm_get_pte(va, false, 0);
            if (!pte || !(*pte & VMM_P)) continue;
            uint64_t entry = *pte;
            *pte = 0;
            vmm_invlpg(va);
            unmapped = 1;
            if (entry & VMM_OWNED) {
                batch[n_owned++] = entry & VMM_PHYS_MASK;
                freed_owned++;
            }
        }
        if (unmapped) vmm_sync_shared_tlb();
        for (size_t k = 0; k < n_owned; k++)
            pmm_free_page(batch[k]);
    }
    return freed_owned;
}

/**
 * 获取虚拟地址对应的物理地址
 * @param virt_addr  虚拟地址
 * @return 物理地址，0 表示未映射
 */
uint64_t vmm_get_phys(uint64_t virt_addr) {
    pte_t *pml4 = vmm_active_pml4();
    if (!pml4) return 0;

    // PML4 (Level 4)
    pte_t *pml4e = &pml4[VMM_IDX(virt_addr, VMM_PML4)];
    if (!(*pml4e & VMM_P)) return 0;

    // PDPT (Level 3)
    pte_t *pdpt = (pte_t *)(uintptr_t)(*pml4e & ~0xFFFULL);
    pte_t *pdpte = &pdpt[VMM_IDX(virt_addr, VMM_PDPT)];
    if (!(*pdpte & VMM_P)) return 0;
    if (*pdpte & VMM_PS) {
        return (*pdpte & VMM_PHYS_MASK & ~((1ULL << 30) - 1)) |
               (virt_addr & ((1ULL << 30) - 1));
    }

    // PD (Level 2)
    pte_t *pd = (pte_t *)(uintptr_t)(*pdpte & ~0xFFFULL);
    pte_t *pde = &pd[VMM_IDX(virt_addr, VMM_PD)];
    if (!(*pde & VMM_P)) return 0;
    if (*pde & VMM_PS) {
        return (*pde & VMM_PHYS_MASK & ~((1ULL << 21) - 1)) |
               (virt_addr & ((1ULL << 21) - 1));
    }

    // PT (Level 1)
    pte_t *pt = (pte_t *)(uintptr_t)(*pde & ~0xFFFULL);
    pte_t *pte = &pt[VMM_IDX(virt_addr, VMM_PT)];
    if (!(*pte & VMM_P)) return 0;

    // 4KB page
    return (*pte & VMM_PHYS_MASK) | (virt_addr & 0xFFF);
}

/**
 * 在指定虚拟地址分配并映射一个物理页
 * @param virt_addr  虚拟地址（页对齐）
 * @param flags      页标志
 * @return 虚拟地址，0 表示失败
 */
uint64_t vmm_alloc_page_at(uint64_t virt_addr, uint64_t flags) {
    uint64_t phys = pmm_alloc_page();
    if (!phys) return 0;
    if (vmm_map_page(virt_addr, phys, flags | VMM_OWNED) != 0) {
        pmm_free_page(phys);  // 映射失败，释放物理页
        return 0;
    }
    return virt_addr;
}

/** 获取当前 PML4 表的物理地址 */
uint64_t vmm_get_pml4(void) { return vmm_active_pml4_phys(); }

/*
 * User PML4 entries must not share lower-level page-table pages.  The old
 * shallow PML4 copy let munmap() in one process clear another process's PTE.
 * High-half kernel entries stay shared; lower-half table pages are cloned.
 * VMM_OWNED distinguishes private PMM frames from borrowed memfd/MMIO frames.
 */
static void destroy_table(uint64_t table_phys, int level);

static uint64_t clone_table(uint64_t source_phys, int level,
                            bool copy_user_pages, bool omit_user_pages) {
    uint64_t destination_phys = pmm_alloc_page();
    if (!destination_phys) return 0;
    pte_t *source = (pte_t *)(uintptr_t)source_phys;
    pte_t *destination = (pte_t *)(uintptr_t)destination_phys;
    memset(destination, 0, PAGE_SIZE);

    for (int index = 0; index < PT_ENTRIES; index++) {
        uint64_t entry = source[index];
        if (!(entry & VMM_P)) continue;

        if (level == VMM_PT) {
            if (omit_user_pages && (entry & VMM_U)) continue;
            if (copy_user_pages && (entry & VMM_OWNED) &&
                (entry & VMM_U)) {
                uint64_t physical = entry & VMM_PHYS_MASK;
                /* Kernel copyout currently writes directly with CR0.WP=0.
                 * Writable pages therefore need a private child copy now;
                 * sharing them would let read/recv/stat corrupt the parent's
                 * stack or heap without triggering a user COW fault. */
                if (entry & (VMM_W | VMM_COW_W)) {
                    uint64_t page = pmm_alloc_page();
                    if (!page) goto fail;
                    memcpy((void *)(uintptr_t)page,
                           (const void *)(uintptr_t)physical, PAGE_SIZE);
                    destination[index] = (entry & ~(VMM_PHYS_MASK | VMM_COW | VMM_COW_W)) |
                                          page | VMM_W | VMM_OWNED;
                    continue;
                }
                if (pmm_retain_page(physical) < 0) goto fail;
                uint64_t shared = entry | VMM_COW;
                if (entry & VMM_W)
                    shared = (shared & ~VMM_W) | VMM_COW_W;
                source[index] = shared;
                destination[index] = shared;
            } else if (copy_user_pages && (entry & VMM_OWNED)) {
                uint64_t page = pmm_alloc_page();
                if (!page) goto fail;
                memcpy((void *)(uintptr_t)page,
                       (const void *)(uintptr_t)(entry & VMM_PHYS_MASK),
                       PAGE_SIZE);
                destination[index] =
                    (entry & ~VMM_PHYS_MASK) | page | VMM_OWNED;
            } else {
                destination[index] = entry;
            }
            continue;
        }

        if ((level == VMM_PDPT || level == VMM_PD) && (entry & VMM_PS)) {
            if (omit_user_pages && (entry & VMM_U)) continue;
            if (level == VMM_PD && copy_user_pages && (entry & VMM_OWNED)) {
                uint64_t src_phys = entry & VMM_PHYS_MASK & ~0x1FFFFFULL;
                uint64_t new_phys = pmm_alloc_aligned_blocks(512, 512);
                if (!new_phys) goto fail;
                memcpy((void *)(uintptr_t)new_phys,
                       (const void *)(uintptr_t)src_phys, 2ULL * 1024 * 1024);
                destination[index] = new_phys | (entry & (0xFFFULL | VMM_NX)) |
                                     VMM_PS | VMM_OWNED;
                continue;
            }
            destination[index] = entry;
            continue;
        }

        uint64_t child = clone_table(entry & VMM_PHYS_MASK, level + 1,
                                     copy_user_pages, omit_user_pages);
        if (!child) goto fail;
        destination[index] = (entry & ~VMM_PHYS_MASK) | child;
    }
    return destination_phys;

fail:
    destroy_table(destination_phys, level);
    return 0;
}

static void destroy_table(uint64_t table_phys, int level) {
    if (!table_phys) return;
    pte_t *table = (pte_t *)(uintptr_t)table_phys;
    for (int index = 0; index < PT_ENTRIES; index++) {
        uint64_t entry = table[index];
        if (!(entry & VMM_P)) continue;
        if (level == VMM_PT) {
            if (entry & VMM_OWNED)
                pmm_free_page(entry & VMM_PHYS_MASK);
        } else if (level == VMM_PD && (entry & VMM_PS)) {
            if (entry & VMM_OWNED)
                pmm_free_blocks(entry & VMM_PHYS_MASK & ~0x1FFFFFULL, 512);
        } else if (!((level == VMM_PDPT || level == VMM_PD) &&
                     (entry & VMM_PS))) {
            destroy_table(entry & VMM_PHYS_MASK, level + 1);
        }
    }
    pmm_free_page(table_phys);
}

static uint64_t clone_lower_half(uint64_t src_p4_phys,
                                 bool copy_user_pages,
                                 bool omit_user_pages) {
    if (!src_p4_phys) return 0;
    uint64_t new_p4_phys = pmm_alloc_page();
    if (!new_p4_phys) return 0;
    pte_t *source = (pte_t *)(uintptr_t)src_p4_phys;
    pte_t *destination = (pte_t *)(uintptr_t)new_p4_phys;
    memset(destination, 0, PAGE_SIZE);

    for (int index = 256; index < PT_ENTRIES; index++)
        destination[index] = source[index];
    for (int index = 0; index < 256; index++) {
        uint64_t entry = source[index];
        if (!(entry & VMM_P)) continue;
        uint64_t child = clone_table(entry & VMM_PHYS_MASK, VMM_PDPT,
                                     copy_user_pages, omit_user_pages);
        if (!child) {
            for (int done = 0; done < index; done++)
                if (destination[done] & VMM_P)
                    destroy_table(destination[done] & VMM_PHYS_MASK,
                                  VMM_PDPT);
            pmm_free_page(new_p4_phys);
            return 0;
        }
        destination[index] = (entry & ~VMM_PHYS_MASK) | child;
    }
    return new_p4_phys;
}

uint64_t vmm_create_address_space(void) {
    return clone_lower_half(g_kernel_pml4_phys, false, true);
}

uint64_t vmm_clone_address_space(uint64_t src_p4_phys) {
    uint64_t clone = clone_lower_half(src_p4_phys, true, false);
    /* Even a partial clone can have write-protected source PTEs. Parent
     * pthreads on other CPUs must observe COW before the child is published. */
    if (src_p4_phys == vmm_active_pml4_phys()) vmm_flush_tlb();
    vmm_sync_shared_tlb();
    return clone;
}

void vmm_destroy_address_space(uint64_t pml4_phys) {
    if (!pml4_phys || pml4_phys == g_kernel_pml4_phys) return;
    pte_t *pml4 = (pte_t *)(uintptr_t)pml4_phys;
    for (int index = 0; index < 256; index++)
        if (pml4[index] & VMM_P)
            destroy_table(pml4[index] & VMM_PHYS_MASK, VMM_PDPT);
    pmm_free_page(pml4_phys);
}

/**
 * 加载新 PML4 到 CR3。
 *
 * 优化: 若目标地址空间与当前 CR3 已加载的相同（同一进程的多个线程共享
 * mm，线程间切换即属此列），直接返回，跳过 CR3 写入。写 CR3 会作废整个
 * TLB（除全局页），在线程密集负载下是显著的隐性开销；地址空间未变时
 * TLB 内容依然有效，无需刷新。
 *
 * 这里用"读 CR3 比较"而非缓存变量：CR3 是每核状态，全局缓存会让其他
 * 核心错误地跳过它本该执行的写入。读 CR3 本身不刷 TLB，代价远低于写。
 * 低 12 位是 PCID/标志位，比较时屏蔽。
 */
void vmm_set_pml4(uint64_t pml4_phys) {
    uint64_t current;
    __asm__ volatile("mov %%cr3, %0" : "=r"(current));
    if ((current & ~0xFFFULL) == (pml4_phys & ~0xFFFULL))
        return;                              /* 同一地址空间：免写 CR3 */
    __asm__ volatile("mov %0, %%cr3" :: "r"(pml4_phys) : "memory");
}

/* 4GB 物理基址在 6GiB 内存下会撞上 2MB 大页恒等映射；放到高半核 MMIO 空间
 * (PML4[288], 所有地址空间在 clone_lower_half 里共享高 256 项)。 */
static uint64_t g_next_mmio_virt = 0xFFFF900000000000ULL;

void *vmm_map_mmio(uint64_t phys_addr, size_t size) {
    uint64_t virt_start = g_next_mmio_virt;
    for (size_t off = 0; off < size; off += PAGE_SIZE) {
        if (vmm_map_page(virt_start + off, phys_addr + off,
                         VMM_P | VMM_W | VMM_CD) != 0)
            return NULL;
    }
    if (g_kernel_pml4_phys) {
        pte_t *active = vmm_active_pml4();
        pte_t *kernel = (pte_t *)(uintptr_t)g_kernel_pml4_phys;
        if (active && kernel && active != kernel) {
            uint64_t idx = VMM_IDX(virt_start, VMM_PML4);
            if (!(kernel[idx] & VMM_P)) kernel[idx] = active[idx];
        }
    }
    g_next_mmio_virt += size;
    return (void *)(uintptr_t)virt_start;
}

uint64_t vmm_virt_to_phys(uint64_t virt_addr) {
    return vmm_get_phys(virt_addr);
}

/**
 * 将覆盖 virt_2mb_aligned（必须 2MB 对齐）的 boot.asm 大页拆分成 512 个
 * 4KB 页表条目，保持原有的物理地址映射和访问标志不变（只是粒度变细）。
 * 拆分后调用者可以对其中某几个 4KB 条目单独设置不同的缓存属性，而不影响
 * 同一 2MB 区域内其余、与目标范围无关的物理内存。
 * @return 0 成功，-1 失败（不是大页，或分配新页表失败）
 */
static int vmm_split_large_page(uint64_t virt_2mb_aligned) {
    pte_t *pml4 = vmm_active_pml4();
    if (!pml4) return -1;

    pte_t *pml4e = &pml4[VMM_IDX(virt_2mb_aligned, VMM_PML4)];
    if (!(*pml4e & VMM_P)) return -1;
    pte_t *pdpt = (pte_t *)(uintptr_t)(*pml4e & ~0xFFFULL);

    pte_t *pdpte = &pdpt[VMM_IDX(virt_2mb_aligned, VMM_PDPT)];
    if (!(*pdpte & VMM_P)) return -1;
    pte_t *pd = (pte_t *)(uintptr_t)(*pdpte & ~0xFFFULL);

    pte_t *pde = &pd[VMM_IDX(virt_2mb_aligned, VMM_PD)];
    if (!(*pde & VMM_P) || !(*pde & VMM_PS)) return -1; // 不存在，或已经不是大页

    uint64_t large_phys_base =
        *pde & VMM_PHYS_MASK & ~((1ULL << 21) - 1);
    uint64_t flags = (*pde & (0xFFFULL | VMM_NX)) & ~(uint64_t)VMM_PS;

    uint64_t new_pt_phys = pmm_alloc_page();
    if (!new_pt_phys) return -1;
    pte_t *new_pt = (pte_t *)(uintptr_t)new_pt_phys;
    for (int i = 0; i < PT_ENTRIES; i++) {
        new_pt[i] = (large_phys_base + (uint64_t)i * PAGE_SIZE) | flags;
    }

    *pde = new_pt_phys | (flags & (VMM_W | VMM_U)) | VMM_P;
    vmm_flush_tlb();
    vmm_sync_shared_tlb();
    return 0;
}

int vmm_set_range_wc(uint64_t phys_addr, uint64_t size) {
    pte_t *pml4 = vmm_active_pml4();
    if (!pml4 || size == 0) return -1;

    uint64_t start = phys_addr & ~(PAGE_SIZE - 1);
    uint64_t end = (phys_addr + size + PAGE_SIZE - 1) & ~((uint64_t)PAGE_SIZE - 1);

    // 先把范围内涉及到的每个 2MB 大页都拆分成 4KB 页
    const uint64_t LARGE_PAGE_SIZE = 1ULL << 21;
    for (uint64_t va = start & ~(LARGE_PAGE_SIZE - 1); va < end; va += LARGE_PAGE_SIZE) {
        pte_t *pml4e = &pml4[VMM_IDX(va, VMM_PML4)];
        if (!(*pml4e & VMM_P)) continue;
        pte_t *pdpt = (pte_t *)(uintptr_t)(*pml4e & ~0xFFFULL);
        pte_t *pdpte = &pdpt[VMM_IDX(va, VMM_PDPT)];
        if (!(*pdpte & VMM_P)) continue;
        pte_t *pd = (pte_t *)(uintptr_t)(*pdpte & ~0xFFFULL);
        pte_t *pde = &pd[VMM_IDX(va, VMM_PD)];
        if ((*pde & VMM_P) && (*pde & VMM_PS)) {
            if (vmm_split_large_page(va) != 0) return -1;
        }
    }

    // 现在范围内全部是 4KB 粒度了，逐页设置 WC，清除 CD
    for (uint64_t va = start; va < end; va += PAGE_SIZE) {
        pte_t *pte = vmm_get_pte(va, false, 0);
        if (!pte) return -1;
        *pte = (*pte & ~(uint64_t)VMM_CD) | VMM_WC;
    }
    vmm_flush_tlb();
    return 0;
}
