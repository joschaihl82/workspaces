#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in_systm.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/ip_icmp.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <time.h>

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

/* Hyperparameter */
float alpha = 0.5;           // Initiale Learning Rate
float epsilon = 0.4;         // Initiale Exploration Rate
#define ALPHA_DECAY 0.98     // Faktor, um den Alpha pro Schritt sinkt
#define EPS_DECAY 0.99       // Faktor, um den Epsilon pro Schritt sinkt
#define MIN_ALPHA 0.05
#define MIN_EPS 0.05

#define TX_MIN 10
#define TX_MAX 60

typedef struct ConfigNode {
    int tx_power;
    float estimated_latency;
    struct ConfigNode *next;
} ConfigNode;

ConfigNode *head = NULL;

void update_weights(int tx, int actual_lat) {
    ConfigNode *curr = head;
    while (curr) {
        if (curr->tx_power == tx) {
            // Update-Regel mit dynamischem Alpha (Temporal Difference Learning Stil)
            curr->estimated_latency = ((1.0 - alpha) * curr->estimated_latency) + (alpha * actual_lat);
            return;
        }
        curr = curr->next;
    }
    ConfigNode *new_node = malloc(sizeof(ConfigNode));
    new_node->tx_power = tx;
    new_node->estimated_latency = (float)actual_lat;
    new_node->next = head;
    head = new_node;
}

ConfigNode* get_best_config() {
    if (!head) return NULL;
    ConfigNode *best = head;
    ConfigNode *curr = head;
    while (curr) {
        if (curr->estimated_latency < best->estimated_latency) best = curr;
        curr = curr->next;
    }
    return best;
}

unsigned short in_cksum(unsigned short *addr, int len) {
    int sum = 0;
    unsigned short answer = 0;
    while (len > 1) { sum += *addr++; len -= 2; }
    if (len == 1) { *(unsigned char *)&answer = *(unsigned char *)addr; sum += answer; }
    sum = (sum >> 16) + (sum & 0xffff); sum += (sum >> 16);
    return ~sum;
}

int main() {
    int raw_sock, wlan_sock;
    struct sockaddr_in dest;
    struct icmp icp;
    struct timeval tv_start, tv_end, timeout;
    char buf[1024];
    int current_tx = 30;

    raw_sock = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    wlan_sock = socket(AF_INET, SOCK_DGRAM, 0);
    
    timeout.tv_sec = 1; timeout.tv_usec = 0;
    setsockopt(raw_sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    dest.sin_family = AF_INET;
    dest.sin_addr.s_addr = inet_addr(TARGET_IP);
    srand(time(NULL));

    printf("--- AI-WLAN-Optimizer: Training gestartet ---\n");

    while (1) {
        memset(&icp, 0, sizeof(icp));
        icp.icmp_type = ICMP_ECHO;
        icp.icmp_id = getpid();
        icp.icmp_cksum = in_cksum((unsigned short *)&icp, sizeof(icp));

        gettimeofday(&tv_start, NULL);
        sendto(raw_sock, &icp, sizeof(icp), 0, (struct sockaddr *)&dest, sizeof(dest));

        if (recvfrom(raw_sock, buf, sizeof(buf), 0, NULL, NULL) > 0) {
            gettimeofday(&tv_end, NULL);
            int ms = (int)((tv_end.tv_sec - tv_start.tv_sec) * 1000 + (tv_end.tv_usec - tv_start.tv_usec) / 1000);
            
            update_weights(current_tx, ms);
            ConfigNode *best = get_best_config();

            float r = (float)rand() / (float)RAND_MAX;
            if (r < epsilon) {
                current_tx = TX_MIN + (rand() % (TX_MAX - TX_MIN));
                printf("[EXPLORE] Random TX: %d (Eps: %.2f)\n", current_tx, epsilon);
            } else {
                current_tx = best->tx_power;
                printf("[EXPLOIT] Best TX: %d (Est: %.1fms, Alpha: %.2f)\n", 
                        current_tx, best->estimated_latency, alpha);
            }

            // Anwendung am Interface
            struct ieee80211req ireq;
            memset(&ireq, 0, sizeof(ireq));
            strncpy(ireq.i_name, INTERFACE, sizeof(ireq.i_name) - 1);
            ireq.i_type = IEEE80211_IOC_TXPOWER;
            ireq.i_val = current_tx;
            ioctl(wlan_sock, SIOCSIEEE80211, &ireq);

            // DECAY Logik
            if (alpha > MIN_ALPHA) alpha *= ALPHA_DECAY;
            if (epsilon > MIN_EPS) epsilon *= EPS_DECAY;

        } else {
            printf("[TIMEOUT] Erhöhe Alpha für Re-Learning...\n");
            alpha = 0.5; // Bei Verbindungsabbruch: Lernrate wieder hoch!
        }
        sleep(2);
    }
    return 0;
}
