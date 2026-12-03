/* SPDX-License-Identifier: GPL-2.0 */
/*
 * lullaby_hold - keep lullaby.ko loaded by holding /dev/device0000 open.
 *
 *   usage: lullaby_hold
 *
 * open() takes a reference on the module, so "rmmod lullaby" fails while this
 * process runs. On SIGINT/SIGTERM the fd is closed and the module can be
 * unloaded. This is a keepalive, not an unload: the module must stay resident
 * for the node to keep working.
 */
#include "lullaby.h"

#include <signal.h>
#include <stdio.h>
#include <string.h>

static volatile sig_atomic_t stop;

static void handle_signal(int sig)
{
    (void)sig;
    stop = 1;
}

int main(void)
{
    struct sigaction sa;
    int fd;

    fd = lullaby_open();
    if (fd < 0) {
        perror("lullaby_open");
        return 1;
    }

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);

    printf("holding %s open (fd %d); rmmod lullaby is refused until exit\n",
           LULLABY_DEVICE, fd);
    fflush(stdout);

    while (!stop)
        pause();

    lullaby_close(fd);
    puts("closed; lullaby can be unloaded now");
    return 0;
}
