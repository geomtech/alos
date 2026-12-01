/* src/arch/x86_64/smp.c - SMP maître/esclave
 *
 * Phase 1 : les AP sont démarrés par la requête MP de Limine, reçoivent leur
 * propre pile, TSS, bloc par CPU et une configuration CR0/CR4/EFER/PAT/xstate
 * identique au BSP, puis activent leur LAPIC.
 *
 * Les AP exécutent le code Ring 3 des threads publiés par le scheduler et
 * les chemins rapides noyau compatibles SMP. Pour les autres entrées, l'AP
 * sauvegarde le thread et construit une trame noyau vers smp_bsp_reentry.
 *
 * La ligne de commande « nosmp » conserve le comportement de phase 1 (AP
 * parqués en cli; hlt).
 */
#include "smp.h"
#include "apic.h"
#include "cpu.h"
#include "gdt.h"
#include "idt.h"
#include "xstate.h"
#include "io.h"
#include "../../include/limine.h"
#include "../../kernel/klog.h"
#include "../../kernel/timer.h"
#include "../../kernel/thread.h"
#include "../../kernel/process.h"
#include "../../kernel/syscall.h"
#include "../../kernel/kprof.h"
#include "../../kernel/futex.h"
#include "../../kernel/mmio/mmio.h"
#include "../../mm/vmm.h"
#include "../../mm/vm.h"
#include <stdbool.h>
#include <stddef.h>

#define SMP_AP_STACK_SIZE 16384
#define SMP_SCHED_STACK_SIZE 8192
#define SMP_IST_STACK_SIZE 4096
#define SMP_AP_TIMEOUT_MS 1000

#define APIC_BASE_ENABLE (1ULL << 11)
#define APIC_BASE_X2APIC (1ULL << 10)
#define APIC_BASE_ADDR_MASK 0x000FFFFFFFFFF000ULL

#define LAPIC_REG_ID 0x020
#define LAPIC_REG_TPR 0x080
#define LAPIC_REG_EOI 0x0B0
#define LAPIC_REG_SVR 0x0F0
#define LAPIC_REG_ICR_LOW 0x300
#define LAPIC_REG_ICR_HIGH 0x310
#define LAPIC_REG_LVT_TIMER 0x320
#define LAPIC_REG_LVT_LINT0 0x350
#define LAPIC_REG_LVT_LINT1 0x360
#define LAPIC_REG_LVT_ERROR 0x370
#define LAPIC_REG_TIMER_INIT 0x380
#define LAPIC_REG_TIMER_CUR 0x390
#define LAPIC_REG_TIMER_DIV 0x3E0
#define LAPIC_SVR_ENABLE 0x100
#define LAPIC_SPURIOUS_VECTOR 0xFF
#define LAPIC_LVT_MASKED 0x10000
#define LAPIC_TIMER_PERIODIC (1u << 17)
#define LAPIC_ICR_ASSERT 0x4000
#define LAPIC_ICR_NMI 0x400 /* livraison NMI (vecteur ignoré) */
#define LAPIC_ICR_PENDING (1u << 12)
#define X2APIC_MSR(reg) (0x800 + ((reg) >> 4))

#define SMP_VEC_TIMER 0xF0
#define SMP_VEC_RESCHED 0xF1
#define SMP_VEC_TLB 0xF2

#define SMP_AP_ERR_GS 1
#define SMP_AP_ERR_XSTATE 2
#define SMP_AP_ERR_LAPIC 3
#define SMP_AP_ERR_TIMEOUT 4
#define SMP_AP_ERR_TRAP 0x100 /* + vecteur : exception noyau sur un AP */

__attribute__((used, section(".limine_requests"))) static volatile struct
    limine_mp_request mp_request = {
        .id = LIMINE_MP_REQUEST_ID, .revision = 0, .flags = 0};

__attribute__((used, section(".limine_requests"))) static volatile struct
    limine_executable_cmdline_request cmdline_request = {
        .id = LIMINE_EXECUTABLE_CMDLINE_REQUEST_ID, .revision = 0};

static struct smp_cpu cpus[SMP_MAX_CPUS];
static uint8_t ap_stacks[SMP_MAX_CPUS][SMP_AP_STACK_SIZE]
    __attribute__((aligned(16)));
static uint8_t ap_sched_stacks[SMP_MAX_CPUS][SMP_SCHED_STACK_SIZE]
    __attribute__((aligned(16)));
static uint8_t ap_ist_stacks[SMP_MAX_CPUS][3][SMP_IST_STACK_SIZE]
    __attribute__((aligned(16)));

/* Sommet de la pile de scheduling de chaque AP (lu par smp_entry.s). */
uint64_t smp_ap_sched_stack_tops[SMP_MAX_CPUS];

static struct idt_entry park_idt[IDT_ENTRIES] __attribute__((aligned(16)));
static struct idt_ptr park_idtr;
static struct idt_entry ap_idt[IDT_ENTRIES] __attribute__((aligned(16)));
static struct idt_ptr ap_idtr;

/* Configuration du BSP copiée telle quelle par chaque AP (lecture seule). */
static struct {
  uint64_t cr3, cr0, cr4, efer, pat, star, lstar, sfmask;
  uint64_t apic_phys;
  volatile uint8_t *lapic;
  uint32_t x2apic;
} bsp_cfg;

static uint32_t online_count = 1;
static uint32_t detected_count = 1;
static uint32_t ap_last_index; /* plus grand index d'AP démarré */
static bool smp_enabled = true;
static bool smp_ready;          /* LAPIC du BSP, IDT des AP, timer prêts */
static volatile uint32_t bsp_gs_ready;
static volatile uint32_t sched_active;
static uint32_t idle_mask; /* bit n : AP n inactif, disponible pour un réveil */
static volatile uint64_t shootdown_resends; /* IPI TLB renvoyées */
static uint32_t lapic_ticks_per_ms;

extern void idt_flush(uint64_t idtr_ptr);
extern uint64_t smp_ap_vector_table[256];
extern void smp_ap_idle_loop(void);
extern void smp_ap_syscall_entry(void);
extern void smp_bsp_reentry(void);
extern void smp_bsp_resched_stub(void);
extern void smp_spurious_stub(void);
void smp_ap_main(uint64_t cpu) __attribute__((noreturn, used));
void smp_ap_trap_stub(void);
uint64_t smp_ap_trap(struct interrupt_frame *frame, uint64_t index);
uint64_t smp_bsp_dispatch(struct interrupt_frame *frame);
uint64_t smp_bsp_resched(struct interrupt_frame *frame);

/*
 * Stub unique de l'IDT de parking (mode nosmp) : compte le trap dans le bloc
 * par CPU et mémorise les deux premiers mots de pile, puis arrête le CPU.
 */
__asm__(".pushsection .text\n"
        ".global smp_ap_trap_stub\n"
        "smp_ap_trap_stub:\n"
        "  lock incq %gs:24\n"
        "  movq (%rsp), %rax\n"
        "  movq %rax, %gs:32\n"
        "  movq 8(%rsp), %rax\n"
        "  movq %rax, %gs:40\n"
        "1: cli\n"
        "  hlt\n"
        "  jmp 1b\n"
        ".popsection\n");

_Static_assert(offsetof(struct smp_cpu, trap_count) == 24, "smp trap layout");
_Static_assert(offsetof(struct smp_cpu, trap_word0) == 32, "smp trap layout");
_Static_assert(offsetof(struct smp_cpu, trap_word1) == 40, "smp trap layout");
_Static_assert(offsetof(struct smp_cpu, syscall_kernel_rsp) == 48,
               "smp syscall layout");
_Static_assert(offsetof(struct smp_cpu, syscall_user_rsp) == 56,
               "smp syscall layout");
_Static_assert(sizeof(struct interrupt_frame) == 176, "interrupt frame size");

static void idt_entry_set(struct idt_entry *e, uint64_t handler, uint8_t type,
                          uint8_t ist) {
  e->offset_low = handler & 0xFFFF;
  e->selector = GDT_KERNEL_CODE;
  e->ist = ist;
  e->type_attr = type;
  e->offset_mid = (handler >> 16) & 0xFFFF;
  e->offset_high = (uint32_t)(handler >> 32);
  e->reserved = 0;
}

static uint8_t vector_ist(int i) {
  /* Mêmes piles IST que l'IDT principale : #DF=1, NMI=2, #MC=3. */
  return (i == 8) ? 1 : (i == 2) ? 2 : (i == 18) ? 3 : 0;
}

static void park_idt_init(void) {
  for (int i = 0; i < IDT_ENTRIES; i++)
    idt_entry_set(&park_idt[i], (uint64_t)smp_ap_trap_stub, IDT_TYPE_INTERRUPT,
                  vector_ist(i));
  park_idtr.limit = sizeof(park_idt) - 1;
  park_idtr.base = (uint64_t)park_idt;
}

/*
 * Toutes les portes de l'IDT des AP sont des interrupt gates (IF=0 à
 * l'entrée), y compris #BP : smp_ap_common bascule sur la pile de scheduling
 * unique du CPU, qu'une interruption imbriquée écraserait.
 */
static int ap_idt_init(void) {
  for (int i = 0; i < IDT_ENTRIES; i++) {
    uint8_t type = IDT_TYPE_INTERRUPT;
    if (i == 0x80) type = IDT_TYPE_USER_INT; /* syscall INT 0x80 */
    idt_entry_set(&ap_idt[i], smp_ap_vector_table[i], type, vector_ist(i));
  }
  ap_idtr.limit = sizeof(ap_idt) - 1;
  ap_idtr.base = (uint64_t)ap_idt;
  for (int i = 0; i < IDT_ENTRIES; i++)
    if ((ap_idt[i].type_attr & 0x0F) != 0x0E) return -1;
  return 0;
}

static inline void lapic_write(uint32_t x2apic, uint32_t reg, uint32_t val) {
  if (x2apic) wrmsr(X2APIC_MSR(reg), val);
  else *(volatile uint32_t *)(bsp_cfg.lapic + reg) = val;
}

static inline uint32_t lapic_read(uint32_t x2apic, uint32_t reg) {
  if (x2apic) return (uint32_t)rdmsr(X2APIC_MSR(reg));
  return *(volatile uint32_t *)(bsp_cfg.lapic + reg);
}

static inline void lapic_eoi(void) {
  lapic_write(bsp_cfg.x2apic, LAPIC_REG_EOI, 0);
}

/* IPI fixe, mode physique, vers un LAPIC ; utilisable par tout CPU. */
static void lapic_send_ipi(uint32_t apic_id, uint32_t vector) {
  uint64_t flags;
  __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags)::"memory");
  if (bsp_cfg.x2apic) {
    wrmsr(X2APIC_MSR(LAPIC_REG_ICR_LOW),
          ((uint64_t)apic_id << 32) | LAPIC_ICR_ASSERT | vector);
  } else {
    lapic_write(0, LAPIC_REG_ICR_HIGH, apic_id << 24);
    lapic_write(0, LAPIC_REG_ICR_LOW, LAPIC_ICR_ASSERT | vector);
    while (lapic_read(0, LAPIC_REG_ICR_LOW) & LAPIC_ICR_PENDING)
      __asm__ volatile("pause");
  }
  __asm__ volatile("pushq %0; popfq" ::"r"(flags) : "memory", "cc");
}

static inline bool ap_usable(uint32_t cpu) {
  return cpu >= 1 && cpu <= ap_last_index &&
         __atomic_load_n(&cpus[cpu].state, __ATOMIC_ACQUIRE) == SMP_CPU_ONLINE;
}

/* Active le LAPIC local de l'AP avec toutes les LVT masquées. */
static int ap_lapic_enable(struct smp_cpu *cpu) {
  uint64_t base = rdmsr(MSR_APIC_BASE);
  if (!(base & APIC_BASE_ENABLE)) return -1;
  cpu->x2apic = (base & APIC_BASE_X2APIC) ? 1 : 0;
  if (cpu->x2apic != bsp_cfg.x2apic) return -1;
  if (!cpu->x2apic &&
      ((base & APIC_BASE_ADDR_MASK) != bsp_cfg.apic_phys || !bsp_cfg.lapic))
    return -1;
  lapic_write(cpu->x2apic, LAPIC_REG_TPR, 0);
  lapic_write(cpu->x2apic, LAPIC_REG_LVT_TIMER, LAPIC_LVT_MASKED);
  lapic_write(cpu->x2apic, LAPIC_REG_LVT_LINT0, LAPIC_LVT_MASKED);
  lapic_write(cpu->x2apic, LAPIC_REG_LVT_LINT1, LAPIC_LVT_MASKED);
  lapic_write(cpu->x2apic, LAPIC_REG_LVT_ERROR, LAPIC_LVT_MASKED);
  lapic_write(cpu->x2apic, LAPIC_REG_SVR,
              LAPIC_SVR_ENABLE | LAPIC_SPURIOUS_VECTOR);
  uint32_t id = lapic_read(cpu->x2apic, LAPIC_REG_ID);
  cpu->hw_lapic_id = cpu->x2apic ? id : (id >> 24);
  return 0;
}

static __attribute__((noreturn)) void ap_park(void) {
  for (;;) __asm__ volatile("cli; hlt");
}

/*
 * Démarrage : l'AP publie ONLINE après l'IDT et le timer, par CAS depuis
 * STARTING ; le BSP abandonne un AP en retard par CAS STARTING -> FAILED.
 * Un seul gagne : un AP abandonné reste parqué (IDT de parking, CR3 noyau)
 * et n'est jamais compté
 * ni ordonnancé ; un AP dont la publication gagne est compté par le BSP.
 */
static bool ap_publish_state(struct smp_cpu *cpu, uint32_t state) {
  uint32_t expected = SMP_CPU_STARTING;
  return __atomic_compare_exchange_n(&cpu->state, &expected, state, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static void ap_fail(struct smp_cpu *cpu, uint32_t error) {
  cpu->error = error;
  ap_publish_state(cpu, SMP_CPU_FAILED);
  ap_park();
}

/* Code exécuté par l'AP sur sa propre pile ; aucun journal ni global mutable. */
void smp_ap_main(uint64_t index) {
  if (index == 0 || index >= SMP_MAX_CPUS) ap_park();
  struct smp_cpu *cpu = &cpus[index];

  write_cr3(bsp_cfg.cr3);
  gdt_load_cpu((uint16_t)(GDT_TSS + 16 * index));
  wrmsr(MSR_GS_BASE, (uint64_t)cpu);
  wrmsr(MSR_KERNEL_GS_BASE, (uint64_t)cpu);
  idt_flush((uint64_t)&park_idtr);

  /* DR7 = 0x400 : points d'arrêt matériels désactivés comme sur le BSP. */
  __asm__ volatile("mov %0, %%dr7" ::"r"((uint64_t)0x400));

  /* SYSCALL actif sur les AP : MSR_LSTAR pointe vers smp_ap_syscall_entry
   * qui construit le même interrupt_frame (int_no=0x80) et délègue au BSP. */
  uint64_t efer = bsp_cfg.efer;
  wrmsr(MSR_EFER, efer);
  write_cr0(bsp_cfg.cr0);
  write_cr4(bsp_cfg.cr4);
  if (bsp_cfg.pat && rdmsr(MSR_IA32_PAT) != bsp_cfg.pat) {
    __asm__ volatile("wbinvd" ::: "memory");
    wrmsr(MSR_IA32_PAT, bsp_cfg.pat);
    __asm__ volatile("wbinvd" ::: "memory");
    write_cr3(bsp_cfg.cr3);
  }
  if (xstate_init_ap() != 0) ap_fail(cpu, SMP_AP_ERR_XSTATE);
  wrmsr(MSR_STAR, bsp_cfg.star);
  wrmsr(MSR_LSTAR, smp_ready ? (uint64_t)smp_ap_syscall_entry : bsp_cfg.lstar);
  wrmsr(MSR_SFMASK, bsp_cfg.sfmask);

  struct smp_cpu *self;
  __asm__ volatile("movq %%gs:0, %0" : "=r"(self));
  if (self != cpu) ap_fail(cpu, SMP_AP_ERR_GS);

  if (ap_lapic_enable(cpu) != 0) ap_fail(cpu, SMP_AP_ERR_LAPIC);

  cpu->cr0 = read_cr0();
  cpu->cr4 = read_cr4();
  cpu->efer = rdmsr(MSR_EFER);
  cpu->cur_cr3 = bsp_cfg.cr3;

  if (!smp_ready) {
    ap_publish_state(cpu, SMP_CPU_ONLINE);
    ap_park();
  }

  idt_flush((uint64_t)&ap_idtr);
  if (lapic_ticks_per_ms) {
    lapic_write(cpu->x2apic, LAPIC_REG_TIMER_DIV, 0x3);
    lapic_write(cpu->x2apic, LAPIC_REG_LVT_TIMER,
                SMP_VEC_TIMER | LAPIC_TIMER_PERIODIC);
    lapic_write(cpu->x2apic, LAPIC_REG_TIMER_INIT, lapic_ticks_per_ms);
    cpu->sched_timer_running = true;
  }

  if (!ap_publish_state(cpu, SMP_CPU_ONLINE)) {
    lapic_write(cpu->x2apic, LAPIC_REG_TIMER_INIT, 0);
    idt_flush((uint64_t)&park_idtr);
    ap_park();
  }

  /* En mode SMP actif : GS_BASE=0 (user), KERNEL_GS_BASE=cpu (swapgs SYSCALL). */
  wrmsr(MSR_GS_BASE, 0);
  wrmsr(MSR_KERNEL_GS_BASE, (uint64_t)cpu);

  cpu->sched_ready = 1;
  __atomic_store_n(&cpu->idle_start, timer_get_ticks() + 1, __ATOMIC_RELAXED);
  __atomic_or_fetch(&idle_mask, 1u << index, __ATOMIC_SEQ_CST);

  /* La pile de démarrage devient la pile idle de l'AP. */
  uint64_t top = (uint64_t)&ap_stacks[index][SMP_AP_STACK_SIZE];
  __asm__ volatile("mov %0, %%rsp\n"
                   "jmp smp_ap_idle_loop\n" ::"r"(top)
                   : "memory");
  __builtin_unreachable();
}

/* Point d'entrée Limine : quitte la pile du bootloader pour celle de l'AP. */
static void __attribute__((noreturn)) smp_ap_entry(struct limine_mp_info *info) {
  uint64_t index = info->extra_argument;
  if (index == 0 || index >= SMP_MAX_CPUS) ap_park();
  uint64_t top = (uint64_t)&ap_stacks[index][SMP_AP_STACK_SIZE];
  __asm__ volatile("cli\n"
                   "mov %0, %%rsp\n"
                   "xor %%ebp, %%ebp\n"
                   "mov %1, %%rdi\n"
                   "call smp_ap_main\n"
                   "1: cli\n"
                   "hlt\n"
                   "jmp 1b\n"
                   :
                   : "r"(top), "r"(index)
                   : "memory");
  __builtin_unreachable();
}

/* ========================================
 * Exécution des threads sur les AP
 * ======================================== */

static void ap_process_flush(struct smp_cpu *c) {
  uint64_t req = __atomic_load_n(&c->flush_req, __ATOMIC_ACQUIRE);
  if (req == c->flush_ack) return;
  if (c->flush_pages) {
    uint64_t va = c->flush_start;
    for (uint32_t i = 0; i < c->flush_pages; i++, va += PAGE_SIZE)
      invlpg(va);
  } else {
    uint64_t cr4 = read_cr4();
    if (cr4 & CR4_PGE) {
      write_cr4(cr4 & ~(uint64_t)CR4_PGE); /* vide aussi les entrées globales */
      write_cr4(cr4);
    } else {
      write_cr3(read_cr3());
    }
  }
  __atomic_store_n(&c->flush_ack, req, __ATOMIC_RELEASE);
}

static void ap_save_user(thread_t *t, struct interrupt_frame *f) {
  xstate_save(t->xstate);
  t->fs_base = rdmsr(MSR_FS_BASE);
  t->rsp = (uint64_t)f;
}

/* Quitte l'espace d'adressage du thread avant de le rendre au scheduler :
 * le processus peut ensuite être détruit par le BSP. */
static void ap_release_mm(struct smp_cpu *c) {
  if (__atomic_load_n(&c->cur_cr3, __ATOMIC_RELAXED) == bsp_cfg.cr3) return;
  write_cr3(bsp_cfg.cr3);
  __atomic_store_n(&c->cur_cr3, bsp_cfg.cr3, __ATOMIC_SEQ_CST);
}

static void ap_stop_idle_timer(struct smp_cpu *c) {
  /* L'AP 1 garde aussi le détecteur de blocage dur du BSP. */
  if (!c->sched_timer_running || c->cpu_id == 1) return;
  lapic_write(c->x2apic, LAPIC_REG_TIMER_INIT, 0);
  c->sched_timer_running = false;
}

static uint64_t ap_go_idle(struct smp_cpu *c, uint32_t index) {
  uint64_t top = (uint64_t)&ap_stacks[index][SMP_AP_STACK_SIZE];
  struct interrupt_frame *f = (struct interrupt_frame *)(top - 176);
  uint64_t *q = (uint64_t *)f;
  for (int i = 0; i < 22; i++) q[i] = 0;
  f->rip = (uint64_t)smp_ap_idle_loop;
  f->cs = GDT_KERNEL_CODE;
  f->rflags = 0x202;
  f->rsp = top;
  f->ss = GDT_KERNEL_DATA;
  c->current = NULL;
  c->tss.rsp0 = top;
  c->syscall_kernel_rsp = top;
  if (!__atomic_load_n(&c->idle_start, __ATOMIC_RELAXED))
    __atomic_store_n(&c->idle_start, timer_get_ticks() + 1, __ATOMIC_RELAXED);
  return (uint64_t)f;
}

static uint64_t ap_handoff(struct smp_cpu *c, uint32_t index, thread_t *t,
                           struct interrupt_frame *f);

struct ap_park_ctx {
  struct smp_cpu *c;
  thread_t *t;
  struct interrupt_frame *f;
};

/* Appelé par futex_park_ap juste avant la mise en file : après, un autre CPU
 * peut reprendre ou terminer le thread. */
static void ap_park_publish(void *arg) {
  struct ap_park_ctx *p = (struct ap_park_ctx *)arg;
  ap_save_user(p->t, p->f);
  p->c->current = NULL;
  ap_release_mm(p->c);
}

static uint64_t ap_resume(struct smp_cpu *c, uint32_t index, thread_t *n) {
  struct interrupt_frame *f = (struct interrupt_frame *)n->rsp;
  if (n->should_terminate || !n->owner || (f->cs & 3) != 3) {
    /* Doit sortir (ou état inattendu) : le noyau du BSP s'en charge. */
    return ap_handoff(c, index, n, f);
  }
  uint64_t idle_start = __atomic_exchange_n(&c->idle_start, 0, __ATOMIC_RELAXED);
  if (idle_start) {
    uint64_t now = timer_get_ticks();
    __atomic_add_fetch(&c->idle_ticks, now - (idle_start - 1), __ATOMIC_RELAXED);
    c->last_tick_ms = now;
  }
  if (!c->sched_timer_running) {
    lapic_write(c->x2apic, LAPIC_REG_TIMER_INIT, lapic_ticks_per_ms);
    c->sched_timer_running = true;
  }
  c->current = n;
  c->tss.rsp0 = n->rsp0;
  c->syscall_kernel_rsp = n->rsp0;
  uint64_t cr3 = n->owner->cr3;
  if (__atomic_load_n(&c->cur_cr3, __ATOMIC_RELAXED) != cr3) {
    /* Publier le CR3 avant de le charger (pairé avec vmm_tlb_shootdown). */
    __atomic_store_n(&c->cur_cr3, cr3, __ATOMIC_SEQ_CST);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    write_cr3(cr3);
  }
  xstate_restore(n->xstate);
  wrmsr(MSR_FS_BASE, n->fs_base);
  return (uint64_t)f;
}

static uint64_t ap_next(struct smp_cpu *c, uint32_t index) {
  thread_t *n = scheduler_ap_pick(index, NULL);
  if (n) return ap_resume(c, index, n);
  uint64_t idle_frame = ap_go_idle(c, index);
  /* Après publication d'idle, reprendre le verrou de la file. Un enqueue
   * concurrent est ainsi vu ici ou déclenche une IPI avant le HLT. */
  __atomic_or_fetch(&idle_mask, 1u << index, __ATOMIC_SEQ_CST);
  n = scheduler_ap_pick(index, NULL);
  if (n) return ap_resume(c, index, n);
  ap_stop_idle_timer(c);
  return idle_frame;
}

/*
 * Délègue l'entrée noyau au BSP. L'état utilisateur doit déjà être sauvé dans
 * t (xstate, fs_base). Construit sous la frame Ring 3 une frame IRETQ noyau
 * vers smp_bsp_reentry (IF=0, RSP = frame Ring 3).
 */
static uint64_t ap_handoff(struct smp_cpu *c, uint32_t index, thread_t *t,
                           struct interrupt_frame *f) {
  struct interrupt_frame *k = f - 1;
  uint64_t *q = (uint64_t *)k;
  for (int i = 0; i < 22; i++) q[i] = 0;
  k->int_no = 0xFE;
  k->rip = (uint64_t)smp_bsp_reentry;
  k->cs = GDT_KERNEL_CODE;
  k->rflags = 0x002;
  k->rsp = (uint64_t)f;
  k->ss = GDT_KERNEL_DATA;
  t->kprof_slot = kprof_slot_of(f);
  t->kprof_handoff_tsc = kprof_rdtsc();
  t->rsp = (uint64_t)k;
  t->smp_entry_cpu = index;
  c->current = NULL;
  c->handoffs++;
  ap_release_mm(c);
  scheduler_ap_requeue(t, false);
  /* t peut maintenant être exécuté puis détruit par le BSP : ne plus y toucher. */
  lapic_send_ipi(cpus[0].lapic_id, SMP_VEC_RESCHED);
  return ap_next(c, index);
}

static __attribute__((noreturn)) void ap_fatal(struct smp_cpu *c,
                                               struct interrupt_frame *f) {
  c->trap_word0 = f->rip;
  c->trap_word1 = f->error_code;
  c->trap_count++;
  c->error = SMP_AP_ERR_TRAP + (uint32_t)f->int_no;
  smp_ap_mark_running((uint32_t)c->cpu_id);
  /* CR3 noyau avant FAILED : le shootdown peut alors ignorer ce CPU. */
  ap_release_mm(c);
  __atomic_store_n(&c->state, SMP_CPU_FAILED, __ATOMIC_RELEASE);
  ap_park();
}

/* Arrêt global : un état SMP incohérent ne doit jamais être poursuivi. */
static volatile uint32_t smp_halted;

void smp_panic(const char *reason) {
  __asm__ volatile("cli" ::: "memory");
  __atomic_store_n(&smp_halted, 1, __ATOMIC_SEQ_CST);
  KLOG_ERROR("SMP", "KERNEL HALT (SMP safety):");
  KLOG_ERROR("SMP", reason);
  for (uint32_t i = 1; i <= ap_last_index; i++)
    if (ap_usable(i)) lapic_send_ipi(cpus[i].lapic_id, SMP_VEC_RESCHED);
  for (;;) __asm__ volatile("cli; hlt");
}

/*
 * Chien de garde du PIT : certains hyperviseurs (QEMU WHPX avec plusieurs
 * vCPU) perdent l'injection d'une IRQ du PIC 8259 vers le BSP ; l'IRQ reste
 * en IRR, la sortie INT du PIC reste haute et plus aucune IRQ n'est livrée.
 * Si les ticks du BSP n'avancent plus pendant 50 ticks de l'AP 1, celui-ci
 * demande au BSP (IPI) de masquer puis rétablir les masques du PIC pour
 * reproduire un front sur sa sortie INT.
 */
static uint64_t wd_last_ticks;
static uint32_t wd_stall;
static volatile uint32_t pic_kick_req;
static volatile uint32_t pic_kick_count;

/*
 * Détecteur de blocage dur du BSP, d'après le watchdog NMI de Linux
 * (kernel/watchdog_hld.c) : l'AP 1 compte ses ticks ; si le BSP n'a ni reçu
 * de tick ni changé de thread pendant LOCKUP_TICKS, il lui envoie une NMI.
 * Le BSP écrit alors son état directement sur COM1 (aucun verrou : klog peut
 * être celui qui bloque), puis reprend. Si ses ticks avancent, un BSP en
 * Ring 3 ou dans idle n'est pas bloqué : la NMI est alors ignorée.
 */
#define LOCKUP_TICKS 4000u
#define LOCKUP_MAX_REPORTS 4u
static uint64_t lk_last_ticks, lk_last_switches;
static thread_t *lk_last_thread;
static uint32_t lk_stall, lk_reports;
static volatile uint32_t lockup_nmi_req;
static volatile uint32_t lockup_ticks_stalled;

static void bsp_lockup_watchdog(void) {
  if (!__atomic_load_n(&sched_active, __ATOMIC_ACQUIRE)) return;
  thread_t *cur = __atomic_load_n(&cpus[0].current, __ATOMIC_RELAXED);
  uint64_t ticks = timer_get_irq_count();
  uint64_t switches = cur ? cur->context_switches : 0;
  if (ticks != lk_last_ticks && (cur != lk_last_thread ||
                                 switches != lk_last_switches || thread_is_idle(cur))) {
    lk_last_ticks = ticks;
    lk_last_thread = cur;
    lk_last_switches = switches;
    lk_stall = 0;
    return;
  }
  if (cur != lk_last_thread || switches != lk_last_switches) {
    lk_last_thread = cur;
    lk_last_switches = switches;
    lk_stall = 0;
    return;
  }
  if (++lk_stall < LOCKUP_TICKS || lk_reports >= LOCKUP_MAX_REPORTS) return;
  lk_stall = 0;
  lockup_ticks_stalled = timer_get_irq_count() == lk_last_ticks;
  __atomic_store_n(&lockup_nmi_req, 1, __ATOMIC_SEQ_CST);
  lapic_send_ipi(cpus[0].lapic_id, LAPIC_ICR_NMI);
}

static void raw_putc(char ch) {
  for (uint32_t i = 0; i < 100000 && !(inb(0x3FD) & 0x20); i++)
    __asm__ volatile("pause");
  outb(0x3F8, (uint8_t)ch);
}

static void raw_puts(const char *str) {
  while (*str) raw_putc(*str++);
}

static void raw_hex(uint64_t v) {
  static const char digits[] = "0123456789abcdef";
  raw_puts("0x");
  for (int shift = 60; shift >= 0; shift -= 4) raw_putc(digits[(v >> shift) & 15]);
}

static void raw_kv(const char *key, uint64_t v) {
  raw_puts(key);
  raw_hex(v);
}

bool smp_lockup_nmi(struct interrupt_frame *f) {
  if (!__atomic_exchange_n(&lockup_nmi_req, 0, __ATOMIC_SEQ_CST)) return false;
  thread_t *t = thread_current();
  /* Ticks arrêtés : toujours anormal (IRQ perdue, HLT avec IF=0...). Sinon
   * seul un BSP coincé en Ring 0 hors idle est un blocage. */
  if (!lockup_ticks_stalled && ((f->cs & 3) == 3 || thread_is_idle(t)))
    return true;
  lk_reports++;
  raw_puts("\n[LOCKUP] BSP sans progres depuis ~4 s");
  raw_kv(" rip=", f->rip);
  raw_kv(" rsp=", f->rsp);
  raw_kv(" rflags=", f->rflags);
  raw_kv(" ticks=", timer_get_irq_count());
  raw_kv(" ticks_stalled=", lockup_ticks_stalled);
  raw_puts("\n[LOCKUP] thread ");
  if (t) {
    raw_puts(t->name);
    raw_kv(" tid=", t->tid);
    raw_kv(" state=", (uint64_t)t->state);
  }
  raw_kv(" rax=", f->rax);
  raw_kv(" rdi=", f->rdi);
  raw_kv(" rsi=", f->rsi);
  raw_puts("\n[LOCKUP] pile (adresses .text) :");
  const uint64_t *sp = (const uint64_t *)f->rsp;
  uint64_t words = (0x2000 - (f->rsp & 0xFFF)) / 8;
  for (uint64_t i = 0, n = 0; i < words && n < 24; i++) {
    uint64_t v = sp[i];
    if (v >= 0xFFFFFFFF80000000ULL && v < 0xFFFFFFFF80800000ULL) {
      raw_putc(' ');
      raw_hex(v);
      n++;
    }
  }
  for (uint32_t i = 1; i <= ap_last_index; i++) {
    thread_t *a = cpus[i].current;
    raw_kv("\n[LOCKUP] cpu ", i);
    raw_kv(" state=", __atomic_load_n(&cpus[i].state, __ATOMIC_RELAXED));
    raw_kv(" idle=", (__atomic_load_n(&idle_mask, __ATOMIC_RELAXED) >> i) & 1);
    raw_kv(" tid=", a ? a->tid : 0);
    raw_kv(" flush_req=", cpus[i].flush_req);
    raw_kv(" flush_ack=", cpus[i].flush_ack);
  }
  raw_puts("\n");
  return true;
}

static void bsp_tick_watchdog(void) {
  bsp_lockup_watchdog();
  if (apic_is_active()) return;
  if (!__atomic_load_n(&sched_active, __ATOMIC_ACQUIRE)) return;
  uint64_t ticks = timer_get_irq_count();
  if (ticks != wd_last_ticks) {
    wd_last_ticks = ticks;
    wd_stall = 0;
    return;
  }
  if (++wd_stall < 50) return;
  wd_stall = 0;
  __atomic_store_n(&pic_kick_req, 1, __ATOMIC_SEQ_CST);
  lapic_send_ipi(cpus[0].lapic_id, SMP_VEC_RESCHED);
}

/* BSP, IF=0. */
static void bsp_pic_kick(void) {
  uint8_t master = inb(0x21), slave = inb(0xA1);
  outb(0x21, 0xFF);
  outb(0xA1, 0xFF);
  outb(0xA1, slave);
  outb(0x21, master);
  uint32_t n = ++pic_kick_count;
  if (n <= 3 || (n & (n - 1)) == 0)
    KLOG_INFO_DEC("SMP", "BSP IRQ delivery stalled, PIC re-armed, count: ", n);
}

uint64_t smp_ap_trap(struct interrupt_frame *f, uint64_t index) {
  if (index == 0 || index >= SMP_MAX_CPUS) ap_park();
  struct smp_cpu *c = &cpus[index];
  uint64_t vec = f->int_no;

  if (__atomic_load_n(&smp_halted, __ATOMIC_ACQUIRE)) ap_park();
  ap_process_flush(c);
  if (vec == SMP_VEC_TIMER || vec == SMP_VEC_RESCHED || vec == SMP_VEC_TLB)
    lapic_eoi();
  if (vec == SMP_VEC_TIMER && index == 1) bsp_tick_watchdog();
  thread_t *t = c->current;
  if (t == NULL) {
    /* Une invalidation TLB seule ne déclenche pas un passage du scheduler. */
    if (vec < 32 || (f->cs & 3) != 0) ap_fatal(c, f);
    if ((vec != SMP_VEC_RESCHED && vec != SMP_VEC_TIMER) ||
        !__atomic_load_n(&sched_active, __ATOMIC_ACQUIRE)) return (uint64_t)f;
    thread_t *n = scheduler_ap_pick((uint32_t)index, NULL);
    if (n) return ap_resume(c, (uint32_t)index, n);
    uint32_t bit = 1u << index;
    if (!(__atomic_fetch_or(&idle_mask, bit, __ATOMIC_SEQ_CST) & bit)) {
      /* L'émetteur a réservé le réveil. Vérifier à nouveau après republication. */
      n = scheduler_ap_pick((uint32_t)index, NULL);
      if (n) return ap_resume(c, (uint32_t)index, n);
    }
    ap_stop_idle_timer(c);
    return (uint64_t)f;
  }

  /* Millisecondes réelles depuis le tick précédent : l'hôte peut regrouper
   * les interruptions timer (WHPX : ~64 Hz). */
  uint64_t elapsed = 0;
  if (vec == SMP_VEC_TIMER) {
    uint64_t now = timer_get_ticks();
    uint64_t prev = c->last_tick_ms;
    c->last_tick_ms = now;
    elapsed = prev == 0 ? 1 : (now > prev ? now - prev : 0);
  }
  if ((f->cs & 3) != 3) ap_fatal(c, f);

  if (!t->should_terminate) {
    if (vec == 0x80 && (uint32_t)f->rax == SYS_FUTEX_WAIT && t->owner) {
      struct ap_park_ctx park = {c, t, f};
      int r = futex_park_ap(t, f, ap_park_publish, &park);
      if (r != FUTEX_PARK_SLOW) {
        c->ap_direct_syscalls++;
        if (r == FUTEX_PARKED) return ap_next(c, (uint32_t)index);
        ap_process_flush(c);
        return (uint64_t)f;
      }
    }
    if (vec == 0x80) {
      if (syscall_try_ap_fast(f)) {
        c->ap_direct_syscalls++;
        ap_process_flush(c);
        return (uint64_t)f;
      }
      ap_process_flush(c);
    } else if (vec == 14) {
      uint64_t cr2 = read_cr2();
      if (t->owner && vm_try_ap_anon_fault(t->owner, cr2, f->error_code)) {
        c->ap_direct_faults++;
        ap_process_flush(c);
        return (uint64_t)f;
      }
      ap_process_flush(c);
      ap_save_user(t, f);
      t->smp_cr2 = cr2;
      return ap_handoff(c, (uint32_t)index, t, f);
    }
  }

  if (vec < 32 || vec == 0x80 || t->should_terminate) {
    ap_save_user(t, f);
    if (vec == 14) t->smp_cr2 = read_cr2();
    return ap_handoff(c, (uint32_t)index, t, f);
  }

  if (vec == SMP_VEC_TIMER) {
    kprof_sample_user(f->rip);
    t->cpu_ticks += elapsed;
    c->busy_ticks += elapsed;
    if (t->time_slice_remaining > elapsed) t->time_slice_remaining -= elapsed;
    else t->time_slice_remaining = 0;
    if (t->time_slice_remaining == 0) {
      thread_t *next = scheduler_ap_pick((uint32_t)index, t);
      if (!next) return (uint64_t)f;
      ap_save_user(t, f);
      c->current = NULL;
      /* next est déjà réservé et maintient l'espace d'adressage en vie. */
      if (next->owner != t->owner) ap_release_mm(c);
      uint32_t affinity = t->cpu_affinity;
      scheduler_ap_requeue(t, true);
      smp_kick_idle_ap(affinity);
      return ap_resume(c, (uint32_t)index, next);
    }
  }
  return (uint64_t)f;
}

/* Exécuté sur le BSP, sur la pile noyau du thread, avec IF=0. */
uint64_t smp_bsp_dispatch(struct interrupt_frame *f) {
  thread_t *t = thread_current();
  if (t->should_terminate) thread_exit(t->exit_status);
  uint64_t vec = f->int_no;
  uint64_t start = kprof_rdtsc();
  uint32_t slot = t->kprof_slot;
  uint64_t wait = start - t->kprof_handoff_tsc;
  if (vec == 0x80) syscall_dispatcher((syscall_regs_t *)f);
  else if (vec < 32) exception_handler_cr2(f, vec == 14 ? t->smp_cr2 : 0);
  kprof_handoff(slot, wait, kprof_rdtsc() - start);
  t->smp_entry_cpu = 0;
  if (t->should_terminate) thread_exit(t->exit_status);
  if (smp_should_offload(t)) return scheduler_preempt_force(f);
  return 0;
}

/* IPI de reschedule reçue par le BSP. */
uint64_t smp_bsp_resched(struct interrupt_frame *f) {
  lapic_eoi();
  if (!apic_is_active() &&
      __atomic_exchange_n(&pic_kick_req, 0, __ATOMIC_SEQ_CST))
    bsp_pic_kick();
  kprof_event(KPROF_EV_RESCHED);
  uint64_t rsp = scheduler_preempt_force(f);
  if (rsp) kprof_event(KPROF_EV_RESCHED_SWITCH);
  return rsp;
}

/* Sortie d'un appel système natif du BSP : un thread dont l'affinité exclut le
 * CPU 0 ne doit pas reprendre en Ring 3 sur le BSP. Un thread qui a dormi
 * dans l'appel est confié à un AP inactif plutôt que de rester sur le BSP
 * (sinon les threads s'y accumulent : chaque attente suivante reprend là). */
uint64_t smp_bsp_syscall_exit(struct interrupt_frame *f) {
  thread_t *t = thread_current();
  if (t == NULL || (f->cs & 3) != 3) return 0;
  bool slept = t->sys_slept;
  t->sys_slept = 0;
  if (!__atomic_load_n(&sched_active, __ATOMIC_ACQUIRE)) return 0;
  if ((t->cpu_affinity & 1u) && !(slept && smp_should_offload(t))) return 0;
  __asm__ volatile("cli" ::: "memory");
  return scheduler_preempt_force(f);
}

bool smp_idle_ap_for(uint32_t affinity) {
  if (!__atomic_load_n(&sched_active, __ATOMIC_ACQUIRE)) return false;
  return (__atomic_load_n(&idle_mask, __ATOMIC_ACQUIRE) & affinity & ~1u) != 0;
}

int smp_should_offload(struct thread *t) {
  if (!__atomic_load_n(&sched_active, __ATOMIC_ACQUIRE) || t == NULL) return 0;
  if (!(t->cpu_affinity & 1u)) return 1;
  return (__atomic_load_n(&idle_mask, __ATOMIC_ACQUIRE) & t->cpu_affinity &
          ~1u) != 0;
}

void smp_ap_mark_running(uint32_t cpu) {
  __atomic_fetch_and(&idle_mask, ~(1u << cpu), __ATOMIC_SEQ_CST);
}

void smp_kick_idle_ap(uint32_t affinity) {
  if (!__atomic_load_n(&sched_active, __ATOMIC_ACQUIRE)) return;
  uint32_t mask = __atomic_load_n(&idle_mask, __ATOMIC_ACQUIRE) & affinity;
  for (uint32_t i = 1; i <= ap_last_index; i++) {
    uint32_t bit = 1u << i;
    if (!(mask & bit) || !ap_usable(i)) continue;
    if (!(__atomic_fetch_and(&idle_mask, ~bit, __ATOMIC_SEQ_CST) & bit)) continue;
    lapic_send_ipi(cpus[i].lapic_id, SMP_VEC_RESCHED);
    return;
  }
}

void smp_send_resched(uint32_t cpu) {
  if (!__atomic_load_n(&sched_active, __ATOMIC_ACQUIRE) || !ap_usable(cpu))
    return;
  lapic_send_ipi(cpus[cpu].lapic_id, SMP_VEC_RESCHED);
}

void smp_kick_bsp(void) {
  if (!__atomic_load_n(&sched_active, __ATOMIC_ACQUIRE)) return;
  lapic_send_ipi(cpus[0].lapic_id, SMP_VEC_RESCHED);
}

struct thread *smp_cpu_current(uint32_t cpu) {
  if (cpu == 0 || cpu >= SMP_MAX_CPUS) return NULL;
  return cpus[cpu].current;
}

uint64_t smp_cpu_stat(uint32_t cpu, int which) {
  if (which == 3) return shootdown_resends;
  if (cpu == 0 || cpu >= SMP_MAX_CPUS) return 0;
  if (which == 2) {
    struct smp_cpu *c = &cpus[cpu];
    uint64_t start = __atomic_load_n(&c->idle_start, __ATOMIC_RELAXED);
    uint64_t idle = __atomic_load_n(&c->idle_ticks, __ATOMIC_RELAXED);
    if (start && start == __atomic_load_n(&c->idle_start, __ATOMIC_RELAXED))
      idle += timer_get_ticks() - (start - 1);
    return idle;
  }
  if (which == 4) return cpus[cpu].ap_direct_syscalls;
  if (which == 5) return cpus[cpu].ap_direct_faults;
  return which ? cpus[cpu].handoffs : cpus[cpu].busy_ticks;
}

int smp_scheduling_active(void) {
  return __atomic_load_n(&sched_active, __ATOMIC_ACQUIRE) != 0;
}

uint32_t smp_sched_cpu_mask(void) {
  uint32_t mask = 1;
  if (!smp_scheduling_active()) return mask;
  for (uint32_t i = 1; i <= ap_last_index && i < 32; i++)
    if (ap_usable(i)) mask |= 1u << i;
  return mask;
}

uint32_t smp_sched_cpu_count(void) {
  uint32_t mask = smp_sched_cpu_mask(), n = 0;
  for (; mask; mask &= mask - 1) n++;
  return n;
}

/* ========================================
 * TLB shootdown
 * ======================================== */

/* Fail-closed : sans acquittement réel, les appelants libéreraient des frames
 * ou tables encore atteignables par un TLB distant. L'IPI est renvoyée
 * périodiquement (livraison perdue par un hyperviseur) ; un AP arrêté par
 * ap_fatal (CR3 noyau publié avant FAILED) n'a plus rien à invalider ; sinon,
 * après le délai, arrêt noyau explicite. */
#define SMP_SHOOTDOWN_RESEND_SPINS (1ULL << 20)
#define SMP_SHOOTDOWN_SPIN_LIMIT 2000000000ULL

static bool ap_quiesced(uint32_t i) {
  return __atomic_load_n(&cpus[i].state, __ATOMIC_ACQUIRE) == SMP_CPU_FAILED &&
         __atomic_load_n(&cpus[i].cur_cr3, __ATOMIC_ACQUIRE) == bsp_cfg.cr3;
}

void smp_tlb_shootdown_remote(page_directory_t *dir, uint64_t va,
                              uint64_t len) {
  if (!__atomic_load_n(&sched_active, __ATOMIC_ACQUIRE)) return;
  bool all = dir == NULL || va >= 0xFFFF800000000000ULL;
  uint64_t target = all ? 0 : dir->pml4_phys;
  uint32_t pages = 0;
  if (!all && len && len <= 16 * PAGE_SIZE)
    pages = (uint32_t)(PAGE_ALIGN_UP(len + (va & (PAGE_SIZE - 1))) / PAGE_SIZE);
  uint64_t gens[SMP_MAX_CPUS];
  uint32_t mask = 0;

  /* Les écritures de PTE précèdent la lecture de cur_cr3 (cf. ap_resume). */
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  for (uint32_t i = 1; i <= ap_last_index; i++) {
    if (!ap_usable(i)) continue;
    if (!all && __atomic_load_n(&cpus[i].cur_cr3, __ATOMIC_SEQ_CST) != target)
      continue;
    /* Un seul émetteur (BSP) et un acquittement avant de réutiliser la requête. */
    cpus[i].flush_start = PAGE_ALIGN_DOWN(va);
    cpus[i].flush_pages = pages;
    gens[i] = __atomic_add_fetch(&cpus[i].flush_req, 1, __ATOMIC_SEQ_CST);
    lapic_send_ipi(cpus[i].lapic_id, SMP_VEC_TLB);
    mask |= 1u << i;
  }
  for (uint32_t i = 1; i <= ap_last_index; i++) {
    if (!(mask & (1u << i))) continue;
    uint64_t spins = 0;
    while (__atomic_load_n(&cpus[i].flush_ack, __ATOMIC_ACQUIRE) < gens[i]) {
      if (ap_quiesced(i)) break;
      __asm__ volatile("pause");
      if ((++spins & (SMP_SHOOTDOWN_RESEND_SPINS - 1)) == 0) {
        shootdown_resends++;
        lapic_send_ipi(cpus[i].lapic_id, SMP_VEC_TLB);
      }
      if (spins >= SMP_SHOOTDOWN_SPIN_LIMIT) {
        KLOG_ERROR_DEC("SMP", "TLB shootdown not acknowledged by cpu ", i);
        smp_panic("TLB shootdown timeout: frames must not be reused");
      }
    }
  }
}

bool smp_dir_in_use_remote(page_directory_t *dir) {
  if (dir == NULL || !smp_scheduling_active()) return false;
  for (uint32_t i = 1; i <= ap_last_index; i++) {
    if (ap_usable(i) &&
        __atomic_load_n(&cpus[i].cur_cr3, __ATOMIC_SEQ_CST) == dir->pml4_phys)
      return true;
  }
  return false;
}

void smp_require_dir_unused(page_directory_t *dir) {
  uint64_t spins = 0;
  while (smp_dir_in_use_remote(dir)) {
    __asm__ volatile("pause");
    if (++spins >= SMP_SHOOTDOWN_SPIN_LIMIT)
      smp_panic("page directory still loaded on an AP: tables not freed");
  }
}

uint64_t smp_shootdown_resends(void) { return shootdown_resends; }

/* ========================================
 * Initialisation (BSP)
 * ======================================== */

static void capture_bsp_config(void) {
  bsp_cfg.cr3 = vmm_get_kernel_cr3();
  bsp_cfg.cr0 = read_cr0();
  bsp_cfg.cr4 = read_cr4();
  bsp_cfg.efer = rdmsr(MSR_EFER);
  uint32_t a, b, c, d;
  cpuid(1, &a, &b, &c, &d);
  bsp_cfg.pat = (d & (1u << 16)) ? rdmsr(MSR_IA32_PAT) : 0;
  bsp_cfg.star = rdmsr(MSR_STAR);
  bsp_cfg.lstar = rdmsr(MSR_LSTAR);
  bsp_cfg.sfmask = rdmsr(MSR_SFMASK);
  uint64_t apic_base = rdmsr(MSR_APIC_BASE);
  bsp_cfg.apic_phys = apic_base & APIC_BASE_ADDR_MASK;
  bsp_cfg.x2apic = (apic_base & APIC_BASE_X2APIC) ? 1 : 0;
}

static bool cmdline_has(const char *word) {
  struct limine_executable_cmdline_response *r = cmdline_request.response;
  if (r == NULL || r->cmdline == NULL) return false;
  const char *s = r->cmdline;
  size_t n = 0;
  while (word[n]) n++;
  while (*s) {
    while (*s == ' ') s++;
    const char *start = s;
    while (*s && *s != ' ') s++;
    if ((size_t)(s - start) == n) {
      size_t i = 0;
      while (i < n && start[i] == word[i]) i++;
      if (i == n) return true;
    }
  }
  return false;
}

bool smp_cmdline_has(const char *word) { return cmdline_has(word); }

/* LAPIC du BSP : reçoit les IPI ; LINT0 en ExtINT pour garder le PIC 8259. */
static int bsp_lapic_setup(void) {
  uint32_t x2 = bsp_cfg.x2apic;
  uint32_t svr = lapic_read(x2, LAPIC_REG_SVR);
  uint32_t lint0 = lapic_read(x2, LAPIC_REG_LVT_LINT0);
  KLOG_INFO_HEX("SMP", "BSP LAPIC SVR before: ", svr);
  KLOG_INFO_HEX("SMP", "BSP LAPIC LINT0 before: ", lint0);
  idt_set_gate(SMP_VEC_RESCHED, (uint64_t)smp_bsp_resched_stub,
               GDT_KERNEL_CODE, IDT_TYPE_INTERRUPT, 0);
  idt_set_gate(LAPIC_SPURIOUS_VECTOR, (uint64_t)smp_spurious_stub,
               GDT_KERNEL_CODE, IDT_TYPE_INTERRUPT, 0);
  uint64_t flags;
  __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags)::"memory");
  if (!(svr & LAPIC_SVR_ENABLE)) {
    lapic_write(x2, LAPIC_REG_LVT_LINT0, 0x700); /* ExtINT */
    lapic_write(x2, LAPIC_REG_LVT_LINT1, 0x400); /* NMI */
  }
  lapic_write(x2, LAPIC_REG_TPR, 0);
  lapic_write(x2, LAPIC_REG_LVT_TIMER, LAPIC_LVT_MASKED);
  lapic_write(x2, LAPIC_REG_LVT_ERROR, LAPIC_LVT_MASKED);
  lapic_write(x2, LAPIC_REG_SVR, (svr & ~0xFFu) | LAPIC_SVR_ENABLE |
                                     LAPIC_SPURIOUS_VECTOR);
  __asm__ volatile("pushq %0; popfq" ::"r"(flags) : "memory", "cc");
  KLOG_INFO_HEX("SMP", "BSP LAPIC SVR: ", lapic_read(x2, LAPIC_REG_SVR));
  KLOG_INFO_HEX("SMP", "BSP LAPIC LINT0: ",
                lapic_read(x2, LAPIC_REG_LVT_LINT0));

  /* Vérifie que le PIT (via le 8259 et LINT0) arrive toujours. */
  uint64_t start = timer_get_irq_count();
  for (uint64_t spins = 0; timer_get_irq_count() < start + 3; spins++) {
    __asm__ volatile("pause");
    if (spins > 2000000000ULL) {
      KLOG_ERROR("SMP", "PIT stopped after enabling the BSP LAPIC");
      return -1;
    }
  }
  return 0;
}

/* Calibre le timer LAPIC (diviseur 16) sur 20 ms de PIT. */
static int lapic_timer_calibrate(void) {
  uint32_t x2 = bsp_cfg.x2apic;
  lapic_write(x2, LAPIC_REG_TIMER_DIV, 0x3);
  lapic_write(x2, LAPIC_REG_LVT_TIMER, LAPIC_LVT_MASKED | SMP_VEC_TIMER);
  uint64_t t0 = timer_get_uptime_ms();
  uint64_t spins = 0;
  while (timer_get_uptime_ms() == t0)
    if (++spins > 2000000000ULL) return -1;
  t0 = timer_get_uptime_ms();
  lapic_write(x2, LAPIC_REG_TIMER_INIT, 0xFFFFFFFFu);
  spins = 0;
  while (timer_get_uptime_ms() < t0 + 20)
    if (++spins > 2000000000ULL) return -1;
  uint32_t cur = lapic_read(x2, LAPIC_REG_TIMER_CUR);
  lapic_write(x2, LAPIC_REG_TIMER_INIT, 0);
  lapic_ticks_per_ms = (0xFFFFFFFFu - cur) / 20;
  return lapic_ticks_per_ms ? 0 : -1;
}

static void start_ap(struct limine_mp_info *info, uint32_t index) {
  struct smp_cpu *cpu = &cpus[index];
  cpu->self = cpu;
  cpu->cpu_id = index;
  cpu->lapic_id = info->lapic_id;
  cpu->state = SMP_CPU_STARTING;

  cpu->tss = (struct tss){0};
  cpu->tss.rsp0 = (uint64_t)&ap_stacks[index][SMP_AP_STACK_SIZE];
  cpu->syscall_kernel_rsp = cpu->tss.rsp0;
  for (int i = 0; i < 3; i++) {
    uint64_t top = (uint64_t)&ap_ist_stacks[index][i][SMP_IST_STACK_SIZE];
    if (i == 0) cpu->tss.ist1 = top;
    else if (i == 1) cpu->tss.ist2 = top;
    else cpu->tss.ist3 = top;
  }
  cpu->tss.iopb_offset = sizeof(struct tss);
  smp_ap_sched_stack_tops[index] =
      (uint64_t)&ap_sched_stacks[index][SMP_SCHED_STACK_SIZE];
  if (gdt_install_cpu_tss(index, &cpu->tss) == 0) {
    cpu->state = SMP_CPU_FAILED;
    return;
  }

  info->extra_argument = index;
  __atomic_store_n(&info->goto_address, smp_ap_entry, __ATOMIC_SEQ_CST);

  uint64_t deadline = timer_get_uptime_ms() + SMP_AP_TIMEOUT_MS;
  uint32_t state;
  while ((state = __atomic_load_n(&cpu->state, __ATOMIC_ACQUIRE)) ==
             SMP_CPU_STARTING &&
         timer_get_uptime_ms() < deadline) {
    __asm__ volatile("pause");
  }
  if (state == SMP_CPU_STARTING) {
    /* Abandon atomique ; si l'AP a publié son état entre-temps, il gagne. */
    uint32_t expected = SMP_CPU_STARTING;
    if (__atomic_compare_exchange_n(&cpu->state, &expected, SMP_CPU_FAILED,
                                    false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      cpu->error = SMP_AP_ERR_TIMEOUT;
      state = SMP_CPU_STARTING;
    } else {
      state = expected;
    }
  }

  if (state == SMP_CPU_ONLINE) {
    online_count++;
    if (index > ap_last_index) ap_last_index = index;
    KLOG_INFO_DEC("SMP", smp_ready ? "AP online (scheduler idle), cpu index: "
                                   : "AP online and parked, cpu index: ",
                  index);
    KLOG_INFO_DEC("SMP", "  LAPIC id (Limine): ", cpu->lapic_id);
    KLOG_INFO_DEC("SMP", "  LAPIC id (hardware): ", cpu->hw_lapic_id);
    KLOG_INFO_HEX64("SMP", "  CR4: ", cpu->cr4);
    if (cpu->cr0 != bsp_cfg.cr0 || cpu->cr4 != bsp_cfg.cr4 ||
        cpu->efer != bsp_cfg.efer ||
        cpu->hw_lapic_id != cpu->lapic_id) {
      KLOG_WARN("SMP", "  AP state differs from BSP");
    }
  } else if (state == SMP_CPU_FAILED) {
    KLOG_ERROR_DEC("SMP", "AP initialization failed, cpu index: ", index);
    KLOG_ERROR_DEC("SMP", "  error code: ", cpu->error);
  } else {
    /* Abandonné (STARTING -> FAILED) : s'il arrive plus tard, son CAS échoue
     * et il reste parqué, hors des comptes et du scheduling. */
    KLOG_ERROR_DEC("SMP", "AP did not respond, abandoned, cpu index: ", index);
  }
}

void smp_init_bsp_gs(void) {
  cpus[0].self = &cpus[0];
  cpus[0].cpu_id = 0;
  cpus[0].state = SMP_CPU_ONLINE;
  if (cpus[0].syscall_kernel_rsp == 0) {
    cpus[0].syscall_kernel_rsp = tss_get()->rsp0;
  }
  wrmsr(MSR_GS_BASE, 0);
  wrmsr(MSR_KERNEL_GS_BASE, (uint64_t)&cpus[0]);
  __atomic_store_n(&bsp_gs_ready, 1, __ATOMIC_RELEASE);
}

void smp_bsp_set_kernel_rsp(uint64_t rsp0) {
  cpus[0].syscall_kernel_rsp = rsp0;
}

void smp_bsp_set_current(struct thread *t) {
  cpus[0].current = t;
}

struct smp_cpu *smp_this_cpu(void) {
  if (!__atomic_load_n(&bsp_gs_ready, __ATOMIC_ACQUIRE)) {
    return &cpus[0];
  }
  struct smp_cpu *cpu;
  uint64_t flags;
  __asm__ volatile(
      "pushfq\n\t"
      "popq %1\n\t"
      "cli\n\t"
      "swapgs\n\t"
      "movq %%gs:0, %0\n\t"
      "swapgs\n\t"
      "pushq %1\n\t"
      "popfq\n\t"
      : "=r"(cpu), "=&r"(flags)
      :
      : "memory", "cc");
  return cpu;
}

uint32_t smp_this_cpu_id(void) {
  return smp_this_cpu()->cpu_id;
}

void smp_init(void) {
  struct limine_mp_response *resp = mp_request.response;
  cpus[0].self = &cpus[0];
  cpus[0].cpu_id = 0;
  cpus[0].state = SMP_CPU_ONLINE;

  if (resp == NULL) {
    KLOG_WARN("SMP", "No Limine MP response, running on the BSP only");
    return;
  }

  detected_count = (uint32_t)resp->cpu_count;
  cpus[0].lapic_id = resp->bsp_lapic_id;
  KLOG_INFO_DEC("SMP", "CPUs reported by Limine: ", detected_count);
  KLOG_INFO_DEC("SMP", "BSP LAPIC id: ", resp->bsp_lapic_id);
  if (detected_count <= 1) {
    KLOG_INFO("SMP", "Single CPU system");
    return;
  }

  smp_enabled = !cmdline_has("nosmp");
  capture_bsp_config();
  cpus[0].x2apic = bsp_cfg.x2apic;
  if (!bsp_cfg.x2apic) {
    bsp_cfg.lapic = (volatile uint8_t *)ioremap(bsp_cfg.apic_phys, 4096);
    if (bsp_cfg.lapic == NULL) {
      KLOG_ERROR("SMP", "Cannot map the local APIC, APs stay in Limine");
      return;
    }
  }
  park_idt_init();

  if (!smp_enabled) {
    KLOG_INFO("SMP", "nosmp: APs stay parked");
  } else if (bsp_lapic_setup() != 0) {
    KLOG_ERROR("SMP", "BSP LAPIC setup failed, APs stay parked");
  } else if (lapic_timer_calibrate() != 0) {
    KLOG_ERROR("SMP", "LAPIC timer calibration failed, APs stay parked");
  } else if (ap_idt_init() != 0) {
    KLOG_ERROR("SMP", "AP IDT has a non-interrupt gate, APs stay parked");
  } else {
    KLOG_INFO_DEC("SMP", "LAPIC timer ticks per ms (div 16): ",
                  lapic_ticks_per_ms);
    KLOG_INFO("SMP", "AP IDT: interrupt gates only (IF=0 on every entry)");
    smp_ready = true;
  }

  uint32_t next = 1;
  for (uint64_t i = 0; i < resp->cpu_count; i++) {
    struct limine_mp_info *info = resp->cpus[i];
    if (info->lapic_id == resp->bsp_lapic_id) continue;
    if (next >= SMP_MAX_CPUS || next >= 32) {
      KLOG_WARN_DEC("SMP", "CPU limit reached, AP left in Limine, LAPIC id: ",
                    info->lapic_id);
      continue;
    }
    start_ap(info, next++);
  }

  KLOG_INFO_DEC("SMP", "CPUs online: ", online_count);
}

void smp_start_scheduling(void) {
  if (!smp_ready || online_count <= 1) {
    KLOG_INFO("SMP", "User threads run on the BSP only");
    return;
  }
  __atomic_store_n(&sched_active, 1, __ATOMIC_SEQ_CST);
  KLOG_INFO_DEC("SMP", "SMP scheduling active, CPUs running user threads: ",
                smp_sched_cpu_count());
  for (uint32_t i = 1; i <= ap_last_index; i++) smp_send_resched(i);
}

uint32_t smp_cpu_count(void) { return online_count; }

uint32_t smp_cpu_detected_count(void) { return detected_count; }

uint32_t smp_get_lapic_ticks_per_ms(void) { return lapic_ticks_per_ms; }
