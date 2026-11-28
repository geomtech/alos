/* src/arch/x86_64/apic.h - ACPI MADT, IOAPIC et timer LAPIC du BSP */
#ifndef X86_64_APIC_H
#define X86_64_APIC_H

#include <stdbool.h>
#include <stdint.h>

/**
 * Initialise le sous-système APIC (MADT + IOAPIC + LAPIC BSP).
 * En cas d'échec (RSDP/MADT/IOAPIC absent ou invalide), laisse le PIC 8259
 * et le PIT intacts et retourne -1.
 *
 * @param rsdp_addr Adresse RSDP fournie par Limine (physique ou virtuelle HHDM)
 * @return 0 si l'IOAPIC et le LAPIC sont actifs, -1 sinon (repli PIC 8259)
 */
int apic_init(void *rsdp_addr);

/**
 * Indique si le mode APIC (IOAPIC + timer LAPIC BSP) est actif.
 */
bool apic_is_active(void);

/**
 * Envoie un EOI au LAPIC du BSP (sans effet si le mode APIC est inactif).
 */
void apic_eoi(void);

/**
 * Route et démasque une IRQ ISA/PCI (0..15) dans l'IOAPIC vers le BSP
 * sur le vecteur 32 + irq, en respectant les Interrupt Source Overrides MADT.
 */
void apic_enable_irq(uint8_t irq);

/**
 * Démarre le timer périodique du LAPIC BSP à 1000 Hz sur le vecteur 32 (irq0).
 */
void apic_start_bsp_timer(void);

#endif /* X86_64_APIC_H */
