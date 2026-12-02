/* src/fs/ext4_crc.c - CRC32C (Castagnoli) et CRC16 pour Ext4/JBD2
 *
 * Les deux fonctions suivent la convention du noyau Linux (crc32c_le /
 * crc16) : pas d'inversion implicite en entree ni en sortie. L'appelant
 * fournit la graine (souvent ~0) et stocke le resultat brut.
 */
#include "ext2.h"

static uint32_t crc32c_table[256];
static uint16_t crc16_table[256];
static int crc_tables_ready;

static void ext4_crc_init_tables(void)
{
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int bit = 0; bit < 8; bit++)
            c = (c & 1) ? (c >> 1) ^ 0x82F63B78u : c >> 1;
        crc32c_table[i] = c;
        uint16_t d = (uint16_t)i;
        for (int bit = 0; bit < 8; bit++)
            d = (d & 1) ? (uint16_t)((d >> 1) ^ 0xA001u) : (uint16_t)(d >> 1);
        crc16_table[i] = d;
    }
    crc_tables_ready = 1;
}

uint32_t ext4_crc32c(uint32_t crc, const void* data, size_t length)
{
    if (!crc_tables_ready) ext4_crc_init_tables();
    const uint8_t* bytes = (const uint8_t*)data;
    while (length--)
        crc = crc32c_table[(crc ^ *bytes++) & 0xFF] ^ (crc >> 8);
    return crc;
}

uint16_t ext4_crc16(uint16_t crc, const void* data, size_t length)
{
    if (!crc_tables_ready) ext4_crc_init_tables();
    const uint8_t* bytes = (const uint8_t*)data;
    while (length--)
        crc = (uint16_t)(crc16_table[(crc ^ *bytes++) & 0xFF] ^ (crc >> 8));
    return crc;
}
