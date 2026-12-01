/*
 * kprof : profilage léger du noyau.
 *
 * Le BSP sert encore tous les appels système non triviaux des AP (voir
 * docs/SMP.md). Pour savoir où part le temps, on compte par appel système :
 * nombre d'exécutions sur le BSP, cycles passés dedans (blocage compris),
 * nombre de transferts AP -> BSP et cycles d'attente avant leur prise en
 * charge. Les ticks du BSP sont aussi classés idle / Ring 3 / noyau, comme
 * les colonnes de /proc/stat sous Linux.
 *
 * Avec `kprof` sur la ligne de commande, un thread noyau journalise toutes
 * les 5 s les douze appels les plus coûteux depuis le relevé précédent.
 */
#include "kprof.h"
#include "klog.h"
#include "thread.h"
#include "timer.h"
#include "../arch/x86_64/idt.h"
#include "../arch/x86_64/smp.h"

struct kprof_slot {
  uint64_t calls, call_cycles;
  uint64_t handoffs, wait_cycles, svc_cycles;
};

static struct kprof_slot slots[KPROF_SLOTS];
static struct kprof_slot last[KPROF_SLOTS];
static uint64_t bsp_ticks[3], bsp_last[3];
static struct kprof_slot d[KPROF_SLOTS]; /* seul le thread kprof l'utilise */
static bool enabled;
static uint64_t ap_last[SMP_MAX_CPUS][2];
static uint64_t faults[KPROF_PF_KINDS], faults_last[KPROF_PF_KINDS];
static uint64_t events[KPROF_EVENTS], events_last[KPROF_EVENTS];
static uint64_t cycles_per_us;

/* Histogramme des RIP Ring 3 par tranche de 256 octets (table ouverte,
 * clés posées par CAS, vidée à chaque relevé), façon `perf top`. */
#define KPROF_RIP_SLOTS 4096
struct kprof_rip { uint64_t key; uint64_t count; };
static struct kprof_rip rips[KPROF_RIP_SLOTS];
static uint64_t rip_dropped;

void kprof_sample_user(uint64_t rip) {
  if (!enabled) return;
  uint64_t key = (rip >> 8) + 1;
  uint32_t h = (uint32_t)((key * 0x9E3779B97F4A7C15ull) >> 52);
  for (uint32_t probe = 0; probe < 32; probe++) {
    struct kprof_rip *r = &rips[(h + probe) & (KPROF_RIP_SLOTS - 1)];
    uint64_t cur = __atomic_load_n(&r->key, __ATOMIC_RELAXED);
    if (cur == 0) {
      uint64_t expected = 0;
      if (!__atomic_compare_exchange_n(&r->key, &expected, key, false,
                                       __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        cur = expected;
      else
        cur = key;
    }
    if (cur == key) {
      __atomic_add_fetch(&r->count, 1, __ATOMIC_RELAXED);
      return;
    }
  }
  __atomic_add_fetch(&rip_dropped, 1, __ATOMIC_RELAXED);
}

static char *put_hex(char *p, char *end, uint64_t v) {
  static const char digits[] = "0123456789abcdef";
  char tmp[16];
  int n = 0;
  do { tmp[n++] = digits[v & 15]; v >>= 4; } while (v && n < 16);
  if (p < end) *p++ = '0';
  if (p < end) *p++ = 'x';
  while (n && p < end) *p++ = tmp[--n];
  return p;
}

static void kprof_dump_rips(char *line, char *end);
static uint64_t tsc0, ms0;

uint32_t kprof_slot_of(const struct interrupt_frame *f) {
  if (f->int_no == 0x80)
    return f->rax < KPROF_SYSCALLS ? (uint32_t)f->rax : KPROF_SYSCALLS - 1;
  return f->int_no < 32 ? KPROF_SYSCALLS + (uint32_t)f->int_no
                        : KPROF_SYSCALLS - 1;
}

void kprof_handoff(uint32_t slot, uint64_t wait_cycles, uint64_t svc_cycles) {
  if (slot >= KPROF_SLOTS) return;
  struct kprof_slot *s = &slots[slot];
  __atomic_add_fetch(&s->handoffs, 1, __ATOMIC_RELAXED);
  uint64_t per_us = cycles_per_us;
  if (per_us) {
    uint64_t us = wait_cycles / per_us;
    kprof_event(us < 50 ? KPROF_EV_WAIT_50US : us < 500 ? KPROF_EV_WAIT_500US
                : us < 2000 ? KPROF_EV_WAIT_2MS : KPROF_EV_WAIT_LONG);
  }
  __atomic_add_fetch(&s->wait_cycles, wait_cycles, __ATOMIC_RELAXED);
  __atomic_add_fetch(&s->svc_cycles, svc_cycles, __ATOMIC_RELAXED);
}

void kprof_syscall(uint32_t slot, uint64_t cycles) {
  if (slot >= KPROF_SLOTS) return;
  __atomic_add_fetch(&slots[slot].calls, 1, __ATOMIC_RELAXED);
  __atomic_add_fetch(&slots[slot].call_cycles, cycles, __ATOMIC_RELAXED);
}

void kprof_bsp_tick(int mode) {
  if (mode >= 0 && mode < 3) bsp_ticks[mode]++;
}

void kprof_fault(enum kprof_fault_kind kind) {
  if ((unsigned)kind < KPROF_PF_KINDS)
    __atomic_add_fetch(&faults[kind], 1, __ATOMIC_RELAXED);
}

void kprof_event(enum kprof_event event) {
  if ((unsigned)event < KPROF_EVENTS)
    __atomic_add_fetch(&events[event], 1, __ATOMIC_RELAXED);
}

bool kprof_enabled(void) { return enabled; }

/* Formatage minimal : le noyau n'a pas de snprintf. */
static char *put_str(char *p, char *end, const char *s) {
  while (*s && p < end) *p++ = *s++;
  return p;
}

static char *put_u64(char *p, char *end, uint64_t v) {
  char tmp[21];
  int n = 0;
  do { tmp[n++] = (char)('0' + v % 10); v /= 10; } while (v && n < 20);
  while (n && p < end) *p++ = tmp[--n];
  return p;
}

static uint64_t cycles_to_us(uint64_t cycles, uint64_t per_ms) {
  return per_ms ? cycles * 1000 / per_ms : 0;
}

static void kprof_dump(void) {
  uint64_t ms = timer_get_uptime_ms();
  uint64_t per_ms = ms > ms0 ? (kprof_rdtsc() - tsc0) / (ms - ms0) : 0;
  cycles_per_us = per_ms / 1000;
  for (uint32_t i = 0; i < KPROF_SLOTS; i++) {
    struct kprof_slot now = slots[i];
    d[i].calls = now.calls - last[i].calls;
    d[i].call_cycles = now.call_cycles - last[i].call_cycles;
    d[i].handoffs = now.handoffs - last[i].handoffs;
    d[i].wait_cycles = now.wait_cycles - last[i].wait_cycles;
    d[i].svc_cycles = now.svc_cycles - last[i].svc_cycles;
    last[i] = now;
  }
  char line[KLOG_MAX_MSG_LEN - 64];
  char *end = line + sizeof(line) - 1;
  uint64_t t[3];
  for (int i = 0; i < 3; i++) { t[i] = bsp_ticks[i] - bsp_last[i]; bsp_last[i] = bsp_ticks[i]; }
  uint64_t handoffs = 0, wait = 0;
  for (uint32_t i = 0; i < KPROF_SLOTS; i++) { handoffs += d[i].handoffs; wait += d[i].wait_cycles; }
  char *p = line;
  p = put_str(p, end, "bsp idle/user/kernel ticks ");
  p = put_u64(p, end, t[0]); p = put_str(p, end, "/");
  p = put_u64(p, end, t[1]); p = put_str(p, end, "/");
  p = put_u64(p, end, t[2]);
  p = put_str(p, end, " handoffs "); p = put_u64(p, end, handoffs);
  p = put_str(p, end, " wait_us "); p = put_u64(p, end, cycles_to_us(wait, per_ms));
  *p = 0;
  klog(LOG_INFO, "KPROF", line);
  /* Ticks occupés/idle par AP depuis le relevé précédent. */
  p = line;
  p = put_str(p, end, "ap busy/idle ticks");
  uint32_t mask = smp_sched_cpu_mask();
  for (uint32_t cpu = 1; cpu < SMP_MAX_CPUS && cpu < 32; cpu++) {
    if (!(mask & (1u << cpu))) continue;
    uint64_t busy = smp_cpu_stat(cpu, 0), idle = smp_cpu_stat(cpu, 2);
    p = put_str(p, end, " "); p = put_u64(p, end, cpu); p = put_str(p, end, ":");
    p = put_u64(p, end, busy - ap_last[cpu][0]); p = put_str(p, end, "/");
    p = put_u64(p, end, idle - ap_last[cpu][1]);
    ap_last[cpu][0] = busy; ap_last[cpu][1] = idle;
  }
  *p = 0;
  if (mask != 1) klog(LOG_INFO, "KPROF", line);
  /* Fautes de page par classe depuis le relevé précédent. */
  static const char *const fault_names[KPROF_PF_KINDS] = {
      "ap_anon", "ap_shm", "anon", "readaround", "file", "cache",
      "shm", "shm_priv", "cow", "race", "bad"};
  p = line;
  p = put_str(p, end, "pf");
  for (int k = 0; k < KPROF_PF_KINDS; k++) {
    uint64_t now = __atomic_load_n(&faults[k], __ATOMIC_RELAXED);
    p = put_str(p, end, " "); p = put_str(p, end, fault_names[k]);
    p = put_str(p, end, " "); p = put_u64(p, end, now - faults_last[k]);
    faults_last[k] = now;
  }
  *p = 0;
  klog(LOG_INFO, "KPROF", line);
  static const char *const event_names[KPROF_EVENTS] = {
      "resched", "switch", "busy_kernel", "no_preempt",
      "wait<50us", "<500us", "<2ms", ">=2ms"};
  p = line;
  p = put_str(p, end, "ev");
  for (int k = 0; k < KPROF_EVENTS; k++) {
    uint64_t now = __atomic_load_n(&events[k], __ATOMIC_RELAXED);
    p = put_str(p, end, " "); p = put_str(p, end, event_names[k]);
    p = put_str(p, end, " "); p = put_u64(p, end, now - events_last[k]);
    events_last[k] = now;
  }
  *p = 0;
  klog(LOG_INFO, "KPROF", line);
  /* Les douze plus coûteux (attente de transfert + temps d'appel). */
  for (int rank = 0; rank < 12; rank++) {
    int best = -1;
    uint64_t best_cost = 0;
    for (uint32_t i = 0; i < KPROF_SLOTS; i++) {
      uint64_t cost = d[i].wait_cycles + d[i].call_cycles +
                      (i >= KPROF_SYSCALLS ? d[i].svc_cycles : 0);
      if ((d[i].calls || d[i].handoffs) && cost >= best_cost) { best = (int)i; best_cost = cost; }
    }
    if (best < 0) break;
    struct kprof_slot *s = &d[best];
    p = line;
    p = put_str(p, end, best < KPROF_SYSCALLS ? "sys " : "exc ");
    p = put_u64(p, end, best < KPROF_SYSCALLS ? (uint64_t)best : (uint64_t)(best - KPROF_SYSCALLS));
    p = put_str(p, end, " calls "); p = put_u64(p, end, s->calls);
    p = put_str(p, end, " call_us "); p = put_u64(p, end, cycles_to_us(s->call_cycles, per_ms));
    p = put_str(p, end, " handoffs "); p = put_u64(p, end, s->handoffs);
    p = put_str(p, end, " wait_us "); p = put_u64(p, end, cycles_to_us(s->wait_cycles, per_ms));
    p = put_str(p, end, " svc_us "); p = put_u64(p, end, cycles_to_us(s->svc_cycles, per_ms));
    p = put_str(p, end, " avg_wait_us ");
    p = put_u64(p, end, s->handoffs ? cycles_to_us(s->wait_cycles, per_ms) / s->handoffs : 0);
    *p = 0;
    klog(LOG_INFO, "KPROF", line);
    s->calls = s->handoffs = 0;
    s->wait_cycles = s->call_cycles = s->svc_cycles = 0;
  }
  kprof_dump_rips(line, end);
}

/* Les seize tranches Ring 3 les plus échantillonnées, puis remise à zéro. */
static void kprof_dump_rips(char *line, char *end) {
  uint64_t total = 0;
  for (uint32_t i = 0; i < KPROF_RIP_SLOTS; i++) total += rips[i].count;
  char *p = line;
  p = put_str(p, end, "user samples "); p = put_u64(p, end, total);
  p = put_str(p, end, " dropped "); p = put_u64(p, end, rip_dropped);
  *p = 0;
  klog(LOG_INFO, "KPROF", line);
  for (int rank = 0; rank < 16; rank++) {
    int best = -1;
    uint64_t best_count = 0;
    for (uint32_t i = 0; i < KPROF_RIP_SLOTS; i++)
      if (rips[i].key && rips[i].count > best_count) { best = (int)i; best_count = rips[i].count; }
    if (best < 0) break;
    p = line;
    p = put_str(p, end, "rip "); p = put_hex(p, end, (rips[best].key - 1) << 8);
    p = put_str(p, end, " samples "); p = put_u64(p, end, best_count);
    *p = 0;
    klog(LOG_INFO, "KPROF", line);
    rips[best].count = 0;
  }
  for (uint32_t i = 0; i < KPROF_RIP_SLOTS; i++) {
    __atomic_store_n(&rips[i].count, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&rips[i].key, 0, __ATOMIC_RELAXED);
  }
  rip_dropped = 0;
}

/* Période du rapport : 5 s, 500 ms avec « kprof500 » ou 100 ms avec « kprof100 » (fenêtres
     courtes pour isoler un intervalle de chargement). */
static uint32_t report_ms = 5000;

static void kprof_thread(void *arg) {
  (void)arg;
  for (;;) {
    thread_sleep_ms(report_ms);
    kprof_dump();
  }
}

void kprof_init(void) {
  tsc0 = kprof_rdtsc();
  ms0 = timer_get_uptime_ms();
  enabled = smp_cmdline_has("kprof");
  if (!enabled) return;
  if (smp_cmdline_has("kprof500")) report_ms = 500;
  if (smp_cmdline_has("kprof100")) report_ms = 100;
  KLOG_INFO_DEC("KPROF", "kernel profiling enabled, report period ms", report_ms);
  thread_create("kprof", kprof_thread, NULL, THREAD_DEFAULT_STACK_SIZE,
                THREAD_PRIORITY_HIGH);
}
