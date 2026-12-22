#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>

#define SECTOR 4096

static uint32_t crc32_calc(const uint8_t *buf, size_t len) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        c ^= buf[i];
        for (int b = 0; b < 8; b++)
            c = (c >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(c & 1u)));
    }
    return ~c;
}

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const uint8_t *p) {
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}
static void wr32(uint8_t *p, uint32_t v) {
    p[0] = v & 0xff; p[1] = (v >> 8) & 0xff; p[2] = (v >> 16) & 0xff; p[3] = (v >> 24) & 0xff;
}

static int name_eq(const uint8_t *ent, const char *want) {
    size_t n = strlen(want);
    for (size_t i = 0; i < n; i++) {
        if (ent[56 + i * 2] != (uint8_t)want[i] || ent[56 + i * 2 + 1] != 0)
            return 0;
    }
    return ent[56 + n * 2] == 0 && ent[56 + n * 2 + 1] == 0;
}

static int pread_all(int fd, uint8_t *buf, size_t n, off_t off) {
    size_t got = 0;
    while (got < n) {
        ssize_t r = pread(fd, buf + got, n - got, off + (off_t)got);
        if (r <= 0) return -1;
        got += (size_t)r;
    }
    return 0;
}
static int pwrite_all(int fd, const uint8_t *buf, size_t n, off_t off) {
    size_t put = 0;
    while (put < n) {
        ssize_t r = pwrite(fd, buf + put, n - put, off + (off_t)put);
        if (r <= 0) return -1;
        put += (size_t)r;
    }
    return 0;
}

int main(int argc, char **argv) {
    const char *dev = (argc > 1) ? argv[1] : "/dev/block/sde";
    int dry = (argc > 2 && strcmp(argv[2], "--dry") == 0);

    int fd = open(dev, dry ? O_RDONLY : O_RDWR);
    if (fd < 0) { perror("open"); return 1; }

    uint8_t phdr[SECTOR], bhdr[SECTOR];
    if (pread_all(fd, phdr, SECTOR, SECTOR) != 0) { perror("read primary hdr"); return 1; }
    if (memcmp(phdr, "EFI PART", 8) != 0) { fprintf(stderr, "Not a GPT on %s\n", dev); return 1; }

    uint32_t hsz = rd32(phdr + 12);
    uint32_t hcrc_orig = rd32(phdr + 16);
    uint64_t alt_lba = rd64(phdr + 32);
    uint64_t pent_lba = rd64(phdr + 72);
    uint32_t nent = rd32(phdr + 80);
    uint32_t entsz = rd32(phdr + 84);
    uint32_t ecrc_orig = rd32(phdr + 88);

    if (hsz < 92 || hsz > SECTOR || entsz != 128 || nent > 256) {
        fprintf(stderr, "Unexpected GPT geometry hsz=%u nent=%u entsz=%u\n", hsz, nent, entsz);
        return 1;
    }

    uint8_t tmp[SECTOR];
    memcpy(tmp, phdr, hsz);
    wr32(tmp + 16, 0);
    if (crc32_calc(tmp, hsz) != hcrc_orig) {
        fprintf(stderr, "Primary header CRC mismatch!\n");
        return 1;
    }

    size_t etbl_bytes = (size_t)nent * entsz;
    size_t etbl_pad = ((etbl_bytes + SECTOR - 1) / SECTOR) * SECTOR;
    uint8_t *ents = calloc(1, etbl_pad);
    if (!ents) return 1;
    if (pread_all(fd, ents, etbl_pad, (off_t)(pent_lba * SECTOR)) != 0) { perror("read entries"); return 1; }
    if (crc32_calc(ents, etbl_bytes) != ecrc_orig) {
        fprintf(stderr, "Primary entries CRC mismatch!\n");
        return 1;
    }

    if (pread_all(fd, bhdr, SECTOR, (off_t)(alt_lba * SECTOR)) != 0) { perror("read backup hdr"); return 1; }
    if (memcmp(bhdr, "EFI PART", 8) != 0) { fprintf(stderr, "Bad backup GPT hdr!\n"); return 1; }
    uint32_t bhcrc_orig = rd32(bhdr + 16);
    memcpy(tmp, bhdr, hsz);
    wr32(tmp + 16, 0);
    if (crc32_calc(tmp, hsz) != bhcrc_orig) {
        fprintf(stderr, "Backup header CRC mismatch!\n");
        return 1;
    }
    uint64_t bent_lba = rd64(bhdr + 72);

    int idx_a = -1, idx_b = -1;
    for (uint32_t i = 0; i < nent; i++) {
        uint8_t *e = ents + i * entsz;
        if (name_eq(e, "boot_a")) idx_a = (int)i;
        if (name_eq(e, "boot_b")) idx_b = (int)i;
    }
    if (idx_a < 0 || idx_b < 0) {
        fprintf(stderr, "boot_a (%d) or boot_b (%d) not found!\n", idx_a, idx_b);
        return 1;
    }

    uint8_t *ea = ents + idx_a * entsz;
    uint8_t *eb = ents + idx_b * entsz;
    uint8_t a6 = ea[54], b6 = eb[54];
    printf("BEFORE: boot_a attr6=0x%02x (prio=%u act=%u tries=%u succ=%u)  boot_b attr6=0x%02x (prio=%u act=%u tries=%u succ=%u)\n",
           a6, a6 & 3, (a6 >> 2) & 1, (a6 >> 3) & 7, (a6 >> 6) & 1,
           b6, b6 & 3, (b6 >> 2) & 1, (b6 >> 3) & 7, (b6 >> 6) & 1);

    if (!((b6 >> 2) & 1)) {
        fprintf(stderr, "REFUSING: boot_b is NOT active yet! Switch to slot B first.\n");
        return 2;
    }

    /* Set boot_b tries=1, succ=0, unboot=0 (keep prio & active=1) -> 0x0f */
    uint8_t new_b6 = (uint8_t)((b6 & 0x07u) | (1u << 3));
    eb[54] = new_b6;
    /* Ensure boot_a remains bootable fallback (succ=1, unboot=0, tries>=1) */
    uint8_t new_a6 = (uint8_t)((a6 & 0x3fu) | 0x40u);
    if (((new_a6 >> 3) & 7) == 0) new_a6 |= (6u << 3);
    ea[54] = new_a6;

    printf("AFTER : boot_a attr6=0x%02x (prio=%u act=%u tries=%u succ=%u)  boot_b attr6=0x%02x (prio=%u act=%u tries=%u succ=%u)\n",
           new_a6, new_a6 & 3, (new_a6 >> 2) & 1, (new_a6 >> 3) & 7, (new_a6 >> 6) & 1,
           new_b6, new_b6 & 3, (new_b6 >> 2) & 1, (new_b6 >> 3) & 7, (new_b6 >> 6) & 1);

    if (dry) {
        printf("DRY RUN OK (no writes).\n");
        return 0;
    }

    uint32_t new_ecrc = crc32_calc(ents, etbl_bytes);
    wr32(phdr + 88, new_ecrc);
    wr32(phdr + 16, 0);
    wr32(phdr + 16, crc32_calc(phdr, hsz));

    wr32(bhdr + 88, new_ecrc);
    wr32(bhdr + 16, 0);
    wr32(bhdr + 16, crc32_calc(bhdr, hsz));

    if (pwrite_all(fd, ents, etbl_pad, (off_t)(pent_lba * SECTOR)) != 0 ||
        pwrite_all(fd, phdr, SECTOR, SECTOR) != 0 ||
        pwrite_all(fd, ents, etbl_pad, (off_t)(bent_lba * SECTOR)) != 0 ||
        pwrite_all(fd, bhdr, SECTOR, (off_t)(alt_lba * SECTOR)) != 0) {
        perror("write GPT");
        return 1;
    }
    fsync(fd);
    close(fd);
    printf("SET_TRIES1_OK! Next boot -> Slot B (once), following reboot -> auto fallback to Slot A!\n");
    return 0;
}
