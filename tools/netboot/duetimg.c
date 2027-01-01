/*
 * duetimg.c — boot sectors for a DUET (legacy BIOS -> UEFI) disk image.
 *
 * The image is one active FAT32 partition at LBA 2048:
 *   MBR  = boot0 code (bytes 0-445) + partition table + 0x55AA
 *   PBR  = boot1f32 code with the BPB mformat wrote (bytes 3-89) kept,
 *          14 random bytes at 496-509 (DUET's BDS matches its boot volume
 *          by them; all zeros gives "BOOT MISMATCH!") + 0x55AA
 *
 * Usage:
 *   duetimg mbr  IMG BOOT0 SIZE_MB     create IMG (sparse, rounded up to whole
 *                                      255x63 cylinders), write its MBR, print
 *                                      the partition's sector count
 *   duetimg pbr  IMG BOOT1F32          merge boot1f32 into the formatted PBR
 *   duetimg clus SIZE_MB               print the sectors-per-cluster that
 *                                      gives a valid FAT32 (>= 65525 clusters)
 *
 * Between "mbr" and "pbr", format the partition:
 *   mformat -i IMG@@1048576 -F -c $(duetimg clus SIZE_MB) -T SECTORS ::
 */

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SECTOR        512
#define PART_LBA      2048u
#define BPB_START     3
#define BPB_END       90
#define SIG_OFF       496
#define SIG_LEN       14
#define FAT32_MIN_CLUSTERS 65525u
#define CYL_SECTORS   (255u * 63u)      /* one cylinder at the LBA geometry */
#define MAX_SIZE_MB   3072u             /* memdisk keeps the image below 4 GB */

static int die(const char *what, const char *arg)
{
    fprintf(stderr, "duetimg: %s%s%s\n", what, arg ? ": " : "",
            arg ? arg : "");
    return 1;
}

static int read_exact(const char *path, uint8_t *buf, size_t len, off_t off)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    ssize_t n = pread(fd, buf, len, off);
    close(fd);
    return n == (ssize_t)len ? 0 : -1;
}

static int write_exact(int fd, const uint8_t *buf, size_t len, off_t off)
{
    ssize_t n = pwrite(fd, buf, len, off);
    return n == (ssize_t)len ? 0 : -1;
}

static int parse_size_mb(const char *s, uint32_t *out)
{
    char *end = NULL;
    errno = 0;
    unsigned long v = strtoul(s, &end, 10);
    if (errno || !end || *end || v == 0 || v > MAX_SIZE_MB)
        return -1;
    *out = (uint32_t)v;
    return 0;
}

/* The image is rounded UP to whole 255x63 cylinders: memdisk (and any BIOS
 * that sizes a disk by CHS) reports cylinders * 16065 sectors, and a
 * partition that runs past that end is dropped by UEFI's partition driver
 * ("BOOT MISMATCH! BOOT FAIL!" under DUET). */
static uint32_t disk_sectors(uint32_t size_mb)
{
    uint32_t want = size_mb * (1024u * 1024u / SECTOR);
    return (want + CYL_SECTORS - 1) / CYL_SECTORS * CYL_SECTORS;
}

static uint32_t part_sectors(uint32_t size_mb)
{
    return disk_sectors(size_mb) - PART_LBA;
}

/* FAT32 needs at least 65525 clusters (a driver counts clusters to pick the
 * FAT type). Take the largest cluster, up to 64 sectors, that still leaves
 * that many. 0 = the image is too small for FAT32 even at 1 sector. */
static unsigned cluster_sectors(uint32_t size_mb)
{
    uint32_t secs = part_sectors(size_mb);
    unsigned best = 0;
    for (unsigned c = 1; c <= 64; c <<= 1) {
        /* ~1% of the partition goes to FATs + reserved sectors */
        if ((secs - secs / 100) / c >= FAT32_MIN_CLUSTERS)
            best = c;
    }
    return best;
}

static int cmd_clus(const char *size)
{
    uint32_t mb;
    if (parse_size_mb(size, &mb))
        return die("bad SIZE_MB", size);
    unsigned c = cluster_sectors(mb);
    if (!c)
        return die("image too small for FAT32 (need >= 40 MB)", size);
    printf("%u\n", c);
    return 0;
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static int cmd_mbr(const char *img, const char *boot0, const char *size)
{
    uint32_t mb;
    uint8_t mbr[SECTOR];

    if (parse_size_mb(size, &mb))
        return die("bad SIZE_MB", size);
    if (!cluster_sectors(mb))
        return die("image too small for FAT32 (need >= 40 MB)", size);

    memset(mbr, 0, sizeof mbr);
    if (read_exact(boot0, mbr, 446, 0))
        return die("cannot read 446 bytes of boot0", boot0);

    uint8_t *e = mbr + 446;          /* partition entry 1 */
    e[0] = 0x80;                     /* active */
    e[1] = 0xFE; e[2] = 0xFF; e[3] = 0xFF;   /* CHS: LBA only */
    e[4] = 0x0C;                     /* FAT32 LBA */
    e[5] = 0xFE; e[6] = 0xFF; e[7] = 0xFF;
    put_le32(e + 8, PART_LBA);
    put_le32(e + 12, part_sectors(mb));
    mbr[510] = 0x55;
    mbr[511] = 0xAA;

    int fd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return die("cannot create", img);
    if (ftruncate(fd, (off_t)disk_sectors(mb) * SECTOR) || write_exact(fd, mbr, SECTOR, 0)) {
        close(fd);
        return die("cannot write", img);
    }
    if (close(fd))
        return die("cannot close", img);
    printf("%u\n", part_sectors(mb));   /* for mformat -T */
    return 0;
}

static int cmd_pbr(const char *img, const char *boot1)
{
    uint8_t pbr[SECTOR], code[SECTOR], rnd[SIG_LEN];
    const off_t off = (off_t)PART_LBA * SECTOR;

    if (read_exact(boot1, code, SECTOR, 0))
        return die("boot1f32 must be at least 512 bytes", boot1);
    if (read_exact(img, pbr, SECTOR, off))
        return die("cannot read the partition's boot sector", img);
    if (memcmp(pbr + 82, "FAT32   ", 8) != 0)
        return die("partition is not formatted FAT32 (run mformat -F first)", img);
    if (read_exact("/dev/urandom", rnd, SIG_LEN, 0))
        return die("cannot read /dev/urandom", NULL);

    /* boot1f32 code everywhere except the BPB mformat wrote */
    memcpy(code + BPB_START, pbr + BPB_START, BPB_END - BPB_START);
    memcpy(code + SIG_OFF, rnd, SIG_LEN);
    int nonzero = 0;
    for (int i = 0; i < SIG_LEN; i++)
        nonzero |= rnd[i];
    if (!nonzero)
        code[SIG_OFF] = 1;           /* all-zero signature is rejected */
    code[510] = 0x55;
    code[511] = 0xAA;

    int fd = open(img, O_RDWR);
    if (fd < 0)
        return die("cannot open", img);
    if (write_exact(fd, code, SECTOR, off)) {
        close(fd);
        return die("cannot write the boot sector", img);
    }
    if (close(fd))
        return die("cannot close", img);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 5 && !strcmp(argv[1], "mbr"))
        return cmd_mbr(argv[2], argv[3], argv[4]);
    if (argc == 4 && !strcmp(argv[1], "pbr"))
        return cmd_pbr(argv[2], argv[3]);
    if (argc == 3 && !strcmp(argv[1], "clus"))
        return cmd_clus(argv[2]);
    fprintf(stderr,
            "usage: duetimg mbr IMG BOOT0 SIZE_MB\n"
            "       duetimg pbr IMG BOOT1F32\n"
            "       duetimg clus SIZE_MB\n");
    return 2;
}
