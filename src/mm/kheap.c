/* src/kheap.c - Kernel Heap Allocator avec Liste Chaînée */
#include "kheap.h"
#include "../kernel/thread.h"

/* Pointeur vers le premier bloc du heap */
static KHeapBlock* heap_start = NULL;

/* Taille totale du heap */
static size_t heap_total_size = 0;

/* Spinlock pour protéger l'accès concurrent au heap */
static spinlock_t heap_lock;

/**
 * Aligne une taille sur 8 octets (alignement naturel pour 64-bit).
 * Cela améliore les performances et évite des problèmes d'alignement.
 */
static inline size_t align8(size_t size)
{
    return (size + 7) & ~((size_t)7);
}

/**
 * Tente de découper un bloc en deux si l'espace restant est suffisant.
 * 
 * @param block Le bloc à découper
 * @param size La taille demandée (alignée)
 */
static void split_block(KHeapBlock* block, size_t size)
{
    /* 
     * On ne split que si l'espace restant peut contenir :
     * - Un nouveau header (sizeof(KHeapBlock))
     * - Au moins KHEAP_MIN_BLOCK_SIZE octets de données
     */
    size_t remaining = block->size - size;
    size_t min_split_size = sizeof(KHeapBlock) + KHEAP_MIN_BLOCK_SIZE;
    
    if (remaining >= min_split_size) {
        /* Calculer l'adresse du nouveau bloc */
        /* IMPORTANT: On cast en uint8_t* pour faire de l'arithmétique en octets */
        uint8_t* block_addr = (uint8_t*)block;
        uint8_t* new_block_addr = block_addr + sizeof(KHeapBlock) + size;
        
        KHeapBlock* new_block = (KHeapBlock*)new_block_addr;
        
        /* Initialiser le nouveau bloc libre */
        new_block->size = remaining - sizeof(KHeapBlock);
        new_block->is_free = true;
        new_block->next = block->next;
        
        /* Mettre à jour le bloc original */
        block->size = size;
        block->next = new_block;
    }
    /* Sinon, on laisse le bloc entier (un peu de gaspillage mais évite la fragmentation) */
}

/**
 * Tente de fusionner un bloc avec le suivant s'il est libre.
 * 
 * @param block Le bloc à fusionner
 */
static void coalesce_block(KHeapBlock* block)
{
    if (block == NULL || block->next == NULL) {
        return;
    }
    
    /* Vérification de sanité : le pointeur next doit être dans le heap */
    uint8_t* heap_end = (uint8_t*)heap_start + heap_total_size;
    if ((uint8_t*)block->next < (uint8_t*)heap_start || 
        (uint8_t*)block->next >= heap_end) {
        /* Corruption détectée ! */
        extern void console_puts(const char*);
        extern void console_put_hex64(uint64_t);
        console_puts("\n[KHEAP] CORRUPTION: block->next = 0x");
        console_put_hex64((uint64_t)block->next);
        console_puts(" is outside heap!\n");
        block->next = NULL;  /* Couper la chaîne pour éviter le crash */
        return;
    }
    
    /* Si le bloc suivant est libre, on le fusionne */
    if (block->next->is_free) {
        /* 
         * La nouvelle taille inclut :
         * - La taille des données du bloc suivant
         * - Le header du bloc suivant (qui disparaît)
         */
        block->size += sizeof(KHeapBlock) + block->next->size;
        block->next = block->next->next;
        
        /* Récursivement fusionner si le nouveau suivant est aussi libre */
        coalesce_block(block);
    }
}

/* ============================================ */
/*            Fonctions Publiques               */
/* ============================================ */

void kheap_init(void* start_addr, size_t size_bytes)
{
    /* Initialiser le spinlock du heap */
    spinlock_init(&heap_lock);
    
    if (start_addr == NULL || size_bytes < sizeof(KHeapBlock) + KHEAP_MIN_BLOCK_SIZE) {
        return;
    }
    
    heap_start = (KHeapBlock*)start_addr;
    heap_total_size = size_bytes;
    
    /* Créer le premier bloc qui couvre tout le heap */
    heap_start->size = size_bytes - sizeof(KHeapBlock);
    heap_start->is_free = true;
    heap_start->next = NULL;
}

static void* kmalloc_locked(size_t size)
{
    if (size == 0 || heap_start == NULL) {
        return NULL;
    }

    size = align8(size);
    if (size < KHEAP_MIN_BLOCK_SIZE) {
        size = KHEAP_MIN_BLOCK_SIZE;
    }

    KHeapBlock* current = heap_start;
    while (current != NULL) {
        if (current->is_free && current->size >= size) {
            split_block(current, size);
            current->is_free = false;
            return KHEAP_BLOCK_DATA(current);
        }
        current = current->next;
    }
    return NULL;
}

static void kfree_locked(void* ptr)
{
    if (ptr == NULL || heap_start == NULL) {
        return;
    }

    KHeapBlock* block = KHEAP_DATA_BLOCK(ptr);
    uint8_t* heap_end = (uint8_t*)heap_start + heap_total_size;
    if ((uint8_t*)block < (uint8_t*)heap_start || (uint8_t*)block >= heap_end) {
        return;
    }

    block->is_free = true;
    coalesce_block(block);

    KHeapBlock* current = heap_start;
    int max_iterations = 10000;
    while (current != NULL && max_iterations-- > 0) {
        if ((uint8_t*)current < (uint8_t*)heap_start ||
            (uint8_t*)current >= heap_end) {
            break;
        }
        if (current->is_free) {
            coalesce_block(current);
        }
        current = current->next;
    }
}

void* kmalloc(size_t size)
{
    if (size == 0 || heap_start == NULL) {
        return NULL;
    }

    uint64_t flags = spinlock_irqsave(&heap_lock);
    void* ptr = kmalloc_locked(size);
    spinlock_irqrestore(&heap_lock, flags);
    return ptr;
}

void kfree(void* ptr)
{
    if (ptr == NULL || heap_start == NULL) {
        return;
    }

    uint64_t flags = spinlock_irqsave(&heap_lock);
    kfree_locked(ptr);
    spinlock_irqrestore(&heap_lock, flags);
}

void* krealloc(void* ptr, size_t new_size)
{
    if (ptr == NULL) {
        return kmalloc(new_size);
    }

    if (new_size == 0) {
        kfree(ptr);
        return NULL;
    }

    if (heap_start == NULL) {
        return NULL;
    }

    uint64_t flags = spinlock_irqsave(&heap_lock);

    KHeapBlock* block = KHEAP_DATA_BLOCK(ptr);
    uint8_t* heap_end = (uint8_t*)heap_start + heap_total_size;
    if ((uint8_t*)block < (uint8_t*)heap_start || (uint8_t*)block >= heap_end ||
        block->is_free) {
        void* fallback = kmalloc_locked(new_size);
        spinlock_irqrestore(&heap_lock, flags);
        return fallback;
    }

    size_t old_size = block->size;
    size_t aligned_size = align8(new_size);
    if (aligned_size < KHEAP_MIN_BLOCK_SIZE) {
        aligned_size = KHEAP_MIN_BLOCK_SIZE;
    }
    if (aligned_size <= old_size) {
        spinlock_irqrestore(&heap_lock, flags);
        return ptr;
    }

    void* new_ptr = kmalloc_locked(aligned_size);
    if (new_ptr == NULL) {
        spinlock_irqrestore(&heap_lock, flags);
        return NULL;
    }

    uint8_t* src = (uint8_t*)ptr;
    uint8_t* dst = (uint8_t*)new_ptr;
    size_t copy_size = (old_size < aligned_size) ? old_size : aligned_size;
    for (size_t i = 0; i < copy_size; i++) {
        dst[i] = src[i];
    }

    kfree_locked(ptr);
    spinlock_irqrestore(&heap_lock, flags);
    return new_ptr;
}

size_t kheap_get_total_size(void)
{
    return heap_total_size;
}

size_t kheap_get_free_size(void)
{
    uint64_t flags = spinlock_irqsave(&heap_lock);

    size_t free_size = 0;
    KHeapBlock* current = heap_start;

    while (current != NULL) {
        if (current->is_free) {
            free_size += current->size;
        }
        current = current->next;
    }

    spinlock_irqrestore(&heap_lock, flags);
    return free_size;
}

size_t kheap_get_block_count(void)
{
    uint64_t flags = spinlock_irqsave(&heap_lock);

    size_t count = 0;
    KHeapBlock* current = heap_start;

    while (current != NULL) {
        count++;
        current = current->next;
    }

    spinlock_irqrestore(&heap_lock, flags);
    return count;
}

size_t kheap_get_free_block_count(void)
{
    uint64_t flags = spinlock_irqsave(&heap_lock);

    size_t count = 0;
    KHeapBlock* current = heap_start;

    while (current != NULL) {
        if (current->is_free) {
            count++;
        }
        current = current->next;
    }

    spinlock_irqrestore(&heap_lock, flags);
    return count;
}

/* ============================================ */
/*            Fonctions Standard C               */
/* ============================================ */

/**
 * Wrapper standard malloc qui utilise le heap kernel.
 * Identique à kmalloc mais avec le nom standard.
 */
void* malloc(size_t size)
{
    return kmalloc(size);
}

/**
 * Wrapper standard free qui utilise le heap kernel.
 * Identique à kfree mais avec le nom standard.
 */
void free(void* ptr)
{
    kfree(ptr);
}
