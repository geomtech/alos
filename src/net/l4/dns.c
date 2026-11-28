/* src/net/l4/dns.c - DNS Resolver Client Implementation */
#include "dns.h"
#include "udp.h"
#include "../core/netdev.h"
#include "../utils.h"
#include "../../kernel/klog.h"
#include "../../kernel/thread.h"
#include "../../kernel/timer.h"
#include "../../include/errno.h"

/* ========================================
 * Variables globales
 * ======================================== */

static uint8_t g_dns_server_bytes[4] = {0};
static bool g_dns_initialized = false;
static uint16_t g_dns_transaction_id = 0x1234;

#define DNS_MAX_TRANSACTIONS 16
#define DNS_RETRY_INITIAL_MS 250

/* Sur le BSP, IRQ masquées pendant l'accès à la table et au cache. Chaque
 * appelant garde une référence pendant que sa pile noyau attend. */
typedef struct {
    dns_pending_query_t query;
    wait_queue_t waiters;
    unsigned users;
    uint64_t sent_at;
    uint64_t retry_at;
    uint8_t rcode;
    bool retried;
} dns_transaction_t;

static dns_transaction_t g_legacy;
static dns_transaction_t g_transactions[DNS_MAX_TRANSACTIONS];
static uint32_t g_dns_rtt_ms;

/* Cache DNS */
static dns_cache_entry_t g_dns_cache[DNS_CACHE_SIZE];
static uint32_t g_cache_hits = 0;
static uint32_t g_cache_misses = 0;

/* ========================================
 * Fonctions utilitaires internes
 * ======================================== */

static void ip_to_bytes(uint32_t ip, uint8_t* out)
{
    out[0] = (ip >> 24) & 0xFF;
    out[1] = (ip >> 16) & 0xFF;
    out[2] = (ip >> 8) & 0xFF;
    out[3] = ip & 0xFF;
}

/* Note: print_ip_addr removed - using KLOG instead */

static void str_copy(char* dest, const char* src, int max_len)
{
    int i = 0;
    while (src[i] && i < max_len - 1) {
        dest[i] = src[i];
        i++;
    }
    dest[i] = '\0';
}

static int str_len(const char* s)
{
    int len = 0;
    while (s[len]) len++;
    return len;
}

static bool str_equal(const char* a, const char* b)
{
    while (*a && *b) {
        unsigned char x = (unsigned char)*a++;
        unsigned char y = (unsigned char)*b++;
        if (x >= 'A' && x <= 'Z') x += 'a' - 'A';
        if (y >= 'A' && y <= 'Z') y += 'a' - 'A';
        if (x != y) return false;
    }
    return *a == *b;
}

static bool ip_equal(const uint8_t* a, const uint8_t* b)
{
    return a[0] == b[0] && a[1] == b[1] && a[2] == b[2] && a[3] == b[3];
}

static int dns_validate_hostname(const char* hostname)
{
    if (!hostname || !hostname[0]) return -EINVAL;
    int label = 0;
    int total = 0;
    for (; hostname[total]; ++total) {
        if (total >= DNS_MAX_NAME_LEN - 2) return -ENAMETOOLONG;
        if (hostname[total] == '.') {
            if (!label || label > 63) return -EINVAL;
            label = 0;
        } else {
            ++label;
            if (label > 63) return -EINVAL;
        }
    }
    return label ? 0 : -EINVAL;
}

static bool dns_query_finished(void* context)
{
    const dns_transaction_t* tx = context;
    thread_t* thread = thread_current();
    return tx->query.completed || (thread && thread->should_terminate);
}

static void dns_complete(dns_transaction_t* tx, uint8_t rcode)
{
    if (tx->users && !tx->retried && rcode == DNS_RCODE_OK) {
        uint64_t elapsed = timer_get_ticks() - tx->sent_at;
        uint32_t sample = elapsed > 1000 ? 1000 : (uint32_t)elapsed;
        if (!sample) sample = 1;
        g_dns_rtt_ms = g_dns_rtt_ms ? (7 * g_dns_rtt_ms + sample) / 8 : sample;
    }
    tx->rcode = rcode;
    tx->query.success = rcode == DNS_RCODE_OK;
    tx->query.completed = true;
    wait_queue_wake_all(&tx->waiters);
}

static dns_transaction_t* dns_find_transaction(uint16_t id)
{
    if (!id) return NULL;
    if (g_legacy.query.id == id && !g_legacy.query.completed)
        return &g_legacy;
    for (unsigned i = 0; i < DNS_MAX_TRANSACTIONS; i++) {
        dns_transaction_t* tx = &g_transactions[i];
        if (tx->users && tx->query.id == id && !tx->query.completed)
            return tx;
    }
    return NULL;
}

static uint16_t dns_next_id(void)
{
    do {
        if (++g_dns_transaction_id == 0) ++g_dns_transaction_id;
    } while (dns_find_transaction(g_dns_transaction_id));
    return g_dns_transaction_id;
}

/* ========================================
 * Cache DNS
 * ======================================== */

void dns_cache_flush(void)
{
    for (int i = 0; i < DNS_CACHE_SIZE; i++) {
        g_dns_cache[i].valid = false;
    }
    g_cache_hits = 0;
    g_cache_misses = 0;
    
    KLOG_INFO("DNS", "Cache flushed");
}

static bool dns_cache_live(dns_cache_entry_t* entry, uint64_t now)
{
    if (entry->valid && now >= entry->expires_at) entry->valid = false;
    return entry->valid;
}

static dns_cache_entry_t* dns_cache_find_slot(const char* hostname,
                                             const uint8_t* ip, uint8_t type,
                                             uint64_t now)
{
    dns_cache_entry_t* replacement = &g_dns_cache[0];
    for (int i = 0; i < DNS_CACHE_SIZE; i++) {
        dns_cache_entry_t* entry = &g_dns_cache[i];
        if (dns_cache_live(entry, now)) {
            if (entry->record_type == type &&
                (type == DNS_TYPE_A ? str_equal(entry->hostname, hostname)
                                    : ip_equal(entry->ip, ip)))
                return entry;
            if (replacement->valid && entry->expires_at < replacement->expires_at)
                replacement = entry;
        } else {
            replacement = entry;
        }
    }
    return replacement;
}

void dns_cache_add(const char* hostname, const uint8_t* ip, uint32_t ttl)
{
    uint64_t now = timer_get_ticks();
    dns_cache_entry_t* entry = dns_cache_find_slot(hostname, ip, DNS_TYPE_A, now);
    if (!ttl) {
        if (entry->valid && entry->record_type == DNS_TYPE_A &&
            str_equal(entry->hostname, hostname)) entry->valid = false;
        return;
    }
    
    str_copy(entry->hostname, hostname, sizeof(entry->hostname));
    entry->ip[0] = ip[0];
    entry->ip[1] = ip[1];
    entry->ip[2] = ip[2];
    entry->ip[3] = ip[3];
    entry->expires_at = now + (uint64_t)ttl * 1000;
    entry->record_type = DNS_TYPE_A;
    entry->valid = true;
}

void dns_cache_add_ptr(const uint8_t* ip, const char* hostname, uint32_t ttl)
{
    uint64_t now = timer_get_ticks();
    dns_cache_entry_t* entry = dns_cache_find_slot(hostname, ip, DNS_TYPE_PTR, now);
    if (!ttl) {
        if (entry->valid && entry->record_type == DNS_TYPE_PTR &&
            ip_equal(entry->ip, ip)) entry->valid = false;
        return;
    }
    
    /* Pour PTR, on stocke l'IP dans le champ ip et le nom dans hostname */
    entry->ip[0] = ip[0];
    entry->ip[1] = ip[1];
    entry->ip[2] = ip[2];
    entry->ip[3] = ip[3];
    str_copy(entry->hostname, hostname, sizeof(entry->hostname));
    entry->expires_at = now + (uint64_t)ttl * 1000;
    entry->record_type = DNS_TYPE_PTR;
    entry->valid = true;
}

bool dns_cache_lookup(const char* hostname, uint8_t* out_ip)
{
    uint64_t now = timer_get_ticks();
    for (int i = 0; i < DNS_CACHE_SIZE; i++) {
        dns_cache_entry_t* entry = &g_dns_cache[i];
        if (dns_cache_live(entry, now) && entry->record_type == DNS_TYPE_A) {
            if (str_equal(entry->hostname, hostname)) {
                out_ip[0] = entry->ip[0];
                out_ip[1] = entry->ip[1];
                out_ip[2] = entry->ip[2];
                out_ip[3] = entry->ip[3];
                g_cache_hits++;
                
                KLOG_DEBUG("DNS", "Cache hit");
                return true;
            }
        }
    }
    g_cache_misses++;
    return false;
}

bool dns_cache_reverse_lookup(const uint8_t* ip, char* out_name, int max_len)
{
    uint64_t now = timer_get_ticks();
    for (int i = 0; i < DNS_CACHE_SIZE; i++) {
        dns_cache_entry_t* entry = &g_dns_cache[i];
        if (dns_cache_live(entry, now) && entry->record_type == DNS_TYPE_PTR) {
            if (ip_equal(entry->ip, ip)) {
                str_copy(out_name, entry->hostname, max_len);
                g_cache_hits++;
                return true;
            }
        }
    }
    g_cache_misses++;
    return false;
}

void dns_cache_stats(void)
{
    uint64_t now = timer_get_ticks();
    int count = 0;
    for (int i = 0; i < DNS_CACHE_SIZE; i++) {
        if (dns_cache_live(&g_dns_cache[i], now)) count++;
    }
    
    KLOG_INFO_DEC("DNS", "Cache entries: ", count);
    KLOG_INFO_DEC("DNS", "Cache hits: ", g_cache_hits);
    KLOG_INFO_DEC("DNS", "Cache misses: ", g_cache_misses);
}

/* ========================================
 * Fonctions principales
 * ======================================== */

void dns_init(uint32_t dns_server)
{
    ip_to_bytes(dns_server, g_dns_server_bytes);
    g_dns_initialized = true;
    g_dns_rtt_ms = 0;
    g_legacy.query = (dns_pending_query_t){0};
    wait_queue_init(&g_legacy.waiters);
    
    /* Initialiser le cache */
    dns_cache_flush();
    
    KLOG_INFO("DNS", "Resolver initialized");
}

int dns_encode_name(uint8_t* buffer, const char* hostname)
{
    int pos = 0;
    int label_start = 0;
    int i = 0;
    
    while (1) {
        if (hostname[i] == '.' || hostname[i] == '\0') {
            int label_len = i - label_start;
            buffer[pos++] = (uint8_t)label_len;
            
            for (int j = label_start; j < i; j++) {
                buffer[pos++] = (uint8_t)hostname[j];
            }
            
            if (hostname[i] == '\0') {
                buffer[pos++] = 0;
                break;
            }
            label_start = i + 1;
        }
        i++;
    }
    return pos;
}

/**
 * Décode un nom DNS (avec support de compression)
 */
static int dns_decode_name(uint8_t* packet, int offset, int max_len, 
                           char* out_name, int out_max)
{
    int pos = 0;
    int end = 0;
    for (int labels = 0; offset < max_len && labels < 256; labels++) {
        int label_offset = offset;
        uint8_t len = packet[offset++];
        if (!len) {
            if (out_name) out_name[pos] = '\0';
            return end ? end : offset;
        }
        if ((len & 0xc0) == 0xc0) {
            if (offset >= max_len) return -1;
            int target = ((len & 0x3f) << 8) | packet[offset++];
            if (target >= label_offset) return -1;
            if (!end) end = offset;
            offset = target;
            continue;
        }
        if (len > 63 || len > max_len - offset) return -1;
        if (out_name) {
            if (pos + (pos != 0) + len >= out_max) return -1;
            if (pos) out_name[pos++] = '.';
            for (unsigned i = 0; i < len; i++) {
                char c = (char)packet[offset + i];
                if (!c || c == '.') return -1;
                out_name[pos++] = c;
            }
        }
        offset += len;
    }
    return -1;
}

static void dns_transmit_query(const char* hostname, uint16_t type, uint16_t id)
{
    uint8_t buffer[DNS_MAX_PACKET_SIZE];
    dns_header_t* header = (dns_header_t*)buffer;
    header->id = htons(id);
    header->flags = htons(DNS_FLAG_RD);
    header->qd_count = htons(1);
    header->an_count = 0;
    header->ns_count = 0;
    header->ar_count = 0;

    int offset = DNS_HEADER_SIZE;
    offset += dns_encode_name(buffer + offset, hostname);
    buffer[offset++] = type >> 8;
    buffer[offset++] = type & 0xff;
    buffer[offset++] = 0;
    buffer[offset++] = DNS_CLASS_IN;

    udp_send_packet(g_dns_server_bytes, DNS_CLIENT_PORT, DNS_PORT, buffer, offset);
}

void dns_send_query(const char* hostname)
{
    dns_pending_query_t* query = &g_legacy.query;
    if (!g_dns_initialized) {
        KLOG_ERROR("DNS", "Resolver not initialized!");
        return;
    }
    if (dns_validate_hostname(hostname)) {
        dns_complete(&g_legacy, DNS_RCODE_FORMAT);
        return;
    }
    
    /* Vérifier le cache d'abord */
    uint8_t cached_ip[4];
    if (dns_cache_lookup(hostname, cached_ip)) {
        for (int i = 0; i < 4; i++) query->resolved_ip[i] = cached_ip[i];
        query->id = 0;
        query->type = DNS_QUERY_A;
        query->has_cname = false;
        str_copy(query->hostname, hostname, sizeof(query->hostname));
        dns_complete(&g_legacy, DNS_RCODE_OK);
        return;
    }
    
    query->id = dns_next_id();
    str_copy(query->hostname, hostname, sizeof(query->hostname));
    query->type = DNS_QUERY_A;
    query->completed = false;
    query->success = false;
    query->has_cname = false;
    
    KLOG_INFO("DNS", "Resolving hostname");
    
    dns_transmit_query(hostname, DNS_TYPE_A, query->id);
}

void dns_send_reverse_query(const uint8_t* ip)
{
    dns_pending_query_t* query = &g_legacy.query;
    if (!g_dns_initialized) {
        KLOG_ERROR("DNS", "Resolver not initialized!");
        return;
    }
    
    /* Vérifier le cache d'abord */
    char cached_name[64];
    if (dns_cache_reverse_lookup(ip, cached_name, sizeof(cached_name))) {
        str_copy(query->resolved_name, cached_name, sizeof(query->resolved_name));
        query->id = 0;
        query->type = DNS_QUERY_PTR;
        query->has_cname = false;
        dns_complete(&g_legacy, DNS_RCODE_OK);
        return;
    }
    
    /* Construire le nom PTR: 4.3.2.1.in-addr.arpa */
    char ptr_name[64];
    int pos = 0;
    
    /* IP inversée */
    for (int i = 3; i >= 0; i--) {
        uint8_t octet = ip[i];
        if (octet >= 100) {
            ptr_name[pos++] = '0' + (octet / 100);
            octet %= 100;
            ptr_name[pos++] = '0' + (octet / 10);
            ptr_name[pos++] = '0' + (octet % 10);
        } else if (octet >= 10) {
            ptr_name[pos++] = '0' + (octet / 10);
            ptr_name[pos++] = '0' + (octet % 10);
        } else {
            ptr_name[pos++] = '0' + octet;
        }
        ptr_name[pos++] = '.';
    }
    
    /* Ajouter "in-addr.arpa" */
    const char* suffix = "in-addr.arpa";
    while (*suffix) {
        ptr_name[pos++] = *suffix++;
    }
    ptr_name[pos] = '\0';
    
    query->id = dns_next_id();
    str_copy(query->hostname, ptr_name, sizeof(query->hostname));
    for (int i = 0; i < 4; i++) query->resolved_ip[i] = ip[i];
    query->type = DNS_QUERY_PTR;
    query->completed = false;
    query->success = false;
    query->has_cname = false;
    
    KLOG_INFO("DNS", "Reverse lookup");
    
    dns_transmit_query(ptr_name, DNS_TYPE_PTR, query->id);
}

void dns_handle_packet(const uint8_t source_ip[4], uint8_t* data, int len)
{
    if (!g_dns_initialized || !source_ip || !data || len < DNS_HEADER_SIZE ||
        !ip_equal(source_ip, g_dns_server_bytes))
        return;
    dns_header_t* header = (dns_header_t*)data;
    uint16_t flags = ntohs(header->flags);
    if (!(flags & DNS_FLAG_QR) || (flags & DNS_FLAG_OPCODE) ||
        ntohs(header->qd_count) != 1) return;
    dns_transaction_t* tx = dns_find_transaction(ntohs(header->id));
    if (!tx) return;
    dns_pending_query_t* query = &tx->query;
    uint16_t qtype = query->type == DNS_QUERY_PTR ? DNS_TYPE_PTR : DNS_TYPE_A;
    char name[DNS_MAX_NAME_LEN + 1];
    int offset = dns_decode_name(data, DNS_HEADER_SIZE, len, name, sizeof(name));
    if (offset < 0 || len - offset < 4 || !str_equal(name, query->hostname) ||
        ((data[offset] << 8) | data[offset + 1]) != qtype ||
        ((data[offset + 2] << 8) | data[offset + 3]) != DNS_CLASS_IN) return;
    int answers = offset + 4;

    uint8_t rcode = flags & DNS_FLAG_RCODE;
    if ((flags & DNS_FLAG_TC) || rcode != DNS_RCODE_OK) {
        dns_complete(tx, flags & DNS_FLAG_TC ? DNS_RCODE_SERVFAIL : rcode);
        return;
    }

    uint16_t count = ntohs(header->an_count);
    uint32_t chain_ttl = UINT32_MAX;
    const char* expected = query->hostname;
    /* Repartir du début après un CNAME permet de lire les RR dans tout ordre. */
    for (unsigned depth = 0; depth < 8; depth++) {
        bool followed_alias = false;
        offset = answers;
        for (uint16_t i = 0; i < count; i++) {
            offset = dns_decode_name(data, offset, len, name, sizeof(name));
            if (offset < 0 || len - offset < 10) return;
            uint16_t type = (data[offset] << 8) | data[offset + 1];
            uint16_t record_class = (data[offset + 2] << 8) | data[offset + 3];
            uint32_t ttl = ((uint32_t)data[offset + 4] << 24) |
                           ((uint32_t)data[offset + 5] << 16) |
                           ((uint32_t)data[offset + 6] << 8) | data[offset + 7];
            uint16_t length = (data[offset + 8] << 8) | data[offset + 9];
            offset += 10;
            if (length > len - offset) return;
            if (record_class == DNS_CLASS_IN && str_equal(expected, name)) {
                if (type == DNS_TYPE_CNAME) {
                    if (dns_decode_name(data, offset, len, query->cname,
                                        sizeof(query->cname)) != offset + length)
                        return;
                    query->has_cname = true;
                    expected = query->cname;
                    if (ttl < chain_ttl) chain_ttl = ttl;
                    followed_alias = true;
                    break;
                }
                if (ttl > chain_ttl) ttl = chain_ttl;
                if (type == DNS_TYPE_A && qtype == DNS_TYPE_A && length == 4) {
                    for (unsigned j = 0; j < 4; j++)
                        query->resolved_ip[j] = data[offset + j];
                    dns_cache_add(query->hostname, query->resolved_ip, ttl);
                    dns_complete(tx, DNS_RCODE_OK);
                    return;
                }
                if (type == DNS_TYPE_PTR && qtype == DNS_TYPE_PTR) {
                    if (dns_decode_name(data, offset, len, query->resolved_name,
                                        sizeof(query->resolved_name)) != offset + length)
                        return;
                    dns_cache_add_ptr(query->resolved_ip, query->resolved_name, ttl);
                    dns_complete(tx, DNS_RCODE_OK);
                    return;
                }
            }
            offset += length;
        }
        if (!followed_alias) break;
    }
    dns_complete(tx, DNS_RCODE_NXDOMAIN);
}

static dns_transaction_t* dns_acquire_query(const char* hostname, uint64_t now)
{
    dns_transaction_t* free_slot = NULL;
    for (unsigned i = 0; i < DNS_MAX_TRANSACTIONS; i++) {
        dns_transaction_t* tx = &g_transactions[i];
        if (!tx->users) {
            if (!free_slot) free_slot = tx;
        } else if (!tx->query.completed && str_equal(tx->query.hostname, hostname)) {
            tx->users++;
            return tx;
        }
    }
    if (!free_slot) return NULL;
    dns_pending_query_t* query = &free_slot->query;
    query->id = dns_next_id();
    str_copy(query->hostname, hostname, sizeof(query->hostname));
    query->type = DNS_QUERY_A;
    query->completed = false;
    query->success = false;
    query->has_cname = false;
    wait_queue_init(&free_slot->waiters);
    free_slot->users = 1;
    free_slot->sent_at = now;
    uint32_t delay = g_dns_rtt_ms ? 4 * g_dns_rtt_ms : DNS_RETRY_INITIAL_MS;
    if (delay < 100) delay = 100;
    if (delay > 1000) delay = 1000;
    free_slot->retry_at = now + delay;
    free_slot->retried = false;
    dns_transmit_query(query->hostname, DNS_TYPE_A, query->id);
    return free_slot;
}

int dns_resolve_ipv4(const char* hostname, uint8_t out_ip[4], uint32_t timeout_ms)
{
    if (!out_ip) return -EINVAL;
    int result = dns_validate_hostname(hostname);
    if (result) return result;
    if (!g_dns_initialized) return -ENETDOWN;
    thread_t* thread = thread_current();
    if (!thread || thread->should_terminate) return -EINTR;
    uint64_t irq_flags = spinlock_irqsave(NULL);
    if (dns_cache_lookup(hostname, out_ip)) {
        spinlock_irqrestore(NULL, irq_flags);
        return 0;
    }
    uint64_t now = timer_get_ticks();
    uint64_t deadline = timeout_ms ? now + timeout_ms : 0;
    dns_transaction_t* tx = dns_acquire_query(hostname, now);
    if (!tx) {
        spinlock_irqrestore(NULL, irq_flags);
        return -EAGAIN;
    }
    while (!dns_query_finished(tx)) {
        now = timer_get_ticks();
        if (deadline && now >= deadline) break;
        if (!tx->retried && now >= tx->retry_at) {
            tx->retried = true;
            dns_transmit_query(tx->query.hostname, DNS_TYPE_A, tx->query.id);
            continue;
        }
        uint64_t wake_at = deadline;
        if (!tx->retried && (!wake_at || tx->retry_at < wake_at))
            wake_at = tx->retry_at;
        wait_queue_wait_timeout(&tx->waiters, dns_query_finished, tx,
                                wake_at ? (uint32_t)(wake_at - now) : 0);
    }

    if (thread->should_terminate) {
        result = -EINTR;
    } else if (!tx->query.completed) {
        result = -ETIMEDOUT;
    } else if (!tx->query.success) {
        result = tx->rcode == DNS_RCODE_NXDOMAIN ? -ENOENT : -EIO;
    } else {
        for (unsigned i = 0; i < 4; i++) out_ip[i] = tx->query.resolved_ip[i];
        result = 0;
    }
    tx->users--;
    spinlock_irqrestore(NULL, irq_flags);
    return result;
}

bool dns_is_pending(void)
{
    return !g_legacy.query.completed && g_legacy.query.id != 0;
}

bool dns_get_result(uint8_t* out_ip)
{
    const dns_pending_query_t* query = &g_legacy.query;
    if (query->completed && query->success && query->type == DNS_QUERY_A && out_ip) {
        for (unsigned i = 0; i < 4; i++) out_ip[i] = query->resolved_ip[i];
        return true;
    }
    return false;
}

bool dns_get_reverse_result(char* out_name, int max_len)
{
    const dns_pending_query_t* query = &g_legacy.query;
    if (query->completed && query->success && query->type == DNS_QUERY_PTR &&
        out_name && max_len > 0) {
        str_copy(out_name, query->resolved_name, max_len);
        return true;
    }
    return false;
}

bool dns_get_cname(char* out_cname, int max_len)
{
    if (g_legacy.query.has_cname && out_cname && max_len > 0) {
        str_copy(out_cname, g_legacy.query.cname, max_len);
        return true;
    }
    return false;
}
