#ifndef _SCHED_H
#define _SCHED_H
#include <stddef.h>
#include <sys/types.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Masque d'affinite ; ALOS n'exploite que les 32 premiers CPU. */
#define CPU_SETSIZE 1024
typedef struct {
  unsigned long __bits[CPU_SETSIZE / (8 * sizeof(unsigned long))];
} cpu_set_t;

#define __CPU_NBITS (8 * sizeof(unsigned long))
/* Helpers types : l'indice est evalue une seule fois ; un indice negatif
 * (converti en tres grand non signe) ou >= CPU_SETSIZE est ignore. */
static __inline__ int __cpu_index_valid(unsigned long long __cpu) {
  return __cpu < (unsigned long long)CPU_SETSIZE;
}
static __inline__ void __cpu_set(unsigned long long __cpu, cpu_set_t *__set) {
  if (__cpu_index_valid(__cpu))
    __set->__bits[__cpu / __CPU_NBITS] |= 1UL << (__cpu % __CPU_NBITS);
}
static __inline__ void __cpu_clr(unsigned long long __cpu, cpu_set_t *__set) {
  if (__cpu_index_valid(__cpu))
    __set->__bits[__cpu / __CPU_NBITS] &= ~(1UL << (__cpu % __CPU_NBITS));
}
static __inline__ int __cpu_isset(unsigned long long __cpu,
                                  const cpu_set_t *__set) {
  return __cpu_index_valid(__cpu) &&
         (__set->__bits[__cpu / __CPU_NBITS] & (1UL << (__cpu % __CPU_NBITS))) != 0;
}
#define CPU_ZERO(set) __builtin_memset((set), 0, sizeof(cpu_set_t))
#define CPU_SET(cpu, set) __cpu_set((unsigned long long)(long long)(cpu), (set))
#define CPU_CLR(cpu, set) __cpu_clr((unsigned long long)(long long)(cpu), (set))
#define CPU_ISSET(cpu, set) \
  __cpu_isset((unsigned long long)(long long)(cpu), (set))
#define CPU_COUNT(set) __sched_cpucount(sizeof(cpu_set_t), (set))

int sched_yield(void);
/* CPU d'ou le thread courant est entre dans le noyau pour cet appel. */
int sched_getcpu(void);
/* pid 0 (thread appelant) uniquement. */
int sched_setaffinity(pid_t pid, size_t size, const cpu_set_t *set);
int sched_getaffinity(pid_t pid, size_t size, cpu_set_t *set);
int __sched_cpucount(size_t size, const cpu_set_t *set);

#ifdef __cplusplus
}
#endif
#endif