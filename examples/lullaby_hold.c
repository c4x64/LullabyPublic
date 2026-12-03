/* SPDX-License-Identifier: GPL-2.0 */
/* lullaby_hold - keep Lullaby module loaded until interrupted */

#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <unistd.h>
#include "lullaby.h"

static volatile sig_atomic_t stop = 0;

static void sighandler(int sig)
{
    (void)sig;
    stop = 1;
}

int main(void)
{
    int fd = lullaby_open(LULLABY_DEFAULT_DEVICE);
    if (fd < 0) {
        fprintf(stderr, "lullaby_open: %s\n", strerror(errno));
        return 1;
    }

    signal(SIGINT, sighandler);
    signal(SIGTERM, sighandler);

    printf("Holding /dev/device0000 open. Press Ctrl-C to release.\n");
    printf("Module refcount is now elevated; 'rmmod lullaby' will fail with 'Try again'.\n");

    while (!stop) {
        sleep(1);
    }

    printf("\nReleasing...\n");
    lullaby_close(fd);
    printf("Module can now be unloaded with 'rmmod lullaby'.\n");
    return 0;
}
