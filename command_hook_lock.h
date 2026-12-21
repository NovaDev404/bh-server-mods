#ifndef BLOCKHEADS_COMMAND_HOOK_LOCK_H
#define BLOCKHEADS_COMMAND_HOOK_LOCK_H

/*
 * All preloaded modules that hook BHServer's command handler use this same
 * file lock while reading and replacing the current IMP. This prevents two
 * constructors from saving the same original IMP and overwriting each other.
 */
#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

static inline int BH_CommandHookLock(void) {
    int fd = open("/tmp/blockheads_server171_command_hook.lock",
                  O_CREAT | O_RDWR | O_CLOEXEC, 0666);
    if (fd < 0) return -1;

    while (flock(fd, LOCK_EX) < 0) {
        if (errno == EINTR) continue;
        close(fd);
        return -1;
    }
    return fd;
}

static inline void BH_CommandHookUnlock(int fd) {
    if (fd < 0) return;
    (void)flock(fd, LOCK_UN);
    close(fd);
}

#endif
