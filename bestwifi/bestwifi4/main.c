#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in_systm.h> // Wichtig für FreeBSD vor ip.h
#include <netinet/in.h>
#include <netinet/ip.h>       // Muss vor ip_icmp.h stehen
#include <netinet/ip_icmp.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <sys/ioctl.h>

#if defined(__FreeBSD__)
#include <net80211/ieee80211_ioctl.h>
#else
#include <net/ieee80211_if.h>
#endif

#ifndef SIOCSIEEE80211
#define SIOCSIEEE80211 SIOCS80211
#endif

#define INTERFACE "wlan0"
#define TARGET_IP "8.8.8.8"

typedef struct ConfigNode {
    int tx_power;
    int bgscan;
    int avg_latency;
    int count; // Wie oft wurde diese Config getestet?
    struct ConfigNode *next;
} ConfigNode;

ConfigNode *head = NULL;

/* Sucht Config in Liste oder erstellt neue; aktualisiert den gleitenden Durchschnitt */
void update_learning_list(int tx, int bg, int new_lat) {
    ConfigNode *curr = head;
    while (curr) {
        if (curr->tx_power == tx && curr->bgscan == bg) {
            // Gleitender Durchschnitt: (alt * n + neu) / (n + 1)
            curr->avg_latency = (curr->avg_latency * curr->count + new_lat) / (curr->count + 1);
            curr->count++;
            return;
        }
        curr = curr->next;
    }

    // Nicht gefunden? Neu anlegen
    ConfigNode *new_node = malloc(sizeof(ConfigNode));
    new_node->tx_power = tx;
    new_node->bgscan = bg;
    new_node->avg_latency = new_lat;
    new_node->count = 1;
    new_node->next = head;
    head = new_node;
}

ConfigNode* get_best_config() {
    if (!head) return NULL;
    ConfigNode *best = head;
    ConfigNode *curr = head;
    while (curr) {
        if (curr->avg_latency < best->avg_latency) best = curr;
        curr = curr->next;
    }
    return best;
}

unsigned short in_cksum(unsigned short *addr, int len) {
    int sum = 0;
    unsigned short answer = 0;
    while (len > 1) {
        sum += *addr++;
        len -= 2;
    }
    if (len == 1) {
        *(unsigned char *)&answer = *(unsigned char *)addr;
        sum += answer;
    }
    sum = (sum >> 16) + (sum & 0xffff);
    sum += (sum >> 16);
    return ~sum;
}

void apply_params(int s, int tx, int bg) {
    struct ieee80211req ireq;
    memset(&ireq, 0, sizeof(ireq));
    strncpy(ireq.i_name, INTERFACE, sizeof(ireq.i_name) - 1);

#ifdef IEEE80211_IOC_TXPOWER
    ireq.i_type = IEEE80211_IOC_TXPOWER;
    ireq.i_val = tx;
    ioctl(s, SIOCSIEEE80211, &ireq);
#endif
#ifdef IEEE80211_IOC_BGSCAN
    ireq.i_type = IEEE80211_IOC_BGSCAN;
    ireq.i_val = bg;
    ioctl(s, SIOCSIEEE80211, &ireq);
#endif
}

int main() {
    int raw_sock, wlan_sock;
    struct sockaddr_in dest;
    struct icmp icp;
    struct timeval tv_start, tv_end, timeout;
    char buf[1024];
    
    int current_tx = 30;
    int current_bg = 0;

    raw_sock = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    wlan_sock = socket(AF_INET, SOCK_DGRAM, 0);
    
    if (raw_sock < 0) {
        perror("Socket Error (root?)");
        return 1;
    }

    timeout.tv_sec = 1;
    timeout.tv_usec = 0;
    setsockopt(raw_sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    dest.sin_family = AF_INET;
    dest.sin_addr.s_addr = inet_addr(TARGET_IP);

    printf("--- Lernender Optimierer gestartet ---\n");

    while (1) {
        memset(&icp, 0, sizeof(icp));
        icp.icmp_type = ICMP_ECHO;
        icp.icmp_id = getpid();
        icp.icmp_cksum = in_cksum((unsigned short *)&icp, sizeof(icp));

        gettimeofday(&tv_start, NULL);
        sendto(raw_sock, &icp, sizeof(icp), 0, (struct sockaddr *)&dest, sizeof(dest));

        if (recvfrom(raw_sock, buf, sizeof(buf), 0, NULL, NULL) > 0) {
            gettimeofday(&tv_end, NULL);
            int ms = (int)((tv_end.tv_sec - tv_start.tv_sec) * 1000 + 
                          (tv_end.tv_usec - tv_start.tv_usec) / 1000);
            
            update_learning_list(current_tx, current_bg, ms);
            ConfigNode *best = get_best_config();

            printf("Aktuell: %dms | Beste Config: TX=%d (Avg: %dms)\n", 
                    ms, best->tx_power, best->avg_latency);

            // Strategie: Wenn schlechter als der beste Durchschnitt, wechsle Parameter
            if (ms > best->avg_latency + 10) { 
                current_tx = best->tx_power;
                current_bg = best->bgscan;
                printf("   -> Rückfall auf Best-Config\n");
            } else {
                // Exploration: Versuche neue Werte (TX Power variieren)
                current_tx = (current_tx >= 60) ? 20 : current_tx + 5;
                printf("   -> Probiere neuen Wert: TX=%d\n", current_tx);
            }
            apply_params(wlan_sock, current_tx, current_bg);

        } else {
            printf("!!! Paketverlust - Notfall-Profil aktiv\n");
            current_tx = 60; current_bg = 1;
            apply_params(wlan_sock, current_tx, current_bg);
        }
        sleep(2);
    }
    return 0;
}
