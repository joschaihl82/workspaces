#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <netinet/in_systm.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/ip_icmp.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <sys/ioctl.h>

#if defined(__FreeBSD__)
#include <net80211/ieee80211_ioctl.h>
#else
#include <net/ieee80211_if.h>
#endif

// Kompatibilitäts-Fix für die IOCTL-Namen
#ifndef SIOCSIEEE80211
#ifdef SIOCS80211
#define SIOCSIEEE80211 SIOCS80211
#endif
#endif

#define INTERFACE "wlan0"
#define TARGET_IP "8.8.8.8"
#define LATENCY_BAD 150
#define LATENCY_GOOD 50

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

void dynamic_optimize(int s, int latency_ms) {
    struct ieee80211req ireq;
    memset(&ireq, 0, sizeof(ireq));
    strncpy(ireq.i_name, INTERFACE, sizeof(ireq.i_name) - 1);

    if (latency_ms > LATENCY_BAD) {
        printf(">>> STATUS: SCHLECHT (%dms). Maximiere Signalstabilität...\n", latency_ms);
        
#ifdef IEEE80211_IOC_TXPOWER
        ireq.i_type = IEEE80211_IOC_TXPOWER;
        ireq.i_val = 60; // Max Power (Indikatorwert)
        if (ioctl(s, SIOCSIEEE80211, &ireq) < 0) perror("Set TXPower failed");
#endif

#ifdef IEEE80211_IOC_BGSCAN
        ireq.i_type = IEEE80211_IOC_BGSCAN;
        ireq.i_val = 1; // Suche nach besseren APs
        ioctl(s, SIOCSIEEE80211, &ireq);
#endif
    } 
    else if (latency_ms < LATENCY_GOOD) {
        printf(">>> STATUS: GUT (%dms). Optimiere Latenzstabilität...\n", latency_ms);
        
#ifdef IEEE80211_IOC_TXPOWER
        ireq.i_type = IEEE80211_IOC_TXPOWER;
        ireq.i_val = 30; // Moderate Power
        ioctl(s, SIOCSIEEE80211, &ireq);
#endif

#ifdef IEEE80211_IOC_BGSCAN
        ireq.i_type = IEEE80211_IOC_BGSCAN;
        ireq.i_val = 0; // Stoppe Scan-Unterbrechungen
        ioctl(s, SIOCSIEEE80211, &ireq);
#endif
    }
}

int main() {
    int raw_sock, wlan_sock;
    struct sockaddr_in dest;
    struct icmp icp;
    struct timeval tv_start, tv_end, timeout;
    char buf[1024];

    raw_sock = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    wlan_sock = socket(AF_INET, SOCK_DGRAM, 0);
    
    if (raw_sock < 0) {
        perror("Raw Socket fehlgeschlagen (root-Rechte nötig?)");
        return 1;
    }

    timeout.tv_sec = 1;
    timeout.tv_usec = 0;
    setsockopt(raw_sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

    dest.sin_family = AF_INET;
    dest.sin_addr.s_addr = inet_addr(TARGET_IP);

    printf("Dynamische Optimierung gestartet. Ziel: %s\n", TARGET_IP);

    while (1) {
        memset(&icp, 0, sizeof(icp));
        icp.icmp_type = ICMP_ECHO;
        icp.icmp_id = getpid();
        icp.icmp_cksum = in_cksum((unsigned short *)&icp, sizeof(icp));

        gettimeofday(&tv_start, NULL);
        if (sendto(raw_sock, &icp, sizeof(icp), 0, (struct sockaddr *)&dest, sizeof(dest)) <= 0) {
            perror("Sendto failed");
        }

        if (recvfrom(raw_sock, buf, sizeof(buf), 0, NULL, NULL) > 0) {
            gettimeofday(&tv_end, NULL);
            int ms = (int)((tv_end.tv_sec - tv_start.tv_sec) * 1000 + 
                          (tv_end.tv_usec - tv_start.tv_usec) / 1000);
            dynamic_optimize(wlan_sock, ms);
        } else {
            printf("!!! TIMEOUT: Versuche aggressives Re-Tuning...\n");
            dynamic_optimize(wlan_sock, 1000);
        }
        sleep(2); 
    }
    return 0;
}
