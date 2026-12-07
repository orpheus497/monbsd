/*
 * Pure-logic test for the PCIe capability walk and PCIOCGETCONF paging in
 * src/monbsd.c. It interposes ioctl(2) with a fake kernel that implements
 * the documented PCIOCGETCONF / PCIOCREAD contract (sys/pciio.h,
 * sys/dev/pci/pci_user.c), so it runs without PCI hardware or privileges.
 * Exit codes: 0 ok, 1 failure.
 */
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/pciio.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define main monbsd_main
#include "../src/monbsd.c"
#undef main

#define NDEV 150                 /* > one 64-entry batch: forces MORE_DEVS paging */
static uint8_t cfg[NDEV][256];   /* fake config space per function */
static int fake_ndev = NDEV;
static int fake_list_changed_once = 0;
static int fake_getconf_calls = 0;

static void put16(uint8_t *c, int off, unsigned v) { c[off] = v & 0xff; c[off + 1] = v >> 8; }

/* dev 0: PCIe endpoint, PM cap first, ASPM L1 on.  dev 1: legacy PCI, no caps.
 * dev 2: PCIe, ASPM off, cap list starts at 0x50.  dev 3: malformed circular list.
 * dev 4: PCIe present but only reachable through a cap id of 0x10 at 0xa0 (end of list). */
static void build(void) {
    memset(cfg, 0, sizeof(cfg));
    for (int i = 0; i < NDEV; i++) put16(cfg[i], PCIR_STATUS, 0);   /* no cap list by default */
    /* dev 0 */
    put16(cfg[0], PCIR_STATUS, PCIM_STATUS_CAPPRESENT); cfg[0][PCIR_CAP_PTR] = 0x40;
    put16(cfg[0], 0x40, 0x01 | (0x70 << 8));              /* PM -> 0x70 */
    put16(cfg[0], 0x70, PCIY_EXPRESS | (0x00 << 8));      /* PCIe, end */
    put16(cfg[0], 0x70 + PCIER_LINK_CTL, PCIEM_LINK_CTL_ASPMC_L1);
    /* dev 2 */
    put16(cfg[2], PCIR_STATUS, PCIM_STATUS_CAPPRESENT); cfg[2][PCIR_CAP_PTR] = 0x51; /* low bits must be masked */
    put16(cfg[2], 0x50, 0x05 | (0x80 << 8));              /* MSI -> 0x80 */
    put16(cfg[2], 0x80, PCIY_EXPRESS);
    put16(cfg[2], 0x80 + PCIER_LINK_CTL, PCIEM_LINK_CTL_ASPMC_DIS);
    /* dev 3: circular */
    put16(cfg[3], PCIR_STATUS, PCIM_STATUS_CAPPRESENT); cfg[3][PCIR_CAP_PTR] = 0x40;
    put16(cfg[3], 0x40, 0x01 | (0x44 << 8));
    put16(cfg[3], 0x44, 0x01 | (0x40 << 8));
    /* dev 4 */
    put16(cfg[4], PCIR_STATUS, PCIM_STATUS_CAPPRESENT); cfg[4][PCIR_CAP_PTR] = 0xa0;
    put16(cfg[4], 0xa0, PCIY_EXPRESS);
    put16(cfg[4], 0xa0 + PCIER_LINK_CTL, PCIEM_LINK_CTL_ASPMC_L0S | PCIEM_LINK_CTL_ASPMC_L1);
    /* devs 5..: PCIe + ASPM L0s, so totals scale with NDEV */
    for (int i = 5; i < NDEV; i++) {
        put16(cfg[i], PCIR_STATUS, PCIM_STATUS_CAPPRESENT); cfg[i][PCIR_CAP_PTR] = 0x40;
        put16(cfg[i], 0x40, PCIY_EXPRESS);
        put16(cfg[i], 0x40 + PCIER_LINK_CTL, PCIEM_LINK_CTL_ASPMC_L0S);
    }
}

int ioctl(int fd, unsigned long req, ...) {
    va_list ap; va_start(ap, req); void *arg = va_arg(ap, void *); va_end(ap);
    (void)fd;
    if (req == PCIOCGETCONF) {
        struct pci_conf_io *pc = arg;
        fake_getconf_calls++;
        if (fake_list_changed_once && fake_getconf_calls >= 2) { fake_list_changed_once = 0; pc->status = PCI_GETCONF_LIST_CHANGED; return 0; }
        u_int cap = pc->match_buf_len / sizeof(struct pci_conf), n = 0;
        while (n < cap && (int)(pc->offset + n) < fake_ndev) {
            struct pci_conf *c = &pc->matches[n];
            memset(c, 0, sizeof(*c));
            c->pc_sel.pc_dev = (pc->offset + n) & 31;
            c->pc_sel.pc_bus = (pc->offset + n) >> 5;          /* encodes the device index */
            n++;
        }
        pc->num_matches = n;
        pc->offset += n;
        pc->status = (int)pc->offset < fake_ndev ? PCI_GETCONF_MORE_DEVS : PCI_GETCONF_LAST_DEVICE;
        return 0;
    }
    if (req == PCIOCREAD) {
        struct pci_io *pi = arg;
        int idx = (pi->pi_sel.pc_bus << 5) | pi->pi_sel.pc_dev;
        if (idx >= fake_ndev || pi->pi_reg < 0 || pi->pi_reg + pi->pi_width > 256 ||
            (pi->pi_reg & (pi->pi_width - 1))) { errno = EINVAL; return -1; }
        uint32_t v = 0;
        for (int b = 0; b < pi->pi_width; b++) v |= (uint32_t)cfg[idx][pi->pi_reg + b] << (8 * b);
        pi->pi_data = v;
        return 0;
    }
    errno = ENOTTY;
    return -1;
}

static int failures;
#define CHECK(cond, msg) do { if (!(cond)) { fprintf(stderr, "FAIL: %s\n", msg); failures++; } } while (0)

int main(void) {
    build();

    /* single-function probe */
    struct pci_conf c; int a;
    memset(&c, 0, sizeof(c));
    c.pc_sel.pc_dev = 0; CHECK(pci_pcie_probe(0, &c, &a) == 1 && a == 1, "dev0 PCIe+ASPM(L1) via PM->PCIe chain");
    c.pc_sel.pc_dev = 1; CHECK(pci_pcie_probe(0, &c, &a) == 0 && a == 0, "dev1 legacy PCI");
    c.pc_sel.pc_dev = 2; CHECK(pci_pcie_probe(0, &c, &a) == 1 && a == 0, "dev2 PCIe, ASPM off, ptr low bits masked");
    c.pc_sel.pc_dev = 3; CHECK(pci_pcie_probe(0, &c, &a) == 0, "dev3 circular cap list terminates");
    c.pc_sel.pc_dev = 4; CHECK(pci_pcie_probe(0, &c, &a) == 1 && a == 1, "dev4 PCIe at 0xa0, L0s|L1");

    /* full scan: paging across 64-entry batches */
    int pcie = -1, aspm = -1;
    int n = pci_scan_fd(0, &pcie, &aspm);
    CHECK(n == NDEV, "total function count across batches");
    CHECK(fake_getconf_calls == 3, "150 functions need exactly 3 PCIOCGETCONF calls");
    /* PCIe: dev0, dev2, dev4 and devs 5..149 (dev1, dev3 are not) = 3 + 145 */
    CHECK(pcie == 3 + (NDEV - 5), "PCIe count");
    /* ASPM on: dev0, dev4, devs 5..149 = 2 + 145 */
    CHECK(aspm == 2 + (NDEV - 5), "ASPM-enabled count");

    /* list changed mid-enumeration: restart, no double counting */
    fake_getconf_calls = 0; fake_list_changed_once = 1;
    n = pci_scan_fd(0, &pcie, &aspm);
    CHECK(n == NDEV, "count after PCI_GETCONF_LIST_CHANGED restart");
    /* the change hits on the 2nd request, after a full page was counted: the
     * restart must discard that page, not add it twice */
    CHECK(pcie == 3 + (NDEV - 5) && aspm == 2 + (NDEV - 5), "PCIe/ASPM counts not doubled by the restart");

    /* pci_scan() with the read-write descriptor held reports PCIe detail */
    g_pci_rw_fd = 0; fake_ndev = NDEV;
    n = pci_scan(&pcie, &aspm);
    CHECK(n == NDEV && pcie == 3 + (NDEV - 5), "pci_scan uses the retained read-write descriptor");
    g_pci_rw_fd = -1;

    /* empty bus */
    fake_ndev = 0;
    n = pci_scan_fd(0, &pcie, &aspm);
    CHECK(n == 0 && pcie == 0 && aspm == 0, "empty device list");

    if (failures) { fprintf(stderr, "%d check(s) failed\n", failures); return 1; }
    puts("ok");
    return 0;
}
