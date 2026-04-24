/*
 * xubuntu_live_iso_refind.c
 *
 * Single-file C-Skeleton, das aus einem laufenden Xubuntu
 * ein UEFI-bootbares Live-ISO mit rEFInd erzeugt.
 *
 * Anforderungen:
 *   - Keine system()/exec*() Aufrufe
 *   - POSIX-Syscalls + libisofs
 *   - Vorhandenes ESP-Image mit rEFInd (esp.img)
 *
 * Kompilieren (Beispiel):
 *   gcc -Wall -O2 xubuntu_live_iso_refind.c -o xubuntu_live_iso_refind -lisofs
 *
 * WICHTIG:
 *   - Dies ist ein Skeleton, kein fertiger Distro-Builder.
 *   - SquashFS, initramfs, Overlay-Setup etc. sind bewusst ausgelassen
 *     und müssen bei Bedarf ergänzt werden.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/mman.h>
#include <utime.h>

/* libisofs */
#include <libisofs/libisofs.h>

#define STAGING_ROOT   "/tmp/liveiso"
#define STAGING_ROOTFS STAGING_ROOT "/rootfs"
#define STAGING_ESP    STAGING_ROOT "/esp.img"
#define OUTPUT_ISO     "/tmp/xubuntu-live-refind.iso"

/* Pfad zu deinem vorbereiteten ESP-Image mit rEFInd */
#define SOURCE_ESP_IMG "/opt/refind/esp.img"

/* Einfache Fehlerbehandlung */
static void die(const char *msg) {
    perror(msg);
    exit(EXIT_FAILURE);
}

/* Datei kopieren mit read()/write() */
static int copy_file(const char *src, const char *dst, mode_t mode)
{
    int in_fd = open(src, O_RDONLY);
    if (in_fd < 0) {
        fprintf(stderr, "copy_file: open src %s failed: %s\n", src, strerror(errno));
        return -1;
    }

    int out_fd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (out_fd < 0) {
        fprintf(stderr, "copy_file: open dst %s failed: %s\n", dst, strerror(errno));
        close(in_fd);
        return -1;
    }

    char buf[64 * 1024];
    ssize_t r;
    while ((r = read(in_fd, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < r) {
            ssize_t w = write(out_fd, buf + off, (size_t)(r - off));
            if (w < 0) {
                fprintf(stderr, "copy_file: write failed: %s\n", strerror(errno));
                close(in_fd);
                close(out_fd);
                return -1;
            }
            off += w;
        }
    }
    if (r < 0) {
        fprintf(stderr, "copy_file: read failed: %s\n", strerror(errno));
        close(in_fd);
        close(out_fd);
        return -1;
    }

    close(in_fd);
    close(out_fd);
    return 0;
}

/* Verzeichnis rekursiv kopieren (ohne /proc, /sys, /dev, /run, /tmp) */
static int copy_tree(const char *src_root, const char *dst_root)
{
    DIR *dir = opendir(src_root);
    if (!dir) {
        fprintf(stderr, "copy_tree: opendir %s failed: %s\n", src_root, strerror(errno));
        return -1;
    }

    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
            continue;

        char src_path[4096];
        char dst_path[4096];

        snprintf(src_path, sizeof(src_path), "%s/%s", src_root, de->d_name);
        snprintf(dst_path, sizeof(dst_path), "%s/%s", dst_root, de->d_name);

        struct stat st;
        if (lstat(src_path, &st) < 0) {
            fprintf(stderr, "copy_tree: lstat %s failed: %s\n", src_path, strerror(errno));
            closedir(dir);
            return -1;
        }

        /* Excludes: pseudo-FS etc. */
        if (S_ISDIR(st.st_mode)) {
            if (!strcmp(src_path, "/proc") ||
                !strcmp(src_path, "/sys")  ||
                !strcmp(src_path, "/dev")  ||
                !strcmp(src_path, "/run")  ||
                !strcmp(src_path, "/tmp")) {
                continue;
            }

            if (mkdir(dst_path, st.st_mode & 07777) < 0) {
                if (errno != EEXIST) {
                    fprintf(stderr, "copy_tree: mkdir %s failed: %s\n", dst_path, strerror(errno));
                    closedir(dir);
                    return -1;
                }
            }
            if (copy_tree(src_path, dst_path) < 0) {
                closedir(dir);
                return -1;
            }
        } else if (S_ISREG(st.st_mode)) {
            if (copy_file(src_path, dst_path, st.st_mode & 07777) < 0) {
                closedir(dir);
                return -1;
            }
        } else if (S_ISLNK(st.st_mode)) {
            char link_target[4096];
            ssize_t len = readlink(src_path, link_target, sizeof(link_target) - 1);
            if (len < 0) {
                fprintf(stderr, "copy_tree: readlink %s failed: %s\n", src_path, strerror(errno));
                closedir(dir);
                return -1;
            }
            link_target[len] = '\0';
            if (symlink(link_target, dst_path) < 0) {
                fprintf(stderr, "copy_tree: symlink %s -> %s failed: %s\n",
                        dst_path, link_target, strerror(errno));
                closedir(dir);
                return -1;
            }
        } else {
            /* Devices, FIFOs etc. hier ignorieren oder explizit behandeln */
            continue;
        }
    }

    closedir(dir);
    return 0;
}

/* Staging-Verzeichnisse anlegen */
static void ensure_dir(const char *path, mode_t mode)
{
    if (mkdir(path, mode) < 0) {
        if (errno != EEXIST)
            die("mkdir staging");
    }
}

/* ESP-Image in Staging kopieren */
static void stage_esp_image(void)
{
    struct stat st;
    if (stat(SOURCE_ESP_IMG, &st) < 0)
        die("stat SOURCE_ESP_IMG");

    if (copy_file(SOURCE_ESP_IMG, STAGING_ESP, 0644) < 0)
        die("copy esp.img");
}

/*
 * ISO-Erzeugung mit libisofs.
 *
 * Wir:
 *   - bauen einen IsoImage aus STAGING_ROOTFS
 *   - hängen STAGING_ESP als El-Torito-UEFI-Bootimage ein
 *   - schreiben OUTPUT_ISO
 *
 * ACHTUNG:
 *   - Dies ist ein vereinfachtes Beispiel. In der Praxis musst du
 *     Boot-Parameter, Pfade und Flags genauer setzen.
 */
static int create_iso_with_libisofs(void)
{
    int ret;
    IsoImage *image = NULL;
    IsoWriteOpts *wopts = NULL;
    IsoImageWriter *writer = NULL;
    IsoFilesystem *fs = NULL;
    IsoDir *root = NULL;
    IsoNode *node = NULL;
    IsoWriteImageSource *wsrc = NULL;
    IsoBoot *boot = NULL;

    /* libisofs initialisieren */
    ret = iso_init();
    if (ret < 0) {
        fprintf(stderr, "libisofs: iso_init failed: %d\n", ret);
        return -1;
    }

    /* Dateisystem aus STAGING_ROOTFS */
    ret = iso_fs_new_from_dir(STAGING_ROOTFS, &fs);
    if (ret < 0) {
        fprintf(stderr, "libisofs: iso_fs_new_from_dir failed: %d\n", ret);
        return -1;
    }

    /* Image erzeugen */
    ret = iso_image_new("XubuntuLiveRefind", &image);
    if (ret < 0) {
        fprintf(stderr, "libisofs: iso_image_new failed: %d\n", ret);
        return -1;
    }

    root = iso_image_get_root(image);

    /* komplettes FS unter / einhängen */
    ret = iso_tree_add_dir_rec(root, fs, "/", &node);
    if (ret < 0) {
        fprintf(stderr, "libisofs: iso_tree_add_dir_rec failed: %d\n", ret);
        return -1;
    }

    /* Boot-Objekt */
    ret = iso_image_get_boot(image, &boot);
    if (ret < 0) {
        fprintf(stderr, "libisofs: iso_image_get_boot failed: %d\n", ret);
        return -1;
    }

    /* ESP-Image als El-Torito-UEFI-Bootimage hinzufügen */
    ret = iso_boot_add_eltorito(boot,
                                STAGING_ESP,   /* Pfad zum ESP-Image */
                                0,             /* Platform-ID: 0xEF für UEFI, libisofs abstrahiert das */
                                1,             /* Bootable */
                                0,             /* Emulation: 0 = no emulation */
                                0,             /* Load segment (ignored for no emulation) */
                                0,             /* System type (0 = default) */
                                0);            /* Flags */
    if (ret < 0) {
        fprintf(stderr, "libisofs: iso_boot_add_eltorito failed: %d\n", ret);
        return -1;
    }

    /* Schreiboptionen */
    ret = iso_write_opts_new(&wopts, 0);
    if (ret < 0) {
        fprintf(stderr, "libisofs: iso_write_opts_new failed: %d\n", ret);
        return -1;
    }

    iso_write_opts_set_iso_level(wopts, 3);
    iso_write_opts_set_rockridge(wopts, 1);
    iso_write_opts_set_joliet(wopts, 1);
    iso_write_opts_set_eltorito(wopts, 1);
    iso_write_opts_set_efi_boot(wopts, 1); /* wichtig für UEFI */

    /* Writer erzeugen */
    ret = iso_image_create_burn_source(image, wopts, &wsrc);
    if (ret < 0) {
        fprintf(stderr, "libisofs: iso_image_create_burn_source failed: %d\n", ret);
        return -1;
    }

    /* ISO-Datei schreiben */
    int out_fd = open(OUTPUT_ISO, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out_fd < 0) {
        fprintf(stderr, "open OUTPUT_ISO failed: %s\n", strerror(errno));
        return -1;
    }

    char buf[64 * 1024];
    off_t pos = 0;
    while (1) {
        size_t to_read = sizeof(buf);
        ret = iso_write_image_source_read(wsrc, buf, &to_read);
        if (ret == ISO_END_OF_FILE) {
            break;
        } else if (ret < 0) {
            fprintf(stderr, "libisofs: read failed: %d\n", ret);
            close(out_fd);
            return -1;
        }

        size_t off = 0;
        while (off < to_read) {
            ssize_t w = write(out_fd, buf + off, to_read - off);
            if (w < 0) {
                fprintf(stderr, "write OUTPUT_ISO failed: %s\n", strerror(errno));
                close(out_fd);
                return -1;
            }
            off += (size_t)w;
        }
        pos += (off_t)to_read;
    }

    close(out_fd);

    /* Aufräumen (minimal) */
    iso_write_opts_free(wopts);
    iso_write_image_source_free(wsrc);
    iso_image_unref(image);
    iso_fs_unref(fs);
    iso_finish();

    return 0;
}

/* Rootfs-Staging aus ausgewählten Verzeichnissen aufbauen */
static int build_rootfs_staging(void)
{
    ensure_dir(STAGING_ROOT, 0755);
    ensure_dir(STAGING_ROOTFS, 0755);

    /* Du kannst hier selektiv Verzeichnisse hinzufügen */
    const char *dirs[] = {
        "/boot",
        "/etc",
        "/bin",
        "/sbin",
        "/lib",
        "/lib64",
        "/usr",
        /* ggf. "/home" selektiv */
    };
    size_t i;
    for (i = 0; i < sizeof(dirs)/sizeof(dirs[0]); ++i) {
        char dst[4096];
        snprintf(dst, sizeof(dst), "%s%s", STAGING_ROOTFS, dirs[i]);

        struct stat st;
        if (stat(dirs[i], &st) < 0) {
            fprintf(stderr, "WARN: skip %s (stat failed: %s)\n", dirs[i], strerror(errno));
            continue;
        }

        if (mkdir(dst, st.st_mode & 07777) < 0) {
            if (errno != EEXIST) {
                fprintf(stderr, "mkdir %s failed: %s\n", dst, strerror(errno));
                return -1;
            }
        }

        if (copy_tree(dirs[i], dst) < 0)
            return -1;
    }

    return 0;
}

int main(void)
{
    printf("Xubuntu Live-ISO mit rEFInd wird vorbereitet...\n");

    if (build_rootfs_staging() < 0) {
        fprintf(stderr, "Fehler beim Aufbau des Rootfs-Staging.\n");
        return EXIT_FAILURE;
    }

    printf("Rootfs-Staging fertig.\n");

    stage_esp_image();
    printf("ESP-Image mit rEFInd gestaged: %s\n", STAGING_ESP);

    if (create_iso_with_libisofs() < 0) {
        fprintf(stderr, "Fehler beim Erzeugen des ISO-Images.\n");
        return EXIT_FAILURE;
    }

    printf("ISO erzeugt: %s\n", OUTPUT_ISO);
    printf("Hinweis: Initramfs, SquashFS/Overlay und rEFInd-Konfiguration musst du ggf. noch anpassen.\n");

    return EXIT_SUCCESS;
}
