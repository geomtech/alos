/* src/net/l4/udp_socket.h - Sockets UDP natifs AF_INET/SOCK_DGRAM */
#ifndef NET_UDP_SOCKET_H
#define NET_UDP_SOCKET_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "../../kernel/thread.h"

/* MTU Ethernet 1500 - IPv4 20 - UDP 8 ; pas de fragmentation IP. */
#define UDP_SOCKET_MAX_PAYLOAD 1472
/* File de reception bornee par socket ; les datagrammes en excedent sont perdus. */
#define UDP_SOCKET_QUEUE_LENGTH 16
#define UDP_SOCKET_MAX 128

typedef struct {
    uint32_t address;   /* Ordre reseau */
    uint16_t port;      /* Ordre hote */
    uint16_t length;
    uint8_t data[UDP_SOCKET_MAX_PAYLOAD];
} udp_datagram_t;

/* Adresses en ordre reseau (comme sin_addr), ports en ordre hote. */
typedef struct udp_socket {
    uint32_t bound_address;
    uint16_t local_port;
    bool connected;
    uint32_t remote_address;
    uint16_t remote_port;
    uint32_t head, count, dropped;
    wait_queue_t recv_waitqueue;
    udp_datagram_t queue[UDP_SOCKET_QUEUE_LENGTH];
} udp_socket_t;

udp_socket_t *udp_socket_create(void);
void udp_socket_release(udp_socket_t *socket);
int udp_socket_bind(udp_socket_t *socket, uint32_t address, uint16_t port);
int udp_socket_connect(udp_socket_t *socket, uint32_t address, uint16_t port);
void udp_socket_disconnect(udp_socket_t *socket);
/* Envoi depuis un tampon noyau ; ne dort pas (ARP deja resolu par l'appelant). */
int udp_socket_send(udp_socket_t *socket, uint32_t address, uint16_t port,
                    const void *data, size_t length);
/* Retourne la longueur copiee ou -EAGAIN ; *full recoit la taille reelle. */
int udp_socket_receive(udp_socket_t *socket, void *data, size_t capacity, bool peek,
                       uint32_t *address, uint16_t *port, size_t *full);
bool udp_socket_readable(udp_socket_t *socket);
int udp_socket_next_length(udp_socket_t *socket);
uint32_t udp_socket_local_address(udp_socket_t *socket);
bool udp_socket_is_local(uint32_t address);
/* Appele depuis le chemin RX (contexte IRQ) ; true si un socket natif l'a pris. */
bool udp_socket_deliver(const uint8_t source[4], const uint8_t destination[4],
                        uint16_t source_port, uint16_t destination_port,
                        const uint8_t *payload, int length);

#endif
