/* src/net/l2/arp.c - Address Resolution Protocol Handler */
#include "arp.h"
#include "../core/net.h"
#include "../core/netdev.h"
#include "ethernet.h"
#include "../utils.h"
#include "../../kernel/klog.h"
#include "../../kernel/sync.h"
#include "../../kernel/timer.h"
#include "../../include/string.h"
#include "../l3/ipv4.h"

/* ========================================
 * Cache ARP
 * ======================================== */

/* Taille maximale du cache ARP */
#define ARP_CACHE_SIZE  1024

/* Entrée du cache ARP */
typedef struct {
    uint8_t ip[4];          /* Adresse IP */
    uint8_t mac[6];         /* Adresse MAC */
    bool    valid;          /* Entrée valide? */
} arp_cache_entry_t;

/* Table du cache ARP */
static arp_cache_entry_t arp_cache[ARP_CACHE_SIZE];
static int arp_cache_count = 0;

/**
 * Compare deux adresses IP.
 */
static bool arp_ip_equals(const uint8_t* ip1, const uint8_t* ip2)
{
    return (ip1[0] == ip2[0] && ip1[1] == ip2[1] &&
            ip1[2] == ip2[2] && ip1[3] == ip2[3]);
}

/**
 * Copie une adresse MAC.
 */
static void mac_copy(uint8_t* dest, const uint8_t* src)
{
    for (int i = 0; i < 6; i++) {
        dest[i] = src[i];
    }
}

/**
 * Copie une adresse IP.
 */
static void arp_ip_copy(uint8_t* dest, const uint8_t* src)
{
    for (int i = 0; i < 4; i++) {
        dest[i] = src[i];
    }
}

/* Note: print_mac and print_ip removed - using KLOG instead */

/* ========================================
 * Fonctions du cache ARP
 * ======================================== */

/**
 * Ajoute ou met à jour une entrée dans le cache ARP.
 */
void arp_cache_add(uint8_t* ip, uint8_t* mac)
{
    /* Chercher si l'entrée existe déjà */
    for (int i = 0; i < ARP_CACHE_SIZE; i++) {
        if (arp_cache[i].valid && arp_ip_equals(arp_cache[i].ip, ip)) {
            /* Mettre à jour la MAC */
            mac_copy(arp_cache[i].mac, mac);
            return;
        }
    }
    
    /* Chercher une entrée libre */
    for (int i = 0; i < ARP_CACHE_SIZE; i++) {
        if (!arp_cache[i].valid) {
            arp_ip_copy(arp_cache[i].ip, ip);
            mac_copy(arp_cache[i].mac, mac);
            arp_cache[i].valid = true;
            arp_cache_count++;
            
            KLOG_DEBUG_DEC("ARP", "Cache entry added: ", i); 
            return;
        }
    }
    
    /* Cache plein, écraser la première entrée (simple LRU) */
    arp_ip_copy(arp_cache[0].ip, ip);
    mac_copy(arp_cache[0].mac, mac);
    arp_cache[0].valid = true;

    KLOG_WARN("ARP", "Cache full, replaced entry 0");
}

/* ========================================
 * Paquets en attente de résolution
 * ======================================== */

/* Comme unres_qlen sous Linux : quelques paquets par voisin non résolu. */
#define ARP_PENDING_MAX     16
#define ARP_PENDING_BYTES   1500
#define ARP_PENDING_TTL_MS  3000

typedef struct {
    bool          used;
    uint8_t       next_hop[4];
    uint8_t       dest_ip[4];
    uint8_t       protocol;
    uint16_t      length;
    uint64_t      queued_at;
    NetInterface* netif;
    uint8_t       data[ARP_PENDING_BYTES];
} arp_pending_t;

static arp_pending_t arp_pending[ARP_PENDING_MAX];
/* Pris depuis l'IRQ réseau (réponse ARP) comme depuis les appels système. */
static spinlock_t arp_pending_lock;

void arp_queue_packet(NetInterface* netif, uint8_t* next_hop, uint8_t* dest_ip,
                      uint8_t protocol, const uint8_t* payload, int payload_len)
{
    if (!next_hop || !dest_ip || !payload || payload_len <= 0 ||
        payload_len > ARP_PENDING_BYTES)
        return;
    uint64_t now = timer_get_ticks();
    uint64_t flags = spinlock_irqsave(&arp_pending_lock);
    arp_pending_t* slot = NULL;
    arp_pending_t* oldest = &arp_pending[0];
    for (int i = 0; i < ARP_PENDING_MAX; i++) {
        arp_pending_t* p = &arp_pending[i];
        if (p->used && now - p->queued_at > ARP_PENDING_TTL_MS) p->used = false;
        if (!p->used) { if (!slot) slot = p; continue; }
        if (p->queued_at < oldest->queued_at) oldest = p;
    }
    if (!slot) slot = oldest; /* file pleine : le plus ancien est perdu */
    slot->used = true;
    arp_ip_copy(slot->next_hop, next_hop);
    arp_ip_copy(slot->dest_ip, dest_ip);
    slot->protocol = protocol;
    slot->length = (uint16_t)payload_len;
    slot->queued_at = now;
    slot->netif = netif;
    memcpy(slot->data, payload, (size_t)payload_len);
    spinlock_irqrestore(&arp_pending_lock, flags);
    arp_send_request(netif, next_hop);
}

/* Envoie, dans l'ordre d'arrivée, les paquets qui attendaient cette adresse. */
static void arp_flush_pending(const uint8_t* ip, uint8_t* mac)
{
    for (;;) {
        static uint8_t packet[ARP_PENDING_BYTES];
        uint8_t dest_ip[4];
        uint8_t protocol = 0;
        int length = 0;
        NetInterface* netif = NULL;
        uint64_t flags = spinlock_irqsave(&arp_pending_lock);
        arp_pending_t* next = NULL;
        for (int i = 0; i < ARP_PENDING_MAX; i++) {
            arp_pending_t* p = &arp_pending[i];
            if (p->used && arp_ip_equals(p->next_hop, ip) &&
                (!next || p->queued_at < next->queued_at))
                next = p;
        }
        if (next) {
            next->used = false;
            arp_ip_copy(dest_ip, next->dest_ip);
            protocol = next->protocol;
            length = next->length;
            netif = next->netif;
            memcpy(packet, next->data, (size_t)length);
        }
        if (!next) {
            spinlock_irqrestore(&arp_pending_lock, flags);
            return;
        }
        /* Envoi sous le verrou : le tampon statique n'est pas partagé. */
        ipv4_send_packet(netif, mac, dest_ip, protocol, packet, length);
        spinlock_irqrestore(&arp_pending_lock, flags);
    }
}

/**
 * Cherche une adresse MAC dans le cache ARP.
 */
bool arp_cache_lookup(uint8_t* ip, uint8_t* mac_out)
{
    for (int i = 0; i < ARP_CACHE_SIZE; i++) {
        if (arp_cache[i].valid && arp_ip_equals(arp_cache[i].ip, ip)) {
            mac_copy(mac_out, arp_cache[i].mac);
            return true;
        }
    }
    return false;
}

/**
 * Envoie une requête ARP.
 */
void arp_send_request(NetInterface* netif, uint8_t* target_ip)
{
    /* Buffer de 60 octets (taille min Ethernet) */
    uint8_t buffer[60];
    
    /* Utiliser la MAC de l'interface si fournie, sinon fallback sur l'ancienne API */
    uint8_t my_mac[6];
    uint8_t my_ip[4];
    
    if (netif != NULL) {
        for (int i = 0; i < 6; i++) {
            my_mac[i] = netif->mac_addr[i];
        }
        ip_u32_to_bytes(netif->ip_addr, my_ip);
    } else {
        netdev_get_mac(my_mac);
        for (int i = 0; i < 4; i++) {
            my_ip[i] = MY_IP[i];
        }
    }
    
    /* Initialiser à zéro */
    for (int i = 0; i < 60; i++) {
        buffer[i] = 0;
    }
    
    /* === Ethernet Header === */
    ethernet_header_t* eth = (ethernet_header_t*)buffer;
    
    /* Destination = Broadcast */
    for (int i = 0; i < 6; i++) {
        eth->dest_mac[i] = 0xFF;
    }
    
    /* Source = notre MAC */
    for (int i = 0; i < 6; i++) {
        eth->src_mac[i] = my_mac[i];
    }
    
    eth->ethertype = htons(ETH_TYPE_ARP);
    
    /* === ARP Packet === */
    arp_packet_t* arp = (arp_packet_t*)(buffer + ETHERNET_HEADER_SIZE);
    
    arp->hardware_type = htons(ARP_HW_ETHERNET);
    arp->protocol_type = htons(ARP_PROTO_IPV4);
    arp->hardware_size = 6;
    arp->protocol_size = 4;
    arp->opcode = htons(ARP_OP_REQUEST);
    
    /* Sender = nous */
    for (int i = 0; i < 6; i++) {
        arp->src_mac[i] = my_mac[i];
    }
    for (int i = 0; i < 4; i++) {
        arp->src_ip[i] = my_ip[i];
    }
    
    /* Target = MAC inconnue (0), IP cible */
    for (int i = 0; i < 6; i++) {
        arp->dest_mac[i] = 0x00;
    }
    for (int i = 0; i < 4; i++) {
        arp->dest_ip[i] = target_ip[i];
    }
    
    /* Envoyer */
    bool sent = false;
    if (netif != NULL && netif->send != NULL) {
        sent = (netif->send(netif, buffer, 60) >= 0);
    } else {
        sent = netdev_send(buffer, 60);
    }
    
    if (sent) {
        KLOG_INFO("ARP", "Request sent");
    } else {
        KLOG_ERROR("ARP", "Error sending request!");
    }
}

/**
 * Envoie une réponse ARP.
 * 
 * @param netif      Interface réseau à utiliser pour l'envoi
 * @param target_mac MAC de la cible (celui qui a envoyé la requête)
 * @param target_ip  IP de la cible
 */
void arp_send_reply(NetInterface* netif, uint8_t* target_mac, uint8_t* target_ip)
{
    /* Buffer de 60 octets (taille min Ethernet) sur la stack */
    uint8_t buffer[60];
    
    /* Utiliser la MAC/IP de l'interface si fournie, sinon fallback */
    uint8_t my_mac[6];
    uint8_t my_ip[4];
    
    if (netif != NULL) {
        for (int i = 0; i < 6; i++) {
            my_mac[i] = netif->mac_addr[i];
        }
        ip_u32_to_bytes(netif->ip_addr, my_ip);
    } else {
        netdev_get_mac(my_mac);
        for (int i = 0; i < 4; i++) {
            my_ip[i] = MY_IP[i];
        }
    }
    
    /* Initialiser à zéro (padding) */
    for (int i = 0; i < 60; i++) {
        buffer[i] = 0;
    }
    
    /* === Ethernet Header (14 bytes) === */
    ethernet_header_t* eth = (ethernet_header_t*)buffer;
    
    /* Destination MAC = celui qui a fait la requête */
    for (int i = 0; i < 6; i++) {
        eth->dest_mac[i] = target_mac[i];
    }
    
    /* Source MAC = notre MAC */
    for (int i = 0; i < 6; i++) {
        eth->src_mac[i] = my_mac[i];
    }
    
    /* EtherType = ARP (0x0806) en big-endian */
    eth->ethertype = htons(ETH_TYPE_ARP);
    
    /* === ARP Packet (28 bytes) === */
    arp_packet_t* arp = (arp_packet_t*)(buffer + ETHERNET_HEADER_SIZE);
    
    /* Hardware Type = Ethernet (1) */
    arp->hardware_type = htons(ARP_HW_ETHERNET);
    
    /* Protocol Type = IPv4 (0x0800) */
    arp->protocol_type = htons(ARP_PROTO_IPV4);
    
    /* Hardware Size = 6 (MAC address) */
    arp->hardware_size = 6;
    
    /* Protocol Size = 4 (IPv4 address) */
    arp->protocol_size = 4;
    
    /* Opcode = Reply (2) */
    arp->opcode = htons(ARP_OP_REPLY);
    
    /* Sender MAC = notre MAC */
    for (int i = 0; i < 6; i++) {
        arp->src_mac[i] = my_mac[i];
    }
    
    /* Sender IP = notre IP */
    for (int i = 0; i < 4; i++) {
        arp->src_ip[i] = my_ip[i];
    }
    
    /* Target MAC = MAC de celui qui a demandé */
    for (int i = 0; i < 6; i++) {
        arp->dest_mac[i] = target_mac[i];
    }
    
    /* Target IP = IP de celui qui a demandé */
    for (int i = 0; i < 4; i++) {
        arp->dest_ip[i] = target_ip[i];
    }
    
    /* Envoyer le paquet via l'interface ou l'ancienne API */
    bool sent = false;
    if (netif != NULL && netif->send != NULL) {
        sent = (netif->send(netif, buffer, 60) >= 0);
    } else {
        sent = netdev_send(buffer, 60);
    }
    
    if (sent) {
        KLOG_INFO("ARP", "Reply sent");
    } else {
        KLOG_ERROR("ARP", "Error: No network device!");
    }
}

/**
 * Traite un paquet ARP reçu.
 */
void arp_handle_packet(NetInterface* netif, ethernet_header_t* eth, uint8_t* packet_data, int len)
{
    (void)eth;  /* Utilisé plus tard pour construire la réponse */
    
    /* Vérifier la taille minimale */
    if (len < ARP_PACKET_SIZE) {
        KLOG_ERROR_DEC("ARP", "Packet too short: ", len);
        return;
    }
    
    /* Caster les données en structure ARP */
    arp_packet_t* arp = (arp_packet_t*)packet_data;
    
    /* Vérifier que c'est bien de l'ARP pour Ethernet/IPv4 */
    uint16_t hw_type = ntohs(arp->hardware_type);
    uint16_t proto_type = ntohs(arp->protocol_type);
    uint16_t opcode = ntohs(arp->opcode);
    
    if (hw_type != ARP_HW_ETHERNET || proto_type != ARP_PROTO_IPV4) {
        KLOG_WARN("ARP", "Unsupported HW/Proto type");
        return;
    }
    
    /* Obtenir notre IP depuis l'interface ou les globales */
    uint8_t my_ip[4];
    if (netif != NULL && netif->ip_addr != 0) {
        ip_u32_to_bytes(netif->ip_addr, my_ip);
    } else {
        for (int i = 0; i < 4; i++) {
            my_ip[i] = MY_IP[i];
        }
    }
    
    /* Traiter selon l'opcode */
    switch (opcode) {
        case ARP_OP_REQUEST:
            /* ARP Request - quelqu'un cherche une adresse MAC */
            KLOG_DEBUG("ARP", "Request received");
            
            /* Ajouter l'émetteur au cache ARP (on apprend de chaque request) */
            arp_cache_add(arp->src_ip, arp->src_mac);
            arp_flush_pending(arp->src_ip, arp->src_mac);
            
            /* Vérifier si c'est pour nous */
            if (arp_ip_equals(arp->dest_ip, my_ip)) {
                KLOG_INFO("ARP", "Request for us, sending reply");
                
                /* Envoyer la réponse ARP via l'interface */
                arp_send_reply(netif, arp->src_mac, arp->src_ip);
            }
            break;
            
        case ARP_OP_REPLY:
            /* ARP Reply - quelqu'un nous donne son adresse MAC */
            KLOG_INFO("ARP", "Reply received");
            
            /* Ajouter au cache ARP */
            arp_cache_add(arp->src_ip, arp->src_mac);
            arp_flush_pending(arp->src_ip, arp->src_mac);
            break;
            
        default:
            KLOG_WARN_DEC("ARP", "Unknown opcode: ", opcode);
            break;
    }
}
