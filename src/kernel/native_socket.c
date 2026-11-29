#include "native_socket.h"
#include "native_poll.h"
#include "native_network_cleanup.h"
#include "process.h"
#include "uaccess.h"
#include "unix_socket.h"
#include "../include/errno.h"
#include "../net/l4/tcp.h"
#include "../net/l4/udp_socket.h"
#include "../net/core/net.h"
#include "../net/core/netdev.h"
#include "../mm/kheap.h"
#include "../net/l2/arp.h"
#include "../net/l3/route.h"
#include "timer.h"

static spinlock_t resources_lock = {0};
static native_network_resources_t *resources;
void native_network_resources_register(native_network_resources_t *r) {
    r->thread = thread_current();
    uint64_t flags = spinlock_irqsave(&resources_lock);
    r->own_description = r->description != NULL;
    for (native_network_resources_t *p = resources; p; p = p->next)
        if (p->thread == r->thread && p->description == r->description)
            r->own_description = false;
    r->next = resources; resources = r;
    spinlock_irqrestore(&resources_lock,flags);
}
void native_network_resources_unregister(native_network_resources_t *r) {
    uint64_t flags = spinlock_irqsave(&resources_lock);
    native_network_resources_t **p = &resources;
    while (*p && *p != r) p = &(*p)->next;
    if (*p) *p = r->next;
    spinlock_irqrestore(&resources_lock,flags);
}
static void cleanup_resources(thread_t *thread, bool poll_resources) {
    if (!thread) return;
    if (thread->current_wait_queue) {
        wait_queue_remove(thread->current_wait_queue,thread);
        thread->current_wait_queue = NULL;
    }
    for (;;) {
        uint64_t flags = spinlock_irqsave(&resources_lock);
        native_network_resources_t **p = &resources;
        while (*p && ((*p)->thread != thread ||
                      (*p)->poll_resources != poll_resources)) p = &(*p)->next;
        native_network_resources_t *r = *p;
        if (r) *p = r->next;
        spinlock_irqrestore(&resources_lock,flags);
        if (!r) break;
        if (r->own_description) file_description_release(r->description);
        for (uint64_t i = 0; i < r->description_count; ++i)
            file_description_release(r->descriptions[i]);
        kfree(r->allocation1); kfree(r->allocation2);
    }
}
void native_socket_thread_cleanup(thread_t *thread) { cleanup_resources(thread,false); }
void native_poll_thread_cleanup(thread_t *thread) { cleanup_resources(thread,true); }
void native_network_thread_cleanup(thread_t *thread) {
    native_socket_thread_cleanup(thread);
    native_poll_thread_cleanup(thread);
}

static file_descriptor_t *table(void) {
    process_t *p = process_current();
    return p ? p->fd_table : NULL;
}
static bool terminating(void) {
    thread_t *t = thread_current();
    return t && t->should_terminate;
}
static bool readable(void *ctx) {
    tcp_socket_t *s = ctx;
    return s->recv_count || s->state != TCP_STATE_ESTABLISHED ||
           s->read_shutdown || s->socket_error || terminating();
}
static bool accept_ready(void *ctx) {
    tcp_socket_t *s = ctx;
    return tcp_native_ready_client(s->local_port) ||
           s->state != TCP_STATE_LISTEN || terminating();
}
static bool connect_ready(void *ctx) {
    tcp_socket_t *s = ctx;
    return s->state != TCP_STATE_SYN_SENT || s->socket_error || terminating();
}
short native_socket_poll(open_file_description_t *d, short events) {
    tcp_socket_t *s = d->socket;
    short r = 0;
    if (s->socket_error) r |= ALOS_POLLERR;
    if (s->state == TCP_STATE_LISTEN) {
        if (tcp_native_ready_client(s->local_port)) r |= events & ALOS_POLLIN;
    } else {
        if (s->recv_count || s->read_shutdown || s->state == TCP_STATE_CLOSE_WAIT ||
            (s->state == TCP_STATE_CLOSED && s->remote_port) ||
            s->socket_error) r |= events & ALOS_POLLIN;
        if ((s->state == TCP_STATE_ESTABLISHED || s->state == TCP_STATE_CLOSE_WAIT) &&
            !s->write_shutdown) r |= events & ALOS_POLLOUT;
        if (s->state == TCP_STATE_CLOSED && s->remote_port) r |= ALOS_POLLHUP;
        if (s->read_shutdown && s->write_shutdown) r |= ALOS_POLLHUP;
    }
    return r;
}
int64_t native_socket_read(open_file_description_t *d, void *buffer,
                           uint64_t count, int flags) {
    if (flags & ~(ALOS_MSG_PEEK | ALOS_MSG_DONTWAIT)) return -EOPNOTSUPP;
    if (count > INT64_MAX) return -EINVAL;
    tcp_socket_t *s = d->socket;
    if (!count) return 0;
    if (!user_range_valid(buffer, count, true)) return -EFAULT;
    native_network_resources_t held = {.description = d};
    native_network_resources_register(&held);
    int64_t result;
    for (;;) {
        net_lock();
        /* RX s'exécute aussi depuis l'IRQ du BSP. Le fault-in est fait
         * hors de cette section, sans retenir le verrou réseau. */
        uint64_t irq_flags = spinlock_irqsave(NULL);
        if (s->recv_count) {
            uint64_t n = count < s->recv_count ? count : s->recv_count;
            uint32_t capacity = tcp_recv_capacity(s);
            const uint8_t *storage = tcp_recv_storage(s);
            uint64_t first = capacity - s->recv_tail;
            if (first > n) first = n;
            if (copy_to_user_nofault(buffer, storage + s->recv_tail, first) ||
                (n > first &&
                 copy_to_user_nofault((uint8_t *)buffer + first, storage, n - first))) {
                spinlock_irqrestore(NULL, irq_flags);
                net_unlock();
                if (user_range_valid(buffer, n, true)) continue;
                result = -EFAULT;
                break;
            }
            if (!(flags & ALOS_MSG_PEEK)) {
                uint32_t old_window = s->window;
                s->recv_tail = (s->recv_tail + n) % capacity;
                s->recv_count -= n;
                s->window = capacity - s->recv_count;
                if (s->state == TCP_STATE_ESTABLISHED &&
                    (!old_window || !s->recv_count || n >= capacity / 4 ||
                     (old_window < capacity / 2 && s->window >= capacity / 2)))
                    tcp_send_packet(s,TCP_FLAG_ACK,NULL,0);
            }
            result = (int64_t)n;
            spinlock_irqrestore(NULL, irq_flags);
            net_unlock();
            break;
        }
        if (s->read_shutdown || s->state == TCP_STATE_CLOSE_WAIT) result = 0;
        else if (s->socket_error) result = -s->socket_error;
        else if (s->state == TCP_STATE_CLOSED && s->remote_port) result = 0;
        else if (s->state != TCP_STATE_ESTABLISHED) result = -ENOTCONN;
        else if ((d->flags & O_NONBLOCK) || (flags & ALOS_MSG_DONTWAIT)) result = -EAGAIN;
        else {
            spinlock_irqrestore(NULL, irq_flags);
            net_unlock();
            wait_queue_wait(&s->recv_waitqueue, readable, s);
            if (terminating()) { result = -EINTR; break; }
            continue;
        }
        spinlock_irqrestore(NULL, irq_flags);
        net_unlock();
        break;
    }
    native_network_resources_unregister(&held);
    return result;
}
int64_t native_socket_write(open_file_description_t *d, const void *buffer,
                            uint64_t count, int flags) {
    if (flags & ~(ALOS_MSG_DONTWAIT | ALOS_MSG_NOSIGNAL)) return -EOPNOTSUPP;
    if (count > INT64_MAX) return -EINVAL;
    if (!count) return 0;
    uint64_t n = count > 1460 ? 1460 : count;
    uint8_t *storage = kmalloc(n);
    if (!storage) return -ENOMEM;
    if (copy_from_user(storage, buffer, n)) { kfree(storage); return -EFAULT; }
    net_lock();
    int result = tcp_send_checked(d->socket, storage, (int)n);
    net_unlock(); kfree(storage); return result;
}
static int address_input(sockaddr_in_t *out, const void *p, uint64_t n) {
    if (n < sizeof(*out)) return -EINVAL;
    if (copy_from_user(out, p, sizeof(*out))) return -EFAULT;
    return out->sin_family == AF_INET ? 0 : -EAFNOSUPPORT;
}
static int address_validate(void *address, uint32_t *length, uint32_t *capacity) {
    if (!length || copy_from_user(capacity, length, sizeof(*capacity)) ||
        !user_range_valid(length, sizeof(*length), true)) return -EFAULT;
    size_t n = *capacity < sizeof(sockaddr_in_t) ? *capacity : sizeof(sockaddr_in_t);
    return user_range_valid(address, n, true) ? 0 : -EFAULT;
}
static int address_write(void *address, uint32_t *length, uint32_t capacity,
                         uint32_t ip, uint16_t port) {
    sockaddr_in_t a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr = ip;
    size_t n = capacity < sizeof(a) ? capacity : sizeof(a);
    uint32_t actual = sizeof(a);
    if (copy_to_user(address, &a, n) ||
        copy_to_user(length, &actual, sizeof(actual))) return -EFAULT;
    return 0;
}
static int address_output(tcp_socket_t *s, bool peer, void *address,
                           uint32_t *length, uint32_t capacity) {
    uint32_t ip = 0;
    if (peer) {
        for (int i = 0; i < 4; ++i) ((uint8_t *)&ip)[i] = s->remote_ip[i];
    } else {
        NetInterface *ni = netif_get_default();
        ip = s->bound_address;
        if (!ip && s->remote_port && ni) ip = htonl(ni->ip_addr);
    }
    return address_write(address, length, capacity, ip,
                         peer ? s->remote_port : s->local_port);
}
static int create_udp_socket(int type, file_descriptor_t *fds) {
    udp_socket_t *s = udp_socket_create();
    if (!s) return -ENOBUFS;
    open_file_description_t *d = file_description_create(FILE_TYPE_UDP_SOCKET,
        O_RDWR | (type & ALOS_SOCK_NONBLOCK ? O_NONBLOCK : 0), s);
    if (!d) { udp_socket_release(s); return -ENOMEM; }
    int fd = file_table_install_flags(fds, d, type & ALOS_SOCK_CLOEXEC ? FD_CLOEXEC : 0);
    if (fd < 0) { file_description_release(d); return -EMFILE; }
    native_poll_notify();
    return fd;
}
static int create_socket(int family, int type, int protocol) {
    if (family != AF_INET) return -EAFNOSUPPORT;
    int base = type & ~(ALOS_SOCK_NONBLOCK | ALOS_SOCK_CLOEXEC);
    if (base == SOCK_DGRAM) {
        if (protocol && protocol != IPPROTO_UDP) return -EPROTONOSUPPORT;
        file_descriptor_t *fds = table();
        return fds ? create_udp_socket(type, fds) : -ESRCH;
    }
    if (base != SOCK_STREAM) return -EPROTONOSUPPORT;
    if (protocol && protocol != IPPROTO_TCP) return -EPROTONOSUPPORT;
    file_descriptor_t *fds = table();
    if (!fds) return -ESRCH;
    net_lock();
    tcp_socket_t *s = tcp_socket_create();
    if (s) { s->native_posix = true; s->window = TCP_RECV_BUFFER_SIZE; }
    net_unlock();
    if (!s) return -ENOBUFS;
    open_file_description_t *d = file_description_create(FILE_TYPE_SOCKET,
        O_RDWR | (type & ALOS_SOCK_NONBLOCK ? O_NONBLOCK : 0), s);
    if (!d) { net_lock(); tcp_close(s); net_unlock(); return -ENOMEM; }
    int fd = file_table_install_flags(fds, d, type & ALOS_SOCK_CLOEXEC ? FD_CLOEXEC : 0);
    if (fd < 0) { file_description_release(d); return -EMFILE; }
    native_poll_notify();
    return fd;
}
/* Resout le MAC du prochain saut avant le SYN : la pile TCP n'a pas de file
 * d'attente ARP et echoue (EHOSTUNREACH) sur un cache froid. Attente bornee a
 * ~1 s (polling du cache) ; le connect() non bloquant bloque donc brievement
 * le temps de l'ARP, ce qui est documente dans docs/chromium-port.md. */
static void resolve_next_hop(const uint8_t remote[4]) {
    uint8_t ip[4] = {remote[0], remote[1], remote[2], remote[3]};
    uint8_t next_hop[4], mac[6];
    NetInterface *ni = netif_get_default();
    if (!ni || !route_get_next_hop(ip, next_hop)) return;
    if (arp_cache_lookup(next_hop, mac)) return;
    for (int attempt = 0; attempt < 5; ++attempt) {
        arp_send_request(ni, next_hop);
        for (int wait = 0; wait < 20; ++wait) {
            timer_sleep_ms(10);
            if (arp_cache_lookup(next_hop, mac)) return;
        }
    }
}

static int connect_socket(open_file_description_t *description,
                          const void *p, uint64_t n) {
    sockaddr_in_t address;
    int result = address_input(&address, p, n);
    if (result) return result;
    uint16_t port = ntohs(address.sin_port);
    uint8_t remote[4];
    for (int i = 0; i < 4; ++i)
        remote[i] = ((const uint8_t *)&address.sin_addr)[i];

    resolve_next_hop(remote);
    net_lock();
    result = tcp_connect_start(description->socket, remote, port);
    net_unlock();
    if (result) return result;
    if (description->flags & O_NONBLOCK) return -EINPROGRESS;

    wait_queue_wait(&description->socket->state_waitqueue,
                    connect_ready, description->socket);
    if (terminating()) return -EINTR;

    net_lock();
    if (description->socket->socket_error)
        result = -description->socket->socket_error;
    else if (description->socket->state == TCP_STATE_ESTABLISHED)
        result = 0;
    else
        result = -ECONNABORTED;
    net_unlock();
    return result;
}

static int bind_socket(tcp_socket_t *s, const void *p, uint64_t n) {
    sockaddr_in_t a;
    int error = address_input(&a, p, n);
    if (error) return error;
    NetInterface *ni = netif_get_default();
    if (a.sin_addr && (!ni || a.sin_addr != htonl(ni->ip_addr))) return -EADDRNOTAVAIL;
    net_lock();
    if (s->local_port || s->state != TCP_STATE_CLOSED) error = -EINVAL;
    else if (a.sin_port) error = tcp_bind(s, ntohs(a.sin_port)) ? -EADDRINUSE : 0;
    else {
        error = tcp_bind_ephemeral(s) ? -EADDRINUSE : 0;
    }
    if (!error) s->bound_address = a.sin_addr;
    net_unlock(); return error;
}
static int accept_socket(open_file_description_t *d, void *a, uint32_t *len, int flags) {
    if (flags & ~(ALOS_SOCK_NONBLOCK | ALOS_SOCK_CLOEXEC)) return -EINVAL;
    uint32_t capacity = 0;
    if (a) { int error = address_validate(a,len,&capacity); if (error) return error; }
    tcp_socket_t *s = d->socket;
    for (;;) {
        net_lock();
        if (s->state != TCP_STATE_LISTEN) { net_unlock(); return -EINVAL; }
        tcp_socket_t *client = tcp_native_ready_client(s->local_port);
        if (client) {
            client->flags |= TCP_SOCK_ACCEPTED;
            net_unlock();
            open_file_description_t *cd = file_description_create(FILE_TYPE_SOCKET,
                O_RDWR | (flags & ALOS_SOCK_NONBLOCK ? O_NONBLOCK : 0), client);
            if (!cd) {
                net_lock(); client->flags &= ~TCP_SOCK_ACCEPTED; net_unlock();
                return -ENOMEM;
            }
            int fd = file_table_install_flags(table(),cd,
                flags & ALOS_SOCK_CLOEXEC ? FD_CLOEXEC : 0);
            if (fd < 0) { file_description_release(cd); return -EMFILE; }
            int error = a ? address_output(client,true,a,len,capacity) : 0;
            if (error) { file_table_close(table(),fd); return error; }
            native_poll_notify(); return fd;
        }
        net_unlock();
        if (d->flags & O_NONBLOCK) return -EAGAIN;
        wait_queue_wait(&s->accept_waitqueue,accept_ready,s);
        if (terminating()) return -EINTR;
    }
}
/* ===== AF_INET/SOCK_DGRAM ===== */
static bool udp_wait_ready(void *ctx) {
    return udp_socket_readable(ctx) || terminating();
}
static bool udp_needs_arp(uint32_t ip) {
    return ip && ip != 0xFFFFFFFFu && (ip & 0xF0) != 0xE0 && !udp_socket_is_local(ip);
}
static int64_t udp_receive(open_file_description_t *d, const alos_iovec_t *iov,
                           size_t count, int flags, uint32_t *ip, uint16_t *port,
                           bool *truncated) {
    if (flags & ~(ALOS_MSG_PEEK | ALOS_MSG_DONTWAIT | ALOS_MSG_TRUNC |
                  ALOS_MSG_CMSG_CLOEXEC)) return -EOPNOTSUPP;
    uint64_t total = 0;
    for (size_t i = 0; i < count; ++i) {
        if (iov[i].iov_len > INT64_MAX - total) return -EINVAL;
        if (iov[i].iov_len && !user_range_valid(iov[i].iov_base, iov[i].iov_len, true))
            return -EFAULT;
        total += iov[i].iov_len;
    }
    udp_socket_t *s = d->udp_socket;
    uint8_t *storage = kmalloc(UDP_SOCKET_MAX_PAYLOAD);
    if (!storage) return -ENOMEM;
    native_network_resources_t held = { .description = d, .allocation1 = storage };
    native_network_resources_register(&held);
    size_t capacity = total < UDP_SOCKET_MAX_PAYLOAD ? (size_t)total : UDP_SOCKET_MAX_PAYLOAD;
    int64_t result;
    for (;;) {
        size_t full = 0;
        int n = udp_socket_receive(s, storage, capacity, flags & ALOS_MSG_PEEK,
                                   ip, port, &full);
        if (n >= 0) {
            size_t position = 0;
            result = 0;
            for (size_t i = 0; i < count && position < (size_t)n; ++i) {
                size_t part = iov[i].iov_len < (size_t)n - position ?
                              iov[i].iov_len : (size_t)n - position;
                if (copy_to_user(iov[i].iov_base, storage + position, part)) {
                    result = -EFAULT; break;
                }
                position += part;
            }
            if (!result) result = (flags & ALOS_MSG_TRUNC) ? (int64_t)full : n;
            if (truncated) *truncated = full > (size_t)n;
            break;
        }
        if ((d->flags & O_NONBLOCK) || (flags & ALOS_MSG_DONTWAIT)) { result = -EAGAIN; break; }
        wait_queue_wait(&s->recv_waitqueue, udp_wait_ready, s);
        if (terminating()) { result = -EINTR; break; }
    }
    native_network_resources_unregister(&held);
    kfree(storage);
    native_poll_notify();
    return result;
}
static int64_t udp_send(open_file_description_t *d, const alos_iovec_t *iov,
                        size_t count, int flags, const sockaddr_in_t *target) {
    if (flags & ~(ALOS_MSG_DONTWAIT | ALOS_MSG_NOSIGNAL)) return -EOPNOTSUPP;
    udp_socket_t *s = d->udp_socket;
    uint32_t ip;
    uint16_t port;
    if (target) { ip = target->sin_addr; port = ntohs(target->sin_port); }
    else if (s->connected) { ip = s->remote_address; port = s->remote_port; }
    else return -EDESTADDRREQ;
    uint64_t total = 0;
    for (size_t i = 0; i < count; ++i) {
        if (iov[i].iov_len > UDP_SOCKET_MAX_PAYLOAD - total) return -EMSGSIZE;
        total += iov[i].iov_len;
    }
    uint8_t *storage = kmalloc(total ? total : 1);
    if (!storage) return -ENOMEM;
    size_t position = 0;
    for (size_t i = 0; i < count; ++i) {
        if (iov[i].iov_len &&
            copy_from_user(storage + position, iov[i].iov_base, iov[i].iov_len)) {
            kfree(storage); return -EFAULT;
        }
        position += iov[i].iov_len;
    }
    native_network_resources_t held = { .description = d, .allocation1 = storage };
    native_network_resources_register(&held);
    if (udp_needs_arp(ip)) {
        uint8_t remote[4];
        for (int i = 0; i < 4; ++i) remote[i] = ((const uint8_t *)&ip)[i];
        resolve_next_hop(remote);
    }
    int64_t result = terminating() ? -EINTR :
        udp_socket_send(s, ip, port, storage, (size_t)total);
    native_network_resources_unregister(&held);
    kfree(storage);
    return result;
}
int64_t native_udp_read(open_file_description_t *d, void *buffer, uint64_t count, int flags) {
    alos_iovec_t v = { buffer, count };
    return udp_receive(d, &v, 1, flags, NULL, NULL, NULL);
}
int64_t native_udp_write(open_file_description_t *d, const void *buffer,
                         uint64_t count, int flags) {
    alos_iovec_t v = { (void *)buffer, count };
    return udp_send(d, &v, 1, flags, NULL);
}
int64_t native_udp_vector(open_file_description_t *d, const alos_iovec_t *iov,
                          int count, int write) {
    return write ? udp_send(d, iov, (size_t)count, 0, NULL)
                 : udp_receive(d, iov, (size_t)count, 0, NULL, NULL, NULL);
}
short native_udp_poll(open_file_description_t *d, short events) {
    short r = events & ALOS_POLLOUT;
    if (udp_socket_readable(d->udp_socket)) r |= events & ALOS_POLLIN;
    return r;
}
static int64_t udp_message(open_file_description_t *d, void *message, int flags,
                           bool receiving, bool single) {
    struct alos_socket_message m;
    if (copy_from_user(&m, message, sizeof(m))) return -EFAULT;
    if (receiving && !user_range_valid(message, sizeof(m), true)) return -EFAULT;
    if (m.vector_count > ALOS_IOV_MAX || (single && m.vector_count != 1)) return -EMSGSIZE;
    alos_iovec_t *iov = kmalloc(m.vector_count ? m.vector_count * sizeof(*iov) : 1);
    if (!iov) return -ENOMEM;
    int64_t result = 0;
    if (m.vector_count &&
        copy_from_user(iov, m.vectors, m.vector_count * sizeof(*iov))) result = -EFAULT;
    native_network_resources_t held = { .description = d, .allocation1 = iov };
    native_network_resources_register(&held);
    if (result) goto done;
    if (!receiving) {
        sockaddr_in_t target;
        bool named = m.name && m.name_length;
        if (m.control_length) result = -EOPNOTSUPP;
        else if (named) result = address_input(&target, m.name, m.name_length);
        if (!result) result = udp_send(d, iov, m.vector_count, flags, named ? &target : NULL);
        goto done;
    }
    uint32_t ip = 0, capacity = m.name_length;
    uint16_t port = 0;
    bool truncated = false;
    result = udp_receive(d, iov, m.vector_count, flags, &ip, &port, &truncated);
    if (result < 0) goto done;
    struct alos_socket_message *u = message;
    size_t no_control = 0;
    int out_flags = truncated ? ALOS_MSG_TRUNC : 0;
    if ((m.name && address_write(m.name, &u->name_length, capacity, ip, port)) ||
        copy_to_user(&u->control_length, &no_control, sizeof(no_control)) ||
        copy_to_user(&u->flags, &out_flags, sizeof(out_flags))) result = -EFAULT;
done:
    native_network_resources_unregister(&held);
    kfree(iov);
    return result;
}
static int udp_connect(udp_socket_t *s, const void *p, uint64_t n) {
    uint16_t family;
    if (n < sizeof(family)) return -EINVAL;
    if (copy_from_user(&family, p, sizeof(family))) return -EFAULT;
    if (family == 0) { udp_socket_disconnect(s); return 0; } /* AF_UNSPEC */
    sockaddr_in_t a;
    int error = address_input(&a, p, n);
    return error ? error : udp_socket_connect(s, a.sin_addr, ntohs(a.sin_port));
}
static int64_t udp_call(open_file_description_t *d, uint64_t op, uint64_t b,
                        uint64_t c, uint64_t e_d, uint64_t e) {
    udp_socket_t *s = d->udp_socket;
    sockaddr_in_t a;
    uint32_t capacity;
    int64_t result;
    switch (op) {
    case ALOS_SOCKET_BIND:
        result = address_input(&a, (void *)b, c);
        if (!result) result = udp_socket_bind(s, a.sin_addr, ntohs(a.sin_port));
        return result;
    case ALOS_SOCKET_CONNECT: return udp_connect(s, (void *)b, c);
    case ALOS_SOCKET_LISTEN:
    case ALOS_SOCKET_ACCEPT: return -EOPNOTSUPP;
    case ALOS_SOCKET_SEND: return native_udp_write(d, (void *)b, c, (int)e_d);
    case ALOS_SOCKET_RECV: return native_udp_read(d, (void *)b, c, (int)e_d);
    case ALOS_SOCKET_SENDMSG: return udp_message(d, (void *)b, (int)c, false, false);
    case ALOS_SOCKET_RECVMSG: return udp_message(d, (void *)b, (int)c, true, false);
    case ALOS_SOCKET_SENDTO: return udp_message(d, (void *)b, (int)c, false, true);
    case ALOS_SOCKET_RECVFROM: return udp_message(d, (void *)b, (int)c, true, true);
    case ALOS_SOCKET_GETNAME:
    case ALOS_SOCKET_GETPEER:
        if (op == ALOS_SOCKET_GETPEER && !s->connected) return -ENOTCONN;
        result = address_validate((void *)b, (uint32_t *)c, &capacity);
        if (result) return result;
        if (op == ALOS_SOCKET_GETPEER)
            return address_write((void *)b, (uint32_t *)c, capacity,
                                 s->remote_address, s->remote_port);
        return address_write((void *)b, (uint32_t *)c, capacity,
                             udp_socket_local_address(s), s->local_port);
    case ALOS_SOCKET_GETOPT: {
        if ((int)b != ALOS_SOL_SOCKET) return -ENOPROTOOPT;
        if (copy_from_user(&capacity, (void *)e, sizeof(capacity))) return -EFAULT;
        if (capacity < sizeof(int)) return -EINVAL;
        int value;
        if ((int)c == ALOS_SO_TYPE) value = SOCK_DGRAM;
        else if ((int)c == ALOS_SO_ERROR || (int)c == ALOS_SO_ACCEPTCONN) value = 0;
        else if ((int)c == ALOS_SO_RCVBUF)
            value = UDP_SOCKET_QUEUE_LENGTH * UDP_SOCKET_MAX_PAYLOAD;
        else if ((int)c == ALOS_SO_SNDBUF) value = UDP_SOCKET_MAX_PAYLOAD;
        else return -ENOPROTOOPT;
        capacity = sizeof(value);
        return copy_to_user((void *)e_d, &value, sizeof(value)) ||
               copy_to_user((void *)e, &capacity, sizeof(capacity)) ? -EFAULT : 0;
    }
    /* Ni SO_BROADCAST, ni multicast, ni options de tampon modifiables. */
    case ALOS_SOCKET_SETOPT: return -ENOPROTOOPT;
    case ALOS_SOCKET_SHUTDOWN:
        if ((int)b < 0 || (int)b > 2) return -EINVAL;
        return s->connected ? -EOPNOTSUPP : -ENOTCONN;
    default: return -EINVAL;
    }
}
/* sendto/recvfrom nommes sur TCP/AF_UNIX : comportement historique de la libc
 * (sendto avec adresse refuse, recvfrom renvoie l'adresse du pair). */
static int64_t stream_named_transfer(open_file_description_t *d, uint64_t op,
                                     void *message, int flags) {
    if (op == ALOS_SOCKET_SENDTO) return -EOPNOTSUPP;
    struct alos_socket_message m;
    alos_iovec_t v;
    if (copy_from_user(&m, message, sizeof(m))) return -EFAULT;
    if (m.vector_count != 1) return -EMSGSIZE;
    if (copy_from_user(&v, m.vectors, sizeof(v))) return -EFAULT;
    uint32_t *length = &((struct alos_socket_message *)message)->name_length;
    int64_t result;
    if (d->type == FILE_TYPE_UNIX_SOCKET) {
        result = unix_socket_call(d, ALOS_SOCKET_GETPEER, (uint64_t)m.name,
                                  (uint64_t)length, 0, 0);
        return result < 0 ? result :
            unix_socket_call(d, ALOS_SOCKET_RECV, (uint64_t)v.iov_base, v.iov_len,
                             (uint64_t)flags, 0);
    }
    if (!d->socket->remote_port) return -ENOTCONN;
    uint32_t capacity;
    result = address_validate(m.name, length, &capacity);
    if (!result) result = address_output(d->socket, true, m.name, length, capacity);
    return result ? result : native_socket_read(d, v.iov_base, v.iov_len, flags);
}
int64_t native_socket_call(uint64_t op, uint64_t a, uint64_t b,
                           uint64_t c, uint64_t d, uint64_t e) {
    if (op == ALOS_SOCKET_CREATE) return create_socket((int)a,(int)b,(int)c);
    if (op == ALOS_SOCKET_PAIR) return unix_socket_pair((int)a,(int)b,(int)c,(void *)d);
    file_descriptor_t *fds = table();
    if (!fds) return -ESRCH;
    open_file_description_t *description = file_table_acquire(fds,(int)a);
    if (!description) return -EBADF;
    if (description->type == FILE_TYPE_UDP_SOCKET ||
        ((op == ALOS_SOCKET_SENDTO || op == ALOS_SOCKET_RECVFROM) &&
         (description->type == FILE_TYPE_SOCKET ||
          description->type == FILE_TYPE_UNIX_SOCKET))) {
        native_network_resources_t held = {.description = description};
        native_network_resources_register(&held);
        int64_t result = description->type == FILE_TYPE_UDP_SOCKET ?
            udp_call(description, op, b, c, d, e) :
            stream_named_transfer(description, op, (void *)b, (int)c);
        native_network_resources_unregister(&held);
        file_description_release(description);
        return result;
    }
    if (description->type == FILE_TYPE_UNIX_SOCKET) {
        native_network_resources_t held = {.description = description};
        native_network_resources_register(&held);
        int64_t result = unix_socket_call(description,op,b,c,d,e);
        native_network_resources_unregister(&held);
        file_description_release(description);
        return result;
    }
    if (description->type != FILE_TYPE_SOCKET) {
        file_description_release(description); return -ENOTSOCK;
    }
    native_network_resources_t held = {.description = description};
    native_network_resources_register(&held);
    tcp_socket_t *s = description->socket;
    int64_t result = -EOPNOTSUPP;
    uint32_t capacity;
    switch (op) {
    case ALOS_SOCKET_BIND: result = bind_socket(s,(void *)b,c); break;
    case ALOS_SOCKET_LISTEN:
        if ((int)b < 0) result = -EINVAL;
        else if (s->state != TCP_STATE_CLOSED && s->state != TCP_STATE_LISTEN)
            result = -EINVAL;
        else {
            if (!s->local_port) {
                net_lock();
                result = tcp_bind_ephemeral(s) ? -EADDRINUSE : 0;
                net_unlock();
            } else result = 0;
            if (!result) {
                net_lock();
                s->native_backlog = b > 128 ? 128 : b ? (unsigned)b : 1;
                s->state = TCP_STATE_LISTEN;
                net_unlock();
                native_poll_notify();
            }
        }
        break;
    case ALOS_SOCKET_ACCEPT:
        result = accept_socket(description,(void *)b,(uint32_t *)c,(int)d); break;
    case ALOS_SOCKET_SEND:
        result = native_socket_write(description,(void *)b,c,(int)d); break;
    case ALOS_SOCKET_RECV:
        result = native_socket_read(description,(void *)b,c,(int)d); break;
    case ALOS_SOCKET_GETNAME:
    case ALOS_SOCKET_GETPEER:
        if (op == ALOS_SOCKET_GETPEER && !s->remote_port) result = -ENOTCONN;
        else {
            result = address_validate((void *)b,(uint32_t *)c,&capacity);
            if (!result) result = address_output(s,op == ALOS_SOCKET_GETPEER,
                                                 (void *)b,(uint32_t *)c,capacity);
        }
        break;
    case ALOS_SOCKET_GETOPT:
        if ((int)b != ALOS_SOL_SOCKET) result = -ENOPROTOOPT;
        else if (copy_from_user(&capacity,(void *)e,sizeof(capacity))) result = -EFAULT;
        else if (capacity < sizeof(int)) result = -EINVAL;
        else if (!user_range_valid((void *)d,sizeof(int),true) ||
                 !user_range_valid((void *)e,sizeof(uint32_t),true)) result = -EFAULT;
        else {
            int value;
            if ((int)c == ALOS_SO_TYPE) value = SOCK_STREAM;
            else if ((int)c == ALOS_SO_ERROR) value = s->socket_error;
            else if ((int)c == ALOS_SO_ACCEPTCONN) value = s->state == TCP_STATE_LISTEN;
            else if ((int)c == ALOS_SO_RCVBUF) value = tcp_recv_capacity(s);
            else { result = -ENOPROTOOPT; break; }
            capacity = sizeof(value);
            result = copy_to_user((void *)d,&value,sizeof(value)) ||
                     copy_to_user((void *)e,&capacity,sizeof(capacity)) ? -EFAULT : 0;
            if (!result && (int)c == ALOS_SO_ERROR) s->socket_error = 0;
        }
        break;
    case ALOS_SOCKET_SETOPT: result = -ENOPROTOOPT; break;
    case ALOS_SOCKET_CONNECT:
        result = connect_socket(description, (void *)b, c);
        break;
    case ALOS_SOCKET_SHUTDOWN:
        if ((int)b < 0 || (int)b > 2) result = -EINVAL;
        else if (s->state != TCP_STATE_ESTABLISHED && s->state != TCP_STATE_CLOSE_WAIT)
            result = -ENOTCONN;
        else if ((int)b != 0) result = -EOPNOTSUPP; /* FIN fiable reste a implementer. */
        else {
            net_lock(); s->read_shutdown = true; s->recv_count = 0; net_unlock();
            wait_queue_wake_all(&s->recv_waitqueue); native_poll_notify(); result = 0;
        }
        break;
    default: result = -EINVAL; break;
    }
    native_network_resources_unregister(&held);
    file_description_release(description); return result;
}
