/* SPDX-License-Identifier: GPL-2.0 */
/*
 * lullaby_read - dump a small block of physical memory through
 * /dev/device0000.
 *
 *   usage: lullaby_read <phys-address> [length]
 *
 * The address is the absolute physical address (hex or decimal). Length is
 * capped at 4096 bytes on purpose; larger transfers are more likely to cross
 * out of mapped RAM and fault the kernel.
 *
 * Requires root and a loaded lullaby.ko. Reading the wrong address can oops
 * the device: only pass addresses inside a known "System RAM" range.
 */
#include "lullaby.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LULLABY_DEMO_MAX 4096

static void usage(const char *prog)
{
    fprintf(stderr,
            "usage: %s <phys-address> [length]\n"
            "  phys-address  absolute physical address, e.g. 0x40000000\n"
            "  length        bytes to dump, 1..%u (default 64)\n",
            prog, LULLABY_DEMO_MAX);
}

int main(int argc, char **argv)
{
    unsigned char buf[LULLABY_DEMO_MAX];
    char *end = NULL;
    unsigned long long raw_addr;
    unsigned long raw_len;
    uint64_t addr;
    size_t len, i;

    if (argc < 2 || argc > 3) {
        usage(argv[0]);
        return 2;
    }

    errno = 0;
    raw_addr = strtoull(argv[1], &end, 0);
    if (errno || !end || *end) {
        fprintf(stderr, "invalid address: %s\n", argv[1]);
        return 2;
    }
    addr = (uint64_t)raw_addr;

    len = 64;
    if (argc == 3) {
        errno = 0;
        raw_len = strtoul(argv[2], &end, 0);
        if (errno || !end || *end || raw_len == 0 ||
            raw_len > LULLABY_DEMO_MAX) {
            fprintf(stderr, "invalid length: %s (1..%u)\n", argv[2],
                    LULLABY_DEMO_MAX);
            return 2;
        }
        len = (size_t)raw_len;
    }

    int fd = lullaby_open();
    if (fd < 0) {
        fprintf(stderr, "open %s: %s\n", LULLABY_DEVICE, strerror(errno));
        fputs("root is required and the node is 0600 root:root; "
              "SELinux must allow this domain\n", stderr);
        return 1;
    }

    if (lullaby_read_exact(fd, addr, buf, len) < 0) {
        fprintf(stderr, "read %#llx+%zu: %s\n", (unsigned long long)addr,
                len, strerror(errno));
        lullaby_close(fd);
        return 1;
    }
    lullaby_close(fd);

    for (i = 0; i < len; i += 16) {
        size_t j;

        printf("%016llx  ", (unsigned long long)(addr + i));
        for (j = 0; j < 16; j++) {
            if (i + j < len)
                printf("%02x ", buf[i + j]);
            else
                fputs("   ", stdout);
        }
        fputs(" |", stdout);
        for (j = 0; j < 16 && i + j < len; j++) {
            unsigned char c = buf[i + j];

            putchar(isprint(c) ? c : '.');
        }
        puts("|");
    }

    return 0;
}
