/* src/kernel/process.h - Process/Thread Management */
#ifndef PROCESS_H
#define PROCESS_H

#include "thread.h" /* Include du nouveau système de threads */
#include "shared_memory.h"
#include "../fs/file.h"
#include "../include/memlayout.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../include/process_abi.h"

/* ========================================
 * Constantes
 * ======================================== */

#define KERNEL_STACK_SIZE                                                      \
  32768                     /* Taille de la stack kernel par thread (32 KiB) */
#define MAX_PROCESSES 64    /* Nombre max de processus */
#define PROCESS_NAME_MAX 32 /* Longueur max du nom de processus */
#define PROCESS_CWD_MAX 4096 /* Doit rester compatible avec VFS_MAX_PATH */

/* User stack layout is centralized in ../include/memlayout.h */

/* États des processus */
typedef enum {
  PROCESS_STATE_READY,     /* Prêt à être exécuté */
  PROCESS_STATE_RUNNING,   /* En cours d'exécution */
  PROCESS_STATE_BLOCKED,   /* En attente (I/O, sleep, etc.) */
  PROCESS_STATE_ZOMBIE,    /* Terminé, en attente de join */
  PROCESS_STATE_TERMINATED /* Terminé */
} process_state_t;

/* ========================================
 * Structures
 * ======================================== */

/**
 * Registres CPU sauvegardés lors d'un context switch (x86-64).
 *
 * Note: On ne sauvegarde que les registres callee-saved
 * selon la convention System V AMD64 ABI.
 *
 * Registres callee-saved: RBX, RBP, R12-R15
 * Layout sur la stack après un switch:
 *   [R15]
 *   [R14]
 *   [R13]
 *   [R12]
 *   [RBP]
 *   [RBX]
 *   [RIP]  <- Adresse de retour (ret sautera ici)
 */
typedef struct {
  uint64_t rbx;
  uint64_t rbp;
  uint64_t r12;
  uint64_t r13;
  uint64_t r14;
  uint64_t r15;
  uint64_t rip; /* Adresse de retour */
} __attribute__((packed)) context_t;

/**
 * Structure représentant un processus.
 * Un processus peut contenir plusieurs threads.
 */
typedef struct process {
  uint32_t pid;                  /* Process ID unique */
  char name[PROCESS_NAME_MAX];   /* Nom du processus (debug) */
  process_state_t state;         /* État du processus */
  volatile int should_terminate; /* Flag pour demander l'arrêt (CTRL+C) */
  int exit_status;               /* Code de sortie */
  uint32_t native_exit_reason;   /* Cause native, pas un numero de signal */

  /* ===== Context (x86-64) ===== */
  uint64_t rsp;  /* Stack Pointer sauvegardé */
  uint64_t rsp0; /* Stack Pointer kernel (base pour TSS) */
  uint64_t cr3;  /* Adresse physique du PML4 (pour switch CR3) */

  /* ===== Mémoire ===== */
  uint64_t *pml4;      /* PML4 (Page Map Level 4) */
  uint64_t heap_start; /* Start of heap (initial program break) */
  uint64_t heap_brk;   /* Current program break */
  uint64_t resident_pages;
  uint64_t peak_resident_pages;
  uint64_t exited_thread_cpu_ms;
  char cwd[PROCESS_CWD_MAX]; /* Répertoire courant, canonique et absolu */
  file_descriptor_t fd_table[MAX_FD]; /* Table privée, descriptions partageables */
  shm_process_mapping_t shm_mappings[SHM_MAX_MAPPINGS];
  /* Verrou SMP (IRQ-safe) protegeant vm_areas et les tables de pages associees.
   * Ordre des verrous : process->vm_lock -> g_kheap_lock -> g_pmm_lock.
   * Ne jamais dormir ni acquerir file_io_lock ni faire de uaccess sous vm_lock. */
  spinlock_t vm_lock;
  struct vm_area *vm_areas;
  uint64_t tls_image_address;
  uint64_t tls_file_size;
  uint64_t tls_mem_size;
  uint64_t tls_alignment;
  struct thread_completion *thread_completions;

  /* ===== Stack ===== */
  void *stack_base;    /* Base de la stack allouée (pour kfree) */
  uint64_t stack_size; /* Taille de la stack */

  /* ===== Threads ===== */
  thread_t *main_thread; /* Thread principal du processus */
  thread_t *thread_list; /* Liste de tous les threads */
  uint32_t thread_count; /* Nombre de threads actifs */

  /* ===== Synchronisation ===== */
  wait_queue_t wait_queue; /* Pour process_join */

  /* ===== Hiérarchie ===== */
  struct process *parent;       /* Processus parent */
  struct process *first_child;  /* Premier enfant */
  struct process *sibling_next; /* Prochain frère */
  struct process *sibling_prev; /* Frère précédent */

  /* ===== Liste chaînée circulaire ===== */
  struct process *next; /* Processus suivant dans la liste */
  struct process *prev; /* Processus précédent */

  /* ===== GUI / Framebuffer ===== */
  bool uses_framebuffer; /* Le processus utilise le framebuffer (GUI) */
  /* Attendu par process_join : seul ce dernier le libère (ni le reaper
   * comme orphelin, ni un waitpid concurrent). */
  bool kernel_joined;

} process_t;

/* ========================================
 * Variables globales (extern)
 * ======================================== */

/* Processus actuellement en cours d'exécution */
extern process_t *current_process;

/* Liste de tous les processus (tête de la liste circulaire) */
extern process_t *process_list;

/* Processus idle (le kernel main) */
extern process_t *idle_process;

/* ========================================
 * Fonctions publiques
 * ======================================== */

/**
 * Initialise le système de multitâche.
 * Crée le processus "idle" à partir du contexte actuel.
 */
void init_multitasking(void);

/**
 * Crée un nouveau thread kernel.
 *
 * @param function  Fonction à exécuter dans le thread
 * @param name      Nom du thread (pour debug)
 * @return          Pointeur vers le nouveau processus, ou NULL si erreur
 */
process_t *create_kernel_thread(void (*function)(void), const char *name);

/**
 * Ordonnanceur (Round Robin).
 * Passe au processus suivant dans la liste.
 */
void schedule(void);

/**
 * Force un changement de contexte vers un processus spécifique.
 *
 * @param next  Processus vers lequel basculer
 */
void switch_to(process_t *next);

/**
 * Termine le processus courant.
 */
void process_exit(void);

/**
 * Retourne le PID du processus courant.
 */
uint32_t getpid(void);

/**
 * Affiche la liste des processus (debug).
 */
void process_list_debug(void);
void process_rename_cwds(const char *old_path, const char *new_path);

/**
 * Yield - Cède volontairement le CPU au prochain processus.
 */
void yield(void);

/**
 * Tue toutes les tâches utilisateur (non-idle).
 * Appelé par CTRL+C.
 */
void kill_all_user_tasks(void);

/**
 * Vérifie si le thread courant doit s'arrêter.
 * À appeler dans les boucles des threads.
 * @return 1 si le thread doit s'arrêter, 0 sinon
 */
int should_exit(void);

/**
 * Exécute un programme ELF en créant un nouveau processus User Mode.
 * Le processus est ajouté au scheduler et s'exécutera lors du prochain cycle.
 *
 * @param filename  Chemin du fichier ELF à exécuter
 * @return          PID du nouveau processus, ou -1 si erreur
 */
int process_execute(const char *filename);

/**
 * Lance immédiatement un programme ELF (bloquant).
 * Charge et exécute le programme, puis retourne au shell via sys_exit.
 *
 * @param filename  Chemin du fichier ELF à exécuter
 * @param argc      Nombre d'arguments
 * @param argv      Tableau d'arguments
 * @return          0 si succès, -1 si erreur (ne retourne pas normalement)
 */
int process_exec_and_wait(const char *filename, int argc, char **argv);

/**
 * Charge et démarre un programme ELF comme processus User Mode, sans
 * attendre sa terminaison. Utilisé par process_exec_and_wait() et par
 * sys_spawn_wait() (qui attend ensuite via process_join()).
 *
 * @param filename  Chemin du fichier ELF à exécuter
 * @param argc      Nombre d'arguments
 * @param argv      Tableau d'arguments
 * @return          Pointeur vers le processus créé, ou NULL si erreur
 */
process_t *process_spawn(const char *filename, int argc, char **argv);
/* Comme process_spawn, pour un appelant qui fera process_join (seul à le libérer). */
process_t *process_spawn_joined(const char *filename, int argc, char **argv);

/**
 * Duplique le processus user courant et son contexte d'exécution.
 */
int process_fork(const interrupt_frame_t *frame);

/**
 * Remplace transactionnellement l'image du processus user courant.
 */
int process_execve(interrupt_frame_t *frame, const char *filename,
                   char *const argv[], char *const envp[]);

/**
 * Attend et reap un enfant du processus courant.
 */
int process_waitpid(int pid, int *status, int options);
int process_native_wait(int pid, alos_process_exit_t *output, uint32_t timeout_ms);
int process_native_terminate(int pid, int raw_status);
int process_native_query(int pid, alos_process_info_t *output);

/**
 * Notifie le parent et adopte les enfants à la terminaison d'un processus.
 * Retourne vrai si le processus terminé est un orphelin auto-reapable.
 */
bool process_complete_exit(process_t *proc);

/**
 * Détache et libère une structure de processus déjà nettoyée par le reaper.
 */
void process_reap(process_t *proc);

/* Fonctions de log pour le lifecycle des processus */
void proc_log_wait_begin(uint32_t pid);
void proc_log_last_thread_exited(uint32_t pid);
void proc_log_zombie(uint32_t pid, int status);
void proc_log_waking_parent(uint32_t pid);
void proc_log_wait_completed(uint32_t pid, int status);
void proc_log_final_reap(uint32_t pid);
/* ========================================
 * Nouvelles fonctions Multithreading
 * ======================================== */

/**
 * Crée un nouveau processus kernel.
 */
process_t *process_create_kernel(const char *name, thread_entry_t entry,
                                 void *arg, uint32_t stack_size);

/**
 * Met le processus courant en sommeil pendant un nombre de millisecondes.
 */
void process_sleep_ms(uint32_t ms);

/**
 * Cède le CPU au scheduler.
 */
void process_yield(void);

/**
 * Attend la fin d'un processus.
 * @return Code de sortie du processus
 */
int process_join(process_t *proc);

/**
 * Tue un processus et tous ses threads.
 */
void process_kill(process_t *proc);

/**
 * Tue l'arbre de processus (process et tous ses enfants).
 */
void process_kill_tree(process_t *proc);

/**
 * Retourne le processus courant.
 */
process_t *process_current(void);

/**
 * Résout un chemin absolu ou relatif au cwd du processus courant.
 * Canonicalise les séparateurs, "." et ".." sans remonter au-dessus de "/".
 */
int process_resolve_path(const char *path, char *resolved, size_t size);

/**
 * Vérifie si un processus est zombie.
 */
bool process_is_zombie(process_t *proc);

/**
 * Retourne le nom de l'état d'un processus.
 */
const char *process_state_name(process_state_t state);

/**
 * Prend un snapshot de tous les processus.
 */
typedef struct {
  uint32_t pid;
  process_state_t state;
  thread_state_t thread_state;
  const char *name;
  const char *thread_name;
  bool is_current;
  uint32_t time_slice_remaining;
} process_info_t;

size_t process_snapshot(process_info_t *buffer, size_t capacity);

/**
 * Gère une faute fatale (exception CPU ou violation mémoire) survenue dans un processus utilisateur.
 * Affiche un diagnostic, restaure la console si le processus était en mode GUI,
 * termine le processus et cède immédiatement la main au scheduler (ne retourne jamais).
 *
 * @param int_no      Numéro de l'interruption / exception CPU (ex: 14 = Page Fault, 13 = GPF)
 * @param rip         Adresse de l'instruction ayant causé la faute
 * @param fault_addr  Adresse virtuelle fautive (pour Page Fault / CR2, ou 0)
 * @param error_code  Code d'erreur poussé par le CPU
 */
void process_terminate_fault(uint64_t int_no, uint64_t rip, uint64_t fault_addr,
                             uint64_t error_code) __attribute__((noreturn));
void process_terminate_mapping_fault(uint64_t rip, uint64_t fault_addr,
                                     uint64_t error_code) __attribute__((noreturn));
void process_log_fault_context(const interrupt_frame_t *frame, uint64_t address);

/* ========================================
 * Fonction ASM (définie dans switch.s)
 * ======================================== */

/**
 * Effectue le context switch (défini en assembleur dans switch.s).
 *
 * @param old_esp_ptr  Pointeur où sauvegarder l'ESP actuel
 * @param new_esp      Nouvel ESP à charger
 * @param new_cr3      Adresse physique du nouveau Page Directory
 *
 * Note: Le changement de CR3 est effectué de manière atomique dans cette
 * fonction pour garantir que le code kernel reste accessible pendant
 * la transition entre espaces mémoire.
 */
extern void switch_task(uint64_t *old_rsp_ptr, uint64_t new_rsp,
                        uint64_t new_cr3);

void process_note_resident_pages(process_t *proc, int64_t delta);
void process_set_resident_pages(process_t *proc, uint64_t pages);
uint64_t process_peak_resident_pages(process_t *proc);
uint64_t process_cpu_time_ms(process_t *proc);
uint64_t process_thread_cpu_time_ms(void);

#endif /* PROCESS_H */
