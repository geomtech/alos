/* src/arch/x86_64/usermode.c - User mode support for x86-64 */
#include "usermode.h"
#include "gdt.h"
#include "cpu.h"
#include "../../kernel/klog.h"

/**
 * Initialize user mode support.
 * Sets up TSS and SYSCALL/SYSRET mechanism.
 */
void init_usermode(void)
{
    /* SYSCALL/SYSRET utilise la pile noyau par thread (TSS.RSP0 / cpus[0].syscall_kernel_rsp). */
    syscall_init_msr();

    KLOG_INFO("USERMODE", "User mode support initialized");
}
