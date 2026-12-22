// SPDX-License-Identifier: BSD-2-Clause-Patent
// baldur-pack-sensors: runs on Android (root) to build SSCPACK1 directly from the tablet's
// live /vendor/etc/sensors, /odm/etc/sensor, /mnt/vendor/persist/sensors/registry, and /sys/devices/soc0
// onto the macOS ESP partition (EFI/DARWIN/baldur-sensors.pack) for SM8850 ADSP FastRPC.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define SSP_HEADER 32u
#define SSP_ENTRY 24u
#define SSP_MAX_ENTRIES 8192u
#define SSP_DIRECTORY 1u
#define MAX_FILE_BYTES (2u * 1024u * 1024u)

typedef struct {
    char *vpath;
    uint8_t *data;
    uint64_t size;
    uint32_t flags;
    uint32_t name_off;
    uint64_t data_off;
} Entry;

static Entry g_entries[SSP_MAX_ENTRIES];
static uint32_t g_count = 0;

static void die(const char *msg) {
    perror(msg);
    exit(1);
}

static int has_entry(const char *vpath) {
    for (uint32_t i = 0; i < g_count; ++i) {
        if (strcmp(g_entries[i].vpath, vpath) == 0) return 1;
    }
    return 0;
}

static void add_entry(const char *vpath, uint32_t flags, const uint8_t *data, uint64_t size) {
    if (g_count >= SSP_MAX_ENTRIES || has_entry(vpath)) return;
    Entry *e = &g_entries[g_count++];
    e->vpath = strdup(vpath);
    if (!e->vpath) die("strdup");
    e->flags = flags;
    e->size = size;
    if (size > 0 && data) {
        e->data = (uint8_t *)malloc((size_t)size);
        if (!e->data) die("malloc");
        memcpy(e->data, data, (size_t)size);
    } else {
        e->data = NULL;
    }
}

static void add_parents(const char *vpath) {
    char buf[512];
    size_t len = strlen(vpath);
    if (len >= sizeof(buf)) return;
    memcpy(buf, vpath, len + 1);
    for (char *p = buf + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            add_entry(buf, SSP_DIRECTORY, NULL, 0);
            *p = '/';
        }
    }
}

static void add_file_bytes(const char *vpath, const uint8_t *data, uint64_t size) {
    add_parents(vpath);
    add_entry(vpath, 0, data, size);
}

static void add_host_file(const char *hpath, const char *vpath) {
    int fd = open(hpath, O_RDONLY);
    if (fd < 0) return;
    uint8_t *buf = NULL;
    size_t cap = 4096, len = 0;
    buf = (uint8_t *)malloc(cap);
    if (!buf) { close(fd); die("malloc"); }
    for (;;) {
        if (len == cap) {
            if (cap >= MAX_FILE_BYTES) break;
            cap *= 2;
            if (cap > MAX_FILE_BYTES) cap = MAX_FILE_BYTES;
            buf = (uint8_t *)realloc(buf, cap);
            if (!buf) { close(fd); die("realloc"); }
        }
        ssize_t r = read(fd, buf + len, cap - len);
        if (r < 0) {
            if (errno == EINTR) continue;
            free(buf);
            close(fd);
            return;
        }
        if (r == 0) break;
        len += (size_t)r;
    }
    close(fd);
    add_file_bytes(vpath, buf, len);
    free(buf);
}

static void walk_dir(const char *hdir, const char *vdir) {
    DIR *d = opendir(hdir);
    if (!d) return;
    add_parents(vdir);
    add_entry(vdir, SSP_DIRECTORY, NULL, 0);
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        char hp[512], vp[512];
        if (snprintf(hp, sizeof(hp), "%s/%s", hdir, de->d_name) >= (int)sizeof(hp)) continue;
        if (snprintf(vp, sizeof(vp), "%s/%s", vdir, de->d_name) >= (int)sizeof(vp)) continue;
        struct stat st;
        if (stat(hp, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            walk_dir(hp, vp);
        } else if (S_ISREG(st.st_mode)) {
            add_host_file(hp, vp);
        }
    }
    closedir(d);
}

static int cmp_entry(const void *a, const void *b) {
    const Entry *ea = (const Entry *)a;
    const Entry *eb = (const Entry *)b;
    return strcmp(ea->vpath, eb->vpath);
}

static void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void put_le64(uint8_t *p, uint64_t v) {
    put_le32(p, (uint32_t)(v & 0xffffffffu));
    put_le32(p + 4, (uint32_t)(v >> 32));
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <output-pack-path>\n", argv[0]);
        return 2;
    }
    const char *out_path = argv[1];

    walk_dir("/vendor/etc/sensors", "/vendor/etc/sensors");
    walk_dir("/odm/etc/sensor", "/odm/etc/sensor");
    walk_dir("/mnt/vendor/persist/sensors", "/mnt/vendor/persist/sensors");
    if (!has_entry("/mnt/vendor/persist/sensors/registry")) {
        walk_dir("/persist/sensors", "/mnt/vendor/persist/sensors");
    }

    static const struct { const char *name; const char *fallback; } soc0_fields[] = {
        {"soc_id", "661\n"},
        {"revision", "2.0\n"},
        {"hw_platform", "QRD\n"},
        {"platform_version", "131072\n"},
        {"platform_subtype_id", "0\n"},
        {"platform_subtype", "Default\n"},
        {"family", "Snapdragon\n"},
        {"machine", "Kaanapali\n"},
    };
    add_parents("/sys/devices/soc0");
    add_entry("/sys/devices/soc0", SSP_DIRECTORY, NULL, 0);
    for (size_t i = 0; i < sizeof(soc0_fields) / sizeof(soc0_fields[0]); ++i) {
        char hp[256], vp[256];
        snprintf(hp, sizeof(hp), "/sys/devices/soc0/%s", soc0_fields[i].name);
        snprintf(vp, sizeof(vp), "/sys/devices/soc0/%s", soc0_fields[i].name);
        add_host_file(hp, vp);
        if (!has_entry(vp)) {
            add_file_bytes(vp, (const uint8_t *)soc0_fields[i].fallback, strlen(soc0_fields[i].fallback));
        }
    }

    if (g_count == 0) {
        fprintf(stderr, "baldur-pack-sensors: no sensor files found!\n");
        return 1;
    }

    qsort(g_entries, g_count, sizeof(Entry), cmp_entry);

    uint32_t names_bytes = 0;
    for (uint32_t i = 0; i < g_count; ++i) {
        g_entries[i].name_off = names_bytes;
        names_bytes += (uint32_t)strlen(g_entries[i].vpath) + 1u;
    }
    uint32_t table_bytes = g_count * SSP_ENTRY + names_bytes;
    uint64_t data_off = (uint64_t)SSP_HEADER + (uint64_t)table_bytes;
    uint32_t files = 0, reg_files = 0;
    for (uint32_t i = 0; i < g_count; ++i) {
        if (g_entries[i].flags & SSP_DIRECTORY) {
            g_entries[i].data_off = 0;
            g_entries[i].size = 0;
        } else {
            g_entries[i].data_off = data_off;
            data_off += g_entries[i].size;
            files++;
            if (strncmp(g_entries[i].vpath, "/mnt/vendor/persist/sensors/registry/registry/", 46) == 0)
                reg_files++;
        }
    }
    uint64_t total = data_off;

    uint8_t *table = (uint8_t *)calloc(1, table_bytes);
    if (!table) die("calloc");
    for (uint32_t i = 0; i < g_count; ++i) {
        uint8_t *e = table + (size_t)i * SSP_ENTRY;
        put_le64(e + 0, g_entries[i].data_off);
        put_le64(e + 8, g_entries[i].size);
        put_le32(e + 16, g_entries[i].name_off);
        put_le32(e + 20, g_entries[i].flags);
        memcpy(table + (size_t)g_count * SSP_ENTRY + g_entries[i].name_off,
               g_entries[i].vpath, strlen(g_entries[i].vpath) + 1);
    }
    uint32_t sum = 0;
    for (uint32_t i = 0; i < table_bytes; ++i) sum += table[i];

    uint8_t hdr[SSP_HEADER];
    memset(hdr, 0, sizeof(hdr));
    memcpy(hdr, "SSCPACK1", 8);
    put_le32(hdr + 8, g_count);
    put_le32(hdr + 12, names_bytes);
    put_le64(hdr + 16, total);
    put_le32(hdr + 24, sum);
    put_le32(hdr + 28, 0);

    FILE *fp = fopen(out_path, "wb");
    if (!fp) die(out_path);
    if (fwrite(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) die("fwrite hdr");
    if (fwrite(table, 1, table_bytes, fp) != table_bytes) die("fwrite table");
    for (uint32_t i = 0; i < g_count; ++i) {
        if (!(g_entries[i].flags & SSP_DIRECTORY) && g_entries[i].size > 0) {
            if (fwrite(g_entries[i].data, 1, (size_t)g_entries[i].size, fp) != (size_t)g_entries[i].size)
                die("fwrite data");
        }
    }
    if (fflush(fp) != 0 || fsync(fileno(fp)) != 0 || fclose(fp) != 0) die("close");
    free(table);
    printf("baldur-pack-sensors: wrote %s (%llu bytes, %u entries, %u files, %u persist-registry files)\n",
           out_path, (unsigned long long)total, g_count, files, reg_files);
    return 0;
}
