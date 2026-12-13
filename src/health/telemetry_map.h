#pragma once
#include <fcntl.h>
#include <linux/memfd.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

// One lifetime per recorder. Failure disables observation only.
static inline void *telemetry_create(const char *name, size_t length, int *owner)
{
    *owner=-1;
    int fd=syscall(SYS_memfd_create,name,MFD_CLOEXEC|MFD_ALLOW_SEALING);
    if (fd<0) return NULL;
    if (!ftruncate(fd,length) &&
        !fcntl(fd,F_ADD_SEALS,F_SEAL_GROW|F_SEAL_SHRINK|F_SEAL_SEAL)) {
        void *map=mmap(NULL,length,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
        if (map!=MAP_FAILED) { *owner=fd; return map; }
    }
    close(fd);
    return NULL;
}
