#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <stdint.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <net/if.h>

#if defined(__FreeBSD__)
/* FreeBSD header locations may vary by version */
#include <net80211/ieee80211_ioctl.h>
#else
#include <net/ieee80211_if.h>
#endif

#ifndef SIOCG80211
/* Fallback auf older name if present on some systems */
#ifdef SIOCGIEEE80211
#define SIOCG80211 SIOCGIEEE80211
#endif
#endif

#define INTERFACE "wlan0"
#define INITIAL_BUF_SIZE 8192

int main(void) {
    int s = -1;
    struct ieee80211req ireq;
    unsigned char *buf = NULL;
    size_t bufsize = INITIAL_BUF_SIZE;

    /* 1) Socket öffnen */
    s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) {
        perror("socket");
        return 1;
    }

    printf("Scanne nach offenen Netzwerken auf %s...\n", INTERFACE);

    /* 2) Scan anstoßen */
    memset(&ireq, 0, sizeof(ireq));
    strncpy(ireq.i_name, INTERFACE, sizeof(ireq.i_name) - 1);
    ireq.i_type = IEEE80211_IOC_BGSCAN;
    if (ioctl(s, SIOCG80211, &ireq) < 0) {
        perror("Scan initialisieren fehlgeschlagen");
        close(s);
        return 1;
    }

    /* Warte kurz, damit der Scan abgeschlossen werden kann */
    sleep(2);

    /* 3) Ergebnisse abrufen: dynamischer Puffer, ggf. vergrößern */
    buf = malloc(bufsize);
    if (!buf) {
        perror("malloc");
        close(s);
        return 1;
    }

    for (;;) {
        memset(&ireq, 0, sizeof(ireq));
        strncpy(ireq.i_name, INTERFACE, sizeof(ireq.i_name) - 1);
        ireq.i_type = IEEE80211_IOC_SCAN_RESULTS;
        ireq.i_data = buf;
        ireq.i_len = bufsize;

        if (ioctl(s, SIOCG80211, &ireq) == 0) {
            /* Erfolg: ireq.i_len enthält die tatsächlich gefüllte Länge */
            break;
        }

        if (errno == ENOBUFS || errno == E2BIG) {
            /* Puffer zu klein: vergrößern und erneut versuchen */
            size_t newsize = bufsize * 2;
            unsigned char *tmp = realloc(buf, newsize);
            if (!tmp) {
                perror("realloc");
                free(buf);
                close(s);
                return 1;
            }
            buf = tmp;
            bufsize = newsize;
            continue;
        }

        perror("Fehler beim Abrufen der Scan-Ergebnisse");
        free(buf);
        close(s);
        return 1;
    }

    /* 4) Ergebnisse parsen: variable Länge pro Eintrag beachten */
    unsigned char *ptr = buf;
    unsigned char *end = buf + ireq.i_len;
    int found = 0;
    int best_rssi = -100000;
    uint8_t best_bssid[6] = {0};
    char best_ssid[33] = {0};

    while (ptr + sizeof(struct ieee80211req_scan_result) <= end) {
        struct ieee80211req_scan_result *res = (struct ieee80211req_scan_result *)ptr;

        /* Schutz: isr_len muss sinnvoll sein */
        if (res->isr_len == 0 || ptr + res->isr_len > end) {
            break;
        }

        /* SSID befindet sich direkt nach dem struct header */
        size_t hdrlen = sizeof(struct ieee80211req_scan_result);
        size_t ssid_len = (res->isr_ssid_len <= 32) ? res->isr_ssid_len : 32;
        char ssid[33] = {0};
        if (hdrlen + ssid_len <= res->isr_len) {
            memcpy(ssid, ptr + hdrlen, ssid_len);
            ssid[ssid_len] = '\0';
        } else {
            /* Ungültige Länge, überspringen */
            ptr += res->isr_len;
            continue;
        }

        /* Prüfen, ob Netzwerk offen ist.
           FreeBSD verwendet typischerweise IEEE80211_CAPINFO_PRIVACY in isr_capinfo */
#ifdef IEEE80211_CAPINFO_PRIVACY
        int is_open = !(res->isr_capinfo & IEEE80211_CAPINFO_PRIVACY);
#else
        /* Falls das Flag nicht definiert ist, versuchen wir konservativ:
           wenn isr_ie_len == 0, ist es wahrscheinlich offen */
        int is_open = (res->isr_ie_len == 0);
#endif

        if (is_open) {
            int rssi = res->isr_rssi;
            if (!found || rssi > best_rssi) {
                best_rssi = rssi;
                memcpy(best_bssid, res->isr_bssid, 6);
                strncpy(best_ssid, ssid, sizeof(best_ssid) - 1);
                found = 1;
            }
        }

        /* Zum nächsten Eintrag springen */
        ptr += res->isr_len;
    }

    if (!found) {
        printf("Kein offenes WLAN gefunden.\n");
        free(buf);
        close(s);
        return 0;
    }

    printf("Bestes offenes WLAN: %s (%02x:%02x:%02x:%02x:%02x:%02x) Signal: %d\n",
           best_ssid,
           best_bssid[0], best_bssid[1], best_bssid[2],
           best_bssid[3], best_bssid[4], best_bssid[5],
           best_rssi);

    /* Hinweis: Verbindung per ioctl ist auf modernen Systemen nicht zuverlässig.
       Verwenden Sie ifconfig/wpa_supplicant oder netctl/rc.conf, um die Verbindung herzustellen. */

    free(buf);
    close(s);
    return 0;
}
