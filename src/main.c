#include "common.h"
#include "net/net.h"
#include "util/uuid.h"
#include "util/json.h"
#include "message/message.h"
#include "peer/peer.h"
#include "discovery/discovery.h"
#include "room/room.h"
#include "persistence/storage.h"
#include "crypto/crypto.h"
#include "tui/tui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <stdatomic.h>
#include <pthread.h>

static tui_t g_tui;
static char g_node_id[UUID_STR_LEN + 1];
static char g_username[MAX_USERNAME_LEN + 1];
static net_socket_t g_listen_sock = INVALID_NET_SOCKET;
static net_socket_t g_udp_sock = INVALID_NET_SOCKET;
static atomic_bool g_running;
static volatile sig_atomic_t g_interrupted;
static bool g_wipe_requested;
static pthread_mutex_t g_username_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_listener_thread;
static pthread_t g_connector_thread;

typedef struct msg_event_s {
    message_t msg;
    char from_id[UUID_STR_LEN + 1];
    struct msg_event_s* next;
} msg_event_t;

static msg_event_t* g_event_head = NULL;
static msg_event_t* g_event_tail = NULL;
static pthread_mutex_t g_event_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_handlers_done = PTHREAD_COND_INITIALIZER;
static int g_handler_count;

static void push_event(const message_t* msg, const char* from_id) {
    msg_event_t* e = (msg_event_t*)malloc(sizeof(msg_event_t));
    if (!e) return;
    memcpy(&e->msg, msg, sizeof(message_t));
    strncpy(e->from_id, from_id, UUID_STR_LEN);
    e->from_id[UUID_STR_LEN] = '\0';
    e->next = NULL;

    pthread_mutex_lock(&g_event_lock);
    if (g_event_tail) {
        g_event_tail->next = e;
    } else {
        g_event_head = e;
    }
    g_event_tail = e;
    pthread_mutex_unlock(&g_event_lock);
}

static msg_event_t* pop_event(void) {
    pthread_mutex_lock(&g_event_lock);
    msg_event_t* e = g_event_head;
    if (e) {
        g_event_head = e->next;
        if (!g_event_head) g_event_tail = NULL;
    }
    pthread_mutex_unlock(&g_event_lock);
    return e;
}

static void process_command(const char* cmd);
static void process_message(const message_t* msg, const char* from_id);
static void* listener_thread(void* arg);
static void* peer_handler_thread(void* arg);
static void* connector_thread(void* arg);

static void handle_signal(int sig) {
    (void)sig;
    g_interrupted = 1;
}

static bool is_valid_username(const char* name) {
    if (!name || !*name) return false;
    size_t len = strlen(name);
    if (len < 1 || len > MAX_USERNAME_LEN) return false;
    for (size_t i = 0; i < len; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') ||
              (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') ||
              c == '_' || c == '-' || c == ' '))
            return false;
    }
    return true;
}

static int app_init(void) {
    if (storage_load_config(g_node_id, sizeof(g_node_id),
                            g_username, sizeof(g_username)) != 0) {
        uuid_generate(g_node_id);
        strncpy(g_username, "anonymous", MAX_USERNAME_LEN);
        storage_save_config(g_node_id, g_username);
    }

    if (!uuid_validate(g_node_id)) {
        uuid_generate(g_node_id);
        storage_save_config(g_node_id, g_username);
    }

    if (!is_valid_username(g_username)) {
        strncpy(g_username, "anonymous", MAX_USERNAME_LEN);
        storage_save_config(g_node_id, g_username);
    }

    if (crypto_init() != 0) {
        fprintf(stderr, "Failed to init crypto\n");
        return -1;
    }

    if (crypto_load_identity() != 0) {
        if (crypto_generate_identity() != 0) {
            fprintf(stderr, "Failed to generate identity\n");
            return -1;
        }
    }

    if (net_init() != 0) return -1;

    peer_init();
    room_init();

    storage_load_rooms();
    storage_load_trusted_keys();

    if (net_tcp_listen(TCP_PORT, &g_listen_sock) != 0) {
        fprintf(stderr, "Failed to listen on port %d\n", TCP_PORT);
        return -1;
    }

    if (discovery_init(&g_udp_sock, g_node_id, g_username, TCP_PORT) != 0) {
        fprintf(stderr, "Failed to init discovery\n");
        return -1;
    }

    if (tui_init(&g_tui) != 0) {
        fprintf(stderr, "Failed to init TUI\n");
        return -1;
    }

    storage_load_peers();
    return 0;
}

static void app_cleanup(void) {
    if (!g_wipe_requested) {
        storage_save_rooms();
        storage_save_trusted_keys();
        storage_save_config(g_node_id, g_username);
        storage_save_peers();
    }
    tui_cleanup(&g_tui);
    if (g_listen_sock != INVALID_NET_SOCKET) {
        net_close(g_listen_sock);
        g_listen_sock = INVALID_NET_SOCKET;
    }
    peer_cleanup();
    room_cleanup();
    net_cleanup();
    crypto_cleanup();
}

static char* build_user_list(void) {
    static char buf[(MAX_PEERS + 1) * (MAX_USERNAME_LEN + 1) + 1];
    buf[0] = '\0';
    size_t pos = 0;

    peer_lock();
    for (int i = 0; ; i++) {
        peer_t* p = peer_get(i);
        if (!p) break;
        if (!p->connected) continue;
        size_t len = strlen(p->username);
        if (pos + len + 2 > sizeof(buf)) break;
        memcpy(buf + pos, p->username, len);
        pos += len;
        buf[pos++] = '\0';
    }
    peer_unlock();

    size_t mylen = strlen(g_username);
    if (pos + mylen + 1 < sizeof(buf)) {
        memcpy(buf + pos, g_username, mylen);
        pos += mylen;
        buf[pos++] = '\0';
    }
    buf[pos] = '\0';

    return buf;
}

/* Count connected peers (lock internally) */
static int connected_peer_count(void) {
    int c = 0;
    peer_lock();
    for (int i = 0; ; i++) {
        peer_t* p = peer_get(i);
        if (!p) break;
        if (p->connected) c++;
    }
    peer_unlock();
    return c;
}

static void init_local_message(message_t* msg, message_type_t type) {
    memset(msg, 0, sizeof(*msg));
    message_generate_id(msg->msg_id);
    strncpy(msg->sender_id, g_node_id, UUID_STR_LEN);
    pthread_mutex_lock(&g_username_lock);
    strncpy(msg->sender_name, g_username, MAX_USERNAME_LEN);
    pthread_mutex_unlock(&g_username_lock);
    msg->timestamp_ms = now_ms();
    msg->type = type;
}

static void broadcast_ping(void) {
    message_t ping;
    init_local_message(&ping, MSG_PING);
    message_cache_add(ping.msg_id);
    message_flood(&ping, NULL);
}

static void send_message(const char* text, message_type_t type, const char* target, const char* room) {
    if (!text || !*text) return;

    message_t msg;
    message_t hist_msg;
    memset(&msg, 0, sizeof(msg));
    message_generate_id(msg.msg_id);
    strncpy(msg.sender_id, g_node_id, UUID_STR_LEN);
    strncpy(msg.sender_name, g_username, MAX_USERNAME_LEN);
    msg.timestamp_ms = now_ms();
    msg.type = type;
    strncpy(msg.room, room ? room : room_current(), MAX_ROOM_LEN);
    if (target) strncpy(msg.target_id, target, UUID_STR_LEN);

    if (type == MSG_PRIV && target) {
        char pk_b64[BASE64_PK_LEN] = {0};
        if (peer_get_public_key(target, pk_b64, sizeof(pk_b64))) {
            unsigned char pk[32];
            if (crypto_b64_decode(pk_b64, pk, sizeof(pk)) == 0) {
                if (crypto_encrypt_dm(text, strlen(text), pk,
                                       msg.payload, sizeof(msg.payload),
                                       msg.nonce, sizeof(msg.nonce),
                                       msg.encrypted_key, sizeof(msg.encrypted_key)) == 0) {
                    msg.type = PRIV_ENC;
                }
            }
        }
    }

    if (type == MSG_CHAT) {
        unsigned char room_key[ROOM_KEY_LEN];
        if (room_get_key(msg.room, room_key) == 0) {
            if (crypto_encrypt_room_msg(text, strlen(text), room_key,
                                        msg.payload, sizeof(msg.payload),
                                        msg.nonce, sizeof(msg.nonce)) != 0) {
                tui_add_message(&g_tui, NULL, "Could not encrypt the room message");
                return;
            }
            msg.type = ROOM_ENC;
        }
    }

    if (msg.type != PRIV_ENC && msg.type != ROOM_ENC) {
        strncpy(msg.payload, text, MAX_PAYLOAD_LEN - 1);
    }

    /* Save plaintext copy for history display */
    memcpy(&hist_msg, &msg, sizeof(msg));
    hist_msg.type = type;
    strncpy(hist_msg.payload, text, MAX_PAYLOAD_LEN - 1);

    message_cache_add(msg.msg_id);
    message_flood(&msg, NULL);

    if (type == MSG_CHAT || type == MSG_PRIV) {
        char display[512];
        if (msg.type == PRIV_ENC)
            snprintf(display, sizeof(display), "[E2EE to %s] %s", target, text);
        else if (type == MSG_PRIV)
            snprintf(display, sizeof(display), "[to %s] %s", target, text);
        else
            snprintf(display, sizeof(display), "%s", text);
        tui_add_message(&g_tui, g_username, display);
        room_add_history(hist_msg.room, &hist_msg);
    }
}

static void process_message(const message_t* msg, const char* from_id) {
    if (!msg || !msg->msg_id[0]) return;

    if (message_is_duplicate(msg->msg_id)) return;
    message_cache_add(msg->msg_id);

    switch (msg->type) {
        case KEY_EXCHANGE: {
            if (msg->public_key[0]) {
                peer_set_public_key(msg->sender_id, msg->public_key);
                char display[128];
                snprintf(display, sizeof(display),
                         "*** Received public key from %s", msg->sender_name);
                tui_add_message(&g_tui, NULL, display);
            }
            message_flood(msg, from_id);
            break;
        }
        case PRIV_ENC: {
            if (strcmp(msg->target_id, g_node_id) == 0) {
                char plaintext[MAX_PAYLOAD_LEN] = {0};
                int ptlen = crypto_decrypt_dm(msg->payload, msg->nonce,
                                               msg->encrypted_key,
                                               plaintext, sizeof(plaintext));
                if (ptlen > 0) {
                    char display[512];
                    snprintf(display, sizeof(display), "[E2EE] %s", plaintext);
                    tui_add_message(&g_tui, msg->sender_name, display);

                    message_t hist_msg = *msg;
                    strncpy(hist_msg.payload, plaintext, MAX_PAYLOAD_LEN - 1);
                    room_add_history(msg->room, &hist_msg);
                } else {
                    tui_add_message(&g_tui, NULL,
                                     "*** Failed to decrypt private message");
                }
            }
            message_flood(msg, from_id);
            break;
        }
        case ROOM_KEY: {
            unsigned char room_key[ROOM_KEY_LEN];
            if (strcmp(msg->target_id, g_node_id) == 0 &&
                crypto_unseal_room_key(msg->encrypted_key, room_key) == 0) {
                if (room_create(msg->room) != 0 || room_set_key(msg->room, room_key) != 0)
                    break;
                char display[128];
                snprintf(display, sizeof(display),
                         "*** Received key for encrypted room '%s'", msg->room);
                tui_add_message(&g_tui, NULL, display);
            }
            message_flood(msg, from_id);
            break;
        }
        case ROOM_ENC: {
            unsigned char room_key[ROOM_KEY_LEN];
            if (room_get_key(msg->room, room_key) == 0) {
                char plaintext[MAX_PAYLOAD_LEN] = {0};
                int ptlen = crypto_decrypt_room_msg(msg->payload, msg->nonce,
                                                     room_key,
                                                     plaintext, sizeof(plaintext));
                if (ptlen > 0) {
                    char display[512];
                    snprintf(display, sizeof(display), "[E2EE] %s", plaintext);
                    tui_add_message(&g_tui, msg->sender_name, display);

                    message_t hist_msg = *msg;
                    strncpy(hist_msg.payload, plaintext, MAX_PAYLOAD_LEN - 1);
                    room_add_history(msg->room, &hist_msg);
                } else {
                    tui_add_message(&g_tui, NULL,
                                     "*** Cannot decrypt room message (wrong key?)");
                }
            } else {
                char display[128];
                snprintf(display, sizeof(display),
                         "*** [Encrypted message in room '%s' - you don't have the key]",
                         msg->room);
                tui_add_message(&g_tui, NULL, display);
            }
            message_flood(msg, from_id);
            break;
        }
        case MSG_CHAT: {
            if (room_is_joined(msg->room)) {
                tui_add_message(&g_tui, msg->sender_name, msg->payload);
                room_add_history(msg->room, msg);
            }
            message_flood(msg, from_id);
            break;
        }
        case MSG_PRIV: {
            if (strcmp(msg->target_id, g_node_id) == 0) {
                tui_add_message(&g_tui, msg->sender_name, msg->payload);
            }
            message_flood(msg, from_id);
            break;
        }
        case MSG_JOIN: {
            peer_set_username(msg->sender_id, msg->sender_name);
            char buf[128];
            snprintf(buf, sizeof(buf), "*** %s joined the room", msg->sender_name);
            tui_add_message(&g_tui, NULL, buf);
            message_flood(msg, from_id);
            break;
        }
        case MSG_LEAVE: {
            char buf[128];
            snprintf(buf, sizeof(buf), "*** %s left the room", msg->sender_name);
            tui_add_message(&g_tui, NULL, buf);
            message_flood(msg, from_id);
            break;
        }
        case MSG_PING:
        case MSG_PONG: {
            if (strcmp(from_id, msg->sender_id) == 0 && is_valid_username(msg->sender_name))
                peer_set_username(from_id, msg->sender_name);
            if (msg->type == MSG_PING) {
                message_t pong;
                init_local_message(&pong, MSG_PONG);
                message_send_to_peer(from_id, &pong);
            }
            break;
        }
        case MSG_PRESENCE: {
            if (is_valid_username(msg->sender_name))
                peer_set_username(msg->sender_id, msg->sender_name);
            message_flood(msg, from_id);
            break;
        }
        case MSG_INFO: {
            tui_add_message(&g_tui, NULL, msg->payload);
            break;
        }
        default:
            break;
    }
}

static void process_command(const char* cmd) {
    if (!cmd || !*cmd) return;

    if (cmd[0] != '/') {
        send_message(cmd, MSG_CHAT, NULL, room_current());
        return;
    }

    char buf[4096];
    strncpy(buf, cmd + 1, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';

    char* arg = strchr(buf, ' ');
    if (arg) {
        *arg = '\0';
        arg++;
        while (*arg == ' ') arg++;
    }

    if (strcmp(buf, "help") == 0) {
        tui_add_message(&g_tui, NULL, "Commands:");
        tui_add_message(&g_tui, NULL, "  /help            - Show this help");
        tui_add_message(&g_tui, NULL, "  /join <room>     - Join a room");
        tui_add_message(&g_tui, NULL, "  /create <room>   - Create a plain room");
        tui_add_message(&g_tui, NULL, "  /leave           - Leave current room");
        tui_add_message(&g_tui, NULL, "  /msg <user> <txt> - Private message (E2EE if key known)");
        tui_add_message(&g_tui, NULL, "  /users           - Show online users");
        tui_add_message(&g_tui, NULL, "  /nick <name>     - Change username");
        tui_add_message(&g_tui, NULL, "  /history [n]     - Show message history");
        tui_add_message(&g_tui, NULL, "  /quit            - Exit");
        tui_add_message(&g_tui, NULL, "  /ping            - Ping all peers");
        tui_add_message(&g_tui, NULL, "  /e2ee_create <room> - Create encrypted room");
        tui_add_message(&g_tui, NULL, "  /e2ee_invite <user> <room> - Invite to encrypted room");
        tui_add_message(&g_tui, NULL, "  /trust <user>    - Trust a peer's public key");
        tui_add_message(&g_tui, NULL, "  /key             - Show your public key");
        tui_add_message(&g_tui, NULL, "  /wipe            - Wipe all data and reset to defaults");
    } else if (strcmp(buf, "join") == 0) {
        if (arg && *arg) {
            room_join(arg);
            tui_add_message(&g_tui, NULL, "Joined room");
            message_t msg;
            memset(&msg, 0, sizeof(msg));
            message_generate_id(msg.msg_id);
            strncpy(msg.sender_id, g_node_id, UUID_STR_LEN);
            strncpy(msg.sender_name, g_username, MAX_USERNAME_LEN);
            msg.timestamp_ms = now_ms();
            msg.type = MSG_JOIN;
            strncpy(msg.room, arg, MAX_ROOM_LEN);
            message_cache_add(msg.msg_id);
            message_flood(&msg, NULL);
        }
    } else if (strcmp(buf, "create") == 0) {
        if (arg && *arg) {
            room_create(arg);
            room_join(arg);
            tui_add_message(&g_tui, NULL, "Room created and joined");
        }
    } else if (strcmp(buf, "leave") == 0) {
        const char* cur = room_current();
        if (strcmp(cur, "general") == 0) {
            tui_add_message(&g_tui, NULL, "Cannot leave general room");
        } else {
            message_t msg;
            memset(&msg, 0, sizeof(msg));
            message_generate_id(msg.msg_id);
            strncpy(msg.sender_id, g_node_id, UUID_STR_LEN);
            strncpy(msg.sender_name, g_username, MAX_USERNAME_LEN);
            msg.timestamp_ms = now_ms();
            msg.type = MSG_LEAVE;
            strncpy(msg.room, cur, MAX_ROOM_LEN);
            message_cache_add(msg.msg_id);
            message_flood(&msg, NULL);
            room_leave(cur);
            tui_add_message(&g_tui, NULL, "Left room");
        }
    } else if (strcmp(buf, "msg") == 0) {
        if (arg) {
            char* text = strchr(arg, ' ');
            if (text) {
                *text = '\0';
                text++;
                while (*text == ' ') text++;

                char target_id[UUID_STR_LEN + 1] = {0};
                bool found = false;

                peer_lock();
                for (int i = 0; ; i++) {
                    peer_t* p = peer_get(i);
                    if (!p) break;
                    if (strcmp(p->username, arg) == 0) {
                        memcpy(target_id, p->node_id, UUID_STR_LEN);
                        found = true;
                        break;
                    }
                }
                peer_unlock();

                if (!found) {
                    peer_lock();
                    peer_t* t = peer_find(arg);
                    if (t) {
                        memcpy(target_id, t->node_id, UUID_STR_LEN);
                        found = true;
                    }
                    peer_unlock();
                }

                if (found) {
                    send_message(text, MSG_PRIV, target_id, room_current());
                } else {
                    tui_add_message(&g_tui, NULL, "User not found");
                }
            }
        }
    } else if (strcmp(buf, "users") == 0) {
        char buf2[128] = "Online: ";
        peer_lock();
        for (int i = 0; ; i++) {
            peer_t* p = peer_get(i);
            if (!p) break;
            if (p->connected) {
                strncat(buf2, p->username, sizeof(buf2) - strlen(buf2) - 1);
                strncat(buf2, " ", sizeof(buf2) - strlen(buf2) - 1);
            }
        }
        peer_unlock();
        strncat(buf2, g_username, sizeof(buf2) - strlen(buf2) - 1);
        tui_add_message(&g_tui, NULL, buf2);
    } else if (strcmp(buf, "nick") == 0) {
        if (arg && is_valid_username(arg)) {
            pthread_mutex_lock(&g_username_lock);
            strncpy(g_username, arg, MAX_USERNAME_LEN);
            pthread_mutex_unlock(&g_username_lock);
            discovery_set_username(g_username);
            storage_save_config(g_node_id, g_username);
            message_t presence;
            init_local_message(&presence, MSG_PRESENCE);
            message_cache_add(presence.msg_id);
            message_flood(&presence, NULL);
            tui_add_message(&g_tui, NULL, "Username changed");
            char status[128];
            snprintf(status, sizeof(status), "Username: %s | %d peers",
                     g_username, connected_peer_count());
            tui_set_status(&g_tui, status);
        } else {
            tui_add_message(&g_tui, NULL, "Invalid username");
        }
    } else if (strcmp(buf, "history") == 0) {
        int limit = 50;
        if (arg) limit = atoi(arg);
        if (limit < 1) limit = 1;
        if (limit > MAX_MESSAGE_HISTORY) limit = MAX_MESSAGE_HISTORY;

        message_t* hist = (message_t*)malloc(sizeof(message_t) * (size_t)limit);
        int n = room_get_history(room_current(), limit, hist);
        for (int i = 0; i < n; i++) {
            char display[1024];
            snprintf(display, sizeof(display), "[%s] <%s> %s",
                     hist[i].room, hist[i].sender_name, hist[i].payload);
            tui_add_message(&g_tui, NULL, display);
        }
        free(hist);
        if (n == 0) tui_add_message(&g_tui, NULL, "No history");
    } else if (strcmp(buf, "quit") == 0 || strcmp(buf, "exit") == 0) {
        g_running = false;
    } else if (strcmp(buf, "ping") == 0) {
        broadcast_ping();
        tui_add_message(&g_tui, NULL, "Ping sent");
    } else if (strcmp(buf, "e2ee_create") == 0) {
        if (arg && *arg) {
            if (room_create_encrypted(arg) == 0) {
                room_join(arg);
                tui_add_message(&g_tui, NULL, "Encrypted room created and joined");
            } else {
                tui_add_message(&g_tui, NULL, "Failed to create encrypted room");
            }
        }
    } else if (strcmp(buf, "e2ee_invite") == 0) {
        if (arg) {
            char* room_name = strchr(arg, ' ');
            if (room_name) {
                *room_name = '\0';
                room_name++;
                while (*room_name == ' ') room_name++;

                unsigned char room_key[ROOM_KEY_LEN];
                if (room_get_key(room_name, room_key) != 0) {
                    tui_add_message(&g_tui, NULL, "Room is not encrypted or not found");
                } else {
                    char target_id[UUID_STR_LEN + 1] = {0};
                    bool found = false;
                    peer_lock();
                    for (int i = 0; ; i++) {
                        peer_t* p = peer_get(i);
                        if (!p) break;
                        if (strcmp(p->username, arg) == 0) {
                            memcpy(target_id, p->node_id, UUID_STR_LEN);
                            found = true;
                            break;
                        }
                    }
                    peer_unlock();

                    if (!found) tui_add_message(&g_tui, NULL, "User not found");
                    else {
                        char pk_b64[BASE64_PK_LEN] = {0};
                        if (!peer_get_public_key(target_id, pk_b64, sizeof(pk_b64))) {
                            tui_add_message(&g_tui, NULL, "User has no public key");
                        } else {
                            unsigned char pk[32];
                            if (crypto_b64_decode(pk_b64, pk, sizeof(pk)) != 0) {
                                tui_add_message(&g_tui, NULL, "Invalid public key");
                            } else {
                                char ek_b64[BASE64_ENCKEY_LEN] = {0};
                                if (crypto_seal_room_key(room_key, pk, ek_b64, sizeof(ek_b64)) != 0) {
                                    tui_add_message(&g_tui, NULL, "Failed to encrypt room key");
                                } else {
                                    message_t invite;
                                    memset(&invite, 0, sizeof(invite));
                                    message_generate_id(invite.msg_id);
                                    strncpy(invite.sender_id, g_node_id, UUID_STR_LEN);
                                    strncpy(invite.sender_name, g_username, MAX_USERNAME_LEN);
                                    invite.timestamp_ms = now_ms();
                                    invite.type = ROOM_KEY;
                                    strncpy(invite.room, room_name, MAX_ROOM_LEN);
                                    strncpy(invite.target_id, target_id, UUID_STR_LEN);
                                    strncpy(invite.encrypted_key, ek_b64, BASE64_ENCKEY_LEN - 1);
                                    message_cache_add(invite.msg_id);
                                    message_flood(&invite, NULL);

                                    char display[128];
                                    snprintf(display, sizeof(display),
                                             "Invited %s to encrypted room '%s'", arg, room_name);
                                    tui_add_message(&g_tui, NULL, display);
                                }
                            }
                        }
                    }
                }
            }
        }
    } else if (strcmp(buf, "trust") == 0) {
        if (arg && *arg) {
            char target_id[UUID_STR_LEN + 1] = {0};
            bool found = false;
            peer_lock();
            for (int i = 0; ; i++) {
                peer_t* p = peer_get(i);
                if (!p) break;
                if (strcmp(p->username, arg) == 0) {
                    memcpy(target_id, p->node_id, UUID_STR_LEN);
                    found = true;
                    break;
                }
            }
            peer_unlock();
            if (!found) {
                tui_add_message(&g_tui, NULL, "User not found");
            } else {
                char pk_b64[BASE64_PK_LEN] = {0};
                if (!peer_get_public_key(target_id, pk_b64, sizeof(pk_b64))) {
                    tui_add_message(&g_tui, NULL, "User has no public key");
                } else {
                    crypto_verify_and_trust(target_id, pk_b64);
                    tui_add_message(&g_tui, NULL, "Public key trusted");
                }
            }
        }
    } else if (strcmp(buf, "key") == 0) {
        if (g_identity.loaded) {
            char display[128];
            snprintf(display, sizeof(display), "Your public key: %s",
                     g_identity.public_key_b64);
            tui_add_message(&g_tui, NULL, display);
        } else {
            tui_add_message(&g_tui, NULL, "No identity loaded");
        }
    } else if (strcmp(buf, "wipe") == 0) {
        g_wipe_requested = true;
        g_running = false;
    } else {
        tui_add_message(&g_tui, NULL, "Unknown command. Type /help");
    }
}

static int send_identity(net_socket_t sock) {
    message_t ident;
    init_local_message(&ident, MSG_INFO);
    strcpy(ident.msg_id, "IDENT");
    if (g_identity.loaded)
        strncpy(ident.public_key, g_identity.public_key_b64, BASE64_PK_LEN - 1);
    return message_send(sock, &ident);
}

static bool receive_identity(net_socket_t sock, message_t* ident) {
    return message_receive(sock, ident, 5000) == MESSAGE_RECEIVED &&
           ident->type == MSG_INFO && strcmp(ident->msg_id, "IDENT") == 0 &&
           uuid_validate(ident->sender_id) && strcmp(ident->sender_id, g_node_id) != 0 &&
           is_valid_username(ident->sender_name);
}

static void push_connection_notice(const char* username, const char* action) {
    message_t notice;
    init_local_message(&notice, MSG_INFO);
    snprintf(notice.payload, sizeof(notice.payload), "*** %s %s", username, action);
    push_event(&notice, "");
}

static void close_peer_socket(net_socket_t sock) {
    char username[MAX_USERNAME_LEN + 1] = {0};
    peer_lock();
    peer_t* p = peer_find_by_sock(sock);
    if (p) {
        memcpy(username, p->username, sizeof(username));
        p->connected = false;
        p->sock = INVALID_NET_SOCKET;
        p->public_key[0] = '\0';
    }
    peer_unlock();
    net_close(sock);

    if (g_running && username[0]) push_connection_notice(username, "disconnected");
}

static void start_peer_handler(const message_t* ident, net_socket_t sock, bool outgoing) {
    /* In a simultaneous connection, keep the socket initiated by the lower ID. */
    bool preferred = outgoing == (strcmp(g_node_id, ident->sender_id) < 0);
    if (!g_running || peer_add_connection(ident, sock, outgoing, preferred) != 0) {
        net_close(sock);
        return;
    }

    pthread_t handler;
    pthread_mutex_lock(&g_event_lock);
    int result = pthread_create(&handler, NULL, peer_handler_thread, (void*)(uintptr_t)sock);
    if (result == 0) g_handler_count++;
    pthread_mutex_unlock(&g_event_lock);
    if (result != 0) {
        close_peer_socket(sock);
        return;
    }
    pthread_detach(handler);
    push_connection_notice(ident->sender_name, "connected");
}

static void* listener_thread(void* arg) {
    (void)arg;
    while (g_running) {
        net_conn_t conn;
        if (net_tcp_accept(g_listen_sock, &conn, 500) != 0) continue;
        message_t ident;
        if (!g_running || !receive_identity(conn.sock, &ident) ||
            send_identity(conn.sock) != 0) {
            net_close(conn.sock);
            continue;
        }
        start_peer_handler(&ident, conn.sock, false);
    }
    return NULL;
}

static void* peer_handler_thread(void* arg) {
    net_socket_t sock = (net_socket_t)(uintptr_t)arg;
    while (g_running) {
        message_t msg;
        message_receive_result_t result = message_receive(sock, &msg, 1000);
        if (result == MESSAGE_RECEIVE_IDLE || result == MESSAGE_RECEIVE_INVALID) continue;
        if (result == MESSAGE_RECEIVE_ERROR) break;

        char from_id[UUID_STR_LEN + 1] = {0};
        peer_lock();
        peer_t* p = peer_find_by_sock(sock);
        if (p && p->connected) {
            p->last_seen_ms = now_ms();
            memcpy(from_id, p->node_id, sizeof(from_id));
        }
        peer_unlock();

        if (!from_id[0]) break;
        if (strcmp(msg.msg_id, "IDENT") != 0) push_event(&msg, from_id);
    }

    close_peer_socket(sock);
    pthread_mutex_lock(&g_event_lock);
    if (--g_handler_count == 0) pthread_cond_signal(&g_handlers_done);
    pthread_mutex_unlock(&g_event_lock);
    return NULL;
}

typedef struct {
    char node_id[UUID_STR_LEN + 1];
    char addr[INET6_ADDRSTRLEN];
    int port;
} reconnect_target_t;

static void* connector_thread(void* arg) {
    (void)arg;
    while (g_running) {
        reconnect_target_t targets[MAX_PEERS];
        int ntargets = 0;

        peer_lock();
        uint64_t now = now_ms();
        for (int i = 0; ntargets < MAX_PEERS; i++) {
            peer_t* p = peer_get(i);
            if (!p) break;
            if (p->connected || !p->addr[0] || p->port == 0 ||
                strcmp(p->node_id, g_node_id) == 0) continue;
            if (p->last_connect_attempt_ms && now >= p->last_connect_attempt_ms &&
                now - p->last_connect_attempt_ms < RECONNECT_INTERVAL_MS) continue;

            reconnect_target_t* target = &targets[ntargets++];
            memcpy(target->node_id, p->node_id, sizeof(target->node_id));
            memcpy(target->addr, p->addr, sizeof(target->addr));
            target->port = p->port;
            p->last_connect_attempt_ms = now;
        }
        peer_unlock();

        for (int i = 0; i < ntargets && g_running; i++) {
            const reconnect_target_t* target = &targets[i];
            if (peer_is_connected(target->node_id)) continue;
            net_socket_t sock = peer_connect_to(target->addr, target->port);
            if (sock == INVALID_NET_SOCKET) continue;

            message_t ident;
            if (!g_running || send_identity(sock) != 0 || !receive_identity(sock, &ident) ||
                strcmp(ident.sender_id, target->node_id) != 0) {
                net_close(sock);
                continue;
            }
            start_peer_handler(&ident, sock, true);
        }

        for (int i = 0; i < 5 && g_running; i++) msleep(100);
    }
    return NULL;
}

static int run_app(bool wiped) {
    g_running = true;
    bool listener_started = pthread_create(&g_listener_thread, NULL, listener_thread, NULL) == 0;
    bool connector_started = listener_started &&
                             pthread_create(&g_connector_thread, NULL, connector_thread, NULL) == 0;
    bool started = connector_started && discovery_start() == 0;
    if (!started) g_running = false;

    tui_set_status(&g_tui, "Meshtalk started");
    if (wiped) tui_add_message(&g_tui, NULL, "All data wiped. Restarted fresh.");
    tui_add_message(&g_tui, NULL, "--- Meshtalk v1.0 ---");
    tui_add_message(&g_tui, NULL, "Type /help for commands");
    tui_add_message(&g_tui, NULL, "  /nick <name>  /join <room>  /msg <user> <text>");
    tui_add_message(&g_tui, NULL, "  /create, /leave, /users, /history, /ping, /quit");

    uint64_t last_ping = now_ms();
    while (g_running && !g_interrupted) {
        char input[MAX_LINE_LEN];
        int n = tui_get_input(&g_tui, input, sizeof(input));
        if (n > 0) process_command(input);
        if (!g_running) break;

        msg_event_t* e;
        while ((e = pop_event()) != NULL) {
            process_message(&e->msg, e->from_id);
            free(e);
        }

        char* users = build_user_list();
        tui_update_users(&g_tui, users, connected_peer_count() + 1);
        tui_draw(&g_tui);

        uint64_t now = now_ms();
        if (now < last_ping || now - last_ping >= PING_INTERVAL_MS) {
            broadcast_ping();
            last_ping = now;
        }
        peer_check_timeouts();
        msleep(20);
    }

    g_running = false;
    tui_set_status(&g_tui, "Shutting down...");
    discovery_cleanup();
    if (listener_started) pthread_join(g_listener_thread, NULL);
    if (connector_started) pthread_join(g_connector_thread, NULL);
    peer_disconnect_all();
    pthread_mutex_lock(&g_event_lock);
    while (g_handler_count > 0) pthread_cond_wait(&g_handlers_done, &g_event_lock);
    pthread_mutex_unlock(&g_event_lock);

    msg_event_t* e;
    while ((e = pop_event()) != NULL) free(e);
    app_cleanup();

    if (!started) fprintf(stderr, "Failed to start Meshtalk network workers\n");
    return started ? 0 : 1;
}

int main(void) {
    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);

    bool wiped = false;
    do {
        g_wipe_requested = false;
        if (app_init() != 0) {
            fprintf(stderr, "Failed to initialize application\n");
            return 1;
        }
        if (run_app(wiped) != 0) return 1;
        wiped = g_wipe_requested;
        if (wiped && storage_wipe_all() != 0) {
            fprintf(stderr, "Could not wipe all Meshtalk data\n");
            return 1;
        }
    } while (wiped && !g_interrupted);
    return 0;
}
