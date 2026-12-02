#pragma once

#include "../common.h"
#include "../net/net.h"
#include "../util/json.h"

typedef enum {
    MESSAGE_RECEIVED = 0,
    MESSAGE_RECEIVE_IDLE = 1,
    MESSAGE_RECEIVE_ERROR = -1,
    MESSAGE_RECEIVE_INVALID = -2, /* A complete frame could not be decoded. */
} message_receive_result_t;

int  message_serialize(const message_t* msg, char* out, size_t out_size);
int  message_deserialize(const char* json, size_t len, message_t* msg);
int  message_send(net_socket_t sock, const message_t* msg);
int  message_send_to_peer(const char* node_id, const message_t* msg);
message_receive_result_t message_receive(net_socket_t sock, message_t* msg,
                                         int idle_timeout_ms);
void message_generate_id(char* out_id);
bool message_is_duplicate(const char* msg_id);
void message_cache_add(const char* msg_id);
void message_cache_cleanup(void);

int  message_list_add(message_list_t* list, const message_t* msg);
int  message_list_get(message_list_t* list, int limit, message_t* out);
void message_list_free(message_list_t* list);

void message_flood(const message_t* msg, const char* exclude_id);
