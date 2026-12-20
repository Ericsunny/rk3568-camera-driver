#define _GNU_SOURCE
#include "segment_writer.h"
#include "segment_io.h"
#include "../health/telemetry_map.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct sw_node {
    struct sw_node *next;
    struct rec p;
    uint64_t enqueued_ns;
    unsigned char payload[];
};

static void mark_failed(struct segment_writer *w, int idx, int error)
{
    struct segment_slot *s=&w->slot[idx];
    if (!s->error) s->error=error ? error : EIO;
    w->throttled=1;
    s->closing=1;
    if (w->active==idx) w->active=-1;
    pthread_cond_signal(&w->changed);
}

static int live(const struct segment_slot *s)
{
    return s->phase==SW_PENDING || s->phase==SW_OPENED;
}

/* Consumer selects the oldest unacknowledged live slot. The other slot
 * can already contain a full preroll while this one is in fdatasync. */
static int oldest(struct segment_writer *w, int terminal)
{
    int found=-1;
    for (int i=0;i<2;++i) {
        struct segment_slot *s=&w->slot[i];
        if (s->phase==SW_FREE || live(s)==terminal) continue;
        if (found<0 || s->ticket<w->slot[found].ticket) found=i;
    }
    return found;
}

// The legacy panel can display one generation. Keep a shadow per slot and
// expose the consumer's oldest live segment, including during a rotation.
_Static_assert(sizeof(struct evw_live)==288,"rkcam-evw-v1 LP64 layout");
static void publish(struct segment_writer *w,struct segment_slot *slot)
{
    struct evw_live *dst=w->published;
    if (!dst || oldest(w,0)!=(int)(slot-w->slot)) return;
    evw_publish_begin(dst);
    const size_t off=offsetof(struct evw_live,version);
    memcpy((char *)dst+off,(const char *)&slot->stats+off,sizeof(*dst)-off);
    evw_publish_end(dst);
}

static void observe_io(void *arg,int entering)
{
    struct segment_writer *w=arg;
    uint64_t end=evw_ns();
    pthread_mutex_lock(&w->lock);
    int i=oldest(w,0);
    if (i>=0) {
        struct segment_slot *s=&w->slot[i];
        struct evw_live *m=&s->stats;
        if (entering) m->io_start=evw_ns();
        else {
            if (m->io_start && end>=m->io_start && end-m->io_start>m->io_max_ns) {
                m->io_max_ns=end-m->io_start;
                m->io_max_start=m->io_start;
            }
            m->io_start=0;
        }
        publish(w,s);
    }
    pthread_mutex_unlock(&w->lock);
}

static int save_kernel(int fd,struct evw_kernel_stats *out)
{
    if (fd<0) return 0;
    char path[64];
    snprintf(path,sizeof path,"/proc/self/fdinfo/%d",fd);
    return evw_read_kernel(path,out);
}

static void admitted(struct segment_writer *w,struct segment_slot *s,size_t count,size_t bytes)
{
    struct evw_live *m=&s->stats;
    m->waiting+=count;
    m->waiting_bytes+=bytes;
    if (m->waiting_bytes>m->peak) m->peak=m->waiting_bytes;
    m->in_bytes+=bytes;
    m->oldest_ns=s->head->enqueued_ns;
    publish(w,s);
}

static void free_monitor(struct segment_writer *w)
{
    if (!w->published) return;
    munmap(w->published,sizeof(*w->published));
    close(w->stats_fd);
    w->published=NULL;
    w->stats_fd=-1;
}

static void *consume(void *arg)
{
    struct segment_writer *w=arg;
    struct segment_io io={0};
    pthread_mutex_lock(&w->lock);
    for (;;) {
        int i=oldest(w,0);
        if (i<0) {
            if (w->stopping) break;
            pthread_cond_wait(&w->changed,&w->lock);
            continue;
        }
        struct segment_slot *s=&w->slot[i];
        struct evw_live *m=&s->stats;
        if (w->published && !m->tid) {
            pthread_mutex_unlock(&w->lock);
            int fd=open("/dev/rkcam_memmon",O_RDONLY|O_CLOEXEC);
            pthread_mutex_lock(&w->lock);
            m->kernel_fd=fd;
            m->tid=syscall(SYS_gettid);
            publish(w,s);
        }
        if (!s->opened && !s->error) {
            pthread_mutex_unlock(&w->lock);
            int error=segment_open(&io,w->dirfd,&s->spec);
            if (w->published) { io.observe=observe_io; io.context=w; }
            pthread_mutex_lock(&w->lock);
            if (error) mark_failed(w,i,error);
            else { s->opened=1; s->phase=SW_OPENED; ++w->progress; ++w->opened; }
            continue;
        }
        if (s->head) {
            struct sw_node *n=s->head;
            s->head=n->next;
            if (!s->head) s->tail=NULL;
            int skip=s->error;
            size_t length=(size_t)n->p.len, cost=sizeof(*n)+length;
            m->waiting--;
            m->waiting_bytes-=length;
            m->oldest_ns=s->head ? s->head->enqueued_ns : 0;
            m->consume_start=evw_ns();
            uint64_t wait=m->consume_start-n->enqueued_ns;
            if (wait>m->max_wait_ns) {
                m->max_wait_ns=wait;
                m->max_wait_enqueue_ns=n->enqueued_ns;
            }
            publish(w,s);
            pthread_mutex_unlock(&w->lock);
            int error=skip ? 0 : segment_write(&io,&n->p);
            free(n);
            pthread_mutex_lock(&w->lock);
            w->bytes-=cost;
            --w->count;
            if (!skip && !error) { w->progress+=cost; m->out_bytes+=length; }
            m->consume_start=0;
            publish(w,s);
            if (error) mark_failed(w,i,error);
            continue;
        }
        if (!s->closing) {
            pthread_cond_wait(&w->changed,&w->lock);
            continue;
        }
        /* Closed slots are immutable until we publish a terminal state. */
        pthread_mutex_unlock(&w->lock);
        struct timespec start,end;
        int observer=(int)m->kernel_fd;
        struct evw_kernel_stats last={0};
        clock_gettime(CLOCK_MONOTONIC,&start);
        int error=segment_finish(&io,w->dirfd,s,s->error);
        clock_gettime(CLOCK_MONOTONIC,&end);
        int saved=save_kernel(observer,&last);
        io=(struct segment_io){0};
        pthread_mutex_lock(&w->lock);
        m->phase=error ? EVW_FAILED : EVW_DONE;
        m->errors=!!error;
        m->last=last;
        m->saved=saved && last.tid==m->tid;
        m->kernel_fd=-1;
        publish(w,s);
        w->seal_ns=(uint64_t)(end.tv_sec-start.tv_sec)*1000000000+end.tv_nsec-start.tv_nsec;
        ++w->progress;
        if (error) {
            ++w->failed;
            w->throttled=1;
            s->error=error;
            s->phase=SW_FAILED;
            struct segment_slot *next=&w->slot[1-i];
            if (live(next) && next->spec.event==s->spec.event)
                mark_failed(w,1-i,ECANCELED);
        } else {
            ++w->sealed;
            s->phase=SW_SEALED;
        }
        if (observer>=0) {
            pthread_mutex_unlock(&w->lock);
            close(observer);
            pthread_mutex_lock(&w->lock);
        }
    }
    w->exited=1;
    pthread_cond_broadcast(&w->changed);
    pthread_mutex_unlock(&w->lock);
    return NULL;
}

int sw_start(struct segment_writer *w, int fd, size_t bytes, size_t packets)
{
    if (fd<0 || !bytes || !packets || bytes>SW_BYTES || packets>SW_PACKETS) return -1;
    *w=(struct segment_writer){.dirfd=fd,.max_bytes=bytes,.max_count=packets,.active=-1};
    if (pthread_mutex_init(&w->lock,NULL)) return -1;
    pthread_condattr_t attr;
    if (pthread_condattr_init(&attr)) goto fail;
    int rc=pthread_condattr_setclock(&attr,CLOCK_MONOTONIC);
    if (!rc) rc=pthread_cond_init(&w->changed,&attr);
    pthread_condattr_destroy(&attr);
    if (rc) goto fail;
    w->published=telemetry_create(EVW_MEMFD,sizeof(*w->published),&w->stats_fd);
    if (w->published) {
        w->published->kernel_fd=-1;
        w->published->version=1;
    }
    if (pthread_create(&w->thread,NULL,consume,w)) {
        free_monitor(w);
        pthread_cond_destroy(&w->changed);
        goto fail;
    }
    w->started=1;
    return 0;
fail:
    pthread_mutex_destroy(&w->lock);
    return -1;
}

/* The reservation includes the copy being prepared and the packet currently
 * consumed. The producer never holds the queue mutex over malloc or memcpy. */
static int reserve(struct segment_writer *w,size_t bytes,size_t count)
{
    if (w->stopping || count>w->max_count-w->count || bytes>w->max_bytes-w->bytes) return -1;
    w->count+=count;
    w->bytes+=bytes;
    if (w->bytes>w->peak_bytes) w->peak_bytes=w->bytes;
    if (w->count>w->peak_count) w->peak_count=w->count;
    return 0;
}

static struct sw_node *copy_node(const struct rec *p)
{
    struct sw_node *n=malloc(sizeof(*n)+(size_t)p->len);
    if (n) {
        n->next=NULL;
        n->p=*p;
        n->p.data=n->payload;
        memcpy(n->payload,p->data,p->len);
    }
    return n;
}

static void seal(struct segment_slot *s, const char *why,unsigned merged)
{
    strcpy(s->reason,why);
    s->merged=merged;
    s->closing=1;
}

int sw_begin(struct segment_writer *w, const struct segment_spec *spec,
             struct preroll *h, int from, int rotate, unsigned merged)
{
    struct rec *first=preroll_at(h,from), *last=preroll_at(h,h->count-1);
    if (!w->started || !spec->event || !first || !first->key || !spec->base[0] ||
        !memchr(spec->base,0,sizeof spec->base)) return -1;
    size_t bytes=0,count=(size_t)(h->count-from);
    for (int i=from;i<h->count;++i) {
        const struct rec *p=preroll_at(h,i);
        if (!p->data || p->len<=0 || (size_t)p->len!=p->proof.bytes || p->epoch!=first->epoch ||
            (size_t)p->len>SW_BYTES-sizeof(struct sw_node) ||
            bytes>SW_BYTES-sizeof(struct sw_node)-(size_t)p->len) return -1;
        bytes+=sizeof(struct sw_node)+(size_t)p->len;
    }
    pthread_mutex_lock(&w->lock);
    int old=w->active;
    int idx=w->slot[0].phase==SW_FREE ? 0 : 1;
    struct segment_slot *s=&w->slot[idx];
    if (w->throttled && w->bytes<=w->max_bytes/2 && w->count<=w->max_count/2 &&
        !w->slot[0].error && !w->slot[1].error) w->throttled=0;
    if (w->throttled || (old>=0)!=!!rotate || s->phase!=SW_FREE || w->slot[1-idx].error ||
        (rotate && (w->slot[old].spec.event!=spec->event ||
            w->slot[old].spec.segment+1!=spec->segment ||
            w->slot[old].epoch!=first->epoch || w->slot[old].last_seq!=last->seq ||
            w->slot[old].last_pkt!=last->pkt || first->seq!=last->seq)) ||
        reserve(w,bytes,count)) {
        ++w->refused;
        if (w->bytes>w->max_bytes/2 || w->count>w->max_count/2) w->throttled=1;
        pthread_mutex_unlock(&w->lock);
        return -1;
    }
    pthread_mutex_unlock(&w->lock);
    struct sw_node *head=NULL,*tail=NULL;
    int i;
    for (i=from;i<h->count;++i) {
        struct sw_node *n=copy_node(preroll_at(h,i));
        if (!n) break;
        if (tail) tail->next=n; else head=n;
        tail=n;
    }
    pthread_mutex_lock(&w->lock);
    if (i<h->count || w->active!=old || w->slot[1-idx].error) {
        ++w->refused;
        w->bytes-=bytes;
        w->count-=count;
        pthread_mutex_unlock(&w->lock);
        while (head) { struct sw_node *n=head; head=n->next; free(n); }
        return -1;
    }
    if (rotate) {
        seal(&w->slot[old],"max_duration",merged);
        w->slot[old].stats.phase=EVW_DRAINING;
        publish(w,&w->slot[old]);
    }
    *s=(struct segment_slot){.spec=*spec,.phase=SW_PENDING,.ticket=++w->next_ticket,
        .epoch=first->epoch,.last_seq=last->seq,.last_pkt=last->pkt,.head=head,.tail=tail};
    uint64_t admitted_ns=evw_ns();
    for (struct sw_node *n=head;n;n=n->next) n->enqueued_ns=admitted_ns;
    s->stats=(struct evw_live){.version=1,.generation=admitted_ns,.phase=EVW_WRITING,
        .kernel_fd=-1,.byte_limit=w->max_bytes,.packet_limit=w->max_count};
    admitted(w,s,count,bytes-count*sizeof(struct sw_node));
    w->active=idx;
    pthread_cond_signal(&w->changed);
    pthread_mutex_unlock(&w->lock);
    return 0;
}

int sw_append(struct segment_writer *w,unsigned event,unsigned segment,const struct rec *p)
{
    if (!w->started) return -1;
    pthread_mutex_lock(&w->lock);
    int i=w->active;
    if (i<0) { pthread_mutex_unlock(&w->lock); return -1; }
    struct segment_slot *s=&w->slot[i];
    size_t cost=sizeof(struct sw_node)+(size_t)p->len;
    int error=0;
    if (s->spec.event!=event || s->spec.segment!=segment || !p->data || p->len<=0 ||
        (size_t)p->len!=p->proof.bytes || p->epoch!=s->epoch || (p->seq==s->last_seq ? p->pkt!=s->last_pkt+1 :
        (p->seq!=s->last_seq+1 || p->pkt))) error=EPROTO;
    else if (reserve(w,cost,1)) {
        error=ENOBUFS;
        ++s->stats.capacity_rejects;
        publish(w,s);
    }
    if (error) {
        mark_failed(w,i,error);
        pthread_mutex_unlock(&w->lock);
        return -1;
    }
    pthread_mutex_unlock(&w->lock);
    struct sw_node *n=copy_node(p);
    pthread_mutex_lock(&w->lock);
    if (!n || w->active!=i) {
        w->bytes-=cost;
        --w->count;
        if (w->active==i) mark_failed(w,i,ENOMEM);
        pthread_mutex_unlock(&w->lock);
        free(n);
        return -1;
    }
    if (s->tail) s->tail->next=n; else s->head=n;
    s->tail=n;
    n->enqueued_ns=evw_ns();
    admitted(w,s,1,(size_t)p->len);
    s->last_seq=p->seq;
    s->last_pkt=p->pkt;
    pthread_cond_signal(&w->changed);
    pthread_mutex_unlock(&w->lock);
    return 0;
}

int sw_seal(struct segment_writer *w,const char *why,unsigned merged)
{
    if (!w->started || !why || strlen(why)>=sizeof w->slot[0].reason) return -1;
    pthread_mutex_lock(&w->lock);
    int i=w->active;
    if (i>=0) {
        seal(&w->slot[i],why,merged);
        w->slot[i].stats.phase=EVW_DRAINING;
        publish(w,&w->slot[i]);
        w->active=-1;
        pthread_cond_signal(&w->changed);
    }
    pthread_mutex_unlock(&w->lock);
    return i<0 ? -1 : 0;
}

void sw_abort(struct segment_writer *w,int error)
{
    pthread_mutex_lock(&w->lock);
    if (w->active>=0) mark_failed(w,w->active,error);
    pthread_mutex_unlock(&w->lock);
}

int sw_collect(struct segment_writer *w,struct segment_ack *ack)
{
    pthread_mutex_lock(&w->lock);
    int i=oldest(w,1);
    if (i>=0) {
        struct segment_slot *s=&w->slot[i];
        *ack=(struct segment_ack){.event=s->spec.event,.segment=s->spec.segment,
            .phase=s->phase,.error=s->error,.opened=s->opened};
        strcpy(ack->reason,s->reason);
        *s=(struct segment_slot){0};
    }
    pthread_mutex_unlock(&w->lock);
    return i>=0;
}

int sw_opened(struct segment_writer *w,unsigned event,unsigned segment)
{
    pthread_mutex_lock(&w->lock);
    int result=0;
    for (int i=0;i<2;++i) {
        struct segment_slot *s=&w->slot[i];
        if (s->spec.event==event && s->spec.segment==segment)
            result=s->error ? -1 : s->opened;
    }
    pthread_mutex_unlock(&w->lock);
    return result;
}

int sw_shutdown(struct segment_writer *w,unsigned timeout_ms)
{
    if (!w->started) return 0;
    struct timespec deadline;
    if (clock_gettime(CLOCK_MONOTONIC,&deadline)) return -1;
    deadline.tv_sec+=timeout_ms/1000;
    deadline.tv_nsec+=(long)(timeout_ms%1000)*1000000;
    if (deadline.tv_nsec>=1000000000) { deadline.tv_sec++; deadline.tv_nsec-=1000000000; }
    pthread_mutex_lock(&w->lock);
    w->stopping=1;
    if (w->active>=0) mark_failed(w,w->active,ECANCELED);
    pthread_cond_signal(&w->changed);
    int rc=0;
    while (!rc && !w->exited) rc=pthread_cond_timedwait(&w->changed,&w->lock,&deadline);
    pthread_mutex_unlock(&w->lock);
    if (rc || pthread_join(w->thread,NULL)) return -1;
    w->started=0;
    return 0;
}

void sw_destroy(struct segment_writer *w)
{
    if (w->started) return;
    free_monitor(w);
    pthread_cond_destroy(&w->changed);
    pthread_mutex_destroy(&w->lock);
}
