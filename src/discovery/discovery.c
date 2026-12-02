#include "discovery.h"
#include "../peer/peer.h"
#include "../net/net.h"
#include <stdatomic.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

static net_socket_t g_disc_sock = INVALID_NET_SOCKET;
static char g_node_id[UUID_STR_LEN + 1];
static char g_username[MAX_USERNAME_LEN + 1];
static int g_tcp_port;
static pthread_mutex_t g_username_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_bool g_running = false;
static pthread_t g_thread;
static pthread_t g_listener_thread;

#define DISCOVERY_PACKET_SIZE 256

void discovery_set_username(const char* username) {
    pthread_mutex_lock(&g_username_lock);
    snprintf(g_username, sizeof(g_username), "%s", username);
    pthread_mutex_unlock(&g_username_lock);
}

int discovery_init(net_socket_t* udp_sock, const char* node_id, const char* username, int tcp_port) {
    strncpy(g_node_id, node_id, UUID_STR_LEN);
    g_node_id[UUID_STR_LEN] = '\0';
    discovery_set_username(username);
    g_tcp_port = tcp_port;

    net_socket_t sock;
    if (net_udp_listen_socket(DISCOVERY_PORT, &sock) != 0) return -1;

    int broadcast = 1;
    if (setsockopt(sock, SOL_SOCKET, SO_BROADCAST, (const char*)&broadcast, sizeof(broadcast)) != 0) {
        net_close(sock);
        return -1;
    }

    g_disc_sock = sock;
    *udp_sock = sock;
    return 0;
}

void discovery_cleanup(void) {
    discovery_stop();
    if (g_disc_sock != INVALID_NET_SOCKET) {
        net_close(g_disc_sock);
        g_disc_sock = INVALID_NET_SOCKET;
    }
}

static int send_discovery_packet(const char* command, const char* addr) {
    char buf[DISCOVERY_PACKET_SIZE];
    pthread_mutex_lock(&g_username_lock);
    int len = snprintf(buf, sizeof(buf), "%s\n%s\n%d\n%s\n",
                       command, g_username, g_tcp_port, g_node_id);
    pthread_mutex_unlock(&g_username_lock);
    if (len < 0 || (size_t)len >= sizeof(buf)) return -1;
    return net_udp_send(g_disc_sock, buf, (size_t)len, addr, DISCOVERY_PORT) == len ? 0 : -1;
}

static void* discovery_broadcast_thread(void* arg) {
    (void)arg;
    while (g_running) {
        send_discovery_packet("DISCOVER", "255.255.255.255");
        for (int elapsed = 0; elapsed < DISCOVERY_INTERVAL_MS && g_running; elapsed += 100) {
            msleep(100);
        }
    }
    return NULL;
}

static void* discovery_listener_thread(void* arg) {
    (void)arg;
    char buf[DISCOVERY_PACKET_SIZE];
    char from_addr[INET_ADDRSTRLEN];

    while (g_running) {
        int n = net_udp_recv(g_disc_sock, buf, sizeof(buf), from_addr, NULL, 100);
        if (n > 0) {
            discovery_process_packet(buf, n, from_addr);
        }
    }
    return NULL;
}

int discovery_start(void) {
    if (g_running) return 0;
    if (g_disc_sock == INVALID_NET_SOCKET) return -1;
    g_running = true;
    if (pthread_create(&g_thread, NULL, discovery_broadcast_thread, NULL) != 0) {
        g_running = false;
        return -1;
    }
    if (pthread_create(&g_listener_thread, NULL, discovery_listener_thread, NULL) != 0) {
        g_running = false;
        pthread_join(g_thread, NULL);
        return -1;
    }
    return 0;
}

void discovery_stop(void) {
    if (!g_running) return;
    g_running = false;
    pthread_join(g_thread, NULL);
    pthread_join(g_listener_thread, NULL);
}

int discovery_send_broadcast(void) {
    int discover = send_discovery_packet("DISCOVER", "255.255.255.255");
    int here = send_discovery_packet("HERE", "255.255.255.255");
    return discover == 0 && here == 0 ? 0 : -1;
}

static char* split_line(char* line) {
    char* newline = strchr(line, '\n');
    if (!newline) return NULL;
    *newline = '\0';
    return newline + 1;
}

int discovery_process_packet(const char* data, int len, const char* from_addr) {
    char packet[DISCOVERY_PACKET_SIZE];
    if (!data || !from_addr || len <= 0 || (size_t)len >= sizeof(packet)) return -1;
    if (memchr(data, '\0', (size_t)len)) return -1;
    memcpy(packet, data, (size_t)len);
    packet[len] = '\0';

    char* username = split_line(packet);
    if (!username) return -1;
    char* port_text = split_line(username);
    if (!port_text || strlen(username) > MAX_USERNAME_LEN) return -1;
    char* node_id = split_line(port_text);
    if (!node_id) return -1;
    char* rest = split_line(node_id);
    if (!*node_id || strlen(node_id) > UUID_STR_LEN || (rest && *rest)) return -1;

    char* port_end;
    long port = strtol(port_text, &port_end, 10);
    if (*port_end || port < 1 || port > UINT16_MAX) return -1;
    bool discover = strcmp(packet, "DISCOVER") == 0;
    if (!discover && strcmp(packet, "HERE") != 0) return -1;
    if (strcmp(node_id, g_node_id) == 0) return 0;

    if (discover) send_discovery_packet("HERE", from_addr);
    return peer_add(node_id, username, from_addr, (int)port);
}
