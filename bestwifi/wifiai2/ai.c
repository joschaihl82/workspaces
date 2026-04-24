// ai_freebsd_fixed.c
// FreeBSD-adapted UCB-like TX optimizer (ping median + safe tx change attempts)
// Compile: gcc -Wall -O2 -o ai ai_freebsd_fixed.c
// Run as root: ./ai

#define _POSIX_C_SOURCE 200809L
#include <sys/param.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <sys/wait.h>

#include <net/if.h>
#include <sys/stdint.h>
#include <netinet/in.h>
#include <netinet/ip.h>        /* must come before ip_icmp on BSD */
#include <netinet/ip_icmp.h>
#include <arpa/inet.h>

#include <net80211/ieee80211_ioctl.h> /* FreeBSD net80211 (if available) */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <signal.h>
#include <math.h>

#define INTERFACE "wlan0"
#define TARGET_IP "8.8.8.8"

#define TX_MIN 10
#define TX_MAX 60
#define ACTION_STEP 1
#define N_ACTIONS ((TX_MAX - TX_MIN) / ACTION_STEP + 1)

#define PING_SAMPLES 5
#define PING_TIMEOUT_MS 1000
#define DWELL_SECONDS 10
#define STATE_FILE "/var/tmp/tx_ucb_state_freebsd.txt"
#define UCB_C 1.0

typedef struct {
    int tx_power;
    double value;
    int count;
} Action;

static Action actions[N_ACTIONS];
static int total_count = 0;
static volatile int keep_running = 1;

static void handle_sigint(int sig) { (void)sig; keep_running = 0; }

/* checksum for ICMP */
unsigned short in_cksum(unsigned short *addr, int len) {
    int sum = 0;
    unsigned short answer = 0;
    while (len > 1) { sum += *addr++; len -= 2; }
    if (len == 1) { *(unsigned char *)&answer = *(unsigned char *)addr; sum += answer; }
    sum = (sum >> 16) + (sum & 0xffff); sum += (sum >> 16);
    return ~sum;
}

/* send one ICMP echo and measure RTT in ms; returns -1 on timeout/error */
int ping_once(int raw_sock, struct sockaddr_in *dest, int timeout_ms) {
    struct icmp icp;
    char recvbuf[1500];
    struct timeval t0, t1;
    memset(&icp, 0, sizeof(icp));
    icp.icmp_type = ICMP_ECHO;
    icp.icmp_id = getpid() & 0xffff;
    icp.icmp_seq = rand() & 0xffff;
    icp.icmp_cksum = in_cksum((unsigned short *)&icp, sizeof(icp));

    gettimeofday(&t0, NULL);
    ssize_t sent = sendto(raw_sock, &icp, sizeof(icp), 0, (struct sockaddr *)dest, sizeof(*dest));
    if (sent <= 0) return -1;

    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    setsockopt(raw_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    if (recvfrom(raw_sock, recvbuf, sizeof(recvbuf), 0, NULL, NULL) <= 0) {
        return -1;
    }
    gettimeofday(&t1, NULL);
    int ms = (int)((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_usec - t0.tv_usec) / 1000);
    return ms;
}

/* median helper */
int median_int(int *arr, int n) {
    if (n <= 0) return -1;
    int *tmp = malloc(n * sizeof(int));
    if (!tmp) return arr[0];
    memcpy(tmp, arr, n * sizeof(int));
    for (int i = 0; i < n - 1; ++i)
        for (int j = i + 1; j < n; ++j)
            if (tmp[j] < tmp[i]) { int t = tmp[i]; tmp[i] = tmp[j]; tmp[j] = t; }
    int m = tmp[n / 2];
    free(tmp);
    return m;
}

/* state persistence */
void load_state(void) {
    FILE *f = fopen(STATE_FILE, "r");
    if (!f) {
        for (int i = 0; i < N_ACTIONS; ++i) {
            actions[i].tx_power = TX_MIN + i * ACTION_STEP;
            actions[i].value = 0.0;
            actions[i].count = 0;
        }
        total_count = 0;
        return;
    }
    total_count = 0;
    for (int i = 0; i < N_ACTIONS; ++i) {
        if (fscanf(f, "%d %lf %d\n", &actions[i].tx_power, &actions[i].value, &actions[i].count) != 3) {
            for (int j = i; j < N_ACTIONS; ++j) {
                actions[j].tx_power = TX_MIN + j * ACTION_STEP;
                actions[j].value = 0.0;
                actions[j].count = 0;
            }
            break;
        }
        total_count += actions[i].count;
    }
    fclose(f);
}

void save_state(void) {
    FILE *f = fopen(STATE_FILE, "w");
    if (!f) return;
    for (int i = 0; i < N_ACTIONS; ++i) {
        fprintf(f, "%d %.6f %d\n", actions[i].tx_power, actions[i].value, actions[i].count);
    }
    fclose(f);
}

/* UCB selection */
int select_ucb(void) {
    for (int i = 0; i < N_ACTIONS; ++i) {
        if (actions[i].count == 0) return i;
    }
    int best = 0;
    double best_score = -INFINITY;
    for (int i = 0; i < N_ACTIONS; ++i) {
        double avg = actions[i].value;
        double bonus = UCB_C * sqrt(log((double)(total_count + 1)) / (double)actions[i].count);
        double score = avg + bonus;
        if (score > best_score) { best_score = score; best = i; }
    }
    return best;
}

/* Attempt to set TX power via FreeBSD ieee80211 ioctl (best-effort).
   Many drivers may not support setting TX power this way; check driver docs.
   Returns 0 on success, -1 on failure. */
int apply_tx_freebsd(int sockfd, const char *ifname, int tx_dbm) {
#if defined(__FreeBSD__)
    /* Try net80211 ioctl if available */
#ifdef IEEE80211_IOC_TXPOWER
    struct ieee80211req ireq;
    memset(&ireq, 0, sizeof(ireq));
    strncpy(ireq.i_name, ifname, sizeof(ireq.i_name) - 1);
    ireq.i_type = IEEE80211_IOC_TXPOWER;
    ireq.i_val = tx_dbm;
    if (ioctl(sockfd, SIOCS80211, &ireq) == 0) return 0;
    /* Some systems may define SIOCSIEEE80211 instead */
#ifdef SIOCSIEEE80211
    if (ioctl(sockfd, SIOCSIEEE80211, &ireq) == 0) return 0;
#endif
#endif
    /* Fallback: try ifconfig command (driver-dependent syntax) */
    {
        char cmd[256];
        /* Many FreeBSD drivers accept: ifconfig <if> txpower <value> */
        snprintf(cmd, sizeof(cmd), "ifconfig %s txpower %d >/dev/null 2>&1", ifname, tx_dbm);
        int rc = system(cmd);
        if (rc != -1 && WIFEXITED(rc) && WEXITSTATUS(rc) == 0) return 0;
    }
    return -1;
#else
    (void)sockfd; (void)ifname; (void)tx_dbm;
    return -1;
#endif
}

/* Read RSSI via net80211 ioctl if available. Returns 0 on success, -1 on failure.
   Note: parsing station stats is driver-specific; this is a best-effort stub. */
int read_rssi_freebsd(const char *ifname, int *rssi_out) {
#if defined(__FreeBSD__)
    /* Many drivers do not expose a simple RSSI via ioctl; return -1 to indicate unavailable */
    (void)ifname; (void)rssi_out;
    return -1;
#else
    (void)ifname; (void)rssi_out;
    return -1;
#endif
}

int main(void) {
    srand((unsigned)time(NULL));
    signal(SIGINT, handle_sigint);
    load_state();

    int raw_sock = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    if (raw_sock < 0) {
        perror("socket(raw)");
        return 1;
    }

    int ctrl_sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (ctrl_sock < 0) {
        perror("socket(ctrl)");
        close(raw_sock);
        return 1;
    }

    struct sockaddr_in dest;
    memset(&dest, 0, sizeof(dest));
    dest.sin_family = AF_INET;
    if (inet_aton(TARGET_IP, &dest.sin_addr) == 0) {
        fprintf(stderr, "Invalid target IP\n");
        close(raw_sock);
        close(ctrl_sock);
        return 1;
    }

    int current_idx = (N_ACTIONS - 1) / 2;
    time_t last_change = 0;

    printf("--- FreeBSD AI WLAN Optimizer gestartet (iface=%s target=%s) ---\n", INTERFACE, TARGET_IP);

    while (keep_running) {
        int samples[PING_SAMPLES];
        int got = 0;
        int lost = 0;
        for (int i = 0; i < PING_SAMPLES; ++i) {
            int r = ping_once(raw_sock, &dest, PING_TIMEOUT_MS);
            if (r >= 0) samples[got++] = r;
            else lost++;
            usleep(150000);
        }
        if (got == 0) {
            fprintf(stderr, "[WARN] Keine Ping-Antworten (lost=%d). Warte kurz.\n", lost);
            sleep(2);
            continue;
        }
        int med = median_int(samples, got);
        double loss_rate = (double)lost / (double)PING_SAMPLES;

        int rssi = 0;
        if (read_rssi_freebsd(INTERFACE, &rssi) != 0) {
            rssi = 0; /* not available */
        }

        /* Reward: combine latency and loss (RSSI optional) */
        double w_latency = 0.8, w_loss = 0.2, w_rssi = 0.0;
        double r_latency = 10000.0 / (1.0 + (double)med);
        double r_loss = 1.0 - loss_rate;
        double r_rssi = 0.0;
        if (rssi != 0) {
            double clipped = rssi;
            if (clipped < -100) clipped = -100;
            if (clipped > -30) clipped = -30;
            r_rssi = (clipped + 100.0) / 70.0;
            w_rssi = 0.1;
            r_rssi *= 1000.0;
        }
        double reward = w_latency * r_latency + w_loss * r_loss * 1000.0 + w_rssi * r_rssi;

        /* UCB selection and update */
        int idx = select_ucb();
        total_count++;
        actions[idx].count++;
        actions[idx].value += (reward - actions[idx].value) / (double)actions[idx].count;

        int chosen_tx = actions[idx].tx_power;
        if (idx != current_idx && (time(NULL) - last_change) >= DWELL_SECONDS) {
            if (apply_tx_freebsd(ctrl_sock, INTERFACE, chosen_tx) == 0) {
                current_idx = idx;
                last_change = time(NULL);
                printf("[APPLY] TX=%d idx=%d median=%dms loss=%.2f rssi=%ddBm reward=%.3f\n",
                       chosen_tx, idx, med, loss_rate, rssi, reward);
                save_state();
            } else {
                fprintf(stderr, "[ERROR] TX-Änderung auf %d fehlgeschlagen (treiberabhängig)\n", chosen_tx);
            }
        } else {
            long remaining = DWELL_SECONDS - (time(NULL) - last_change);
            if (remaining < 0) remaining = 0;
            printf("[SAMPLE] idx=%d tx=%d median=%dms loss=%.2f rssi=%ddBm reward=%.3f dwell=%lds\n",
                   idx, chosen_tx, med, loss_rate, rssi, reward, remaining);
        }

        sleep(2);
    }

    printf("Beende, speichere Zustand...\n");
    save_state();
    close(raw_sock);
    close(ctrl_sock);
    return 0;
}
