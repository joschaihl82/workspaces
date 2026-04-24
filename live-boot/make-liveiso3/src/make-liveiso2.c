/*
 * iso_refind_fixed.c
 *
 * Minimal, self-contained ISO builder that:
 *  - creates a FAT32 esp image (/tmp/esp_refind.img)
 *  - writes refind_x64.efi into EFI/refind/refind_x64.efi and EFI/BOOT/BOOTX64.EFI inside esp.img
 *  - copies refind_x64.efi into ISO staging tree /tmp/iso_root/boot/efi/...
 *  - builds a minimal ISO9660 image (/tmp/xubuntu-live-refind.iso)
 *  - writes Boot Record Volume Descriptor (BRVD) pointing to Boot Catalog
 *  - writes Boot Catalog (validation + initial entry) and appends esp.img
 *
 * Limitations:
 *  - simplified FAT32 (no LFN), simplified ISO9660 (no Rock Ridge/Joliet)
 *  - intended for testing in QEMU/OVMF; further hardening required for production
 *
 * Compile:
 *   gcc -O2 -Wall iso_refind_fixed.c -o iso_refind_fixed
 *
 * Run (as root recommended for writing to /tmp and testing):
 *   sudo ./iso_refind_fixed
 *
 * Test in QEMU (example):
 *   qemu-system-x86_64 -m 2048 -drive file=/tmp/xubuntu-live-refind.iso,format=raw,if=ide -bios /usr/share/ovmf/OVMF_CODE.fd
 *
 * Adjust REFIND_SRC if your refind_x64.efi is at a different path.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <dirent.h>
#include <time.h>
#include <limits.h>
#include <utime.h>

#define SECTOR_SIZE 2048
#define ESP_DEFAULT_SIZE (64ULL * 1024 * 1024) /* 64 MiB */
#define CLUSTER_SIZE_BYTES 4096
#define SECTORS_PER_CLUSTER (CLUSTER_SIZE_BYTES / SECTOR_SIZE)
#define FAT_MEDIA 0xF8

/* Standardpfade (keine Parameter) */
static const char *ISO_ROOT = "/tmp/iso_root";
static const char *REFIND_SRC = "/boot/efi/EFI/refind/refind_x64.efi";
static const char *ESP_PATH = "/tmp/esp_refind.img";
static const char *OUTPUT_ISO = "/tmp/xubuntu-live-refind.iso";

/* Helpers */
static void die(const char *msg) { perror(msg); exit(EXIT_FAILURE); }
static void *xmalloc(size_t s) { void *p = malloc(s); if (!p) die("malloc"); return p; }
static char *xstrdup(const char *s) { char *p = strdup(s); if (!p) die("strdup"); return p; }
static void write_le32(uint8_t *p, uint32_t v) { p[0]=v&0xFF; p[1]=(v>>8)&0xFF; p[2]=(v>>16)&0xFF; p[3]=(v>>24)&0xFF; }
static void write_be32(uint8_t *p, uint32_t v) { p[0]=(v>>24)&0xFF; p[1]=(v>>16)&0xFF; p[2]=(v>>8)&0xFF; p[3]=v&0xFF; }
static void write_both32(uint8_t *p, uint32_t v) { write_le32(p, v); write_be32(p+4, v); }
static void write_both16(uint8_t *p, uint16_t v) { p[0]=v&0xFF; p[1]=(v>>8)&0xFF; p[2]=(v>>8)&0xFF; p[3]=v&0xFF; }

/* Little-endian helpers for FAT */
static void le16(uint8_t *p, uint16_t v) { p[0]=v&0xFF; p[1]=(v>>8)&0xFF; }
static void le32(uint8_t *p, uint32_t v) { p[0]=v&0xFF; p[1]=(v>>8)&0xFF; p[2]=(v>>16)&0xFF; p[3]=(v>>24)&0xFF; }

/* --- Minimal FAT32 creation --- */
static int create_esp_image(const char *path, off_t size_bytes,
                            uint32_t *out_total_sectors, uint32_t *out_reserved_sectors,
                            uint32_t *out_fat_sectors, uint32_t *out_first_data_sector, int *out_fd)
{
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { perror("open esp.img"); return -1; }
    if (ftruncate(fd, size_bytes) < 0) { perror("ftruncate esp.img"); close(fd); return -1; }

    uint32_t total_sectors = (uint32_t)(size_bytes / SECTOR_SIZE);
    uint16_t bytes_per_sector = SECTOR_SIZE;
    uint8_t sectors_per_cluster = SECTORS_PER_CLUSTER;
    uint16_t reserved_sectors = 32;
    uint8_t num_fats = 1;
    uint32_t root_cluster = 2;

    uint32_t data_sectors_est = total_sectors - reserved_sectors;
    uint32_t total_clusters_est = data_sectors_est / sectors_per_cluster;
    uint32_t fat_sectors = ( (total_clusters_est + 2) * 4 + (SECTOR_SIZE - 1) ) / SECTOR_SIZE;
    if (fat_sectors < 1) fat_sectors = 1;
    uint32_t first_data_sector = reserved_sectors + num_fats * fat_sectors;

    uint8_t sector[SECTOR_SIZE];
    memset(sector, 0, SECTOR_SIZE);
    sector[0] = 0xEB; sector[1] = 0x58; sector[2] = 0x90;
    memcpy(sector + 3, "MSDOS5.0", 8);
    le16(sector + 11, bytes_per_sector);
    sector[13] = sectors_per_cluster;
    le16(sector + 14, reserved_sectors);
    sector[16] = num_fats;
    le16(sector + 17, 0);
    le16(sector + 19, 0);
    sector[21] = FAT_MEDIA;
    le16(sector + 22, 0);
    le16(sector + 24, 0);
    le16(sector + 26, 0);
    le32(sector + 28, 0);
    le32(sector + 32, total_sectors);
    le32(sector + 36, fat_sectors);
    le16(sector + 40, 0);
    le16(sector + 42, 0);
    le32(sector + 44, root_cluster);
    le16(sector + 48, 1);
    le16(sector + 50, 6);
    memcpy(sector + 82, "MSWIN4.1", 8);
    memcpy(sector + 71, "FAT32   ", 8);
    sector[510] = 0x55; sector[511] = 0xAA;

    if (pwrite(fd, sector, SECTOR_SIZE, 0) != SECTOR_SIZE) { perror("pwrite boot"); close(fd); return -1; }

    uint8_t fsinfo[SECTOR_SIZE];
    memset(fsinfo, 0, SECTOR_SIZE);
    memcpy(fsinfo + 0, "RRaA", 4);
    memcpy(fsinfo + 484, "rrAa", 4);
    le32(fsinfo + 488, 0xFFFFFFFF);
    le32(fsinfo + 492, 0xFFFFFFFF);
    fsinfo[510] = 0x55; fsinfo[511] = 0xAA;
    if (pwrite(fd, fsinfo, SECTOR_SIZE, SECTOR_SIZE) != SECTOR_SIZE) { perror("pwrite fsinfo"); close(fd); return -1; }

    for (uint32_t s = 2; s < reserved_sectors; ++s) {
        uint8_t z[SECTOR_SIZE]; memset(z, 0, SECTOR_SIZE);
        if (pwrite(fd, z, SECTOR_SIZE, (off_t)s * SECTOR_SIZE) != SECTOR_SIZE) { perror("pwrite reserved"); close(fd); return -1; }
    }

    uint8_t *fatbuf = xmalloc(fat_sectors * SECTOR_SIZE);
    memset(fatbuf, 0, fat_sectors * SECTOR_SIZE);
    fatbuf[0] = FAT_MEDIA; fatbuf[1] = 0xFF; fatbuf[2] = 0xFF; fatbuf[3] = 0x0F;
    uint32_t root_entry = 2;
    uint32_t off = root_entry * 4;
    fatbuf[off + 0] = 0xFF; fatbuf[off + 1] = 0xFF; fatbuf[off + 2] = 0xFF; fatbuf[off + 3] = 0x0F;

    off_t fat_offset = (off_t)reserved_sectors * SECTOR_SIZE;
    if (pwrite(fd, fatbuf, fat_sectors * SECTOR_SIZE, fat_offset) != (ssize_t)(fat_sectors * SECTOR_SIZE)) { perror("pwrite fat"); free(fatbuf); close(fd); return -1; }
    free(fatbuf);

    off_t data_offset = (off_t)first_data_sector * SECTOR_SIZE;
    uint8_t *cluster_zero = xmalloc(CLUSTER_SIZE_BYTES);
    memset(cluster_zero, 0, CLUSTER_SIZE_BYTES);
    if (pwrite(fd, cluster_zero, CLUSTER_SIZE_BYTES, data_offset + (off_t)((root_cluster - 2) * CLUSTER_SIZE_BYTES)) != CLUSTER_SIZE_BYTES) { perror("pwrite root cluster"); free(cluster_zero); close(fd); return -1; }
    free(cluster_zero);

    if (out_total_sectors) *out_total_sectors = total_sectors;
    if (out_reserved_sectors) *out_reserved_sectors = reserved_sectors;
    if (out_fat_sectors) *out_fat_sectors = fat_sectors;
    if (out_first_data_sector) *out_first_data_sector = first_data_sector;
    if (out_fd) *out_fd = fd;

    return 0;
}

/* --- FAT write helpers (simple allocator) --- */
static uint32_t fat_write_file(int fd, uint32_t first_data_sector, uint32_t fat_sectors,
                               uint32_t reserved_sectors, const char *src_path, uint32_t *out_cluster_count)
{
    int sfd = open(src_path, O_RDONLY);
    if (sfd < 0) { fprintf(stderr, "open refind src failed: %s\n", strerror(errno)); return 0; }
    off_t fsize = lseek(sfd, 0, SEEK_END);
    lseek(sfd, 0, SEEK_SET);
    uint32_t clusters_needed = (fsize + CLUSTER_SIZE_BYTES - 1) / CLUSTER_SIZE_BYTES;
    if (clusters_needed == 0) clusters_needed = 1;

    off_t fat_offset = (off_t)reserved_sectors * SECTOR_SIZE;
    uint8_t *fatbuf = xmalloc(fat_sectors * SECTOR_SIZE);
    if (pread(fd, fatbuf, fat_sectors * SECTOR_SIZE, fat_offset) != (ssize_t)(fat_sectors * SECTOR_SIZE)) { perror("pread fat"); free(fatbuf); close(sfd); return 0; }

    uint32_t total_fat_entries = (fat_sectors * SECTOR_SIZE) / 4;
    uint32_t start_cluster = 2;
    uint32_t found = 0;
    for (uint32_t c = 2; c < total_fat_entries; ++c) {
        uint32_t val = fatbuf[c*4] | (fatbuf[c*4+1]<<8) | (fatbuf[c*4+2]<<16) | (fatbuf[c*4+3]<<24);
        if ((val & 0x0FFFFFFF) == 0) { start_cluster = c; found = 1; break; }
    }
    if (!found) { fprintf(stderr, "No free cluster found\n"); free(fatbuf); close(sfd); return 0; }

    /* Try contiguous allocation */
    uint32_t alloc_start = start_cluster;
    uint32_t alloc = 0;
    uint32_t c = start_cluster;
    while (c < total_fat_entries && alloc < clusters_needed) {
        uint32_t val = fatbuf[c*4] | (fatbuf[c*4+1]<<8) | (fatbuf[c*4+2]<<16) | (fatbuf[c*4+3]<<24);
        if ((val & 0x0FFFFFFF) == 0) { alloc++; c++; } else { alloc = 0; c++; alloc_start = c; }
    }
    if (alloc < clusters_needed) {
        /* fallback: allocate non-contiguous */
        alloc = 0;
        uint32_t prev = 0;
        uint32_t first_cluster = 0;
        for (uint32_t cc = 2; cc < total_fat_entries && alloc < clusters_needed; ++cc) {
            uint32_t val = fatbuf[cc*4] | (fatbuf[cc*4+1]<<8) | (fatbuf[cc*4+2]<<16) | (fatbuf[cc*4+3]<<24);
            if ((val & 0x0FFFFFFF) == 0) {
                if (!first_cluster) first_cluster = cc;
                if (prev) {
                    uint32_t v = cc & 0x0FFFFFFF;
                    fatbuf[prev*4+0] = v & 0xFF; fatbuf[prev*4+1] = (v>>8)&0xFF; fatbuf[prev*4+2] = (v>>16)&0xFF; fatbuf[prev*4+3] = (v>>24)&0xFF;
                }
                prev = cc;
                alloc++;
            }
        }
        if (alloc < clusters_needed) { fprintf(stderr, "Not enough free clusters\n"); free(fatbuf); close(sfd); return 0; }
        uint32_t eoc = 0x0FFFFFFF;
        fatbuf[prev*4+0] = eoc & 0xFF; fatbuf[prev*4+1] = (eoc>>8)&0xFF; fatbuf[prev*4+2] = (eoc>>16)&0xFF; fatbuf[prev*4+3] = (eoc>>24)&0xFF;
        if (pwrite(fd, fatbuf, fat_sectors * SECTOR_SIZE, fat_offset) != (ssize_t)(fat_sectors * SECTOR_SIZE)) { perror("pwrite fat back"); free(fatbuf); close(sfd); return 0; }
        uint32_t cur = first_cluster;
        off_t write_off = (off_t)(first_data_sector + (cur - 2) * SECTORS_PER_CLUSTER) * SECTOR_SIZE;
        uint8_t *buf = xmalloc(CLUSTER_SIZE_BYTES);
        off_t remaining = fsize;
        while (remaining > 0) {
            ssize_t toread = remaining > CLUSTER_SIZE_BYTES ? CLUSTER_SIZE_BYTES : remaining;
            ssize_t rr = read(sfd, buf, toread);
            if (rr <= 0) { perror("read src"); free(buf); free(fatbuf); close(sfd); return 0; }
            if (rr < CLUSTER_SIZE_BYTES) memset(buf + rr, 0, CLUSTER_SIZE_BYTES - rr);
            if (pwrite(fd, buf, CLUSTER_SIZE_BYTES, write_off) != CLUSTER_SIZE_BYTES) { perror("pwrite cluster"); free(buf); free(fatbuf); close(sfd); return 0; }
            remaining -= rr;
            uint32_t entry = fatbuf[cur*4] | (fatbuf[cur*4+1]<<8) | (fatbuf[cur*4+2]<<16) | (fatbuf[cur*4+3]<<24);
            if ((entry & 0x0FFFFFFF) >= 0x0FFFFFF8) break;
            cur = entry & 0x0FFFFFFF;
            write_off = (off_t)(first_data_sector + (cur - 2) * SECTORS_PER_CLUSTER) * SECTOR_SIZE;
        }
        free(buf);
        if (out_cluster_count) *out_cluster_count = alloc;
        free(fatbuf);
        close(sfd);
        return first_cluster;
    } else {
        uint32_t first_cluster = alloc_start;
        for (uint32_t i = 0; i < clusters_needed; ++i) {
            uint32_t cnum = alloc_start + i;
            uint32_t val = (i == clusters_needed - 1) ? 0x0FFFFFFF : (cnum + 1);
            fatbuf[cnum*4+0] = val & 0xFF; fatbuf[cnum*4+1] = (val>>8)&0xFF; fatbuf[cnum*4+2] = (val>>16)&0xFF; fatbuf[cnum*4+3] = (val>>24)&0xFF;
        }
        if (pwrite(fd, fatbuf, fat_sectors * SECTOR_SIZE, fat_offset) != (ssize_t)(fat_sectors * SECTOR_SIZE)) { perror("pwrite fat back2"); free(fatbuf); close(sfd); return 0; }
        uint8_t *buf = xmalloc(CLUSTER_SIZE_BYTES);
        off_t remaining = fsize;
        for (uint32_t i = 0; i < clusters_needed; ++i) {
            uint32_t cnum = alloc_start + i;
            off_t write_off = (off_t)(first_data_sector + (cnum - 2) * SECTORS_PER_CLUSTER) * SECTOR_SIZE;
            ssize_t rr = read(sfd, buf, CLUSTER_SIZE_BYTES);
            if (rr < 0) { perror("read src2"); free(buf); free(fatbuf); close(sfd); return 0; }
            if (rr <= 0) memset(buf, 0, CLUSTER_SIZE_BYTES);
            if (rr < CLUSTER_SIZE_BYTES) memset(buf + rr, 0, CLUSTER_SIZE_BYTES - rr);
            if (pwrite(fd, buf, CLUSTER_SIZE_BYTES, write_off) != CLUSTER_SIZE_BYTES) { perror("pwrite cluster2"); free(buf); free(fatbuf); close(sfd); return 0; }
            remaining -= (rr > 0 ? rr : 0);
        }
        free(buf);
        if (out_cluster_count) *out_cluster_count = clusters_needed;
        free(fatbuf);
        close(sfd);
        return first_cluster;
    }
}

/* 8.3 helper */
static void make_8_3(const char *name, char out[12]) {
    for (int i=0;i<11;i++) out[i] = ' ';
    out[11] = '\0';
    const char *dot = strrchr(name, '.');
    size_t base_len = dot ? (size_t)(dot - name) : strlen(name);
    size_t ext_len = dot ? strlen(dot+1) : 0;
    size_t i;
    for (i=0; i < base_len && i < 8; ++i) {
        char c = name[i];
        if (c >= 'a' && c <= 'z') c = c - 'a' + 'A';
        out[i] = c;
    }
    for (i=0; i < ext_len && i < 3; ++i) {
        char c = dot[1 + i];
        if (c >= 'a' && c <= 'z') c = c - 'a' + 'A';
        out[8 + i] = c;
    }
}

/* create dir entry */
static void make_dir_entry(uint8_t *cluster_buf, size_t offset, const char *name8, uint8_t attr, uint32_t first_cluster, uint32_t file_size)
{
    memcpy(cluster_buf + offset + 0, name8, 11);
    cluster_buf[offset + 11] = attr;
    cluster_buf[offset + 12] = 0;
    le16(cluster_buf + offset + 20, (uint16_t)(first_cluster & 0xFFFF));
    le16(cluster_buf + offset + 26, (uint16_t)((first_cluster >> 16) & 0xFFFF));
    le32(cluster_buf + offset + 28, file_size);
}

/* Robust create path and write file into esp.img (supports nested EFI/refind and EFI/BOOT) */
static int fat_create_path_and_write_file(int fd, uint32_t first_data_sector, uint32_t fat_sectors,
                                          uint32_t reserved_sectors, const char *relpath, const char *src_path)
{
    off_t fat_offset = (off_t)reserved_sectors * SECTOR_SIZE;
    uint8_t *fatbuf = xmalloc(fat_sectors * SECTOR_SIZE);
    if (pread(fd, fatbuf, fat_sectors * SECTOR_SIZE, fat_offset) != (ssize_t)(fat_sectors * SECTOR_SIZE)) {
        perror("pread fat");
        free(fatbuf);
        return -1;
    }

    uint32_t root_cluster = 2;
    off_t root_cluster_offset = (off_t)(first_data_sector + (root_cluster - 2) * SECTORS_PER_CLUSTER) * SECTOR_SIZE;

    struct stat stesp;
    if (fstat(fd, &stesp) < 0) { perror("fstat esp"); free(fatbuf); return -1; }
    off_t esp_size = stesp.st_size;

    uint8_t *cluster = xmalloc(CLUSTER_SIZE_BYTES);
    if (root_cluster_offset < 0 || root_cluster_offset >= esp_size) {
        memset(cluster, 0, CLUSTER_SIZE_BYTES);
    } else {
        if (pread(fd, cluster, CLUSTER_SIZE_BYTES, root_cluster_offset) != CLUSTER_SIZE_BYTES) {
            int err = errno;
            fprintf(stderr, "pread root cluster failed (offset=%lld, esp_size=%lld): %s\n",
                    (long long)root_cluster_offset, (long long)esp_size, strerror(err));
            memset(cluster, 0, CLUSTER_SIZE_BYTES);
        }
    }

    char tmp[PATH_MAX];
    strncpy(tmp, relpath, sizeof(tmp)); tmp[sizeof(tmp)-1] = '\0';
    char *saveptr = NULL;
    char *comp = strtok_r(tmp, "/", &saveptr);
    uint32_t current_dir_cluster = root_cluster;
    uint8_t *dir_cluster_buf = cluster;

    while (comp) {
        char *next = strtok_r(NULL, "/", &saveptr);
        if (next == NULL) break;
        int found = 0;

        for (size_t off = 0; off < CLUSTER_SIZE_BYTES; off += 32) {
            if (dir_cluster_buf[off] == 0x00) break;
            if (dir_cluster_buf[off] == 0xE5) continue;
            char name11[12]; memcpy(name11, dir_cluster_buf + off, 11); name11[11] = '\0';
            char want[12]; make_8_3(comp, want);
            if (memcmp(name11, want, 11) == 0) {
                uint16_t low = dir_cluster_buf[off + 26] | (dir_cluster_buf[off + 27] << 8);
                uint16_t high = dir_cluster_buf[off + 20] | (dir_cluster_buf[off + 21] << 8);
                uint32_t first = ((uint32_t)high << 16) | low;
                current_dir_cluster = first;
                off_t offc = (off_t)(first_data_sector + (current_dir_cluster - 2) * SECTORS_PER_CLUSTER) * SECTOR_SIZE;
                if (offc < 0 || offc >= esp_size) {
                    memset(dir_cluster_buf, 0, CLUSTER_SIZE_BYTES);
                } else {
                    if (pread(fd, dir_cluster_buf, CLUSTER_SIZE_BYTES, offc) != CLUSTER_SIZE_BYTES) {
                        int err = errno;
                        fprintf(stderr, "pread subdir failed (offset=%lld, esp_size=%lld): %s\n",
                                (long long)offc, (long long)esp_size, strerror(err));
                        free(cluster);
                        free(fatbuf);
                        return -1;
                    }
                }
                found = 1;
                break;
            }
        }

        if (!found) {
            size_t free_off = SIZE_MAX;
            for (size_t off = 0; off < CLUSTER_SIZE_BYTES; off += 32) {
                if (dir_cluster_buf[off] == 0x00 || dir_cluster_buf[off] == 0xE5) { free_off = off; break; }
            }
            if (free_off == SIZE_MAX) {
                fprintf(stderr, "No free dir entry in current cluster for %s\n", comp);
                free(cluster);
                free(fatbuf);
                return -1;
            }

            uint32_t total_fat_entries = (fat_sectors * SECTOR_SIZE) / 4;
            uint32_t new_cluster = 0;
            for (uint32_t c = 2; c < total_fat_entries; ++c) {
                uint32_t val = fatbuf[c*4] | (fatbuf[c*4+1]<<8) | (fatbuf[c*4+2]<<16) | (fatbuf[c*4+3]<<24);
                if ((val & 0x0FFFFFFF) == 0) { new_cluster = c; break; }
            }
            if (!new_cluster) {
                fprintf(stderr, "No free cluster for new dir %s\n", comp);
                free(cluster);
                free(fatbuf);
                return -1;
            }

            uint32_t eoc = 0x0FFFFFFF;
            fatbuf[new_cluster*4+0] = eoc & 0xFF; fatbuf[new_cluster*4+1] = (eoc>>8)&0xFF;
            fatbuf[new_cluster*4+2] = (eoc>>16)&0xFF; fatbuf[new_cluster*4+3] = (eoc>>24)&0xFF;
            if (pwrite(fd, fatbuf, fat_sectors * SECTOR_SIZE, fat_offset) != (ssize_t)(fat_sectors * SECTOR_SIZE)) {
                perror("pwrite fat create dir");
                free(cluster);
                free(fatbuf);
                return -1;
            }

            uint8_t *z = xmalloc(CLUSTER_SIZE_BYTES); memset(z, 0, CLUSTER_SIZE_BYTES);
            off_t new_off = (off_t)(first_data_sector + (new_cluster - 2) * SECTORS_PER_CLUSTER) * SECTOR_SIZE;
            if (pwrite(fd, z, CLUSTER_SIZE_BYTES, new_off) != CLUSTER_SIZE_BYTES) {
                perror("pwrite new cluster");
                free(z);
                free(cluster);
                free(fatbuf);
                return -1;
            }
            free(z);

            char name11[12]; make_8_3(comp, name11);
            make_dir_entry(dir_cluster_buf, free_off, name11, 0x10, new_cluster, 0);

            off_t cur_off = (off_t)(first_data_sector + (current_dir_cluster - 2) * SECTORS_PER_CLUSTER) * SECTOR_SIZE;
            if (pwrite(fd, dir_cluster_buf, CLUSTER_SIZE_BYTES, cur_off) != CLUSTER_SIZE_BYTES) {
                perror("pwrite curdir");
                free(cluster);
                free(fatbuf);
                return -1;
            }

            current_dir_cluster = new_cluster;
            if (pread(fd, dir_cluster_buf, CLUSTER_SIZE_BYTES, new_off) != CLUSTER_SIZE_BYTES) {
                memset(dir_cluster_buf, 0, CLUSTER_SIZE_BYTES);
            }
        }

        comp = strtok_r(NULL, "/", &saveptr);
    }

    if (!comp) {
        fprintf(stderr, "Invalid relpath: %s\n", relpath);
        free(cluster);
        free(fatbuf);
        return -1;
    }

    uint32_t cluster_count = 0;
    uint32_t start_cluster = fat_write_file(fd, first_data_sector, fat_sectors, reserved_sectors, src_path, &cluster_count);
    if (!start_cluster) {
        fprintf(stderr, "fat_write_file failed for %s\n", src_path);
        free(cluster);
        free(fatbuf);
        return -1;
    }

    off_t cur_off = (off_t)(first_data_sector + (current_dir_cluster - 2) * SECTORS_PER_CLUSTER) * SECTOR_SIZE;
    uint8_t *dirbuf = xmalloc(CLUSTER_SIZE_BYTES);
    if (cur_off < 0) memset(dirbuf, 0, CLUSTER_SIZE_BYTES);
    else {
        struct stat stesp2;
        if (fstat(fd, &stesp2) < 0) { perror("fstat esp2"); free(dirbuf); free(cluster); free(fatbuf); return -1; }
        if (cur_off >= stesp2.st_size) memset(dirbuf, 0, CLUSTER_SIZE_BYTES);
        else if (pread(fd, dirbuf, CLUSTER_SIZE_BYTES, cur_off) != CLUSTER_SIZE_BYTES) memset(dirbuf, 0, CLUSTER_SIZE_BYTES);
    }

    size_t free_off = SIZE_MAX;
    for (size_t off = 0; off < CLUSTER_SIZE_BYTES; off += 32) {
        if (dirbuf[off] == 0x00 || dirbuf[off] == 0xE5) { free_off = off; break; }
    }
    if (free_off == SIZE_MAX) {
        fprintf(stderr, "No free dir entry for file %s\n", relpath);
        free(dirbuf);
        free(cluster);
        free(fatbuf);
        return -1;
    }

    char name11[12]; make_8_3(comp, name11);
    struct stat st_src;
    if (stat(src_path, &st_src) < 0) { perror("stat src"); free(dirbuf); free(cluster); free(fatbuf); return -1; }
    make_dir_entry(dirbuf, free_off, name11, 0x20, start_cluster, (uint32_t)st_src.st_size);

    if (pwrite(fd, dirbuf, CLUSTER_SIZE_BYTES, cur_off) != CLUSTER_SIZE_BYTES) {
        perror("pwrite dir with file");
        free(dirbuf);
        free(cluster);
        free(fatbuf);
        return -1;
    }

    free(dirbuf);
    free(cluster);
    free(fatbuf);
    return 0;
}

/* --- ISO helpers: BRVD and Boot Catalog --- */
static int write_boot_record_vd(int out_fd, uint32_t catalog_lba, uint32_t brvd_sector) {
    uint8_t buf[SECTOR_SIZE];
    memset(buf, 0, SECTOR_SIZE);
    buf[0] = 0x00; /* Boot Record Volume Descriptor type */
    memcpy(buf + 1, "CD001", 5);
    buf[6] = 0x01; /* version */
    /* Boot System Identifier (32) */
    const char *bsid = "EL TORITO SPECIFICATION";
    strncpy((char*)(buf + 7), bsid, 32);
    /* Boot Identifier (32) */
    const char *bid = "ELTORITO";
    strncpy((char*)(buf + 39), bid, 32);
    /* Boot Catalog LBA at offset 71..74 (little endian) */
    buf[71] = (uint8_t)(catalog_lba & 0xFF);
    buf[72] = (uint8_t)((catalog_lba >> 8) & 0xFF);
    buf[73] = (uint8_t)((catalog_lba >> 16) & 0xFF);
    buf[74] = (uint8_t)((catalog_lba >> 24) & 0xFF);
    off_t off = (off_t)brvd_sector * SECTOR_SIZE;
    if (pwrite(out_fd, buf, SECTOR_SIZE, off) != SECTOR_SIZE) {
        perror("pwrite BRVD");
        return -1;
    }
    return 0;
}

static int write_boot_catalog(int out_fd, off_t catalog_offset_bytes, uint32_t esp_start_lba, uint32_t esp_sectors) {
    uint8_t v[SECTOR_SIZE];
    memset(v, 0, SECTOR_SIZE);
    /* Validation entry (first 32 bytes) */
    v[0] = 0x01;
    memcpy(v + 4, "EL TORITO SPEC", 14);
    v[30] = 0x55; v[31] = 0xAA;
    /* checksum over first 32 bytes as 16-bit words */
    uint16_t sum = 0;
    for (int i = 0; i < 16; ++i) {
        uint16_t w = (uint16_t)v[i*2] | ((uint16_t)v[i*2+1] << 8);
        sum += w;
    }
    uint16_t checksum = (uint16_t)(0 - sum);
    v[28] = checksum & 0xFF;
    v[29] = (checksum >> 8) & 0xFF;
    if (pwrite(out_fd, v, SECTOR_SIZE, catalog_offset_bytes) != SECTOR_SIZE) { perror("pwrite catalog val"); return -1; }

    /* Initial/Default entry (next 32 bytes) */
    uint8_t e[SECTOR_SIZE];
    memset(e, 0, SECTOR_SIZE);
    e[0] = 0x88; /* bootable */
    e[1] = 0x00; /* no emulation */
    /* sector count (2 bytes little endian) */
    e[6] = esp_sectors & 0xFF;
    e[7] = (esp_sectors >> 8) & 0xFF;
    /* load RBA (4 bytes little endian) */
    e[8]  = (uint8_t)(esp_start_lba & 0xFF);
    e[9]  = (uint8_t)((esp_start_lba >> 8) & 0xFF);
    e[10] = (uint8_t)((esp_start_lba >> 16) & 0xFF);
    e[11] = (uint8_t)((esp_start_lba >> 24) & 0xFF);
    if (pwrite(out_fd, e, SECTOR_SIZE, catalog_offset_bytes + SECTOR_SIZE) != SECTOR_SIZE) { perror("pwrite catalog init"); return -1; }
    return 0;
}

/* --- ISO builder (minimal, corrected ordering) --- */
static int ensure_dirs_for_path(const char *iso_root, const char *relpath) {
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s/%s", iso_root, relpath);
    char *p = strrchr(tmp, '/');
    if (!p) return 0;
    *p = '\0';
    char cur[PATH_MAX];
    snprintf(cur, sizeof(cur), "%s", iso_root);
    char *rest = tmp + strlen(iso_root);
    if (*rest == '/') rest++;
    char *tok = strtok(rest, "/");
    while (tok) {
        strncat(cur, "/", sizeof(cur)-strlen(cur)-1);
        strncat(cur, tok, sizeof(cur)-strlen(cur)-1);
        if (mkdir(cur, 0755) < 0) {
            if (errno != EEXIST) { fprintf(stderr, "mkdir %s failed: %s\n", cur, strerror(errno)); return -1; }
        }
        tok = strtok(NULL, "/");
    }
    return 0;
}

static int copy_file_simple(const char *src, const char *dst) {
    int in = open(src, O_RDONLY);
    if (in < 0) { fprintf(stderr, "open src %s failed: %s\n", src, strerror(errno)); return -1; }
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) { fprintf(stderr, "open dst %s failed: %s\n", dst, strerror(errno)); close(in); return -1; }
    char buf[64*1024];
    ssize_t r;
    while ((r = read(in, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < r) {
            ssize_t w = write(out, buf + off, r - off);
            if (w < 0) { perror("write dst"); close(in); close(out); return -1; }
            off += w;
        }
    }
    close(in); close(out);
    return 0;
}

static int copy_refind_into_iso_tree(const char *iso_root, const char *refind_src) {
    char dest1[PATH_MAX], dest2[PATH_MAX];
    snprintf(dest1, sizeof(dest1), "%s/boot/efi/EFI/refind/refind_x64.efi", iso_root);
    snprintf(dest2, sizeof(dest2), "%s/boot/efi/EFI/BOOT/BOOTX64.EFI", iso_root);
    char tmp1[PATH_MAX]; strncpy(tmp1, "boot/efi/EFI/refind/refind_x64.efi", sizeof(tmp1));
    if (ensure_dirs_for_path(iso_root, tmp1) < 0) return -1;
    char tmp2[PATH_MAX]; strncpy(tmp2, "boot/efi/EFI/BOOT/BOOTX64.EFI", sizeof(tmp2));
    if (ensure_dirs_for_path(iso_root, tmp2) < 0) return -1;
    if (copy_file_simple(refind_src, dest1) < 0) return -1;
    if (copy_file_simple(refind_src, dest2) < 0) return -1;
    return 0;
}

static int build_iso_minimal(const char *iso_root, const char *esp_img_path, const char *out_iso_path) {
    int out_fd = open(out_iso_path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (out_fd < 0) { perror("open out iso"); return -1; }

    /* Reserve system area (sectors 0..15) */
    uint8_t zero[SECTOR_SIZE]; memset(zero, 0, SECTOR_SIZE);
    for (int i=0;i<16;i++) if (pwrite(out_fd, zero, SECTOR_SIZE, (off_t)i*SECTOR_SIZE) != SECTOR_SIZE) { perror("pwrite reserve"); close(out_fd); return -1; }

    /* We'll write PVD at sector 16 later; for now remember offsets */
    off_t pvd_sector = (off_t)16 * SECTOR_SIZE;

    /* Path table placeholder at sector 18 (after BRVD at 17) */
    off_t path_table_offset = (off_t)18 * SECTOR_SIZE;
    if (pwrite(out_fd, zero, SECTOR_SIZE, path_table_offset) != SECTOR_SIZE) { perror("pwrite path"); close(out_fd); return -1; }

    /* Directory records: place at sector 19 */
    off_t dir_records_offset = (off_t)19 * SECTOR_SIZE;
    uint8_t dir_sector[SECTOR_SIZE]; memset(dir_sector, 0, SECTOR_SIZE);
    size_t dir_pos = 0;
    /* '.' */
    dir_sector[dir_pos + 0] = 34; dir_sector[dir_pos + 1] = 0;
    write_le32(dir_sector + dir_pos + 2, (uint32_t)(dir_records_offset / SECTOR_SIZE));
    write_be32(dir_sector + dir_pos + 6, (uint32_t)(dir_records_offset / SECTOR_SIZE));
    write_le32(dir_sector + dir_pos + 10, SECTOR_SIZE);
    write_be32(dir_sector + dir_pos + 14, SECTOR_SIZE);
    time_t t = time(NULL); struct tm g; gmtime_r(&t, &g);
    dir_sector[dir_pos + 18] = g.tm_year + 1900 - 1900;
    dir_sector[dir_pos + 19] = g.tm_mon + 1;
    dir_sector[dir_pos + 20] = g.tm_mday;
    dir_sector[dir_pos + 21] = g.tm_hour;
    dir_sector[dir_pos + 22] = g.tm_min;
    dir_sector[dir_pos + 23] = g.tm_sec;
    dir_sector[dir_pos + 24] = 0;
    dir_sector[dir_pos + 25] = 0x02;
    write_both16(dir_sector + dir_pos + 28, 1);
    dir_sector[dir_pos + 32] = 1; dir_sector[dir_pos + 33] = 0;
    dir_pos += 34;
    /* '..' */
    dir_sector[dir_pos + 0] = 34; dir_sector[dir_pos + 1] = 0;
    write_le32(dir_sector + dir_pos + 2, (uint32_t)(dir_records_offset / SECTOR_SIZE));
    write_be32(dir_sector + dir_pos + 6, (uint32_t)(dir_records_offset / SECTOR_SIZE));
    write_le32(dir_sector + dir_pos + 10, SECTOR_SIZE);
    write_be32(dir_sector + dir_pos + 14, SECTOR_SIZE);
    dir_sector[dir_pos + 18] = g.tm_year + 1900 - 1900;
    dir_sector[dir_pos + 19] = g.tm_mon + 1;
    dir_sector[dir_pos + 20] = g.tm_mday;
    dir_sector[dir_pos + 21] = g.tm_hour;
    dir_sector[dir_pos + 22] = g.tm_min;
    dir_sector[dir_pos + 23] = g.tm_sec;
    dir_sector[dir_pos + 24] = 0;
    dir_sector[dir_pos + 25] = 0x02;
    write_both16(dir_sector + dir_pos + 28, 1);
    dir_sector[dir_pos + 32] = 1; dir_sector[dir_pos + 33] = 1;
    dir_pos += 34;

    /* Copy files from iso_root/boot into ISO data area starting at sector 20 */
    char bootdir[PATH_MAX];
    snprintf(bootdir, sizeof(bootdir), "%s/boot", iso_root);
    DIR *d = opendir(bootdir);
    uint32_t next_data_sector = (uint32_t)( (dir_records_offset / SECTOR_SIZE) + 1 );
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
            char src[PATH_MAX]; snprintf(src, sizeof(src), "%s/%s", bootdir, de->d_name);
            struct stat st;
            if (stat(src, &st) < 0) continue;
            if (!S_ISREG(st.st_mode)) continue;
            size_t name_len = strlen(de->d_name);
            size_t rec_len = 33 + name_len;
            if (rec_len % 2) rec_len++;
            uint8_t *r = dir_sector + dir_pos;
            r[0] = (uint8_t)rec_len;
            r[1] = 0;
            write_le32(r+2, next_data_sector);
            write_be32(r+6, next_data_sector);
            write_le32(r+10, (uint32_t)st.st_size);
            write_be32(r+14, (uint32_t)st.st_size);
            r[18] = g.tm_year + 1900 - 1900;
            r[19] = g.tm_mon + 1;
            r[20] = g.tm_mday;
            r[21] = g.tm_hour;
            r[22] = g.tm_min;
            r[23] = g.tm_sec;
            r[24] = 0;
            r[25] = 0x00;
            write_both16(r+28, 1);
            r[32] = (uint8_t)name_len;
            memcpy(r+33, de->d_name, name_len);
            if (name_len % 2 == 0) r[33+name_len] = 0;
            dir_pos += rec_len;
            int in = open(src, O_RDONLY);
            if (in < 0) { perror("open boot file"); closedir(d); close(out_fd); return -1; }
            off_t write_off = (off_t)next_data_sector * SECTOR_SIZE;
            uint8_t buf[SECTOR_SIZE];
            off_t remaining = st.st_size;
            while (remaining > 0) {
                ssize_t toread = remaining > SECTOR_SIZE ? SECTOR_SIZE : remaining;
                ssize_t rr = read(in, buf, toread);
                if (rr <= 0) { perror("read boot file"); close(in); closedir(d); close(out_fd); return -1; }
                if (rr < SECTOR_SIZE) memset(buf + rr, 0, SECTOR_SIZE - rr);
                if (pwrite(out_fd, buf, SECTOR_SIZE, write_off) != SECTOR_SIZE) { perror("pwrite boot data"); close(in); closedir(d); close(out_fd); return -1; }
                write_off += SECTOR_SIZE;
                remaining -= rr;
                next_data_sector++;
            }
            close(in);
        }
        closedir(d);
    }

    /* write directory sector */
    if (pwrite(out_fd, dir_sector, SECTOR_SIZE, dir_records_offset) != SECTOR_SIZE) { perror("pwrite dir"); close(out_fd); return -1; }

    /* Align and append boot catalog + esp.img: we will place catalog at next sector after current end */
    off_t cur_end = lseek(out_fd, 0, SEEK_END);
    off_t aligned = cur_end;
    if (aligned % SECTOR_SIZE) aligned = ((aligned + SECTOR_SIZE - 1) / SECTOR_SIZE) * SECTOR_SIZE;

    /* Place Boot Catalog at aligned offset */
    off_t catalog_offset = aligned;
    uint32_t catalog_lba = (uint32_t)(catalog_offset / SECTOR_SIZE);

    /* After catalog (2 sectors), place esp.img aligned to sector */
    off_t esp_offset = catalog_offset + 2 * SECTOR_SIZE;
    if (esp_offset % SECTOR_SIZE) esp_offset = ((esp_offset + SECTOR_SIZE - 1) / SECTOR_SIZE) * SECTOR_SIZE;
    uint32_t esp_start_lba = (uint32_t)(esp_offset / SECTOR_SIZE);

    /* Write placeholder zeros up to catalog_offset if needed */
    for (off_t p = cur_end; p < catalog_offset; p += SECTOR_SIZE) {
        if (pwrite(out_fd, zero, SECTOR_SIZE, p) != SECTOR_SIZE) { perror("pwrite pad to catalog"); close(out_fd); return -1; }
    }

    /* Write Boot Catalog (validation + initial) */
    /* Need esp.img size in sectors */
    struct stat stesp;
    if (stat(esp_img_path, &stesp) < 0) { perror("stat esp"); close(out_fd); return -1; }
    uint32_t esp_sectors = (uint32_t)((stesp.st_size + SECTOR_SIZE - 1) / SECTOR_SIZE);
    if (write_boot_catalog(out_fd, catalog_offset, esp_start_lba, esp_sectors) < 0) { close(out_fd); return -1; }

    /* Write BRVD at sector 17 (immediately before PVD at 16) */
    uint32_t brvd_sector = 17;
    if (write_boot_record_vd(out_fd, catalog_lba, brvd_sector) < 0) { close(out_fd); return -1; }

    /* Now append esp.img at esp_offset */
    int espfd = open(esp_img_path, O_RDONLY);
    if (espfd < 0) { perror("open esp img"); close(out_fd); return -1; }
    if (lseek(out_fd, esp_offset, SEEK_SET) < 0) { perror("lseek out"); close(espfd); close(out_fd); return -1; }
    uint8_t *copybuf = xmalloc(SECTOR_SIZE);
    ssize_t rr;
    while ((rr = read(espfd, copybuf, SECTOR_SIZE)) > 0) {
        if (rr < SECTOR_SIZE) memset(copybuf + rr, 0, SECTOR_SIZE - rr);
        if (write(out_fd, copybuf, SECTOR_SIZE) != SECTOR_SIZE) { perror("write esp to iso"); free(copybuf); close(espfd); close(out_fd); return -1; }
    }
    free(copybuf);
    close(espfd);

    /* Write Primary Volume Descriptor at sector 16 */
    uint8_t pvd[SECTOR_SIZE]; memset(pvd, 0, SECTOR_SIZE);
    pvd[0] = 0x01; memcpy(pvd+1, "CD001", 5); pvd[6] = 0x01;
    memcpy(pvd+8, "LINUX", 5);
    memcpy(pvd+40, "XUBUNTU_LIVE_REFIND", strlen("XUBUNTU_LIVE_REFIND"));
    off_t final_size = lseek(out_fd, 0, SEEK_END);
    uint32_t total_sectors = (uint32_t)((final_size + SECTOR_SIZE - 1) / SECTOR_SIZE);
    write_both32(pvd+80, total_sectors);
    write_both16(pvd+120, 1);
    write_both16(pvd+124, 1);
    write_both16(pvd+128, SECTOR_SIZE);
    /* Path table size: one sector */
    write_both32(pvd+132, SECTOR_SIZE);
    write_le32(pvd+140, (uint32_t)(path_table_offset / SECTOR_SIZE));
    write_be32(pvd+148, (uint32_t)(path_table_offset / SECTOR_SIZE));
    /* Root directory record: copy first 34 bytes from dir_sector */
    memcpy(pvd+156, dir_sector, 34);
    if (pwrite(out_fd, pvd, SECTOR_SIZE, (off_t)16 * SECTOR_SIZE) != SECTOR_SIZE) { perror("pwrite pvd"); close(out_fd); return -1; }

    /* Volume Descriptor Set Terminator at sector 18? Spec: after PVDs; we wrote BRVD at 17, PVD at 16, write terminator at 18 */
    uint8_t vdst[SECTOR_SIZE]; memset(vdst, 0, SECTOR_SIZE);
    vdst[0] = 0xFF; memcpy(vdst+1, "CD001", 5); vdst[6] = 0x01;
    if (pwrite(out_fd, vdst, SECTOR_SIZE, (off_t)18 * SECTOR_SIZE) != SECTOR_SIZE) { perror("pwrite vdst"); close(out_fd); return -1; }

    close(out_fd);
    printf("ISO written: %s (sectors: %u). esp.img at sector %u (sectors %u). Boot catalog LBA %u.\n",
           out_iso_path, total_sectors, esp_start_lba, esp_sectors, catalog_lba);
    return 0;
}

/* --- Main flow --- */
int main(void) {
    printf("Starte Erzeugung: ISO_ROOT=%s, REFIND_SRC=%s\n", ISO_ROOT, REFIND_SRC);

    /* Ensure ISO_ROOT exists */
    struct stat st;
    if (stat(ISO_ROOT, &st) < 0) {
        if (mkdir(ISO_ROOT, 0755) < 0) die("mkdir ISO_ROOT");
    }

    /* Copy refind into ISO tree */
    if (copy_refind_into_iso_tree(ISO_ROOT, REFIND_SRC) < 0) {
        fprintf(stderr, "Failed to copy refind into ISO tree\n");
        return 1;
    }
    printf("refind kopiert in %s/boot/efi/EFI/refind und EFI/BOOT\n", ISO_ROOT);

    /* Create esp.img */
    uint32_t total_sectors, reserved_sectors, fat_sectors, first_data_sector;
    int esp_fd;
    if (create_esp_image(ESP_PATH, ESP_DEFAULT_SIZE, &total_sectors, &reserved_sectors, &fat_sectors, &first_data_sector, &esp_fd) < 0) {
        fprintf(stderr, "Failed to create esp image\n");
        return 1;
    }
    close(esp_fd);
    printf("esp image erstellt: %s\n", ESP_PATH);

    /* Write refind into esp.img */
    int fd = open(ESP_PATH, O_RDWR);
    if (fd < 0) { perror("open esp for write"); return 1; }
    if (fat_create_path_and_write_file(fd, first_data_sector, fat_sectors, reserved_sectors, "EFI/refind/refind_x64.efi", REFIND_SRC) < 0) { fprintf(stderr, "Failed to write refind into esp\n"); close(fd); return 1; }
    if (fat_create_path_and_write_file(fd, first_data_sector, fat_sectors, reserved_sectors, "EFI/BOOT/BOOTX64.EFI", REFIND_SRC) < 0) { fprintf(stderr, "Failed to write BOOTX64 into esp\n"); close(fd); return 1; }
    close(fd);
    printf("refind in esp.img geschrieben\n");

    /* Build ISO and attach esp.img */
    if (build_iso_minimal(ISO_ROOT, ESP_PATH, OUTPUT_ISO) < 0) {
        fprintf(stderr, "Failed to build ISO\n");
        return 1;
    }

    printf("Fertig: ISO erzeugt unter %s\n", OUTPUT_ISO);
    return 0;
}
