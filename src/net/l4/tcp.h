/* src/net/l4/tcp.h - TCP Protocol Handler */
#ifndef NET_TCP_H
#define NET_TCP_H

#include <stdint.h>
#include <stdbool.h>
#include "../l3/ipv4.h"
#include "../../kernel/sync.h"

/* TCP Header Size (without options) */
#define TCP_HEADER_SIZE     20

/* Initial and maximum number of TCP sockets */
#define TCP_INITIAL_SOCKETS 8
#define TCP_MAX_SOCKETS     256

/* Receive buffer size per socket */
#define TCP_RECV_BUFFER_SIZE    4096
/* Tampon des sockets natifs : 256 Kio, annoncés avec l'option window scale
 * (RFC 7323), comme tcp_rmem sous Linux. Sans elle, la fenêtre plafonne à
 * 64 Kio et le débit à fenêtre / aller-retour. */
#define TCP_ACTIVE_RECV_SIZE    262144
#define TCP_RCV_WSCALE          3

/* Default TCP window size */
#define TCP_WINDOW_SIZE         4096

/* Well-known ports */
#define TCP_PORT_HTTP       80
#define TCP_PORT_HTTPS      443
#define TCP_PORT_SSH        22
#define TCP_PORT_TELNET     23
#define TCP_PORT_FTP        21

/* ===========================================
 * TCP Flags (6 bits)
 * =========================================== */
#define TCP_FLAG_FIN    0x01    /* Finish - no more data from sender */
#define TCP_FLAG_SYN    0x02    /* Synchronize sequence numbers */
#define TCP_FLAG_RST    0x04    /* Reset the connection */
#define TCP_FLAG_PSH    0x08    /* Push - deliver data immediately */
#define TCP_FLAG_ACK    0x10    /* Acknowledgment field is significant */
#define TCP_FLAG_URG    0x20    /* Urgent pointer field is significant */

/* ===========================================
 * TCP States (RFC 793 State Machine)
 * =========================================== */
typedef enum {
    TCP_STATE_CLOSED = 0,       /* No connection */
    TCP_STATE_LISTEN,           /* Waiting for connection (server) */
    TCP_STATE_SYN_SENT,         /* SYN sent, waiting for SYN-ACK (client) */
    TCP_STATE_SYN_RCVD,         /* SYN received, SYN-ACK sent (server) */
    TCP_STATE_ESTABLISHED,      /* Connection open, data transfer */
    TCP_STATE_FIN_WAIT_1,       /* FIN sent, waiting for ACK */
    TCP_STATE_FIN_WAIT_2,       /* FIN acknowledged, waiting for FIN */
    TCP_STATE_CLOSE_WAIT,       /* FIN received, waiting for app to close */
    TCP_STATE_CLOSING,          /* Both sides sent FIN simultaneously */
    TCP_STATE_LAST_ACK,         /* Waiting for ACK of FIN */
    TCP_STATE_TIME_WAIT         /* Waiting for packets to expire */
} tcp_state_t;

/**
 * TCP Header (20 bytes minimum, sans options)
 * 
 * Structure du header TCP:
 * +--------+--------+--------+--------+
 * |     Source Port |   Dest Port     |
 * +--------+--------+--------+--------+
 * |           Sequence Number         |
 * +--------+--------+--------+--------+
 * |        Acknowledgment Number      |
 * +--------+--------+--------+--------+
 * |Offset|Res|Flags |   Window Size   |
 * +--------+--------+--------+--------+
 * |    Checksum     |  Urgent Pointer |
 * +--------+--------+--------+--------+
 * 
 * Note: Tous les champs sont en big-endian (network byte order)
 */
typedef struct __attribute__((packed)) {
    uint16_t src_port;          /* Source port */
    uint16_t dest_port;         /* Destination port */
    uint32_t seq_num;           /* Sequence number */
    uint32_t ack_num;           /* Acknowledgment number */
    uint16_t data_offset_flags; /* Data offset (4 bits) + Reserved (6 bits) + Flags (6 bits) */
    uint16_t window_size;       /* Window size */
    uint16_t checksum;          /* Checksum */
    uint16_t urgent_ptr;        /* Urgent pointer */
} tcp_header_t;

/**
 * TCP Pseudo Header (pour le calcul du checksum)
 * 
 * Le checksum TCP est calculé sur:
 * - Pseudo header (12 bytes)
 * - Header TCP (20+ bytes)
 * - Data TCP
 */
typedef struct __attribute__((packed)) {
    uint8_t  src_ip[4];         /* Source IP address */
    uint8_t  dest_ip[4];        /* Destination IP address */
    uint8_t  zero;              /* Reserved (must be 0) */
    uint8_t  protocol;          /* Protocol (always 6 for TCP) */
    uint16_t tcp_length;        /* TCP header + data length */
} tcp_pseudo_header_t;

/**
 * TCP Socket structure
 * Représente une connexion TCP (ou un socket en écoute)
 */
typedef struct tcp_socket {
    /* État du socket */
    tcp_state_t state;          /* Current state (CLOSED, LISTEN, etc.) */
    bool        in_use;         /* Is this socket slot in use? */
    bool        native_posix;   /* Profil socket POSIX, sans relisten implicite */
    bool        read_shutdown;
    bool        write_shutdown;
    int         socket_error;
    uint32_t    bound_address;
    unsigned    native_backlog;
    
    /* Addresses */
    uint16_t    local_port;     /* Local port */
    uint16_t    remote_port;    /* Remote port (0 for LISTEN) */
    uint8_t     remote_ip[4];   /* Remote IP (0.0.0.0 for LISTEN) */
    
    /* Sequence numbers */
    uint32_t    seq;            /* Our sequence number (next byte to send) */
    uint32_t    ack;            /* Their sequence number (next byte expected) */
    
    /* Window */
    uint32_t    window;         /* Our receive window size */
    uint8_t     rcv_wscale;     /* décalage window scale accepté par le pair */
    
    /* Flags internes */
    uint8_t     flags;          /* Internal flags (awaiting ACK, etc.) */
    
    /* Receive buffer (circular) */
    uint8_t     recv_buffer[TCP_RECV_BUFFER_SIZE];
    uint8_t*    active_recv_buffer; /* données suivies du bitmap des octets hors ordre */
    uint32_t    recv_head;      /* Where to write next */
    uint32_t    recv_tail;      /* Where to read next */
    uint32_t    recv_count;     /* octets contigus lisibles */
    uint32_t    recv_pending;   /* octets hors ordre en attente */
    bool        recv_fin_pending;
    uint32_t    recv_fin_seq;
    uint64_t    recv_generation; /* passages à lisible pour epoll edge-triggered */
    uint64_t    recv_gap_started; /* début de l'attente d'octets manquants */
    
    /* Synchronization (all IRQ-safe wait queues) */
    wait_queue_t state_waitqueue;  /* Signaled when state changes */
    wait_queue_t recv_waitqueue;   /* IRQ-safe wait queue for recv */
    wait_queue_t accept_waitqueue; /* IRQ-safe wait queue for accept (LISTEN sockets) */
} tcp_socket_t;

static inline uint32_t tcp_recv_capacity(const tcp_socket_t* sock)
{
    return sock->active_recv_buffer ? TCP_ACTIVE_RECV_SIZE : TCP_RECV_BUFFER_SIZE;
}

static inline uint8_t* tcp_recv_storage(tcp_socket_t* sock)
{
    return sock->active_recv_buffer ? sock->active_recv_buffer : sock->recv_buffer;
}

/* Internal socket flags */
#define TCP_SOCK_AWAITING_ACK   0x01    /* We're waiting for an ACK */
#define TCP_SOCK_ACCEPTED       0x02    /* Socket has been accepted by sys_accept */

/* ===========================================
 * Fonctions publiques
 * =========================================== */

/**
 * Initialise la stack TCP.
 * Doit être appelé au démarrage.
 */
void tcp_init(void);

/**
 * Crée un socket en mode LISTEN sur le port spécifié.
 * 
 * @param port Port local sur lequel écouter
 * @return Pointeur vers le socket, ou NULL si erreur
 */
tcp_socket_t* tcp_listen(uint16_t port);

/**
 * Ferme un socket TCP (non-bloquant).
 * Envoie FIN et libère le socket immédiatement.
 * 
 * @param sock Socket à fermer
 */
void tcp_close(tcp_socket_t* sock);

/**
 * Ferme un socket et le remet en mode LISTEN (non-bloquant).
 * Utilisé pour les serveurs mono-socket.
 * 
 * @param sock        Socket à fermer/réutiliser
 * @param listen_port Port sur lequel remettre en écoute
 */
void tcp_close_and_relisten(tcp_socket_t* sock, uint16_t listen_port);

/**
 * Traite un paquet TCP reçu.
 * Appelé par ipv4_handle_packet quand protocol == 6.
 * 
 * @param ip_hdr Header IPv4 du paquet
 * @param data   Pointeur vers le début du paquet TCP
 * @param len    Longueur totale du paquet TCP
 */
void tcp_handle_packet(ipv4_header_t* ip_hdr, uint8_t* data, int len);

/**
 * Envoie un paquet TCP.
 * 
 * @param sock    Socket à utiliser
 * @param flags   Flags TCP (SYN, ACK, FIN, etc.)
 * @param payload Données à envoyer (peut être NULL)
 * @param len     Longueur des données
 */
bool tcp_send_packet(tcp_socket_t* sock, uint8_t flags, uint8_t* payload, int len);

/**
 * Retourne le nom d'un état TCP (pour debug).
 * 
 * @param state État TCP
 * @return Chaîne décrivant l'état
 */
const char* tcp_state_name(tcp_state_t state);

/**
 * Crée un nouveau socket TCP (non connecté).
 * 
 * @return Pointeur vers le socket, ou NULL si erreur
 */
tcp_socket_t* tcp_socket_create(void);

/**
 * Lie un socket à un port local.
 * 
 * @param sock Socket à lier
 * @param port Port local (host byte order)
 * @return 0 si succès, -1 si erreur
 */
int tcp_bind(tcp_socket_t* sock, uint16_t port);

/**
 * Lie un socket à un port éphémère libre (49152-65535).
 * @return 0 si succès, -EINVAL ou -EADDRINUSE sinon
 */
int tcp_bind_ephemeral(tcp_socket_t* sock);

/**
 * Demarre une connexion TCP sortante sur un socket CLOSED.
 *
 * Le SYN est emis immediatement. Le passage a ESTABLISHED est effectue
 * par tcp_handle_packet() a reception du SYN-ACK.
 */
int tcp_connect_start(tcp_socket_t* sock, const uint8_t remote_ip[4],
                      uint16_t remote_port);

/**
 * Lit des données depuis le buffer de réception d'un socket.
 * Non-bloquant: retourne immédiatement ce qui est disponible.
 * 
 * @param sock  Socket TCP
 * @param buf   Buffer destination
 * @param len   Taille maximale à lire
 * @return Nombre de bytes lus, 0 si buffer vide, -1 si erreur
 */
int tcp_recv(tcp_socket_t* sock, uint8_t* buf, int len);

/**
 * Envoie des données via un socket TCP.
 * 
 * @param sock  Socket TCP (doit être ESTABLISHED)
 * @param buf   Buffer source
 * @param len   Nombre de bytes à envoyer
 * @return Nombre de bytes envoyés, -1 si erreur
 */
int tcp_send(tcp_socket_t* sock, const uint8_t* buf, int len);
int tcp_send_checked(tcp_socket_t* sock, const uint8_t* buf, int len);

/**
 * Vérifie si des données sont disponibles en lecture.
 * 
 * @param sock Socket TCP
 * @return Nombre de bytes disponibles
 */
int tcp_available(tcp_socket_t* sock);

/**
 * Accepte une connexion entrante sur un socket LISTEN.
 * 
 * Si une connexion est en attente sur le socket serveur, crée un nouveau
 * socket pour cette connexion et remet le socket serveur en LISTEN.
 * 
 * @param listen_sock Socket en mode LISTEN
 * @return Nouveau socket pour la connexion, ou NULL si pas de connexion en attente
 */
tcp_socket_t* tcp_accept(tcp_socket_t* listen_sock);

/**
 * Trouve un socket client prêt (ESTABLISHED ou SYN_RCVD) pour un port donné.
 * Utilisé par sys_accept pour trouver les connexions créées par tcp_handle_packet.
 * 
 * @param local_port Port local du serveur
 * @return Socket client prêt, ou NULL si aucun
 */
tcp_socket_t* tcp_find_ready_client(uint16_t local_port);
tcp_socket_t* tcp_native_ready_client(uint16_t local_port);

/**
 * Retourne le nombre actuel de sockets alloués.
 */
int tcp_get_socket_count(void);

/**
 * Retourne le nombre de sockets en cours d'utilisation.
 */
int tcp_get_active_socket_count(void);

#endif /* NET_TCP_H */
