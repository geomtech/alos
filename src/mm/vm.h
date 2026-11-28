/* src/mm/vm.h - Regions virtuelles par processus */
#ifndef VM_H
#define VM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../include/vminfo.h"

struct process;
struct vm_area;
struct open_file_description;

int64_t vm_mmap(struct process *process, uint64_t address, uint64_t length,
                 int prot, int flags, int fd, int64_t offset);
int vm_map_image_file(struct process *process, const char *path,
                      uint64_t address, uint64_t memory_size,
                      uint64_t file_offset, uint64_t file_size, int prot);
int vm_munmap(struct process *process, uint64_t address, uint64_t length);
void vm_log_failure(const char *op, int64_t error, uint64_t address,
                    uint64_t length, uint64_t arg);
int vm_mprotect(struct process *process, uint64_t address, uint64_t length,
                 int prot);
int vm_madvise(struct process *process, uint64_t address, uint64_t length,
               int advice);
int vm_msync(struct process *process, uint64_t address, uint64_t length, int flags);
/* fsync : recolte les pages MAP_SHARED sales de tous les processus mappant le
 * fichier et les ecrit (sans flush peripherique ni file_io_lock tenu). */
int vm_sync_file(struct open_file_description *file);
int vm_mincore(struct process *process, uint64_t address, uint64_t length,
                unsigned char *vector);
typedef enum {
  VM_FAULT_UNHANDLED,
  VM_FAULT_HANDLED,
  VM_FAULT_BACKING_ERROR
} vm_fault_result_t;
vm_fault_result_t vm_handle_fault(struct process *process, uint64_t address,
                                  uint64_t error_code);
bool vm_try_ap_mmap_anon(struct process *process, uint64_t address,
                         uint64_t length, int prot, int flags,
                         int64_t *out_result);
bool vm_try_ap_mprotect(struct process *process, uint64_t address,
                        uint64_t length, int prot, int *out_result);
bool vm_try_ap_anon_fault(struct process *process, uint64_t cr2,
                          uint64_t error_code);
int vm_clone_areas(const struct process *parent, struct process *child);
void vm_cleanup(struct process *process);
void vm_get_info(struct process *process, vm_info_t *info);

#endif
