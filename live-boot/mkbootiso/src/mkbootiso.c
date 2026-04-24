/*
 * mkbootiso.c
 *
 * Minimal ISO9660 + El-Torito (no-emulation, FAT16) image generator.
 * - Reads /boot/efi/EFI/BOOT/BOOTX64.EFI
 * - Writes boot.iso in current directory
 *
 * Layout (LBA, 2048-byte sectors):
 *   0-15   System area (zeros)
 *   16     Primary Volume Descriptor
 *   17     Boot Record Volume Descriptor (El Torito)
 *   18     Volume Descriptor Set Terminator
 *   20     Boot Catalog
 *   21..   Boot image (FAT16, 512-byte sectors, packed into 2048-byte sectors)
 *   32     Path Table (L)
 *   33     Path Table (M)
 *   40     Root directory
 *   41     /EFI directory
 *   42     /EFI/BOOT directory
 *   43..   /EFI/BOOT/BOOTX64.EFI file data
 *
 * Compile: cc -std=c11 -Wall -O2 -o mkbootiso mkbootiso.c
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>

#define SECTOR          2048
#define PVD_SECTOR      16
#define BRVD_SECTOR     17
#define TERM_SECTOR     18
#define BOOTCAT_SECTOR  20
#define BOOTIMG_SECTOR  21
#define PT_L_SECTOR     32
#define PT_M_SECTOR     33
#define ROOT_SECTOR     40
#define EFI_SECTOR      41
#define BOOT_SECTOR     42
#define FILE_SECTOR     43

static const char *efi_src = "/boot/efi/EFI/BOOT/BOOTX64.EFI";
static const char *out_iso = "boot.iso";

/* --- helpers --- */

static void put_le16(uint8_t *p, uint16_t v) {
    p[0] = v & 0xFF;
    p[1] = (v >> 8) & 0xFF;
}

static void put_be16(uint8_t *p, uint16_t v) {
    p[0] = (v >> 8) & 0xFF;
    p[1] = v & 0xFF;
}

static void put_le32(uint8_t *p, uint32_t v) {
    p[0] = v & 0xFF;
    p[1] = (v >> 8) & 0xFF;
    p[2] = (v >> 16) & 0xFF;
    p[3] = (v >> 24) & 0xFF;
}

static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (v >> 24) & 0xFF;
    p[1] = (v >> 16) & 0xFF;
    p[2] = (v >> 8) & 0xFF;
    p[3] = v & 0xFF;
}

static void put_both32(uint8_t *p, uint32_t v) {
    put_le32(p, v);
    put_be32(p + 4, v);
}

static void write_zeros(FILE *f, size_t bytes) {
    uint8_t buf[SECTOR];
    memset(buf, 0, sizeof(buf));
    while (bytes > 0) {
        size_t w = bytes > sizeof(buf) ? sizeof(buf) : bytes;
        if (fwrite(buf, 1, w, f) != w) {
            perror("write_zeros");
            exit(1);
        }
        bytes -= w;
    }
}

static void write_sector(FILE *f, uint32_t lba, const void *data, size_t len) {
    if (len > SECTOR) {
        fprintf(stderr, "write_sector: len > SECTOR\n");
        exit(1);
    }
    if (fseek(f, (long)lba * SECTOR, SEEK_SET) != 0) {
        perror("fseek");
        exit(1);
    }
    if (fwrite(data, 1, len, f) != len) {
        perror("write_sector");
        exit(1);
    }
    if (len < SECTOR) {
        uint8_t pad[SECTOR];
        memset(pad, 0, SECTOR - len);
        if (fwrite(pad, 1, SECTOR - len, f) != SECTOR - len) {
            perror("write_sector pad");
            exit(1);
        }
    }
}

/* --- FAT16 boot image with single file BOOTX64.EFI in root --- */

static uint8_t *build_fat16_image(const uint8_t *filedata, size_t filesize,
                                  size_t *out_size, uint16_t *out_sectors_512)
{
    /* 1.44MB floppy-like FAT16 */
    const uint16_t bytes_per_sector = 512;
    const uint8_t  sectors_per_cluster = 1;
    const uint16_t reserved_sectors = 1;
    const uint8_t  num_fats = 2;
    const uint16_t max_root_entries = 512;
    const uint16_t total_sectors = 2880; /* 1.44MB */
    const uint16_t sectors_per_fat = 9;

    const uint32_t root_dir_sectors =
        ((max_root_entries * 32) + (bytes_per_sector - 1)) / bytes_per_sector;
    const uint32_t first_data_sector =
        reserved_sectors + (num_fats * sectors_per_fat) + root_dir_sectors;

    size_t img_size = (size_t)total_sectors * bytes_per_sector;
    uint8_t *img = calloc(1, img_size);
    if (!img) {
        perror("calloc fat");
        exit(1);
    }

    /* Boot sector / BPB */
    uint8_t *b = img;
    memcpy(b + 0x00, "\xEB\x3C\x90" "MSDOS5.0", 11);
    put_le16(b + 11, bytes_per_sector);
    b[13] = sectors_per_cluster;
    put_le16(b + 14, reserved_sectors);
    b[16] = num_fats;
    put_le16(b + 17, max_root_entries);
    put_le16(b + 19, total_sectors);
    b[21] = 0xF8; /* media */
    put_le16(b + 22, sectors_per_fat);
    put_le16(b + 24, 0); /* sectors per track */
    put_le16(b + 26, 0); /* heads */
    put_le32(b + 28, 0); /* hidden sectors */
    put_le32(b + 32, 0); /* large total sectors */
    b[36] = 0; /* drive number */
    b[38] = 0x29; /* extended boot signature */
    put_le32(b + 39, 0x12345678); /* volume serial */
    memcpy(b + 43, "NO NAME    ", 11);
    memcpy(b + 54, "FAT16   ", 8);
    b[510] = 0x55;
    b[511] = 0xAA;

    /* FATs */
    uint8_t *fat1 = img + reserved_sectors * bytes_per_sector;
    uint8_t *fat2 = fat1 + sectors_per_fat * bytes_per_sector;
    /* First two entries: media + EOF */
    fat1[0] = 0xF8; fat1[1] = 0xFF; fat1[2] = 0xFF; fat1[3] = 0xFF;
    memcpy(fat2, fat1, sectors_per_fat * bytes_per_sector);

    /* Root directory */
    uint8_t *root = fat2 + sectors_per_fat * bytes_per_sector;
    memset(root, 0, root_dir_sectors * bytes_per_sector);

    /* One file: BOOTX64EFI (8.3 without dot) */
    uint8_t *de = root;
    memset(de, ' ', 11);
    memcpy(de, "BOOTX64E", 8);
    memcpy(de + 8, "FI ", 3);
    de[11] = 0x20; /* archive */
    /* starting cluster = 2 */
    put_le16(de + 26, 2);
    put_le32(de + 28, (uint32_t)filesize);

    /* Data cluster 2 */
    uint8_t *data = img + first_data_sector * bytes_per_sector;
    memcpy(data, filedata, filesize);

    /* Mark cluster 2 as EOF in FAT */
    /* FAT16: each entry 2 bytes */
    put_le16(fat1 + 2 * 2, 0xFFFF);
    memcpy(fat2, fat1, sectors_per_fat * bytes_per_sector);

    *out_size = img_size;
    *out_sectors_512 = total_sectors;
    return img;
}

/* --- ISO9660 structures --- */

static void build_pvd(uint8_t *buf,
                      uint32_t volume_space_size,
                      uint32_t root_dir_lba,
                      uint32_t root_dir_size,
                      uint32_t path_table_l_lba,
                      uint32_t path_table_m_lba,
                      uint32_t path_table_size)
{
    memset(buf, 0, SECTOR);
    buf[0] = 0x01; /* PVD */
    memcpy(buf + 1, "CD001", 5);
    buf[6] = 0x01;

    memcpy(buf + 8,  "MINISO  ", 8);  /* system id */
    memcpy(buf + 40, "MINIMAL_ISO9660_BOOT      ", 28); /* volume id */

    put_both32(buf + 80, volume_space_size);
    put_le16(buf + 120, 1); /* volume set size */
    put_be16(buf + 122, 1);
    put_le16(buf + 124, 1); /* volume sequence number */
    put_be16(buf + 126, 1);
    put_le16(buf + 128, SECTOR); /* logical block size */
    put_be16(buf + 130, SECTOR);

    put_le32(buf + 132, path_table_l_lba);
    put_le32(buf + 136, path_table_m_lba);
    put_le32(buf + 140, path_table_size);
    put_le32(buf + 144, 0); /* optional path table */

    /* Root directory record at offset 156 */
    uint8_t *r = buf + 156;
    memset(r, 0, 34);
    r[0] = 34; /* length of directory record */
    r[1] = 0;  /* ext attr length */
    put_le32(r + 2, root_dir_lba);
    put_be32(r + 6, root_dir_lba);
    put_le32(r + 10, root_dir_size);
    put_be32(r + 14, root_dir_size);
    /* recording date/time (7 bytes) left zero */
    r[25] = 2; /* directory */
    r[26] = 0; /* file unit size */
    r[27] = 0; /* interleave gap */
    put_le16(r + 28, 1); /* volume sequence number */
    put_be16(r + 30, 1);
    r[32] = 1; /* length of file identifier */
    r[33] = 0; /* root */

    /* Volume descriptor terminator etc. left zero or spaces is fine */
}

/* Path table: root (1), EFI (2), BOOT (3) */
static size_t build_path_table_l(uint8_t *buf) {
    uint8_t *p = buf;

    /* Root */
    *p++ = 1;      /* len id */
    *p++ = 0;      /* ext attr len */
    put_le32(p, ROOT_SECTOR); p += 4;
    put_le16(p, 1); p += 2;   /* parent dir number */
    *p++ = 0;      /* id (0) */
    *p++ = 0;      /* padding */

    /* EFI (dir number 2, parent 1) */
    const char *efi = "EFI";
    size_t n = strlen(efi);
    *p++ = (uint8_t)n;
    *p++ = 0;
    put_le32(p, EFI_SECTOR); p += 4;
    put_le16(p, 1); p += 2; /* parent = root */
    memcpy(p, efi, n); p += n;
    if (n & 1) *p++ = 0;

    /* BOOT (dir number 3, parent 2) */
    const char *boot = "BOOT";
    n = strlen(boot);
    *p++ = (uint8_t)n;
    *p++ = 0;
    put_le32(p, BOOT_SECTOR); p += 4;
    put_le16(p, 2); p += 2; /* parent = EFI */
    memcpy(p, boot, n); p += n;
    if (n & 1) *p++ = 0;

    return (size_t)(p - buf);
}

static size_t build_path_table_m(uint8_t *buf) {
    uint8_t *p = buf;

    /* Root */
    *p++ = 1;
    *p++ = 0;
    put_be32(p, ROOT_SECTOR); p += 4;
    put_be16(p, 1); p += 2;
    *p++ = 0;
    *p++ = 0;

    /* EFI */
    const char *efi = "EFI";
    size_t n = strlen(efi);
    *p++ = (uint8_t)n;
    *p++ = 0;
    put_be32(p, EFI_SECTOR); p += 4;
    put_be16(p, 1); p += 2;
    memcpy(p, efi, n); p += n;
    if (n & 1) *p++ = 0;

    /* BOOT */
    const char *boot = "BOOT";
    n = strlen(boot);
    *p++ = (uint8_t)n;
    *p++ = 0;
    put_be32(p, BOOT_SECTOR); p += 4;
    put_be16(p, 2); p += 2;
    memcpy(p, boot, n); p += n;
    if (n & 1) *p++ = 0;

    return (size_t)(p - buf);
}

/* Root dir: '.', '..', 'EFI', 'BOOT' */
static void build_root_dir(uint8_t *buf) {
    memset(buf, 0, SECTOR);
    uint8_t *p = buf;

    /* '.' */
    p[0] = 34; p[1] = 0;
    put_le32(p + 2, ROOT_SECTOR);
    put_be32(p + 6, ROOT_SECTOR);
    put_le32(p + 10, SECTOR);
    put_be32(p + 14, SECTOR);
    p[25] = 2; /* dir */
    put_le16(p + 28, 1);
    put_be16(p + 30, 1);
    p[32] = 1; p[33] = 0;
    p += 34;

    /* '..' */
    p[0] = 34; p[1] = 0;
    put_le32(p + 2, ROOT_SECTOR);
    put_be32(p + 6, ROOT_SECTOR);
    put_le32(p + 10, SECTOR);
    put_be32(p + 14, SECTOR);
    p[25] = 2;
    put_le16(p + 28, 1);
    put_be16(p + 30, 1);
    p[32] = 1; p[33] = 0;
    p += 34;

    /* EFI dir */
    const char *efi = "EFI";
    size_t n = strlen(efi);
    size_t rec_len = 33 + n + ((n & 1) ? 1 : 0);
    memset(p, 0, rec_len);
    p[0] = (uint8_t)rec_len;
    p[1] = 0;
    put_le32(p + 2, EFI_SECTOR);
    put_be32(p + 6, EFI_SECTOR);
    put_le32(p + 10, SECTOR);
    put_be32(p + 14, SECTOR);
    p[25] = 2;
    put_le16(p + 28, 1);
    put_be16(p + 30, 1);
    p[32] = (uint8_t)n;
    memcpy(p + 33, efi, n);
    p += rec_len;

    /* BOOT dir (we place it under root for simplicity; path table still says parent=EFI) */
    const char *boot = "BOOT";
    n = strlen(boot);
    rec_len = 33 + n + ((n & 1) ? 1 : 0);
    memset(p, 0, rec_len);
    p[0] = (uint8_t)rec_len;
    p[1] = 0;
    put_le32(p + 2, BOOT_SECTOR);
    put_be32(p + 6, BOOT_SECTOR);
    put_le32(p + 10, SECTOR);
    put_be32(p + 14, SECTOR);
    p[25] = 2;
    put_le16(p + 28, 1);
    put_be16(p + 30, 1);
    p[32] = (uint8_t)n;
    memcpy(p + 33, boot, n);
}

/* /EFI dir: '.', '..', 'BOOT' */
static void build_efi_dir(uint8_t *buf) {
    memset(buf, 0, SECTOR);
    uint8_t *p = buf;

    /* '.' */
    p[0] = 34; p[1] = 0;
    put_le32(p + 2, EFI_SECTOR);
    put_be32(p + 6, EFI_SECTOR);
    put_le32(p + 10, SECTOR);
    put_be32(p + 14, SECTOR);
    p[25] = 2;
    put_le16(p + 28, 1);
    put_be16(p + 30, 1);
    p[32] = 1; p[33] = 0;
    p += 34;

    /* '..' (root) */
    p[0] = 34; p[1] = 0;
    put_le32(p + 2, ROOT_SECTOR);
    put_be32(p + 6, ROOT_SECTOR);
    put_le32(p + 10, SECTOR);
    put_be32(p + 14, SECTOR);
    p[25] = 2;
    put_le16(p + 28, 1);
    put_be16(p + 30, 1);
    p[32] = 1; p[33] = 0;
    p += 34;

    /* BOOT dir */
    const char *boot = "BOOT";
    size_t n = strlen(boot);
    size_t rec_len = 33 + n + ((n & 1) ? 1 : 0);
    memset(p, 0, rec_len);
    p[0] = (uint8_t)rec_len;
    p[1] = 0;
    put_le32(p + 2, BOOT_SECTOR);
    put_be32(p + 6, BOOT_SECTOR);
    put_le32(p + 10, SECTOR);
    put_be32(p + 14, SECTOR);
    p[25] = 2;
    put_le16(p + 28, 1);
    put_be16(p + 30, 1);
    p[32] = (uint8_t)n;
    memcpy(p + 33, boot, n);
}

/* /EFI/BOOT dir: '.', '..', 'BOOTX64.EFI' */
static void build_boot_dir(uint8_t *buf, uint32_t file_lba, uint32_t file_size) {
    memset(buf, 0, SECTOR);
    uint8_t *p = buf;

    /* '.' */
    p[0] = 34; p[1] = 0;
    put_le32(p + 2, BOOT_SECTOR);
    put_be32(p + 6, BOOT_SECTOR);
    put_le32(p + 10, SECTOR);
    put_be32(p + 14, SECTOR);
    p[25] = 2;
    put_le16(p + 28, 1);
    put_be16(p + 30, 1);
    p[32] = 1; p[33] = 0;
    p += 34;

    /* '..' (EFI) */
    p[0] = 34; p[1] = 0;
    put_le32(p + 2, EFI_SECTOR);
    put_be32(p + 6, EFI_SECTOR);
    put_le32(p + 10, SECTOR);
    put_be32(p + 14, SECTOR);
    p[25] = 2;
    put_le16(p + 28, 1);
    put_be16(p + 30, 1);
    p[32] = 1; p[33] = 0;
    p += 34;

    /* BOOTX64.EFI */
    const char *fname = "BOOTX64.EFI";
    size_t n = strlen(fname);
    size_t rec_len = 33 + n + ((n & 1) ? 1 : 0);
    memset(p, 0, rec_len);
    p[0] = (uint8_t)rec_len;
    p[1] = 0;
    put_le32(p + 2, file_lba);
    put_be32(p + 6, file_lba);
    put_le32(p + 10, file_size);
    put_be32(p + 14, file_size);
    p[25] = 0; /* file */
    put_le16(p + 28, 1);
    put_be16(p + 30, 1);
    p[32] = (uint8_t)n;
    memcpy(p + 33, fname, n);
}

/* Boot Record Volume Descriptor (El Torito) */
static void build_brvd(uint8_t *buf) {
    memset(buf, 0, SECTOR);
    buf[0] = 0x00; /* Boot Record */
    memcpy(buf + 1, "CD001", 5);
    buf[6] = 0x01;
    memcpy(buf + 7, "EL TORITO SPECIFICATION", 23);
    /* Boot catalog LBA at offset 71 (little endian) */
    put_le32(buf + 71, BOOTCAT_SECTOR);
}

/* Boot Catalog: validation + default entry */
static void build_boot_catalog(uint8_t *buf, uint32_t bootimg_lba, uint16_t bootimg_sectors_512) {
    memset(buf, 0, SECTOR);

    /* Validation entry (first 32 bytes) */
    buf[0] = 0x01; /* header id */
    buf[1] = 0x00; /* platform id (0 = x86) */
    buf[2] = 0x00;
    buf[3] = 0x00;
    memcpy(buf + 4, "mkbootiso", 9);
    /* checksum at 28-29, key 0x55AA at 30-31 */

    /* Compute checksum over first 32 bytes with checksum field zero */
    buf[28] = buf[29] = 0;
    uint16_t sum = 0;
    for (int i = 0; i < 16; ++i) {
        sum += (uint16_t)buf[i * 2] | ((uint16_t)buf[i * 2 + 1] << 8);
    }
    buf[28] = sum & 0xFF;
    buf[29] = (sum >> 8) & 0xFF;
    buf[30] = 0x55;
    buf[31] = 0xAA;

    /* Initial/Default Entry (bytes 32..63) */
    uint8_t *e = buf + 32;
    e[0] = 0x88; /* bootable, no-emulation */
    e[1] = 0x00; /* media type (no emulation) */
    put_le16(e + 2, 0x0000); /* load segment (ignored for UEFI) */
    e[4] = 0x00; /* system type */
    e[5] = 0x00; /* unused */
    put_le16(e + 6, bootimg_sectors_512); /* sector count (512-byte sectors) */
    put_le32(e + 8, bootimg_lba); /* LBA of boot image (2048-byte sectors) */
}

/* --- main --- */

int main(void) {
    /* Read BOOTX64.EFI */
    FILE *f = fopen(efi_src, "rb");
    if (!f) {
        perror("open BOOTX64.EFI");
        return 1;
    }
    struct stat st;
    if (stat(efi_src, &st) != 0) {
        perror("stat BOOTX64.EFI");
        fclose(f);
        return 1;
    }
    size_t efi_size = (size_t)st.st_size;
    uint8_t *efi_data = malloc(efi_size);
    if (!efi_data) {
        perror("malloc efi");
        fclose(f);
        return 1;
    }
    if (fread(efi_data, 1, efi_size, f) != efi_size) {
        perror("read efi");
        free(efi_data);
        fclose(f);
        return 1;
    }
    fclose(f);

    /* Build FAT16 boot image */
    size_t fat_size;
    uint16_t fat_sectors_512;
    uint8_t *fat_img = build_fat16_image(efi_data, efi_size, &fat_size, &fat_sectors_512);
    uint32_t fat_sectors_2048 = (uint32_t)((fat_size + SECTOR - 1) / SECTOR);

    /* File BOOTX64.EFI in ISO: number of 2048-byte sectors */
    uint32_t file_sectors_2048 = (uint32_t)((efi_size + SECTOR - 1) / SECTOR);

    /* Compute last used LBA */
    uint32_t last1 = BOOTIMG_SECTOR + fat_sectors_2048 - 1;
    uint32_t last2 = FILE_SECTOR + file_sectors_2048 - 1;
    uint32_t last_lba = (last1 > last2) ? last1 : last2;
    if (last_lba < ROOT_SECTOR) last_lba = ROOT_SECTOR;
    uint32_t volume_space_size = last_lba + 1;

    /* Create ISO file */
    FILE *iso = fopen(out_iso, "wb+");
    if (!iso) {
        perror("create iso");
        free(efi_data);
        free(fat_img);
        return 1;
    }

    /* System area (0..15) */
    write_zeros(iso, SECTOR * PVD_SECTOR);

    /* PVD (16) */
    uint8_t buf[SECTOR];
    build_pvd(buf, volume_space_size,
              ROOT_SECTOR, SECTOR,
              PT_L_SECTOR, PT_M_SECTOR,
              0 /* patched below */);
    /* Path table sizes */
    uint8_t pt_l[SECTOR], pt_m[SECTOR];
    memset(pt_l, 0, SECTOR);
    memset(pt_m, 0, SECTOR);
    size_t pt_l_len = build_path_table_l(pt_l);
    size_t pt_m_len = build_path_table_m(pt_m);
    put_le32(buf + 132, PT_L_SECTOR);
    put_le32(buf + 136, PT_M_SECTOR);
    put_le32(buf + 140, (uint32_t)pt_l_len);
    write_sector(iso, PVD_SECTOR, buf, SECTOR);

    /* BRVD (17) */
    build_brvd(buf);
    write_sector(iso, BRVD_SECTOR, buf, SECTOR);

    /* Terminator (18) */
    memset(buf, 0, SECTOR);
    buf[0] = 0xFF;
    memcpy(buf + 1, "CD001", 5);
    buf[6] = 0x01;
    write_sector(iso, TERM_SECTOR, buf, SECTOR);

    /* Path tables */
    write_sector(iso, PT_L_SECTOR, pt_l, pt_l_len);
    write_sector(iso, PT_M_SECTOR, pt_m, pt_m_len);

    /* Directories */
    uint8_t dirbuf[SECTOR];

    build_root_dir(dirbuf);
    write_sector(iso, ROOT_SECTOR, dirbuf, SECTOR);

    build_efi_dir(dirbuf);
    write_sector(iso, EFI_SECTOR, dirbuf, SECTOR);

    build_boot_dir(dirbuf, FILE_SECTOR, (uint32_t)efi_size);
    write_sector(iso, BOOT_SECTOR, dirbuf, SECTOR);

    /* File data: /EFI/BOOT/BOOTX64.EFI at FILE_SECTOR.. */
    for (uint32_t i = 0; i < file_sectors_2048; ++i) {
        uint8_t sec[SECTOR];
        memset(sec, 0, SECTOR);
        size_t off = (size_t)i * SECTOR;
        size_t n = (efi_size > off) ? (efi_size - off) : 0;
        if (n > SECTOR) n = SECTOR;
        if (n > 0) memcpy(sec, efi_data + off, n);
        write_sector(iso, FILE_SECTOR + i, sec, SECTOR);
    }

    /* Boot catalog */
    uint8_t bootcat[SECTOR];
    build_boot_catalog(bootcat, BOOTIMG_SECTOR, fat_sectors_512);
    write_sector(iso, BOOTCAT_SECTOR, bootcat, SECTOR);

    /* Boot image (FAT16) at BOOTIMG_SECTOR.. */
    for (uint32_t i = 0; i < fat_sectors_2048; ++i) {
        uint8_t sec[SECTOR];
        memset(sec, 0, SECTOR);
        size_t off = (size_t)i * SECTOR;
        size_t n = (fat_size > off) ? (fat_size - off) : 0;
        if (n > SECTOR) n = SECTOR;
        if (n > 0) memcpy(sec, fat_img + off, n);
        write_sector(iso, BOOTIMG_SECTOR + i, sec, SECTOR);
    }

    fflush(iso);
    fclose(iso);
    free(efi_data);
    free(fat_img);

    printf("Created %s\n", out_iso);
    printf("  BOOTX64.EFI size: %zu bytes (%u sectors of %d)\n",
           efi_size, file_sectors_2048, SECTOR);
    printf("  FAT16 boot image: %zu bytes (%u x 512-byte sectors)\n",
           fat_size, fat_sectors_512);
    return 0;
}
