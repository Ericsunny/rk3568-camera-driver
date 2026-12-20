#define _GNU_SOURCE
#include "journal.h"
#include "volume.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static const char *stem(const char *base)
{
    const char *p = strrchr(base, '/');
    return p ? p+1 : base;
}

int journal_valid_name(const char *name)
{
    return !strncmp(name, "event", 5) && (name[5]=='_' || name[5]=='-') &&
           strlen(name)<=160 && strlen(name)==strspn(name,
           "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-");
}

static int owned(int dir, const struct stat *st)
{
    struct stat root;
    return !fstat(dir,&root) && st->st_dev==root.st_dev && st->st_uid==geteuid() &&
           S_ISREG(st->st_mode) && st->st_nlink==1 && !(st->st_mode & 0022);
}

int journal_regular(int dir, const char *name)
{
    struct stat st;
    return !strchr(name,'/') && !fstatat(dir,name,&st,AT_SYMLINK_NOFOLLOW) && owned(dir,&st);
}

void journal_release(struct segment_lease *l)
{
    if (!l->held) return;
    close(l->lock);
    close(l->jobs);
    l->held=0;
}

int journal_acquire(struct segment_lease *l, int run, const char *base)
{
    const char *s=stem(base);
    struct stat root, st;
    if (!journal_valid_name(s) || fstat(run,&root) || !S_ISDIR(root.st_mode) ||
        root.st_uid!=geteuid() || (root.st_mode&0077)) return EACCES;
    if (mkdirat(run,".jobs",0700) && errno!=EEXIST) return errno;
    int jobs=openat(run,".jobs",O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC|O_RDONLY);
    if (jobs<0) return errno;
    if (fstat(jobs,&st) || st.st_uid!=geteuid() || (st.st_mode&0077) ||
        st.st_dev!=root.st_dev || fsync(run)) { close(jobs); return EACCES; }
    char name[192];
    snprintf(name,sizeof name,"%s.lock",s);
    int lock=openat(jobs,name,O_CREAT|O_RDWR|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK,0600);
    if (lock<0 || fstat(lock,&st) || !owned(jobs,&st) || (st.st_mode&0077)) {
        if (lock>=0) close(lock);
        close(jobs);
        return EACCES;
    }
    if (flock(lock,LOCK_EX|LOCK_NB)) {
        int error=errno==EWOULDBLOCK ? EBUSY : errno;
        close(lock);
        close(jobs);
        return error;
    }
    *l=(struct segment_lease){jobs,lock,1};
    return 0;
}

/* Read the already-pinned file on stdin. No shell and no filename parsing.
 * sha256sum is part of the existing launcher preflight. */
static int digest(int dir, const char *name, char out[65])
{
    int fd=openat(dir,name,O_RDONLY|O_NONBLOCK|O_CLOEXEC|O_NOFOLLOW);
    struct stat st;
    int pipefd[2];
    if (fd<0) return -1;
    if (fd<=2 || fstat(fd,&st) || !owned(dir,&st) || pipe2(pipefd,O_CLOEXEC)) {
        close(fd);
        return -1;
    }
    pid_t pid;
    char *argv[]={"sha256sum",NULL};
    posix_spawn_file_actions_t a;
    int rc=posix_spawn_file_actions_init(&a);
    if (!rc) {
        rc=posix_spawn_file_actions_adddup2(&a,fd,0);
        if (!rc) rc=posix_spawn_file_actions_adddup2(&a,pipefd[1],1);
        if (!rc) rc=posix_spawnp(&pid,argv[0],&a,NULL,argv,environ);
        posix_spawn_file_actions_destroy(&a);
    }
    close(fd);
    close(pipefd[1]);
    size_t n=0;
    while (!rc && n<65) {
        ssize_t got=read(pipefd[0],out+n,65-n);
        if (got<0 && errno==EINTR) continue;
        if (got<=0) break;
        n+=(size_t)got;
    }
    close(pipefd[0]);
    if (rc) return -1;
    int status;
    pid_t waited;
    do { waited=waitpid(pid,&status,0); } while (waited<0 && errno==EINTR);
    if (waited!=pid || !WIFEXITED(status) || WEXITSTATUS(status) || n!=65 || out[64]!=' ') return -1;
    out[64]=0;
    return strspn(out,"0123456789abcdef")==64 ? 0 : -1;
}

/* Immutable, create-only journal entry. A torn .tmp is never evidence. */
int journal_put(int dir, const char *leaf, const char *data)
{
    char pending[224];
    if (strchr(leaf,'/') || strlen(leaf)>200) return EINVAL;
    snprintf(pending,sizeof pending,"%s.tmp",leaf);
    int fd=openat(dir,pending,O_CREAT|O_EXCL|O_WRONLY|O_CLOEXEC|O_NOFOLLOW,0600);
    if (fd<0) return errno;
    size_t size=strlen(data);
    int error=0;
    while (size) {
        ssize_t n=write(fd,data,size);
        if (n<0 && errno==EINTR) continue;
        if (n<=0) { error=errno ? errno : EIO; break; }
        data+=n;
        size-=(size_t)n;
    }
    if (!error && fdatasync(fd)) error=errno;
    if (close(fd) && !error) error=errno;
    if (error) return error;
    if (volume_publish(dir,pending,leaf) || fsync(dir)) return errno;
    return 0;
}

int journal_prepare(int run, int jobs, const char *base, unsigned event, unsigned segment,
                    const unsigned char expected[32])
{
    const char *s=stem(base);
    static const char *const ext[]={".part",".packets.part",".pending.json"};
    char name[192], text[512], sums[3][65];
    for (int i=0;i<3;i++) {
        snprintf(name,sizeof name,"%s%s",s,ext[i]);
        if (digest(run,name,sums[i])) return EIO;
    }
    /* Never create a recoverable intent for an unverified bitstream. */
    if (!expected) return EINVAL;
    for (size_t i=0;i<32;++i) {
        static const char hex[]="0123456789abcdef";
        if (sums[0][2*i]!=hex[expected[i]>>4] || sums[0][2*i+1]!=hex[expected[i]&15])
            return EBADMSG;
    }
    /* Make the three temporary names durable before their intent. */
    if (fsync(run)) return errno;
    snprintf(text,sizeof text,"PREPARED1 %s %u %u %s %s %s\n",
             s,event,segment,sums[0],sums[1],sums[2]);
    snprintf(name,sizeof name,"%s.raw",s);
    return journal_put(jobs,name,text);
}
