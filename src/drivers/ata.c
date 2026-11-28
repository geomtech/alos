/* src/drivers/ata.c - ATA driver (Bus Master DMA, PIO fallback) */
#include "ata.h"
#include "pci.h"
#include "../arch/x86_64/io.h"
#include "../include/string.h"
#include "../kernel/klog.h"
#include "../kernel/thread.h"
#include "../kernel/sync.h"
#include "../arch/x86_64/smp.h"
#include "../mm/pmm.h"

static void ata_dma_init(const uint16_t *identify_data);

/* Flag indiquant si un disque a été détecté */
static int ata_disk_present = 0;

/* Lock pour protéger les accès concurrents au bus ATA */
static spinlock_t g_ata_lock;
/* Protégé par g_ata_lock. Le premier flush confirme l'état du disque. */
static bool g_ata_needs_flush = true;

/*
 * Attente des transferts DMA sur l'IRQ 14, comme le pilote libata de Linux
 * (la commande est lancée, le thread dort jusqu'à l'interruption de fin) :
 * le BSP n'est plus figé, IRQ masquées, pendant toute une lecture disque.
 * Il continue de servir le timer, le réseau et les transferts des AP.
 *
 * g_ata_mutex sérialise les commandes des threads (lecture, écriture,
 * flush) ; g_ata_lock reste pris pendant la programmation des registres et
 * relâché pendant le sommeil. Hors contexte de thread (démarrage), ou si
 * l'IRQ n'arrive jamais, le pilote garde l'attente active d'origine.
 */
static volatile int ata_irq_received = 0;
static mutex_t g_ata_mutex = MUTEX_INIT;
static wait_queue_t g_ata_wq;
static bool g_ata_irq_works = true;

/**
 * Handler d'interruption ATA (IRQ 14).
 * Appelé depuis l'assembleur.
 */
void ata_irq_handler(void)
{
    /* Lire le status pour acquitter l'interruption */
    inb(ATA_PRIMARY_STATUS);
    ata_irq_received = 1;
    wait_queue_wake_one(&g_ata_wq);
}

static bool ata_irq_predicate(void *context)
{
    (void)context;
    return ata_irq_received != 0;
}

/* Le BSP peut-il dormir ici ? Thread ordinaire, ordonnanceur actif. */
static bool ata_can_sleep(void)
{
    thread_t *t = thread_current();
    return g_ata_irq_works && t != NULL && scheduler_is_active() &&
           !thread_is_idle(t) && smp_this_cpu_id() == 0 && preempt_enabled();
}

static bool ata_begin(void)
{
    bool sleep = ata_can_sleep();
    if (sleep) mutex_lock(&g_ata_mutex);
    return sleep;
}

static void ata_end(bool sleep)
{
    if (sleep) mutex_unlock(&g_ata_mutex);
}

/**
 * Attend que le contrôleur ATA ne soit plus occupé.
 * Boucle tant que le bit BSY est set dans le Status Register avec timeout.
 * @return 0 si succès, -1 si timeout
 */
#define ATA_BUSY_POLL_ITERATIONS 500000u
/* FLUSH CACHE peut durer jusqu'à ~30 s (ATA) ; l'hôte QEMU peut aussi
 * différer longuement son propre flush. Les ticks PIT sont figés ici
 * (interruptions masquées), d'où une borne en itérations plus large. */
#define ATA_FLUSH_POLL_ROUNDS 60u

static int ata_wait_busy_rounds(uint32_t rounds)
{
    /* On lit le status depuis le port Control pour ne pas clear l'IRQ */
    for (uint32_t r = 0; r < rounds; r++) {
        for (uint32_t i = 0; i < ATA_BUSY_POLL_ITERATIONS; i++) {
            if (!(inb(ATA_PRIMARY_CONTROL) & ATA_SR_BSY)) {
                return 0;
            }
            io_wait();
        }
    }
    KLOG_ERROR("ATA", "Timeout waiting for BSY to clear");
    return -1;
}

int ata_wait_busy(void)
{
    return ata_wait_busy_rounds(1);
}

/**
 * Attend que le bit DRQ soit set (données prêtes à être lues/écrites).
 * Appelé après une commande READ/WRITE pour attendre les données.
 * @return 0 si succès, -1 si timeout ou erreur
 */
int ata_wait_drq(void)
{
    for (uint32_t i = 0; i < 500000; i++) {
        uint8_t status = inb(ATA_PRIMARY_STATUS);
        if (status & ATA_SR_ERR) {
            KLOG_ERROR("ATA", "Controller error while waiting for DRQ");
            return -1;
        }
        if (status & ATA_SR_DRQ) {
            return 0;
        }
        io_wait();
    }
    KLOG_ERROR("ATA", "Timeout waiting for DRQ");
    return -1;
}

/**
 * Vérifie le status pour détecter une erreur.
 * @return 1 si erreur, 0 sinon
 */
static int ata_check_error(void)
{
    uint8_t status = inb(ATA_PRIMARY_STATUS);
    if (status & ATA_SR_ERR) {
        return 1;
    }
    if (status & ATA_SR_DF) {
        return 1;  /* Device Fault */
    }
    return 0;
}

/**
 * Effectue un délai de 400ns en lisant le status 4 fois.
 * Nécessaire après certaines opérations ATA.
 */
static void ata_400ns_delay(void)
{
    /* Chaque lecture prend ~100ns */
    inb(ATA_PRIMARY_CONTROL);
    inb(ATA_PRIMARY_CONTROL);
    inb(ATA_PRIMARY_CONTROL);
    inb(ATA_PRIMARY_CONTROL);
}

/**
 * Vérifie si un disque est présent sur le bus Primary Master.
 */
int ata_is_present(void)
{
    return ata_disk_present;
}

/**
 * Initialise le contrôleur ATA et détecte les disques.
 */
int ata_init(void)
{
    KLOG_INFO("ATA", "Initializing ATA/IDE driver...");
    
    spinlock_init(&g_ata_lock);
    wait_queue_init(&g_ata_wq);
    
    /* Sélectionner le Master drive */
    outb(ATA_PRIMARY_DRIVE_HEAD, ATA_DRIVE_MASTER);
    ata_400ns_delay();
    
    /* Soft reset du contrôleur */
    outb(ATA_PRIMARY_CONTROL, 0x04);  /* Set SRST */
    ata_400ns_delay();
    outb(ATA_PRIMARY_CONTROL, 0x00);  /* Clear SRST */
    ata_400ns_delay();
    
    /* Attendre que le contrôleur soit prêt */
    if (ata_wait_busy() != 0) {
        KLOG_WARN("ATA", "Timeout after reset on Primary Master");
        ata_disk_present = 0;
        return -1;
    }
    
    /* Vérifier si un disque est présent en lisant le status */
    uint8_t status = inb(ATA_PRIMARY_STATUS);
    
    /* Si status = 0xFF, aucun disque n'est connecté (bus flottant) */
    if (status == 0xFF) {
        KLOG_WARN("ATA", "No disk detected on Primary Master");
        ata_disk_present = 0;
        return -1;
    }
    
    /* Envoyer la commande IDENTIFY pour vérifier le type de périphérique */
    outb(ATA_PRIMARY_DRIVE_HEAD, ATA_DRIVE_MASTER);
    outb(ATA_PRIMARY_SECTOR_COUNT, 0);
    outb(ATA_PRIMARY_LBA_LOW, 0);
    outb(ATA_PRIMARY_LBA_MID, 0);
    outb(ATA_PRIMARY_LBA_HIGH, 0);
    outb(ATA_PRIMARY_COMMAND, ATA_CMD_IDENTIFY);
    
    ata_400ns_delay();
    
    /* Vérifier la réponse */
    status = inb(ATA_PRIMARY_STATUS);
    if (status == 0) {
        KLOG_WARN("ATA", "No disk detected (IDENTIFY returned 0)");
        ata_disk_present = 0;
        return -1;
    }
    
    /* Attendre que BSY soit clear */
    if (ata_wait_busy() != 0) {
        KLOG_WARN("ATA", "Timeout waiting for BSY after IDENTIFY");
        ata_disk_present = 0;
        return -1;
    }
    
    /* Vérifier si c'est bien un disque ATA (LBA Mid et High doivent être 0) */
    uint8_t lba_mid = inb(ATA_PRIMARY_LBA_MID);
    uint8_t lba_high = inb(ATA_PRIMARY_LBA_HIGH);
    
    if (lba_mid != 0 || lba_high != 0) {
        KLOG_WARN("ATA", "Device is not ATA (ATAPI or SATA?)");
        /* On continue quand même, c'est peut-être un disque émulé */
    }
    
    /* Attendre DRQ ou ERR */
    if (ata_wait_drq() != 0) {
        KLOG_ERROR("ATA", "IDENTIFY command failed or timed out");
        ata_disk_present = 0;
        return -1;
    }
    
    /* Lire les 256 mots de données IDENTIFY (on les ignore pour l'instant) */
    uint16_t identify_data[256];
    for (int i = 0; i < 256; i++) {
        identify_data[i] = inw(ATA_PRIMARY_DATA);
    }
    
    /* Le disque est présent et fonctionnel */
    ata_disk_present = 1;
    
    KLOG_INFO("ATA", "Disk detected on Primary Master");
    
    /* Afficher quelques infos du disque */
    /* Word 60-61: Total sectors in LBA28 mode */
    uint32_t total_sectors = identify_data[60] | ((uint32_t)identify_data[61] << 16);
    uint32_t size_mb = total_sectors / 2048;  /* 512 bytes/sector, 1MB = 2048 sectors */
    
    KLOG_INFO_DEC("ATA", "Total sectors: ", total_sectors);
    KLOG_INFO_DEC("ATA", "Size (MB): ", size_mb);

    ata_dma_init(identify_data);
    
    return 0;
}

/* ===========================================
 * Bus Master IDE DMA (PCI IDE, PIIX/ICH)
 * =========================================== */

#define ATA_DMA_BOUNCE_PAGES   32     /* 128 KiB = 256 secteurs, max LBA28 */
#define ATA_DMA_POLL_LIMIT     20000000u

typedef struct __attribute__((packed)) {
    uint32_t phys;
    uint16_t bytes;     /* 0 signifie 64 KiB */
    uint16_t flags;     /* bit 15 : fin de table */
} ata_prd_t;

static uint16_t g_ata_bm_base;
static int g_ata_dma_enabled;
static ata_prd_t *g_ata_prdt;
static uint64_t g_ata_prdt_phys;
static uint8_t *g_ata_dma_buffer;
static uint64_t g_ata_dma_buffer_phys;

static void ata_dma_init(const uint16_t *identify_data)
{
    /* Mot 49 bit 8 : DMA supporte par le peripherique. */
    if (!(identify_data[49] & (1u << 8))) {
        KLOG_INFO("ATA", "DMA not supported by the drive, using PIO");
        return;
    }

    PCIDevice *ide = pci_get_device_by_class(PCI_CLASS_STORAGE, 0x01);
    if (!ide || !(ide->prog_if & 0x80) || (ide->prog_if & 0x01) ||
        !(ide->bar4 & 1u)) {
        KLOG_INFO("ATA", "No compatible PCI bus master IDE controller, using PIO");
        return;
    }

    uint16_t base = (uint16_t)(ide->bar4 & ~3u);
    uint8_t *buffer = pmm_alloc_blocks(ATA_DMA_BOUNCE_PAGES);
    ata_prd_t *prdt = pmm_alloc_block();
    uint64_t buffer_phys = buffer ? pmm_virt_to_phys(buffer) : 0;
    uint64_t prdt_phys = prdt ? pmm_virt_to_phys(prdt) : 0;
    /* Les adresses PRD et la table sont limitees a 32 bits. */
    if (!base || !buffer || !prdt || !buffer_phys || !prdt_phys ||
        buffer_phys + ATA_DMA_BOUNCE_PAGES * PMM_BLOCK_SIZE > 0x100000000ULL ||
        prdt_phys + PMM_BLOCK_SIZE > 0x100000000ULL) {
        if (buffer) pmm_free_blocks(buffer, ATA_DMA_BOUNCE_PAGES);
        if (prdt) pmm_free_block(prdt);
        KLOG_WARN("ATA", "DMA buffer allocation failed, using PIO");
        return;
    }

    pci_enable_bus_mastering(ide);
    outb(base, 0);
    outb(base + 2, inb(base + 2) | 0x06);

    g_ata_bm_base = base;
    g_ata_dma_buffer = buffer;
    g_ata_dma_buffer_phys = buffer_phys;
    g_ata_prdt = prdt;
    g_ata_prdt_phys = prdt_phys;
    g_ata_dma_enabled = 1;
    KLOG_INFO_HEX("ATA", "Bus master DMA enabled, BMIDE base: ", base);
}

/*
 * Execute une commande DMA. Doit etre appelee avec g_ata_lock tenu.
 * Une entree PRD par page : aucune entree ne traverse une frontiere de 64 KiB.
 */
static int ata_dma_transfer(uint32_t lba, uint8_t count, int write,
                            bool sleep, uint64_t *lock_flags)
{
    uint32_t sectors = count ? count : 256;
    uint32_t bytes = sectors * ATA_SECTOR_SIZE;
    uint32_t entries = (bytes + PMM_BLOCK_SIZE - 1) / PMM_BLOCK_SIZE;
    uint16_t bm = g_ata_bm_base;

    for (uint32_t i = 0; i < entries; i++) {
        uint32_t chunk = bytes - i * PMM_BLOCK_SIZE;
        if (chunk > PMM_BLOCK_SIZE) chunk = PMM_BLOCK_SIZE;
        g_ata_prdt[i].phys = (uint32_t)(g_ata_dma_buffer_phys + i * PMM_BLOCK_SIZE);
        g_ata_prdt[i].bytes = (uint16_t)chunk;
        g_ata_prdt[i].flags = (i + 1 == entries) ? 0x8000 : 0;
    }

    if (ata_wait_busy() != 0) return -1;

    outb(bm, 0);
    outl(bm + 4, (uint32_t)g_ata_prdt_phys);
    outb(bm + 2, inb(bm + 2) | 0x06);
    /* Bit 3 : 1 = le controleur ecrit en memoire (lecture disque). */
    outb(bm, write ? 0x00 : 0x08);

    outb(ATA_PRIMARY_DRIVE_HEAD, ATA_DRIVE_MASTER | ((lba >> 24) & 0x0F));
    outb(ATA_PRIMARY_SECTOR_COUNT, count);
    outb(ATA_PRIMARY_LBA_LOW, (uint8_t)(lba & 0xFF));
    outb(ATA_PRIMARY_LBA_MID, (uint8_t)((lba >> 8) & 0xFF));
    outb(ATA_PRIMARY_LBA_HIGH, (uint8_t)((lba >> 16) & 0xFF));
    outb(ATA_PRIMARY_COMMAND, write ? ATA_CMD_WRITE_DMA : ATA_CMD_READ_DMA);

    ata_irq_received = 0;
    __asm__ volatile ("" ::: "memory");
    outb(bm, (write ? 0x00 : 0x08) | 0x01);

    if (sleep) {
        /* g_ata_mutex garde le bus : relâcher le spinlock pour dormir. */
        spinlock_irqrestore(&g_ata_lock, *lock_flags);
        bool woke = wait_queue_wait_timeout(&g_ata_wq, ata_irq_predicate,
                                            NULL, 2000);
        *lock_flags = spinlock_irqsave(&g_ata_lock);
        if (!woke && (inb(bm + 2) & 0x04) && !(inb(bm + 2) & 0x01)) {
            /* Transfert fini sans IRQ livrée : revenir à l'attente active. */
            g_ata_irq_works = false;
            KLOG_WARN("ATA", "IRQ 14 not delivered, DMA completion polled");
        }
    }

    uint8_t bm_status = 0;
    uint32_t spins = 0;
    for (; spins < ATA_DMA_POLL_LIMIT; spins++) {
        bm_status = inb(bm + 2);
        if ((bm_status & 0x02) ||
            ((bm_status & 0x04) && !(bm_status & 0x01))) break;
        __asm__ volatile ("pause");
    }

    outb(bm, 0);
    __asm__ volatile ("" ::: "memory");
    int busy = ata_wait_busy();
    uint8_t status = inb(ATA_PRIMARY_STATUS);
    outb(bm + 2, inb(bm + 2) | 0x06);

    if (spins == ATA_DMA_POLL_LIMIT) {
        KLOG_ERROR("ATA", "DMA transfer timeout");
        return -1;
    }
    if (busy != 0 || (bm_status & 0x02) ||
        (status & (ATA_SR_ERR | ATA_SR_DF | ATA_SR_DRQ))) {
        KLOG_ERROR_HEX("ATA", "DMA transfer failed, ATA status: ", status);
        return -1;
    }
    return 0;
}

static int ata_pio_read(uint32_t lba, uint8_t count, uint8_t *buffer)
{
    if (ata_wait_busy() != 0) return -1;

    outb(ATA_PRIMARY_DRIVE_HEAD, ATA_DRIVE_MASTER | ((lba >> 24) & 0x0F));
    outb(ATA_PRIMARY_SECTOR_COUNT, count);
    outb(ATA_PRIMARY_LBA_LOW, (uint8_t)(lba & 0xFF));
    outb(ATA_PRIMARY_LBA_MID, (uint8_t)((lba >> 8) & 0xFF));
    outb(ATA_PRIMARY_LBA_HIGH, (uint8_t)((lba >> 16) & 0xFF));
    outb(ATA_PRIMARY_COMMAND, ATA_CMD_READ_PIO);

    uint32_t sectors = (count == 0) ? 256 : count;
    for (uint32_t sector = 0; sector < sectors; sector++) {
        ata_400ns_delay();
        if (ata_wait_busy() != 0 || ata_check_error() || ata_wait_drq() != 0) {
            return -1;
        }
        insw(ATA_PRIMARY_DATA, buffer + sector * ATA_SECTOR_SIZE, 256);
    }
    return 0;
}

static int ata_pio_write(uint32_t lba, uint8_t count, const uint8_t *buffer)
{
    if (ata_wait_busy() != 0) return -1;

    outb(ATA_PRIMARY_DRIVE_HEAD, ATA_DRIVE_MASTER | ((lba >> 24) & 0x0F));
    outb(ATA_PRIMARY_SECTOR_COUNT, count);
    outb(ATA_PRIMARY_LBA_LOW, (uint8_t)(lba & 0xFF));
    outb(ATA_PRIMARY_LBA_MID, (uint8_t)((lba >> 8) & 0xFF));
    outb(ATA_PRIMARY_LBA_HIGH, (uint8_t)((lba >> 16) & 0xFF));
    outb(ATA_PRIMARY_COMMAND, ATA_CMD_WRITE_PIO);

    uint32_t sectors = (count == 0) ? 256 : count;
    for (uint32_t sector = 0; sector < sectors; sector++) {
        ata_400ns_delay();
        if (ata_wait_busy() != 0 || ata_check_error() || ata_wait_drq() != 0) {
            return -1;
        }
        outsw(ATA_PRIMARY_DATA, buffer + sector * ATA_SECTOR_SIZE, 256);
    }
    /* Attendre que le dernier secteur soit accepte par le disque. */
    ata_400ns_delay();
    if (ata_wait_busy() != 0 || ata_check_error()) return -1;
    return 0;
}

static void ata_dma_disable_after_failure(void)
{
    g_ata_dma_enabled = 0;
    KLOG_WARN("ATA", "Disabling DMA after a failed transfer, falling back to PIO");
    outb(ATA_PRIMARY_CONTROL, 0x04);
    ata_400ns_delay();
    outb(ATA_PRIMARY_CONTROL, 0x00);
    ata_400ns_delay();
    ata_wait_busy();
}

/**
 * Lit des secteurs depuis le disque (LBA28), en DMA si disponible.
 *
 * @param lba     Adresse LBA du premier secteur (0-based)
 * @param count   Nombre de secteurs à lire (1-255, 0 signifie 256)
 * @param buffer  Buffer de destination (doit pouvoir contenir count * 512 octets)
 * @return 0 si succès, -1 si erreur
 */
int ata_read_sectors(uint32_t lba, uint8_t count, uint8_t* buffer)
{
    if (!ata_disk_present || buffer == NULL) {
        return -1;
    }

    bool sleep = ata_begin();
    uint64_t flags = spinlock_irqsave(&g_ata_lock);
    int result;
    if (g_ata_dma_enabled && ata_dma_transfer(lba, count, 0, sleep, &flags) == 0) {
        memcpy(buffer, g_ata_dma_buffer, (size_t)(count ? count : 256) * ATA_SECTOR_SIZE);
        result = 0;
    } else {
        if (g_ata_dma_enabled) ata_dma_disable_after_failure();
        result = ata_pio_read(lba, count, buffer);
    }
    spinlock_irqrestore(&g_ata_lock, flags);
    ata_end(sleep);
    return result;
}

/**
 * Écrit des secteurs sur le disque (LBA28), en DMA si disponible.
 * Les données peuvent rester dans le cache du disque : ata_flush() les rend
 * durables (fsync, O_SYNC).
 *
 * @param lba     Adresse LBA du premier secteur
 * @param count   Nombre de secteurs à écrire (1-255, 0 signifie 256)
 * @param buffer  Buffer source
 * @return 0 si succès, -1 si erreur
 */
int ata_write_sectors(uint32_t lba, uint8_t count, const uint8_t* buffer)
{
    if (!ata_disk_present || buffer == NULL) {
        return -1;
    }

    bool sleep = ata_begin();
    uint64_t flags = spinlock_irqsave(&g_ata_lock);
    /* Même une commande en erreur peut avoir écrit une partie des secteurs. */
    g_ata_needs_flush = true;
    int result = -1;
    if (g_ata_dma_enabled) {
        memcpy(g_ata_dma_buffer, buffer, (size_t)(count ? count : 256) * ATA_SECTOR_SIZE);
        if (ata_dma_transfer(lba, count, 1, sleep, &flags) == 0) {
            result = 0;
        } else {
            ata_dma_disable_after_failure();
        }
    }
    if (result != 0) result = ata_pio_write(lba, count, buffer);
    spinlock_irqrestore(&g_ata_lock, flags);
    ata_end(sleep);
    return result;
}
/**
 * Force l'écriture du cache disque sur le média.
 * Protégé par spinlock contre la concurrence multithread.
 * 
 * @return 0 si succès, -1 si erreur
 */
static int ata_flush_locked(void);

int ata_flush(void)
{
    if (!ata_disk_present) {
        return -1;
    }
    
    bool sleep = ata_begin();
    int result = ata_flush_locked();
    ata_end(sleep);
    return result;
}

static int ata_flush_locked(void)
{
    uint64_t flags = spinlock_irqsave(&g_ata_lock);
    if (!g_ata_needs_flush) {
        spinlock_irqrestore(&g_ata_lock, flags);
        return 0;
    }
    
    /* Attendre que le contrôleur soit prêt */
    if (ata_wait_busy_rounds(ATA_FLUSH_POLL_ROUNDS) != 0) {
        spinlock_irqrestore(&g_ata_lock, flags);
        return -1;
    }
    
    /* Sélectionner le drive Master */
    outb(ATA_PRIMARY_DRIVE_HEAD, ATA_DRIVE_MASTER);
    
    /* Envoyer la commande CACHE FLUSH */
    outb(ATA_PRIMARY_COMMAND, ATA_CMD_CACHE_FLUSH);
    
    /* Attendre la fin du flush */
    if (ata_wait_busy_rounds(ATA_FLUSH_POLL_ROUNDS) != 0) {
        spinlock_irqrestore(&g_ata_lock, flags);
        return -1;
    }
    
    /* Vérifier les erreurs */
    if (ata_check_error()) {
        spinlock_irqrestore(&g_ata_lock, flags);
        return -1;
    }
    
    g_ata_needs_flush = false;
    spinlock_irqrestore(&g_ata_lock, flags);
    return 0;
}
