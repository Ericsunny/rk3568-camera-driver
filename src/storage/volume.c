#define _GNU_SOURCE
#include "volume.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static uint64_t mono_ms(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) abort();
    return (uint64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

int volume_ready(struct volume_policy *p, uint64_t now)
{
    if (now < p->sampled_ms || now - p->sampled_ms > 2 * VOL_INTERVAL_MS) {
        p->state = VOL_UNKNOWN;
        p->consecutive = 0;
        p->free_mb = -1;
    }
    return p->state == VOL_READY;
}

void volume_update(struct volume_policy *p, enum volume_check check, long mb,
                   uint64_t at, int probed)
{
    volume_ready(p, at);
    p->sampled_ms = at;
    p->free_mb = check == VOL_OK ? mb : -1;
    if (check != VOL_OK || mb < 0) {
        if (mb == 0) p->low_latched = 1;
        p->state = check == VOL_ERROR ? VOL_FAILED : VOL_UNKNOWN;
        p->consecutive = 0;
    } else if ((unsigned long)mb < p->minimum ||
               (p->low_latched && (unsigned long)mb < VOL_RESUME(p->minimum))) {
        p->low_latched = 1;
        p->consecutive = 0;
        if (p->state != VOL_UNKNOWN && p->state != VOL_FAILED) p->state = VOL_LOW;
    } else if (p->state != VOL_READY) {
        if (!probed) {
            p->state = VOL_FAILED;
            p->consecutive = 0;
        } else if (p->state == VOL_LOW || ++p->consecutive >= 2) {
            p->state = VOL_READY;
            p->low_latched = 0;
            p->consecutive = 0;
        }
    }
}

/* mnt_id also distinguishes a bind mount of the very same inode. Available
 * via fdinfo on the target's pre-statx-mount-id kernel. Fail closed if absent. */
static int identify(int fd, char id[96])
{
    struct stat st;
    if (fstat(fd, &st) || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() ||
        (st.st_mode & 0077)) return -1;
    char path[64], line[160];
    snprintf(path, sizeof path, "/proc/self/fdinfo/%d", fd);
    FILE *f = fopen(path, "re");
    if (!f) return -1;
    unsigned long mount = 0;
    while (fgets(line, sizeof line, f))
        if (sscanf(line, "mnt_id: %lu", &mount) == 1) break;
    if (fclose(f) || !mount) return -1;
    int n = snprintf(id, 96, "%lu/%llu/%llu", mount,
                     (unsigned long long)st.st_dev, (unsigned long long)st.st_ino);
    return n > 0 && n < 96 ? 0 : -1;
}

static int directory_fd(const char *path)
{
    return open(path, O_DIRECTORY | O_CLOEXEC | O_RDONLY | O_NOFOLLOW);
}

int volume_same(const char *directory, const char *identity)
{
    int fd = directory_fd(directory);
    if (fd < 0) return 0;
    char id[96];
    int match = !identify(fd, id) && !strcmp(id, identity);
    close(fd);
    return match;
}

static int probe(int fd)
{
    char name[64];
    snprintf(name, sizeof name, ".probe-%ld", (long)getpid());
    int tmp = openat(fd, name, O_CLOEXEC | O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (tmp < 0) return -1;
    int bad = write(tmp, "1", 1) != 1 || fdatasync(tmp);
    if (close(tmp)) bad = 1;
    if (unlinkat(fd, name, 0) || fsync(fd)) bad = 1;
    return bad ? -1 : 0;
}

static enum volume_check inspect(struct volume *v, long *mb)
{
    struct statvfs fs;
    if (!volume_same(v->directory, v->identity)) return VOL_LOST;
    if (fstatvfs(v->fd, &fs))
        return errno == EIO || errno == EROFS ? VOL_ERROR : VOL_LOST;
    if (fs.f_flag & ST_RDONLY) return VOL_ERROR;
    if (!fs.f_frsize || fs.f_bavail > UINT64_MAX / fs.f_frsize) return VOL_LOST;
    *mb = (long)((uint64_t)fs.f_bavail * fs.f_frsize / (1024 * 1024));
    if (!fs.f_bavail) return VOL_ERROR;
    return VOL_OK;
}

int volume_open(struct volume *v, const char *directory, unsigned minimum)
{
    return volume_open_at(v,directory,minimum,-1,NULL);
}

int volume_open_at(struct volume *v, const char *directory, unsigned minimum, int pinned,
                   const char *expected)
{
    *v = (struct volume){.fd = -1, .wake = -1};
    if (strlen(directory) >= sizeof v->directory || minimum > INT_MAX - 1100) return -1;
    strcpy(v->directory, directory);
    v->fd = pinned < 0 ? directory_fd(directory) : fcntl(pinned,F_DUPFD_CLOEXEC,0);
    if (v->fd < 0) return -1;
    long mb;
    uint64_t at = mono_ms();
    if (identify(v->fd, v->identity) || (expected && strcmp(expected,v->identity)) ||
        inspect(v, &mb) != VOL_OK || probe(v->fd) ||
        mono_ms() - at > 2 * VOL_INTERVAL_MS || pthread_mutex_init(&v->lock, NULL)) {
        close(v->fd);
        v->fd = -1;
        return -1;
    }
    v->policy = (struct volume_policy){.state = VOL_READY, .minimum = minimum, .sampled_ms = at};
    volume_update(&v->policy, VOL_OK, mb, at, 1);
    return 0;
}

long volume_space(struct volume *v, uint64_t now, int *allowed)
{
    pthread_mutex_lock(&v->lock);
    /* A newer result may have arrived between the caller's clock read and lock. */
    if (now < v->policy.sampled_ms) now = v->policy.sampled_ms;
    int ok = volume_ready(&v->policy, now);
    long mb = v->policy.free_mb;
    pthread_mutex_unlock(&v->lock);
    if (allowed) *allowed = ok;
    return mb;
}

int volume_sample(struct volume *v)
{
    uint64_t at = mono_ms();
    long mb = -1;
    enum volume_check check = inspect(v, &mb);
    pthread_mutex_lock(&v->lock);
    struct volume_policy prior = v->policy;
    pthread_mutex_unlock(&v->lock);
    int tested = 0;
    if (check == VOL_OK && !volume_ready(&prior, at) &&
        mb >= (long)(prior.low_latched ? VOL_RESUME(prior.minimum) : prior.minimum)) {
        tested = !probe(v->fd);
        if (!tested) check = VOL_ERROR;
    }
    /* No filesystem calls while holding the publication lock. */
    pthread_mutex_lock(&v->lock);
    volume_update(&v->policy, check, mb, at, tested);
    volume_ready(&v->policy, mono_ms());
    struct volume_policy next = v->policy;
    pthread_mutex_unlock(&v->lock);
    if (next.state != prior.state)
        fprintf(stderr, "volume transition=%d->%d mb=%ld sample_ms=%llu\n",
                prior.state, next.state, next.free_mb, (unsigned long long)at);
    return next.state == VOL_READY;
}

static void *sampler(void *arg)
{
    struct volume *v = arg;
    struct pollfd p = {.fd = v->wake, .events = POLLIN};
    for (;;) {
        int n = poll(&p, 1, VOL_INTERVAL_MS);
        if (n < 0 && errno == EINTR) continue;
        if (n != 0) break;
        volume_sample(v);
    }
    return NULL;
}

/* The recorder owns one static volume. No camera buffers in the sampler. */
int volume_monitor(struct volume *v)
{
    if (v->wake >= 0) return -1;
    v->wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (v->wake < 0) return -1;
    if (!pthread_create(&v->thread, NULL, sampler, v)) return 0;
    close(v->wake);
    v->wake = -1;
    return -1;
}

int volume_close(struct volume *v)
{
    if (v->wake >= 0) {
        struct timespec deadline;
        if (clock_gettime(CLOCK_REALTIME, &deadline)) return -1;
        deadline.tv_sec += 2;
        int rc;
        do { rc = eventfd_write(v->wake, 1); } while (rc && errno == EINTR);
        if (rc || pthread_timedjoin_np(v->thread, NULL, &deadline)) return -1;
        close(v->wake);
        v->wake = -1;
    }
    if (pthread_mutex_destroy(&v->lock)) return -1;
    int fd = v->fd;
    v->fd = -1;
    return close(fd);
}

static const char *leaf(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

int volume_unused(int dirfd, const char *base)
{
    static const char *const suffix[] = {
        ".part", ".packets.part", ".pending.json", ".h264", ".packets.csv",
        ".json", ".mp4", ".pending.mp4", ".delivery.json", ".delivery.json.part",
        ".retiring", ".keep"
    };
    char name[256];
    struct stat st;
    for (size_t i = 0; i < sizeof suffix / sizeof suffix[0]; ++i) {
        int n = snprintf(name, sizeof name, "%s%s", leaf(base), suffix[i]);
        if (n < 0 || n >= (int)sizeof name) return 0;
        if (!fstatat(dirfd, name, &st, AT_SYMLINK_NOFOLLOW) || errno != ENOENT) return 0;
    }
    return 1;
}

FILE *volume_create(int dirfd, const char *path)
{
    int fd = openat(dirfd, leaf(path), O_WRONLY | O_CLOEXEC | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) return NULL;
    FILE *f = fdopen(fd, "w");
    if (!f) close(fd);
    return f;
}

int volume_publish(int dirfd, const char *source, const char *dest)
{
    return (int)syscall(SYS_renameat2, dirfd, leaf(source), dirfd, leaf(dest), RENAME_NOREPLACE);
}
