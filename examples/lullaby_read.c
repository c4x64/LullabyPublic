/* SPDX-License-Identifier: GPL-2.0 */
/* lullaby_read - dump memory via Lullaby (GUP virtual or physical) */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <getopt.h>
#include <errno.h>
#include "lullaby.h"

static void usage(const char *prog)
{
    fprintf(stderr,
        "Usage: %s [options] <address> <length>\n"
        "       %s [options] --virt <pid> <vaddr> <length>\n"
        "       %s [options] --sg <pid> <vaddr> <length>\n"
        "       %s [options] --ring <pid> <vaddr> <length>\n"
        "\n"
        "Modes:\n"
        "  (default)    Physical address read via legacy /dev/device0000\n"
        "  --virt       Virtual address read via get_user_pages (single ioctl)\n"
        "  --sg         Virtual address read via scatter-gather (batched)\n"
        "  --ring       Virtual address read via mmap ring buffer\n"
        "\n"
        "Options:\n"
        "  -d, --device PATH   Device node (default: /dev/device0000)\n"
        "  -h, --help          Show this help\n"
        "  -x, --hex           Hex dump output\n"
        "  -u, --uint32        Print as uint32_t values\n"
        "  -v, --verbose       Verbose\n",
        prog, prog, prog, prog);
}

int main(int argc, char **argv)
{
    const char *device = LULLABY_DEFAULT_DEVICE;
    int opt_hex = 0, opt_uint32 = 0, opt_verbose = 0;
    int mode = 0;  /* 0=phys, 1=virt, 2=sg, 3=ring */
    uint64_t addr = 0;
    size_t len = 0;
    uint32_t pid = 0;

    static struct option long_opts[] = {
        {"device",  required_argument, 0, 'd'},
        {"help",    no_argument,       0, 'h'},
        {"hex",     no_argument,       0, 'x'},
        {"uint32",  no_argument,       0, 'u'},
        {"verbose", no_argument,       0, 'v'},
        {"virt",    no_argument,       0, 1000},
        {"sg",      no_argument,       0, 1001},
        {"ring",    no_argument,       0, 1002},
        {0, 0, 0, 0}
    };

    int c;
    while ((c = getopt_long(argc, argv, "d:hxuv", long_opts, NULL)) != -1) {
        switch (c) {
            case 'd': device = optarg; break;
            case 'h': usage(argv[0]); return 0;
            case 'x': opt_hex = 1; break;
            case 'u': opt_uint32 = 1; break;
            case 'v': opt_verbose = 1; break;
            case 1000: mode = 1; break;
            case 1001: mode = 2; break;
            case 1002: mode = 3; break;
            default: usage(argv[0]); return 2;
        }
    }

    if (mode == 0) {
        if (optind + 2 > argc) { usage(argv[0]); return 2; }
        addr = strtoull(argv[optind++], NULL, 0);
        len = strtoull(argv[optind++], NULL, 0);
    } else {
        if (optind + 3 > argc) { usage(argv[0]); return 2; }
        pid = strtoul(argv[optind++], NULL, 0);
        addr = strtoull(argv[optind++], NULL, 0);
        len = strtoull(argv[optind++], NULL, 0);
    }

    int fd = lullaby_open(device);
    if (fd < 0) {
        fprintf(stderr, "lullaby_open(%s): %s\n", device, strerror(errno));
        return 1;
    }

    if (mode != 0) {
        int ret = lullaby_attach(fd, pid);
        if (ret < 0) {
            fprintf(stderr, "lullaby_attach(%u): %s (%s)\n", pid, strerror(-ret), lullaby_strerror(ret));
            lullaby_close(fd);
            return 1;
        }
        if (opt_verbose)
            fprintf(stderr, "Attached to PID %u\n", pid);
    }

    uint8_t *buf = malloc(len);
    if (!buf) {
        fprintf(stderr, "malloc(%zu): %s\n", len, strerror(errno));
        if (mode != 0) lullaby_detach(fd);
        lullaby_close(fd);
        return 1;
    }

    int ret = -1;
    switch (mode) {
        case 0:  /* legacy physical */
            ret = lullaby_read_phys(fd, addr, buf, len);
            break;
        case 1:  /* single GUP virtual */
            ret = lullaby_read_virt(fd, addr, buf, len);
            break;
        case 2: {  /* scatter-gather */
            struct lullaby_sg_entry *entries = malloc(LULLABY_MAX_SG_ENTRIES * sizeof(*entries));
            if (!entries) { ret = -ENOMEM; break; }
            if (len > (size_t)LULLABY_MAX_SG_ENTRIES * LULLABY_PAGE_SIZE) {
                free(entries);
                ret = -EINVAL;
                break;
            }
            uint32_t count = lullaby_fill_sg_virt(entries, addr, len, 0);
            ret = lullaby_read_sg(fd, entries, count, buf);
            free(entries);
            break;
        }
        case 3: {  /* ring buffer */
            uint32_t ring_size = 1024;
            ret = lullaby_ring_setup(fd, ring_size);
            if (ret < 0) break;
            struct lullaby_ring_entry *ring = lullaby_ring_mmap(fd, ring_size);
            if (!ring) { ret = -errno; break; }
            uint32_t head = 0, tail = 0;
            struct lullaby_sg_entry *entries = malloc(LULLABY_MAX_SG_ENTRIES * sizeof(*entries));
            if (!entries) { lullaby_ring_munmap(ring, ring_size); ret = -ENOMEM; break; }
            if (len > (size_t)LULLABY_MAX_SG_ENTRIES * LULLABY_PAGE_SIZE) {
                free(entries);
                lullaby_ring_munmap(ring, ring_size);
                ret = -EINVAL;
                break;
            }
            uint32_t count = lullaby_fill_sg_virt(entries, addr, len, 0);
            uint32_t submitted = 0;
            while (submitted < count) {
                uint32_t batch = count - submitted;
                if (batch > ring_size - 1)
                    batch = ring_size - 1;
                for (uint32_t i = 0; i < batch; i++) {
                    ret = lullaby_ring_submit_read(ring, ring_size, &head, tail,
                                                   entries[submitted + i].addr,
                                                   entries[submitted + i].offset,
                                                   entries[submitted + i].len,
                                                   entries[submitted + i].flags);
                    if (ret < 0) break;
                }
                if (ret < 0) break;
                int done = lullaby_ring_flush(fd, batch, buf);
                if (done < 0) { ret = done; break; }
                if (done != (int)batch) { ret = -EIO; break; }
                uint32_t start = tail;
                tail += done;
                for (uint32_t j = 0; j < (uint32_t)done; j++) {
                    int status = ring[(start + j) & (ring_size - 1)].status;
                    if (status < 0) { ret = status; break; }
                }
                if (ret < 0) break;
                submitted += batch;
            }
            free(entries);
            lullaby_ring_munmap(ring, ring_size);
            break;
        }
    }

    if (ret < 0) {
        fprintf(stderr, "read failed: %s (%s)\n", strerror(-ret), lullaby_strerror(ret));
        free(buf);
        if (mode != 0) lullaby_detach(fd);
        lullaby_close(fd);
        return 1;
    }

    if (opt_hex) {
        for (size_t i = 0; i < len; i++) {
            if (i % 16 == 0)
                printf("%08zx: ", i);
            printf("%02x ", buf[i]);
            if (i % 16 == 15)
                printf("\n");
        }
        if (len % 16)
            printf("\n");
    } else if (opt_uint32) {
        for (size_t i = 0; i + 3 < len; i += 4) {
            uint32_t v = *(uint32_t *)(buf + i);
            printf("%08x\n", v);
        }
    } else {
        fwrite(buf, 1, len, stdout);
    }

    free(buf);
    if (mode != 0) lullaby_detach(fd);
    lullaby_close(fd);
    return 0;
}
