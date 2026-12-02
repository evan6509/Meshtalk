#include "message.h"
#include "../util/uuid.h"
#include "../peer/peer.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#define CACHE_BUCKETS 256
#define FRAME_HEADER_SIZE (sizeof(uint32_t))
#define FRAME_BUFFER_SIZE (FRAME_HEADER_SIZE + MAX_PACKET_SIZE + 1)
#define FRAME_READ_TIMEOUT_MS 5000

typedef struct cache_entry_s {
    char msg_id[UUID_STR_LEN + 1];
    uint64_t added_ms;
    struct cache_entry_s* next;
} cache_entry_t;

static cache_entry_t* g_cache[CACHE_BUCKETS];
static int g_cache_count = 0;

static uint32_t hash_str(const char* s) {
    uint32_t h = 5381;
    while (*s) h = ((h << 5) + h) + (unsigned char)*s++;
    return h % CACHE_BUCKETS;
}

void message_generate_id(char* out_id) {
    uuid_generate(out_id);
}

int message_serialize(const message_t* msg, char* out, size_t out_size) {
    json_builder_t jb;
    json_init(&jb);
    json_add_int(&jb, "type", msg->type);
    json_add_string(&jb, "id", msg->msg_id);
    json_add_string(&jb, "sender_id", msg->sender_id);
    json_add_string(&jb, "sender_name", msg->sender_name);
    json_add_uint64(&jb, "time", msg->timestamp_ms);
    json_add_string(&jb, "room", msg->room);
    json_add_string(&jb, "target", msg->target_id);
    json_add_string(&jb, "payload", msg->payload);
    if (msg->public_key[0])
        json_add_string(&jb, "public_key", msg->public_key);
    if (msg->encrypted_key[0])
        json_add_string(&jb, "encrypted_key", msg->encrypted_key);
    if (msg->nonce[0])
        json_add_string(&jb, "nonce", msg->nonce);

    const char* json = json_build(&jb);
    size_t len = strlen(json);
    if (len + 1 > out_size) {
        json_free(&jb);
        return -1;
    }
    memcpy(out, json, len + 1);
    json_free(&jb);
    return (int)len;
}

int message_deserialize(const char* json, size_t len, message_t* msg) {
    (void)len;
    memset(msg, 0, sizeof(message_t));

    int64_t type;
    if (json_parse_int(json, "type", &type) != 0) return -1;
    msg->type = (message_type_t)type;

    if (json_parse_string(json, "id", msg->msg_id, sizeof(msg->msg_id)) != 0) return -1;
    if (json_parse_string(json, "sender_id", msg->sender_id, sizeof(msg->sender_id)) != 0) return -1;
    json_parse_string(json, "sender_name", msg->sender_name, sizeof(msg->sender_name));

    uint64_t t;
    if (json_parse_uint64(json, "time", &t) == 0) msg->timestamp_ms = t;

    json_parse_string(json, "room", msg->room, sizeof(msg->room));
    json_parse_string(json, "target", msg->target_id, sizeof(msg->target_id));
    json_parse_string(json, "payload", msg->payload, sizeof(msg->payload));
    json_parse_string(json, "public_key", msg->public_key, sizeof(msg->public_key));
    json_parse_string(json, "encrypted_key", msg->encrypted_key, sizeof(msg->encrypted_key));
    json_parse_string(json, "nonce", msg->nonce, sizeof(msg->nonce));

    return 0;
}

static int message_build_frame(const message_t* msg, char* frame) {
    int payload_len = message_serialize(msg, frame + FRAME_HEADER_SIZE, MAX_PACKET_SIZE + 1);
    if (payload_len <= 0) return -1;

    uint32_t header = htonl((uint32_t)payload_len);
    memcpy(frame, &header, FRAME_HEADER_SIZE);
    return (int)FRAME_HEADER_SIZE + payload_len;
}

int message_send(net_socket_t sock, const message_t* msg) {
    char frame[FRAME_BUFFER_SIZE];
    int len = message_build_frame(msg, frame);
    if (len < 0) return -1;

    return net_send_all(sock, frame, (size_t)len) == len ? 0 : -1;
}

message_receive_result_t message_receive(net_socket_t sock, message_t* msg,
                                         int idle_timeout_ms) {
    uint32_t header;
    char* header_bytes = (char*)&header;
    int received = net_recv(sock, header_bytes, FRAME_HEADER_SIZE, idle_timeout_ms);
    if (received == NET_RECV_TIMEOUT) return MESSAGE_RECEIVE_IDLE;
    if (received <= 0) return MESSAGE_RECEIVE_ERROR;

    size_t remaining = FRAME_HEADER_SIZE - (size_t)received;
    if (remaining > 0 &&
        net_recv_all(sock, header_bytes + received, remaining, FRAME_READ_TIMEOUT_MS) != (int)remaining)
        return MESSAGE_RECEIVE_ERROR;

    uint32_t len = ntohl(header);
    if (len == 0 || len > MAX_PACKET_SIZE) return MESSAGE_RECEIVE_ERROR;

    char payload[MAX_PACKET_SIZE + 1];
    if (net_recv_all(sock, payload, len, FRAME_READ_TIMEOUT_MS) != (int)len)
        return MESSAGE_RECEIVE_ERROR;
    payload[len] = '\0';

    if (message_deserialize(payload, len, msg) != 0) return MESSAGE_RECEIVE_INVALID;
    return MESSAGE_RECEIVED;
}

bool message_is_duplicate(const char* msg_id) {
    if (!msg_id || !*msg_id) return false;
    uint32_t h = hash_str(msg_id);
    cache_entry_t* e = g_cache[h];
    while (e) {
        if (strcmp(e->msg_id, msg_id) == 0) return true;
        e = e->next;
    }
    return false;
}

void message_cache_add(const char* msg_id) {
    if (message_is_duplicate(msg_id)) return;

    if (g_cache_count >= MSG_CACHE_SIZE) {
        message_cache_cleanup();
    }

    uint32_t h = hash_str(msg_id);
    cache_entry_t* e = (cache_entry_t*)malloc(sizeof(cache_entry_t));
    strncpy(e->msg_id, msg_id, UUID_STR_LEN);
    e->msg_id[UUID_STR_LEN] = '\0';
    e->added_ms = now_ms();
    e->next = g_cache[h];
    g_cache[h] = e;
    g_cache_count++;
}

void message_cache_cleanup(void) {
    uint64_t cutoff = now_ms() - MSG_CACHE_TTL_MS;
    for (int i = 0; i < CACHE_BUCKETS; i++) {
        cache_entry_t** pp = &g_cache[i];
        while (*pp) {
            if ((*pp)->added_ms < cutoff) {
                cache_entry_t* tmp = *pp;
                *pp = (*pp)->next;
                free(tmp);
                g_cache_count--;
            } else {
                pp = &(*pp)->next;
            }
        }
    }
}

int message_list_add(message_list_t* list, const message_t* msg) {
    message_node_t* node = (message_node_t*)malloc(sizeof(message_node_t));
    memcpy(&node->msg, msg, sizeof(message_t));
    node->received_ms = now_ms();
    node->next = NULL;

    if (list->tail) {
        list->tail->next = node;
    } else {
        list->head = node;
    }
    list->tail = node;
    list->count++;

    while (list->count > MAX_MESSAGE_HISTORY) {
        message_node_t* tmp = list->head;
        list->head = list->head->next;
        free(tmp);
        list->count--;
    }
    return 0;
}

int message_list_get(message_list_t* list, int limit, message_t* out) {
    int n = 0;
    int skip = list->count > limit ? list->count - limit : 0;
    message_node_t* cur = list->head;
    for (int i = 0; cur && i < list->count; i++) {
        if (i >= skip && n < limit) {
            memcpy(&out[n], &cur->msg, sizeof(message_t));
            n++;
        }
        cur = cur->next;
    }
    return n;
}

void message_list_free(message_list_t* list) {
    message_node_t* cur = list->head;
    while (cur) {
        message_node_t* tmp = cur;
        cur = cur->next;
        free(tmp);
    }
    list->head = list->tail = NULL;
    list->count = 0;
}

static int message_send_peer_frame(const char* node_id, const char* frame, size_t len) {
    int result = -1;
    peer_lock();
    peer_t* peer = peer_find(node_id);
    if (peer && peer->connected && net_is_valid_socket(peer->sock)) {
        if (net_send_all(peer->sock, frame, len) == (int)len) {
            result = 0;
        } else {
            net_shutdown(peer->sock);
        }
    }
    peer_unlock();
    return result;
}

int message_send_to_peer(const char* node_id, const message_t* msg) {
    char frame[FRAME_BUFFER_SIZE];
    int len = message_build_frame(msg, frame);
    if (len < 0) return -1;
    return message_send_peer_frame(node_id, frame, (size_t)len);
}

void message_flood(const message_t* msg, const char* exclude_id) {
    char frame[FRAME_BUFFER_SIZE];
    int len = message_build_frame(msg, frame);
    if (len < 0) return;

    char peer_ids[MAX_PEERS][UUID_STR_LEN + 1];
    int count = 0;

    peer_lock();
    for (int i = 0; count < MAX_PEERS; i++) {
        peer_t* p = peer_get(i);
        if (!p) break;
        if (!p->connected) continue;
        if (exclude_id && strcmp(p->node_id, exclude_id) == 0) continue;
        memcpy(peer_ids[count++], p->node_id, sizeof(p->node_id));
    }
    peer_unlock();

    for (int i = 0; i < count; i++) {
        message_send_peer_frame(peer_ids[i], frame, (size_t)len);
    }
}
