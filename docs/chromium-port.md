# Port Chromium : etat reel

> Le navigateur minimal natif `alosweb` a ete retire. Le lanceur du desktop
> installe Chromium `content_shell` dans `/bin`.

V8 avec JIT et un `content_shell` experimental avec Blink s'executent sous
ALOS. Le profil monoprocessus a rendu logiciel a affiche Google sous QEMU ;
il reste incomplet et ne constitue pas un port Chromium acheve.

## Architecture inspectee

| Surface | Implementation actuelle |
| --- | --- |
| Processus | ELF64 statiques, espaces de pages distincts, `fork` (copy-on-write, thread appelant seul), `execve`, `waitpid`. Waitpid renvoie encore le statut ALOS brut. |
| VM | Pages physiques PMM, tables x86-64, heap `brk`, mappings framebuffer et objets SHM. Le nouveau gestionnaire de regions ajoute mmap sparse et les protections. |
| Threads | Preemption Ring 3 effective, FIFO, etat x87/SSE/AVX et FS sauvegarde par thread. Futex prive et pthread de base sont implementes/testes ; AP executent le code Ring 3 des threads (SMP maitre/esclave : tout le noyau, appels systeme compris, reste sur le BSP ; voir `docs/SMP.md`), pas de futex interprocessus. |
| Fichiers | VFS/Ext4 (journal JBD2, extents, metadata_csum ; voir `docs/ext4.md`), suivi des liens symboliques, liens physiques, rename atomique, offsets partages fork/dup, CLOEXEC, lseek/pread/pwrite/ftruncate, fcntl partiel, repertoires et stat. Stdio non bufferise : fopen/fdopen r/w/a/+ et fseek/ftell reels. Offsets VFS 64 bits (fichiers creux au-dela de 4 Gio) ; verrous consultatifs fcntl F_GETLK/F_SETLK/F_SETLKW et flock sur fichiers reguliers ; positionnement relatif avec pushback wide limite. |
| IPC | Canaux natifs nommes, attente bloquante, transfert d'objets SHM ; socketpair AF_UNIX stream anonyme et SCM_RIGHTS sont disponibles. Ce protocole n'est pas Mojo complet : sockets Unix nommees et identifiants du pair restent absents. |
| GUI | `/bin/gui` est le desktop userland. libgui cree des fenetres, presente des surfaces SHM et recoit des evenements via l'IPC natif. Un backend Ozone ALOS experimental l'utilise sans X11/Wayland. |
| Reseau | Pile Ethernet/IPv4/TCP/DNS/DHCP et outils natifs. socket/bind/listen/accept/connect/send/recv, poll, un sous-ensemble epoll, AF_UNIX socketpair/SCM_RIGHTS et getaddrinfo IPv4/DNS sont disponibles, ainsi que des sockets UDP AF_INET SOCK_DGRAM natifs (unicast, sans broadcast/multicast) ; setsockopt, IPv6 et les sockets Unix nommes restent incomplets. |
| Temps/signaux | Horloges monotonic/realtime 64 bits, nanosleep bloquant, echeances de wait queues. Abort/assert terminent tout le processus, y compris les threads CPU-bound ; handlers POSIX de signaux non implementes. |
| Entropie/devices | getentropy via legacy VirtIO RNG host-backed, avec prerequis de confiance du deploiement et echec ferme sans device. Pas de getrandom ni de devfs `/dev/urandom` ; aucun test de sante cryptographique/profil production etabli. |
| C++ | Clang Chromium 21 (`bd809ffb`), TLS ELF statique Variant II, init/fini arrays et destructeurs globaux/TLS executes. Archives libc++/libc++abi cibles compilees avec localisation, wide chars et filesystem ; complex-cpp-test valide streams, `std::atomic_ref`, fstream et filesystem sous QEMU `qemu64`/`max`. |

## Support ajoute

`src/mm/vm.c` gere des regions triees propres a chaque processus, avec
splitting/coalescing, references aux fichiers/objets SHM, et allocation physique
a la faute de page. Les fonctions libc ne sont pas des wrappers malloc.

- `mmap`, `munmap`, `mprotect`, `madvise(MADV_DONTNEED)`.
- `MAP_PRIVATE`, `MAP_SHARED`, `MAP_ANONYMOUS`, `MAP_FIXED`,
  `MAP_FIXED_NOREPLACE`, `MAP_NORESERVE`.
- Reservations anonymes privees sans allocation proportionnelle a leur taille,
  zero-fill au premier acces et liberation sparse des pages/tables.
- `PROT_NONE` conserve les donnees residentes mais interdit l'acces ;
  RW/RX sont implementes par RW/NX des PTE. RWX est refuse avec `EACCES`.
- Mappings prives de fichiers, offsets alignes de 64 bits valides dans les
  limites du VFS 32 bits, zero-fill de la fin de derniere page, et terminaison
  SIGBUS au-dela de la derniere page du fichier.
- Mappings d'objets SHM existants, aliases avec offset et references conserves
  apres close. Les pages partagees restent les memes apres fork, meme si le
  parent ne les a jamais touchees.
- Fork partage en copy-on-write les pages privees (y compris PROT_NONE
  residentes) et clone les reservations non residentes ; seul le thread
  appelant d'un processus multithreade est duplique. Exec/exit liberent les backings.
- Fault-in dans les copies kernel/user ; read/write refusent les buffers
  invalides au lieu de faire planter le noyau.
- Retour syscall 64 bits signe, six arguments, code executable mmap au-dela
  de 4 GiB pouvant effectuer un syscall.
- `errno` propre a chaque thread natif, via une cellule user privee exposee
  par `SYS_ERRNO_LOCATION`. Ce mecanisme ne remplace pas TLS ELF.
- `sysconf(_SC_PAGESIZE)` et `vminfo` pour verifier les reservations et les
  pages physiques/residentes, sans confondre PMM et heap kernel.

## Limites explicites

L'arena mmap est `[4 GiB, 64 TiB)`, distincte du heap, des surfaces existantes
et de la stack. Les hints hors arena sont consultatifs ; un MAP_FIXED hors
arena ou sur un mapping externe est refuse. Mprotect ne couvre pas encore
les segments ELF et le heap brk.

MAP_SHARED de fichiers Ext2 ordinaires utilise un page cache partage par
inode (`src/fs/page_cache.c`, cle mount+inode, refcompte par les zones VM) :
tous les mappings partages du meme fichier, dans tous les processus, voient
les memes pages physiques, chargees a la demande via vfs_read. La fin de la
derniere page est remplie de zeros ; une nouvelle faute sur une page
entierement au-dela de l'EOF termine le processus (statut 135, equivalent
SIGBUS). PROT_WRITE (y compris via mprotect) exige un fd O_RDWR, sinon
EACCES ; O_WRONLY donne EACCES. Les bits D materiels sont recoltes par
processus a msync, munmap, MADV_DONTNEED, exit/exec ; les pages sales sont
reecrites par le chemin VFS a msync (MS_SYNC ajoute le flush du peripherique),
au dernier munmap et a la sortie, sans jamais etendre le fichier. Sans reverse
map, msync parcourt tous les processus et recolte (puis efface) les bits D de
chaque region mappant la plage du meme cache : un msync dans B ecrit aussi les
pages modifiees par un processus A encore vivant. Cette remise a zero hors de
l'espace actif utilise un effacement atomique du bit D puis
vmm_tlb_shootdown (IPI vers les AP qui executent cet espace, sans PCID). Une lecture VFS courte au chargement d'une page est
une erreur de backing (statut 135), comme pour les mappings prives.
fsync suit le meme chemin : il recolte les bits D de tous les mappers du
fichier puis reecrit les pages sales avant le flush du peripherique (sans
tenir file_io_lock pendant la recolte). Une faute MAP_PRIVATE copie la page
du cache partage si elle est residente (donnees mmap les plus recentes, meme
non synchronisees), sinon lit le fichier ; la copie est faite une fois a la
faute et reste ensuite privee (les ecritures partagees ulterieures ne sont
plus vues, contrairement a Linux avant COW).
Coherence read/write : write()/pwrite copient dans les pages cachees
residentes ; read()/pread superposent les pages residentes (donc les ecritures
mmap non synchronisees). ftruncate/O_TRUNC remettent a zero les octets caches
au-dela de la nouvelle taille ; une page deja mappee apres troncature reste
lisible en zeros au lieu de lever SIGBUS. Limites : 64 MiB d'etendue par
objet, 16384 pages cachees au total, aucune eviction tant que l'objet est
reference ; l'objet est libere apres le dernier mapping. Verrouillage UP
seulement (preempt_disable). Les objets SHM et les mappings anonymes partages
restent eager, limites a 16 MiB par objet. MADV_DONTNEED est accepte sur un
mapping fichier partage (PTE retirees, pages conservees dans le cache) mais
reste refuse sur SHM/anonyme partage, sans faux succes.
Pas de swap. Fork copy-on-write : les frames prives detenus (ELF, brk, pile,
mmap prives, y compris fichiers MAP_PRIVATE deja copies) recoivent un compteur
de partage PMM atomique (table 16 bits par PFN, copie de repli si saturee) et
des PTE en lecture seule portant PAGE_COW/PAGE_COW_RW ; SHM, anonymes
partages, MAP_SHARED fichier et framebuffer restent partages inscriptibles.
Une faute d'ecriture (Ring 3, uaccess copy_to_user ou ecriture noyau dans un
autre espace comme le tid de l'enfant) reutilise le frame si derniere
reference, sinon copie ; une page non inscriptible (mprotect PROT_READ) ne le
devient jamais, mprotect sur une page COW ne fait que changer PAGE_COW_RW.
OOM a la copie : statut 139 en Ring 3, EFAULT cote uaccess, halt pour une
faute noyau directe. L'invalidation TLB passe par mm_tlb_shootdown()
(IPI 0xF2 vers les AP dont le CR3 publie correspond, avec acquittement ; le clone rend le parent
lecture seule puis invalide en fin de parcours). cow-test (suite par
defaut et runtime) verifie isolation data/bss/pile/heap/anon/fichier prive,
protections RO/PROT_NONE, regions partagees, read() dans un buffer COW,
munmap/madvise/mincore, exec, fork multithreade et 200 fork/exit sans fuite
PMM (0 page). Mesure QEMU qemu64, fork d'un processus a 32 MiB de heap
touche : 88135 us en moyenne (best 80033) avant COW, 2478 us (best 2216)
apres ; fleet runtime : 2031 us qemu64, 3304 us max.
Sur x86-64, ecriture/execution peuvent impliquer la lecture ; pas de
protection execute-only materielle ici.

Les wrappers POSIX existants hors fonctions memoire ne sont pas tous
convertis a la convention `-1`/errno. Aucun milestone Chromium A-J ne peut
encore etre annonce.

## Contrats upstream consultes

- [PartitionAlloc, Chromium 140.0.7339.80](https://github.com/chromium/chromium/blob/140.0.7339.80/base/allocator/partition_allocator/src/partition_alloc/page_allocator_internals_posix.h) :
  reservation PROT_NONE, protections, trimming par munmap, remplacement
  MAP_FIXED pour decommit/zero, et MADV_DONTNEED.
- [Plateforme POSIX V8 13.8.258.31](https://github.com/v8/v8/blob/13.8.258.31/src/base/platform/platform-posix.cc) :
  mmap/mprotect, MAP_NORESERVE et sysconf pour la taille des pages.

Ce sont des references de contrat, pas une version Chromium portee.
Un patch bootstrap GN/`OS_ALOS`/`is_alos` existe sous `ports/chromium/`,
mais pas de backend Ozone fonctionnel. Le checkout Chromium et ses outputs
restent externes. Le graphe GN et des objets compiles ne prouvent pas une
target upstream complete utilisable.

## Runtime natif implemente et teste

Les tests sont de vrais ELF ALOS compiles avec Clang pour
`x86_64-unknown-none-elf`, pas des executables Linux. C++ utilise le mode
hosted du langage avec `-fno-builtin` et la libc ALOS : cela conserve le nom
ABI `main` sans tirer un CRT ou des headers de l'hote.

- XSAVE/XRSTOR lorsque CPUID le permet, XCR0 x87/SSE/AVX (`0x7`) ; sinon
  FXSAVE/FXRSTOR. Buffers par thread alignes sur 4 KiB, etat initial propre,
  heritage fork et reset exec.
- TLS PT_TLS, tdata/tbss, alignement, TCB et FS base pour chaque thread.
  Relocations Clang `R_X86_64_TPOFF32` verifiees. TLS statique uniquement :
  pas encore de DTV/dlopen ou de modeles TLS dynamiques.
- Futex prive avec comparaison et blocage atomiques sous la gate syscall UP,
  wake compte, EAGAIN, EFAULT et ETIMEDOUT. Les timeouts ont une vraie liste
  retiree au wake/kill, pas une boucle de polling.
- Pthread create/join/detach, mutex normaux/recursifs, condvars/broadcast et
  echeances absolues realtime/monotonic, once, keys et destructeurs.
  Join conserve un resultat kernel independant du thread libere par le reaper.
  Detach reclaim la stack gardee et le descripteur ; TLS/errno sont nettoyes.
- Heap a classes de tailles (96 classes jusqu'a 256 KiB, listes LIFO O(1),
  arenes mmap de 4 MiB, mmap dedie au-dela), verrou futex a trois etats
  (`futex_wake` seulement en cas de contention), alignement malloc 16 octets,
  allocations alignees et controles d'overflow ; teste par `malloc-test`. Init/fini arrays, cxa_atexit/cxa_thread_atexit et
  destructeurs des keys pthread sont reels.
- Errno POSIX est utilise par les nouvelles APIs. Les anciennes wrappers
  ne sont pas toutes homogenisees. Pas encore de pthread cancellation,
  barriers ou synchronisation process-shared.
- Les attributs de creation pthread supportent init/destroy, taille de pile
  et creation detachee ; `pthread_getattr_np` interroge les piles natives.
  Pas de piles externes fournies par l'appelant ni d'API complete d'attributs
  ou scheduling. `gettid` expose l'identifiant numerique natif, distinct du
  handle opaque `pthread_t`.
- `pthread_rwlock_*` permet plusieurs lecteurs simultanes et un ecrivain
  exclusif, avec blocage par mutex/condvar/futex. Preference lecteurs, sans
  garantie FIFO ; attributs, timed locks et process-shared non implementes.
  Les acquisitions try utilisent aussi trylock sur la gate interne, sans
  attente bloquante lorsque celle-ci est occupee.
- `<semaphore.h>` fournit les semaphores POSIX non nommes prives
  (`sem_init/destroy/post/wait/trywait/timedwait/getvalue`) sur futex
  prive, avec attente bloquante reelle. `pshared != 0` retourne `ENOSYS`,
  les semaphores nommes (`sem_open`) ne sont pas implementes ; `sem_destroy`
  avec attente en cours retourne `EBUSY`. `sem_timedwait` utilise une
  echeance absolue `CLOCK_REALTIME` arrondie a la milliseconde superieure.
  `semaphore-test: PASS` (erreurs, timeout 100 ms, reveil tardif, tampon
  borne 2 producteurs x 2 consommateurs) dans la suite `-Runtime` sous
  qemu64 et max. Un blocage intermittent du test historique `threads-test`
  (piles malloc de 4 KiB) a ete observe une fois puis non reproduit.
- `<sys/resource.h>` expose `getrusage` pour `RUSAGE_SELF` et
  `RUSAGE_THREAD`. Le noyau somme les ticks PIT des threads vivants et les
  ticks des threads termines deja reap par le processus ; ALOS ne separe pas
  encore temps user/systeme, donc tout est rapporte dans `ru_utime` et
  `ru_stime` reste nul. `ru_maxrss` est le pic de pages residentes du
  processus en KiB ; `RUSAGE_CHILDREN` retourne `EINVAL`.
- `tmpfile()` cree un fichier exclusif avec `mkstemp` et l'ouvre en `w+b`.
  Par prudence vis-a-vis du VFS Ext2, l'entree reste visible jusqu'a
  `fclose`, qui la supprime ; une sortie anormale peut donc laisser le fichier.
- `atexit` enregistre dans la meme pile LIFO que `__cxa_atexit` (ordre
  C++ conserve) ; `rewind` reprend `fseek(0, SEEK_SET)` puis efface erreur
  et EOF. `libm` importe les routines reelles musl 1.2.6 C99/C11
  float/double et les variantes x86_64 `long double` utilisees par
  libc++ `<cmath>` (`floorf`, `truncf`, `roundf`, `fmaf`, `lrintf`,
  trigonometrie, exp/log/pow, reste, FMA, classification, etc.).
  `sqrt`/`sqrtf`/`sqrtl` restent les wrappers `sqrtsd`/`sqrtss`/`fsqrt`
  et ne modifient pas `errno`, comme musl x86_64 ; les helpers
  exceptionnels ALOS positionnent `ERANGE`/`EDOM` pour overflow,
  underflow, pole et domaine. `libc-common-test` et
  `libm-complete-test` couvrent ces contrats ; suite `-Runtime` PASS
  sous qemu64 et max.
- `CLOCK_BOOTTIME=2`, `CLOCK_MONOTONIC_RAW=3` et `CLOCK_MONOTONIC_COARSE=4`
  partagent l'uptime kernel de MONOTONIC, a resolution milliseconde :
  aucun suspend/resume ni ajustement NTP n'est implemente.
  `gettimeofday` utilise REALTIME et remplit une `struct timezone` fournie
  avec `tz_minuteswest=0` et `tz_dsttime=0` (UTC).
  Les routines musl `gmtime`/`gmtime_r`,
  `timegm`, `strftime`/`strftime_l` fournissent le calendrier UTC, sans
  regles de timezone locale. `time`, `localtime`/`localtime_r` et `mktime`
  sont implementes avec UTC comme seul profil local, y compris normalisation
  des dates par `mktime`.
  `strptime` parse la locale C ; `tzset` conserve UTC et signale ENOTSUP
  pour un nom TZ non supporte, sans charger de regles locales/DST.
- `CLOCK_THREAD_CPUTIME_ID=5` utilise la comptabilisation PIT du thread
  courant, pas un alias uptime. Les switches n'ajoutent plus une seconde
  fois la duree deja comptee par les ticks.
- `CLOCK_REALTIME_COARSE=6` partage la vraie base REALTIME, a resolution
  milliseconde. `usleep` convertit les microsecondes en secondes/nanosecondes
  et utilise `nanosleep` bloquant, sans attente active.
- `bsearch` effectue une vraie recherche binaire ; les bornes entieres et
  flottantes des headers libc suivent les macros ABI du compilateur.
- Les sections kernel Ring 0 historiques restent cooperatives/non preemptives.
  Le thread idle reste un fallback : il ne doit pas entrer dans les run queues
  ni recevoir le boost de priorite des taches ordinaires.

## Build et regression

Windows, Docker et QEMU :

```powershell
docker build -t alos-runtime -f ports\chromium\build\Dockerfile.runtime .
.\ports\chromium\scripts\test-vm.ps1
.\ports\chromium\scripts\test-vm.ps1 -Runtime -Cpu qemu64
.\ports\chromium\scripts\test-vm.ps1 -Runtime -SkipBuild -Cpu max
```

Ce script effectue un build groupe kernel/userland, produit un disque de test
separe et demarre QEMU. Il ne reformate pas le `disk.img` utilisateur.
Pour reutiliser les binaires deja construits :

```powershell
.\ports\chromium\scripts\test-vm.ps1 -SkipBuild
```

`/bin/mmap-test` teste reservation de 16 GiB sans frames allouees, fault-in
de deux pages, permissions reelles par enfants fautifs, transitions JIT RW/RX,
syscall depuis code au-dela de 4 GiB, splits, remplacement fixe, discard,
fork prive/partage, offsets, fichier ferme avant fault-in, fin de fichier,
exec, reclamation PMM apres exit, passage de fd SHM via l'IPC existant et
isolation errno entre threads natifs. Les fautes SIGSEGV/SIGBUS de certains
enfants sont attendues, pas des echecs du test. `fork-test`, `exec-test`,
`threads-test`, `ls` et ping du gateway SLIRP completent la regression.

Validation executee dans ALOS/QEMU (1 GiB, un CPU, virtio-net) :
les huit groupes de `/bin/mmap-test` et `ALL PASS`, `fork-test`, les 40
re-executions d'`exec-test`, le shell/VFS et la reponse ICMP sont observes.
Le desktop natif et le lancement de GUI Demo par un vrai clic du launcher
ont aussi ete verifies sur les binaires du meme jalon. Ce n'est pas un test
de rendu Chromium.

Le lot runtime execute trois fois SIMD (400+ switches par execution) et TLS,
deux fois pthread (1000 creations/join par execution, contention et reclamation
PMM/VM verifiee), ainsi que time-test, crt-cxx-test et tls-cxx-test. Les objets
C++ thread_local ont leurs constructeurs/destructeurs verifies sur quatre
threads preemptes. Les assertions restent actives et un enfant avec un thread
CPU-bound doit effectivement etre termine par assert/abort.
Ces tests ont passe avec FXSAVE (`qemu64`) et XSAVE/AVX (`max`).
Le sleep historique de threads-test bloque desormais vraiment ; ce test
de race preexistant reste distinct de la suite pthread de correctness.

Depuis le checkpoint `535499857c3e7a33f580b5d0e7be617c9f043fad`,
les logs natifs du 2026-09-30 sous le dossier de session parent
`C:\Users\dacru\.copilot\session-state\cd381fa3-e064-48af-b572-fb8597852ac3\files`
montrent `pthread-rwlock-test: PASS` dans `rwlock-vm\serial.log` (qemu64)
et `rwlock-vm-max\serial.log` (max). Le test verifie quatre lecteurs
simultanes, puis quatre lecteurs et deux ecrivains avec 3000 acquisitions
par thread, l'exclusion, EBUSY/EINVAL, destruction/reinitialisation et errno.
`locale-vm\serial.log` et `scanf-vm\serial.log` montrent `printf-test: PASS`
sur qemu64 pour les ajouts asprintf/conversions `_l` puis sscanf/vsscanf.
`calendar-vm\serial.log` montre `time-test: PASS` et `printf-test: PASS`
sur qemu64 pour les nouveaux cas calendrier UTC/horloges et pushback de flux.
Ces preuves portent sur les sources locales ajoutees depuis ce checkpoint.
Le jalon C++ avec localisation valide ensuite est distingue ci-dessous.
Le lot ulterieur `test-vm.ps1 -Runtime -Cpu qemu64` est termine dans
`base-time-vm\serial.log` (`vm-suite-complete`), avec `time-test: PASS`
apres ajout des champs timezone UTC et de MONOTONIC_COARSE, et
`pthread-rwlock-test: PASS` apres ajout du cas gate occupee pour les
acquisitions try. Cela ne constitue pas un resultat de build `//base`.
Les lots suivants `thread-clock-vm\serial.log` (qemu64) et
`scalar-vm\serial.log` (runtime, max) montrent aussi `time-test: PASS`
et `vm-suite-complete`. Les nouveaux cas verifient CPU monotone borne
par le temps ecoule (tolerance de deux millisecondes), puis au plus 10 ms
CPU pendant un sommeil de 100 ms ; calendrier epoch -1, annee bissextile
2000 et normalisation du 30 fevrier en 1er mars. Le lot scalar contient
egalement `printf-test: PASS` apres les ajouts bsearch et bornes ABI.
Apres integration des corrections paralleles et rebuild kernel/userland,
`parallel-fixes-vm\serial.log` (qemu64) contient `pthread-attr-test: PASS`,
`thread-id-test: PASS`, `calendar-test: PASS`, `libc-common-test: PASS`,
les marqueurs runtime/wide existants et `vm-suite-complete` ; `build.log`
termine la creation de l'ISO. Les tests couvrent piles et reclamation
join/detach, identifiants natifs stables/uniques, parsing C/UTC, `expf`
derive de musl (21 references binary32 et balayage monotone), `atol`,
`fputs` et `perror`. Ces sorties console sont reelles ; les tentatives
d'ecriture fichier remontaient EIO/erreur de flux et la fixture restait intacte
a ce jalon, avant le support FD read/write ajoute ci-dessous.

Le runner utilise virtio-net, comme `run.ps1`. Un essai PCnet a revele une
taille BAR MMIO preexistante invalide (`0xffffffff00001000`) menant a un
epuisement PMM ; cette anomalie n'est pas corrigee dans ce lot VM.

## Build upstream libc++ reel

Sources LLVM externes, version `llvmorg-18.1.8`,
commit `3b5b5c1ec4a3095ab096dd780e84d7ab81f3d7ff` :

```powershell
.\ports\chromium\scripts\build-libcxx.ps1 -LLVMDirectory C:\external\llvm-project -OutputDirectory C:\external\alos-libcxx-build
```

Le script verifie la revision, applique les patches horloges ALOS et
`llvm-18.1.8-musl-narrow-locale.patch` de facon
idempotente, et compile libc++/libc++abi avec un sysroot ALOS isole.
Pas de libc/headers Linux empruntes. Le patch `llvm-18.1.8-alos-clock.patch`
selectionne les vraies clock_gettime ALOS pour chrono, sans annoncer tout
`_POSIX_TIMERS`.
Le patch musl narrow locale protege les inclusions/utilisations wide
inconditionnelles du support xlocale lorsque les caracteres C++ wide sont
desactives.

**Compile :** `libc++abi.a` et `libc++.a` pour la cible ALOS, avec LLVM
`llvmorg-18.1.8`. Les deux archives ont ete produites par le build cible isole.
Les erreurs upstream ont guide les corrections de stddef/stdint/limits,
divisions/conversions entieres, allocations alignees, stdio, assertions,
sched_yield, mutex recursifs, error messages et horloges.
`strtof`, `strtod`, `strtold` utilisent le scanner decimal/hexadecimal de musl
adapte au flux memoire ALOS, avec endptr, Inf/NaN et ERANGE. Les auxiliaires
long double x86-64 utilisent egalement les algorithmes musl sous licence MIT.
L'ABI cible est explicitement `LDBL_MANT_DIG=64`, `LDBL_MAX_EXP=16384`,
distincte de `double`. Un comparatif hote de 10 000 chaines decimales aleatoires
entre cette implementation et glibc n'a montre aucun ecart binaire ou `endptr`
pour `strtof` et `strtod`. Les cas limites et malformes sont verifies dans
`/bin/strtod-test`.

Le moteur de formatage printf de musl est adapte aux flux ALOS non bufferises
et aux buffers memoire, sans utiliser la structure FILE de musl. `printf`,
`vprintf`, `fprintf`, `vfprintf`, `sprintf` et `snprintf` partagent ce moteur :
formats entiers, flottants/long double, caracteres UTF-8, largeur/precision
et arguments positionnels. `snprintf` renvoie la longueur totale requise,
meme si la sortie est tronquee, et accepte `(NULL, 0)` pour mesurer celle-ci.
Les sorties longues de `printf` ne sont plus limitees a une stack de 1024
octets ; les erreurs d'ecriture remontent via EOF et l'etat du flux.
`inttypes.h` fournit les macros PRI pour les types exacts, least, fast,
max et pointeurs selon l'ABI LP64 ALOS ; les APIs de scan/conversion
specifiques a inttypes ne sont pas encore fournies.
`/bin/printf-test`, inclus dans le runner `-Runtime`, couvre ces contrats,
les limites des entiers, la troncature, les sorties longues et les erreurs.
Le lot runtime avec ce moteur a passe sous QEMU `qemu64` et `max`.
La construction de libc.a remplace desormais l'archive complete, afin de
ne pas conserver les anciens membres apres suppression d'une source.

`sscanf`/`vsscanf` ont ete ajoutes : conversions entieres et flottantes/long
double, suppression, largeur, scansets, wide et `%n` sont couverts dans
`printf-test`, sans annoncer une completude POSIX. `getc`/`putc` et `ungetc`
existent ; le pushback d'un octet est consomme par `fread`. `asprintf` et
les conversions flottantes `_l` sont egalement testes. Les locales restent
limitees aux noms C/POSIX/UTF-8, aux formats C et a la collation par octets
ou points de code, sans base de donnees de locales.

**Profil courant compile :** LLVM/Clang Chromium 21.0.0git
(`bd809ffb4b5f277a661509fbbbf9ea893a545ab0`) construit depuis un sparse
checkout externe `C:\external\llvm-project-chromium140`. Le script
`build-libcxx.ps1` accepte maintenant la revision attendue, un prefixe de
patches et un repertoire d'installation ; il monte le clang Chromium
`third_party/llvm-build/Release+Asserts` et installe dans
`C:\Users\dacru\Documents\Codex\2026-09-30\c\work\alos-libcxx-21`.
Le profil garde localisation, Unicode et caracteres wide C++ actifs ;
`LIBCXX_ENABLE_FILESYSTEM=ON` active `<fstream>` et `std::filesystem`.
Exceptions, RTTI, timezone database et random_device restent desactives.
Threads, atomiques, TLS, constructeurs, synchronisation et chrono
restent actifs. Le build upstream est Debug : les assertions ne sont pas
supprimees pour contourner une faute.

Le seul patch LLVM 21 requis est
`ports/chromium/patches/llvm-21-bd809ffb-alos-clock.patch`, qui selectionne
les vraies horloges ALOS pour chrono/filesystem sans definir un faux profil
POSIX complet. Le patch musl narrow-locale de LLVM 18 n'est plus necessaire :
le support xlocale a ete restructure en `__locale_dir/locale_base_api`.

L'activation filesystem a ajoute cote libc ALOS les entrees requises par
libc++ : `fseeko`/`ftello`, `truncate`, `utimes`, `futimens`,
`utimensat`, `fchmod`, `fchmodat` et `link`. Les chemins soutenus s'appuient
sur les syscalls existants (`ftruncate`, `futimes`, `openat`) ; les capacites
absentes comme hard links et chmod par descripteur echouent avec `ENOTSUP`,
pas avec un succes factice. `_PC_PATH_MAX` expose la limite `PATH_MAX`.
`__divti3`/`__modti3` completent le runtime entier 128 bits utilise par la
nouvelle implementation filesystem de libc++.

Validation observee le 2026-10-01 :

- `build-libcxx.ps1` a produit `libc++.a`, `libc++abi.a` et les headers dans
  `...\work\alos-libcxx-21`.
- `build-complex.ps1` utilise `-std=c++20` et le clang Chromium 21 ; le test
  couvre `std::atomic_ref`, `std::ofstream`/`std::ifstream` et
  `std::filesystem::{exists,file_size,remove}`.
- `test-vm.ps1 -Runtime -Cpu qemu64 -OutputDirectory .\artifacts-libcxx21-qemu64`
  : PASS.
- `test-vm.ps1 -Runtime -SkipBuild -Cpu max -OutputDirectory .\artifacts-libcxx21-max`
  : PASS.
- `test-vm.ps1 -Runtime -ComplexCpp -SkipBuild` : PASS sous `qemu64` et
  `max`, avec le marqueur
  `complex-cpp-test: atomic_ref fstream filesystem PASS`.
- Dans Chromium `out/alos-v8full`, le montage `/libcxx` pointe vers
  `alos-libcxx-21` et Ninja compile
  `obj/v8/v8_base_without_compiler/simd.o` ainsi que
  `obj/v8/v8_compiler/turbofan-graph-visualizer.o`.

Le build cible `alos-libcxx-loc-build`, sous
`C:\Users\dacru\.copilot\session-state\31de8139-773c-483f-92cd-f69ef353a4ae\files\runtime-llvm`,
a termine : `configure.log` confirme la generation et `build.log` la liaison
statique de `lib/libc++.a` ; les deux archives existent. `CMakeCache.txt`
confirme LOCALIZATION/UNICODE ON et WIDE_CHARACTERS OFF pour ce premier
jalon de localisation narrow ; `__config_site`
confirme musl/pthread et les exclusions. `complex-cpp-test` a ensuite ete
recompile/lie avec ce profil et execute avec succes, comme detaille ci-dessous.

L'exclusion de random_device **ne dispense pas l'OS d'entropie cryptographique**.
Une source fiable reste obligatoire pour Chromium/BoringSSL,
et ne seront pas remplaces par un PRNG deterministe ou une graine d'horloge.
Ce service n'est simplement pas requis par ce premier bootstrap libc++.
Le jalon fleet suivant ajoute getentropy host-backed sous conditions de
deploiement, sans fournir getrandom ni prouver un runtime crypto Chromium.

## Blocages suivants

Avec l'ancien profil **sans localisation**, `complex-cpp-test` compile,
se lie avec les deux archives C++ et la libc ALOS,
et affiche `ALL PASS` dans QEMU `qemu64`. Il exerce std::string, vector,
unique_ptr, shared_ptr, atomic, quatre std::thread, mutex, recursive_mutex,
condition_variable, chrono, TLS, mmap/mprotect, allocations et destructeurs.
Dix executions consecutives dans QEMU `max`/XSAVE-AVX ont aussi passe. Le suivi
detaille des fuites progressives PMM/VM entre executions reste a faire. Aucun
builtin compiler-rt supplementaire n'a ete requis pour ce lien.

Avec le **nouveau profil avec localisation**, `build-complex.ps1` utilisant
`runtime-llvm\alos-libcxx-loc-build` a recompile et lie `complex-cpp-test`.
Le programme teste aussi `std::locale::classic()`, les facets
`std::numpunct<char>`/`std::ctype<char>`, `ostringstream` avec precision fixe
et `istringstream` pour doubles/entiers. La commande
`test-vm.ps1 -Runtime -SkipBuild -ComplexCpp -ComplexRuns 3 -Cpu max`
a execute trois fois ce binaire natif : `locale-complex-vm\serial.log`,
dans le dossier parent indique plus haut, contient trois marqueurs
`classic locale streams PASS` et trois `ALL PASS`. Ce jalon ne valide
ni les caracteres wide C++, ni une cible Chromium complete.
Apres correction de la comptabilisation CPU, un nouveau build/lien et
trois executions qemu64 ont aussi passe : `scalar-complex-vm\serial.log`
contient `time-test: PASS`, trois `classic locale streams PASS`, trois
`ALL PASS` et `vm-suite-complete`.

Le jalon suivant active **WIDE_CHARACTERS ON** dans `build-libcxx.ps1`,
avec LOCALIZATION/UNICODE ON et la meme revision LLVM 18.1.8. Les archives
cibles ont ete recompilees, puis `complex-cpp-test` recompile/lie. Preuves
sous `C:\Users\dacru\.copilot\session-state\91acf6a3-8e4f-4dc3-88cf-873d1747f865\files` :
`wide-libcxx-configure.log`, `wide-libcxx-build.log` et
`wide-complex-build.log`. `wide-qemu64-validated\serial.log` et
`wide-max-validated\serial.log` montrent chacun `printf-test: PASS`,
`wide-format-test: PASS`, trois `complex-cpp-test: ALL PASS` avec destructeur
global et `vm-suite-complete`. Aucun build/lien/execution Chromium n'en decoule.

`swprintf`/`vswprintf` utilisent un parseur derive de musl (MIT) avec un puits
`wchar_t` direct pour Unicode, largeur/precision et `%n` ; seules les
conversions numeriques ASCII passent par `snprintf` type. Les tests couvrent
long double x87, positionnels/largeurs `*`, longueurs en caracteres wide,
troncature negative avec NUL et erreurs de format/overflow.
`getwc`/`fgetwc`/`fputwc`/`ungetwc` font de vraies conversions UTF-8, avec
un caractere wide de pushback ; `fread` et `ungetc` refusent un pushback wide
en attente avec EINVAL. Pas d'orientation generale ni de `fwide`.
L'ecriture console wide est verifiee en octets bruts
`C3 A9 F0 9F 98 80 00`. A ce premier jalon wide, l'ecriture fichier etait
encore non supportee :
`fputwc` renvoyait WEOF/EIO et positionnait l'erreur du flux, sans modifier la
fixture. Les fixtures Unicode/EOF/invalide/incomplete/pushback utilisent
le disque de test isole. Le jalon FD suivant remplace cette limitation.

Le lot `fd-metadata-vm-fixed\serial.log` du dossier parent, runtime qemu64,
valide ensuite read/write sur fichiers existants, extension Ext2 et trous
zero-fill, `lseek`, `dup`/`dup2` et `fcntl` partiel. Les offsets/flags OFD
sont partages, CLOEXEC est propre au descripteur ; les tests couvrent fork,
exec, append, erreurs d'acces et pointeurs invalides. `opendir`/`fdopendir`,
`readdir`/`closedir`/`dirfd` et `stat`/`lstat`/`fstat` exposent de vraies
entrees/metadonnees inode, avec erreurs explicites sur repertoires malformes.
L'ecriture FILE wide, `fputs` et `perror` est maintenant relue sur fichier ;
les descripteurs read-only renvoient EBADF, pas un faux succes.
Restent non implementes a ce jalon FD initial : creation/truncation/sync
(ajoutes au jalon fleet ci-dessous), path-at, application complete des
permissions et suivi de liens symboliques ; `fopen` en
ecriture et `fseek` restaient ENOTSUP a ce jalon, malgre le vrai `lseek` natif.
Le log contient `fd-io-test: PASS`, `fs-metadata-test: PASS`, les tests
runtime/wide et `vm-suite-complete`. Le premier lot `fd-metadata-vm`
avait echoue sur le cas atan2f infini ; la constante pi/2 a ete corrigee
avant ce lot valide, sans relacher le test.
Le lot concurrent `fd-metadata-complex-vm` a expire pendant TLS C++ et
n'est pas declare reussi. La reprise isolee `fd-metadata-max-isolated\serial.log`
valide ensuite le runtime max, FD/metadonnees, trois `complex-cpp-test: ALL PASS`
et `vm-suite-complete`. `coarse-usleep-vm\serial.log` valide le runtime qemu64
avec `time-test: PASS` et `vm-suite-complete` : le test controle REALTIME_COARSE,
un sommeil de 20001 us prenant au moins 21 ms et `usleep(0)`.

Le premier essai sur le vrai Chromium `base/time/time.cc` a ete lance sur le
tag `140.0.7339.80`, commit `670b6f192f4668d2ac2c06bd77ec3e4eeda7d648`,
dans un checkout externe au depot. Il a atteint le controle de plateforme de
`build/build_config.h` et les buildflags generes manquants. Le patch initial
`ports/chromium/patches/chromium-140.0.7339.80-alos-bootstrap.patch`
introduit `OS_ALOS`, `is_alos` et une toolchain GN x86-64 experimentale.
Le checkout externe a ensuite ete complete et adapte jusqu'a produire le
graphe GN et lancer Ninja sur `base:base`. Ces adaptations supplementaires
du checkout ne sont pas encore toutes consolidees dans le patch bootstrap
du depot : le petit patch initial seul ne reproduit pas ce graphe.
Des objets sont compiles, mais `//base` n'est pas encore construit dans
son ensemble, lie ni execute. Les anciens logs, dont `out\ninja-rwlock.log`,
utilisaient les headers du profil `/libcxx` sans localisation ; leurs erreurs
sur les headers POSIX, sockets et rwlocks ne decrivent pas toutes l'etat
actuel de la libc. La regeneration avec localisation a maintenant reussi.
La tentative Ninja avec ce nouveau profil s'est terminee avec 185 actions
`FAILED` et `ninja: build stopped: cannot make progress due to previous errors.`
Preuve : `C:\Users\dacru\.copilot\session-state\3da64af5-a6a6-4756-a013-a8b1656d6590\files\ninja-localization.log`.
Les erreurs incluent `std::wstring`/`wstring_view` et les headers wide C++
exclus par le profil, `CLOCK_THREAD_CPUTIME_ID`, `signal.h` et `link.h`.
Ce diagnostic est celui de cette tentative du 2026-09-30, pas un inventaire
definitif des sources courantes : les corrections timezone UTC et
MONOTONIC_COARSE ont ete validees nativement apres ce run, sans nouvelle
validation Ninja etablie ici. Le code retour du shell de capture ne prouve
pas le succes Ninja ; la fin du log indique explicitement son echec.
La localisation narrow ne suffit donc pas a construire `//base` ; aucun
resultat de cible complete, de lien ou d'execution n'est etabli. Le checkout
verifie est `C:\Users\dacru\Documents\Codex\2026-09-30\c\work\chromium-140.0.7339.80`,
au commit Chromium indique ci-dessus.

Le patch persistant `chromium-140.0.7339.80-alos-clocks.patch`, applique par
`build-chromium.ps1`, ouvre explicitement la gate `ClockNow` avec `__ALOS__`
dans les deux `time_now_posix.cc` upstream, sans annoncer toute l'option
POSIX. L'objet PartitionAlloc `time_now_posix.o` compile dans Ninja ;
`obj/base/base/time_now_posix.o` a compile isole par sa commande extraite
avec `ninja -t commands`. Cela ne valide pas sa cible dans le graphe :
des dependances Perfetto manquent encore, dont sys/utsname et signaux.
Le nouveau run global `out\ninja-cpu-clock.log` s'est termine en echec
(`cannot make progress due to previous errors`). Les erreurs wide C++
(`wstring`/`wstring_view`), `signal.h` et `link.h` restent visibles.
La recherche des diagnostics `error:` de ce log ne retrouve plus
`CLOCK_THREAD_CPUTIME_ID`, `bsearch` ou `DBL_` ; cette absence de diagnostics
ne valide pas les cibles completes. Aucun lien/execution Chromium n'est etabli.
Ce run precede le profil WIDE ON valide ci-dessus : ses erreurs wide ne
sont pas une preuve d'echec du nouveau profil dans Chromium. Aucune nouvelle
validation de ces anciens diagnostics n'en decoule.
La tentative suivante avec WIDE ON, `out\ninja-wide.log`, s'est elle aussi
arretee avec `cannot make progress due to previous errors` et 85 actions
`FAILED`. Elle precede l'integration des corrections paralleles ci-dessus ;
pas de cible `//base` complete, lien executable ou execution Chromium.

Reproduction du test C++ avec les archives upstream :

```powershell
.\ports\chromium\scripts\build-complex.ps1 -LibcxxBuildDirectory <repertoire-build-llvm>
.\ports\chromium\scripts\test-vm.ps1 -SkipBuild -Runtime -ComplexCpp -Cpu qemu64
```

Le patch Chromium s'applique au checkout du tag avec `git apply`. Les sources
Chromium et les produits de build restent externes au depot ALOS.
Le checkout utilise a ete obtenu par :

```powershell
git clone --depth 1 --filter=blob:none --sparse --branch 140.0.7339.80 https://github.com/chromium/chromium.git <repertoire-externe>
git -C <repertoire-externe> sparse-checkout set base build buildtools tools/gn third_party/abseil-cpp third_party/partition_alloc third_party/boringssl third_party/zlib
git -C <repertoire-externe> apply C:\Projets\Alos\ports\chromium\patches\chromium-140.0.7339.80-alos-bootstrap.patch
```

Le `gn gen out/alos` experimental utilise `target_os="alos"`,
`target_cpu="x64"`, `enable_rust=false`, `use_sysroot=false`. Il exige encore
les dependances `DEPS`/gclient, les buildflags generes et les adaptations de
configuration de `//base`. Ce n'est pas une recette de build aboutie.

Le profil bootstrap explicite du builder garde `use_partition_alloc=true`
mais fixe `use_allocator_shim=false`, `use_partition_alloc_as_malloc=false`,
`enable_backup_ref_ptr_support=false` et `enable_pointer_compression_support=false`.
PartitionAlloc reste un allocateur explicite a compiler ; malloc reste celui
d'ALOS, sans interposition. Les assertions/invariants ne sont pas desactives
pour accepter des options contradictoires. Ce profil ne fournit pas les
protections allocator du navigateur. Le Ninja `out\ninja-no-shim.log`
s'est termine avec 20 actions `FAILED` et `cannot make progress due to
previous errors`. Ses diagnostics ne mentionnent plus usleep,
CLOCK_REALTIME_COARSE ou le shim malloc ; les sockets/BIO, getentropy
et les services IO/systeme Perfetto restent des blocages.
Cela ne valide aucune cible `//base` complete, lien ou execution.

Le premier lot natif fleet `fleet-vm\serial.log`, sous le dossier parent
indique plus haut, montre `env-test: exec inherited constructor PASS`,
`env-test: exec empty PASS`, `env-test: PASS`, `uname-test: PASS` et
`posix-file-test: PASSED`. Ce sont des resultats partiels : la suite complete
n'est pas terminee/validee et aucun nouveau Ninja n'est etabli depuis
la baseline a 20 actions en echec. Aucun service d'entropie cryptographique
valide n'est deduit de ce lot ; les corrections et tests suivants restent
a confirmer avant de remplacer les limitations courantes a ce premier essai.

La validation collective suivante termine les deux lots qemu64
`fleet-no-rng-vm\serial.log` et `fleet-rng-vm\serial.log` avec
`vm-suite-complete`, env/constructeurs exec herite ou vide, uname,
POSIX-file, pipe et socket PASS. Le premier confirme
`entropy-test: unavailable PASS` (ENOSYS, buffers preserves) ; le second
confirme l'initialisation legacy RNG puis `entropy-test: source/concurrent PASS`,
explicitement sans test de sante cryptographique.
Les ajouts valides incluent O_CREAT/O_EXCL/O_TRUNC/O_SYNC, creation 0600/0700,
fsync/flush ATA, pipes bloquants et nettoyage apres terminaison explicite
SYS_EXIT_GROUP (_exit reste thread-only), environnement fork/exec/threads,
uname et sockets IPv4 passives/poll. EPIPE n'emet pas SIGPIPE ; access ne
supporte que F_OK et refuse les autres modes avec ENOTSUP. Les temporaires
utilisent PID/compteur et creation exclusive, pas des noms cryptorandom.
Connect reste EOPNOTSUPP, getaddrinfo numeric-only ; AF_UNIX/SCM_RIGHTS,
IPv6 et options sockets completes restent a fournir, avec limitations
TCP passif restantes. Les headers compilables ne prouvent pas ces capacites.
Le RNG exige le backend hote de confiance decrit dans `docs/entropy.md` :
la chaine Windows QEMU/GnuTLS/BCrypt observee n'authentifie pas les binaires.
Le driver bloque, garde quatre pages DMA epinglees et impose un budget
de dix secondes avec echec ferme ; aucune garantie production/Chromium
cryptographique n'est annoncee. Le nouveau Ninja `out\ninja-fleet.log`
s'est termine avec deux actions `FAILED`, contre 20 a la baseline :
BoringSSL `bio/file.cc` demandait `fgets` et Perfetto `android_utils.cc`
`_SC_NPROCESSORS_CONF`. La fin de `out\ninja-fleet.log` indique
`cannot make progress due to previous errors` ; pas de cible complete,
lien ou execution Chromium.

`fgets` a ensuite ete implemente via `fgetc` et son pushback, avec newline
conservee, terminaison NUL (taille un sans consommer), EOF partiel et erreurs
de flux. `_SC_NPROCESSORS_CONF` renvoie un pour le kernel configure UP,
pas un compte CPUID (etat de l'epoque ; voir `docs/SMP.md` pour le SMP
actuel, ou ONLN/CONF suivent les CPU en ligne/detectes). Les cas sont dans `uname-test` ; le lot
`fleet-fgets-vm\serial.log` montre uname/entropie PASS et `vm-suite-complete`.
Le lot `fleet-max-complex-verified\serial.log` valide egalement le runtime
fleet max et trois `complex-cpp-test: ALL PASS`, avec entropie et fin de suite.
Le premier runner max avait classe a tort `(0 failures)` comme echec ;
ce classement a ete corrige sans supprimer les assertions, puis la suite
relancee. Le Ninja suivant `out\ninja-fgets.log` s'est termine avec
217 actions `FAILED` et `cannot make progress due to previous errors`.
Les deux echecs precedents bloquaient des dependances : leur correction
a ouvert des objets `//base`/Perfetto plus profonds, sans prouver une
regression native. Le log contient 156 diagnostics de header
`gtest_prod.h` manquant dans le checkout upstream et 36 de `signal.h`
manquant. Ces comptes ne sont ni 217 APIs absentes ni un inventaire complet
des causes. Aucune cible `//base` complete ni smoke test compile/lie/execute
n'est etabli ; le prototype `base-smoke.cc` n'est pas une preuve d'execution.

Apres restauration des dependances googletest, `out\ninja-gtest-deps.log`
termine encore en echec avec 118 actions `FAILED`. La tentative suivante
`out\ninja-native-backends.log` termine en echec avec 52 actions `FAILED`
et `cannot make progress due to previous errors`, dont des cascades
`sys/epoll.h` manquant et d'autres besoins production. Ce compte mesure
des actions, pas 52 APIs ou causes distinctes. Les targets GN de tests
natifs et leurs controles de compilation ne prouvent pas un executable
lie ou execute, ni une cible `//base` complete.
Le lot natif ALOS `positional-stdio-vm\serial.log` montre en revanche
`stdio-file-test: PASS`, `positional-io-test: PASSED`, wide PASS et
`vm-suite-complete`. Il valide fopen r/w/a/update/binary, fdopen sans
troncature avec ownership et modes d'acces, fseek/ftell avec EOF/pushback
octet, pread/pwrite sans mouvement du curseur partage (y compris O_APPEND),
et ftruncate/ftruncate64 avec extension sparse zero-fill et reclamation
des blocs directs/indirects a la reduction. La borne VFS 32 bits remonte
EOVERFLOW ; F_SETLK/F_GETLK/F_SETLKW renvoyaient alors ENOTSUP (voir
verrous consultatifs ci-dessous). Avec pushback wide
en attente, ftell et fseek SEEK_CUR refusent explicitement ENOTSUP ;
aucune orientation generale de flux n'est ajoutee.

Verrous consultatifs : fcntl F_GETLK/F_SETLK/F_SETLKW implemente des
verrous d'enregistrement POSIX (struct flock 64 bits, SEEK_SET/CUR/END,
l_len nul jusqu'a l'infini ou negatif, decoupage et fusion de plages)
indexes par montage + inode. Le proprietaire est le processus (sa table de
descripteurs) : les verrous ne sont pas herites par fork, survivent a exec
et sont liberes a la fermeture de n'importe quel descripteur du meme inode
par ce processus, donc aussi a la sortie. Un conflit F_SETLK renvoie
EAGAIN ; F_GETLK rapporte la plage et le pid du verrou en conflit.
F_SETLKW bloque sur une file d'attente noyau, renvoie EINTR si le thread
est termine (pas de signaux POSIX) et EDEADLK sur un cycle d'attente entre
proprietaires (profondeur bornee a 16). flock(2) (LOCK_SH/EX/UN/NB) est
lie a la description ouverte, partage apres fork/dup, independant des
verrous fcntl comme sous Linux ; une conversion bloquee abandonne d'abord
le verrou courant et aucune detection d'interblocage n'est faite.
flock passe par une commande SYS_FCNTL interne (ALOS_F_FLOCK). Limites :
fichiers reguliers VFS seulement (EINVAL sinon), 4096 enregistrements et
64 attentes simultanees au total (ENOLCK au-dela), ni verrous OFD
(F_OFD_*), ni lockf, ni verrouillage obligatoire. Le test natif
`lock-test` (fleet) verifie avec fork les conflits, le pid F_GETLK, la
liberation au close et a la sortie, EAGAIN/EWOULDBLOCK, le reveil d'un
F_SETLKW au deverrouillage et EDEADLK sur un cycle a deux processus.
Il couvre aussi flock bloquant (conversion SH->EX reveillee par LOCK_UN,
attente reveillee par la sortie du detenteur) et 9 rondes de 8 threads
bloques en F_SETLKW ou flock tues par exit_group : aucun ne revient en
espace utilisateur, les verrous du processus sont liberes et les 72
attentes depassant les 64 emplacements prouvent leur recyclage (une fuite
volontaire d'emplacement fait echouer le test avec ENOLCK). Sans appel
kill utilisateur, seule la terminaison par exit_group est exercee et
EINTR n'est pas observable cote utilisateur. Le test passe sous QEMU
qemu64 (`lock-test: PASS`). LevelDB et SQLite de
Chromium n'ont pas encore ete revalides avec ces verrous sur disque.

Le lot `mincore-memory-vm\serial.log` du dossier parent termine le runtime
fleet qemu64 avec `mincore-test: PASS`, `system-info-test: PASS` et
`vm-suite-complete`. mincore interroge la residence reelle sans provoquer
de faute sur les donnees consultees : sparse/PROT_NONE, ELF/stack/heap
et vecteur de 257 pages sont testes avec compteurs inchanges.
L'API system-memory rapporte la capacite RAM utilisable au boot geree
par PMM, les octets libres allouables et zero swap, pas l'adresse physique
maximale, une capacite DIMM ou un RSS complet. Ce jalon natif ne change
pas la derniere baseline Ninja verifiee de 52 actions en echec ; aucune
cible `//base` complete ni executable Chromium lie/execute n'est etabli.

Le lot suivant a ete integre et controle directement apres interruption des
agents. `frontier-rights-vm\serial.log` passe le runtime fleet sur qemu64 :
readv/writev et FIONREAD, allocations SHM natives, descripteurs read-only et
plafonds mprotect conserves apres split/fork/dup, limites NOFILE/DATA et
nice du thread courant, ldexpf et statistiques du heap libc.
Les chemins legacy shm_map et IPC refusent un descripteur SHM read-only
plutot que de lui rendre des droits d'ecriture. Le transport SCM_RIGHTS
generique n'est pas fourni.

`frontier-rights-max-vm\serial.log` passe aussi le runtime fleet sur max
avec trois executions de complex-cpp-test apres reconstruction de libc++.
`frontier-rights-no-rng-vm\serial.log` verifie l'echec ENOSYS sans device
RNG, sans repli faible. Les getters rlimit exposent NOFILE fixe a 128 et
DATA sans quota configure ; les setters et priorites POSIX generiques
restent ENOTSUP. L'API privee de nice agit reellement sur le thread courant,
sans annoncer de permissions uid/RLIMIT_NICE ni de priority inheritance.
dlopen/dlsym/dladdr echouent explicitement avec ENOTSUP et dlerror :
aucun chargeur dynamique ou renseignement de module statique n'est simule.
Ces resultats natifs ne valident pas encore les backends C++ Base/Perfetto
ni une cible complete ; `out\ninja-frontier-audited.log` est la relance
destinee a mesurer cette nouvelle frontiere.

Cette relance exacte `ninja -C out/alos -k 0 -j 8 base:base` termine avec
13 actions `FAILED` et 22 diagnostics de compilation. Le dernier compteur
affiche est `2037/2038` : il inclut des tentatives en echec et ne mesure
pas un pourcentage de compilation reussie. La baseline preservee de
52 actions reste disponible dans les artefacts de session.
Les causes restantes observees comprennent les signaux de processus,
les credentials Unix, statvfs/groupes, futimes, msync/MADV_FREE et
plusieurs choix de backend Base. L'ID de thread et les metriques malloc
ont ensuite ete corriges vers les APIs natives reelles ; leurs commandes
de compilation isolees passent, mais une nouvelle validation globale
reste necessaire. Aucune cible Base complete, archive finale ni executable
Base lie/execute n'est annonce.

La verification suivante `out\ninja-native-metrics.log` termine avec
9 actions `FAILED`, contre 13 auparavant. Les quatre actions retirees
utilisent maintenant l'ID thread numerique natif, les statistiques du
heap libc dans les reporters malloc, et un refus explicite des credentials
Unix indisponibles ; aucun ucred, SCM_CREDENTIALS ou PID authentifie
n'est invente. Les blocages observes restants sont les trois sources de
processus/signaux, statvfs, groupes, setproctitle, futimes et les operations
msync/MADV_FREE. Ils ne sont pas declares implementes par leurs seules
constantes ou declarations.

La reprise suivante a reproduit ces neuf echecs avant modification.
`fs-attributes-vm` et `msync-fs-vm` passent ensuite le runtime fleet qemu64 ;
`fs-msync-max-vm` passe le meme lot sous max avec trois complex-cpp-test.
statvfs expose les vrais blocs/inodes libres Ext2, l'identifiant de montage
ALOS et la granularite du volume. Les blocs reserves par uid ne sont pas
enforces ; tous les blocs libres restent allouables dans ce profil.
futimes persiste atime/mtime et met ctime a l'heure courante, a la resolution
Ext2 d'une seconde ; les fractions sont tronquees et les dates hors du
format unsigned 32 bits sont refusees avec EOVERFLOW.
Le nom de processus natif est modifiable jusqu'a 31 octets et visible dans
ps ; les titres trop longs echouent, sans modifier argv ni feindre les
semantiques BSD de setproctitle. Base appelle cette API explicitement.
grp.h n'est plus inclus sur ALOS : ses seuls consommateurs dans ce fichier
restent dans le bloc Mac, sans base de groupes native inventee.

msync valide les mappings mmap et SHM legacy et assure la barriere de
coherence pour leurs backings en RAM, sans provoquer de faute sur les pages
consultees. Les changements MAP_PRIVATE ne sont pas ecrits dans le fichier.
L'invalidation d'une copie privee de fichier retourne ENOTSUP. Pour les
fichiers MAP_SHARED, msync reecrit les pages sales recoltees dans tous les
processus qui mappent la plage (MS_INVALIDATE n'a rien a invalider, le cache
etant l'unique copie) ;
la reclamation MADV_FREE n'est toujours pas implementee. `msync-test` verifie
ces limites, les trous, protections, flags, donnees preservees et absence
d'allocation au sync sparse, ainsi qu'un mapping fichier partage entre parent
et enfant forke (ecritures mutuelles, pread/pwrite coherents, msync puis
taille inchangee, MADV_DONTNEED, mincore, statut 135 au-dela de l'EOF,
persistance apres dernier munmap et reouverture, EACCES en O_RDONLY), une copie
MAP_PRIVATE partant du cache partage non synchronise, et un detenteur orphelin
qui garde des pages sales jusqu'a l'arret de la VM pendant que le parent fait
msync et fsync : `test-vm.ps1 -Fleet` relit ensuite ces fichiers sur l'image
disque avec debugfs (`ALOS peer msync/fsync disk persistence PASS`). Avant
correctif, la copie privee voyait l'ancien contenu (sortie 4) et le fichier
fsync restait inchange sur disque ; apres, `msync-test: PASS` sous fleet
qemu64 et les deux fichiers sont persistes. Le processus detenteur reste
endormi dans la VM jusqu'a son arret. mmap-test passe aussi le suite par
defaut et runtime max.
Les mappings externes non identifies comme SHM (y compris ELF/MMIO/framebuffer)
sont refuses avec ENOTSUP : une PTE user presente ne suffit pas a prouver
qu'un backing est de la RAM synchronisable.
La relance globale correspondante est `out\ninja-fs-msync.log` ; aucun
resultat n'etait presume avant sa completion. Elle s'est terminee avec
7 actions `FAILED` ; la verification suivante `out\ninja-fs-page-final.log`
termine avec 5 actions `FAILED`, contre 9 a la reprise. getpagesize expose
la taille de page native et son test a passe dans `fs-msync-page-vm`.
La garde de variable BSD dans l'adaptation de titre a ete corrigee sans
desactiver le warning. `fs-msync-bounds-vm` passe le lot fleet qemu64 avec
le refus des backings externes non identifies au sync.
Les cinq actions restantes sont les trois sources de signaux/processus,
discardable_shared_memory (reclamation MADV_FREE) et file_util_posix.
Le dernier include grp.h inutilise masquait des contrats additionnels :
operations relatives a un FD de repertoire, no-follow, chemins canoniques,
rename, chmod et liens symboliques. Aucun de ces contrats n'est annonce
supporte par une declaration seule. L'archive Base finale et les smokes
restent non lies/non executes.

Le backend processus OS_ALOS est desormais separe des trois implementations
POSIX de launch/process/kill. Il n'installe ni masque de signal ni handler,
et ne decode pas les statuts ALOS avec WIFEXITED/WTERMSIG. Les primitives
privees query/wait/terminate exposent des PID natifs, le statut brut et une
cause native NORMAL/FORCED distincte d'un numero de signal. Wait bloque sur
la wait queue du parent, conserve l'enfant si la copie du resultat echoue
et ne reap qu'apres nettoyage de tous ses threads. Query/terminate sont
limites au processus courant et/ou a ses enfants directs ; aucun privilege
Unix, groupe de processus ou autorisation par uid n'est invente.
`native-process-vm` passe le lot fleet qemu64 avec maintien du waitpid brut,
timeout, terminaison de threads CPU-bound/bloques et rollback EFAULT.
`native-process-max-vm` passe aussi le runtime sous max et trois C++ runs.

Le lanceur Base natif vise les ELF statiques a chemin absolu depuis un
parent mono-thread. Il remappe les FD avec l'algorithme Chromium reel et
utilise un pipe CLOEXEC pour distinguer les erreurs fork/exec. L'environnement
est herite ou explicitement vide ; les overrides, groupes, rlimit setters
et delegates pre-exec sont refuses avec erreur explicite. Stdin est herite
dans ce profil, sans faux /dev/null. Les titres, waits et operations natives
restent isoles pour permettre un futur backend POSIX sans changer l'ABI
brute validee. Le smoke `base-process-smoke.cc` et les trois backends passent
leurs commandes de compilation exactes, mais le smoke n'est pas encore lie
ou execute.

`out\ninja-native-process.log` termine avec deux actions FAILED :
file_util_posix et discardable_shared_memory. Le refus de Purge a ensuite
ete explicite sur ALOS avant toute modification de l'etat partage, avec
ENOTSUP et diagnostic : aucune constante MADV_FREE ni liberation physique
simulee n'est ajoutee. Ce correctif de capacite et son smoke restent a
valider dans la prochaine compilation globale.

`out\ninja-native-process-capabilities.log` a ensuite valide ces selections
et termine avec une seule action FAILED, `file_util_posix.o`. Cela ne
represente pas une seule API manquante : ce fichier exige encore le resolveur
ancre sur un FD (openat/fstatat/unlinkat et no-follow), la canonicalisation,
rename, les permissions et liens symboliques, ainsi que la limite de nom
de composant. La purge partagee reste explicitement indisponible avec erreur,
sans que sa compilation soit presentee comme une reclamation implementee.
Le noyau/libc final du backend processus passe aussi la reconstruction
complete et les regressions dans `native-process-final-vm`.
Le Base process smoke et le smoke de refus de purge sont prepares dans GN,
mais ne sont pas declares lies ou executes ; l'archive finale Base attend
encore la completion du backend filesystem.

Le jalon filesystem suivant a leve cette derniere action :
`out\ninja-file-util-final.log` se termine avec **0 actions FAILED** et
`[1658/1658] AR obj/base/libbase.a`. L'archive thin contient 397 membres
reels, dont les definitions upstream de TimeNow/TimeTicksNow ; sa petite
taille d'index n'est pas celle des objets qu'elle reference.
Le test natif `path-ops-test` et le runtime/fleet qemu64 dans `path-ops-vm`
valident les operations relatives a un FD de repertoire, independantes du
cwd, openat/fstatat/unlinkat et O_NOFOLLOW. realpath valide d'abord la
traversee du filesystem avant de normaliser les composants. Les liens
symboliques Ext4 courts (dans l'inode) et longs (bloc de donnees) sont crees,
lus et suivis (40 liens au plus, ELOOP) ; realpath les resout composant par
composant. rename remplace atomiquement la destination et deplace fichiers
et repertoires entre parents (".." et compteurs de liens mis a jour, cwd des
processus deplaces) ; link/linkat creent des liens physiques. chmod retourne
ENOTSUP sans changer les bits : l'identite et les permissions ne sont pas
encore enforcees. Un repertoire ouvert puis supprime reste accessible
jusqu'a fermeture, sans permettre de nouvelles creations dedans.

La premiere edition de liens du vrai `alos_native:base_smoke` a ensuite
revele des dependances runtime absentes, distinctes de la compilation Base :
protection de pile, ceilf/round/log/exp/frexp/ldexp et CollectStackTrace de
PartitionAlloc. Le wrapper natif emploie directement le ld.lld epingle de
Chromium, sans passer par le g++/CRT Linux de l'hote. Le toolchain est
desormais conserve dans le depot et le script refuse d'ecraser une version
externe divergente.

La libc fournit une garde globale par processus initialisee par getentropy
avant les tableaux preinit/init. Le hook CRT est faible : les anciens
executables non proteges ne demandent pas d'entropie ; les references fortes
des objets proteges extraient le runtime de l'archive. Aucun seed fixe ou
fallback n'est utilise. Une source absente ou une garde nulle termine le
processus avec diagnostic et statut natif 134 avant les constructeurs.
Une corruption de garde termine le groupe de threads sans destructeurs.
Fork copie la garde ; exec en initialise une nouvelle, sans revendication
de canary par thread.

Les six fonctions math requises utilisent les algorithmes binary32/binary64
de musl 1.2.6, notamment les tables/polynomes Arm MIT pour exp/log, avec
les notices conservees et adaptation errno EDOM/ERANGE. Les suites isolees
`base-math-final-vm`, `base-math-final-max-vm` et
`base-math-final-no-rng-vm` passent : zeros signes, subnormaux, NaN/Inf,
points de reference, arrondi dirige x87/SSE et exceptions invalid/divzero ;
constructeurs proteges, fork/corruption et refus d'exec protege sans RNG.
La tentative complete `stack-protector-vm` est restee incomplete apres
`threads-test`. Une nouvelle execution `base-runtime-final-vm` passe ensuite
la suite runtime/fleet complete qemu64, avec les nouveaux tests de math et
de protection de pile ; aucun correctif scheduler/TLS/xstate n'a ete ajoute
pour masquer cette interruption.

`base-smoke-secure-link.log` se termine maintenant par
`[1658/1658] LINK ./base_smoke`, sans action FAILED. readelf confirme un
ELF64 x86-64 EXEC statique, entree 0x400000, segment TLS et aucun interpreteur
dynamique ; nm ne trouve aucun symbole indefini. Le script de liens ALOS
conserve son segment ELF RWE existant : ce jalon n'apporte pas de protection
W^X des segments ELF. L'archive Base conserve ses 397 membres.
Les executions reelles `chromium-base-time-vm` (qemu64) et
`chromium-base-time-max-vm` (max) affichent
`chromium-base-smoke: Time PASS` puis `vm-suite-complete` : le programme
appelle les implementations upstream Time/TimeTicks, attend 20 ms et
verifie leurs contrats. Le runner copie les executables sur un disque de
test separe, ne retire que leurs sections debug dans ces copies et verifie
les octets de staging ; il ne modifie ni les originaux ni disk.img.
Les autres smokes Base processus/IO/atomiques/filesystem restent a valider
individuellement. Ce premier lien et cette execution de vrai Base ne
constituent pas une execution de Chromium, Blink, V8, Ozone ou Mojo.

`chromium-base-five-vm` a ensuite execute cinq smokes reels : Time,
copie atomique (alignements/bornes et lecteur concurrent), comparaisons
de fichiers, traces brutes Base/PartitionAlloc et processus. Ce dernier
valide fork/exec, capture stdout, statut brut 37, timeout/terminaison et
refus d'une option de groupe de processus ; aucune emulation de signaux
POSIX n'est ajoutee. La relance globale de `ninja-base-native-final.log`
compile toujours Base sans FAILED, puis le groupe de smokes rencontre
deux echecs de lien : discardable et IO. Ils revelent les fonctions du
backend thread ALOS manquantes, floor/ceil et le lecteur ELF generique.

Les fonctions mathematiques sont maintenant regroupees dans
`src/userland/libm/libm.a`, compilee avec Clang
`--target=x86_64-unknown-none-elf -ffreestanding -nostdinc -fno-builtin`.
Le header public est `libm/include/math.h` ; le header libc existant le
redirige. Les anciens helpers float/x87, y compris frexpl utilise par
printf, ont ete deplaces, sans definitions doubles dans libc.a.
Les liens userland utilisent un groupe libc/libm et le toolchain Chromium
lie explicitement l'archive cible. Les smokes declarent aussi les archives
runtime comme entrees GN pour qu'une modification provoque une relance.
Les notices musl/Arm sont conservees dans les sources et
`src/userland/libm/COPYRIGHT.musl`.

L'audit nm des objets Base/Abseil generes trouve ceil, ceilf, exp, floor,
frexp/frexpl, ldexp/ldexpf/ldexpl, log, round et pow. floor/ceil musl et
ldexpl sur le scalbnl x87 natif sont ajoutes aux routines deja utilisees.
pow apparait dans des objets mais n'est pas encore exige par les liens
smoke observes ; aucune approximation ni support general de libm n'est
revendique. sqrt/trunc/fmod binary64 ne sont pas ajoutes sans demande
effective ; fmodl est le helper x87 preexistant.
`libm-runtime-qemu64-vm` passe la reconstruction et la suite runtime/fleet
complete, notamment floor/ceil positifs/negatifs, zeros signes, subnormaux,
NaN/Inf et arrondi dirige, puis les tests CRT, libc, pthread et processus.
`libm-runtime-max-vm` passe aussi la suite complete avec trois executions
de complex-cpp-test relie a libc/libm/libc++ cibles, et
`libm-runtime-no-rng-vm` passe le runtime/fleet en absence de RNG, y compris
le refus de demarrage de l'executable protege.

Le backend `platform_thread_alos.cc` utilise les cinq classes existantes
du scheduler via alos_thread_set_nice : background 19, utility 10, default 0,
display-critical -5 et interactive -10. Il ne compile pas le backend Linux
et n'utilise ni uid/RLIMIT_NICE ni setpriority POSIX, toujours ENOTSUP.
Realtime audio est refuse lors de creation et de changement de type.
Le type Base en TLS n'est mis a jour qu'apres un changement natif reussi ;
les erreurs d'attributs pthread sont aussi propagees avant creation.
Les noms restent les metadonnees du gestionnaire de noms Base, sans
pretendre renommer le thread dans le noyau. La pile utilisateur par defaut
est au moins 2 MiB via les attributs pthread reels ; TLS/xstate et nettoyage
restent ceux du noyau et du trampoline pthread/CRT existants.

`ninja-libm-native-thread.log` leve les dependances thread et math de
discardable/IO : sept executables smoke sont lies, dont thread et
discardable. Il reste un echec de lien IO, avec trois fonctions de lecture
ELF (ReadElfBuildId, GetRelocationOffset, GetElfProgramHeaders).
Le lecteur concerne est un parseur upstream de buffers ELF entierement
mappes, pas un backend Linux de chargement. Son integration GN et les types
ELF64 Dyn/Nhdr sont prepares, avec un smoke de notes/build-id en memoire ;
dladdr et la decouverte de modules charges restent explicitement ENOTSUP.
`ninja-libm-elf-final.log` confirme ensuite la commande exacte
`ninja -C out/alos -k 0 -j 8 base:base` avec 0 actions FAILED, puis
`alos_native:all` avec les neuf editions de liens reussies. GN produit
maintenant 1890 targets (deux nouveaux smokes par rapport aux 1888).
L'archive Base contient 399 membres apres ajout du backend thread et du
lecteur ELF. Les neuf ELF sont statiques, sans interpreteur ni section
DYNAMIC et sans symbole indefini ; aucun CRT/libc/libm hote n'est lie.

`chromium-base-nine-vm` et `chromium-base-nine-max-vm` passent le lot
complet sous ALOS qemu64/max, avec tous les marqueurs et vm-suite-complete.
Le smoke thread verifie les cinq valeurs de nice natives, la preservation
du type/nice apres refus realtime, creation/join, nom Base, pile reelle
d'au moins 2 MiB et refus EINVAL d'une pile invalide avant demarrage.
Le smoke ELF verifie tailles ABI, en-tetes, relocation, build-id GNU
majuscules/minuscules sur un buffer valide, magic invalide et dladdr
explicitement indisponible. Il ne decouvre pas les modules de l'executable.
Le smoke discardable verifie que Purge refuse ENOTSUP sans perdre la
residence ni le contenu. Le smoke IO execute les assertions upstream/
natives de surveillance de FD, rearmement/cancellation, boucles imbriquees,
taches differees et reveils inter-thread. Les smokes Time, atomique,
comparaisons de fichiers, traces brutes et processus restent PASS.

La tentative precedente `chromium-base-seven-vm` a expire pendant les
comparaisons de fichiers, sans assertion FAIL ni fin de lot ; elle n'est
pas presentee comme une validation. Le lot final est relance sans build
concurrent avec un delai runner plus large, sans supprimer les assertions
ni modifier les deadlines internes des tests.
Aucune erreur de compilation/lien ne reste dans ce groupe de neuf smokes.
Cela ne valide pas base_unittests, l'ensemble des APIs Base, les signaux,
la decouverte de modules, les garanties realtime ou une libm complete.
Les besoins navigateur au-dela de ces smokes (connexion TCP/DNS complete,
Ozone, Blink, V8 et integration multiprocessus du navigateur) restent des
jalons distincts non demontres.

Le transport local a ensuite franchi un jalon reel. ALOS fournit maintenant
des paires AF_UNIX SOCK_STREAM anonymes, sendmsg/recvmsg, SCM_RIGHTS,
CLOEXEC/non-bloquant, EOF/HUP/EPIPE et attente poll multi-source, en reutilisant
les files IPC bornees sans presenter l'ancien protocole IPC nomme comme Unix.
Le test natif `unix-socket-test` couvre notamment le transfert d'un backing
SHM entre processus, le partage d'offset de fichier, les erreurs EMFILE,
la troncature de controle, le refus de cycles de droits et la liberation
iterative d'une chaine acyclique de 128 transferts.

Le 2026-10-01, apres ajout du chemin epoll natif, les suites
`test-vm.ps1 -Fleet -Cpu qemu64` et `-Cpu max` terminent avec
`ALOS VM suite PASS`, y compris `epoll-test: PASS`. La suite
`test-vm.ps1 -DnsOnly -Cpu qemu64` termine egalement PASS avec le resolver
getaddrinfo/DNS reel.

La compilation Chromium locale sur le checkout epingle 140.0.7339.80 confirme
zero erreur pour `base:base`, 89 actions reussies pour `alos_native:all`,
et 94 actions reussies jusqu'au LINK final de
`alos_mojo:mojo_ipcz_smoke`. Ces resultats ne constituent pas encore un build
du navigateur complet ni une validation de Blink/V8/Ozone.

Le smoke `mojo_ipcz_smoke` utilise le chemin Chromium default-ipcz reel :
le parent lance un enfant, transmet l'endpoint de plateforme, envoie une
invitation et un message contenant un SharedBufferHandle de 4096 octets.
L'enfant mappe le buffer, modifie un octet, renvoie un acquittement puis attend
la confirmation finale ; le parent observe la modification avant la fermeture
du pair. Les marqueurs parent/enfant et la sortie PASS ont ete observes sous
ALOS. Ce jalon ne valide pas les sockets Unix nommes, les credentials de pair,
la sandbox, l'ensemble des tests Mojo ni un navigateur Chromium complet.

Le front reseau actif est maintenant en cours : le noyau possede un chemin
SYN sortant natif et un etat SYN_SENT exploite par connect(), avec completion
par poll/SO_ERROR pour les sockets non bloquants. Ce chemin doit encore etre
revalide dans la flotte QEMU et ne doit pas etre presente comme fournissant
des retransmissions/temporisations TCP completes. Le resolver libc getaddrinfo dispose maintenant d'un chemin IPv4 A vers le
resolver DNS ALOS via un syscall dedie. Les chemins numeriques et
localhost restent locaux a la libc. Le mode optionnel test-vm.ps1 -DnsOnly
execute inet-test --dns contre example.com sans rendre la flotte deterministe
dependante d'un DNS externe.
IPv6, services nommes et resolution inverse POSIX complete restent hors profil.

Sockets UDP natifs : Chromium journalisait `Unknown error 93 mapped to
net::ERR_FAILED` car `socket(AF_INET, SOCK_DGRAM)` renvoyait
EPROTONOSUPPORT. Le noyau fournit maintenant des sockets datagrammes
(`src/net/l4/udp_socket.c`) branches sur la couche UDP existante :
bind explicite ou ephemere (49152-65535 ; les ports 68 et 12345 du DHCP et
du resolver noyau restent reserves, EADDRINUSE), connect (pair par defaut,
filtre de reception, adresse locale choisie sans emettre de paquet, ce qui
sert au tri d'adresses de Chromium) et deconnexion AF_UNSPEC,
send/sendto/sendmsg/write(v), recv/recvfrom/recvmsg/read(v) avec adresse
source, MSG_PEEK/MSG_DONTWAIT/MSG_TRUNC, FIONREAD, getsockname/getpeername,
blocage sur wait queue, poll et epoll. Les nouvelles operations ABI
ALOS_SOCKET_SENDTO/RECVFROM portent un `alos_socket_message` a un seul
vecteur. Limites assumees : file de reception bornee a 16 datagrammes
(excedent perdu), charge utile maximale 1472 octets (DF, pas de
fragmentation, EMSGSIZE au-dela), livraison locale limitee a 127/8 et a
l'adresse de l'interface, broadcast (EACCES), multicast (EOPNOTSUPP) et
toutes les options setsockopt (ENOPROTOOPT) non pris en charge, pas
d'erreurs ICMP remontees, echec ARP signale par EHOSTUNREACH apres une
attente bornee. `udp-test` (flotte deterministe) couvre ces chemins sans
DNS externe ; `udp-test --dns` (mode -DnsOnly) envoie une requete A a
10.0.2.3:53. Le 2026-10-02, dans une copie isolee, `udp-test: PASS`,
`udp-test: DNS PASS` et les suites par defaut, -Runtime et -DnsOnly
passent sous qemu64 ; dans cet instantane, la flotte s'arretait sur des
echecs preexistants identiques avec et sans ce changement (base-math-test,
native-compat-test, unix-socket-test ligne 179, pipe-test EMFILE).
### Bindings C++ Mojo generes : premier appel type natif

Le 2026-10-01, `mojo-current-next-vm` revalide le binaire ipcz reconstruit
par l'utilisateur avant d'ouvrir le jalon des bindings. Le graphe upstream
des bindings chargeait aussi des targets JavaScript demandant `v8/gni/v8.gni`.
Le profil opt-in `build-chromium.ps1 -MojoBindings` active
`alos_mojom_cpp_only=true` : generation C++ uniquement, sans Java/JS/TS,
sans compiler V8, Blink ou un navigateur. Le profil par defaut reste inchange.
Les typemaps natifs, les sources de validation et les assertions upstream
restent actifs ; aucune API kernel/libc ni faux support POSIX n'est ajoute.

La compilation du vrai target `mojo/public/cpp/bindings:bindings` termine
avec 77 actions reussies jusqu'a `AR .../libbindings.a`. Le nouveau
`alos_mojo:mojo_bindings_smoke` utilise `echo.mojom`, genere par les outils
upstream, et les vrais `mojo::Remote` / `mojo::Receiver` sur default-ipcz.
GN genere 2114 targets depuis 415 fichiers. Le dernier build
`ninja-mojo-typed-final.log` termine par `LINK ./mojo_bindings_smoke`, sans
FAILED. L'archive bindings contient 28 membres ; le smoke est un ELF64
x86-64 EXEC statique, entree 0x400000, sans symboles indefinis, interpreteur
ou segment DYNAMIC. La relance exacte `base:base` repond no work to do.

`mojo-typed-qemu64-vm` et `mojo-typed-max-vm` terminent PASS avec
`chromium-mojo-bindings-smoke: child typed request PASS`,
`chromium-mojo-bindings-smoke: PASS (generated C++, default ipcz)` et
`vm-suite-complete`. Le parent lance l'enfant avant de creer des threads,
envoie une invitation et appelle Exchange avec une chaine et un handle de
buffer partage de 4096 octets. L'enfant verifie la requete, mappe le buffer,
modifie l'octet 19 de 73 a 91 et repond avec une chaine et la valeur 91.
Le parent verifie le callback et la coherence de son mapping, attend Finish,
ferme son Remote ; l'enfant observe la deconnexion puis sort avec statut 0.

Reproduction avec le profil libc++ localise valide :

```powershell
.\ports\chromium\scripts\build-chromium.ps1 `
  -ChromiumDirectory $Chromium -LibcxxDirectory $Libcxx `
  -MojoBindings -Targets alos_mojo:mojo_bindings_smoke -KeepGoing -Jobs 8
.\ports\chromium\scripts\test-vm.ps1 -SkipBuild -MojoBindings `
  -MojoSmokePath "$Chromium\out\alos\mojo_bindings_smoke" -Cpu qemu64
```

Les nouveaux fichiers du graphe ont ete disponibles dans le checkout
Chromium enrichi de cette machine. Ce resultat ne prouve pas que le fetch
sparse minimal fournit deja toutes les dependances du generateur.
Les suites kernel/runtime ne sont pas refaites pour ce jalon C++ uniquement.
Cela ne valide ni l'ensemble des bindings/tests Mojo, ni les interfaces du
navigateur, ni JavaScript/V8, les sockets nommes ou les credentials de pair.

### Closure library et relance ciblee du 2026-10-01

Le checkout externe `C:\Users\dacru\Documents\Codex\2026-09-30\c\work\chromium-140.0.7339.80`
a ete repasse par le workflow existant, sans regeneration destructive :

```powershell
.\ports\chromium\scripts\fetch-chromium.ps1 `
  -ChromiumDirectory C:\Users\dacru\Documents\Codex\2026-09-30\c\work\chromium-140.0.7339.80 `
  -SkipPatch
```

Le sparse-checkout contient maintenant `third_party/google-closure-library` et
le fichier requis
`third_party/google-closure-library/closure/goog/array/array.js` est present.
La commande a toutefois signale que des chemins Chromium suivis et deja
modifies ont ete conserves hors des patterns sparse ; aucun fichier du depot
ALOS n'a ete regenere. Le profil GN cible a ensuite ete regenere et compile :

```powershell
.\ports\chromium\scripts\build-chromium.ps1 `
  -ChromiumDirectory C:\Users\dacru\Documents\Codex\2026-09-30\c\work\chromium-140.0.7339.80 `
  -LibcxxDirectory C:\Users\dacru\Documents\Codex\2026-09-30\c\work\alos-libcxx `
  -Targets base:base -Jobs 8
```

GN a produit 1880 targets depuis 376 fichiers. Ninja a termine les 71 actions
de `base:base`, dont l'archive `out/alos/obj/base/libbase.a`, sans `FAILED`.
Cela leve le blocage immediat du fichier Closure pour ce profil et ce checkout,
mais ne constitue pas un build du graphe complet : aucun navigateur, Blink, V8
ou backend Ozone n'est construit ou execute. Les dependances et services
runtime necessaires a ces niveaux restent les bloqueurs racine.

### Plateforme Ozone ALOS out-of-tree

Le port dispose maintenant d'une vraie plateforme Ozone externe sous
`ports/chromium/ozone/`, chargee par le mecanisme upstream
`ozone_extra_path = "//alos_native/ozone/ozone_extra.gni"` avec
`ozone_platform = "alos"` et `ozone_auto_platforms = false`. Le script
`build-chromium.ps1 -OzoneProbe` stage ces sources dans le checkout externe et
cible par defaut `//alos_native/ozone:ozone_interface_probe`.

Le backend implemente `CreateOzonePlatformAlos`, `PlatformWindow`,
`PlatformScreen` et `SurfaceFactoryOzone` en logiciel uniquement. Les fenetres
viennent de `libgui`; les canvases enveloppent les pixels ARGB SHM via Skia et
publient les dommages avec `gui_present`. Il n'y a pas de GL, Vulkan, pixmaps
natifs, delegate d'affichage natif ni redimensionnement client garanti :
ces chemins retournent `nullptr`, `false` ou `NOTIMPLEMENTED()` au lieu de
simuler un succes. `libgui` n'est pas thread-safe : la file d'evenements,
les reponses `WINDOW_CREATED` et le remappage de surface au resize partagent
un etat global. Les evenements sont donc lus sur le thread UI : le noyau rend
les extremites IPC pollables (`POLLIN` si un message est en file ou une
connexion en attente sur un listener, `POLLOUT` si la file du pair a de la
place, `POLLHUP` apres fermeture du pair, aussi via epoll), `libgui`
expose `gui_connection_fd()` et `AlosPlatformEventSource` surveille ce
descripteur avec `CurrentUIThread::WatchFileDescriptor` sur la pompe
`MessagePumpAlos`, puis draine `gui_poll_event` par lots bornes. Aucun
thread `libgui` separe n'est cree. `ipc-poll-test` couvre listener,
lecture, ecriture, reveil d'un poll bloque, epoll et `POLLHUP`.

Commandes executees sans lancer QEMU :

```powershell
.\ports\chromium\scripts\build-chromium.ps1 `
  -ChromiumDirectory C:\Users\dacru\Documents\Codex\2026-09-30\c\work\chromium-140.0.7339.80 `
  -LibcxxDirectory C:\Users\dacru\Documents\Codex\2026-09-30\c\work\alos-libcxx `
  -OzoneProbe -GenOnly

.\ports\chromium\scripts\build-chromium.ps1 `
  -ChromiumDirectory C:\Users\dacru\Documents\Codex\2026-09-30\c\work\chromium-140.0.7339.80 `
  -LibcxxDirectory C:\Users\dacru\Documents\Codex\2026-09-30\c\work\alos-libcxx `
  -OzoneProbe -Targets @('alos_native/ozone:ozone_interface_probe','ui/ozone:ozone') `
  -KeepGoing -Jobs 8
```

GN resout le graphe avec `//alos_native/ozone:alos` comme dependance Ozone
externe. Ninja atteint la compilation reelle de Skia/Chromium, mais aucun ELF
du probe n'est encore lie : la libc/libm ALOS expose seulement les variantes
`double` alors que Skia utilise aussi `floorf`, `truncf`, `roundf`, `fmaf` et
`lrintf`. Le build a egalement revele que Skia classait un OS inconnu comme
macOS ; le patch `skia-alos-features.patch` force `__ALOS__` sur le chemin
Unix/POSIX qui utilise les semaphores C. Ce jalon ne prouve donc toujours pas
un rendu Chromium, Blink, V8 ou content_shell sous ALOS.

### Seam V8 OS_ALOS et sonde `v8_libbase` du 2026-10-01

Le checkout externe ne contenait pas V8 (`v8/` etait le placeholder vide de
DEPS). `fetch-chromium.ps1 -WithV8` recupere maintenant V8 14.0.365.4
(`v8_revision` `fdb12b460f148895f6af2ff0e0d870ff8889f154`) en clone superficiel
blob-filtre, avec un sparse non-cone limite aux sources/outils et aux seuls
`BUILD.gn`/`.gni` de `test/` que charge `//v8:gn_all`. La branche ALOS du
`BUILD.gn` racine n'importe pas `//v8` : le profil par defaut est inchange.

Le seul seam V8 clairement requis et sur est
`ports/chromium/patches/v8-alos-os-detection.patch` : `include/v8config.h`
ne reconnaissait pas `__ALOS__` (defini par `//build/toolchain/alos`), donc ni
`V8_OS_POSIX` ni `V8_OS_STRING`. Le patch ajoute, sur le modele des autres OS,
`V8_OS_ALOS`, `V8_OS_POSIX` et `V8_OS_STRING "alos"`. Il n'ajoute aucun stub,
ne desactive ni JIT, ni WebAssembly, ni sandbox V8.

```powershell
.\ports\chromium\scripts\build-chromium.ps1 `
  -ChromiumDirectory C:\Users\dacru\Documents\Codex\2026-09-30\c\work\chromium-140.0.7339.80 `
  -LibcxxDirectory C:\Users\dacru\Documents\Codex\2026-09-30\c\work\alos-libcxx `
  -V8Probe -KeepGoing
```

`-V8Probe` applique le patch, ecrit `out/alos-v8` (le profil `out/alos` n'est
pas touche), ajoute `v8_enable_temporal_support = false` car Temporal exige des
crates Rust absentes du profil (`enable_rust = false`), puis genere avec
`--root-target=//v8:v8_libbase` et compile uniquement `v8:v8_libbase`.
GN produit 2437 targets depuis 417 fichiers. Avec le patch, 24 objets de
`v8_libbase` compilent (dont `cpu`, `ieee754`, `dtoa`, `condition-variable`,
`once`, `region-allocator`, `random-number-generator`) ainsi que
`libm/sincostab.o` ; 16 objets echouent sur des manques reels de la libc/libm
ALOS, non contournes :

- `<semaphore.h>`/`sem_t` : les semaphores POSIX non nommes prives sont
  maintenant fournis et couverts par `semaphore-test`; `pshared` et les
  semaphores nommes restent non implementes.
- `platform-posix.cc` peut utiliser `getrusage(RUSAGE_SELF)` pour `ru_utime`
  et `ru_maxrss`, ainsi que `tmpfile()` ; `RUSAGE_CHILDREN` reste rejete.
- `<signal.h>` absent : `platform-posix.cc` l'inclut et utilise `sigaltstack`
  et `SIGSTKSZ`. ALOS n'a pas de signaux ; il ne faut pas fournir un en-tete
  factice qui pretendrait le contraire.
- `sysconf(_SC_NPROCESSORS_ONLN)` et `_SC_PHYS_PAGES` non definis
  (`sys-info.cc`) : seuls `_SC_PAGESIZE` et `_SC_NPROCESSORS_CONF` existaient.
  (Historique : ces constantes existent desormais ; ONLN/CONF suivent les CPU
  ordonnances/detectes, voir `docs/SMP.md`.)
- `fabs`/`copysign` non declares par la libm ALOS (`v8/third_party/glibc`,
  utilise par `V8_USE_LIBM_TRIG_FUNCTIONS`) ; plus largement, V8 exige une
  libm C99 double complete.

Bloqueurs suivants connus mais non encore atteints : le `BUILD.gn` de V8 ne
selectionne pour ALOS ni `platform-<os>.cc` ni `stack_trace_*.cc`
(`OS::GetSharedLibraryAddresses`, `SignalCodeMovingGC`,
`CreateTimezoneCache`, `GetStackStart`, etc. resteraient non definis au link),
le gestionnaire de traps WebAssembly et le profiler reposent sur des signaux,
et `mksnapshot`/`torque` doivent encore etre construits pour l'hote. Aucun
objet V8 n'est lie ni execute : ce jalon n'etablit pas V8 comme cible ALOS.

#### Build V8 complet `out/alos-v8full` (passe 4)

`ninja -k 0` sur le graphe V8 complet : 41 echecs sur 3133 actions. Causes
regroupees et traitement :

- Toolchain hote `clang_x64` : sans `V8_HAVE_TARGET_OS`, `v8config.h`
  retombait sur l'OS hote et definissait `V8_TARGET_OS_LINUX` vide, cassant
  les `#if V8_TARGET_OS_LINUX`. `v8-alos-os-detection.patch` et
  `v8-alos-platform.patch` ajoutent `V8_TARGET_OS_ALOS` (defines GN
  `V8_HAVE_TARGET_OS`/`V8_TARGET_OS_ALOS` quand `target_os == "alos"`,
  `V8_TARGET_OS_STRING "alos"`). Aucun chemin Linux n'est reutilise.
- `libsampler` : `v8-alos-no-signals.patch` exclut ALOS de `USE_SIGNALS`.
  Le `DoSample` ALOS n'enregistre aucun echantillon : le noyau ne fournit
  pas de capture de registres inter-threads, donc le profiler CPU de V8 ne
  recoit aucun echantillon. C'est une limite declaree, pas un echantillonnage.
- libc : `setvbuf`/`setbuf`, `BUFSIZ`, `_IOFBF`/`_IOLBF`/`_IONBF` (flux
  non bufferises, modes valides acceptes, EINVAL/EBADF sinon) ;
  `UINT8_MAX`/`UINT16_MAX` de type `int` et `INT32_MIN` sans debordement
  (`-Wsign-compare` dans `regexp-compiler.h`).
- `third_party/dragonbox` ajoute a `fetch-chromium.ps1`.
- libm C99 complete : import musl 1.2.6 (voir `libm-complete-test`).
- Le blocage libc++ est leve : avec `alos-libcxx-21`, `simd.o`
  (`std::atomic_ref`) et `turbofan-graph-visualizer.o`
  (`std::ofstream`/`ifstream`) compilent dans `out/alos-v8full`.
  Les prochains echecs attendus concernent le reste du graphe V8 et les
  outils hote, pas ces deux APIs.

Le `.ninja_deps` de ce repertoire s'est corrompu (segfault de ninja 1.11.1
au chargement) ; il a ete deplace hors de l'arbre. Regenerer avec
`--root-target=//v8:gn_all`, sinon les cibles `mksnapshot`/`torque` hote
sont absentes du graphe. Les outils hote ne sont pas encore construits.

### Cible Rust ALOS et smoke natif du 2026-10-01

Chromium 140 requiert Rust pour Blink/Skia. Le profil ALOS garde `enable_rust = false`
par defaut, mais `build-chromium.ps1 -Rust` ecrit un profil isole `out/alos-rust`
avec `enable_rust = true` et construit `//alos_rust:rust_smoke`. Le patch
`chromium-alos-rust-target.patch` ajoute un target Rust JSON
`x86_64-unknown-alos` (`target_os="alos"`, ELF statique, panic abort,
TLS ELF `local-exec`) et force `RUST_TARGET_PATH` pour rustc et les build scripts.
Le `std` est construit depuis les sources du toolchain Chromium 1.89.0-dev ; il
utilise le PAL `unsupported` pour les operations OS non portees, un allocateur
`System` branche sur la libc ALOS (`malloc`/`free`/`posix_memalign`) et
`getentropy` pour le hasard. `std::fs`, `std::net`, `std::process` et
`std::thread::spawn` restent donc non supportes au lieu de simuler un succes.
Les destructeurs TLS Rust ne sont pas encore raccordes a la fin de thread ALOS.

Validation observee :

```powershell
.\ports\chromium\scripts\build-chromium.ps1 `
  -ChromiumDirectory C:\Users\dacru\Documents\Codex\2026-09-30\c\work\chromium-140.0.7339.80 `
  -LibcxxDirectory C:\Users\dacru\Documents\Codex\2026-09-30\c\work\alos-libcxx `
  -Rust -Jobs 8
.\ports\chromium\scripts\test-vm.ps1 -SkipBuild `
  -RustSmokePath C:\Users\dacru\Documents\Codex\2026-09-30\c\work\chromium-140.0.7339.80\out\alos-rust\rust_smoke `
  -BaseSmokeOnly -OutputDirectory C:\Projets\alos\artifacts-rust-vm
```

Ninja a lie `out/alos-rust/rust_smoke`. En QEMU avec disque isole, le log serie
`C:\Projets\alos\artifacts-rust-vm\serial.log` contient :

```text
chromium-rust-smoke: PASS a=45 b=99 main=33
vm-suite-complete
```

Le smoke exerce `Vec`, `String` et un `thread_local!` Rust depuis deux pthreads
natifs ALOS plus le thread principal.

### Build V8 `out/alos-v8full` (passe 5, 2026-11-23)

`ninja -k 0 v8:v8 v8:run_mksnapshot_default` : passage de 41 echecs a 0 echec
(2646 actions du graphe hote + cible, puis 8 actions de reprise). Le dernier
manque etait le checkout `third_party/fast_float/src` (`conversions.cc` ne
trouvait pas `fast_float.h`) ; il est ajoute a `fetch-chromium.ps1` a la
revision de la DEPS Chromium 140 (`cb1d42aa...`).

Observe : les outils hote `clang_x64/torque` et `clang_x64/mksnapshot` sont
construits, `snapshot_blob.bin` et `gen/v8/embedded.S` sont generes, et
`libv8_libbase.a`/`libv8_libplatform.a` existent pour la cible ALOS.

Limites : `v8:gn_all` n'est pas construit (ses fuzzers exigent des sources
absentes du checkout partiel, ce qui n'est pas un manque ALOS). Rien n'est lie
en executable ALOS ni execute sous QEMU ; `snapshot_blob.bin` est produit par
l'outil hote. Ce jalon ne prouve donc ni execution de V8, ni JIT, ni WebAssembly
sur ALOS. Etape suivante : lier un `d8`/shell V8 minimal et le lancer sous
QEMU (`test-vm.ps1`), en traitant les symboles libc/noyau manquants au link.

#### Premier lancement de V8 sous QEMU : `v8_hello_world` (2026-11-23)

`ninja v8:v8_hello_world` lie un executable statique (ELF, 307 Mo avec debug,
45 Mo strippe) sans symbole non resolu. Il est lance sous QEMU par
`test-vm.ps1 -V8SmokePath <v8_hello_world> -BaseSmokeOnly` (disque de test de
160 Mo, `snapshot_blob.bin` copie a la racine). Ce n'est **pas** un succes :
le sample n'imprime pas `Hello, World!`. Les blocages successifs, en ordre :

1. `OS::SetDataReadOnly(&v8_flags)` appelait `mprotect` sur l'image ELF
   statique, rejete par ALOS (EINVAL). Corrige dans le noyau : `vm_mprotect`
   accepte desormais R/W/NONE sur des pages presentes de l'image
   `[0x400000, heap_start)` ; `PROT_EXEC` y est refuse (EACCES) car l'image
   n'est pas un mapping suivi. Couvert par `mmap-test: image-mprotect PASS`
   (suite VM complete verte, `qemu64`).
2. Snapshot V8 externe introuvable : sans `snapshot_blob.bin` a cote du
   cwd, V8 s'arrete (`Failed to deserialize the V8 snapshot blob`). Le
   harnais le fournit maintenant.
3. **Bloquant actuel :** V8 reserve son code range en RWX
   (`mprotect(0x1201C0000, 0x1FFC0000, RWX)`, `code-range.cc`), ce que le
   contrat ALOS rejette volontairement (EACCES). Il faut choisir : un build V8
   sans JIT (`v8_enable_lite_mode`, sans WebAssembly ni TurboFan), ou une
   politique W^X cote ALOS permettant a V8 de basculer RW<->RX. Aucun des deux
   n'est fait ; RWX n'a pas ete autorise.

Observe aussi : l'abort V8 (`FATAL`) se termine par une faute de page sur
`0x7FFFFFFFE000` (sommet de pile), probablement dans la collecte de pile
brute ; non investigue.

#### W^X et code range V8 (2026-11-24)

Le noyau ALOS accepte deja le cycle W^X par page : mapping RW, ecriture du
code machine, `mprotect` RX, appel, retour RW. `mmap-test: wx-code PASS`
(suite VM verte, `qemu64`) le couvre, avec RWX refuse pour `mmap` et
`mprotect`.

V8 14.0 (Chromium 140) n'offre pas de mode equivalent sur Linux/x64 : il
n'existe plus de `--write-protect-code-memory` ; le code range est reserve puis
recommite en `kReadWriteExecute` (`code-range.cc`, `memory-allocator.cc`), et
`RwxMemoryWriteScope` n'agit qu'avec pthread-JIT-write-protect (Apple), BeCore
ou `ThreadIsolation` (cles memoire x86 pkeys, absentes d'ALOS). Seul `jitless`
passe les pages de code en RW. Faire basculer RW<->RX par page imposerait de
patcher tous les sites d'ecriture du code (compilateurs, Sparkplug, deopt,
patching, embedded blob) ; ce n'est pas un reglage ni un petit patch, et rien
n'est fait a ce stade. `v8_hello_world` complet reste donc bloque sur le
`mprotect` RWX du code range.

#### Politique `MAP_JIT` bornee pour le JIT de V8 (2026-11-24)

Constat : V8 14 exige un code range RWX (voir ci-dessus) ; aucun reglage ne le
fait passer en RW<->RX. Le contrat general d'ALOS reste *RWX refuse*. Exception
minimale, validee par le proprietaire du projet :

- `MAP_JIT` (`0x800000`, `src/include/mman.h`) n'est accepte que pour un
  mapping **anonyme prive** (EINVAL pour SHM, fichier ou `MAP_SHARED`).
- Seuls les mappings `MAP_JIT` peuvent etre ou devenir RWX, par `mmap` comme
  par `mprotect` ; tout autre mapping, l'image ELF et le tas restent refuses
  (EACCES). Les regions `MAP_JIT` ne fusionnent pas avec les autres.
- Plafond par processus : `ALOS_JIT_MAX_BYTES` = 1 Gio de regions `MAP_JIT`
  (reservations PROT_NONE comprises), ENOMEM au-dela. Pas d'heritage par
  `execve` ; `fork` partage la region en copy-on-write comme tout mapping prive.
- Chaque creation est journalisee (`KLOG_INFO`, refus de plafond en `WARN`).
- Impact securite : un processus qui obtient une region `MAP_JIT` peut y
  ecrire puis executer du code arbitraire (c'est le but d'un JIT) ; W^X n'y est
  plus impose par le noyau. Le risque est confine a ces regions, bornees en
  taille, mais tout programme peut demander `MAP_JIT` (pas de capacite par
  processus, pas d'ASLR ni de sandbox) : une capacite reste a ajouter.
- Cote V8 : `v8-alos-map-jit.patch` (`platform-posix.cc`, `page-allocator.cc`)
  passe `MAP_JIT` pour la reservation du code range (`kNoAccessWillJitLater`,
  que `PageAllocator` retrogradait en `kNoAccess` hors Apple) et pour les
  mappings `kReadWriteExecute` directs, uniquement.

Verifie : `mmap-test: wx-code PASS` et `jit-policy PASS` (RWX sans `MAP_JIT`
refuse, combinaisons invalides, RWX dans une reservation PROT_NONE puis appel,
voisin non JIT refuse, fork, execve sans heritage, plafond 1 Gio), suite VM
complete verte en `qemu64`.

**Resultat observe :** `v8_hello_world` complet (JIT, `out/alos-v8full`,
snapshot externe a la racine) imprime `Hello, World!` sous QEMU
(`test-vm.ps1 -V8SmokePath ... -BaseSmokeOnly`, `qemu64`, 160 Mo de disque) et
la suite se termine (`vm-suite-complete`). Le code range de 512 Mo est reserve
en `MAP_JIT`. Non verifie : `max` (XSAVE/AVX), charge JIT soutenue (TurboFan,
Sparkplug), WebAssembly, `d8` et Blink ; ce n'est pas un navigateur.

#### Shell V8 et charge JIT sous QEMU (2026-11-24)

`d8` n'est pas portable en l'etat : `d8.cc` inclut `<signal.h>` et
`d8-posix.cc` `<netinet/ip.h>` (processus, sockets, signaux), absents d'ALOS ;
aucun stub n'a ete ajoute. A la place, `v8_shell` (`v8/samples/shell.cc`,
sample officiel : `-e`, fichiers, `print`, `load`, `read`, `quit`) est lie pour
ALOS via `v8-alos-shell.patch` (cible `want_v8_shell` sur la toolchain ALOS) ;
`ninja v8:v8_shell` avec `gn gen --root-target=//v8:v8_shell`. Pas de timers
ni de boucle d'evenements : ce n'est pas Node ni le shell Blink.

Harnais : `test-vm.ps1 -V8SmokePath .../v8_shell -V8Script <fichier.js>
[-V8Flags "..."] [-V8Marker "..."]` copie le script en `/test.js` et lance
`v8-shell <flags> /test.js`.

Observe : `ports/chromium/tests/v8-jit-stress.js` (fib, boucles chaudes, Float64Array, chaines,
Map) imprime `v8-jit-stress: PASS sum=1506031792`, valeur identique a celle
d'un moteur V8 hote, sous `qemu64` **et** `-Cpu max`. Avec `--trace-opt`, V8
journalise 4 optimisations TurboFan (`mix`, `hot` OSR, `typed` OSR, ...) :
TurboFan et le tier-up OSR s'executent sur ALOS dans les deux profils CPU.
`--always-sparkplug` est accepte sans erreur, mais ce trace n'enregistre pas
Sparkplug : son execution n'est pas demontree. Non couverts : WebAssembly (non execute ; le gestionnaire de traps
repose sur des signaux), charge longue/GC sous pression, tests V8 officiels.

### GPU : pilote virtio-gpu 2D (2026-11-24)

Avant ce jalon ALOS n'avait aucun pilote GPU : l'affichage passe par le
framebuffer Limine et le desktop userland dessine en SHM ARGB. Premier etage
d'une pile GPU pour Chromium : `src/drivers/virtio_gpu.c`/`.h`.

Perimetre : PCI **modern** (`1af4:1050`, `VIRTIO_F_VERSION_1` negocie, aucune
feature 3D/EDID/blob), controlq unique **pollee** (INTx coupe dans PCI COMMAND :
sans cela la ligne IRQ partagee avec virtio-net n'est jamais acquittee et le
handler reseau boucle), `GET_DISPLAY_INFO`, ressource 2D `B8G8R8X8`,
`ATTACH_BACKING` sur une memoire physique contigue, `SET_SCANOUT`,
`TRANSFER_TO_HOST_2D` + `RESOURCE_FLUSH` (`virtio_gpu_flush`). Le pilote
ecrit directement sur les capabilities modern car le transport generique stocke
des adresses 32 bits et ne negocie pas VERSION_1 ; les registres de queue sont
ecrits en 32 bits (les acces 64 bits sont refuses par QEMU).
`virtio-vga` (classe VGA) est volontairement **laisse** au framebuffer Limine.
Au boot, si `virtio-gpu-pci` est present, un auto-test dessine un fond
`0x000040C0` et un rectangle rouge `[64,64,256,128]`.

Test : `.\ports\chromium\scripts\test-gpu.ps1` lance QEMU avec
`-device virtio-gpu-pci,id=gpu0`, capture le scanout par QMP `screendump`
et verifie des pixels cote hote. Observe : `scanout 1280x800`, pixel
(100,100)=255,0,0, fond 0,64,192 aux deux coins, `virtio-gpu 2D PASS`
(`qemu64`).

Limites : pas d'IRQ, pas de curseur, pas de redimensionnement dynamique ni
d'EDID, pas de 3D (virgl/venus), un seul scanout/ressource, backing contigu
(echec propre si la memoire est fragmentee), pas encore expose a l'userland :
le desktop utilise toujours le framebuffer Limine. Non teste sur VirtualBox ni
materiel reel (virtio-gpu y est absent/different).

#### virtio-gpu : API userland pour le display owner (2026-11-24)

Deux syscalls reserves au **display owner** (`SYS_DISPLAY_ACQUIRE`) :
`SYS_GPU_MAP` (320) mappe en RW/NX la surface virtio-gpu a `USER_GPU_BASE`
(`0x68000000`, dans la zone des mappings externes) et renvoie
`alos_gpu_info_t` (`src/include/gpu_abi.h` : adresse, taille, largeur, hauteur,
pitch, format `B8G8R8X8`) ; `SYS_GPU_FLUSH` (321) envoie un rectangle a l'hote
(`virtio_gpu_flush`). Erreurs : `EPERM` (pas display owner), `ENODEV` (pas de
virtio-gpu 2D), `ENOMEM`, `EINVAL` (rectangle hors surface). Wrappers libc :
`<sys/gpu.h>` (`gpu_map`, `gpu_flush`). Le desktop officiel n'est **pas**
encore branche dessus : il garde le framebuffer Limine, et les deux chemins
coexistent (le virtio-gpu n'est un scanout que s'il est ajoute comme
`virtio-gpu-pci`).

Test : `test-vm.ps1 -GpuTest` lance `gpu-test` (acquiert l'affichage, mappe,
dessine un degrade, un rectangle vert et un carre jaune, flushe, verifie le
rejet d'un flush hors surface), puis capture le scanout par QMP `screendump`
et controle les pixels cote hote. Observe (`qemu64`) : vert 0,255,0 ; jaune
255,255,0 ; degrade 0,199,223 conforme ; `ALOS GPU userland PASS` ; la suite
VM par defaut reste verte. Non fait : redimensionnement dynamique, plusieurs
processus/surfaces, double buffering, integration du desktop et d'Ozone.

#### Skia raster CPU : premier sondage GN (2026-11-24)

Etat : **rien de Skia n'est compile ni execute sur ALOS.** `gn gen` sur un
`out/alos-skia` (args du profil ALOS) montre ce qui bloque, dans l'ordre :

- `//skia:skia` (wrapper Chromium) : exige `use_crash_key_stubs = true`
  (assertion `components/crash`), puis tire `//gpu/config` et, par une chaine
  que GN n'affiche pas en entier, `//third_party/blink/renderer/platform/image-decoders`
  (crabbyavif -> Rust requis, d'ou `enable_rust = true`, profil `out/alos-rust`),
  puis `//crypto` qui exige `nss` via pkg-config (`use_nss_certs`/
  `//build/config/linux/nss`) : chaque saut est un probleme d'integration
  Chromium a traiter par une configuration ou un patch ALOS.
- `//third_party/skia:skia` (Skia amont autonome) : sources manquantes du
  checkout partiel (`libjpeg-turbo`, `freetype2`, `harfbuzz`, ...) pour les
  options non desactivees ; `experimental/` ajoute au sparse-checkout
  (`fetch-chromium.ps1`) ; puis `//third_party/wuffs` n'est visible que de
  `//skia:skia` (liste de visibilite Chromium) : la cible amont seule n'est pas
  constructible dans cet arbre sans patch de visibilite.

Conclusion honnete : le rendu logiciel Skia demande un travail de GN
incremental (dizaines de dependances, chaque tour = gen puis correction), a
mener a part. Chemin recommande : partir de `//skia:skia` avec le profil Rust,
`use_crash_key_stubs`, desactivation de nss/crypto liee aux certificats, GPU
(`skia_use_gl/vulkan/dawn = false`) et `skia_enable_gpu = false`, puis copier le
bitmap raster vers la surface `SYS_GPU_MAP`.

#### Couche GPU multi-pilotes et bureau complet sur virtio-gpu (2026-11-24)

Le pilote virtio-gpu est range sous `src/drivers/gpu/` derriere une couche
`gpu.h` : `gpu_driver_t` (probe, init, flush, set_mode, shutdown), registre
avec priorites, selection par vendor/device ou classe PCI, repli sur le
framebuffer Limine si aucun pilote n'est actif ; `SYS_GPU_QUERY` (322) expose
nom du pilote, IDs PCI, capacites (`ALOS_GPU_CAP_*`) et mode, independamment du
pilote. Mode d'emploi pour ajouter un pilote : `docs/DRIVERS.md` section 13 et
`gpu_driver_template.c.example`.

Le desktop officiel (`/bin/gui`) utilise `SYS_GPU_MAP` + `SYS_GPU_FLUSH`
quand un GPU est present (`gui: using virtio-gpu WxH`), sinon le framebuffer
Limine ; il flushe l'ecran entier a chaque rendu (pas de damage partiel).
Test : `test-vm.ps1 -DesktopGpuTest` lance `/bin/gui` puis `/bin/gui-demo`,
capture le scanout par QMP et verifie fond (degrade), barre des taches, bouton
de fenetre et corps de fenetre (capture : `docs/desktop-virtio-gpu.png`).
Observe (`qemu64`) : tout conforme ; `test-gpu.ps1`, `-GpuTest` (avec
`gpu_query`) et la suite VM par defaut restent verts. `run.ps1 run -VirtioGpu`
ajoute `-device virtio-gpu-pci` ; le desktop est alors visible dans la console
virtio-gpu de la fenetre QEMU (menu View). Non fait : clic/clavier valides sur
cette sortie (entrees PS/2 inchangees mais non testees ici), damage partiel,
redimensionnement, VirtualBox/materiel reel.

#### Skia raster CPU sur ALOS, presente via virtio-gpu (2026-11-24)

Correction du sondage precedent : `//third_party/skia:skia` (Skia amont, pas le
wrapper `//skia` de Chromium) se genere et **se compile pour ALOS** (729
actions, 0 echec, `libskia.a`) avec : `use_crash_key_stubs`,
`treat_warnings_as_errors = false` (les 104 echecs initiaux etaient tous des
`-Werror` de la config Chromium, ex. `-Wc++98-compat-extra-semi`), et les
options `skia_use_wuffs`, `libpng`, `libjpeg_turbo`, `libwebp`, `libavif`,
`libjxl`, `dng_sdk`, `piex`, `freetype`, `harfbuzz`, `expat`, `icu`, `xps`,
`skia_enable_pdf/skshaper/skunicode/gpu`, `skia_use_gl/vulkan/dawn/metal`
desactivees (visibilite Chromium sur wuffs/libpng, sources absentes du
checkout partiel). `experimental/` ajoute au sparse-checkout.

Build : `build-chromium.ps1 -Skia` (profil `out/alos-skia`, cible
`alos_native/skia:skia_raster_smoke`, sources dans `ports/chromium/skia/`). Deux
points d'integration documentes : Skia ajoute `-ldl` (`SkOSFile_posix`) ; ALOS
n'a pas de libdl, donc `make-empty-archive.py` fournit une archive vide, sans
symbole (un vrai appel a `dlopen` echouerait au link) ; et Skia exige de
l'embarqueur `SkDebugf` (redirige vers stdout) et `SkPngEncoder::Encode`
(reference sans condition par `SkWriteBuffer`) : `skia-embedder-alos.cc` fait
**echouer** l'encodage PNG (retourne false, non supporte) plutot que de
simuler un succes.

Test : `test-vm.ps1 -V8SmokePath .../skia_raster_smoke -V8Marker
"skia-raster-smoke: PASS" -V8Gpu -BaseSmokeOnly` (le switch `-V8Gpu` ajoute un
`virtio-gpu-pci` et verifie le scanout par QMP). `skia_raster_smoke` (18 Mo)
dessine dans un `SkBitmap` BGRA : rectangle, degrade lineaire, cercle
anti-aliase, triangle, verifie les pixels, puis copie le bitmap vers la surface
`SYS_GPU_MAP` et flushe. Observe (`qemu64`) : `skia-raster-smoke: PASS 320x200`
puis `presented via virtio-gpu` ; capture hote : fond gris 48,48,48, rectangle
32,64,224, cercle noir, triangle 16,160,48 (`docs/skia-raster-virtio-gpu.png`).

Limites : pas de texte (FreeType/HarfBuzz desactives, polices non portees), pas
de codecs d'image, pas de GPU (Ganesh/Graphite), SIMD Skia non valide sous `max`,
pas de `//skia` Chromium (qui entraine Blink, crypto, nss, extensions via GN),
pas de rendu Blink. Prochaine marche : FreeType + polices (texte), puis le
wrapper `//skia` quand Blink sera dans le graphe.

#### Skia : rendu de texte FreeType (2026-11-24)

`build-chromium.ps1 -Skia` active maintenant `skia_use_freetype` : sources
FreeType ajoutees a `fetch-chromium.ps1` (`third_party/freetype/src`, rev DEPS
Chromium 140) et alias `//third_party/freetype2` -> `//build/config/freetype`
(la visibilite de FreeType n'autorise que cette cible ; fichier
`ports/chromium/skia/freetype2-shim.gn`). Skia se recompile (554 actions, 0
echec) avec `SkFontMgr_New_Custom_Directory`.

Test : `skia_raster_smoke` charge `/fonts` (la TTF du depot
`src/userland/gui/fonts/system_font.ttf`, famille Roboto, copiee par
`test-vm.ps1 -ImageFile hote=/image`) et rasterise "ALOS Skia" en
anti-aliasing. Observe (`qemu64`) : `text pixels=1718 antialiased=612`,
`skia-raster-smoke: PASS 320x260`, presentation virtio-gpu verifiee par QMP
(capture : `docs/skia-raster-virtio-gpu.png`).

Limites : pas de shaping (HarfBuzz desactive : pas de ligatures ni de texte
complexe), une seule police, pas de fontconfig, pas de fallback de polices, pas
de codecs d'image, pas de GPU. Ordre des prochaines marches (priorite
Chromium) : base::RunLoop + V8 embarque, //net minimal, Blink headless,
content_shell mono-processus ; le GPU (Skia GPU, virgl, autres pilotes) passe
apres sauf exigence de Chromium.

#### base::RunLoop + V8 embarque (2026-11-24)

`ports/chromium/v8-runloop/` (cible `alos_native/v8_runloop:v8_runloop_smoke`,
profil `out/alos-runloop` = args V8 complet + `use_crash_key_stubs`) embarque V8
(isolate + libplatform + snapshot externe) dans une `base::SingleThreadTaskExecutor`.
Un `setTimeout` natif (FunctionTemplate) poste des taches retardees ; le
`base::RunLoop` les execute dans l'ordre des delais puis rend la main.
Observe (`qemu64`, `test-vm.ps1 -V8SmokePath ... -V8Marker "v8-runloop-smoke: PASS"`) :
`order=a,b,c,d elapsed_ms=63` (delais 20/40/60 ms et un timer imbrique), donc
timers `base` (horloge monotone ALOS), pompe de messages et V8 cohabitent.

`//gin` n'est pas utilise : son graphe tire (via `//ui/base`) `printing`
(cups-config), `fontconfig` (bindgen Rust cote hote) et nss ; l'embarqueur ici est
volontairement minimal (V8 + `v8::platform::NewDefaultPlatform` + base). Limites :
pas de `base::ThreadPool`/TaskScheduler exerce par ce smoke, pas d'integration
des taches V8 au RunLoop (la plateforme par defaut a ses threads), pas de
microtasks/promesses testees.

#### base::ThreadPool et correction de exit() (2026-11-24)

`ports/chromium/v8-runloop/threadpool-smoke.cc` (`alos_native/v8_runloop:threadpool_smoke`)
exerce `base::ThreadPoolInstance` : 16 `PostTaskAndReplyWithResult` calcules
sur le pool et rendus au thread principal, puis un `SequencedTaskRunner` (20
taches, ordre FIFO). Observe (`qemu64`) : `replies=16 sum=1496 expected=1496
fifo=1`, `threadpool-smoke: PASS`.

Ce smoke a revele un bug libc : `exit()` appelait `_exit()` (exit de thread) ;
un processus multithread dont `main()` retourne ne devenait donc jamais zombie
(les threads du pool restaient vivants) et `waitpid()` du shell bloquait.
`exit()` fait desormais `SYS_EXIT_GROUP` (POSIX : tout le processus) ; `_exit()`
reste un exit de thread (utilise par `pthread_exit`). Effet de bord corrige :
`threads-test` terminait ses threads par `exit(0)` et utilise `_exit(0)`.
Verifie : suites par defaut et `-Runtime` vertes (`qemu64`).

Echecs **preexistants** de `-Fleet` (identiques sans ce changement, verifie en
reconstruisant l'etat precedent) : `base-math-test` (`ldexpl(1, 16384)` sans
`errno == ERANGE`), `native-compat-test` (`ldexpf` ERANGE, tests 40 et 42),
`ipc-poll-test` (`poll_one(...)` errno 95). Ils ont ete corriges depuis :
ces trois tests et la suite `-Runtime -Fleet` passent sous `qemu64` et `max`.

#### Builds Chromium sur ext4 : 3x plus rapides (2026-11-24)

Mesure sur `base:base` (2549 actions, 16 CPU / 16 Go Docker) : le checkout,
`out/`, `/libcxx` et `/alos` etaient des bind-mounts NTFS ; l'E/S des en-tetes
etait le goulot (une compilation servie par ccache : 4,6 s, 0,011 s sur ext4).
Tout sur volumes Docker ext4 : 277 s sans cache (contre ~848 s), 6 s avec ccache
chaud. `build-chromium.ps1` accepte desormais un `-ChromiumDirectory` pointant un
volume Docker (chemin UNC `\wsl$\docker-desktop\...\volumes\<nom>\_data`) ;
`migrate-checkout-ext4.ps1` fait la copie ; `symbol_level=0`, `-Jobs 14`
et `-Ccache` sont les nouveaux defauts/options. Detail, chiffres et limites :
`ports/chromium/BUILD-SPEED.md`. Valide : Skia (`-Skia -Ccache`) construit depuis
le volume puis execute sous QEMU (PASS identique). L'ancien checkout NTFS est
conserve.

#### //net:net sur ALOS : premiere compilation reelle (2026-11-24)

Cible : `build-chromium.ps1 -Net` (profil `out/alos-net`, root `//net:net`, depuis le
volume ext4). Le graphe GN se genere (2871 cibles) grace a : `testing/test.gni`
(`test()` neutralise, patch `chromium-alos-skip-test-targets`), `use_blink=false`,
`gclient_args.gni` complete, convertisseurs de fuzzers Skia exclus, args
UI/Ozone/nss/cups/glib a faux. Patchs ajoutes pour la compilation :
`chromium-alos-field-trial-key` (cle `std::pair` possedee : le `std::less<void>`
heterogene echoue avec libstdc++ 13 pour les outils hote), `chromium-alos-rust-host-tls`
(`-Ztls-model=local-exec` reserve a la toolchain ALOS ; il cassait le link des macros
procedurales hote), `chromium-alos-cxxbridge-target-path` (`RUST_TARGET_PATH` pour
cxxbridge) ; `third_party/lss` ajoute a `fetch-chromium.ps1`, `<memory.h>` a la libc.

Etat : les outils hote (base hote, macros Rust, cxxbridge) compilent. Reste
**21 echecs, tous de vraies lacunes de plateforme ALOS** (premiere passe,
`-k 0`) :
- en-tetes absents de la libc : `<net/if.h>` (`if_nametoindex`, `ifreq`),
  `<resolv.h>` (`res_ninit`, lu par `dns_config_service_posix`, `scoped_res_state`,
  `resolv_reader`), `<ifaddrs.h>`/`getifaddrs` (`network_interfaces_getifaddrs`) ;
- `getpeereid` (`unix_domain_server_socket_posix`) ;
- GSSAPI (`gssapi.h`) : a couper par `use_kerberos = false` ;
- crates Rust (`libbase_crust_ulogger`, `serde`) : `log_severity`/`chromium` non
  resolus dans le profil `-Net` (dependances `enable_rust_cxx`).
Il faudra donc une couche reseau ALOS (liste des interfaces, configuration DNS issue
du noyau/DHCP, notification de changement reseau) plutot que des stubs ; non faite.

#### //net sur ALOS : requete HTTP reelle (2026-11-24)

`build-chromium.ps1 -Net -Ccache` (depuis le volume ext4) compile et lie
`alos_native/net:net_http_smoke` (`ports/chromium/net/`). Le smoke ouvre un
`URLRequestContext` (`URLRequestContextBuilder`, proxy direct fixe, `ThreadPool`,
`SingleThreadTaskExecutor` IO) et recupere `http://10.0.2.2:8123/hello.txt` servi par
l'hote, avec un journal NetLog imprime. Observe sous QEMU (`qemu64`) : `HostResolver`,
pool de sockets, `HTTP_STREAM_JOB`, `TCP_CONNECT` 10.0.2.15 -> 10.0.2.2:8123,
`HTTP/1.0 200 OK`, `net::OK`, 25 octets, `net-http-smoke: PASS`.

Pour que cela fonctionne : patch `chromium-alos-net-trust-store` (magasin Chrome Root
seul, pas de magasin systeme ; `TestRootCerts` integre), `Process::CreationTime()`
nul (non expose par ALOS), `chrome_root_store_only`, `use_kerberos=false`, et cote
ALOS : `SYS_NET_IFACE_INFO` + `net/if.h`/`ifaddrs.h`/`resolv.h`/`gethostname`/
`getpeereid` (ENOTSUP), constantes et structures socket, types BSD. Deux vrais
defauts ALOS ont ete trouves par ce smoke : `fcntl(F_SETFL, O_NONBLOCK)` etait refuse
sur les sockets TCP (-> `ERR_NOT_IMPLEMENTED`), et `connect()` echouait en
`EHOSTUNREACH` sur un cache ARP froid (la pile TCP n'a pas de file d'attente ARP) ;
le noyau resout maintenant l'ARP du prochain saut (bornee a ~1 s, polling) avant le
SYN, donc le `connect()` non bloquant bloque brievement le temps de l'ARP.

Limites : options socket (TOS, multicast...) renvoyant ENOPROTOOPT, pas de
retransmission SYN complete, pas de proxy systeme ni de detection de changement
de reseau. Serveur HTTP de test : `python -m http.server`.

**DNS reel + Internet (meme jour)** : `test-vm.ps1 -V8SmokePath .../net_http_smoke
-V8Args "http://example.com/"` : `HostResolver` -> `getaddrinfo` ALOS -> DNS du noyau (DHCP
10.0.2.3 -> resolveur de l'hote) a resolu `example.com` en 172.66.147.243, connexion
TCP :80, `HTTP/1.1 200 OK` chunked, 577 octets (`<title>Example Domain</title>`),
`net::OK`. Dependant d'Internet : a ne pas utiliser comme test deterministe.

**HTTPS (QEMU `qemu64`, 2026-11-24)** : le binaire `net_http_smoke` existant
negocie TLS 1.3 et HTTP/2 (`h2`) pour `https://example.com/`. Le journal NetLog
confirme le Chrome Root Store (version 23), une chaine valide vers une racine
connue (`cert_status=0`) et un HTTP 200 (`net::OK`, 577 octets). Avec un serveur
local presentant un certificat autosigne dont le SAN correspond a `10.0.2.2`,
la verification ne trouve aucune chaine de confiance. `SSL_CONNECT` renvoie
`-202` (`ERR_CERT_AUTHORITY_INVALID`) et aucune reponse HTTP n'est livree.
Le delegate par defaut remonte ensuite `ERR_ABORTED` a `URLRequest`.
Un essai avec `https://google.fr/` dans le meme QEMU negocie TLS 1.3 et HTTP/2.
Le journal montre deux redirections successives vers `www.google.fr` puis
`www.google.com`. La reponse finale est HTTP 200 (`net::OK`, 91 795 octets).

Le marqueur interne `net-http-smoke: PASS` exige le contenu du fichier HTTP
local (`hello from the ALOS host`). Pour les deux essais HTTPS, utiliser les
marqueurs ci-dessous et verifier le resultat final dans le journal serie.

#### Blink / content_shell : inventaire des ecarts (2026-11-24)

Etat initial du profil `build-chromium.ps1 -Blink`
(`out/alos-blink`, volume ext4, `use_blink=true`, Ozone ALOS, extensions/plugins/
impression/webrtc/media-ffmpeg/WebGPU/fontconfig coupes). Mesures :

- `gn gen` reussit pour tout le graphe ALOS (~24 200 cibles), y compris
  `//third_party/blink/renderer/{platform,core}:*` et `//content/shell:content_shell`,
  apres : `testing/test.gni` (tests neutralises), sources DEPS manquantes recuperees
  (`fetch_deps.py`, 79 depots git Linux, ~1 min), sonde Ozone limitee a l'option
  `alos_ozone_probe_enabled`.
- Premiere compilation de `blink/renderer/platform/wtf:wtf` (16 508 actions, ~14 150
  compilees avant arret, `-k 0`) : 412 echecs, dont ~230 etaient des lacunes libc,
  corrigees ensuite : `htobe16/32/64` et famille (`<endian.h>`), `<alloca.h>`,
  `<utime.h>`, `pthread_setname_np` (ENOTSUP), `rand/srand`. Apres correction : 451
  echecs sur 13 911 actions, qui ne sont plus de la libc mais de la **plateforme
  graphique** :
  - ANGLE (216) et SwiftShader (64) + vulkan-loader (14) : `Unsupported platform`,
    `llvm/Config/llvm-config.h` absent, `ScanForward` ambigu ;
  - code UI Chromium sans cas ALOS : `gfx::NativeWindow`, `ClipboardFormatType`,
    `ui/gl` (types EGL), `ui/events`, `ui/display`, `ui/base`, `components/signin`,
    `components/trusted_vault`, `ui/webui`, `gpu/config`.
Ces chiffres decrivent le graphe avant la reprise de WTF.

#### Blink WTF natif et profil Headless (2026-11-24)

- `//third_party/blink/renderer/platform/wtf:wtf` produit l'archive
  `libblink_platform_wtf.a`. Les dependances de WTF passent par les types de
  tokens et le tag de presse-papiers, ce qui evite de charger Blink Common
  et la pile graphique pour ce seul test.
- `blink_wtf_smoke` est un ELF64 statique ALOS. Sous QEMU `qemu64` et `max`,
  `blink-wtf-smoke: PASS` valide l'initialisation de WTF et de PartitionAlloc,
  l'aller-retour UTF-8 avec caracteres multioctets, le rejet d'une sequence
  UTF-8 tronquee et l'internement de chaines dans un `blink::Vector`.
  Les bornes de pile viennent de `pthread_getattr_np`. PartitionAlloc utilise
  `getentropy` avec le VirtIO RNG du banc de test.
- Le profil `-Blink` selectionne Ozone headless et Aura. Le graphe de
  `platform` n'embarque plus les binaires d'execution ANGLE EGL/GLES,
  SwiftShader et le chargeur Vulkan. Il conserve le traducteur de shaders
  ANGLE et les interfaces GL et Dawn que Chromium reference encore.
  `libtranslator.a` et `libdawn_wire_static.a` ont ete construites separement
  pour ALOS. Les deux objets IPC qui serialisent des entiers 64 bits passent
  aussi la compilation avec le type `long` de l'ABI ALOS. Les objets touches
  dans Ozone, les services GPU, FLAC, Variations, Signin et Trusted Vault ont
  ete recompiles separement. Aucun rendu n'a ete execute avec ces objets.

La cible `platform` passe GN. Le checkout ext4 a ete complete avec
esbuild Linux `0.25.1.chromium.2` (CIPD de DevTools), Node Linux `22.11.0`
(objet GCS epingle dans `DEPS`), `gpu/webgpu/DAWN_VERSION` a partir de la
revision de Dawn, et les depots Git epingles pour TensorFlow Lite, cpuinfo,
pthreadpool, ruy, smhasher, xnnpack, Eigen, gemmlowp et fxdiv. L'image de
build fournit `gperf` pour les generateurs Blink.

- SQLite produit `libchromium_sqlite3.a`. Sous QEMU `qemu64` et `max`,
  `sqlite-smoke: PASS` confirme qu'une transaction validee reste lisible
  et qu'une transaction annulee ne laisse aucune ligne. Le test utilise une
  base en memoire. La persistance SQLite reste a valider ; les verrous de
  fichier consultatifs fcntl existent desormais mais n'ont pas ete testes
  avec SQLite.
- Les objets de Blink qui selectionnent le gestionnaire de polices compilent
  pour ALOS. Sous QEMU `qemu64` et `max`, `blink-font-smoke: PASS` valide
  le chargement par Skia de la police depuis `/fonts`, les glyphes ASCII et
  accentues, ainsi que les retours de `setjmp` et `longjmp`.
- Les compilations ciblees des adaptateurs medias, de minizip, de TensorFlow
  Lite et du backend WebRTC fonde sur `poll` passent. Sur ALOS, le cache
  disque des delegates TensorFlow Lite reste desactive ; il n'a pas ete
  revalide depuis l'ajout des verrous, et le
  throttling CPU de DevTools est indisponible faute de signaux POSIX.
- La cible `blink_platform_smoke` lie Blink `platform` et ICU dans un
  executable natif. Sous QEMU `qemu64` et `max`, `blink-platform-smoke: PASS` confirme
  le chargement de `icudtl.dat` et le reordonnancement visuel d'un paragraphe
  hebreu et latin. `MemoryMappedFile` utilise `MAP_PRIVATE` en lecture seule.
  Le test verifie aussi la liberation d'une region de fichier non alignee.
  Le test indique le dossier d'assets via `PathService`. ALOS ne fournit pas
  encore le chemin natif de l'executable a Chromium.

Les cibles Blink `platform` et `core` produisent les archives
`libblink_platform.a` et `libblink_core.a` pour ALOS. Le lien de
`blink_core_smoke` passe avec la configuration ALOS de libxslt, le backend
JPEG SIMD ELF, le theme par defaut de Blink et les mappings MIME integres de
Chromium. DevTools obtient le temps CPU du processus courant via
`getrusage(RUSAGE_SELF)`. Sous QEMU `qemu64` et `max`, le test valide la
normalisation des balises et des attributs HTML et le decodage de `&amp;`.
GN a d'abord genere le graphe de `content_shell` avec le profil headless.
Le profil fenetre valide ensuite sous QEMU est decrit dans la passation.

## Passation a Codex (2026-11-24)

Branche : `claude/project-thread-kuvnyf` (PR #7). Lire d'abord `AGENTS.md`, puis cette
section ; les jalons ci-dessus detaillent chaque preuve. Derniers tests
valides pour Blink : WTF, SQLite en memoire, chargement de police par Skia,
texte bidirectionnel avec Blink `platform` et tokenizer HTML avec Blink `core`.

### Etat courant : jalons REUSSIS avec preuve (QEMU `qemu64`)

| Jalon | Preuve (marqueur / sortie) |
| --- | --- |
| V8 complet + JIT, politique `MAP_JIT` bornee | `v8_hello_world` : `Hello, World!` ; `mmap-test: wx-code PASS`, `jit-policy PASS` |
| Shell V8, TurboFan sous charge (aussi `-Cpu max`) | `v8-jit-stress: PASS sum=1506031792` (identique a un V8 hote) |
| V8 dans `base::RunLoop` | `v8-runloop-smoke: order=a,b,c,d` |
| `base::ThreadPool` + `exit()` = `exit_group` | `threadpool-smoke: PASS` |
| Skia raster CPU + texte FreeType, presente via virtio-gpu | `skia-raster-smoke: PASS 320x260` + capture QMP |
| GPU : virtio-gpu 2D, couche multi-pilotes, `SYS_GPU_*`, desktop sur virtio-gpu | `ALOS GPU userland PASS`, `ALOS desktop via virtio-gpu PASS` |
| `//net` : HTTP local ET Internet reel (DNS ALOS) | `net-http-smoke: PASS` ; `http://example.com/` -> `net::OK`, 200, 577 octets |
| `//net` : HTTPS et verification des certificats | TLS 1.3 + HTTP/2, Chrome Root Store, `https://example.com/` -> 200 ; certificat autosigne local refuse (`-202`) |
| Blink WTF, premier sous-ensemble natif | `blink-wtf-smoke: PASS` sous `qemu64` et `max` |
| SQLite dans le profil Blink, base en memoire | `sqlite-smoke: PASS` sous `qemu64` et `max` |
| Gestionnaire de polices Skia depuis `/fonts` | `blink-font-smoke: PASS` sous `qemu64` et `max` |
| Texte bidirectionnel via Blink `platform` et ICU | `blink-platform-smoke: PASS` sous `qemu64` et `max` |
| Tokenizer HTML de Blink `core` | `blink-core-smoke: PASS` sous `qemu64` et `max` |
| `content_shell` natif, fenetre ALOS sur virtio-gpu | `first paint https://google.fr -> https://www.google.com` et capture QMP de la page Google en francais |
| Libc reseau : `getifaddrs`, `if_nametoindex`, `resolv.h`, `gethostname` | `net-info-test: PASS` |
| Builds sur ext4 | `base:base` 277 s (contre ~848 s) ; 6 s avec ccache chaud |

### Chemins

- Checkout Chromium **ext4 (recommande)** : volume Docker `alos-chromium`, vu depuis
  Windows par
  `\\wsl$\docker-desktop\mnt\docker-desktop-disk\data\docker\volumes\alos-chromium\_data`.
  Volumes associes : `alos-libcxx` (copie de `alos-libcxx-21`), `alos-repo` (copie des
  dossiers du depot lus par le build, synchronisee par `build-chromium.ps1`),
  `alos-ccache`. Images : `alos-runtime`, `alos-runtime-ccache`, `alos-build`.
- Ancien checkout NTFS (intact ; ne rien supprimer sans accord) :
  `C:\Users\dacru\Documents\Codex\2026-09-30\c\work\chromium-140.0.7339.80` ; libc++ :
  `...\work\alos-libcxx-21` ; gn : `...\work\gn-linux-amd64`.
- Dependances DEPS manquantes : `ports/chromium/scripts/fetch_deps.py` (voir son en-tete ;
  s'execute dans un conteneur `alos-runtime` avec le volume monte sur `/chromium`).
  Pour `content_shell`, ce script installe aussi `third_party/libdrm/src`,
  `third_party/libsync/src`, `third_party/dom_distiller_js/dist` et
  `third_party/depot_tools`. Le profil fenetre execute les hooks de
  revision GPU et Skia declares dans DEPS. Le paquet GCS
  `src/third_party/test_fonts/test_fonts` de `DEPS` doit etre extrait a cet
  emplacement apres verification du SHA-256. `Ahem.ttf` est une entree du build.

### Commandes EXACTES

Variables PowerShell (depuis `C:\Projets\alos`) :

```powershell
$W='C:\Users\dacru\Documents\Codex\2026-09-30\c\work'
$U='\\wsl$\docker-desktop\mnt\docker-desktop-disk\data\docker\volumes\alos-chromium\_data'
$B = ".\ports\chromium\scripts\build-chromium.ps1 -ChromiumDirectory '$U' -LibcxxDirectory '$W\alos-libcxx-21' -GnDirectory '$W\gn-linux-amd64' -Ccache"
```

Reconstruire les images locales si elles datent d'avant l'ajout de `gperf` :

```powershell
docker build -t alos-runtime -f ports/chromium/build/Dockerfile.runtime .
docker build -t alos-runtime-ccache -f ports/chromium/build/Dockerfile.ccache .
```

Builds (`-KeepGoing` pour lister tous les echecs ; sorties dans `$U\out\alos-*`) :

```powershell
Invoke-Expression "$B -Skia"                       # out/alos-skia/skia_raster_smoke
Invoke-Expression "$B -Net -KeepGoing"             # out/alos-net/net_http_smoke
Invoke-Expression "$B -Blink -KeepGoing"           # archive Blink WTF
Invoke-Expression "$B -Blink -Targets alos_native/blink:blink_wtf_smoke"
Invoke-Expression "$B -Blink -Targets alos_native/blink:sqlite_smoke"
Invoke-Expression "$B -Blink -Targets alos_native/blink:blink_font_smoke"
Invoke-Expression "$B -Blink -KeepGoing -Targets third_party/blink/renderer/platform:platform"
Invoke-Expression "$B -Blink -Targets alos_native/blink:blink_platform_smoke"
Invoke-Expression "$B -Blink -Targets alos_native/blink:blink_core_smoke"
Invoke-Expression "$B -Blink -KeepGoing -Targets third_party/blink/renderer/modules:modules"
Invoke-Expression "$B -BlinkWindow -KeepGoing"      # content_shell, Ozone alos + headless
Invoke-Expression "$B -V8Probe"                    # v8_libbase seulement
```

Les profils `-Blink` et `-BlinkWindow` partagent `out/alos-blink` et se
lancent successivement. Le profil fenetre ajoute le backend Ozone `alos`.
Viz dessine sur une surface Skia logicielle et transmet un instantane de
l'image au thread UI. Seul ce thread copie les pixels dans la fenetre et
appelle `gui_present`, conformement au contrat de `libgui`.
Le profil se passe de Crashpad, du zygote Linux, du banc de tests web et du
snapshot de contexte Blink. Le snapshot de
demarrage V8 reste actif pour creer les contextes JavaScript a l'execution.
Le binaire `content_shell`
cherche `icudtl.dat`, `content_shell.pak` et les snapshots V8 externes
dans `/share/chromium` sur ALOS. Son profil utilise
`$HOME/.config/content_shell`, avec le repertoire temporaire comme repli si
`HOME` est absent (`TMPDIR` ou `/tmp`).
Le profil produit un ELF ALOS statique x86-64. Le lien inclut les deux objets
compiler-rt requis par WebAudio, extraits du Clang epingle et verifies sans
symboles externes. Le premier essai QEMU a charge le binaire depuis le disque
Ext2 de test et a atteint l'initialisation de la liste GPU. Cette liste
identifie desormais ALOS comme une plateforme distincte.
La protection contre le suivi par rebond reste active et conserve son etat
en memoire pour la session. Les nouveaux verrous et mappings partages de
fichiers n'ont pas encore ete revalides avec le WAL SQLite de Chromium.
Le 25 novembre 2026, le profil fenetre en mode monoprocessus et rendu
logiciel a affiche la page d'accueil francaise de Google dans le bureau
ALOS sous QEMU `qemu64`. Le journal confirme la navigation de
`https://google.fr/` vers `https://www.google.com/`, et le scanout montre
le logo, la barre de recherche et le pied de page France.
Le moteur V8 reserve son CodeRange via Gin et PartitionAlloc, avec
`MAP_JIT` borne a la reservation explicitement demandee. Le noyau expose
128 descripteurs par processus pour la charge du navigateur.
La boucle UI surveille le descripteur IPC de `libgui` via `poll`.
Le test natif `ipc-poll-test` valide le reveil sur message et l'integration
avec `epoll`.

Au demarrage, le chargement du segment ELF de 221 Mo mobilise le noyau et
le disque IDE emule. Le chargeur lit par morceaux de 64 Kio. Pour chaque
lecture, Ext2 reutilise la table de blocs indirects et groupe les secteurs
d'un bloc dans une commande ATA. Le disque de test du navigateur utilise
des blocs Ext2 de 4 Kio.
Sur ce PC avec QEMU TCG et le meme disque de test, le temps entre la
demande d'execution de `content_shell` et la creation de son thread principal
est passe d'environ 112 s a 45 s. Le temps d'affichage de la page depend
aussi du reseau et du rendu logiciel. La suite native `-Runtime -Cpu qemu64`
passe avec le dernier noyau.

Le profil ALOS selectionne le cache disque Simple de Chromium par defaut
et conserve Shared Dictionary et les bases protobuf LevelDB en memoire
pour la session. Les verrous et mappings partages de fichiers existent
desormais, mais les anciens backends n'ont pas ete revalides avec eux. Deux
demarrages consecutifs sur le meme disque de test QEMU TCG a 1280 x 800 ont affiche
Google et reutilise l'index Simple GPUCache sans les erreurs de backend
ciblees. Les hits du cache HTTP et la persistance des cookies restent a
valider. Le second demarrage a rencontre un timeout ATA avant le rendu.

Le patch `chromium-alos-runtime-platform-branches.patch` ajoute des branches
ALOS explicites :
- `BeingDebugged()` retourne `false`, faute d'interface ptrace ;
- le nombre de coeurs efficaces vaut 0, faute de coeurs hybrides ;
- un `NetworkChangeNotifier` ALOS rapporte `CONNECTION_UNKNOWN`, sans
  notification ni service de configuration DNS. La resolution passe par
  `getaddrinfo` ;
- les metadonnees EV Chromium sont actives, comme sous Linux ;
- les sockets client ne demandent pas `SO_KEEPALIVE`. La pile TCP native n'a
  pas de minuteur keepalive et repond honnetement `ENOPROTOOPT`.

`chromium-alos-process-title-groups.patch` tronque le titre de processus a
`ALOS_PROCESS_TITLE_MAX` (31 octets) au lieu d'echouer en `ENAMETOOLONG`.

Le 25 novembre 2026, sous QEMU `qemu64`, le binaire reconstruit a atteint
le premier rendu de `https://google.fr/`. Les messages de
`sys_info_posix.cc`, `network_change_notifier.cc`, `ev_root_ca_metadata.cc`,
`set_process_title.cc` et `tcp_socket_posix.cc` (SO_KEEPALIVE) n'apparaissent
plus dans le journal.

Des essais du binaire precedent se sont arretes apres la navigation sur
`DCHECK failed: font_platform_data` dans `font_cache_skia.cc:211`, notamment
un essai WHPX a quatre CPU. Le patch de polices actuel ajoute un dernier
repli vers la famille par defaut de Skia ; il doit encore etre valide dans un
nouveau binaire complet. Une execution reussie du precedent binaire ne
demontre pas que le probleme intermittent a disparu.

`Cannot start http server for devtools` persiste. Le serveur DevTools ecoute
sur `127.0.0.1`. Or `setsockopt(SO_REUSEADDR)` retourne `ENOPROTOOPT`, et le
`bind` natif refuse toute adresse autre que l'IP de l'interface : il n'y a
pas de loopback.

Le processus navigateur lance encore son renderer en interne. Le passage au renderer
externe requiert un lancement avec transfert de descripteurs depuis le
navigateur multithreade : `base::LaunchProcess` repose sur `fork` ; ALOS
duplique desormais le seul thread appelant (fork COW), sans que ce lancement
externe ait encore ete valide.

Le banc QEMU installe les ressources et une police dans son disque de test,
lance le desktop puis le shell, et conserve `serial.log` et `gpu.ppm`.
La capture doit confirmer le contenu de la fenetre apres le marqueur de
premier rendu emis par Chromium. Le marqueur indique l'origine demandee
et l'origine finale. Pour `https://google.fr/`, le banc accepte le domaine
francais et la redirection Google observee vers `https://www.google.com`.

Les executables V8 (`v8_hello_world`, `v8_shell`) et les smokes `v8_runloop_smoke` /
`threadpool_smoke` sont dans `out/alos-v8full` et `out/alos-runloop` (profils construits
par `ninja` dans ces dossiers depuis le volume ou l'ancien checkout, voir les sections
V8/RunLoop plus haut ; arguments dans leur `args.gn`).

Tests QEMU (disque de test isole, jamais `disk.img` ; `-SkipBuild` seulement si les sorties
correspondent aux sources) :

```powershell
.\ports\chromium\scripts\test-vm.ps1                              # suite par defaut (inclut net-info-test)
.\ports\chromium\scripts\test-vm.ps1 -Runtime -Cpu qemu64         # runtime ; aussi -Cpu max
.\ports\chromium\scripts\test-gpu.ps1                             # virtio-gpu 2D (capture QMP)
.\ports\chromium\scripts\test-vm.ps1 -GpuTest                     # API userland GPU
.\ports\chromium\scripts\test-vm.ps1 -DesktopGpuTest              # bureau complet sur virtio-gpu
.\ports\chromium\scripts\test-vm.ps1 -DesktopInputTest            # clics et clavier PS/2 via QMP
.\ports\chromium\scripts\test-vm.ps1 -ContentShellPath "$U\out\alos-blink\content_shell"
.\ports\chromium\scripts\test-vm.ps1 -ContentShellPath "$U\out\alos-blink\content_shell" -MeasureBoot -Smp 4
.\ports\chromium\scripts\test-vm.ps1 -SkipBuild -V8SmokePath "$U\out\alos-v8full\v8_hello_world" -BaseSmokeOnly
.\ports\chromium\scripts\test-vm.ps1 -SkipBuild -V8SmokePath "$U\out\alos-blink\blink_wtf_smoke" -V8Marker "blink-wtf-smoke: PASS" -BaseSmokeOnly -Cpu qemu64
.\ports\chromium\scripts\test-vm.ps1 -SkipBuild -V8SmokePath "$U\out\alos-blink\sqlite_smoke" -V8Marker "sqlite-smoke: PASS" -BaseSmokeOnly -Cpu qemu64
.\ports\chromium\scripts\test-vm.ps1 -SkipBuild -V8SmokePath "$U\out\alos-blink\blink_font_smoke" -V8Marker "blink-font-smoke: PASS" -BaseSmokeOnly -Cpu qemu64 -ImageFile "src\userland\gui\fonts\system_font.ttf=/fonts/system_font.ttf"
.\ports\chromium\scripts\test-vm.ps1 -SkipBuild -V8SmokePath "$U\out\alos-blink\blink_platform_smoke" -V8Marker "blink-platform-smoke: PASS" -BaseSmokeOnly -Cpu qemu64 -ImageFile "$U\out\alos-blink\icudtl.dat=/icudtl.dat"
.\ports\chromium\scripts\test-vm.ps1 -SkipBuild -V8SmokePath "$U\out\alos-blink\blink_core_smoke" -V8Marker "blink-core-smoke: PASS" -BaseSmokeOnly -Cpu qemu64
.\ports\chromium\scripts\test-vm.ps1 -SkipBuild -V8SmokePath "$U\out\alos-v8full\v8_shell" -V8Script ports\chromium\tests\v8-jit-stress.js -V8Marker "v8-jit-stress: PASS" -BaseSmokeOnly
.\ports\chromium\scripts\test-vm.ps1 -SkipBuild -V8SmokePath "$U\out\alos-runloop\v8_runloop_smoke" -V8Marker "v8-runloop-smoke: PASS" -BaseSmokeOnly
.\ports\chromium\scripts\test-vm.ps1 -SkipBuild -V8SmokePath "$U\out\alos-runloop\threadpool_smoke" -V8Marker "threadpool-smoke: PASS" -BaseSmokeOnly
.\ports\chromium\scripts\test-vm.ps1 -SkipBuild -V8SmokePath "$U\out\alos-skia\skia_raster_smoke" -V8Marker "skia-raster-smoke: PASS" -V8Gpu -BaseSmokeOnly -ImageFile "src\userland\gui\fonts\system_font.ttf=/fonts/system_font.ttf"
.\ports\chromium\scripts\test-vm.ps1 -SkipBuild -Accel whpx           # WHPX ; aussi test-gpu.ps1 / run.ps1 -Accel
```

`-MeasureBoot` exige un `content_shell` reconstruit avec les patchs de
journalisation et un desktop reconstruit depuis les sources courantes. Il
enregistre `boot-timings.json` dans le repertoire de sortie : temps mural hote
depuis le lancement de QEMU, initialisation du noyau et du bureau, lancement
de Chromium jusqu'au debut de la navigation, puis navigation jusqu'au commit
et au premier rendu non vide, ainsi que l'evenement `onload` du document
principal. Il contient aussi `load_peak_rss_kib`, le pic de pages residentes du
processus Chromium releve par `getrusage(RUSAGE_SELF)` dans le callback de fin
de chargement du document principal. Il compte les pages partagees et exclut
la memoire du noyau : ce n'est pas une consommation physique exclusive ni la
RAM du processus hote QEMU. Le rapport distingue les CPU demandes de ceux qui
ordonnancent les threads utilisateur au demarrage, et indique les origines
demandee et finale sans chemin ni parametres. Les marqueurs serie sont releves
toutes les 100 ms ; la latence de
l'hote et de la sortie serie ajoute de l'incertitude. Le premier rendu peut
preceder `onload`, et celui-ci ne garantit pas la fin des chargements
dynamiques. Une mesure incomplete signale les marqueurs manquants. Le lanceur
du test conserve un rapport partiel si seuls `onload` et/ou le pic RSS au
chargement manquent, puis echoue explicitement. Il attend volontairement trois
secondes entre le lancement du bureau et celui de Chromium.

Mesures provisoires du 25 novembre 2026 avec QEMU 11.1, WHPX, `qemu64`,
1 Gio de RAM, l'ancien binaire Chromium et une seule execution par
configuration (redirection `google.fr` vers `www.google.com`) :

| Mesure | 1 CPU utilisateur | 4 CPU utilisateur |
| --- | ---: | ---: |
| Entree noyau -> verification du script de demarrage | 18,49 s | 18,87 s |
| Lancement du bureau -> premiere image | 0,22 s | 0,25 s |
| Lancement de Chromium -> premier rendu Google | 50,21 s | 37,32 s |
| Lancement de QEMU -> premier rendu Google | 77,42 s | 65,21 s |
| RSS au sondage apres le premier rendu | 264,94 Mio | 243,09 Mio |
| Pic RSS au meme sondage | 266,11 Mio | 243,09 Mio |

La sonde GDB a lu les compteurs du noyau environ une seconde apres le premier
rendu. Ce sont des pages residentes par processus, incluant les pages
partagees ; le cout du noyau est exclu. L'ancien binaire ne fournit ni debut
de navigation ni `onload` : l'intervalle Chromium -> rendu inclut donc
initialisation et chargement et ne mesure pas ce dernier isolement. Ces
echantillons uniques ne suffisent pas a generaliser l'effet du SMP ; reseau,
chargements dynamiques et charge de l'hote peuvent varier.

La lecture de configuration du controleur 8042 est maintenant protegee contre
l'IRQ clavier ; l'IRQ souris reste masquee jusqu'a la fin des commandes et
leurs reponses ne consomment pas les octets du clavier. Les erreurs et
delais d'attente sont explicites. Une seconde mesure, avec cette correction,
le meme ancien binaire Chromium et la compilation Chromium suspendue, donne :

| Mesure murale, une execution par configuration | 1 CPU | 4 CPU |
| --- | ---: | ---: |
| Entree noyau -> verification du script de demarrage | 0,78 s | 0,87 s |
| Lancement du bureau -> premiere image | 0,22 s | 0,34 s |
| Lancement de Chromium -> commit de navigation | 18,16 s | 20,32 s |
| Lancement de Chromium -> premier rendu Google | 56,18 s | 42,91 s |
| Observation de creation du journal serie -> premier rendu | 65,34 s | 52,54 s |

Ces nouveaux temps ne sont pas un releve de RAM ; les RSS ci-dessus restent
ceux des executions precedant la correction 8042. Les marqueurs sont scrutes
toutes les 100 ms et l'origine du dernier intervalle est l'observation du
fichier serie, pas exactement le lancement de QEMU. Le premier rendu ne
garantit pas la fin du chargement. La comparaison de ces deux essais ne
constitue pas un benchmark statistique du SMP.

Le `content_shell` reconstruit avec les patchs de mesure (debut de
navigation, `onload`, pic RSS) et `chromium-alos-gfx-font-fallback.patch`
(implementation Skia de `gfx::GetFallbackFont(s)` pour ALOS, absente au lien
final) s'arretait d'abord apres la resolution DNS avec `stack-protector:
stack corruption detected` (sortie 134). `__stack_chk_fail` affiche maintenant
l'adresse de retour de la fonction fautive ; elle a designe
`icu_74::LocaleCacheKey<SharedDateFormatSymbols>::createObject`, dont le
tampon de pile `char type[256]` est rempli par `uprv_strncpy`. Le `strncpy` de
la libc ALOS ecrivait `n + 1` octets quand la source etait plus courte que `n`
(le NUL copie ne decrementait pas `n` avant le remplissage) et `strncat`
ecrivait son NUL un octet trop loin dans le meme cas. Les deux sont corriges
et couverts par `libc-common-test`. Mesures du 25 novembre 2026 avec ce
binaire, QEMU 11.1, WHPX, `qemu64`, 1 Gio de RAM et une seule execution par
configuration (`google.fr` -> `www.google.com`) :

| Mesure murale | 1 CPU | 4 CPU |
| --- | ---: | ---: |
| Entree noyau -> verification du script de demarrage | 0,76 s | 1,26 s |
| Lancement du bureau -> premiere image | 0,25 s | 0,22 s |
| Lancement de Chromium -> debut de navigation | 6,33 s | 7,23 s |
| Debut de navigation -> premier rendu Google | 40,62 s | 55,21 s |
| Debut de navigation -> `onload` du document principal | 116,39 s | 132,01 s |
| Pic RSS du processus Chromium a la fin du chargement | 274,27 Mio | 273,32 Mio |

Avec un seul echantillon, 4 CPU ne sont pas plus rapides : le renderer est
mono-processus et chaque entree noyau des AP est encore servie par le BSP.
Le reseau reel et la charge de l'hote ajoutent de la variabilite.

Le lancement depuis le desktop est desormais asynchrone visuellement. Les ELF
statiques dont un `PT_LOAD` depasse 16 Mio sont enregistres comme mappings
prives et charges a la demande, par lots initialement limités à huit pages
(32 Kio). L'ancien chargeur eager
lisait les 221,7 Mio de `content_shell` dans `execve`, ce qui gelait le
compositeur pendant la lecture. Le TLS est egalement fault-in avant sa copie.
Le desktop ouvre immediatement une fenetre "lancement..." puis la remplace
lorsque Chromium etablit sa connexion GUI.

La page de demarrage du lanceur est `file:///share/chromium-home.html`, sans
dependance reseau ; un champ et un lien permettent ensuite d'ouvrir Google.
Mesure du 25 novembre 2026, QEMU 11.1, WHPX, `qemu64`, 2 CPU, 1 Gio :

| Mesure murale | Nouveau lancement |
| --- | ---: |
| `execve` vers debut de navigation Chromium | 3,54 s |
| Debut de navigation vers premier rendu | 17,91 s |
| Debut de navigation vers `onload` local | 15,58 s |
| Pic RSS a la fin du chargement local | 105,41 Mio |

Cette mesure unique ne couvre pas le rendement reseau de Google. Dans la
navigation Google precedente, la partie reseau/rendu reste nettement plus
lente ; le gain ici evite le blocage du bureau et rend l'application visible
immediatement. `-Runtime -Cpu qemu64 -Smp 2 -Accel whpx` passe apres ce
chargement a la demande et les nouvelles invalidations TLB.

Optimisations materielles et SMP du 25 novembre 2026 : IOAPIC + timer LAPIC
1000 Hz sur le BSP (`src/arch/x86_64/apic.c`, zero decrochage PIC sous WHPX),
`syscall`/`sysretq` per-CPU dans le noyau et la libc (avec `content_shell`
relie), cache de blocs Ext2 LRU write-back en RAM (`src/fs/block_cache.c`,
4096 blocs / 16 Mio max, flush avant `ata_flush`), `-Cpu max` (AVX/XSAVE) et
`-Smp 4` par defaut dans `run.ps1`, verrous SMP (PMM, kheap, futex, VM/VMM,
per-CPU) et execution directe sur les AP des syscalls non bloquants et fautes
de page anonymes. Mesures du 25 novembre 2026, QEMU 11.1, WHPX, `max`, 4 CPU,
1 Gio (une execution par page) :

| Mesure murale (4 CPU, `-Cpu max`, WHPX) | Page locale (`chromium-home.html`) | Google (`google.fr` -> `www.google.com`) |
| --- | ---: | ---: |
| Entree noyau -> script de demarrage | 0,86 s | 0,98 s |
| Lancement du bureau -> premiere image | 0,23 s | 0,11 s |
| `execve` Chromium -> debut de navigation | 3,43 s | 3,37 s |
| Debut de navigation -> premier rendu | 12,50 s | 29,13 s |
| Debut de navigation -> `onload` | 10,07 s | 69,60 s |
| Pic RSS a la fin du chargement | 105,25 Mio | 161,36 Mio |

Validations associees : suite par defaut (`-Cpu max -Smp 4 -Accel whpx`),
`-Runtime` (`-Cpu max -Smp 4 -Accel whpx` et `-Cpu qemu64 -Smp 2 -Accel tcg`),
`-DesktopInputTest -Cpu max -Smp 4 -Accel whpx` : tous PASS (`smp-test` confirme
les syscalls et fautes anonymes executes directement sur AP).

Le lancement interactif via `run-debug.ps1` essaie WHPX puis TCG avec
`-Accel auto` et quatre vCPU. Les paramètres `-Accel tcg` et `-Smp` permettent
de reprendre la configuration du journal précédent. Chromium garde son
renderer dans le même processus. Les nouveaux threads peuvent démarrer
directement sur un AP après leur rattachement au processus. Voir [SMP](SMP.md).

Les connexions TCP natives sortantes allouent une fenêtre de réception de
32 Kio, avec un MSS annoncé de 1460 octets pour les SYN natifs. La réception
copie le tampon circulaire par plages et réveille les lecteurs à l'arrivée
des premières données ou d'une fin de flux. Un compteur TCP préserve la
notification epoll en mode edge-triggered si le tampon se remplit à nouveau
entre deux scans.

Le relevé interactif du 26 novembre à quatre vCPU et avec `-Accel auto`
indique 11,43 s entre navigation et premier rendu de la page locale.
Sur jw.org, les marqueurs indiquent 12,30 s avant le commit et 159,38 s
entre le commit et le premier rendu. Le renderer a été déclaré non
répondant dans cet intervalle. Le journal suit le mode demandé par le
lanceur et ne précise pas l'accélérateur effectivement sélectionné.

Après ce relevé, le pilote VirtIO-net remplit la file RX exposée par le
périphérique jusqu'à 256 buffers de 2 Kio. Le journal indique le nombre de
descripteurs et de buffers disponibles au démarrage. Le premier constat
d'une file entièrement consommée avant drainage est journalisé séparément.
Les connexions TCP sortantes gardent les données arrivées dans le
désordre dans leur fenêtre de 32 Kio, avec un bitmap de 4 Kio par
connexion. L'ACK et la livraison à Chromium avancent quand les octets
manquants arrivent. Le BSP continue de traiter les E/S réseau. La
retransmission locale complète reste à implémenter.

Le relevé suivant montre 256 descripteurs et 256 buffers RX fournis.
Le chargement de jw.org affiche un premier rendu après 119,59 s, dont
24,16 s avant le commit et 95,43 s après. Une création Ext2 apparaît en
deux lignes séparées de 6,17 s. Le code émet ces lignes après la mise à
jour de l'inode et du répertoire. Ce délai ne mesure donc pas ces écritures.

Les créations et suppressions Ext2 sont ensuite passées à un seul
message de niveau debug. Lors d'un sync Ext2, les messages
`Slow block writeback` et `Slow ATA cache flush` signalent chaque étape
qui prend au moins 100 ms. Le pilote ATA réutilise l'état confirmé par
le dernier flush réussi tant qu'aucune commande d'écriture n'a été tentée.

Dans le relevé suivant, jw.org atteint son premier rendu en 108,98 s,
dont 15,81 s avant le commit et 93,17 s après. Aucun des deux messages de
sync lente n'apparaît pendant ce chargement. Le résolveur a rejeté une
réponse proche de la relance de 250 ms, après avoir changé d'identifiant.
La relance réutilise désormais l'identifiant de la requête en cours.
Après réception des octets manquants, TCP journalise les trous de
réception qui ont duré au moins 250 ms.

Le résolveur accepte maintenant jusqu'à 16 noms distincts en vol sur le
BSP. Les demandes A identiques partagent une transaction et sa file
d'attente, avec une échéance par appelant. Le cache de 64 entrées expire
selon le TTL et le délai de relance s'ajuste entre 100 et 1 000 ms selon
les réponses sans retransmission. La réception vérifie le serveur, les
ports, l'identifiant, la question et le propriétaire des enregistrements.
`getaddrinfo` expose toujours une adresse IPv4 par nom. Ces choix reprennent
le partage de transactions de [systemd-resolved](https://github.com/systemd/systemd/blob/main/src/resolve/resolved-dns-scope.c#L1079),
le regroupement des questions de [mDNSResponder](https://github.com/apple-oss-distributions/mDNSResponder/blob/main/mDNSCore/mDNS.c#L12028)
et les délais adaptatifs du [client DNS Windows](https://learn.microsoft.com/en-us/windows-server/networking/dns/queries-lookups#dns-query-adaptive-time-out).

Pour les grands ELF chargés à la demande, une faute qui prolonge la lecture
précédente passe à un lot de 32 pages (128 Kio). Une lecture spéculative
courte ou une allocation de tampon trop grande revient à la seule page
demandée. Le lancement et la navigation vers la page locale restent deux
jalons distincts. Le DNS concurrent et la lecture anticipée n'ont pas
été compilés ni exécutés.

Le relevé suivant montre un premier lancement arrêté par un défaut
d'instruction au RIP `0x00400000`, avec une adresse de faute à zéro.
Au second lancement, le premier rendu local arrive après 24,57 s et
celui de jw.org après 160,03 s, dont 32,35 s avant le commit. La
préparation d'`execve` rendait auparavant le thread temporaire éligible
sur les AP avant le transfert de son image. Cette image reste désormais
privée jusqu'à son installation dans le thread appelant et sa page
d'entrée est chargée sur le BSP. La correction reste à valider en VM.

Acceleration QEMU (`-Accel tcg|whpx|auto`, defaut `tcg`) dans `test-vm.ps1`,
`test-gpu.ps1` et `run.ps1` : `whpx` ajoute `-accel whpx` (irqchip noyau WHPX par defaut),
`auto` ajoute `-accel whpx -accel tcg` (repli natif de QEMU si WHPX ne s'initialise pas).
Avertissement QEMU 11.1 inoffensif : `Ignoring request for interrupt vector 0`.
Observe le 2026-11-25 (QEMU 11.1.0, `-SkipBuild`, duree murale du script) :

- suite par defaut `qemu64` : PASS `tcg` 17-27 s, PASS `whpx` 47 s (3 executions),
  PASS `auto` 57 s ; `whpx,kernel-irqchip=off` PASS 58 s ; `whpx -Cpu max` PASS 132 s ;
- `test-gpu.ps1` : PASS en `tcg` et `whpx` (5 s chacun) ; `run.ps1 run -Accel whpx|auto`
  demarre jusqu'au DHCP ;
- `-Runtime` : PASS `tcg` 53 s ; en `whpx`, timeout a 180 s puis, avec
  `-TimeoutSeconds 600`, FAIL `pthread-test` ligne 129 (delta memoire des threads detaches
  apres une grace de 20 ms, reaper ralenti par la journalisation serie), ~190 s.

Ces mesures historiques precedent l'activation du DMA ATA ; elles ne
representent pas necessairement les performances actuelles. WHPX accelerait
le calcul (compteur multithread ~10 s contre ~44 s en TCG), mais chaque
acces port E/S (ATA PIO, octet serie COM1) est une sortie VM couteuse : le montage/lecture
disque et les ~2,4 Mo de journal serie dominaient ces suites.

Test `//net` : lancer un serveur HTTP sur l'hote dans un dossier contenant `hello.txt`
(texte : `hello from the ALOS host`), puis le smoke (10.0.2.2 = l'hote vu de QEMU user-net) :

```powershell
python -I -m http.server 8123 --bind 127.0.0.1 --directory <dossier>
.\ports\chromium\scripts\test-vm.ps1 -SkipBuild -V8SmokePath "$U\out\alos-net\net_http_smoke" -V8Marker "net-http-smoke: PASS" -BaseSmokeOnly
.\ports\chromium\scripts\test-vm.ps1 -SkipBuild -V8SmokePath "$U\out\alos-net\net_http_smoke" -V8Args "http://example.com/" -V8Marker "net-http-smoke: url=" -BaseSmokeOnly
```

HTTPS public et refus d'une autorite inconnue sur un serveur TLS local :

```powershell
.\ports\chromium\scripts\test-vm.ps1 -SkipBuild -V8SmokePath "$U\out\alos-net\net_http_smoke" -V8Args 'https://example.com/' -V8Marker 'url=https://example.com/ error=0 (net::OK) status=200' -BaseSmokeOnly -Cpu qemu64
docker run --rm -d --name alos-tls-fixture -p 127.0.0.1:18123:8443 alos-runtime sh -c 'openssl req -x509 -newkey rsa:2048 -nodes -keyout /tmp/key.pem -out /tmp/cert.pem -days 2 -subj /CN=10.0.2.2 -addext subjectAltName=IP:10.0.2.2 -addext basicConstraints=critical,CA:FALSE && exec openssl s_server -accept 8443 -cert /tmp/cert.pem -key /tmp/key.pem -www'
try {
    .\ports\chromium\scripts\test-vm.ps1 -SkipBuild -V8SmokePath "$U\out\alos-net\net_http_smoke" -V8Args 'https://10.0.2.2:18123/' -V8Marker 'SSL_CONNECT phase=2 {"net_error":-202}' -BaseSmokeOnly -Cpu qemu64
} finally {
    docker stop alos-tls-fixture
}
```

### Pieges connus

- **Permissions de commit/push** : une commande combinee (doc + commit + push de la politique
  `MAP_JIT`) a ete refusee par le controle de permissions ; elle est passee apres un accord
  explicite de l'utilisateur. Pas de `git commit -a` : des binaires generes sont suivis
  (`fs_root/bin/*`, `src/userland/<programme>`, `libc.a`, `artifacts-rust-vm/`) ; ajouter les
  fichiers un a un. `git checkout -- artifacts-rust-vm` restaure ce dossier si un
  `rm -rf artifacts-*` l'a efface.
- **Rebuild complet** apres changement de `symbol_level` (defaut 0), `cc_wrapper` ou args ;
  `-Ccache` amortit. Les profils `out/alos`, `alos-v8full`, `alos-runloop`, `alos-net`,
  `alos-skia`, `alos-blink` recompilent chacun `base`/`abseil`/`boringssl`/`perfetto` (args
  differents) : unifier les args serait un gain (`ports/chromium/BUILD-SPEED.md`).
- **Bind-mounts NTFS** (`/libcxx`, `/alos`, sources) : une compilation en cache y coute 4,6 s
  contre 0,01 s sur ext4. Utiliser le mode volume. `alos-repo` n'est synchronise que par
  `build-chromium.ps1` : apres modification de la libc ou d'en-tetes, relancer ce script (ou
  la copie `tar` qu'il fait) avant un `ninja` manuel ; reconstruire `libc.a` par `test-vm.ps1`
  (etape de build) d'abord.
- **Ecritures** : des litteraux `\n`/`\b` ecrits via certains outils ont ete corrompus
  (nouvelles lignes reelles dans des chaines C, `\b` -> backspace). Relire apres ecriture.
- **GN** charge les dependances de TOUTES les cibles d'un BUILD (tests compris) : d'ou le
  patch `chromium-alos-skip-test-targets` (`test()` = `group` vide). Patchs idempotents
  (`git apply --reverse --check`), listes dans `build-chromium.ps1`.
- **Echecs numeriques historiques** (`base-math-test`, `native-compat-test`
  ldexp ERANGE) : corriges et revalides dans la suite `-Runtime -Fleet`.
- Options socket (TOS, multicast...) : constantes presentes, `setsockopt` -> ENOPROTOOPT ;
  `connect()` non bloquant bloque ~ le temps de l'ARP (borne ~1 s) ; `getpeereid` -> ENOTSUP.

### Reactivite SMP et allocateur (2026-11-28)

Sous WHPX (4 vCPU), jw.org passe de 187,6 s a 129,3 s jusqu'au premier
affichage apres les changements de `docs/SMP.md` (futex parques sur les AP,
migration vers les AP inactifs, ATA sur IRQ). L'echantillonnage `kprof` du
RIP montre ensuite qu'environ 70 % du CPU utilisateur de content_shell etait
dans l'ancien `malloc` libc (`use_partition_alloc_as_malloc=false`). Le
nouvel allocateur ne profite a Chromium qu'apres un relink de content_shell
avec la nouvelle `libc.a` (`test-vm.ps1` pour la libc, puis
`build-chromium.ps1`).

### Chargement de jw.org : mesures et outils (2026-11-29)

Sous WHPX (4 vCPU), jw.org atteint le premier rendu en 2,07 s et onload en
2,62 s (mediane de 5 runs, commit `84a4af5`). Reference : Edge en navigation
privee apres `ipconfig /flushdns`, cache desactive, environ 0,7 s.

- Le journal reseau de Chromium fonctionne :
  `--log-net-log=/netlog.json`. content_shell ne se termine pas a la
  fermeture de la fenetre : forcer l'ecriture disque (par exemple avec
  `msync-test`) avant d'extraire le fichier.
- Le tracage Perfetto (`--trace-startup`, `--trace-config-file`) n'ecrit
  rien : `--trace-to-console` affiche « Tracing not initialized ».
- Sans reseau, `about:blank`, une page `data:` et un fichier local font leur
  premier rendu en 0,45 a 0,55 s, dont environ 0,41 s avant le commit, meme
  pour `about:blank`.
- La pile reseau a perdu deux defauts visibles dans ces journaux : la
  premiere requete DNS etait jetee faute d'entree ARP (280 ms, corrige par
  une file d'attente ARP), et la fenetre de reception TCP etait de 32 Kio
  (256 Kio avec window scale ; slirp ne negocie pas l'option, donc 64 Kio
  sous QEMU user-net).

### about:blank : ou partent les 0,41 s avant le commit (2026-12-02)

`test-vm.ps1 -ContentShellUrl about:blank` est accepte. Six runs WHPX,
`-Cpu max`, kprof (guide, navigation start -> commit) : 4 vCPU 410 / 419 /
425 ms, 1 vCPU 492 / 523 ms ; le nombre de CPU change peu le plancher.
Fenetre kprof de 500 ms couvrant l'essentiel de l'intervalle (4 vCPU) : le
BSP execute 286 ticks Ring 3, 88 noyau, 9 idle ; les AP sont inactifs (AP1
12 ticks occupes sur 581). Ces ~290 ms sont donc du calcul sur un seul thread
(le profil RIP est plat : initialisation ICU `XLikelySubtagsData::load`,
`IsolateGroup`, singletons Blink, `PartitionBucket::SlowPathAlloc`), pas
une attente ni un defaut du planificateur. Les fautes de page de la fenetre
(~1700 anonymes, ~330 readaround) restent inferieures a 90 ms de noyau.
Pas de correctif noyau identifie : le gain passe par moins de travail
d'initialisation dans content_shell ou par l'execution de ce thread sur les
AP en parallele de l'I/O, pas par un chemin noyau lent.

### Prochaines etapes, dans l'ordre

1. **SMP et COW** : renforcer les tests concurrents, mesurer Chromium et
   conserver la serialisation des services noyau tant que ceux-ci ne sont pas
   reentrants.
2. **Skia GPU / virgl** : virtio-gpu 3D + Mesa, ou SwiftShader/ANGLE logiciels ;
   pilotes reels via `src/drivers/gpu` (`docs/DRIVERS.md` section 13).
