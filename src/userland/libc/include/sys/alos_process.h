#ifndef _SYS_ALOS_PROCESS_H
#define _SYS_ALOS_PROCESS_H
#ifdef __cplusplus
extern "C" {
#endif
/* Longueur maximale du nom de debug natif, sans le terminateur. */
#define ALOS_PROCESS_TITLE_MAX 31
/* Modifie le nom de debug natif, pas les arguments ELF ; ENAMETOOLONG au-dela
   de ALOS_PROCESS_TITLE_MAX octets. */
int alos_set_process_title(const char *title);
#ifdef __cplusplus
}
#endif
#endif
