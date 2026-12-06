; ============================================================
; HBOS GDT flush + ISR/IRQ stubs
; ============================================================

; Segment selector constants (must match cpu.h)
SEL_KCODE equ 0x08
SEL_KDATA equ 0x10

section .text
bits 64

; ============================================================
; GDT flush — void gdt_flush(uint64_t gdt_ptr_addr);
; ============================================================
global gdt_flush
gdt_flush:
    lgdt [rdi]
    ; Far return to reload CS → kernel code (selector 0x08)
    push SEL_KCODE
    lea rax, [rel .reload_cs]
    push rax
    retfq
.reload_cs:
    mov ax, SEL_KDATA
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    ret

; ============================================================
; TSS flush — void tss_flush(uint16_t sel);
; Takes the selector as a parameter now (di) instead of a hardcoded
; constant: there's one TSS descriptor per CPU core (see GDT_TSS_LOW(cpu)
; in cpu.h), not a single shared one, so the caller picks which.
; ============================================================
global tss_flush
tss_flush:
    mov ax, di
    ltr ax
    ret

; ============================================================
; ISR stubs — 32 CPU exceptions
; ============================================================
extern isr_handler

%macro ISR_NOERR 1
global isr_stub_%1
isr_stub_%1:
    push 0          ; fake error code
    push %1         ; interrupt number
    jmp isr_common
%endmacro

%macro ISR_ERR 1
global isr_stub_%1
isr_stub_%1:
    push %1         ; interrupt number (error code already on stack)
    jmp isr_common
%endmacro

ISR_NOERR 0
ISR_NOERR 1
ISR_NOERR 2
ISR_NOERR 3
ISR_NOERR 4
ISR_NOERR 5
ISR_NOERR 6
ISR_NOERR 7
ISR_ERR   8
ISR_NOERR 9
ISR_ERR   10
ISR_ERR   11
ISR_ERR   12
ISR_ERR   13
ISR_ERR   14
ISR_NOERR 15
ISR_NOERR 16
ISR_ERR   17
ISR_NOERR 18
ISR_NOERR 19
ISR_NOERR 20
ISR_NOERR 21
ISR_NOERR 22
ISR_NOERR 23
ISR_NOERR 24
ISR_NOERR 25
ISR_NOERR 26
ISR_NOERR 27
ISR_NOERR 28
ISR_NOERR 29
ISR_ERR   30
ISR_NOERR 31

; Stub address table for C code
global isr_stub_table
isr_stub_table:
%assign i 0
%rep 32
    dq isr_stub_%+i
%assign i i+1
%endrep

; ============================================================
; IRQ stubs (PIC remap: IRQ0→INT 32 … IRQ15→INT 47)
; ============================================================
extern irq_handler
extern syscall_dispatch_frame
extern linux_syscall_dispatch_frame
extern linux_signal_prepare_return
extern linux_syscall_bad_return_frame

%macro IRQ 2
global irq_stub_%1
irq_stub_%1:
    push 0
    push %2
    jmp irq_common
%endmacro

IRQ 0, 32
IRQ 1, 33
IRQ 2, 34
IRQ 3, 35
IRQ 4, 36
IRQ 5, 37
IRQ 6, 38
IRQ 7, 39
IRQ 8, 40
IRQ 9, 41
IRQ 10, 42
IRQ 11, 43
IRQ 12, 44
IRQ 13, 45
IRQ 14, 46
IRQ 15, 47

; ============================================================
; SMP：AP 自己的 LAPIC 定时器（向量 0x40）。
; 不能复用 IRQ 0 的存根——那条路径末尾会去发 8259 的 EOI，而 AP 上的
; 中断根本不是 8259 送来的。这里只借 irq_common 的寄存器保存/恢复，
; C 侧按 int_no 单独处理并发 LAPIC EOI。
; 注意：本段必须放在 irq_stub_table 的表项之前，绝不能插进表里，
; 否则表项会指向存根的机器码（实测就是这么崩的：0x6A006A40E9BC）。
; ============================================================
global smp_timer_stub
smp_timer_stub:
    push 0
    push 0x40
    jmp irq_common

; SMP：TLB shootdown（向量 0x41）。别的核释放页表后，用它通知本核
; 刷新 TLB；不刷新就会继续用已释放的映射，轻则跑飞、重则卡死。
global smp_tlb_stub
smp_tlb_stub:
    push 0
    push 0x41
    jmp irq_common

; SMP：跨核唤醒（向量 0x42）。A 核把任务排到 B 核队列后，用它叫醒 B 核，
; 否则 B 核如果正 hlt，那个任务就永远等不到调度。
global smp_resched_stub
smp_resched_stub:
    push 0
    push 0x42
    jmp irq_common

global irq_stub_table
irq_stub_table:


%assign i 0
%rep 16
    dq irq_stub_%+i
%assign i i+1
%endrep

; ============================================================
; Common ISR handler — saves all regs, calls isr_handler(regs)
; ============================================================
isr_common:
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15

    mov rdi, rsp        ; rdi = &isr_regs_t
    call isr_handler

    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax

    add rsp, 16         ; pop int_no and err_code
    iretq

; ============================================================
; Common IRQ handler — same but calls irq_handler
; ============================================================
irq_common:
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15

    mov rdi, rsp
    call irq_handler

    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax

    add rsp, 16
    iretq

; ============================================================
; Syscall ABI — int 0x80
; rax = syscall number
; rdi, rsi, rdx, r10, r8, r9 = args 0..5
; return value in rax; negative values are -errno.
; ============================================================
global syscall_int80_stub
syscall_int80_stub:
    push r9
    push r8
    push r10
    push rdx
    push rsi
    push rdi
    push rax

    mov rdi, rsp
    call syscall_dispatch_frame

    mov [rsp], rax
    pop rax
    pop rdi
    pop rsi
    pop rdx
    pop r10
    pop r8
    pop r9
    iretq

; Native x86-64 SYSCALL entry for unmodified Linux binaries.
global linux_syscall_entry
global linux_syscall_percpu_rsp

section .bss
align 16
; Per-CPU syscall scratch (16 bytes per CPU, up to GDT_MAX_CPUS=16):
;   +0: kernel_rsp (updated by tss_set_stack_cpu)
;   +8: user_rsp   (temporary scratch while IF=0 during entry)
linux_syscall_percpu_rsp: resq 32

section .text
linux_syscall_entry:
    swapgs
    mov [gs:8], rsp
    mov rsp, [gs:0]

    ; Explicit iretq frame avoids SYSRET's fixed user GDT ordering.
    push qword 0x23
    push qword [gs:8]
    swapgs
    push r11
    push qword 0x1B
    push rcx
    ; User GS/RSP are now saved on the task's kernel stack; run Linux syscalls
    ; with IF matching caller state so SMP TLB shootdowns & preemption work.
    test r11, 0x200
    jz .linux_entry_keep_cli
    sti
.linux_entry_keep_cli:

    ; Preserve the user callee-saved register set as part of the syscall
    ; return frame.  clone3 needs an exact child resume context, and signal
    ; delivery/rt_sigreturn must not silently replace these registers.
    push r15
    push r14
    push r13
    push r12
    push rbp
    push rbx
    ; Keep explicit RCX/R11 slots.  A normal SYSCALL returns its hardware
    ; clobbers (return RIP/RFLAGS) here; rt_sigreturn overwrites the slots
    ; with the interrupted exception context.
    push r11
    push rcx
    push r9
    push r8
    push r10
    push rdx
    push rsi
    push rdi
    push rax

    mov rdi, rsp
    call linux_syscall_dispatch_frame

    mov [rsp], rax
    mov rdi, rsp
    call linux_signal_prepare_return
    cli
    ; A bad CS/SS makes IRET fault in ring 0 and panic the whole machine.
    ; Check the selectors while the complete return frame is still available.
    cmp qword [rsp + 128], 0x1B
    jne .bad_linux_return
    cmp qword [rsp + 152], 0x23
    jne .bad_linux_return
.linux_return_ok:
    pop rax
    pop rdi
    pop rsi
    pop rdx
    pop r10
    pop r8
    pop r9
    pop rcx
    pop r11
    pop rbx
    pop rbp
    pop r12
    pop r13
    pop r14
    pop r15
    iretq
.bad_linux_return:
    mov rdi, rsp
    call linux_syscall_bad_return_frame
    cli
.bad_linux_return_halt:
    hlt
    jmp .bad_linux_return_halt
