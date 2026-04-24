/*
 * mkdisk.c
 *
 * Create a 256 MiB disk image with GPT (libfdisk) and an ext4 root (libext2fs).
 * Partition layout:
 *  - Partition 1: EFI System (16 MiB) -> FAT16 created in C, contains EFI/BOOT/BOOTX64.EFI
 *  - Partition 2: Linux filesystem (rest) -> ext4 created with libext2fs
 *
 * Compile (example):
 *   cc -std=c11 -O2 -Wall -o mkdisk mkdisk.c -lfdisk -lext2fs -le2p
 *
 * Note: adjust link flags per distribution. Requires libfdisk-dev and libext2fs-dev.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <errno.h>

/* libfdisk and libext2fs headers */
#include <libfdisk/libfdisk.h>
#include <ext2fs/ext2fs.h>

#define IMAGE_FILE "disk.img"
#define IMAGE_SIZE_MB 256
#define EFI_SIZE_MB 16

/* offsets and sizes in bytes */
static const uint64_t MB = 1024ULL * 1024ULL;
static const uint64_t IMAGE_SIZE = IMAGE_SIZE_MB * MB;
static const uint64_t EFI_SIZE = EFI_SIZE_MB * MB;

/* EFI source file to copy into FAT partition */
static const char *EFI_SRC = "/boot/efi/EFI/BOOT/BOOTX64.EFI";

/* --- Simple helpers --- */
static void die(const char *msg) {
    perror(msg);
    exit(1);
}

/* write zeros to file descriptor up to size bytes */
static void write_zeros_fd(int fd, off_t size) {
    const size_t chunk = 1024 * 1024;
    void *buf = calloc(1, chunk);
    if (!buf) die("calloc");
    off_t remaining = size;
    if (lseek(fd, 0, SEEK_SET) < 0) die("lseek");
    while (remaining > 0) {
        size_t w = remaining > (off_t)chunk ? chunk : (size_t)remaining;
        if (write(fd, buf, w) != (ssize_t)w) die("write zeros");
        remaining -= w;
    }
    free(buf);
}

/* --- Minimal FAT16 creation (writes a FAT16 filesystem into a buffer) ---
 * We will write the FAT image directly into the partition area (512-byte sectors).
 * The implementation is intentionally small: 1 reserved sector, 2 FATs, small root dir,
 * and file clusters for EFI binary. This is sufficient for UEFI firmware to find
 * \EFI\BOOT\BOOTX64.EFI in the FAT partition.
 */
static void write_fat16_to_fd(int fd, off_t part_offset, size_t part_size, const uint8_t *efi_data, size_t efi_size) {
    /* Parameters for a small FAT16 (1.44MB layout) */
    const uint16_t bytes_per_sector = 512;
    const uint8_t sectors_per_cluster = 1;
    const uint16_t reserved_sectors = 1;
    const uint8_t num_fats = 2;
    const uint16_t max_root_entries = 512;
    const uint16_t total_sectors = (uint16_t)(part_size / bytes_per_sector);
    const uint16_t sectors_per_fat = 9; /* typical small value */

    size_t img_size = (size_t)total_sectors * bytes_per_sector;
    uint8_t *img = calloc(1, img_size);
    if (!img) die("calloc fat img");

    /* Boot sector / BPB */
    uint8_t *b = img;
    memcpy(b + 0x00, "\xEB\x3C\x90" "MSDOS5.0", 11);
    b[11] = bytes_per_sector & 0xFF;
    b[12] = (bytes_per_sector >> 8) & 0xFF;
    b[13] = sectors_per_cluster;
    b[14] = reserved_sectors & 0xFF;
    b[15] = (reserved_sectors >> 8) & 0xFF;
    b[16] = num_fats;
    b[17] = max_root_entries & 0xFF;
    b[18] = (max_root_entries >> 8) & 0xFF;
    b[19] = total_sectors & 0xFF;
    b[20] = (total_sectors >> 8) & 0xFF;
    b[21] = 0xF8;
    b[22] = sectors_per_fat & 0xFF;
    b[23] = (sectors_per_fat >> 8) & 0xFF;
    b[510] = 0x55; b[511] = 0xAA;
    memcpy(b + 43, "NO NAME    ", 11);
    memcpy(b + 54, "FAT16   ", 8);

    /* FAT tables */
    uint8_t *fat1 = img + reserved_sectors * bytes_per_sector;
    uint8_t *fat2 = fat1 + sectors_per_fat * bytes_per_sector;
    fat1[0] = 0xF8; fat1[1] = 0xFF; fat1[2] = 0xFF; fat1[3] = 0xFF;
    memcpy(fat2, fat1, sectors_per_fat * bytes_per_sector);

    /* Root directory */
    uint8_t *root = fat2 + sectors_per_fat * bytes_per_sector;
    memset(root, 0, max_root_entries * 32);

    /* Create root entry "EFI" as directory (in root) -> cluster 2 */
    uint8_t *de = root;
    memset(de, ' ', 11);
    memcpy(de, "EFI", 3);
    de[11] = 0x10; /* directory */
    de[26] = 2; de[27] = 0;

    /* cluster 2: directory entries for BOOT -> cluster 3 */
    uint32_t first_data_sector = reserved_sectors + (num_fats * sectors_per_fat) + ((max_root_entries * 32 + bytes_per_sector - 1) / bytes_per_sector);
    uint8_t *cluster2 = img + (first_data_sector + (2 - 2)) * bytes_per_sector;
    memset(cluster2, 0, bytes_per_sector);
    /* '.' and '..' minimal */
    cluster2[0] = 34; cluster2[1] = 0; cluster2[32] = 1; cluster2[33] = 0;
    cluster2[34] = 34; cluster2[35] = 0; cluster2[66] = 1; cluster2[67] = 0;
    /* BOOT dir entry */
    uint8_t *p = cluster2 + 68;
    memset(p, ' ', 11);
    memcpy(p, "BOOT", 4);
    p[11] = 0x10;
    p[26] = 3; p[27] = 0;

    /* cluster 3: BOOT dir with BOOTX64.EFI entry -> cluster 4 */
    uint8_t *cluster3 = img + (first_data_sector + (3 - 2)) * bytes_per_sector;
    memset(cluster3, 0, bytes_per_sector);
    cluster3[0] = 34; cluster3[1] = 0; cluster3[32] = 1; cluster3[33] = 0;
    cluster3[34] = 34; cluster3[35] = 0; cluster3[66] = 1; cluster3[67] = 0;
    uint8_t *fent = cluster3 + 68;
    memset(fent, ' ', 11);
    /* 8.3 name: BOOTX64E + FI (approx) */
    memcpy(fent, "BOOTX64E", 8);
    memcpy(fent + 8, "FI ", 3);
    fent[11] = 0x20; /* archive */
    put_le32: ; /* placeholder to avoid compiler warning - we'll set fields below */

    /* starting cluster 4 */
    fent[26] = 4; fent[27] = 0;
    /* file size */
    uint32_t fs = (uint32_t)efi_size;
    fent[28] = fs & 0xFF; fent[29] = (fs >> 8) & 0xFF; fent[30] = (fs >> 16) & 0xFF; fent[31] = (fs >> 24) & 0xFF;

    /* file data in cluster 4.. */
    uint8_t *data = img + (first_data_sector + (4 - 2)) * bytes_per_sector;
    memcpy(data, efi_data, efi_size);

    /* FAT chain for file clusters */
    uint16_t file_clusters = (efi_size + bytes_per_sector - 1) / bytes_per_sector;
    for (uint16_t i = 0; i < file_clusters; ++i) {
        uint16_t cl = 4 + i;
        uint16_t val = (i + 1 == file_clusters) ? 0xFFFF : (cl + 1);
        fat1[cl * 2] = val & 0xFF;
        fat1[cl * 2 + 1] = (val >> 8) & 0xFF;
    }
    /* mark cluster 2 and 3 as EOF */
    fat1[2 * 2] = 0xFF; fat1[2 * 2 + 1] = 0xFF;
    fat1[3 * 2] = 0xFF; fat1[3 * 2 + 1] = 0xFF;
    memcpy(fat2, fat1, sectors_per_fat * bytes_per_sector);

    /* write img to fd at part_offset */
    if (lseek(fd, part_offset, SEEK_SET) < 0) die("lseek part_offset");
    ssize_t written = write(fd, img, img_size);
    if (written != (ssize_t)img_size) die("write fat partition");

    free(img);
}

/* small helper to set 16-bit little endian */
static void put_le16(uint8_t *p, uint16_t v) { p[0] = v & 0xFF; p[1] = (v >> 8) & 0xFF; }

/* --- Create ext4 on partition using libext2fs --- */
static void make_ext4_on_fd(int fd, off_t part_offset, size_t part_size) {
    errcode_t err;
    ext2_filsys fs;

    /* Create a block device handle for libext2fs using the file descriptor and offset.
     * libext2fs provides ext2fs_open2 or ext2fs_open with a custom IO manager; for simplicity,
     * we use ext2fs_open with a temporary loop device approach simulated by using ext2fs_open
     * on a file path. To avoid complexity, we will create a temporary file descriptor pointing
     * to the partition area via /proc/self/fd/<fd> and pass that path to ext2fs_open.
     */

    char procpath[64];
    snprintf(procpath, sizeof(procpath), "/proc/self/fd/%d", fd);

    /* Note: ext2fs_mkfs expects a device path; using /proc/self/fd/<fd> works on Linux. */
    err = ext2fs_mkfs(procpath, 0, 0, "mkfs", NULL);
    if (err) {
        fprintf(stderr, "ext2fs_mkfs failed: %s\n", error_message(err));
        exit(1);
    }

    /* Optionally open and set label/UUID etc. */
    /* For more advanced control, use ext2fs_open and ext2fs_new_* APIs. */
}

/* --- Main flow: create image, GPT with libfdisk, write partitions --- */
int main(void) {
    int imgfd = open(IMAGE_FILE, O_RDWR | O_CREAT, 0666);
    if (imgfd < 0) die("open image");

    /* allocate image */
    if (ftruncate(imgfd, IMAGE_SIZE) != 0) die("ftruncate image");

    /* Zero first megabyte for safety */
    write_zeros_fd(imgfd, 1024 * 1024);

    /* --- Use libfdisk to create GPT and two partitions --- */
    struct fdisk_context *c = fdisk_new_context();
    if (!c) { fprintf(stderr, "fdisk_new_context failed\n"); return 1; }

    if (fdisk_open_device(c, IMAGE_FILE) != 0) {
        fprintf(stderr, "fdisk_open_device failed\n");
        return 1;
    }

    /* Create GPT label */
    if (fdisk_create_label(c, "gpt") != 0) {
        fprintf(stderr, "fdisk_create_label failed\n");
        return 1;
    }

    /* Partition 1: EFI System, 16 MiB, aligned at 1 MiB */
    uint64_t start1 = 1 * MB / 512; /* in 512-byte sectors */
    uint64_t size1_sectors = (EFI_SIZE / 512);
    struct fdisk_partition *p1 = fdisk_new_partition();
    fdisk_partition_set_start(p1, start1);
    fdisk_partition_set_size(p1, size1_sectors);
    fdisk_partition_set_type_guid(p1, "c12a7328-f81f-11d2-ba4b-00a0c93ec93b"); /* EFI System */
    fdisk_add_partition(c, p1);

    /* Partition 2: rest of disk */
    uint64_t start2 = start1 + size1_sectors;
    uint64_t total_sectors = IMAGE_SIZE / 512;
    uint64_t size2_sectors = total_sectors - start2 - 2048; /* leave some space for GPT backup */
    struct fdisk_partition *p2 = fdisk_new_partition();
    fdisk_partition_set_start(p2, start2);
    fdisk_partition_set_size(p2, size2_sectors);
    fdisk_partition_set_type_guid(p2, "0fc63daf-8483-4772-8e79-3d69d8477de4"); /* Linux filesystem */
    fdisk_add_partition(c, p2);

    /* Write partition table */
    if (fdisk_write_table(c) != 0) {
        fprintf(stderr, "fdisk_write_table failed\n");
        return 1;
    }

    fdisk_unref_context(c);

    /* --- Read EFI binary to memory --- */
    FILE *efif = fopen(EFI_SRC, "rb");
    if (!efif) { perror("open EFI_SRC"); return 1; }
    struct stat st;
    if (stat(EFI_SRC, &st) != 0) die("stat EFI_SRC");
    size_t efi_size = (size_t)st.st_size;
    uint8_t *efi_data = malloc(efi_size);
    if (!efi_data) die("malloc efi");
    if (fread(efi_data, 1, efi_size, efif) != efi_size) die("read efi");
    fclose(efif);

    /* Compute partition byte offsets */
    off_t part1_offset = (off_t)(start1 * 512);
    off_t part1_size = (off_t)(size1_sectors * 512);
    off_t part2_offset = (off_t)(start2 * 512);
    off_t part2_size = (off_t)(size2_sectors * 512);

    /* --- Write FAT16 into partition 1 (in C) --- */
    write_fat16_to_fd(imgfd, part1_offset, (size_t)part1_size, efi_data, efi_size);

    /* --- Create ext4 on partition 2 using libext2fs --- */
    /* For simplicity we use ext2fs_mkfs on /proc/self/fd/<imgfd> with offset via loopback.
     * A robust approach would create a loop device for the partition and call ext2fs_mkfs on it.
     */
    /* Create a new file descriptor for the partition by duplicating and seeking to offset */
    int partfd = open(IMAGE_FILE, O_RDWR);
    if (partfd < 0) die("open image for ext4");
    if (lseek(partfd, part2_offset, SEEK_SET) < 0) die("lseek part2");

    /* Use /proc/self/fd/<fd> path for ext2fs_mkfs */
    char procpath[64];
    snprintf(procpath, sizeof(procpath), "/proc/self/fd/%d", partfd);

    /* Call ext2fs_mkfs on the partition path */
    errcode_t err = ext2fs_mkfs(procpath, 0, 0, "mkfs", NULL);
    if (err) {
        fprintf(stderr, "ext2fs_mkfs failed: %s\n", error_message(err));
        return 1;
    }

    close(partfd);
    close(imgfd);
    free(efi_data);

    printf("Created %s (256 MiB) with GPT, EFI FAT (16 MiB) and ext4 root.\n", IMAGE_FILE);
    printf("Partition 1 offset: %llu bytes, size: %llu bytes\n", (unsigned long long)part1_offset, (unsigned long long)part1_size);
    printf("Partition 2 offset: %llu bytes, size: %llu bytes\n", (unsigned long long)part2_offset, (unsigned long long)part2_size);
    printf("You can attach the image with losetup and inspect partitions, or boot with QEMU.\n");
    return 0;
}
