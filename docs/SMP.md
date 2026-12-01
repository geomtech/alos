# SMP dans ALOS

État : **SMP asymétrique avec chemin rapide AP direct**. Les processeurs
secondaires (AP) exécutent en parallèle le **code Ring 3** ainsi que les
chemins rapides noyau **non bloquants et SMP-safe** (`SYS_GETPID`, `SYS_GETTID`,
`SYS_GET_MICROSECONDS`, `SYS_CLOCK_GETTIME`, `SYS_SCHED_CPU` en lecture,
`SYS_FUTEX_WAKE`, rejet rapide `SYS_FUTEX_WAIT`, `SYS_MMAP` anonyme privé,
`SYS_BRK`, lecture de FS et de l'adresse errno déjà allouée, et défauts de
page anonymes privés via `vm_try_ap_anon_fault`). `mprotect` peut aussi
s'exécuter sur un AP pour les plages anonymes privées sans PTE, par exemple
la préparation des piles pthread. Le BSP traite les changements de
protection qui touchent des PTE existantes.
Les autres appels système (bloquants, I/O, TLB shootdown, `fork`/`execve`)
et exceptions restent transférés au BSP.

Les accesseurs per-CPU (`smp_this_cpu()`, `thread_current()`, `preempt_count`)
et les verrous SMP (`g_pmm_lock`, `heap_lock`, `g_futex_lock`, `process->vm_lock`,
CAS lock-free dans `get_or_create_table()`, compteurs atomiques de pages
résidentes et de descripteurs) protègent les structures partagées.

L'IOAPIC et le timer LAPIC 1000 Hz du BSP (`src/arch/x86_64/apic.c`) remplacent
le PIC 8259 et le PIT dès que la table ACPI MADT est présente (repli PIC
conservé sinon), supprimant les décrochages d'IRQ PIC sous WHPX. Le BSP et
les AP acceptent `syscall` et `int 0x80`.

Le mode de phase 1 (AP parqués, rien ne s'exécute dessus) reste disponible
avec la ligne de commande noyau `nosmp` (`cmdline: nosmp` dans
`limine.conf`).

Code : `src/arch/x86_64/smp.c`, `smp.h`, `smp_entry.s`, crochets dans
`src/kernel/thread.c` (ordonnanceur), `src/arch/x86_64/interrupts.s`
(`irq0`, `syscall_handler_asm`), `src/mm/vmm.c` (TLB shootdown),
`src/kernel/syscall.c` (`SYS_SCHED_CPU`).

## Démarrage des AP

- **Découverte** par la requête MP de Limine (`LIMINE_MP_REQUEST`, sans
  x2APIC forcé), jusqu'à `SMP_MAX_CPUS` = 16 CPU (sélecteurs TSS `0x28 + 16n`
  dans la GDT partagée). Pas de repli ACPI MADT.
- **Par AP** : pile de démarrage/idle de 16 KiB, pile d'ordonnancement de
  8 KiB, trois piles IST (#DF, NMI, #MC), TSS propre, bloc par CPU
  (`struct smp_cpu`) pointé par `GS_BASE`/`KERNEL_GS_BASE`.
- **Configuration recopiée du BSP** : CR3 noyau, EFER (NXE), CR0, CR4, PAT,
  DR7 et `xstate_init_ap()` (même XCR0 ou FXSAVE). `EFER.SCE` reste actif.
  `SYSCALL` rejoint `smp_ap_syscall_entry` et l'AP reprend via `iretq`.
- **LAPIC** : activé (SVR, vecteur parasite 0xFF), timer LAPIC périodique à
  1 ms (vecteur 0xF0) calibré contre le PIT sur 20 ms. Les AP suspendent ce
  timer pendant l'inactivité et le relancent à la reprise. Le BSP utilise
  l'IOAPIC et le timer LAPIC si la MADT est exploitable. En repli PIC/PIT
  via LINT0 en ExtINT, le timer de l'AP 1 reste actif pour le chien de garde.
- **IDT des AP** dédiée (`smp_ap_vector_table`). Toutes ses portes sont des *interrupt
  gates* (y compris #BP, auparavant *trap gate*) : `smp_ap_common` bascule
  sur la pile d'ordonnancement par CPU avec IF=0, sans réentrance possible du
  timer AP. `ap_idt_init` vérifie le type de chaque porte ; en cas d'écart,
  les AP restent parqués. (Un `int3` en Ring 3 produit #GP, la porte #BP
  étant DPL 0 ; le test le vérifie quand même sur les AP.)
- **Poignée de main de démarrage** : lorsque le SMP est prêt, l'AP charge
  son IDT et prépare son timer avant de publier `ONLINE` par CAS
  `STARTING -> ONLINE` et de devenir ordonnançable. À l'expiration du délai
  (1 s), le BSP tente le CAS `STARTING -> FAILED`. Un seul gagne : un AP
  abandonné qui arrive plus tard voit son CAS échouer, arrête son timer et
  reste parqué (CR3 noyau, IDT de parking), hors des comptes, de
  `ap_last_index`, des shootdowns et de l'ordonnancement ; un AP dont la
  publication gagne la course est compté. Si le SMP n'est pas prêt, les AP
  démarrés restent parqués et aucun thread utilisateur n'y est ordonnancé.

Les vecteurs 0xF0, 0xF1, 0xF2 et 0xFF servent au timer AP, au
réordonnancement, aux invalidations TLB et aux interruptions parasites.
Les IRQ des périphériques restent livrées au BSP.

## Modèle d'exécution

- Un nouveau thread utilisateur devient **éligible** pour un AP
  (`smp_user_ready`) dès que sa trame Ring 3, son TLS et son rattachement au
  processus sont prêts. Après une préemption sur le BSP,
  `scheduler_finish_switch` publie la trame Ring 3 une fois la pile quittée.
  Une reprise au milieu d'un appel noyau via `switch_task` reste réservée au BSP.
- `execve` prépare l'image et le TLS hors de la liste des processus et des
  files du scheduler. Le BSP installe l'image dans le thread appelant.
  La page qui contient le point d'entrée ELF est chargée pendant la
  préparation si elle était différée.
- Les files FIFO sont communes aux CPU, une par priorité. Ajouter un thread
  en fin de file est en temps constant. Un changement de priorité déplace
  le thread entre les deux files sous `g_scheduler_lock`.
- Un AP prend un thread éligible compatible avec son affinité
  (`scheduler_ap_pick`, sous `g_scheduler_lock`, IF=0), publie son CR3
  (`cur_cr3`), restaure xstate et FS base, et fait `iretq` vers le Ring 3.
  À expiration de la tranche, l'AP réserve son successeur s'il trouve un
  candidat compatible de priorité suffisante. Le BSP et les AP conservent
  leur CR3 lors d'une commutation dans le même espace d'adressage.
- Avant de s'endormir, un AP se déclare disponible et revérifie la file.
  La publication d'un thread éligible réserve atomiquement un AP compatible
  et lui envoie une IPI 0xF1. Une invalidation TLB seule acquitte sa requête
  sans parcourir les files. Le temps idle est calculé depuis l'horloge
  monotone et inclut les périodes où le timer est arrêté.
- **Transfert**. Si l'entrée ne peut pas être traitée localement, l'AP
  sauve xstate/FS base (et CR2 pour #PF), construit sous la trame Ring 3 une
  trame noyau vers `smp_bsp_reentry`, recharge le CR3 noyau, remet le thread
  dans la file (non éligible) et envoie une IPI 0xF1 au BSP. Le BSP exécute
  l'appel (`smp_bsp_dispatch`) sur la pile noyau du thread, puis le recède à
  un AP libre si l'affinité le permet.
- Un thread dont l'affinité exclut le CPU 0 est recédé à un AP au retour de
  tout appel système natif du BSP (`smp_bsp_syscall_exit`).
- Un thread ne s'exécute que sur un CPU à la fois : il est retiré de la file
  avant d'être exécuté, et ne redevient éligible qu'après avoir quitté la pile.
- `thread_kill` envoie une IPI de reschedule au CPU qui exécute la cible.

Les chemins rapides listés en tête s'exécutent sur le CPU appelant.
Les transferts vers le BSP impliquent une sauvegarde de contexte et une IPI.

## TLB shootdown

`vmm_tlb_shootdown(dir, va, len)` invalide localement et, via
`smp_tlb_shootdown_remote`, envoie une IPI 0xF2 aux AP dont `cur_cr3` est
celui de `dir` (tous si `dir` est NULL ou l'adresse noyau) et attend leur
acquittement (compteurs `flush_req`/`flush_ack`). L'attente est
**fail-closed** : elle ne se termine que sur un acquittement réel ou si l'AP
est parqué en `FAILED` avec le CR3 noyau publié ; l'IPI est réémise toutes
les 2^20 itérations (compteur `SYS_SCHED_CPU` op 8). Sans acquittement après
2·10^9 itérations, `smp_panic` arrête le noyau (`KERNEL HALT (SMP safety)`,
IPI aux AP, `cli; hlt`) avant toute réutilisation des cadres. Les AP
invalident les plages utilisateur courtes avec `invlpg` et vident tout le
TLB pour les grandes plages et les changements de mappings noyau.
Appelée depuis `vmm_unmap_page`,
`vmm_set_user_accessible`, le remplacement d'une PTE présente,
`vmm_update_range` (mprotect, COW, propreté) et `vm_sync_file`.

- Ne s'exécute que sur le BSP et **jamais sous `g_scheduler_lock`** (les AP
  le prennent IF=0 : interblocage).
- Les cadres et tables de pages retirés ne sont libérés qu'**après**
  l'acquittement (libérations différées dans `vmm.c`).
- Les bits A/D posés par le matériel d'un AP sont préservés par des RMW
  atomiques : `fetch_or`/`fetch_and` pour le clone COW et l'effacement du
  bit dirty, boucle CAS dans `vmm_update_range` (mprotect, protection COW :
  seuls PRESENT/RW/NX/COW_RW sont remplacés, A/D concurrents conservés) et
  dans `cow_break` (un changement autre que A/D relance la rupture).
- Les AP peuvent installer les PTE absentes des pages anonymes privées.
  `vmm_free_directory` attend qu'aucun AP n'ait le répertoire chargé, puis
  arrête le noyau (`smp_panic`) au lieu de libérer les tables en cas de délai.
- `vmm_map_page_in_dir` installe la PTE par CAS. Audit des appelants : aucun
  ne remplace une page présente dont l'écriture différée compte (fautes mmap,
  ELF, pile, SHM et brk exigent une PTE absente ; seuls les remappages du
  framebuffer/GPU réinstallent le même frame). Pour un même frame, A/D posés
  concurremment par un AP sont conservés ; remplacer une page présente
  `PAGE_OWNED`/`PAGE_COW` par un autre frame est refusé (erreur journalisée),
  car le frame serait perdu. Aucun test natif ne peut discriminer ce cas
  (aucun chemin utilisateur ne le déclenche).

## COW et fork

Rupture COW, fork/clone, mprotect et munmap ne s'exécutent que sur le BSP,
donc sérialisés comme en UP. Un thread frère sur un AP peut encore écrire
via une entrée TLB périmée jusqu'à l'acquittement du shootdown déclenché par
la protection en lecture seule du fork ; ces écritures sont traitées comme
concurrentes du fork (visibles de l'enfant). Après l'acquittement, toute
écriture fait un défaut transféré au BSP, où `cow_break` donne une copie
privée au parent. `smp-test` le vérifie (voir ci-dessous). Le thread enfant
n'est placé dans le scheduler qu'à la fin de `process_fork`, une fois le
processus lié ; la copie du TID dans le TCB cloné (`vmm_copy_to_dir`, qui peut
rompre une page COW) est vérifiée : en cas d'échec, le TLS, l'enregistrement
de complétion, l'xstate et le thread sont libérés et `fork` renvoie -1.
Si le retrait du mapping TLS temporaire échoue, l'erreur est journalisée et
le fork est également annulé avant publication de l'enfant.
Une injection isolée de cet échec, répétée 220 fois, a vérifié le retour en
erreur et aucune fuite de pages sur les 200 dernières tentatives ; le noyau
de test a ensuite été reconstruit sans injection.

## Interface utilisateur

`SYS_SCHED_CPU` (340) : nombre de CPU ordonnancés, détectés, CPU d'entrée de
l'appel courant, affinité (set/get), statistiques par AP (ticks occupés,
transferts, ticks idle). La libc fournit `sysconf(_SC_NPROCESSORS_ONLN)`
(CPU exécutant des threads), `sysconf(_SC_NPROCESSORS_CONF)` (CPU détectés),
`sched_getcpu`, `sched_setaffinity`/`sched_getaffinity` (pid 0 seulement) et
les macros `CPU_*`. Ces macros appellent des fonctions *inline* typées :
l'indice et l'ensemble sont évalués une seule fois ; un indice négatif ou
`>= CPU_SETSIZE` est ignoré (`CPU_ISSET` renvoie 0). Avec `nosmp` ou un seul CPU, ONLN vaut 1.
Une erreur de l'appel noyau est propagée par `sysconf` et `sched_getcpu` avec
`errno`, au lieu d'annoncer silencieusement un CPU ; un compteur nul est
rejeté avec `EIO`. Ces cas ont été vérifiés par injection isolée.

## Validation observée

Les résultats ci-dessous sont antérieurs aux changements de démarrage direct
des threads, de tranche AP, de réveil sans timer, de `mprotect` et
d'invalidation par plage.

Test natif `src/userland/smp-test.c` (dans les suites par défaut et
`-Runtime`) : affinité vers chaque AP, ping-pong mémoire partagée sans appel
système entre deux CPU (200 000 allers-retours, impossible en UP sans une
préemption par aller-retour), compteurs atomiques et mutex, producteurs/
consommateurs (futex via condvar), mesure 1 contre 4 threads de calcul et
ticks occupés des AP. Les CPU sont énumérés depuis le masque d'affinité (un AP
abandonné peut manquer). Scénarios mémoire (au moins un AP) :

- **macros CPU_\*** : indices négatifs/hors plage sans écriture hors de
  l'ensemble (gardes), évaluation unique des arguments ;
- **fork COW concurrent** : deux threads épinglés sur des AP réécrivent et
  relisent en continu 16 pages pendant 60 `fork` du thread principal (BSP) ;
  chaque enfant vérifie que son instantané est cohérent et immuable (aucune
  écriture d'AP ne lui parvient), puis écrit ses propres valeurs ; le parent
  vérifie qu'aucune écriture n'est perdue ni étrangère et que `physical_free`
  revient à sa valeur (pas de fuite) ;
- **invalidation de page partagée** : dans un enfant, un thread sur un AP
  écrit une page `MAP_SHARED` pendant que le thread principal la remplace
  (`MAP_FIXED` privé) ; le parent vérifie qu'aucune écriture n'atteint plus
  la page partagée, alors que l'AP continue d'écrire (10 tours) ;
- **int3 sur AP** : 32 enfants épinglés exécutent `int3` et doivent être tués
  sans perturber le système ;
- **SYS_PS_INFO** : un thread épinglé et actif sur chaque AP doit figurer
  RUNNING dans au moins la moitié de 20 échantillons (le parcours suit le
  masque des CPU ordonnancés, les index peuvent être clairsemés) ;
- **mprotect/msync** répétés (RW→RW) sur un fichier `MAP_SHARED` pendant
  qu'un AP l'écrit. Ce test n'observe pas une perte du bit D (`pread` lit le
  même cache de pages) : il vérifie seulement l'absence d'erreur et la
  cohérence ; la course A/D corrigée n'est pas reproduite par un test.

Injections contrôlées (copie de travail seulement, retirées ensuite) :

- shootdown distant désactivé : `cow-fork` échoue (enfants `status=3`,
  écritures parent perdues `lost=1280/6995`) et `shared-invalidation` voit
  `stale=10/10` — les tests détectent donc un TLB périmé ;
- AP 1 retenu jusqu'à son abandon et AP 2 retardé de 900 ms (-Smp 4) :
  `AP did not respond, abandoned, cpu index: 1`, AP 2 et 3 en ligne,
  `CPUs online: 3` et `smp-test` PASS sur les CPU 0, 2 et 3 ;
- AP 1 retardé après la préparation IDT/timer et jusqu'à son abandon :
  `online=3 configured=4` et suite PASS ; avec l'ancienne publication avant
  préparation, cet AP retardé était incorrectement compté (`online=4`) ;
- AP 1 abandonné (-Smp 4, CPU 0, 2, 3) : `SYS_PS_INFO` liste le thread épinglé
  sur l'AP 3 comme RUNNING (20/20 échantillons) ; avec l'ancien parcours
  `1..smp_cpu_count()-1`, il manquait (0/20) — `ps_info` le détecte ;
- échec forcé d'une copie du TID sur deux au fork : 200 fork réussis et 200
  annulés dans la boucle de fuite de `cow-test`, `leaked-pages=0`, aucun arrêt
  noyau.

QEMU TCG (`test-vm.ps1`, version finale), mesures `smp-test` :

| Configuration | Résultat | Ping-pong | Accélération 4 threads |
| --- | --- | --- | --- |
| défaut, qemu64, -Smp 1 / 2 / 4 | PASS | — / 37 ms / 116 ms | ×1,08 / ×1,98 / ×3,15 |
| -Runtime -Fleet, qemu64, -Smp 1 / 2 / 4 | PASS | — / 45 ms / 32 ms | ×1,10 / ×1,96 / ×3,23 |
| -Runtime -Fleet, max, -Smp 1 / 2 / 4 | PASS | — / 41 ms / 39 ms | ×1,09 / ×1,96 / ×3,15 |

« Accélération » = 4 × durée(1 thread) / durée(4 threads) pour un travail
identique par thread (1,0 = aucun parallélisme). Les suites runtime
incluent la vérification de persistance msync/fsync. Aucun
`[ERROR] [SMP]`/`[VMM]` ni délai d'acquittement de shootdown dans ces
journaux.

Après les correctifs de sûreté (fail-closed, CAS A/D, portes d'interruption,
poignée de main, tests ci-dessus), QEMU TCG : suites par défaut et
`-Runtime -Fleet` PASS en qemu64 et max, -Smp 1, 2 et 4 (12 exécutions ;
persistance msync/fsync comprise). En -Smp 2/4 : `cow-fork` 60/60 fork
concurrents, `lost=0/0 foreign=0 phys-delta=0` ; `shared-invalidation`
`stale=0 idle=0` ; `int3` 32/32 enfants tués ; aucune réémission d'IPI de
shootdown ; accélération ×1,83–×1,93 (-Smp 2) et ×3,12–×3,36 (-Smp 4).
Aucun `KERNEL HALT` ni `[ERROR] [SMP]`/`[VMM]` ; seul le chien de garde PIC
s'est réarmé 1 à 2 fois par suite sous TCG. `nosmp` avec 4 CPU détectés
(`-Runtime -Fleet -Cpu max -Smp 4`) : PASS, `online=1 configured=4`, scénarios
AP sautés. WHPX n'avait pas été rejoué à cette étape.

Après intégration des correctifs PS/2 et des chemins d'erreur CPU, les suites
`-Runtime -Fleet` passent de nouveau en TCG pour `qemu64` et `max` avec 1, 2
et 4 CPU, ainsi qu'en WHPX avec `qemu64` et 4 CPU ; les sept contrôles de
persistance msync/fsync passent également. La suite par défaut passe en TCG
avec 16 CPU : `online=16 configured=16`, les 15 AP sont exercés, les 60
forks concurrents et les 10 invalidations partagées ne rapportent aucune
écriture perdue ou périmée. Les chronométrages PIT sous WHPX restent peu
fiables et ne constituent pas une mesure de gain de performance.
Le test du bureau et des entrées PS/2 passe également avec 4 CPU en TCG et
WHPX, y compris les clics et le clavier.

WHPX (`-Accel whpx -Cpu max`) : suite par défaut PASS en -Smp 1 et -Smp 4
(ping-pong et exécution sur les trois AP), et avec `nosmp` en -Smp 4 ;
`-Runtime -Fleet -Smp 4` PASS (persistance msync/fsync comprise, ×3,14).
Sous WHPX avec plusieurs vCPU, QEMU perd parfois l'injection d'une IRQ du
PIC vers le BSP : `info pic` montrait IRR=0x05 (PIT) avec IMR=0 et ISR=0,
ISR/IRR du LAPIC vides et IF=1, et l'horloge du BSP figée (blocage de
`simd-context-test`). Un chien de garde sur l'AP 1 (50 ticks LAPIC sans
tick PIT du BSP) envoie une IPI au BSP, qui masque puis rétablit les masques
du PIC (`[SMP] BSP IRQ delivery stalled, PIC re-armed`, des centaines de
fois par suite sous WHPX ; parfois une fois sous TCG lors d'une longue section
sans tick, sans effet nuisible). Les horloges restent approximatives sous WHPX
(ticks PIT perdus) : les durées y sont peu significatives.

Une première version ignorait l'affinité au retour des appels système natifs
du BSP (un thread épinglé sur un AP continuait sur le BSP) ; corrigé par
`smp_bsp_syscall_exit`, mis en évidence sous WHPX.
`pthread-test` attend désormais (au plus 2 s) la récupération des threads
détachés : leur compteur précède la sortie noyau, et sous WHPX -Smp 2 le
délai fixe de 20 ms avait échoué une fois (pile de 4 Mio pas encore libérée).

## Profilage (`kprof`)

`src/kernel/kprof.c` compte en permanence, par appel système et par
exception : exécutions dans `syscall_dispatcher` et cycles passés (blocage
compris), transferts AP -> BSP et cycles d'attente entre `ap_handoff` et
`smp_bsp_dispatch`. Les ticks du BSP sont classés idle / Ring 3 / noyau,
comme les colonnes de `/proc/stat`. Avec `cmdline: kprof` dans
`limine.conf`, un thread noyau journalise toutes les 5 s (`[KPROF]`) le
bilan de la période et les douze entrées les plus coûteuses
(`sys <numéro ALOS>` ou `exc <vecteur>`). Sans l'option, le coût se limite à
deux `rdtsc` et quelques additions atomiques par entrée.

La période du rapport est de 5 s ; les mots `kprof500` et `kprof100` de la
cmdline la ramènent à 500 ms ou 100 ms. À 100 ms le journal série (WHPX)
occupe la majeure partie du BSP et fausse la mesure : préférer 500 ms.

Le même rapport échantillonne le RIP Ring 3 à chaque tick (BSP en Ring 3 et
timer des AP), par paquets de 256 octets, comme un `perf top` minimal : les
seize lignes `rip 0x…` les plus fréquentes se résolvent avec
`addr2line -f -e <binaire>`. C'est ce qui a montré que l'ancien `malloc`
de la libc (liste first-fit, fusion à chaque `free`, `futex_wake` à chaque
déverrouillage) occupait environ 70 % du CPU utilisateur de content_shell.

Deux lignes complètent le rapport : `pf` classe les fautes de page servies
(`ap_anon`, `ap_shm`, `anon`, `readaround`, `file`, `cache`, `shm`, `cow`...),
comme les compteurs de `/proc/vmstat` ; `ev` compte les IPI de reschedule du
BSP (suivies d'un changement de thread ou ignorées) et classe l'attente des
transferts (< 50 µs, < 500 µs, < 2 ms, au-delà). Le premier relevé de `ev`
n'a pas encore d'histogramme (fréquence TSC mesurée au premier rapport).

Outils de mesure en espace utilisateur : `wake-bench` (aller-retour condvar
et pipe+poll entre deux threads, durée réelle de `nanosleep(1 ms)`) et
`tcp-rx-bench <ip> <port> [octets]` (débit de réception TCP vers un serveur
hôte qui renvoie le nombre d'octets demandé ; 10.0.2.2 sous QEMU user-net).

## Chemins rendus aux AP (novembre 2026)

- **Futex parqués sur l'AP** (`futex_park_ap`) : `FUTEX_WAIT` ne passe plus
  par le BSP. L'AP relit la valeur sous `g_futex_lock`, publie le contexte
  Ring 3 du thread puis le met dans la file du slot. `FUTEX_WAKE` (AP ou BSP)
  remet la trame dans la file globale via `scheduler_wake_user_frame` et
  réveille un AP inactif ; le BSP n'est sollicité que si un attendeur dort
  sur une pile noyau. Les délais expirent dans `scheduler_tick`.
- **Le BSP sert d'abord le travail qui lui est réservé** : à priorité égale,
  un thread sans `smp_user_ready` passe avant une trame exécutable par un AP,
  et une trame est laissée aux AP tant qu'un AP est inactif (réveil IPI).
- **Migration après blocage** (`smp_bsp_syscall_exit`) : un thread qui a
  dormi dans un appel servi par le BSP repart sur un AP inactif, comme
  `select_idle_sibling` sous Linux.
- **ATA sur IRQ 14** : le DMA dort sur une waitqueue (2 s au plus) au lieu
  d'attendre en boucle avec les IRQ masquées ; repli sur le polling si l'IRQ
  n'arrive jamais.
- **Héritage de priorité** : `scheduler_change_priority` retire et réinsère
  le thread ; modifier `priority` d'un thread chaîné corrompait la file.

- **`getentropy`** (`entropy_try_ap`) : CRNG ChaCha20 par CPU, clé de base
  semée par virtio-rng et renouvelée toutes les 300 s, clé du CPU effacée
  après chaque appel (« fast key erasure » de `random.c`).
- **Fautes de page** (`vm_try_ap_anon_fault`) : anonymes privées et vues
  `MAP_SHARED` d'objets shm (les pages existent déjà, seule la PTE manque).
  L'AP attend brièvement `vm_lock` (4096 `pause`) avant de transférer.
- **`poll` non bloquant** (`native_poll_try_ap`) : une entrée prête ou un
  délai nul est servi sur l'AP pour les tubes, sockets Unix, IPC, fichiers
  et console en écriture, sous le verrou des tables de descripteurs. TCP,
  UDP (net_lock est un mutex), epoll et toute vraie attente vont au BSP.
- **Attente active avant HLT** (haltpoll) : un CPU inactif tourne 200 µs,
  interruptions permises, avant `hlt`, comme `cpuidle-haltpoll` sous Linux
  (`guest_halt_poll_ns`). Dans une VM, réveiller un vCPU arrêté coûte une
  sortie vers l'hyperviseur. Sous WHPX, un aller-retour pipe+poll entre deux
  threads passe de 240 à 90 µs (`wake-bench`).

Mesures WHPX (PC d'Alexy, 4 vCPU, jw.org, navigation -> premier affichage) :
187,6 s avant, 129,3 s après (-31 %) ; `onload` 435,5 s -> 395,4 s. Le BSP
passe de 85 % en Ring 3 à 94 % inactif, AP1/AP2 de 16 %/1,7 % à 41 %/33 %.
Les transferts restants sont dominés par `get_event`, les fautes `#PF` sur
fichier, `native_poll`, `ipc_accept`/`ipc_recv`.

## Limites connues

- Les E/S, les fautes sur fichiers et les appels bloquants (sauf
  `FUTEX_WAIT`) restent sur le BSP, qui reçoit également les IRQ des
  périphériques.
- Le BSP attend activement les acquittements TLB. PCID reste à implémenter.
- 16 CPU au maximum ; CPU supposés homogènes (CPUID/XSAVE, MTRR laissés par
  le firmware).
- Une exception noyau sur un AP le met en état `FAILED` (parqué, CR3
  noyau) sans journal automatique.
- Un AP qui n'acquitte jamais un shootdown provoque un arrêt noyau
  volontaire (pas de récupération).

## Phases suivantes

1. **Noyau réentrant** : `swapgs` conditionnel sur toutes les entrées Ring 3,
   `current`/TSS/`kernel_rsp` par CPU, puis un *big kernel lock* pour
   exécuter les appels système sur l'AP d'origine.
2. **Audit de verrouillage** des sections qui supposent l'UP (`cli` comme
   exclusion, coopération Ring 0) : `uaccess` (fault-in), `vm.c`/`vmm.c`
   (verrou d'espace mémoire pour COW/fork/mprotect), futex, waitqueues,
   IPC/SHM, VFS/Ext2/ATA, pile réseau, PMM/kheap, `klog`.
3. **Répartition des IRQ** de périphériques via l'IOAPIC.
4. **PCID** et files d'exécution par CPU.
