# Desktop graphique ALOS

## Architecture

La GUI officielle est un serveur d'affichage userland multiprocessus :

```text
kernel
  framebuffer + input
  IPC local + mémoire partagée
          |
          v
/bin/gui
  desktop + compositeur + window manager
  launcher + barre des tâches
          |
          v
libgui.a
          |
          +-- /bin/gui-demo
          +-- futures applications ELF
```

`/bin/gui` est le seul processus autorisé à mapper le framebuffer et à lire
les événements matériels. Une application ne reçoit jamais de pointeur vers
la mémoire d'une autre application : elle dessine dans une surface ARGB
allouée par `shm_create()`, puis transmet la capacité SHM au desktop par IPC.

L'ancienne interface monolithique n'est plus construite ni installée. `/bin/gui`
est l'unique bureau fourni par l'image système.

La construction conserve les utilitaires de `src/userland/cmd/`, dont le
shell avec autocompletion, dans `/bin`. `make disk.img` reconstruit ces
programmes et le desktop avant de regenerer l'image. `make verify-gui-image`
verifie que `/bin/gui` contient bien le desktop et que `/bin/gui-test` est
absent.

## Processus et isolation

Chaque application graphique est un ELF userland normal, lancé avec
`fork()` puis `execve()`. Le desktop ne contient aucun code spécifique à une
application. Au lancement, il ouvre immédiatement une fenêtre temporaire
`lancement...`; elle reste interactive et est remplacée sur place lorsque le
client établit sa connexion IPC. Ainsi, le chargement d'un grand ELF ne laisse
pas le clic sans retour visuel.

Les primitives kernel ajoutées restent génériques :

- services IPC nommés et connexions bidirectionnelles ;
- messages copiés, bornés à 2048 octets ;
- passage contrôlé d'un descripteur SHM ;
- objets SHM paginés et comptés par références ;
- descripteurs IPC/SHM fermés automatiquement lors de `execve()` ;
- déconnexion automatique lors de la terminaison d'un processus ;
- propriété exclusive du framebuffer et de la file d'entrée.

Le desktop associe chaque fenêtre à la connexion IPC attribuée par le kernel.
Un client ne peut donc pas revendiquer une fenêtre appartenant à une autre
connexion. La mort d'un client ferme toutes ses fenêtres sans arrêter le
desktop.

## Fenêtres

Le window manager gère :

- z-order et fenêtre active ;
- focus clavier et événements souris traduits en coordonnées clientes ;
- capture souris pendant un déplacement ou redimensionnement ;
- clipping de la surface dans la zone cliente ;
- barre de titre, bordure et boutons fermer/minimiser/maximiser ;
- états normal, minimisé, maximisé, split gauche et split droite ;
- restauration de la géométrie normale ;
- taskbar avec activation, minimisation et restauration ;
- plusieurs applications et fenêtres simultanées.

Glisser une fenêtre sur le bord gauche ou droit active le split screen.
Le bouton de maximisation restaure également une fenêtre maximisée ou en
split.

## Apparence et police

Le bureau, le panneau et les décorations utilisent une palette sombre avec
des indicateurs de focus et des pictogrammes distincts pour les commandes de
fenêtre ; une commande désactivée par l'application reste inerte. Les textes
du serveur sont rendus avec **GeomTech Sans** Regular et
Semibold, via FreeType avec anticrénelage. Le hinting est désactivé pour
limiter l'utilisation de la pile userland. Les textes longs sont tronqués à
la largeur disponible ; le rendu décode l'UTF-8 mais n'implémente pas la
composition complexe ou bidirectionnelle. Chaque application conserve le
contrôle de sa propre surface et de sa typographie.

Les TTF nécessaires et leurs notices sont dans
`disk_structure/share/fonts/` : le staging existant les installe dans
`/share/fonts/` sans dépendre d'un chemin hôte. Leur licence est
`/share/fonts/OFL-1.1.txt` (SIL OFL 1.1, notices Inter et GeomTech).
Si Regular est inaccessible ou invalide, le bureau utilise la police bitmap
intégrée ; si Semibold est indisponible, il utilise Regular.

Les régressions ciblées se compilent avec
`make -C src/userland desktop-font-test desktop-wm-test` et se lancent dans
ALOS après copie des exécutables dans `/bin` d'une image de test ; ils ne sont
pas installés par défaut. Le premier test utilise les fichiers de police
installés ; son argument `fallback` vérifie le repli bitmap lorsque Regular
est absente. Le second vérifie notamment les commandes de fenêtre désactivées.

## Launcher

Le bouton **Apps** lit dynamiquement les manifestes de
`/share/applications/*.desktop`. Un manifeste minimal contient :

```ini
Name=GUI Demo
Exec=/bin/gui-demo
```

`Exec` doit être un chemin absolu sous `/bin`. Ajouter une application au hub
ne nécessite aucune modification de `/bin/gui`.

## Ajouter une application

1. Inclure `libgui/include/gui.h`.
2. Compiler un ELF userland séparé et le lier avec `libgui/libgui.a` puis
   `libc/libc.a`.
3. Installer l'ELF dans `/bin`.
4. Installer un manifeste dans `/share/applications`.

Exemple :

```c
#include <gui.h>

int main(void) {
  gui_window_t *window =
      gui_create_window("Application", 480, 320, GUI_WINDOW_DEFAULT);
  if (window == 0)
    return 1;

  gui_clear(window, 0xFFF4F7FA);
  gui_present(window, 0);

  for (;;) {
    gui_event_t event;
    if (gui_wait_event(window, &event, 100) < 0)
      break;

    if (event.type == GUI_EVENT_PAINT ||
        event.type == GUI_EVENT_RESIZE) {
      gui_clear(window, 0xFFF4F7FA);
      gui_present(window, 0);
    } else if (event.type == GUI_EVENT_CLOSE) {
      gui_destroy_window(window);
      return 0;
    }
  }
  return 1;
}
```

`/bin/gui-demo` constitue l'implémentation de référence : il reçoit paint,
resize, focus, clavier et souris, puis redessine sa propre surface.

## Limites actuelles

- format de surface unique : ARGB 32 bits ;
- un écran et un serveur d'affichage ;
- compositeur logiciel avec redraw complet ;
- aucun effet animé ou accélération GPU ;
- manifestes volontairement simples (`Name` et `Exec`).

Ces limites ne changent pas le modèle applicatif : les futures applications
restent des processus indépendants utilisant la même ABI.
