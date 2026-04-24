/* mkbootiso.c
 *
 * Minimal, but stricter ISO9660 + El-Torito no-emulation FAT16 image
 * - Reads /boot/efi/EFI/BOOT/BOOTX64.EFI
 * - Writes boot.iso
 *
 * Notes:
 * - FAT16 image contains directories EFI\BOOT\ and BOOTX64.EFI inside.
 * - El-Torito initial entry uses 0x88 (bootable, no-emulation).
 * - Boot image LBA is in 2048-byte sectors; sector count field in catalog is 512-byte sectors.
 *
 * Compile: cc -std=c11 -Wall -O2 -o mkbootiso mkbootiso.c
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>

#define SECTOR 2048
#define PVD_SECTOR 16
#define BRVD_SECTOR 17
#define TERM_SECTOR 18
#define BOOTCAT_SECTOR 20
#define BOOTIMG_SECTOR 21
#define PT_L_SECTOR 32
#define PT_M_SECTOR 33
#define ROOT_SECTOR 40
#define EFI_SECTOR 41
#define BOOT_SECTOR 42
#define FILE_SECTOR 43

static const char *efi_src = "/boot/efi/EFI/BOOT/BOOTX64.EFI";
static const char *out_iso = "boot.iso";

/* --- helpers --- */
static void put_le16(uint8_t *p, uint16_t v){ p[0]=v&0xFF; p[1]=(v>>8)&0xFF; }
static void put_be16(uint8_t *p, uint16_t v){ p[0]=(v>>8)&0xFF; p[1]=v&0xFF; }
static void put_le32(uint8_t *p, uint32_t v){ p[0]=v&0xFF; p[1]=(v>>8)&0xFF; p[2]=(v>>16)&0xFF; p[3]=(v>>24)&0xFF; }
static void put_be32(uint8_t *p, uint32_t v){ p[0]=(v>>24)&0xFF; p[1]=(v>>16)&0xFF; p[2]=(v>>8)&0xFF; p[3]=v&0xFF; }
static void put_both32(uint8_t *p, uint32_t v){ put_le32(p,v); put_be32(p+4,v); }

static void write_zeros(FILE *f, size_t bytes){
    uint8_t z[SECTOR];
    memset(z,0,SECTOR);
    while(bytes){
        size_t w = bytes>SECTOR?SECTOR:bytes;
        if(fwrite(z,1,w,f)!=w){ perror("write_zeros"); exit(1); }
        bytes -= w;
    }
}

static void write_sector(FILE *f, uint32_t lba, const void *data, size_t len){
    if(len>SECTOR){ fprintf(stderr,"sector overflow\n"); exit(1); }
    if(fseek(f,(long)lba*SECTOR,SEEK_SET)!=0){ perror("fseek"); exit(1); }
    if(fwrite(data,1,len,f)!=len){ perror("write"); exit(1); }
    if(len<SECTOR){
        uint8_t pad[SECTOR];
        memset(pad,0,SECTOR-len);
        if(fwrite(pad,1,SECTOR-len,f)!=(SECTOR-len)){ perror("pad"); exit(1); }
    }
}

/* --- Build a tiny FAT16 image that contains \EFI\BOOT\BOOTX64.EFI --- */
/* We'll create:
 * - root dir entry "EFI" -> cluster 2 (directory)
 * - cluster 2: directory entry "BOOT" -> cluster 3
 * - cluster 3: directory entry "BOOTX64.EFI" -> cluster 4 (file data)
 * - file data in cluster 4..n
 *
 * Use 512-byte sectors, 1 cluster per sector, 1.44MB layout (2880 sectors).
 */
static uint8_t *build_fat16_with_efi(const uint8_t *filedata, size_t filesize,
                                     size_t *out_size, uint16_t *out_sectors_512)
{
    const uint16_t bytes_per_sector = 512;
    const uint8_t sectors_per_cluster = 1;
    const uint16_t reserved = 1;
    const uint8_t num_fats = 2;
    const uint16_t max_root_entries = 512;
    const uint16_t total_sectors = 2880;
    const uint16_t sectors_per_fat = 9;

    const uint32_t root_dir_sectors = ((max_root_entries*32)+(bytes_per_sector-1))/bytes_per_sector;
    const uint32_t first_data_sector = reserved + (num_fats*sectors_per_fat) + root_dir_sectors;
    const uint32_t data_sectors = total_sectors - first_data_sector;
    const uint32_t count_of_clusters = data_sectors / sectors_per_cluster;

    size_t img_size = (size_t)total_sectors * bytes_per_sector;
    uint8_t *img = calloc(1, img_size);
    if(!img){ perror("calloc"); exit(1); }

    uint8_t *b = img;
    memcpy(b+0, "\xEB\x3C\x90" "MSDOS5.0", 11);
    put_le16(b+11, bytes_per_sector);
    b[13] = sectors_per_cluster;
    put_le16(b+14, reserved);
    b[16] = num_fats;
    put_le16(b+17, max_root_entries);
    put_le16(b+19, total_sectors);
    b[21] = 0xF8;
    put_le16(b+22, sectors_per_fat);
    put_le16(b+24, 0);
    put_le16(b+26, 0);
    put_le32(b+28, 0);
    put_le32(b+32, 0);
    b[36] = 0;
    b[38] = 0x29;
    put_le32(b+39, 0x12345678);
    memcpy(b+43, "NO NAME    ", 11);
    memcpy(b+54, "FAT16   ", 8);
    b[510]=0x55; b[511]=0xAA;

    uint8_t *fat1 = img + reserved*bytes_per_sector;
    uint8_t *fat2 = fat1 + sectors_per_fat*bytes_per_sector;
    fat1[0]=0xF8; fat1[1]=0xFF; fat1[2]=0xFF; fat1[3]=0xFF;
    memcpy(fat2, fat1, sectors_per_fat*bytes_per_sector);

    uint8_t *root = fat2 + sectors_per_fat*bytes_per_sector;
    memset(root,0,root_dir_sectors*bytes_per_sector);

    /* Root entry: "EFI" directory (8.3 -> "EFI     " name) */
    uint8_t *de = root;
    memset(de,' ',11);
    memcpy(de,"EFI     ",8);
    de[11] = 0x10; /* directory */
    put_le16(de+26, 2); /* starting cluster 2 */
    /* second root entry reserved for other uses */
    /* cluster 2: directory "BOOT" */
    uint8_t *cluster2 = img + (first_data_sector + (2-2))*bytes_per_sector; /* cluster N -> first_data_sector + (N-2) */
    memset(cluster2,0,bytes_per_sector);
    uint8_t *d2 = cluster2;
    /* '.' */
    d2[0]=34; d2[1]=0; put_le32(d2+2, 0); put_be32(d2+6,0); put_le32(d2+10,bytes_per_sector); put_be32(d2+14,bytes_per_sector); d2[25]=2; d2[32]=1; d2[33]=0;
    /* '..' */
    d2+=34;
    d2[0]=34; d2[1]=0; put_le32(d2+2, 0); put_be32(d2+6,0); put_le32(d2+10,bytes_per_sector); put_be32(d2+14,bytes_per_sector); d2[25]=2; d2[32]=1; d2[33]=0;
    d2+=34;
    /* "BOOT" directory entry in cluster2 */
    memset(d2,' ',11);
    memcpy(d2,"BOOT    ",8);
    d2[11]=0x10;
    put_le16(d2+26, 3); /* BOOT dir -> cluster 3 */

    /* cluster 3: BOOT directory, contains BOOTX64.EFI file entry */
    uint8_t *cluster3 = img + (first_data_sector + (3-2))*bytes_per_sector;
    memset(cluster3,0,bytes_per_sector);
    uint8_t *d3 = cluster3;
    /* '.' */
    d3[0]=34; d3[1]=0; put_le32(d3+2, 0); put_be32(d3+6,0); put_le32(d3+10,bytes_per_sector); put_be32(d3+14,bytes_per_sector); d3[25]=2; d3[32]=1; d3[33]=0;
    d3+=34;
    /* '..' */
    d3[0]=34; d3[1]=0; put_le32(d3+2, 0); put_be32(d3+6,0); put_le32(d3+10,bytes_per_sector); put_be32(d3+14,bytes_per_sector); d3[25]=2; d3[32]=1; d3[33]=0;
    d3+=34;
    /* File entry BOOTX64.EFI (8.3: BOOTX64E FI) -> we use 8.3 "BOOTX64E" + "FI " */
    memset(d3,' ',11);
    memcpy(d3,"BOOTX64E",8);
    memcpy(d3+8,"FI ",3);
    d3[11]=0x20; /* archive */
    put_le16(d3+26, 4); /* starting cluster 4 */
    put_le32(d3+28, (uint32_t)filesize);

    /* file data in cluster 4.. */
    uint8_t *data = img + (first_data_sector + (4-2))*bytes_per_sector;
    memcpy(data, filedata, filesize);

    /* mark FAT entries: cluster 2 -> next cluster for dir chain (none) mark EOF, cluster3 EOF, cluster4.. = chain for file */
    put_le16(fat1 + 2*2, 0xFFFF); /* cluster2 EOF */
    put_le16(fat1 + 3*2, 0xFFFF); /* cluster3 EOF */

    /* file clusters: compute how many clusters file needs */
    uint32_t file_clusters = (filesize + bytes_per_sector - 1) / bytes_per_sector;
    for(uint32_t i=0;i<file_clusters;i++){
        uint16_t cl = 4 + i;
        if(i+1==file_clusters) put_le16(fat1 + cl*2, 0xFFFF);
        else put_le16(fat1 + cl*2, (uint16_t)(cl+1));
    }
    memcpy(fat2, fat1, sectors_per_fat*bytes_per_sector);

    *out_size = img_size;
    *out_sectors_512 = total_sectors;
    return img;
}

/* --- ISO structures --- */

static void build_pvd(uint8_t *buf, uint32_t volume_space_size, uint32_t root_lba, uint32_t root_size, uint32_t pt_l_lba, uint32_t pt_m_lba, uint32_t pt_size){
    memset(buf,0,SECTOR);
    buf[0]=0x01; memcpy(buf+1,"CD001",5); buf[6]=0x01;
    memcpy(buf+8,"MINISO  ",8);
    memcpy(buf+40,"MINIMAL_ISO9660_BOOT      ",28);
    put_both32(buf+80, volume_space_size);
    put_le16(buf+120,1); put_be16(buf+122,1);
    put_le16(buf+124,1); put_be16(buf+126,1);
    put_le16(buf+128, SECTOR); put_be16(buf+130, SECTOR);
    put_le32(buf+132, pt_l_lba);
    put_le32(buf+136, pt_m_lba);
    put_le32(buf+140, pt_size);
    /* root dir record at 156 */
    uint8_t *r = buf+156;
    memset(r,0,34);
    r[0]=34; r[1]=0;
    put_le32(r+2, root_lba); put_be32(r+6, root_lba);
    put_le32(r+10, root_size); put_be32(r+14, root_size);
    r[25]=2; put_le16(r+28,1); put_be16(r+30,1);
    r[32]=1; r[33]=0;
}

/* path tables L and M */
static size_t build_path_table_l(uint8_t *buf){
    uint8_t *p=buf;
    /* root */
    *p++=1; *p++=0; put_le32(p, ROOT_SECTOR); p+=4; put_le16(p,1); p+=2; *p++=0; if(1&1) *p++=0;
    /* EFI */
    const char *efi="EFI"; size_t n=strlen(efi);
    *p++=(uint8_t)n; *p++=0; put_le32(p, EFI_SECTOR); p+=4; put_le16(p,1); p+=2; memcpy(p,efi,n); p+=n; if(n&1) *p++=0;
    /* BOOT */
    const char *boot="BOOT"; n=strlen(boot);
    *p++=(uint8_t)n; *p++=0; put_le32(p, BOOT_SECTOR); p+=4; put_le16(p,2); p+=2; memcpy(p,boot,n); p+=n; if(n&1) *p++=0;
    return (size_t)(p-buf);
}
static size_t build_path_table_m(uint8_t *buf){
    uint8_t *p=buf;
    *p++=1; *p++=0; put_be32(p, ROOT_SECTOR); p+=4; put_be16(p,1); p+=2; *p++=0; if(1&1) *p++=0;
    const char *efi="EFI"; size_t n=strlen(efi);
    *p++=(uint8_t)n; *p++=0; put_be32(p, EFI_SECTOR); p+=4; put_be16(p,1); p+=2; memcpy(p,efi,n); p+=n; if(n&1) *p++=0;
    const char *boot="BOOT"; n=strlen(boot);
    *p++=(uint8_t)n; *p++=0; put_be32(p, BOOT_SECTOR); p+=4; put_be16(p,2); p+=2; memcpy(p,boot,n); p+=n; if(n&1) *p++=0;
    return (size_t)(p-buf);
}

/* directories and file records */
static void build_root_dir(uint8_t *buf){
    memset(buf,0,SECTOR);
    uint8_t *p=buf;
    /* . */
    p[0]=34; p[1]=0; put_le32(p+2, ROOT_SECTOR); put_be32(p+6, ROOT_SECTOR); put_le32(p+10, SECTOR); put_be32(p+14, SECTOR); p[25]=2; put_le16(p+28,1); put_be16(p+30,1); p[32]=1; p[33]=0; p+=34;
    /* .. */
    p[0]=34; p[1]=0; put_le32(p+2, ROOT_SECTOR); put_be32(p+6, ROOT_SECTOR); put_le32(p+10, SECTOR); put_be32(p+14, SECTOR); p[25]=2; put_le16(p+28,1); put_be16(p+30,1); p[32]=1; p[33]=0; p+=34;
    /* EFI */
    const char *efi="EFI"; size_t n=strlen(efi); size_t rec=33+n+((n&1)?1:0);
    memset(p,0,rec); p[0]=(uint8_t)rec; p[1]=0; put_le32(p+2, EFI_SECTOR); put_be32(p+6, EFI_SECTOR); put_le32(p+10, SECTOR); put_be32(p+14, SECTOR); p[25]=2; put_le16(p+28,1); put_be16(p+30,1); p[32]=(uint8_t)n; memcpy(p+33,efi,n); p+=rec;
    /* BOOT (we keep BOOT under EFI logically but place record here) */
    const char *boot="BOOT"; n=strlen(boot); rec=33+n+((n&1)?1:0);
    memset(p,0,rec); p[0]=(uint8_t)rec; p[1]=0; put_le32(p+2, BOOT_SECTOR); put_be32(p+6, BOOT_SECTOR); put_le32(p+10, SECTOR); put_be32(p+14, SECTOR); p[25]=2; put_le16(p+28,1); put_be16(p+30,1); p[32]=(uint8_t)n; memcpy(p+33,boot,n);
}

static void build_efi_dir(uint8_t *buf){
    memset(buf,0,SECTOR);
    uint8_t *p=buf;
    p[0]=34; p[1]=0; put_le32(p+2, EFI_SECTOR); put_be32(p+6, EFI_SECTOR); put_le32(p+10, SECTOR); put_be32(p+14, SECTOR); p[25]=2; put_le16(p+28,1); put_be16(p+30,1); p[32]=1; p[33]=0; p+=34;
    p[0]=34; p[1]=0; put_le32(p+2, ROOT_SECTOR); put_be32(p+6, ROOT_SECTOR); put_le32(p+10, SECTOR); put_be32(p+14, SECTOR); p[25]=2; put_le16(p+28,1); put_be16(p+30,1); p[32]=1; p[33]=0; p+=34;
    const char *boot="BOOT"; size_t n=strlen(boot); size_t rec=33+n+((n&1)?1:0);
    memset(p,0,rec); p[0]=(uint8_t)rec; p[1]=0; put_le32(p+2, BOOT_SECTOR); put_be32(p+6, BOOT_SECTOR); put_le32(p+10, SECTOR); put_be32(p+14, SECTOR); p[25]=2; put_le16(p+28,1); put_be16(p+30,1); p[32]=(uint8_t)n; memcpy(p+33,boot,n);
}

static void build_boot_dir(uint8_t *buf, uint32_t file_lba, uint32_t file_size){
    memset(buf,0,SECTOR);
    uint8_t *p=buf;
    p[0]=34; p[1]=0; put_le32(p+2, BOOT_SECTOR); put_be32(p+6, BOOT_SECTOR); put_le32(p+10, SECTOR); put_be32(p+14, SECTOR); p[25]=2; put_le16(p+28,1); put_be16(p+30,1); p[32]=1; p[33]=0; p+=34;
    p[0]=34; p[1]=0; put_le32(p+2, EFI_SECTOR); put_be32(p+6, EFI_SECTOR); put_le32(p+10, SECTOR); put_be32(p+14, SECTOR); p[25]=2; put_le16(p+28,1); put_be16(p+30,1); p[32]=1; p[33]=0; p+=34;
    const char *fname="BOOTX64.EFI"; size_t n=strlen(fname); size_t rec=33+n+((n&1)?1:0);
    memset(p,0,rec); p[0]=(uint8_t)rec; p[1]=0; put_le32(p+2, file_lba); put_be32(p+6, file_lba); put_le32(p+10, file_size); put_be32(p+14, file_size); p[25]=0; put_le16(p+28,1); put_be16(p+30,1); p[32]=(uint8_t)n; memcpy(p+33,fname,n);
}

/* Boot Record Volume Descriptor */
static void build_brvd(uint8_t *buf){
    memset(buf,0,SECTOR);
    buf[0]=0x00; memcpy(buf+1,"CD001",5); buf[6]=0x01;
    memcpy(buf+7,"EL TORITO SPECIFICATION",23);
    put_le32(buf+71, BOOTCAT_SECTOR);
}

/* Boot Catalog: validation + initial/default entry */
static void build_boot_catalog(uint8_t *buf, uint32_t bootimg_lba, uint16_t bootimg_sectors_512){
    memset(buf,0,SECTOR);
    /* validation entry */
    buf[0]=0x01; buf[1]=0x00;
    memcpy(buf+4,"mkbootiso",8);
    buf[28]=buf[29]=0;
    uint16_t sum=0;
    for(int i=0;i<16;i++){
        sum += (uint16_t)buf[i*2] | ((uint16_t)buf[i*2+1]<<8);
    }
    buf[28]=sum&0xFF; buf[29]=(sum>>8)&0xFF;
    buf[30]=0x55; buf[31]=0xAA;
    /* initial entry */
    uint8_t *e = buf+32;
    e[0]=0x88; /* bootable, no-emulation */
    e[1]=0x00;
    put_le16(e+2,0x0000);
    e[4]=0x00; e[5]=0x00;
    put_le16(e+6, bootimg_sectors_512);
    put_le32(e+8, bootimg_lba);
}

/* --- main --- */
int main(void){
    FILE *f = fopen(efi_src,"rb");
    if(!f){ perror("open BOOTX64.EFI"); return 1; }
    struct stat st;
    if(stat(efi_src,&st)!=0){ perror("stat"); fclose(f); return 1; }
    size_t efi_size = (size_t)st.st_size;
    uint8_t *efi_data = malloc(efi_size);
    if(!efi_data){ perror("malloc"); fclose(f); return 1; }
    if(fread(efi_data,1,efi_size,f)!=efi_size){ perror("read"); free(efi_data); fclose(f); return 1; }
    fclose(f);

    size_t fat_size;
    uint16_t fat_sectors_512;
    uint8_t *fat_img = build_fat16_with_efi(efi_data, efi_size, &fat_size, &fat_sectors_512);
    uint32_t fat_sectors_2048 = (uint32_t)((fat_size + SECTOR - 1)/SECTOR);
    uint32_t file_sectors_2048 = (uint32_t)((efi_size + SECTOR - 1)/SECTOR);

    uint32_t last1 = BOOTIMG_SECTOR + fat_sectors_2048 - 1;
    uint32_t last2 = FILE_SECTOR + file_sectors_2048 - 1;
    uint32_t last_lba = (last1>last2)?last1:last2;
    if(last_lba < ROOT_SECTOR) last_lba = ROOT_SECTOR;
    uint32_t volume_space_size = last_lba + 1;

    FILE *iso = fopen(out_iso,"wb+");
    if(!iso){ perror("create iso"); free(efi_data); free(fat_img); return 1; }

    write_zeros(iso, SECTOR * PVD_SECTOR);

    uint8_t buf[SECTOR];
    uint8_t pt_l[SECTOR], pt_m[SECTOR];
    memset(pt_l,0,SECTOR); memset(pt_m,0,SECTOR);
    size_t pt_l_len = build_path_table_l(pt_l);
    size_t pt_m_len = build_path_table_m(pt_m);

    build_pvd(buf, volume_space_size, ROOT_SECTOR, SECTOR, PT_L_SECTOR, PT_M_SECTOR, (uint32_t)pt_l_len);
    write_sector(iso, PVD_SECTOR, buf, SECTOR);

    build_brvd(buf);
    write_sector(iso, BRVD_SECTOR, buf, SECTOR);

    memset(buf,0,SECTOR); buf[0]=0xFF; memcpy(buf+1,"CD001",5); buf[6]=0x01;
    write_sector(iso, TERM_SECTOR, buf, SECTOR);

    write_sector(iso, PT_L_SECTOR, pt_l, pt_l_len);
    write_sector(iso, PT_M_SECTOR, pt_m, pt_m_len);

    uint8_t dirbuf[SECTOR];
    build_root_dir(dirbuf); write_sector(iso, ROOT_SECTOR, dirbuf, SECTOR);
    build_efi_dir(dirbuf); write_sector(iso, EFI_SECTOR, dirbuf, SECTOR);
    build_boot_dir(dirbuf, FILE_SECTOR, (uint32_t)efi_size); write_sector(iso, BOOT_SECTOR, dirbuf, SECTOR);

    /* file data */
    for(uint32_t i=0;i<file_sectors_2048;i++){
        uint8_t sec[SECTOR]; memset(sec,0,SECTOR);
        size_t off = (size_t)i * SECTOR;
        size_t n = (efi_size>off)?(efi_size-off):0; if(n>SECTOR) n=SECTOR;
        if(n) memcpy(sec, efi_data+off, n);
        write_sector(iso, FILE_SECTOR + i, sec, SECTOR);
    }

    /* boot catalog */
    uint8_t bootcat[SECTOR]; memset(bootcat,0,SECTOR);
    build_boot_catalog(bootcat, BOOTIMG_SECTOR, fat_sectors_512);
    write_sector(iso, BOOTCAT_SECTOR, bootcat, SECTOR);

    /* boot image (FAT) */
    for(uint32_t i=0;i<fat_sectors_2048;i++){
        uint8_t sec[SECTOR]; memset(sec,0,SECTOR);
        size_t off = (size_t)i * SECTOR;
        size_t n = (fat_size>off)?(fat_size-off):0; if(n>SECTOR) n=SECTOR;
        if(n) memcpy(sec, fat_img+off, n);
        write_sector(iso, BOOTIMG_SECTOR + i, sec, SECTOR);
    }

    fflush(iso); fclose(iso);
    free(efi_data); free(fat_img);

    printf("Created %s\n", out_iso);
    printf("  BOOTX64.EFI: %zu bytes -> ISO sectors: %u\n", efi_size, file_sectors_2048);
    printf("  FAT16 boot image: %zu bytes -> 512-byte sectors: %u\n", fat_size, fat_sectors_512);
    return 0;
}
