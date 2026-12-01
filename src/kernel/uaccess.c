/* src/kernel/uaccess.c - Acces controles a la memoire userland */
#include "uaccess.h"
#include "../include/errno.h"
#include "../include/memlayout.h"
#include "../include/string.h"
#include "../mm/vmm.h"
#include "../mm/vm.h"
#include "process.h"
#include <stdint.h>

static page_directory_t *current_user_directory(void) {
  process_t *process = process_current();
  if (process == NULL || process->pml4 == NULL) {
    return NULL;
  }
  return (page_directory_t *)process->pml4;
}

static bool user_page_writable(page_directory_t *directory, uint64_t page);

bool user_range_valid(const void *address, size_t size, bool write) {
  if (size == 0) {
    return true;
  }

  uint64_t start = (uint64_t)address;
  uint64_t end = start + size - 1;
  if (end < start || !is_user_address(start) || !is_user_address(end)) {
    return false;
  }

  page_directory_t *directory = current_user_directory();
  if (directory == NULL) {
    return false;
  }

  uint64_t page = PAGE_ALIGN_DOWN(start);
  uint64_t last_page = PAGE_ALIGN_DOWN(end);
  for (;;) {
    vmm_mapping_info_t mapping;
    if (vmm_query_mapping(directory, page, &mapping) != 0 &&
        vm_handle_fault(process_current(), page, 4 | (write ? 2 : 0)) !=
            VM_FAULT_HANDLED) {
      return false;
    }
    if (write && !user_page_writable(directory, page)) {
      return false;
    }
    if (vmm_query_mapping(directory, page, &mapping) != 0 ||
        !(mapping.raw_entry & PAGE_PRESENT) ||
        !(mapping.raw_entry & PAGE_USER) ||
        (write && !(mapping.raw_entry & PAGE_RW))) {
      return false;
    }
    if (page == last_page) {
      break;
    }
    page += PAGE_SIZE;
  }
  return true;
}

/* Rompt au besoin le partage copy-on-write d'une page user presente. En cas
 * d'echec d'allocation de la copie, l'acces echoue (EFAULT cote appelant). */
static bool user_page_writable(page_directory_t *directory, uint64_t page) {
  vmm_mapping_info_t mapping;
  if (vmm_query_mapping(directory, page, &mapping) != 0) return false;
  if ((mapping.raw_entry & (PAGE_PRESENT | PAGE_RW | PAGE_COW)) ==
      (PAGE_PRESENT | PAGE_COW)) {
    if (vm_handle_fault(process_current(), page, 4 | 2 | 1) !=
        VM_FAULT_HANDLED ||
        vmm_query_mapping(directory, page, &mapping) != 0) {
      return false;
    }
  }
  return (mapping.raw_entry & PAGE_RW) != 0;
}

static int copy_user_pages(void *destination, const void *source, size_t size,
                           bool destination_is_user) {
  if (size == 0) {
    return 0;
  }
  if (destination == NULL || source == NULL) {
    return -1;
  }

  const void *user_address = destination_is_user ? destination : source;
  if (!user_range_valid(user_address, size, destination_is_user)) {
    return -1;
  }

  page_directory_t *directory = current_user_directory();
  uint8_t *kernel_bytes = destination_is_user ? (uint8_t *)source
                                               : (uint8_t *)destination;
  uint64_t user_cursor = (uint64_t)user_address;
  size_t remaining = size;

  while (remaining > 0) {
    uint64_t page_offset = user_cursor & (PAGE_SIZE - 1);
    size_t chunk = PAGE_SIZE - page_offset;
    if (chunk > remaining) {
      chunk = remaining;
    }

    /* Une page validee peut etre redevenue copy-on-write (fork concurrent). */
    if (destination_is_user &&
        !user_page_writable(directory, PAGE_ALIGN_DOWN(user_cursor))) {
      return -1;
    }
    uint64_t physical = vmm_get_phys_addr(directory, user_cursor);
    if (physical == 0) {
      return -1;
    }
    uint8_t *mapped = (uint8_t *)vmm_phys_to_virt(physical);

    if (destination_is_user) {
      memcpy(mapped, kernel_bytes, chunk);
    } else {
      memcpy(kernel_bytes, mapped, chunk);
    }

    kernel_bytes += chunk;
    user_cursor += chunk;
    remaining -= chunk;
  }
  return 0;
}

bool user_range_present(const void *address, size_t size, bool write) {
  if (size == 0) {
    return true;
  }

  uint64_t start = (uint64_t)address;
  uint64_t end = start + size - 1;
  if (end < start || !is_user_address(start) || !is_user_address(end)) {
    return false;
  }

  page_directory_t *directory = current_user_directory();
  if (directory == NULL) {
    return false;
  }

  uint64_t page = PAGE_ALIGN_DOWN(start);
  uint64_t last_page = PAGE_ALIGN_DOWN(end);
  for (;;) {
    vmm_mapping_info_t mapping;
    if (vmm_query_mapping(directory, page, &mapping) != 0 ||
        !(mapping.raw_entry & PAGE_PRESENT) ||
        !(mapping.raw_entry & PAGE_USER) ||
        (write && (!(mapping.raw_entry & PAGE_RW) ||
                   (mapping.raw_entry & PAGE_COW)))) {
      return false;
    }
    if (page == last_page) {
      break;
    }
    page += PAGE_SIZE;
  }
  return true;
}

static int copy_user_pages_nofault(void *destination, const void *source,
                                   size_t size, bool destination_is_user) {
  if (size == 0) {
    return 0;
  }
  if (destination == NULL || source == NULL) {
    return -1;
  }

  const void *user_address = destination_is_user ? destination : source;
  if (!user_range_present(user_address, size, destination_is_user)) {
    return -1;
  }

  page_directory_t *directory = current_user_directory();
  uint8_t *kernel_bytes = destination_is_user ? (uint8_t *)source
                                               : (uint8_t *)destination;
  uint64_t user_cursor = (uint64_t)user_address;
  size_t remaining = size;

  while (remaining > 0) {
    uint64_t page_offset = user_cursor & (PAGE_SIZE - 1);
    size_t chunk = PAGE_SIZE - page_offset;
    if (chunk > remaining) {
      chunk = remaining;
    }

    vmm_mapping_info_t mapping;
    if (vmm_query_mapping(directory, user_cursor, &mapping) != 0 ||
        !(mapping.raw_entry & PAGE_PRESENT) ||
        !(mapping.raw_entry & PAGE_USER) ||
        (destination_is_user && (!(mapping.raw_entry & PAGE_RW) ||
                                 (mapping.raw_entry & PAGE_COW)))) {
      return -1;
    }
    uint8_t *mapped = (uint8_t *)vmm_phys_to_virt(mapping.physical_address);

    if (destination_is_user) {
      memcpy(mapped, kernel_bytes, chunk);
    } else {
      memcpy(kernel_bytes, mapped, chunk);
    }

    kernel_bytes += chunk;
    user_cursor += chunk;
    remaining -= chunk;
  }
  return 0;
}

int copy_from_user(void *destination, const void *source, size_t size) {
  return copy_user_pages(destination, source, size, false);
}

int copy_to_user(void *destination, const void *source, size_t size) {
  return copy_user_pages(destination, source, size, true);
}

int copy_from_user_nofault(void *destination, const void *source, size_t size) {
  return copy_user_pages_nofault(destination, source, size, false);
}

int copy_to_user_nofault(void *destination, const void *source, size_t size) {
  return copy_user_pages_nofault(destination, source, size, true);
}

int copy_string_from_user(char *destination, const char *source,
                          size_t destination_size) {
  if (!destination || !destination_size) return -EFAULT;
  page_directory_t *directory = current_user_directory();
  uint64_t cursor = (uint64_t)source;
  size_t copied = 0;
  while (directory && source && is_user_address(cursor) &&
         copied < destination_size) {
    vmm_mapping_info_t mapping;
    if (vmm_query_mapping(directory, cursor, &mapping) != 0 &&
        (vm_handle_fault(process_current(), cursor, 4) != VM_FAULT_HANDLED ||
         vmm_query_mapping(directory, cursor, &mapping) != 0))
      break;
    if ((mapping.raw_entry & (PAGE_PRESENT | PAGE_USER)) !=
        (PAGE_PRESENT | PAGE_USER))
      break;
    size_t available = PAGE_SIZE - (cursor & (PAGE_SIZE - 1));
    if (available > destination_size - copied)
      available = destination_size - copied;
    const char *mapped = vmm_phys_to_virt(mapping.physical_address);
    for (size_t i = 0; i < available; i++) {
      char value = mapped[i];
      destination[copied++] = value;
      if (!value) return 0;
    }
    cursor += available;
  }

  if (copied == destination_size) {
    destination[destination_size - 1] = '\0';
    return -ENAMETOOLONG;
  }
  destination[0] = '\0';
  return -EFAULT;
}
