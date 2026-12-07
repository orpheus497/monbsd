/*
 * Smoke test for the PCI enumeration path monbsd uses: PCIOCGETCONF on
 * /dev/pci (read-only, unprivileged). Prints the function count, the PCIe
 * count and how many PCIe links have ASPM enabled, and cross-checks the
 * total against the number of lines `pciconf -l` prints.
 * Exit codes: 0 ok, 1 failure, 77 skipped (no /dev/pci).
 */
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/pciio.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define main monbsd_main
#include "../src/monbsd.c"
#undef main

int main(void) {
    int fd = open("/dev/pci", getuid() == 0 ? O_RDWR : O_RDONLY);   /* PCIOCREAD needs a write open (pci_user.c) */
    if (fd < 0) {
        fprintf(stderr, "SKIP: /dev/pci unavailable: %s\n", strerror(errno));
        return 77;
    }
    int pcie = -1, aspm = -1;
    int n = pci_scan_fd(fd, &pcie, &aspm);
    close(fd);
    if (n <= 0) { fprintf(stderr, "FAIL: pci_scan_fd returned %d\n", n); return 1; }
    printf("PCI functions: %d, PCIe: %d, ASPM enabled: %d\n", n, pcie, aspm);

    int ref = pciconf_pci_count();
    printf("pciconf -l lines: %d\n", ref);
    if (ref > 0 && ref != n) {
        fprintf(stderr, "FAIL: pci_scan_fd (%d) != pciconf -l (%d)\n", n, ref);
        return 1;
    }
    return 0;
}
