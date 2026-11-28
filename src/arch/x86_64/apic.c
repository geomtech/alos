/* src/arch/x86_64/apic.c - ACPI MADT, IOAPIC et timer LAPIC du BSP
 *
 * Remplace les IRQ du PIC 8259 et le timer PIT IRQ0 par l'IOAPIC et le timer
 * périodique 1000 Hz du LAPIC BSP. Si la table MADT ou l'IOAPIC est absente,
 * le noyau conserve proprement le PIC 8259 et le PIT.
 */
#include "apic.h"
#include "cpu.h"
#include "gdt.h"
#include "idt.h"
#include "io.h"
#include "smp.h"
#include "../../include/string.h"
#include "../../kernel/klog.h"
#include "../../kernel/mmio/mmio.h"
#include "../../kernel/timer.h"
#include "../../mm/vmm.h"
#include <stddef.h>

/* ========================================
 * Constantes LAPIC et IOAPIC
 * ======================================== */

#define APIC_BASE_ENABLE        (1ULL << 11)
#define APIC_BASE_X2APIC        (1ULL << 10)
#define APIC_BASE_ADDR_MASK     0x000FFFFFFFFFF000ULL

#define LAPIC_REG_ID            0x020
#define LAPIC_REG_TPR           0x080
#define LAPIC_REG_EOI           0x0B0
#define LAPIC_REG_SVR           0x0F0
#define LAPIC_REG_LVT_TIMER     0x320
#define LAPIC_REG_LVT_LINT0     0x350
#define LAPIC_REG_LVT_LINT1     0x360
#define LAPIC_REG_LVT_ERROR     0x370
#define LAPIC_REG_TIMER_INIT    0x380
#define LAPIC_REG_TIMER_CUR     0x390
#define LAPIC_REG_TIMER_DIV     0x3E0

#define LAPIC_SVR_ENABLE        0x100u
#define LAPIC_SPURIOUS_VECTOR   0xFFu
#define LAPIC_LVT_MASKED        (1u << 16)
#define LAPIC_TIMER_PERIODIC    (1u << 17)
#define LAPIC_LINT_NMI          0x400u
#define X2APIC_MSR(reg)         (0x800u + ((reg) >> 4))

#define IOAPIC_REGSEL           0x00
#define IOAPIC_IOWIN            0x10
#define IOAPIC_REG_VER          0x01
#define IOAPIC_REG_REDTBL_BASE  0x10

#define IOAPIC_REDTBL_ACTIVE_LOW (1u << 13)
#define IOAPIC_REDTBL_LEVEL      (1u << 15)
#define IOAPIC_REDTBL_MASKED     (1u << 16)

#define APIC_MAX_IOAPICS        4
#define APIC_ISA_IRQ_COUNT      16

/* ========================================
 * Structures ACPI (RSDP, SDT, MADT)
 * ======================================== */

struct acpi_rsdp {
    char     signature[8];
    uint8_t  checksum;
    char     oem_id[6];
    uint8_t  revision;
    uint32_t rsdt_addr;
    /* Champs ACPI 2.0+ */
    uint32_t length;
    uint64_t xsdt_addr;
    uint8_t  ext_checksum;
    uint8_t  reserved[3];
} __attribute__((packed));

struct acpi_sdt_header {
    char     signature[4];
    uint32_t length;
    uint8_t  revision;
    uint8_t  checksum;
    char     oem_id[6];
    char     oem_table_id[8];
    uint32_t oem_revision;
    uint32_t creator_id;
    uint32_t creator_revision;
} __attribute__((packed));

struct acpi_madt {
    struct acpi_sdt_header header;
    uint32_t lapic_addr;
    uint32_t flags;
} __attribute__((packed));

struct acpi_madt_entry_header {
    uint8_t type;
    uint8_t length;
} __attribute__((packed));

struct acpi_madt_ioapic {
    uint8_t  type;
    uint8_t  length;
    uint8_t  ioapic_id;
    uint8_t  reserved;
    uint32_t ioapic_addr;
    uint32_t gsi_base;
} __attribute__((packed));

struct acpi_madt_iso {
    uint8_t  type;
    uint8_t  length;
    uint8_t  bus;
    uint8_t  source;
    uint32_t gsi;
    uint16_t flags;
} __attribute__((packed));

struct acpi_madt_lapic_override {
    uint8_t  type;
    uint8_t  length;
    uint16_t reserved;
    uint64_t lapic_addr;
} __attribute__((packed));

/* ========================================
 * État interne
 * ======================================== */

struct ioapic_desc {
    uint8_t id;
    uint64_t phys_addr;
    uint32_t gsi_base;
    uint32_t max_redir;
    mmio_addr_t mmio;
};

struct iso_desc {
    bool valid;
    uint32_t gsi;
    uint16_t flags;
};

static bool g_apic_active = false;
static bool g_x2apic = false;
static volatile uint8_t *g_lapic = NULL;
static uint32_t g_bsp_lapic_id = 0;
static uint32_t g_lapic_ticks_per_ms = 0;

static struct ioapic_desc g_ioapics[APIC_MAX_IOAPICS];
static uint32_t g_ioapic_count = 0;
static struct iso_desc g_isos[APIC_ISA_IRQ_COUNT];

extern void smp_spurious_stub(void);

/* ========================================
 * Helpers LAPIC / IOAPIC / ACPI
 * ======================================== */

static inline void lapic_write(uint32_t reg, uint32_t val)
{
    if (g_x2apic) {
        wrmsr(X2APIC_MSR(reg), val);
    } else {
        *(volatile uint32_t *)(g_lapic + reg) = val;
    }
}

static inline uint32_t lapic_read(uint32_t reg)
{
    if (g_x2apic) {
        return (uint32_t)rdmsr(X2APIC_MSR(reg));
    }
    return *(volatile uint32_t *)(g_lapic + reg);
}

static uint32_t ioapic_read(const struct ioapic_desc *ioa, uint8_t reg)
{
    mmio_write32_off(ioa->mmio, IOAPIC_REGSEL, reg);
    return mmio_read32_off(ioa->mmio, IOAPIC_IOWIN);
}

static void ioapic_write(const struct ioapic_desc *ioa, uint8_t reg, uint32_t val)
{
    mmio_write32_off(ioa->mmio, IOAPIC_REGSEL, reg);
    mmio_write32_off(ioa->mmio, IOAPIC_IOWIN, val);
}

static void ioapic_write_redir(const struct ioapic_desc *ioa, uint8_t pin,
                               uint32_t low, uint32_t high)
{
    uint8_t reg_low = (uint8_t)(IOAPIC_REG_REDTBL_BASE + 2u * pin);
    /* Masquer pendant la mise à jour pour éviter une livraison incohérente. */
    ioapic_write(ioa, reg_low, low | IOAPIC_REDTBL_MASKED);
    ioapic_write(ioa, (uint8_t)(reg_low + 1u), high);
    ioapic_write(ioa, reg_low, low);
}

static void acpi_ensure_mapped(uint64_t phys, size_t size)
{
    uint64_t start = phys & ~0xFFFULL;
    uint64_t end = (phys + size + 0xFFFULL) & ~0xFFFULL;
    for (uint64_t p = start; p < end; p += 0x1000ULL) {
        uint64_t virt = (uint64_t)(uintptr_t)vmm_phys_to_virt(p);
        if (!vmm_is_mapped(virt)) {
            vmm_map_page(p, virt, PAGE_PRESENT | PAGE_NX);
        }
    }
}

static const void *acpi_phys_or_virt(uint64_t addr, size_t size)
{
    if (addr == 0) {
        return NULL;
    }
    if (addr >= 0xFFFF800000000000ULL) {
        uint64_t hhdm = (uint64_t)(uintptr_t)vmm_phys_to_virt(0);
        if (addr >= hhdm) {
            acpi_ensure_mapped(addr - hhdm, size);
        }
        return (const void *)(uintptr_t)addr;
    }
    acpi_ensure_mapped(addr, size);
    return vmm_phys_to_virt(addr);
}

static bool acpi_checksum_valid(const void *ptr, size_t len)
{
    const uint8_t *bytes = (const uint8_t *)ptr;
    uint8_t sum = 0;
    for (size_t i = 0; i < len; i++) {
        sum = (uint8_t)(sum + bytes[i]);
    }
    return sum == 0;
}

static bool acpi_sig_eq(const char *a, const char *b, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        if (a[i] != b[i]) {
            return false;
        }
    }
    return true;
}

static const struct acpi_madt *acpi_find_madt(void *rsdp_addr)
{
    const struct acpi_rsdp *rsdp =
        (const struct acpi_rsdp *)acpi_phys_or_virt((uint64_t)(uintptr_t)rsdp_addr,
                                                    sizeof(struct acpi_rsdp));
    if (rsdp == NULL) {
        KLOG_WARN("APIC", "RSDP absent");
        return NULL;
    }

    if (!acpi_sig_eq(rsdp->signature, "RSD PTR ", 8)) {
        KLOG_WARN("APIC", "Signature RSDP invalide");
        return NULL;
    }

    if (!acpi_checksum_valid(rsdp, 20)) {
        KLOG_WARN("APIC", "Checksum RSDP v1 invalide");
        return NULL;
    }

    bool use_xsdt = false;
    if (rsdp->revision >= 2 && rsdp->length >= sizeof(struct acpi_rsdp) &&
        rsdp->xsdt_addr != 0) {
        if (acpi_checksum_valid(rsdp, rsdp->length)) {
            use_xsdt = true;
        } else {
            KLOG_WARN("APIC", "Checksum RSDP v2 invalide, repli sur RSDT");
        }
    }

    const struct acpi_sdt_header *root = NULL;
    if (use_xsdt) {
        root = (const struct acpi_sdt_header *)acpi_phys_or_virt(
            rsdp->xsdt_addr, sizeof(struct acpi_sdt_header));
        if (root != NULL && root->length >= sizeof(struct acpi_sdt_header)) {
            acpi_ensure_mapped(rsdp->xsdt_addr, root->length);
        }
        if (root == NULL || !acpi_sig_eq(root->signature, "XSDT", 4) ||
            root->length < sizeof(struct acpi_sdt_header) ||
            !acpi_checksum_valid(root, root->length)) {
            KLOG_WARN("APIC", "XSDT invalide, repli sur RSDT");
            use_xsdt = false;
            root = NULL;
        }
    }

    if (!use_xsdt) {
        if (rsdp->rsdt_addr == 0) {
            KLOG_WARN("APIC", "RSDT absent");
            return NULL;
        }
        root = (const struct acpi_sdt_header *)acpi_phys_or_virt(
            rsdp->rsdt_addr, sizeof(struct acpi_sdt_header));
        if (root != NULL && root->length >= sizeof(struct acpi_sdt_header)) {
            acpi_ensure_mapped(rsdp->rsdt_addr, root->length);
        }
        if (root == NULL || !acpi_sig_eq(root->signature, "RSDT", 4) ||
            root->length < sizeof(struct acpi_sdt_header) ||
            !acpi_checksum_valid(root, root->length)) {
            KLOG_WARN("APIC", "RSDT invalide");
            return NULL;
        }
    }

    const uint8_t *entries = (const uint8_t *)root + sizeof(struct acpi_sdt_header);
    size_t entry_size = use_xsdt ? sizeof(uint64_t) : sizeof(uint32_t);
    size_t count = (root->length - sizeof(struct acpi_sdt_header)) / entry_size;

    for (size_t i = 0; i < count; i++) {
        uint64_t table_phys = 0;
        if (use_xsdt) {
            memcpy(&table_phys, entries + i * sizeof(uint64_t), sizeof(uint64_t));
        } else {
            uint32_t phys32 = 0;
            memcpy(&phys32, entries + i * sizeof(uint32_t), sizeof(uint32_t));
            table_phys = phys32;
        }
        if (table_phys == 0) {
            continue;
        }

        const struct acpi_sdt_header *hdr =
            (const struct acpi_sdt_header *)acpi_phys_or_virt(
                table_phys, sizeof(struct acpi_sdt_header));
        if (hdr == NULL || !acpi_sig_eq(hdr->signature, "APIC", 4)) {
            continue;
        }
        if (hdr->length >= sizeof(struct acpi_madt)) {
            acpi_ensure_mapped(table_phys, hdr->length);
        }
        if (hdr->length < sizeof(struct acpi_madt) ||
            !acpi_checksum_valid(hdr, hdr->length)) {
            KLOG_WARN("APIC", "Table MADT invalide");
            return NULL;
        }
        return (const struct acpi_madt *)hdr;
    }

    KLOG_WARN("APIC", "Table MADT introuvable");
    return NULL;
}

static int parse_madt(const struct acpi_madt *madt, uint64_t *madt_lapic_phys)
{
    *madt_lapic_phys = madt->lapic_addr;
    g_ioapic_count = 0;
    for (uint32_t i = 0; i < APIC_ISA_IRQ_COUNT; i++) {
        g_isos[i].valid = false;
        g_isos[i].gsi = i;
        g_isos[i].flags = 0;
    }

    const uint8_t *base = (const uint8_t *)madt;
    uint32_t offset = sizeof(struct acpi_madt);

    while (offset + sizeof(struct acpi_madt_entry_header) <= madt->header.length) {
        const struct acpi_madt_entry_header *eh =
            (const struct acpi_madt_entry_header *)(base + offset);
        if (eh->length < sizeof(struct acpi_madt_entry_header) ||
            offset + eh->length > madt->header.length) {
            break;
        }

        if (eh->type == 1 && eh->length >= sizeof(struct acpi_madt_ioapic)) {
            if (g_ioapic_count < APIC_MAX_IOAPICS) {
                const struct acpi_madt_ioapic *ioa =
                    (const struct acpi_madt_ioapic *)(base + offset);
                struct ioapic_desc *dst = &g_ioapics[g_ioapic_count++];
                dst->id = ioa->ioapic_id;
                dst->phys_addr = ioa->ioapic_addr;
                dst->gsi_base = ioa->gsi_base;
                dst->max_redir = 0;
                dst->mmio = NULL;
                KLOG_INFO_HEX("APIC", "MADT IOAPIC phys: ", ioa->ioapic_addr);
                KLOG_INFO_DEC("APIC", "MADT IOAPIC GSI base: ", ioa->gsi_base);
            }
        } else if (eh->type == 2 && eh->length >= sizeof(struct acpi_madt_iso)) {
            const struct acpi_madt_iso *iso =
                (const struct acpi_madt_iso *)(base + offset);
            if (iso->bus == 0 && iso->source < APIC_ISA_IRQ_COUNT) {
                g_isos[iso->source].valid = true;
                g_isos[iso->source].gsi = iso->gsi;
                g_isos[iso->source].flags = iso->flags;
                KLOG_INFO_DEC("APIC", "MADT ISO ISA IRQ: ", iso->source);
                KLOG_INFO_DEC("APIC", "  -> GSI: ", iso->gsi);
                KLOG_INFO_HEX("APIC", "  -> flags: ", iso->flags);
            }
        } else if (eh->type == 5 &&
                   eh->length >= sizeof(struct acpi_madt_lapic_override)) {
            const struct acpi_madt_lapic_override *ov =
                (const struct acpi_madt_lapic_override *)(base + offset);
            *madt_lapic_phys = ov->lapic_addr;
        }

        offset += eh->length;
    }

    if (g_ioapic_count == 0) {
        KLOG_WARN("APIC", "Aucun IOAPIC dans la table MADT");
        return -1;
    }
    return 0;
}

static const struct ioapic_desc *find_ioapic_for_gsi(uint32_t gsi, uint8_t *pin_out)
{
    for (uint32_t i = 0; i < g_ioapic_count; i++) {
        const struct ioapic_desc *ioa = &g_ioapics[i];
        if (gsi >= ioa->gsi_base && gsi <= ioa->gsi_base + ioa->max_redir) {
            *pin_out = (uint8_t)(gsi - ioa->gsi_base);
            return ioa;
        }
    }
    return NULL;
}

/* Calibre le timer LAPIC (diviseur 16) sur 20 ms de PIT avant de masquer le PIC. */
static uint32_t calibrate_lapic_timer(void)
{
    uint32_t cached = smp_get_lapic_ticks_per_ms();
    if (cached != 0) {
        return cached;
    }

    lapic_write(LAPIC_REG_TIMER_DIV, 0x3u);
    lapic_write(LAPIC_REG_LVT_TIMER, LAPIC_LVT_MASKED | 32u);

    uint64_t t0 = timer_get_uptime_ms();
    uint64_t spins = 0;
    while (timer_get_uptime_ms() == t0) {
        if (++spins > 2000000000ULL) {
            return 0;
        }
        __asm__ volatile("pause");
    }

    t0 = timer_get_uptime_ms();
    lapic_write(LAPIC_REG_TIMER_INIT, 0xFFFFFFFFu);
    spins = 0;
    while (timer_get_uptime_ms() < t0 + 20) {
        if (++spins > 2000000000ULL) {
            lapic_write(LAPIC_REG_TIMER_INIT, 0);
            return 0;
        }
        __asm__ volatile("pause");
    }

    uint32_t cur = lapic_read(LAPIC_REG_TIMER_CUR);
    lapic_write(LAPIC_REG_TIMER_INIT, 0);
    return (0xFFFFFFFFu - cur) / 20u;
}

static void apic_route_irq_locked(uint8_t irq)
{
    if (irq >= APIC_ISA_IRQ_COUNT) {
        return;
    }

    uint32_t gsi = irq;
    uint32_t flags_bits = 0;

    if (g_isos[irq].valid) {
        gsi = g_isos[irq].gsi;
        uint16_t iso_flags = g_isos[irq].flags;
        uint16_t polarity = iso_flags & 0x3u;
        uint16_t trigger = (iso_flags >> 2) & 0x3u;

        /* Polarité : 3 = actif bas ; 0 (conforme bus ISA) ou 1 = actif haut. */
        if (polarity == 3u) {
            flags_bits |= IOAPIC_REDTBL_ACTIVE_LOW;
        }
        /* Déclenchement : 3 = niveau ; 0 (conforme bus ISA) ou 1 = front. */
        if (trigger == 3u) {
            flags_bits |= IOAPIC_REDTBL_LEVEL;
        }
    }

    uint8_t pin = 0;
    const struct ioapic_desc *ioa = find_ioapic_for_gsi(gsi, &pin);
    if (ioa == NULL) {
        KLOG_WARN_DEC("APIC", "GSI hors plage IOAPIC pour IRQ: ", irq);
        return;
    }

    uint32_t vector = 32u + irq;
    uint32_t low = vector | flags_bits; /* Fixed, Physical, Unmasked */
    uint32_t high = (g_bsp_lapic_id & 0xFFu) << 24;
    ioapic_write_redir(ioa, pin, low, high);
}

/* ========================================
 * Interface publique
 * ======================================== */

int apic_init(void *rsdp_addr)
{
    uint32_t eax, ebx, ecx, edx;
    cpuid(1, &eax, &ebx, &ecx, &edx);
    if ((edx & (1u << 9)) == 0) {
        KLOG_WARN("APIC", "CPU sans APIC matériel, conservation du PIC 8259");
        return -1;
    }

    uint64_t apic_base = rdmsr(MSR_APIC_BASE);
    if ((apic_base & APIC_BASE_ENABLE) == 0) {
        KLOG_WARN("APIC", "LAPIC désactivé dans IA32_APIC_BASE, conservation du PIC 8259");
        return -1;
    }

    const struct acpi_madt *madt = acpi_find_madt(rsdp_addr);
    if (madt == NULL) {
        KLOG_WARN("APIC", "MADT indisponible, conservation du PIC 8259");
        return -1;
    }

    uint64_t madt_lapic_phys = 0;
    if (parse_madt(madt, &madt_lapic_phys) != 0) {
        return -1;
    }

    g_x2apic = (apic_base & APIC_BASE_X2APIC) != 0;
    uint64_t lapic_phys = apic_base & APIC_BASE_ADDR_MASK;
    if (madt_lapic_phys != 0 && madt_lapic_phys != lapic_phys) {
        KLOG_WARN_HEX("APIC", "Adresse LAPIC MADT différente de IA32_APIC_BASE: ",
                      (uint32_t)madt_lapic_phys);
    }

    if (!g_x2apic) {
        g_lapic = (volatile uint8_t *)ioremap(lapic_phys, 0x1000);
        if (g_lapic == NULL) {
            KLOG_ERROR("APIC", "Échec ioremap LAPIC, conservation du PIC 8259");
            return -1;
        }
    }

    /* Mapper chaque IOAPIC découvert et lire son nombre maximal d'entrées. */
    for (uint32_t i = 0; i < g_ioapic_count; i++) {
        g_ioapics[i].mmio = ioremap(g_ioapics[i].phys_addr, 0x1000);
        if (g_ioapics[i].mmio == NULL) {
            KLOG_ERROR("APIC", "Échec ioremap IOAPIC, conservation du PIC 8259");
            return -1;
        }
        uint32_t ver = ioapic_read(&g_ioapics[i], IOAPIC_REG_VER);
        g_ioapics[i].max_redir = (ver >> 16) & 0xFFu;
        KLOG_INFO_DEC("APIC", "IOAPIC entrées de redirection: ",
                      g_ioapics[i].max_redir + 1u);
    }

    /* Installer le stub d'interruption parasite et activer le LAPIC BSP. */
    idt_set_gate(LAPIC_SPURIOUS_VECTOR, (uint64_t)smp_spurious_stub,
                 GDT_KERNEL_CODE, IDT_TYPE_INTERRUPT, 0);

    uint32_t svr = lapic_read(LAPIC_REG_SVR);
    if ((svr & LAPIC_SVR_ENABLE) == 0) {
        /* Conserver ExtINT sur LINT0 le temps de calibrer via le PIT/PIC. */
        lapic_write(LAPIC_REG_LVT_LINT0, 0x700u);
        lapic_write(LAPIC_REG_LVT_LINT1, LAPIC_LINT_NMI);
    }
    lapic_write(LAPIC_REG_TPR, 0);
    lapic_write(LAPIC_REG_LVT_TIMER, LAPIC_LVT_MASKED);
    lapic_write(LAPIC_REG_LVT_ERROR, LAPIC_LVT_MASKED);
    lapic_write(LAPIC_REG_SVR,
                (svr & ~0xFFu) | LAPIC_SVR_ENABLE | LAPIC_SPURIOUS_VECTOR);

    uint32_t id_reg = lapic_read(LAPIC_REG_ID);
    g_bsp_lapic_id = g_x2apic ? id_reg : (id_reg >> 24);

    /* Calibrer le timer LAPIC tant que le PIT/PIC est encore actif. */
    g_lapic_ticks_per_ms = calibrate_lapic_timer();
    if (g_lapic_ticks_per_ms == 0) {
        KLOG_ERROR("APIC", "Échec calibration timer LAPIC, conservation du PIC 8259");
        return -1;
    }

    /* Bascule atomique du PIC 8259 vers l'IOAPIC + LAPIC BSP. */
    uint64_t rflags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(rflags) :: "memory");

    /* Masquer toutes les IRQ du PIC 8259 et couper LINT0 (ExtINT) sur le BSP. */
    outb(0x21, 0xFF);
    outb(0xA1, 0xFF);
    lapic_write(LAPIC_REG_LVT_LINT0, LAPIC_LVT_MASKED);
    lapic_write(LAPIC_REG_LVT_LINT1, LAPIC_LINT_NMI);

    /* Masquer toutes les entrées de redirection de tous les IOAPIC. */
    for (uint32_t i = 0; i < g_ioapic_count; i++) {
        for (uint32_t pin = 0; pin <= g_ioapics[i].max_redir; pin++) {
            ioapic_write_redir(&g_ioapics[i], (uint8_t)pin,
                               IOAPIC_REDTBL_MASKED, 0);
        }
    }

    /* Activer le mode APIC avant de démasquer les IRQ afin que l'EOI aille au LAPIC. */
    g_apic_active = true;

    /* Router les IRQ ISA (clavier, souris, ATA) et PCI partagées (5, 9, 10, 11). */
    static const uint8_t default_irqs[] = {1, 5, 9, 10, 11, 12, 14, 15};
    for (size_t i = 0; i < sizeof(default_irqs); i++) {
        apic_route_irq_locked(default_irqs[i]);
    }

    __asm__ volatile("pushq %0; popfq" :: "r"(rflags) : "memory", "cc");

    KLOG_INFO_DEC("APIC", "IOAPIC + LAPIC BSP actifs, BSP LAPIC id: ",
                  g_bsp_lapic_id);
    KLOG_INFO_DEC("APIC", "Timer LAPIC BSP calibré (ticks/ms, div 16): ",
                  g_lapic_ticks_per_ms);
    return 0;
}

bool apic_is_active(void)
{
    return g_apic_active;
}

void apic_eoi(void)
{
    if (!g_apic_active) {
        return;
    }
    lapic_write(LAPIC_REG_EOI, 0);
}

void apic_enable_irq(uint8_t irq)
{
    if (!g_apic_active) {
        return;
    }
    uint64_t rflags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(rflags) :: "memory");
    apic_route_irq_locked(irq);
    __asm__ volatile("pushq %0; popfq" :: "r"(rflags) : "memory", "cc");
}

void apic_start_bsp_timer(void)
{
    if (!g_apic_active || g_lapic_ticks_per_ms == 0) {
        return;
    }
    uint64_t rflags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(rflags) :: "memory");
    lapic_write(LAPIC_REG_TIMER_DIV, 0x3u);
    lapic_write(LAPIC_REG_LVT_TIMER, 32u | LAPIC_TIMER_PERIODIC);
    lapic_write(LAPIC_REG_TIMER_INIT, g_lapic_ticks_per_ms);
    __asm__ volatile("pushq %0; popfq" :: "r"(rflags) : "memory", "cc");
    KLOG_INFO("APIC", "Timer LAPIC BSP démarré (1000 Hz, vecteur 32)");
}
