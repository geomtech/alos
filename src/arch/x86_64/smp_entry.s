; src/arch/x86_64/smp_entry.s - Points d'entrée SMP (AP et IPI du BSP)
;
; IDT des AP : 256 stubs qui construisent le même interrupt_frame que
; interrupts.s puis passent sur la pile de scheduling du CPU avant d'appeler
; smp_ap_trap(frame, cpu). L'index du CPU est déduit du sélecteur TSS (STR),
; jamais de la base GS que le code Ring 3 peut modifier.

[BITS 64]

section .text

extern smp_ap_trap
extern smp_bsp_dispatch
extern smp_bsp_resched
extern g_idle_poll_cycles
extern scheduler_finish_switch
extern smp_ap_sched_stack_tops

%macro PUSH_ALL 0
    push rax
    push rcx
    push rdx
    push rbx
    push rbp
    push rsi
    push rdi
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15
%endmacro

%macro POP_ALL 0
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rdi
    pop rsi
    pop rbp
    pop rbx
    pop rdx
    pop rcx
    pop rax
%endmacro

; ---------------------------------------------------------------------------
; Stubs des AP
; ---------------------------------------------------------------------------
%assign i 0
%rep 256
smp_ap_vec_ %+ i:
%if i == 2
    ; NMI (IST2) : ne touche à rien, la pile de scheduling peut être active.
    iretq
%elif i == 8 || i == 18
    ; #DF / #MC : état non récupérable sur un AP.
.halt_ %+ i:
    cli
    hlt
    jmp .halt_ %+ i
%elif i == 10 || i == 11 || i == 12 || i == 13 || i == 14 || i == 17 || i == 21 || i == 29 || i == 30
    push qword i
    jmp smp_ap_common
%else
    push qword 0
    push qword i
    jmp smp_ap_common
%endif
%assign i i+1
%endrep

smp_ap_common:
    PUSH_ALL
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov rdi, rsp                    ; frame
    xor eax, eax
    str ax
    sub eax, 0x28
    shr eax, 4
    mov esi, eax                    ; index du CPU
    lea rax, [rel smp_ap_sched_stack_tops]
    mov rsp, [rax + rsi * 8]
    cld
    call smp_ap_trap
    mov rsp, rax
    POP_ALL
    add rsp, 16
    iretq

; ---------------------------------------------------------------------------
; Point d'entrée SYSCALL sur les AP : construit la même interrupt_frame que
; int 0x80 (int_no = 0x80) sur la pile noyau du thread et passe à smp_ap_common
; qui délègue au BSP via smp_ap_trap -> ap_handoff -> smp_bsp_reentry.
; ---------------------------------------------------------------------------
CPU_SYSCALL_KRSP_OFF equ 48
CPU_SYSCALL_URSP_OFF equ 56

global smp_ap_syscall_entry
smp_ap_syscall_entry:
    swapgs
    mov [gs:CPU_SYSCALL_URSP_OFF], rsp
    mov rsp, [gs:CPU_SYSCALL_KRSP_OFF]
    push qword 0x1B                     ; User SS (GDT_USER_DATA)
    push qword [gs:CPU_SYSCALL_URSP_OFF] ; User RSP
    swapgs                              ; Rétablit KERNEL_GS_BASE = &cpus[id]
    push r11                            ; User RFLAGS
    push qword 0x23                     ; User CS (GDT_USER_CODE)
    push rcx                            ; User RIP
    push qword 0                        ; error_code
    push qword 0x80                     ; int_no = 0x80
    jmp smp_ap_common

; Boucle idle des AP (Ring 0, IF=1) : toute interruption entre dans le stub.
; Boucle idle d'un AP : attente active de g_idle_poll_cycles (200 us) avant
; HLT, comme cpuidle-haltpoll sous Linux. L'IPI de reschedule qui confie un
; thread à cet AP arrive alors sur un vCPU qui tourne, sans réveil coûteux
; par l'hyperviseur. Le gestionnaire d'interruption quitte cette boucle.
global smp_ap_idle_loop
smp_ap_idle_loop:
    sti
    rdtsc
    shl rdx, 32
    or rax, rdx
    mov rcx, rax
    add rcx, [rel g_idle_poll_cycles]
.poll:
    pause
    rdtsc
    shl rdx, 32
    or rax, rdx
    cmp rax, rcx
    jb .poll
.idle:
    hlt
    jmp .idle

section .rodata
global smp_ap_vector_table
align 8
smp_ap_vector_table:
%assign i 0
%rep 256
    dq smp_ap_vec_ %+ i
%assign i i+1
%endrep

section .text

; ---------------------------------------------------------------------------
; Reprise sur le BSP d'une entrée noyau déléguée par un AP.
; Atteint par IRETQ (CPL0, IF=0) avec RSP = frame Ring 3 sauvegardée par l'AP.
; ---------------------------------------------------------------------------
global smp_bsp_reentry
smp_bsp_reentry:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov rdi, rsp
    cld
    call smp_bsp_dispatch
    test rax, rax
    jz .resume
    mov rsp, rax
    call scheduler_finish_switch
.resume:
    POP_ALL
    add rsp, 16
    iretq

; ---------------------------------------------------------------------------
; IPI de reschedule reçue par le BSP (vecteur 0xF1)
; ---------------------------------------------------------------------------
global smp_bsp_resched_stub
smp_bsp_resched_stub:
    push qword 0
    push qword 0xF1
    PUSH_ALL
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov rdi, rsp
    cld
    call smp_bsp_resched
    test rax, rax
    jz .no_switch
    mov rsp, rax
    call scheduler_finish_switch
.no_switch:
    POP_ALL
    add rsp, 16
    iretq

; Interruption parasite du LAPIC : pas d'EOI.
global smp_spurious_stub
smp_spurious_stub:
    iretq

section .note.GNU-stack noalloc noexec nowrite progbits
