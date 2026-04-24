// wifiai.c
#define __BSD_VISIBLE 1
#define _POSIX_C_SOURCE 200809L

/* 1. Basis-Systemtypen (Muss an erster Stelle stehen) */
#include <sys/param.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <sys/wait.h>

/* 2. Netzwerk-Basis (Reihenfolge ist unter BSD kritisch) */
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/ip.h>        /* muss vor ip_icmp.h auf BSD */
#include <netinet/ip_icmp.h>
#include <arpa/inet.h>

/* 3. WLAN-Spezifisches (net80211) */
#include <net80211/ieee80211_ioctl.h>

/* 4. Standard C-Libraries */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <math.h>
#include <time.h>
#include <signal.h>
#include <stdint.h>

/* --- KONFIGURATION --- */
typedef struct {
    const char *iface;
    const char *target_ip;
    int tx_min;
    int tx_max;
    int ping_samples;
    int dwell_time;
    double ucb_c;
} Config_t;

static const Config_t Config = {
    .iface = "wlan0",
    .target_ip = "8.8.8.8",
    .tx_min = 10,
    .tx_max = 30,
    .ping_samples = 5,
    .dwell_time = 8,
    .ucb_c = 1.2
};

typedef struct {
    int tx_power;
    double score_avg;
    int pull_count;
} Action;

static Action *actions = NULL;
static int n_actions = 0;
static int total_pulls = 0;
static volatile int keep_running = 1;

/* --- UTILS --- */
static void handle_sigint(int sig) { (void)sig; keep_running = 0; }

/* portable checksum */
unsigned short checksum(void *b, int len) {
    uint16_t *buf = (uint16_t *)b;
    unsigned int sum = 0;
    while (len > 1) {
        sum += *buf++;
        len -= 2;
    }
    if (len == 1) {
        sum += *(uint8_t *)buf;
    }
    sum = (sum >> 16) + (sum & 0xFFFF);
    sum += (sum >> 16);
    return (unsigned short)~sum;
}

/* --- NETZWERK-MESSUNG --- */
int measure_rtt(int fd, struct sockaddr_in *dst) {
    struct icmp pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.icmp_type = ICMP_ECHO;
    pkt.icmp_code = 0;
    pkt.icmp_id = htons((uint16_t)(getpid() & 0xFFFF));
    pkt.icmp_seq = htons((uint16_t)(total_pulls & 0xFFFF));
    pkt.icmp_cksum = 0;
    pkt.icmp_cksum = checksum(&pkt, sizeof(pkt));

    struct timeval t_start, t_end;
    if (gettimeofday(&t_start, NULL) != 0) return -1;

    ssize_t sent = sendto(fd, &pkt, sizeof(pkt), 0, (struct sockaddr *)dst, sizeof(*dst));
    if (sent <= 0) return -1;

    char buf[1500];
    struct timeval tv_timeout = {1, 0}; /* 1 Sekunde */
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv_timeout, sizeof(tv_timeout)) != 0) {
        /* best-effort, aber nicht fatal */
    }

    if (recvfrom(fd, buf, sizeof(buf), 0, NULL, NULL) <= 0) return -1;

    if (gettimeofday(&t_end, NULL) != 0) return -1;
    return (int)((t_end.tv_sec - t_start.tv_sec) * 1000 + (t_end.tv_usec - t_start.tv_usec) / 1000);
}

/* --- HARDWARE-STEUERUNG --- */
int apply_tx_power(int dbm) {
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) return -1;

    struct ieee80211req ireq;
    memset(&ireq, 0, sizeof(ireq));
    /* IFNAMSIZ ist in net/if.h definiert */
    strncpy(ireq.i_name, Config.iface, IFNAMSIZ - 1);
    ireq.i_name[IFNAMSIZ - 1] = '\0';

    /* Setze TX Power falls unterstützt */
#ifdef IEEE80211_IOC_TXPOWER
    ireq.i_type = IEEE80211_IOC_TXPOWER;
    ireq.i_val = dbm;
    /* SIOCS80211 ist das übliche ioctl auf FreeBSD */
#ifdef SIOCS80211
    if (ioctl(sock, SIOCS80211, &ireq) == 0) {
        close(sock);
        return 0;
    }
#endif
    /* Manche Systeme definieren SIOCSIEEE80211 */
#ifdef SIOCSIEEE80211
    if (ioctl(sock, SIOCSIEEE80211, &ireq) == 0) {
        close(sock);
        return 0;
    }
#endif
#endif

    /* Fallback: ifconfig-Aufruf (treiberabhängig) */
    {
        char cmd[256];
        /* Viele FreeBSD-Treiber unterstützen: ifconfig <if> txpower <value> */
        snprintf(cmd, sizeof(cmd), "ifconfig %s txpower %d >/dev/null 2>&1", Config.iface, dbm);
        int rc = system(cmd);
        if (rc != -1 && WIFEXITED(rc) && WEXITSTATUS(rc) == 0) {
            close(sock);
            return 0;
        }
    }

    close(sock);
    return -1;
}

/* --- KI-LOGIK (UCB1) --- */
int decide_next_action() {
    int best_idx = 0;
    double max_ub = -INFINITY;

    for (int i = 0; i < n_actions; i++) {
        if (actions[i].pull_count == 0) return i;
        double bonus = Config.ucb_c * sqrt(log((double)(total_pulls + 1)) / (double)actions[i].pull_count);
        double ub = actions[i].score_avg + bonus;
        if (ub > max_ub) { max_ub = ub; best_idx = i; }
    }
    return best_idx;
}

/* --- UI --- */
void print_dashboard(int current_tx, int rtt, double loss) {
    printf("\033[H\033[J"); /* Terminal Screen löschen */
    printf("=== FreeBSD WiFi AI Optimizer ===\n");
    printf("Target: %s | Interface: %s\n", Config.target_ip, Config.iface);
    printf("Status: RTT=%dms, Loss=%.1f%%\n", rtt, loss * 100.0);
    printf("--------------------------------------------\n");
    printf("TX Power | Avg Score | Progress\n");
    for (int i = 0; i < n_actions; i++) {
        printf("%2d dBm   | %9.2f | ", actions[i].tx_power, actions[i].score_avg);
        int bar = (int)(actions[i].score_avg / 15.0);
        for (int j = 0; j < bar && j < 20; j++) printf("█");
        if (actions[i].tx_power == current_tx) printf(" <--");
        printf("\n");
    }
    printf("--------------------------------------------\n");
    printf("Total Samples: %d | Ctrl+C zum Beenden\n", total_pulls);
}

/* --- MAIN LOOP --- */
int main(void) {
    signal(SIGINT, handle_sigint);
    srand((unsigned)time(NULL));

    n_actions = (Config.tx_max - Config.tx_min) + 1;
    actions = calloc((size_t)n_actions, sizeof(Action));
    if (!actions) {
        fprintf(stderr, "Speicherfehler\n");
        return 1;
    }
    for (int i = 0; i < n_actions; i++) actions[i].tx_power = Config.tx_min + i;

    int raw_fd = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    if (raw_fd < 0) {
        perror("Socket Fehler (Root-Rechte?)");
        free(actions);
        return 1;
    }

    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    if (inet_aton(Config.target_ip, &dst.sin_addr) == 0) {
        fprintf(stderr, "Ungültige IP-Adresse\n");
        close(raw_fd);
        free(actions);
        return 1;
    }

    int current_idx = n_actions / 2;
    time_t last_swap = 0;

    while (keep_running) {
        int rtt_sum = 0, got = 0;
        for (int i = 0; i < Config.ping_samples; i++) {
            int r = measure_rtt(raw_fd, &dst);
            if (r >= 0) { rtt_sum += r; got++; }
            usleep(100000); /* 100ms Pause zwischen Pings */
        }

        double loss = (double)(Config.ping_samples - got) / (double)Config.ping_samples;
        int avg_rtt = got > 0 ? rtt_sum / got : 1000;

        /* Reward: Je schneller und stabiler, desto höher */
        double reward = (1000.0 / (avg_rtt + 1.0)) + ((1.0 - loss) * 500.0);

        actions[current_idx].pull_count++;
        total_pulls++;
        actions[current_idx].score_avg += (reward - actions[current_idx].score_avg) / (double)actions[current_idx].pull_count;

        int next_idx = decide_next_action();
        if (next_idx != current_idx && (time(NULL) - last_swap) > Config.dwell_time) {
            if (apply_tx_power(actions[next_idx].tx_power) == 0) {
                current_idx = next_idx;
                last_swap = time(NULL);
            } else {
                fprintf(stderr, "[WARN] TX-Änderung auf %d dBm fehlgeschlagen\n", actions[next_idx].tx_power);
            }
        }
        print_dashboard(actions[current_idx].tx_power, avg_rtt, loss);
        sleep(1);
    }

    printf("\nClean up...\n");
    free(actions);
    close(raw_fd);
    return 0;
}
