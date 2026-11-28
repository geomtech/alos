/* src/net/l4/udp.c - UDP Protocol Handler */
#include "udp.h"
#include "udp_socket.h"
#include "dhcp.h"
#include "dns.h"
#include "../l3/ipv4.h"
#include "../l3/route.h"
#include "../l2/arp.h"
#include "../core/netdev.h"
#include "../utils.h"
#include "../../kernel/klog.h"

/* Note: print_ip removed - using KLOG instead */

/**
 * Traite un paquet UDP reçu.
 */
void udp_handle_packet(ipv4_header_t* ip_hdr, uint8_t* data, int len)
{
    /* Vérifier la taille minimale */
    if (data == NULL || len < UDP_HEADER_SIZE) {
        KLOG_ERROR_DEC("UDP", "Packet too short: ", len);
        return;
    }

    /* Caster en header UDP */
    udp_header_t* udp = (udp_header_t*)data;

    /* Convertir les ports en host byte order */
    uint16_t src_port = ntohs(udp->src_port);
    uint16_t dest_port = ntohs(udp->dest_port);
    uint16_t udp_len = ntohs(udp->length);

    /* Vérifier la longueur */
    if (udp_len < UDP_HEADER_SIZE || udp_len > len) {
        KLOG_ERROR_DEC("UDP", "Invalid length: ", udp_len);
        return;
    }

    /* Calculer le pointeur vers le payload UDP */
    uint8_t* payload = data + UDP_HEADER_SIZE;
    int payload_len = udp_len - UDP_HEADER_SIZE;
    /* Sockets natifs d'abord ; les ports du DHCP et du DNS noyau leur sont
     * reserves, le comportement historique ci-dessous est donc preserve. */
    if (ip_hdr != NULL &&
        udp_socket_deliver(ip_hdr->src_ip, ip_hdr->dest_ip, src_port, dest_port,
                           payload, payload_len)) {
        return;
    }

    if (dest_port == UDP_PORT_DHCP_CLIENT)
        dhcp_handle_packet(NULL, payload, payload_len);
    else if (ip_hdr && src_port == DNS_PORT && dest_port == DNS_CLIENT_PORT)
        dns_handle_packet(ip_hdr->src_ip, payload, payload_len);
}

/**
 * Envoie un paquet UDP.
 */
void udp_send_packet(uint8_t* dest_ip, uint16_t src_port, uint16_t dest_port,
                     uint8_t* data, int len)
{
    /* Buffer pour le paquet UDP (header + payload) */
    uint8_t buffer[1500];  /* MTU - headers */
    
    /* Vérifier que le paquet n'est pas trop grand */
    if (len > (int)(sizeof(buffer) - UDP_HEADER_SIZE)) {
        KLOG_ERROR_DEC("UDP", "Payload too large: ", len);
        return;
    }

    /* === Construire le header UDP === */
    udp_header_t* udp = (udp_header_t*)buffer;
    
    udp->src_port = htons(src_port);
    udp->dest_port = htons(dest_port);
    udp->length = htons(UDP_HEADER_SIZE + len);
    udp->checksum = 0;  /* Optionnel en IPv4, on le laisse à 0 */

    /* === Copier le payload === */
    uint8_t* payload = buffer + UDP_HEADER_SIZE;
    for (int i = 0; i < len; i++) {
        payload[i] = data[i];
    }

    /* === Résoudre la MAC de destination === */
    uint8_t dest_mac[6];
    uint8_t next_hop[4];
    
    /* Trouver le next hop (gateway si nécessaire) */
    if (!route_get_next_hop(dest_ip, next_hop)) {
        KLOG_ERROR("UDP", "No route to destination");
        return;
    }
    
    /* Obtenir l'interface par défaut */
    NetInterface* netif = netif_get_default();
    
    /* Résoudre la MAC via ARP cache */
    if (!arp_cache_lookup(next_hop, dest_mac)) {
        /* MAC pas dans le cache, envoyer une requête ARP */
        KLOG_WARN("UDP", "MAC unknown, sending ARP request...");
        
        arp_send_request(netif, next_hop);
        
        /* Pour l'instant, on abandonne - dans un vrai OS, on mettrait
         * le paquet en queue et on réessaierait après la réponse ARP */
        KLOG_ERROR("UDP", "Packet dropped (ARP pending)");
        return;
    }

    /* === Envoyer via IPv4 === */
    ipv4_send_packet(netif, dest_mac, dest_ip, IP_PROTO_UDP, buffer, UDP_HEADER_SIZE + len);
}
