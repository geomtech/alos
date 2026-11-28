/* src/arch/x86_64/smp.h - Découverte et parking des processeurs secondaires */
#ifndef X86_64_SMP_H
#define X86_64_SMP_H

#include <stdint.h>
#include "gdt.h"
#include "../../mm/vmm.h"

#define SMP_MAX_CPUS GDT_MAX_CPUS

enum smp_cpu_state {
    SMP_CPU_OFFLINE = 0,
    SMP_CPU_STARTING = 1,
    SMP_CPU_ONLINE = 2,   /* AP initialisé : parqué (nosmp) ou boucle idle SMP */
    SMP_CPU_FAILED = 3
};

/*
 * Bloc par CPU. Sur un AP, la base GS (GS_BASE et KERNEL_GS_BASE) pointe
 * sur ce bloc. Le BSP ne charge pas encore GS : ses points d'entrée ne font
 * pas de swapgs systématique (phase 2). Les offsets des premiers champs sont
 * utilisés par le stub assembleur de smp.c.
 */
struct smp_cpu {
    struct smp_cpu *self;          /* 0  */
    uint32_t cpu_id;               /* 8  : index logique ALOS, 0 = BSP */
    uint32_t lapic_id;             /* 12 : identifiant LAPIC fourni par Limine */
    volatile uint32_t state;       /* 16 : enum smp_cpu_state */
    uint32_t hw_lapic_id;          /* 20 : identifiant relu dans le LAPIC par l'AP */
    volatile uint64_t trap_count;  /* 24 : exceptions reçues pendant le parking */
    volatile uint64_t trap_word0;  /* 32 : [rsp] à l'entrée du trap */
    volatile uint64_t trap_word1;  /* 40 : [rsp + 8] à l'entrée du trap */
    uint64_t syscall_kernel_rsp;   /* 48 : pile noyau courante pour SYSCALL */
    uint64_t syscall_user_rsp;     /* 56 : scratch RSP utilisateur pour SYSCALL */
    uint32_t error;                /* code d'échec d'initialisation de l'AP */
    uint32_t x2apic;
    uint64_t cr0, cr4, efer;       /* valeurs relues par l'AP une fois prêt */
    struct tss tss;

    /* Phase 2 : exécution de threads Ring 3 (champs accédés via cpus[i]) */
    struct thread *volatile current; /* thread Ring 3 exécuté par l'AP */
    volatile uint64_t cur_cr3;     /* CR3 chargé (publié avant chargement) */
    volatile uint64_t flush_req;   /* générations de TLB shootdown demandées */
    volatile uint64_t flush_ack;   /* générations traitées */
    uint64_t flush_start;
    uint32_t flush_pages;         /* 0 : vidage complet */
    volatile uint32_t sched_ready; /* AP dans la boucle idle de scheduling */
    volatile uint32_t preempt_count; /* compteur de préemption par CPU */
    volatile uint64_t busy_ticks;  /* ticks LAPIC passés à exécuter un thread */
    volatile uint64_t idle_ticks;
    volatile uint64_t handoffs;    /* entrées noyau déléguées au BSP */
    volatile uint64_t ap_direct_syscalls; /* syscalls exécutés directement sur l'AP */
    volatile uint64_t ap_direct_faults;   /* #PF anonymes résolus directement sur l'AP */
    uint64_t last_tick_ms;         /* horloge au dernier tick LAPIC de ce CPU */
    uint64_t idle_start;           /* uptime en ms + 1, ou zéro hors idle */
    bool sched_timer_running;
} __attribute__((aligned(64)));

struct thread;

/* Initialise GS_BASE=0 et KERNEL_GS_BASE=&cpus[0] sur le BSP pour SYSCALL. */
void smp_init_bsp_gs(void);

/* Met à jour la pile noyau SYSCALL du BSP (miroir de TSS.RSP0). */
void smp_bsp_set_kernel_rsp(uint64_t rsp0);

/* Synchronise le thread courant publié dans cpus[0].current sur le BSP. */
void smp_bsp_set_current(struct thread *t);

/* Retourne le bloc par CPU courant (IRQ-safe, sans VMEXIT via swapgs). */
struct smp_cpu *smp_this_cpu(void);

/* Retourne l'index logique du CPU courant (0 = BSP, 1..N = AP). */
uint32_t smp_this_cpu_id(void);

/*
 * Découvre les CPU via la requête MP de Limine et amène chaque AP dans un
 * état défini. Doit être appelé par le BSP après vmm_init/mmio_init.
 */
void smp_init(void);
/* Mot présent dans la ligne de commande noyau Limine. */
bool smp_cmdline_has(const char *word);
/* Un AP inactif compatible avec ce masque d'affinité existe. */
bool smp_idle_ap_for(uint32_t affinity);

/*
 * Autorise les AP à exécuter des threads Ring 3 (après
 * timer_enable_scheduling). Sans effet avec « nosmp » ou un seul CPU.
 */
void smp_start_scheduling(void);

/* Vrai quand des AP peuvent exécuter des threads utilisateur. */
int smp_scheduling_active(void);

/* Nombre de CPU en ligne (BSP + AP). Vaut 1 avant smp_init(). */
uint32_t smp_cpu_count(void);

/* Nombre de CPU signalés par le bootloader. */
uint32_t smp_cpu_detected_count(void);

/* Nombre de CPU exécutant des threads (1 si le scheduling SMP est inactif). */
uint32_t smp_sched_cpu_count(void);

/* Masque des CPU exécutant des threads (bit 0 = BSP). */
uint32_t smp_sched_cpu_mask(void);

/* Thread Ring 3 exécuté par l'AP cpu (NULL si aucun). */
struct thread *smp_cpu_current(uint32_t cpu);

/* Réveille un AP idle autorisé par affinity (IPI de reschedule). */
void smp_kick_idle_ap(uint32_t affinity);

/* Retire un AP du masque de réveil avant de relâcher le verrou du scheduler. */
void smp_ap_mark_running(uint32_t cpu);

/* Envoie une IPI de reschedule à l'AP cpu. */
void smp_send_resched(uint32_t cpu);

/* Envoie une IPI de reschedule au BSP (utilisable depuis un AP). */
void smp_kick_bsp(void);

/* Statistique du CPU cpu : ticks LAPIC occupés (which=0), entrées noyau
 * déléguées au BSP (which=1), ticks idle (which=2) ; which=3 : IPI de TLB
 * shootdown renvoyées (tous CPU) ; which=4 : syscalls directs AP ; which=5 :
 * fautes anonymes directes AP. 0 pour le BSP (hors which=3) ou CPU absent. */
uint64_t smp_cpu_stat(uint32_t cpu, int which);

/* Vrai si le thread courant du BSP gagnerait à repartir sur un AP. */
int smp_should_offload(struct thread *thread);
struct interrupt_frame;
uint64_t smp_bsp_syscall_exit(struct interrupt_frame *frame);

/*
 * Partie distante du TLB shootdown : IPI vers les AP dont CR3 vaut dir (dir
 * NULL ou adresse noyau : tous les AP) puis attente de l'acquittement. Les AP
 * invalident la plage courte ou vident leur TLB. BSP uniquement, jamais sous g_scheduler_lock. Sans
 * effet tant que le scheduling SMP est inactif. Utiliser vmm_tlb_shootdown()
 * qui invalide aussi le CPU local.
 */
void smp_tlb_shootdown_remote(page_directory_t *dir, uint64_t va, uint64_t len);

/* Vrai si un AP a dir chargé dans CR3 (diagnostic). */
bool smp_dir_in_use_remote(page_directory_t *dir);

/* Attend qu'aucun AP n'ait dir chargé ; arrêt noyau sinon (fail-closed). */
void smp_require_dir_unused(page_directory_t *dir);

/* Fréquence calibrée du timer LAPIC (ticks/ms, diviseur 16), ou 0 si non calibré. */
uint32_t smp_get_lapic_ticks_per_ms(void);

/* Arrêt noyau explicite (BSP + AP) quand la sûreté SMP ne peut être garantie. */
void smp_panic(const char *reason) __attribute__((noreturn));

/* NMI du détecteur de blocage dur : écrit l'état du BSP sur COM1. Retourne
 * false si la NMI ne vient pas du détecteur. */
struct interrupt_frame;
bool smp_lockup_nmi(struct interrupt_frame *f);

#endif /* X86_64_SMP_H */
