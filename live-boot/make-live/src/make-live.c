/* make_live_libs.c
   Bibliotheksbasiertes Gerüst zum Erstellen eines bootbaren USB-Sticks.
   GPT wird direkt geschrieben (ohne libparted). WARNING: destruktiv.
*/
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <fcntl.h>
#include <inttypes.h>
#include <time.h>
#include <sys/ioctl.h>
#include <linux/fs.h>

/* libblkid */
#include <blkid/blkid.h>
/* libmount */
#include <libmount/libmount.h>
/* libext2fs */
#include <ext2fs/ext2fs.h>
/* libarchive */
#include <archive.h>
#include <archive_entry.h>
/* libcurl */
#include <curl/curl.h>

#define SECTOR_SIZE 512
#define PARTITION_ENTRIES 128
#define PART_ENTRY_SIZE 128
#define EFI_PART_SIZE_BYTES (512ULL * 1024 * 1024) /* 512 MiB */

static void die(const char *fmt, ...) __attribute__((noreturn));
static void die(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    exit(EXIT_FAILURE);
}

static void ensure_root(void) {
    if (geteuid() != 0) die("Dieses Programm muss als root ausgeführt werden.\n");
}

/* --- CRC32 --- */
static uint32_t crc32_table[256];
static void init_crc32(void) {
    uint32_t poly = 0xEDB88320;
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t crc = i;
        for (int j = 0; j < 8; ++j)
            crc = (crc >> 1) ^ ((crc & 1) ? poly : 0);
        crc32_table[i] = crc;
    }
}
static uint32_t crc32(const void *buf, size_t len) {
    uint32_t crc = ~0u;
    const uint8_t *p = buf;
    while (len--) crc = (crc >> 8) ^ crc32_table[(crc ^ *p++) & 0xFF];
    return ~crc;
}

/* --- Device size helper --- */
static off_t get_dev_size(int fd, const char *devpath) {
    unsigned long long size = 0;
    if (ioctl(fd, BLKGETSIZE64, &size) == 0) return (off_t)size;
    struct stat st;
    if (fstat(fd, &st) == 0) return st.st_size;
    fprintf(stderr, "Unable to get device size for %s: %s\n", devpath, strerror(errno));
    return -1;
}

/* --- pwrite helper --- */
static void pwrite_all(int fd, const void *buf, size_t count, off_t offset) {
    ssize_t w;
    const uint8_t *p = buf;
    size_t left = count;
    while (left) {
        w = pwrite(fd, p, left, offset);
        if (w <= 0) {
            if (errno == EINTR) continue;
            fprintf(stderr, "pwrite failed: %s\n", strerror(errno));
            exit(EXIT_FAILURE);
        }
        left -= w;
        p += w;
        offset += w;
    }
}

/* --- GPT structures --- */
struct __attribute__((packed)) mbr_t {
    uint8_t bootcode[446];
    struct {
        uint8_t status;
        uint8_t chs_first[3];
        uint8_t type;
        uint8_t chs_last[3];
        uint32_t lba_first;
        uint32_t sectors;
    } part[4];
    uint16_t signature;
};

struct __attribute__((packed)) gpt_header_t {
    char signature[8];
    uint32_t revision;
    uint32_t header_size;
    uint32_t header_crc32;
    uint32_t reserved;
    uint64_t my_lba;
    uint64_t alternate_lba;
    uint64_t first_usable_lba;
    uint64_t last_usable_lba;
    uint8_t disk_guid[16];
    uint64_t part_entry_lba;
    uint32_t num_part_entries;
    uint32_t part_entry_size;
    uint32_t part_array_crc32;
    uint8_t reserved2[420];
};

struct __attribute__((packed)) gpt_entry_t {
    uint8_t type_guid[16];
    uint8_t unique_guid[16];
    uint64_t first_lba;
    uint64_t last_lba;
    uint64_t attrs;
    uint16_t name[36];
};

static void set_name_utf16le(gpt_entry_t *e, const char *name) {
    memset(e->name, 0, sizeof(e->name));
    for (size_t i = 0; i < strlen(name) && i < 35; ++i) e->name[i] = (uint16_t)name[i];
}

/* Fixed type GUIDs (raw byte order for GPT) */
static const uint8_t EFI_PART_TYPE[16] = {
    0x28,0x73,0x2A,0xC1, 0x1F,0xF8, 0xD2,0x11, 0xBA,0x4B, 0x00,0xA0,0xC9,0x3E,0xC9,0x3B
};
static const uint8_t LINUX_FS_TYPE[16] = {
    0xAF,0x3D,0xC6,0x0F, 0x83,0x84, 0x72,0x47, 0x8E,0x79, 0x3D,0x69, 0xD8,0x47,0x7D,0xE4
};

static void gen_guid(uint8_t out[16]) {
    srand((unsigned)time(NULL) ^ getpid());
    for (int i = 0; i < 16; ++i) out[i] = rand() & 0xFF;
    out[6] = (out[6] & 0x0F) | 0x40;
    out[8] = (out[8] & 0x3F) | 0x80;
}

/* --- GPT writer (from scratch) --- */
static void create_gpt_raw(const char *devpath) {
    int fd = open(devpath, O_RDWR | O_DIRECT);
    if (fd < 0) {
        fd = open(devpath, O_RDWR);
        if (fd < 0) die("open(%s) failed: %s\n", devpath, strerror(errno));
    }

    off_t dev_size = get_dev_size(fd, devpath);
    if (dev_size <= 0) { close(fd); die("Cannot determine device size\n"); }
    uint64_t total_sectors = dev_size / SECTOR_SIZE;
    if (total_sectors < 2048) { close(fd); die("Device too small for GPT\n"); }

    init_crc32();

    /* Protective MBR */
    struct mbr_t mbr;
    memset(&mbr, 0, sizeof(mbr));
    mbr.part[0].status = 0x00;
    memset(mbr.part[0].chs_first, 0xFF, 3);
    mbr.part[0].type = 0xEE;
    memset(mbr.part[0].chs_last, 0xFF, 3);
    mbr.part[0].lba_first = 1;
    mbr.part[0].sectors = (uint32_t)(total_sectors > 0xFFFFFFFF ? 0xFFFFFFFF : (uint32_t)total_sectors);
    mbr.signature = 0xAA55;
    pwrite_all(fd, &mbr, SECTOR_SIZE, 0);

    uint64_t primary_header_lba = 1;
    uint64_t part_array_lba = 2;
    uint32_t num_entries = PARTITION_ENTRIES;
    uint32_t entry_size = PART_ENTRY_SIZE;
    uint64_t part_array_sectors = ((uint64_t)num_entries * entry_size + SECTOR_SIZE - 1) / SECTOR_SIZE;
    uint64_t first_usable = part_array_lba + part_array_sectors;
    uint64_t last_usable = total_sectors - 1 - part_array_sectors - 1;
    if (first_usable >= last_usable) { close(fd); die("Not enough space for partitions\n"); }

    size_t part_array_bytes = (size_t)num_entries * entry_size;
    uint8_t *part_array = calloc(1, part_array_bytes);
    if (!part_array) { close(fd); die("OOM\n"); }
    gpt_entry_t *entries = (gpt_entry_t*)part_array;

    uint64_t efi_sectors = (EFI_PART_SIZE_BYTES + SECTOR_SIZE - 1) / SECTOR_SIZE;
    uint64_t p1_first = first_usable;
    uint64_t p1_last = p1_first + efi_sectors - 1;
    if (p1_last >= last_usable) { free(part_array); close(fd); die("Device too small for EFI partition\n"); }
    uint64_t p2_first = p1_last + 1;
    uint64_t p2_last = last_usable;

    memcpy(entries[0].type_guid, EFI_PART_TYPE, 16);
    gen_guid(entries[0].unique_guid);
    entries[0].first_lba = p1_first;
    entries[0].last_lba = p1_last;
    entries[0].attrs = 0;
    set_name_utf16le(&entries[0], "EFI");

    memcpy(entries[1].type_guid, LINUX_FS_TYPE, 16);
    gen_guid(entries[1].unique_guid);
    entries[1].first_lba = p2_first;
    entries[1].last_lba = p2_last;
    entries[1].attrs = 0;
    set_name_utf16le(&entries[1], "ROOT");

    uint32_t part_array_crc = crc32(part_array, part_array_bytes);

    gpt_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.signature, "EFI PART", 8);
    hdr.revision = 0x00010000;
    hdr.header_size = 92;
    hdr.header_crc32 = 0;
    hdr.reserved = 0;
    hdr.my_lba = primary_header_lba;
    hdr.alternate_lba = total_sectors - 1;
    hdr.first_usable_lba = first_usable;
    hdr.last_usable_lba = last_usable;
    gen_guid(hdr.disk_guid);
    hdr.part_entry_lba = part_array_lba;
    hdr.num_part_entries = num_entries;
    hdr.part_entry_size = entry_size;
    hdr.part_array_crc32 = part_array_crc;

    hdr.header_crc32 = 0;
    uint8_t hdr_buf[SECTOR_SIZE];
    memset(hdr_buf, 0, SECTOR_SIZE);
    memcpy(hdr_buf, &hdr, hdr.header_size);
    uint32_t hdr_crc = crc32(hdr_buf, hdr.header_size);
    hdr.header_crc32 = hdr_crc;

    off_t part_array_offset = (off_t)part_array_lba * SECTOR_SIZE;
    pwrite_all(fd, part_array, part_array_bytes, part_array_offset);

    memset(hdr_buf, 0, SECTOR_SIZE);
    memcpy(hdr_buf, &hdr, hdr.header_size);
    pwrite_all(fd, hdr_buf, SECTOR_SIZE, (off_t)primary_header_lba * SECTOR_SIZE);

    uint64_t backup_part_array_lba = total_sectors - 1 - part_array_sectors;
    off_t backup_part_array_offset = (off_t)backup_part_array_lba * SECTOR_SIZE;
    pwrite_all(fd, part_array, part_array_bytes, backup_part_array_offset);

    gpt_header_t bhdr = hdr;
    bhdr.my_lba = total_sectors - 1;
    bhdr.alternate_lba = primary_header_lba;
    bhdr.part_entry_lba = backup_part_array_lba;
    bhdr.header_crc32 = 0;
    memset(hdr_buf, 0, SECTOR_SIZE);
    memcpy(hdr_buf, &bhdr, bhdr.header_size);
    uint32_t bhdr_crc = crc32(hdr_buf, bhdr.header_size);
    bhdr.header_crc32 = bhdr_crc;
    memset(hdr_buf, 0, SECTOR_SIZE);
    memcpy(hdr_buf, &bhdr, bhdr.header_size);
    pwrite_all(fd, hdr_buf, SECTOR_SIZE, (off_t)bhdr.my_lba * SECTOR_SIZE);

    fsync(fd);
    free(part_array);
    close(fd);

    printf("GPT written to %s\n", devpath);
    printf("Partitions:\n");
    printf("  1: EFI   LBA %" PRIu64 " - %" PRIu64 " (approx %" PRIu64 " MiB)\n",
           p1_first, p1_last, (p1_last - p1_first + 1) * SECTOR_SIZE / (1024*1024));
    printf("  2: ROOT  LBA %" PRIu64 " - %" PRIu64 " (approx %" PRIu64 " MiB)\n",
           p2_first, p2_last, (p2_last - p2_first + 1) * SECTOR_SIZE / (1024*1024));
}

/* --- ext4 formatieren mit libext2fs --- */
static void make_ext4(const char *devpath) {
    errcode_t retval;
    retval = ext2fs_mkfs(devpath, 0, 0, 0, NULL, NULL);
    if (retval) die("ext2fs_mkfs failed: %s\n", error_message(retval));
}

/* FAT32 formatieren: Platzhalter.
   Implementiere mit libguestfs/libfat oder rufe mkfs.fat extern auf.
*/
static void make_fat32_placeholder(const char *devpath) {
    fprintf(stderr, "FAT32 format placeholder for %s — implement with libguestfs/libfat\n", devpath);
    die("FAT32-Formatierung nicht implementiert. Bitte libguestfs/libfat nutzen.\n");
}

/* Mounten mit libmount (vereinfachte Variante) */
static void mount_device(const char *devpath, const char *target, const char *fstype) {
    struct libmnt_context *c = mnt_new_context();
    if (!c) die("mnt_new_context failed\n");
    if (mnt_context_set_source(c, devpath) < 0) die("mnt_context_set_source failed\n");
    if (mnt_context_set_target(c, target) < 0) die("mnt_context_set_target failed\n");
    if (fstype && mnt_context_set_fstype(c, fstype) < 0) die("mnt_context_set_fstype failed\n");
    if (mnt_context_set_options(c, "defaults") < 0) die("mnt_context_set_options failed\n");
    if (mnt_context_mount(c) < 0) die("mount failed for %s -> %s\n", devpath, target);
    mnt_free_context(c);
}

/* UUID ermitteln mit libblkid */
static void get_uuid(const char *devpath, char *out_uuid, size_t len) {
    const char *uuid = blkid_get_tag_value(NULL, "UUID", devpath);
    if (!uuid) die("blkid_get_tag_value(UUID) failed for %s\n", devpath);
    strncpy(out_uuid, uuid, len-1);
    out_uuid[len-1] = '\0';
    free((void*)uuid);
}

/* Kopieren des Root-Dateisystems: Platzhalter für libarchive-Implementierung */
static void copy_root_to(const char *dest_root) {
    fprintf(stderr, "copy_root_to: Platzhalter. Implementiere mit libarchive (archive_read_disk/archive_write_disk).\n");
    die("Dateikopie nicht implementiert (libarchive). Bitte implementieren.\n");
}

/* rEFInd herunterladen und installieren: Platzhalter */
static void download_and_install_refind(const char *efi_mountpoint) {
    fprintf(stderr, "download_and_install_refind: Platzhalter. Implementiere mit libcurl + libarchive.\n");
    die("rEFInd-Download/Install nicht implementiert.\n");
}

/* fstab und refind.conf schreiben */
static void write_fstab_and_refind(const char *root_uuid, const char *efi_uuid, const char *mount_root) {
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/etc/fstab", mount_root);
    FILE *f = fopen(path, "w");
    if (!f) die("fopen %s: %s\n", path, strerror(errno));
    fprintf(f, "UUID=%s / ext4 defaults,errors=remount-ro 0 1\n", root_uuid);
    fprintf(f, "UUID=%s /boot/efi vfat umask=0077 0 1\n", efi_uuid);
    fclose(f);

    snprintf(path, sizeof(path), "%s/boot/efi/EFI/refind/refind.conf", mount_root);
    FILE *r = fopen(path, "w");
    if (!r) die("fopen %s: %s\n", path, strerror(errno));
    fprintf(r, "timeout 20\nscanfor internal,external\n");
    fprintf(r, "menuentry \"Xubuntu (USB)\" {\n");
    fprintf(r, "  loader /vmlinuz\n  initrd /initrd.img\n  options \"root=UUID=%s ro quiet splash\"\n}\n", root_uuid);
    fclose(r);
}

/* --- main --- */
int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "Usage: %s /dev/sdX\n", argv[0]);
        return 2;
    }
    ensure_root();
    const char *dev = argv[1];

    /* 1) GPT direkt schreiben */
    create_gpt_raw(dev);

    /* 2) Partition device names (einfacher Ansatz: append 1/2) */
    char efi_part[128], root_part[128];
    snprintf(efi_part, sizeof(efi_part), "%s1", dev);
    snprintf(root_part, sizeof(root_part), "%s2", dev);

    /* Hinweis: Auf manchen Systemen (z. B. NVMe) lauten Partitionen /dev/nvme0n1p1.
       Der Aufrufer muss ggf. das korrekte Partitionsdevice prüfen. */

    /* 3) Formatieren */
    make_fat32_placeholder(efi_part); /* implementieren mit libguestfs/libfat */
    make_ext4(root_part);

    /* 4) Mounten */
    if (mkdir("/mnt/usb_root", 0755) && errno != EEXIST) die("mkdir usb_root failed\n");
    if (mkdir("/mnt/usb_root/boot", 0755) && errno != EEXIST) die("mkdir usb_root/boot failed\n");
    if (mkdir("/mnt/usb_root/boot/efi", 0755) && errno != EEXIST) die("mkdir usb_root/boot/efi failed\n");
    mount_device(root_part, "/mnt/usb_root", "ext4");
    mount_device(efi_part, "/mnt/usb_root/boot/efi", "vfat");

    /* 5) Kopieren */
    copy_root_to("/mnt/usb_root");

    /* 6) UUIDs ermitteln */
    char root_uuid[128], efi_uuid[128];
    get_uuid(root_part, root_uuid, sizeof(root_uuid));
    get_uuid(efi_part, efi_uuid, sizeof(efi_uuid));

    /* 7) rEFInd herunterladen und installieren */
    download_and_install_refind("/mnt/usb_root/boot/efi");

    /* 8) fstab + refind.conf */
    write_fstab_and_refind(root_uuid, efi_uuid, "/mnt/usb_root");

    /* 9) sync + unmount */
    sync();
    if (umount("/mnt/usb_root/boot/efi") && errno) fprintf(stderr, "umount efi failed: %s\n", strerror(errno));
    if (umount("/mnt/usb_root") && errno) fprintf(stderr, "umount root failed: %s\n", strerror(errno));

    fprintf(stderr, "Fertig (einige Teile sind Platzhalter). Bitte implementiere FAT32-Format, Kopie und rEFInd-Download mit den genannten Bibliotheken.\n");
    return 0;
}
