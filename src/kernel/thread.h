/* src/kernel/thread.h - Thread Management (Multithreading avancé) */
#ifndef THREAD_H
#define THREAD_H

#include <stdint.h>
#include <stdbool.h>

/* ========================================
 * Constantes
 * ======================================== */

#define THREAD_NAME_MAX         32          /* Longueur max du nom de thread */
#define THREAD_DEFAULT_STACK_SIZE (16 * 1024)  /* 16 KiB par défaut */
#define THREAD_MAGIC            0x54485244  /* 'THRD' */
#define MAX_THREADS             64          /* Nombre max de threads */

/* Time slice par défaut (en ticks) */
#define THREAD_TIME_SLICE_DEFAULT 10

/* Nice values - Unix convention */
#define THREAD_NICE_MIN         -20     /* Highest priority */
#define THREAD_NICE_MAX         19      /* Lowest priority */
#define THREAD_NICE_DEFAULT     0       /* Normal priority */

/* Aging threshold for Rocket Boost (in ticks) */
#define THREAD_AGING_THRESHOLD  100     /* 100ms before boost */

/* Error codes */
#define ETIMEDOUT               110     /* Connection timed out */

/* Default shutdown timeout for worker pool (ms) */
#define WORKER_SHUTDOWN_TIMEOUT_MS 5000

/* ========================================
 * Interrupt Frame - Contexte CPU complet (x86-64)
 * Défini dans arch/x86_64/idt.h, on utilise un forward declaration
 * ======================================== */

/* Forward declaration - la structure complète est dans idt.h */
struct interrupt_frame;
typedef struct interrupt_frame interrupt_frame_t;

/* ========================================
 * Types de priorité
 * ======================================== */

typedef enum {
    THREAD_PRIORITY_IDLE = 0,       /* Idle - seulement quand rien d'autre */
    THREAD_PRIORITY_BACKGROUND,     /* Tâches de fond */
    THREAD_PRIORITY_NORMAL,         /* Priorité normale */
    THREAD_PRIORITY_HIGH,           /* Haute priorité */
    THREAD_PRIORITY_UI,             /* Interface utilisateur - réactive */
    THREAD_PRIORITY_COUNT
} thread_priority_t;

/* ========================================
 * États des threads
 * ======================================== */

typedef enum {
    THREAD_STATE_READY,             /* Prêt à être exécuté */
    THREAD_STATE_RUNNING,           /* En cours d'exécution */
    THREAD_STATE_BLOCKED,           /* Bloqué (wait queue, sleep, I/O) */
    THREAD_STATE_SLEEPING,          /* En attente (sleep) */
    THREAD_STATE_ZOMBIE             /* Terminé, en attente de cleanup */
} thread_state_t;

/* ========================================
 * Structures forward declarations
 * ======================================== */

typedef struct thread thread_t;
typedef struct process process_t;
typedef struct wait_queue wait_queue_t;
typedef struct spinlock spinlock_t;

/* Point d'entrée de thread */
typedef void (*thread_entry_t)(void *arg);

/* Prédicat pour wait_queue_wait */
typedef bool (*wait_queue_predicate_t)(void *context);

/* ========================================
 * Spinlock
 * ======================================== */

struct spinlock {
    volatile uint32_t value;
};

static inline void spinlock_init(spinlock_t *lock)
{
    if (lock) {
        lock->value = 0;
    }
}

static inline void spinlock_lock(spinlock_t *lock)
{
    if (!lock) return;
    while (__sync_lock_test_and_set(&lock->value, 1) != 0) {
        while (lock->value) {
            __asm__ volatile("pause");
        }
    }
}

static inline void spinlock_unlock(spinlock_t *lock)
{
    if (!lock) return;
    __sync_lock_release(&lock->value);
}

static inline bool spinlock_trylock(spinlock_t *lock)
{
    if (!lock) return false;
    return __sync_lock_test_and_set(&lock->value, 1) == 0;
}

/* ========================================
 * IRQ-safe Spinlock variants
 * These disable interrupts to prevent deadlock when
 * the same lock is used from both thread and IRQ context.
 * ======================================== */

static inline uint64_t spinlock_irqsave(spinlock_t *lock)
{
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0" : "=r"(flags));
    __asm__ volatile("cli");
    if (lock) {
        while (__sync_lock_test_and_set(&lock->value, 1) != 0) {
            while (lock->value) {
                __asm__ volatile("pause");
            }
        }
    }
    return flags;
}

static inline void spinlock_irqrestore(spinlock_t *lock, uint64_t flags)
{
    if (lock) {
        __sync_lock_release(&lock->value);
    }
    __asm__ volatile("pushq %0; popfq" : : "r"(flags) : "memory", "cc");
}

/* ========================================
 * Wait Queue - Synchronisation
 * ======================================== */

struct wait_queue {
    thread_t *head;
    thread_t *tail;
    spinlock_t lock;
};

/* ========================================
 * Structure Thread
 * ======================================== */

struct thread {
    /* Identité */
    uint32_t tid;                   /* Thread ID unique */
    char name[THREAD_NAME_MAX];     /* Nom du thread (debug) */
    uint32_t magic;                 /* Magic number pour validation */
    uint64_t errno_address;          /* Cellule errno user privee au thread */
    void *xstate;
    uint64_t fs_base;
    uint64_t tls_mapping;
    uint64_t tls_mapping_size;
    struct thread_completion *completion;
    
    /* Lien avec le processus */
    process_t *owner;               /* Processus propriétaire */
    
    /* État */
    thread_state_t state;           /* État actuel */
    volatile int should_terminate;  /* Flag pour demander l'arrêt */
    bool exited;                    /* Thread a appelé exit */
    int exit_status;                /* Code de sortie */
    bool first_switch;              /* True si le thread n'a jamais été exécuté */
    
    /* Contexte CPU (x86-64) */
    uint64_t rsp;                   /* Stack Pointer sauvegardé */
    uint64_t rsp0;                  /* Kernel Stack top (pour TSS) */
    
    /* Stack */
    void *stack_base;               /* Base de la stack allouée */
    uint64_t stack_size;            /* Taille de la stack */
    
    /* Point d'entrée */
    thread_entry_t entry;           /* Fonction d'entrée */
    void *arg;                      /* Argument pour la fonction */
    
    /* Scheduling */
    thread_priority_t base_priority;    /* Priorité de base */
    thread_priority_t priority;         /* Priorité actuelle (peut être boostée) */
    uint32_t time_slice_remaining;      /* Ticks restants avant préemption */

    /* Nice value and aging (Rocket Boost) */
    int8_t nice;                        /* Nice value: -20 (high) to +19 (low) */
    bool is_boosted;                    /* Thread is temporarily boosted by aging */
    uint64_t wait_start_tick;           /* When thread entered wait/ready state */

    /* CPU accounting */
    uint64_t cpu_ticks;                 /* Total CPU time consumed (in ticks) */
    uint64_t context_switches;          /* Number of times scheduled */
    uint64_t run_start_tick;            /* When thread started running (for accounting) */

    /* SMP preparation */
    uint32_t cpu_affinity;              /* CPU affinity mask (0xFFFFFFFF = any CPU) */
    uint32_t last_cpu;                  /* Last CPU this thread ran on */

    /* Sleep */
    uint64_t wake_tick;             /* Tick auquel réveiller le thread */
    
    /* Wait queue */
    wait_queue_t *waiting_queue;    /* Queue sur laquelle on attend */
    thread_t *wait_queue_next;      /* Prochain dans la wait queue */

    /* Timeout support (scheduler integrated) */
    uint64_t timeout_tick;          /* Tick absolu de timeout (0 = pas de timeout) */
    thread_t *timeout_next;
    int wait_result;                /* Résultat du wait (0=succès, -ETIMEDOUT=timeout) */
    wait_queue_t *current_wait_queue; /* Wait queue courante pour retrait forcé par timeout */

    /* Join support */
    wait_queue_t join_waiters;      /* Threads en attente de la fin de ce thread */

    /* Reaper support */
    thread_t *zombie_next;          /* Prochain dans la zombie list du reaper */
    
    /* Blocking syscall support */
    bool needs_yield;               /* True if thread should yield after syscall */
    struct syscall_context *syscall_ctx;  /* Context for blocking syscalls (NULL if not in syscall) */
    
    /* Liste chaînée pour le scheduler */
    thread_t *sched_next;           /* Prochain dans la run queue */
    thread_t *sched_prev;           /* Précédent dans la run queue */
    /* 1 si le thread est chaîné dans une run queue (protégé par
     * g_scheduler_lock) : rend la mise en file idempotente quand un AP
     * réveille un thread que le BSP est encore en train de quitter. */
    volatile uint8_t on_runqueue;
    
    /* Liste de tous les threads d'un process */
    thread_t *proc_next;            /* Prochain thread du même process */
    
    /* Préemption */
    volatile uint32_t preempt_count;    /* > 0 = préemption désactivée */
    volatile bool preempt_pending;      /* Préemption demandée mais différée */

    /* SMP maître/esclave (voir docs/SMP.md) */
    volatile uint32_t smp_cpu;          /* AP exécutant le thread (0 = aucun) */
    volatile uint8_t smp_user_ready;    /* rsp = frame Ring 3, éligible pour un AP */
    uint64_t smp_cr2;                   /* CR2 d'un #PF reçu sur un AP */
    uint32_t smp_entry_cpu;             /* CPU d'origine de l'entrée noyau */
    uint64_t kprof_handoff_tsc;         /* rdtsc du transfert vers le BSP */
    uint32_t kprof_slot;                /* entrée transférée (kprof.h) */
    /* futex_wait garé depuis un AP (futex.c) : rsp est la trame Ring 3,
     * le résultat est déjà dans rax. Protégé par g_futex_lock. */
    void *futex_park_slot;
    uint8_t sys_slept;                  /* l'appel système courant a dormi (BSP) */
    uint64_t futex_park_deadline;       /* tick d'expiration, 0 = aucun */
    thread_t *futex_park_next;          /* liste des attentes datées */
    thread_t *futex_park_prev;
};

/* ========================================
 * Fonctions publiques - Préemption Control
 * ======================================== */

/**
 * Désactive la préemption (peut être imbriqué).
 */
void preempt_disable(void);

/**
 * Réactive la préemption et préempte si nécessaire.
 */
void preempt_enable(void);

/**
 * Vérifie si la préemption est activée.
 */
bool preempt_enabled(void);

/* ========================================
 * Fonctions publiques - Wait Queue
 * ======================================== */

/**
 * Initialise une wait queue.
 */
void wait_queue_init(wait_queue_t *queue);

/**
 * Attend sur une wait queue jusqu'à ce que le prédicat soit vrai.
 * Bloque le thread courant si le prédicat est faux.
 */
void wait_queue_wait(wait_queue_t *queue, wait_queue_predicate_t predicate, void *context);

/**
 * Attend sur une wait queue avec timeout.
 * @param queue Wait queue
 * @param predicate Prédicat à vérifier (peut être NULL)
 * @param context Contexte pour le prédicat
 * @param timeout_ms Timeout en millisecondes (0 = infini)
 * @return true si réveillé par signal, false si timeout
 */
bool wait_queue_wait_timeout(wait_queue_t *queue, wait_queue_predicate_t predicate, 
                             void *context, uint32_t timeout_ms);

/**
 * Retire un thread spécifique d'une wait queue (pour timeout forcé).
 * @param queue Wait queue
 * @param thread Thread à retirer
 * @return true si trouvé et retiré, false sinon
 */
bool wait_queue_remove(wait_queue_t *queue, thread_t *thread);

/**
 * Réveille un thread de la wait queue.
 */
void wait_queue_wake_one(wait_queue_t *queue);

/**
 * Réveille tous les threads de la wait queue.
 */
void wait_queue_wake_all(wait_queue_t *queue);

/* ========================================
 * Fonctions publiques - Thread
 * ======================================== */

/**
 * Crée un nouveau thread kernel.
 */
thread_t *thread_create(const char *name, thread_entry_t entry, void *arg, 
                        uint32_t stack_size, thread_priority_t priority);

/**
 * Crée un thread dans un processus existant.
 */
thread_t *thread_create_in_process(process_t *proc, const char *name,
                                   thread_entry_t entry, void *arg,
                                   uint32_t stack_size, thread_priority_t priority);

/**
 * Crée un thread user mode pour un processus, sans le rendre exécutable.
 * Le thread démarrera en Ring 3 à l'adresse entry_point avec la stack user_esp.
 * 
 * @param proc        Processus propriétaire
 * @param name        Nom du thread
 * @param entry_point Point d'entrée en user mode (EIP)
 * @param user_esp    Stack pointer user mode (ESP)
 * @param arg         Argument à passer au thread (sera dans RDI)
 * @param kernel_stack Stack kernel pré-allouée (pour les syscalls)
 * @param kernel_stack_size Taille de la kernel stack
 * @return Thread créé, ou NULL si erreur
 */
thread_t *thread_create_user(process_t *proc, const char *name,
                             uint64_t entry_point, uint64_t user_rsp,
                             void *arg, void *kernel_stack, uint64_t kernel_stack_size);

/**
 * Crée un thread user à partir d'un frame d'interruption sauvegardé.
 * Utilisé par fork() pour reprendre exactement après le syscall.
 * Le thread n'est pas mis dans le scheduler : l'appelant appelle
 * scheduler_enqueue_user() une fois l'enfant entièrement initialisé.
 */
thread_t *thread_create_user_from_frame(process_t *proc, const char *name,
                                        const interrupt_frame_t *frame,
                                        void *kernel_stack,
                                        uint64_t kernel_stack_size);

/**
 * Termine le thread courant.
 */
void thread_exit(int status) __attribute__((noreturn));

/**
 * Attend la terminaison d'un thread.
 * @return Code de sortie du thread
 */
int thread_join(thread_t *thread);

/**
 * Attend la terminaison d'un thread avec timeout.
 * @param thread Thread à attendre
 * @param timeout_ms Timeout en millisecondes (0 = infini)
 * @return Code de sortie du thread, ou -ETIMEDOUT si timeout
 */
int thread_join_timeout(thread_t *thread, uint32_t timeout_ms);

/**
 * Tue un thread.
 */
bool thread_kill(thread_t *thread, int status);

/**
 * Retourne le thread courant.
 */
thread_t *thread_current(void);

/* Priorité effective (héritage de priorité), file mise à jour. */
void scheduler_change_priority(thread_t *thread, thread_priority_t priority);

/* Rend éligible (AP ou BSP) un thread bloqué dont rsp est une trame Ring 3
 * prête : sa reprise ne nécessite aucun code noyau. */
void scheduler_wake_user_frame(thread_t *thread);

/* Vrai une fois l'ordonnanceur démarré. */
bool scheduler_is_active(void);

/* Vrai pour le thread idle du BSP. */
bool thread_is_idle(thread_t *thread);

/**
 * Retourne le TID du thread courant.
 */
uint32_t thread_get_tid(void);

/**
 * Définit la priorité d'un thread.
 */
void thread_set_priority(thread_t *thread, thread_priority_t priority);

/**
 * Définit la nice value d'un thread (-20 à +19).
 * Recalcule automatiquement la priorité.
 */
void thread_set_nice(thread_t *thread, int8_t nice);

/**
 * Retourne la nice value d'un thread.
 */
int8_t thread_get_nice(thread_t *thread);

/**
 * Retourne le temps CPU utilisé par un thread (en millisecondes).
 */
uint64_t thread_get_cpu_time_ms(thread_t *thread);

/**
 * Cède le CPU au scheduler.
 */
void thread_yield(void);

/**
 * Met le thread courant en sommeil pour un nombre de ticks.
 */
void thread_sleep_ticks(uint64_t ticks);

/**
 * Met le thread courant en sommeil pour un nombre de millisecondes.
 */
void thread_sleep_ms(uint32_t ms);

/**
 * Vérifie si le thread doit s'arrêter.
 */
bool thread_should_exit(void);

/**
 * Retourne le nom de l'état d'un thread.
 */
const char *thread_state_name(thread_state_t state);

/**
 * Retourne le nom de la priorité d'un thread.
 */
const char *thread_priority_name(thread_priority_t priority);

/* ========================================
 * Scheduler
 * ======================================== */

/**
 * Initialise le scheduler de threads.
 */
void scheduler_init(void);

/**
 * Lance le scheduler (appelé une fois au boot).
 */
void scheduler_start(void);

/**
 * Appelé par le timer IRQ pour la préemption.
 */
void scheduler_tick(void);

/**
 * Appelé par l'IRQ timer pour préempter depuis le contexte d'interruption.
 * @param frame Pointeur vers les registres sauvegardés sur la stack
 * @return Nouveau ESP si préemption, 0 si pas de changement
 */
uint64_t scheduler_preempt(interrupt_frame_t *frame);

/*
 * SMP asymétrique. Les AP reprennent les trames Ring 3 publiées et peuvent
 * traiter certaines entrées noyau sans transférer le thread au BSP.
 *
 * scheduler_preempt_force : préemption immédiate d'une frame Ring 3 (ou du
 * thread idle) sur le BSP, ex. après une IPI de reschedule ou le retour d'une
 * entrée noyau déléguée par un AP. Retourne le nouveau RSP ou 0.
 * scheduler_finish_switch : appelé par l'assembleur une fois la pile du
 * thread préempté quittée ; publie ce thread pour les AP.
 * scheduler_ap_pick : sous le verrou du scheduler, retire le thread éligible
 * le plus prioritaire autorisé sur cpu. Si current est fourni et garde la
 * priorité, la tranche est renouvelée et la fonction retourne NULL.
 * scheduler_ap_requeue : remet un thread quitté par un AP en file.
 */
uint64_t scheduler_preempt_force(interrupt_frame_t *frame);
void scheduler_finish_switch(void);
thread_t *scheduler_ap_pick(uint32_t cpu, thread_t *current);
void scheduler_ap_requeue(thread_t *thread, bool eligible);

/**
 * Force un context switch.
 */
void scheduler_schedule(void);

/**
 * Ajoute un thread à la run queue.
 */
void scheduler_enqueue(thread_t *thread);
void scheduler_enqueue_user(thread_t *thread);

/**
 * Retire un thread de la run queue.
 */
void scheduler_dequeue(thread_t *thread);

/**
 * Réveille les threads dont le sleep est terminé.
 */
void scheduler_wake_sleeping(void);

/**
 * Vérifie les threads bloqués avec timeout expiré.
 * Appelé depuis scheduler_tick().
 */
void check_thread_timeouts(void);

/* ========================================
 * Reaper Thread
 * ======================================== */

/**
 * Initialise le thread reaper pour le nettoyage des zombies.
 */
void reaper_init(void);

/**
 * Ajoute un thread zombie à la liste de nettoyage.
 * Appelé depuis thread_exit().
 */
void reaper_add_zombie(thread_t *thread);

/* ========================================
 * Debug
 * ======================================== */

/**
 * Affiche les threads en cours.
 */
void thread_list_debug(void);

/**
 * Récupère les informations sur tous les threads existants.
 * Rempli un tableau de proc_info_t.
 * @return Nombre d'entrées renseignées
 */
int thread_get_all_info(void *out_table, int max_entries);

#endif /* THREAD_H */
