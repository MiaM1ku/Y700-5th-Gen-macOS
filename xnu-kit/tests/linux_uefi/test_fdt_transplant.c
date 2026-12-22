/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit tests for LinuxFdtTransplant.h and struct handoff ABI. */
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "Handoff.h"
#include "LinuxFdtTransplant.h"

extern int         fdt_check_full(const void *fdt, size_t bufsize);
extern int         fdt_open_into(const void *fdt, void *buf, int bufsize);
extern int         fdt_pack(void *fdt);
extern int         fdt_path_offset(const void *fdt, const char *path);
extern const void *fdt_getprop(const void *fdt, int nodeoffset, const char *name, int *lenp);

static uint32_t read_be32(const void *p)
{
    const uint8_t *b = (const uint8_t *)p;
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | (uint32_t)b[3];
}

static uint8_t *slurp(const char *path, size_t *len_out)
{
    FILE *fp = fopen(path, "rb");
    assert(fp != NULL && fseek(fp, 0, SEEK_END) == 0);
    long sz = ftell(fp);
    assert(sz > 64 && fseek(fp, 0, SEEK_SET) == 0);
    uint8_t *buf = malloc((size_t)sz);
    assert(buf != NULL && fread(buf, 1, (size_t)sz, fp) == (size_t)sz);
    fclose(fp);
    *len_out = (size_t)sz;
    return buf;
}

static void assert_same_prop(const void *a, const char *ap, const void *b, const char *bp, const char *name)
{
    int alen = 0, blen = 0;
    const void *av = fdt_getprop(a, fdt_path_offset(a, ap), name, &alen);
    const void *bv = fdt_getprop(b, fdt_path_offset(b, bp), name, &blen);
    assert(av != NULL && bv != NULL && alen == blen && memcmp(av, bv, (size_t)alen) == 0);
}

int main(int argc, char **argv)
{
    assert(argc == 3);
    struct handoff legacy = { .magic = 0, .size = sizeof(legacy), .fdt = argv };
    struct handoff short_h = { .magic = HANDOFF_MAGIC, .size = 48u, .fdt = argv };
    struct handoff full_h  = { .magic = HANDOFF_MAGIC, .size = sizeof(full_h), .fdt = argv };
    assert(!HANDOFF_HAS(&legacy, fdt) && !HANDOFF_HAS(&short_h, fdt) && HANDOFF_HAS(&full_h, fdt));
    assert(HANDOFF_HAS(&short_h, panel_gpio));

    size_t abl_len = 0, lnx_len = 0;
    uint8_t *abl = slurp(argv[1], &abl_len);
    uint8_t *lnx = slurp(argv[2], &lnx_len);
    assert(fdt_check_full(abl, abl_len) == 0 && fdt_check_full(lnx, lnx_len) == 0);

    int ph_len = 0;
    assert(read_be32(fdt_getprop(abl, fdt_path_offset(abl, "/hypervisor"), "phandle", &ph_len)) == 0x56du);
    assert(read_be32(fdt_getprop(abl, fdt_path_offset(abl, "/hypervisor/qcom,gh-watchdog"), "phandle", &ph_len)) == 0x56eu);

    size_t cap = lnx_len + 65536u;
    uint8_t *dst = calloc(1, cap);
    assert(dst != NULL && fdt_open_into(lnx, dst, (int)cap) == 0);
    assert(linux_fdt_transplant(abl, dst) == 0);
    assert(linux_fdt_set_installed_os(dst, 0x0Eu) == 0 && fdt_pack(dst) == 0);
    assert(fdt_check_full(dst, read_be32(dst + 4)) == 0);

    assert(fdt_getprop(dst, fdt_path_offset(dst, "/hypervisor"), "phandle", &ph_len) == NULL);
    assert(fdt_getprop(dst, fdt_path_offset(dst, "/hypervisor/qcom,gh-watchdog"), "phandle", &ph_len) == NULL);
    assert_same_prop(abl, "/hypervisor/qcom,gunyah-vm", dst, "/hypervisor/qcom,gunyah-vm", "qcom,vmid");
    assert_same_prop(abl, "/hypervisor/qcom,resource-manager-rpc@2034e3c262fe94d4",
                     dst, "/hypervisor/qcom,resource-manager-rpc@2034e3c262fe94d4", "reg");
    assert_same_prop(abl, "/ddr-regions", dst, "/ddr-regions", "region2");
    assert(fdt_path_offset(dst, "/memory@a0000000") < 0);
    assert_same_prop(abl, "/memory", dst, "/memory", "reg");
    assert_same_prop(abl, "/memory", dst, "/memory", "ddr_device_type");
    assert_same_prop(lnx, "/reserved-memory/splash@fc800000", dst, "/reserved-memory/splash@fc800000", "reg");
    assert(fdt_getprop(dst, fdt_path_offset(dst, "/chosen"), "bootargs", &ph_len) == NULL);
    const void *inv = fdt_getprop(dst, fdt_path_offset(dst, "/chosen"), "baldur,installed-os", &ph_len);
    assert(inv != NULL && ph_len == 4 && read_be32(inv) == 0x0Eu);

    /* Idempotence, overwrite, and tight-buffer error handling. */
    assert(fdt_open_into(dst, dst, (int)cap) == 0 && linux_fdt_transplant(abl, dst) == 0 &&
           linux_fdt_set_installed_os(dst, 0x0Cu) == 0 && fdt_pack(dst) == 0);
    assert(fdt_check_full(dst, read_be32(dst + 4)) == 0);
    inv = fdt_getprop(dst, fdt_path_offset(dst, "/chosen"), "baldur,installed-os", &ph_len);
    assert(inv != NULL && ph_len == 4 && read_be32(inv) == 0x0Cu);
    uint8_t *tight = malloc(lnx_len);
    memcpy(tight, lnx, lnx_len);
    assert(linux_fdt_transplant(abl, tight) < 0);
    assert(linux_fdt_set_installed_os(tight, 0x0Eu) < 0);
    assert(linux_fdt_set_installed_os(NULL, 0x0Eu) < 0);

    free(tight);
    free(dst);
    free(lnx);
    free(abl);
    return 0;
}
