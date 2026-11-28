/* src/net/l4/udp_socket.c - Sockets UDP natifs AF_INET/SOCK_DGRAM
 *
 * Table de sockets protegee par un spinlock avec IRQ masquees : la livraison
 * se fait depuis le chemin RX (contexte IRQ), la consommation depuis les
 * appels systeme. Chaque socket possede une file circulaire bornee de
 * datagrammes ; aucune allocation n'a lieu en contexte IRQ.
 */
#include "udp_socket.h"
#include "udp.h"
#include "dns.h"
#include "../l3/ipv4.h"
#include "../l3/route.h"
#include "../l2/arp.h"
#include "../core/net.h"
#include "../core/netdev.h"
#include "../utils.h"
#include "../../mm/kheap.h"
#include "../../include/errno.h"
#include "../../include/string.h"
#include "../../kernel/native_poll.h"

#define UDP_EPHEMERAL_FIRST 49152u
#define UDP_EPHEMERAL_COUNT (65536u - UDP_EPHEMERAL_FIRST)
static spinlock_t udp_sockets_lock = {0};
static udp_socket_t *udp_sockets[UDP_SOCKET_MAX];
static uint32_t next_ephemeral;

static uint32_t address_from_bytes(const uint8_t b[4]) {
    uint32_t a;
    memcpy(&a, b, 4);
    return a;
}

static uint32_t interface_address(void) {
    NetInterface *ni = netif_get_default();
    return ni && ni->ip_addr ? htonl(ni->ip_addr) : 0;
}

static bool is_loopback(uint32_t address) {
    return (address & 0xFF) == 127;
}

bool udp_socket_is_local(uint32_t address) {
    uint32_t own = interface_address();
    return is_loopback(address) || (own && address == own);
}

udp_socket_t *udp_socket_create(void) {
    udp_socket_t *s = kmalloc(sizeof(*s));
    if (!s) return NULL;
    memset(s, 0, sizeof(*s));
    wait_queue_init(&s->recv_waitqueue);
    uint64_t flags = spinlock_irqsave(&udp_sockets_lock);
    int slot = -1;
    for (int i = 0; i < UDP_SOCKET_MAX && slot < 0; ++i)
        if (!udp_sockets[i]) slot = i;
    if (slot >= 0) udp_sockets[slot] = s;
    spinlock_irqrestore(&udp_sockets_lock, flags);
    if (slot < 0) { kfree(s); return NULL; }
    return s;
}

void udp_socket_release(udp_socket_t *s) {
    if (!s) return;
    uint64_t flags = spinlock_irqsave(&udp_sockets_lock);
    for (int i = 0; i < UDP_SOCKET_MAX; ++i)
        if (udp_sockets[i] == s) udp_sockets[i] = NULL;
    spinlock_irqrestore(&udp_sockets_lock, flags);
    wait_queue_wake_all(&s->recv_waitqueue);
    kfree(s);
}

static bool port_used_locked(uint16_t port) {
    if (port == UDP_PORT_DHCP_CLIENT || port == DNS_CLIENT_PORT) return true;
    for (int i = 0; i < UDP_SOCKET_MAX; ++i)
        if (udp_sockets[i] && udp_sockets[i]->local_port == port) return true;
    return false;
}

static int bind_locked(udp_socket_t *s, uint32_t address, uint16_t port) {
    if (s->local_port) return -EINVAL;
    if (port) {
        if (port_used_locked(port)) return -EADDRINUSE;
    } else {
        for (uint32_t attempt = 0; attempt < UDP_EPHEMERAL_COUNT && !port; ++attempt) {
            uint16_t candidate = (uint16_t)(UDP_EPHEMERAL_FIRST +
                (next_ephemeral + attempt) % UDP_EPHEMERAL_COUNT);
            if (!port_used_locked(candidate)) {
                port = candidate;
                next_ephemeral = (next_ephemeral + attempt + 1) % UDP_EPHEMERAL_COUNT;
            }
        }
        if (!port) return -EADDRINUSE;
    }
    s->local_port = port;
    s->bound_address = address;
    return 0;
}

int udp_socket_bind(udp_socket_t *s, uint32_t address, uint16_t port) {
    if (address && !udp_socket_is_local(address)) return -EADDRNOTAVAIL;
    uint64_t flags = spinlock_irqsave(&udp_sockets_lock);
    int error = bind_locked(s, address, port);
    spinlock_irqrestore(&udp_sockets_lock, flags);
    return error;
}

int udp_socket_connect(udp_socket_t *s, uint32_t address, uint16_t port) {
    uint64_t flags = spinlock_irqsave(&udp_sockets_lock);
    int error = s->local_port ? 0 : bind_locked(s, 0, 0);
    if (!error) {
        s->connected = true;
        s->remote_address = address;
        s->remote_port = port;
        /* Comme Linux : les datagrammes deja en file d'un autre pair restent. */
    }
    spinlock_irqrestore(&udp_sockets_lock, flags);
    return error;
}

void udp_socket_disconnect(udp_socket_t *s) {
    uint64_t flags = spinlock_irqsave(&udp_sockets_lock);
    s->connected = false;
    s->remote_address = 0;
    s->remote_port = 0;
    spinlock_irqrestore(&udp_sockets_lock, flags);
}

uint32_t udp_socket_local_address(udp_socket_t *s) {
    if (s->bound_address) return s->bound_address;
    if (!s->connected) return 0;
    if (is_loopback(s->remote_address)) return htonl(0x7F000001u);
    return interface_address();
}

static bool enqueue_locked(udp_socket_t *s, uint32_t address, uint16_t port,
                           const uint8_t *payload, int length) {
    if (s->count == UDP_SOCKET_QUEUE_LENGTH) { ++s->dropped; return false; }
    udp_datagram_t *d = &s->queue[(s->head + s->count) % UDP_SOCKET_QUEUE_LENGTH];
    if (length > UDP_SOCKET_MAX_PAYLOAD) length = UDP_SOCKET_MAX_PAYLOAD;
    d->address = address;
    d->port = port;
    d->length = (uint16_t)length;
    memcpy(d->data, payload, (size_t)length);
    ++s->count;
    return true;
}

static bool deliver(uint32_t source, uint32_t destination, uint16_t source_port,
                    uint16_t destination_port, const uint8_t *payload, int length) {
    udp_socket_t *target = NULL;
    bool queued = false;
    uint64_t flags = spinlock_irqsave(&udp_sockets_lock);
    for (int i = 0; i < UDP_SOCKET_MAX && !target; ++i) {
        udp_socket_t *s = udp_sockets[i];
        if (!s || s->local_port != destination_port) continue;
        if (s->bound_address && s->bound_address != destination) continue;
        if (s->connected && (s->remote_address != source ||
                             s->remote_port != source_port)) continue;
        target = s;
    }
    if (target) queued = enqueue_locked(target, source, source_port, payload, length);
    spinlock_irqrestore(&udp_sockets_lock, flags);
    if (queued) {
        wait_queue_wake_all(&target->recv_waitqueue);
        native_poll_notify();
    }
    return target != NULL;
}

bool udp_socket_deliver(const uint8_t source[4], const uint8_t destination[4],
                        uint16_t source_port, uint16_t destination_port,
                        const uint8_t *payload, int length) {
    uint32_t own = interface_address();
    uint32_t dest = address_from_bytes(destination);
    /* Pas de SO_BROADCAST/multicast : seuls les datagrammes unicast pour nous. */
    if (!own || dest != own || length < 0) return false;
    if (destination_port == UDP_PORT_DHCP_CLIENT ||
        destination_port == DNS_CLIENT_PORT) return false;
    return deliver(address_from_bytes(source), dest, source_port,
                   destination_port, payload, length);
}

static uint16_t udp_checksum(const uint8_t source[4], const uint8_t destination[4],
                             const uint8_t *segment, int length) {
    uint32_t sum = 0;
    for (int i = 0; i < 4; i += 2) {
        sum += (uint32_t)(source[i] << 8 | source[i + 1]);
        sum += (uint32_t)(destination[i] << 8 | destination[i + 1]);
    }
    sum += IP_PROTO_UDP;
    sum += (uint32_t)length;
    for (int i = 0; i + 1 < length; i += 2)
        sum += (uint32_t)(segment[i] << 8 | segment[i + 1]);
    if (length & 1) sum += (uint32_t)(segment[length - 1] << 8);
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    uint16_t result = (uint16_t)~sum;
    return result ? result : 0xFFFF;
}

int udp_socket_send(udp_socket_t *s, uint32_t address, uint16_t port,
                    const void *data, size_t length) {
    if (length > UDP_SOCKET_MAX_PAYLOAD) return -EMSGSIZE;
    if (!port) return -EINVAL;
    if (!s->local_port) {
        uint64_t flags = spinlock_irqsave(&udp_sockets_lock);
        int error = s->local_port ? 0 : bind_locked(s, 0, 0);
        spinlock_irqrestore(&udp_sockets_lock, flags);
        if (error) return error;
    }
    if (udp_socket_is_local(address)) {
        if (s->bound_address && is_loopback(s->bound_address) != is_loopback(address))
            return -EINVAL;
        uint32_t source = is_loopback(address) ? address : interface_address();
        if (s->bound_address) source = s->bound_address;
        /* Livraison locale directe : pas d'interface loopback dans la pile. */
        deliver(source, address, s->local_port, port, data, (int)length);
        return (int)length;
    }
    if (s->bound_address && is_loopback(s->bound_address)) return -EINVAL;
    /* Sans SO_BROADCAST (EACCES comme Linux) ni routage multicast. */
    if (address == 0xFFFFFFFFu) return -EACCES;
    if ((address & 0xF0) == 0xE0) return -EOPNOTSUPP;
    if (!address) return -EINVAL;
    NetInterface *ni = netif_get_default();
    if (!ni || !ni->ip_addr) return -ENETUNREACH;
    uint8_t destination[4], source[4], next_hop[4], mac[6];
    memcpy(destination, &address, 4);
    ip_u32_to_bytes(ni->ip_addr, source);
    if (!route_get_next_hop(destination, next_hop)) return -ENETUNREACH;
    if (!arp_cache_lookup(next_hop, mac)) {
        arp_send_request(ni, next_hop);
        return -EHOSTUNREACH;
    }
    uint8_t *packet = kmalloc(UDP_HEADER_SIZE + length);
    if (!packet) return -ENOBUFS;
    udp_header_t *header = (udp_header_t *)packet;
    header->src_port = htons(s->local_port);
    header->dest_port = htons(port);
    header->length = htons((uint16_t)(UDP_HEADER_SIZE + length));
    header->checksum = 0;
    if (length) memcpy(packet + UDP_HEADER_SIZE, data, length);
    uint16_t checksum = udp_checksum(source, destination, packet,
                                     (int)(UDP_HEADER_SIZE + length));
    header->checksum = htons(checksum);
    net_lock();
    ipv4_send_packet(ni, mac, destination, IP_PROTO_UDP, packet,
                     (int)(UDP_HEADER_SIZE + length));
    net_unlock();
    kfree(packet);
    return (int)length;
}

int udp_socket_receive(udp_socket_t *s, void *data, size_t capacity, bool peek,
                       uint32_t *address, uint16_t *port, size_t *full) {
    uint64_t flags = spinlock_irqsave(&udp_sockets_lock);
    if (!s->count) {
        spinlock_irqrestore(&udp_sockets_lock, flags);
        return -EAGAIN;
    }
    udp_datagram_t *d = &s->queue[s->head];
    size_t n = capacity < d->length ? capacity : d->length;
    memcpy(data, d->data, n);
    if (address) *address = d->address;
    if (port) *port = d->port;
    if (full) *full = d->length;
    if (!peek) {
        s->head = (s->head + 1) % UDP_SOCKET_QUEUE_LENGTH;
        --s->count;
    }
    spinlock_irqrestore(&udp_sockets_lock, flags);
    return (int)n;
}

bool udp_socket_readable(udp_socket_t *s) {
    return __atomic_load_n(&s->count, __ATOMIC_RELAXED) != 0;
}

int udp_socket_next_length(udp_socket_t *s) {
    uint64_t flags = spinlock_irqsave(&udp_sockets_lock);
    int length = s->count ? s->queue[s->head].length : 0;
    spinlock_irqrestore(&udp_sockets_lock, flags);
    return length;
}
