#define _GNU_SOURCE
#include "selfpath.h"
#include "../../tools/evrec_metrics.h"
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

int selfpath_log(struct side_session *s, const char *path)
{
    if (s->log) {
        int rc=fclose(s->log);
        s->log=NULL;
        if (rc) return -1;
    }
    if (s->log_files>=SIDE_FILES) return 0;
    s->metrics_path=path;
    char *name=NULL;
    int n=s->log_files ? asprintf(&name,"%s.side.%u.csv",path,s->log_files)
                       : asprintf(&name,"%s.side.csv",path);
    if (n<0) return -1;
    s->log=evm_exclusive(name);
    free(name);
    if (!s->log) return -1;
    ++s->log_files;
    s->log_rows=0;
    setvbuf(s->log,NULL,_IOLBF,0);
    if (fputs("generation,packet_generation,driver_seq,stamp_ns,epoch,frame_seq,apply_ns,hit,score,result,ready_ns,"
              "policy,dq_ns,scale_done_ns,qbuf_ns,cpu_ns,serial,skipped,dq_total,q_total,driver_breaks,send_lost,restart\n",s->log)<0) {
        fclose(s->log);
        s->log=NULL;
        return -1;
    }
    return 0;
}

static int launch(struct side_session *s, const struct side_config *cfg)
{
    int pair[2];
    char gen[16], parent[24], score[32], obj[32];
    posix_spawn_file_actions_t act;
    if (socketpair(AF_UNIX,SOCK_SEQPACKET|SOCK_NONBLOCK|SOCK_CLOEXEC,0,pair)) return -1;
    snprintf(gen,sizeof(gen),"%u",++s->generation);
    snprintf(parent,sizeof(parent),"%ld",(long)getpid());
    snprintf(score,sizeof(score),"%.9g",cfg->score);
    snprintf(obj,sizeof(obj),"%.9g",cfg->object_threshold);
    char *args[] = {"evrec","--selfpath-worker",gen,(char*)cfg->device,(char*)cfg->model,
                    score,obj,parent,cfg->contiguous ? "contiguous" : "reference",
                    (char *)side_name(s->mode),NULL};
    int rc = posix_spawn_file_actions_init(&act);
    if (!rc) {
        rc = posix_spawn_file_actions_adddup2(&act,pair[1],3);
        if (!rc) rc = posix_spawn(&s->pid,"/proc/self/exe",&act,NULL,args,environ);
        posix_spawn_file_actions_destroy(&act);
    }
    close(pair[1]);
    if (rc) { close(pair[0]); s->pid=0; errno=rc; return -1; }
    s->fd = pair[0];
    s->retired_at = 0;
    s->health = DETECT_LOADING;
    s->last_key = (struct result_key){0};
    s->last_result = MATCH_COUNT;
    /* First tick follows a completed main frame. Preserve that anchor
     * across a worker-only restart. Capture recovery clears the window. */
    struct main_sample anchor=s->match.samples[s->match.latest];
    int have_anchor=s->match.have_main;
    match_begin(&s->match,s->generation,ep_now());
    s->prior=(struct side_cadence){0};
    if (have_anchor) match_main(&s->match,anchor);
    fprintf(stderr,"selfpath start gen=%u pid=%ld ns=%llu\n",s->generation,(long)s->pid,
            (unsigned long long)s->match.started_ns);
    return 0;
}

static void retire(struct side_session *s, const struct side_config *cfg, const char *why)
{
    if (s->fd >= 0) {
        const struct result_window *w = &s->match;
        fprintf(stderr,"selfpath retire gen=%u pid=%ld reason=%s ns=%llu rx=%llu accepted=%llu positive=%llu",
                s->generation,(long)s->pid,why,(unsigned long long)ep_now(),
                (unsigned long long)w->received_total,(unsigned long long)w->totals[MATCH_ACCEPT],
                (unsigned long long)w->positive_total);
        for (int i=MATCH_GENERATION;i<MATCH_DEFER;++i)
            fprintf(stderr," %s=%llu",match_reason(i),(unsigned long long)w->totals[i]);
        fprintf(stderr," pending=%d\n",s->pending);
        close(s->fd);
        s->fd = -1;
    }
    s->online = s->pending = 0;
    cfg->reset();
    if (s->pid > 0 && !s->retired_at) {
        s->retired_at = ep_now();
        kill(s->pid,SIGTERM);
    }
}

static void health(struct side_session *s, const struct side_config *cfg, uint64_t now)
{
    const struct result_window *w = &s->match;
    const enum detect_health status = match_health(w,now);
    if (status != s->health) {
        static const char *const names[] = {"loading","ok","no_valid_result","no_driver_clock","silent"};
        const struct main_sample *slot = &w->samples[s->last_key.driver_seq % MATCH_SLOTS];
        fprintf(stderr,"selfpath health=%s gen=%u pid=%ld ns=%llu epoch=%u driver=%u "
                "packet_ns=%llu main_ns=%llu result=%s last_rx=%llu last_valid=%llu accepted=%llu\n",
                names[status],s->generation,(long)s->pid,(unsigned long long)now,
                w->epoch,s->last_key.driver_seq,(unsigned long long)s->last_key.stamp_ns,
                (unsigned long long)(slot->driver_seq==s->last_key.driver_seq ? slot->stamp_ns : 0),
                match_reason(s->last_result),(unsigned long long)w->received_ns,
                (unsigned long long)w->accepted_ns,(unsigned long long)w->totals[MATCH_ACCEPT]);
        s->health = status;
    }
    if (s->online && !match_fresh(w,now)) {
        s->online = 0;
        cfg->reset();
    }
}

void selfpath_tick(struct side_session *s, const struct side_config *cfg)
{
    uint64_t now = ep_now();
    if (s->pid > 0) {
        int status;
        pid_t r = waitpid(s->pid,&status,WNOHANG);
        if (r == s->pid || (r < 0 && errno == ECHILD)) {
            fprintf(stderr,"selfpath exit gen=%u pid=%ld status=%d ns=%llu\n",s->generation,
                    (long)s->pid,r<0 ? -1 : status,(unsigned long long)now);
            s->pid=0;
            retire(s,cfg,"exit");
            s->retry_at=now+500000000;
        }
    }
    if (!s->pid) {
        if (now >= s->retry_at && launch(s,cfg)) {
            fprintf(stderr,"selfpath spawn gen=%u ns=%llu errno=%d\n",s->generation,
                    (unsigned long long)now,errno);
            s->retry_at=now+1000000000;
        }
        return;
    }
    if (s->retired_at) {
        if (now-s->retired_at > 500000000) kill(s->pid,SIGKILL);
        return;
    }
    struct pollfd p = {.fd=s->fd,.events=POLLIN};
    int ready = poll(&p,1,0);
    if (ready < 0 && errno == EINTR) return;
    if (ready < 0 || (p.revents & (POLLHUP|POLLERR|POLLNVAL))) {
        retire(s,cfg,"channel");
        return;
    }
    for (int i=0;i<16;++i) {
        struct side_packet m;
        if (s->pending) {
            m=s->pending_packet;
            s->pending=0;
        } else {
            ssize_t n=recv(s->fd,&m,sizeof(m),MSG_DONTWAIT|MSG_TRUNC);
            if (n<0 && (errno==EAGAIN || errno==EINTR)) break;
            if (n!=sizeof(m)) { retire(s,cfg,"packet"); return; }
            match_rx(&s->match,ep_now());
        }
        now=ep_now();
        s->last_key=(struct result_key){m.generation,m.driver_seq,m.driver_ns};
        int fresh=match_fresh(&s->match,now);
        struct match_decision d=match_result_for(&s->match,s->last_key,m.detection.hit,cfg->joint,now);
        s->last_result=d.result;
        if (d.result==MATCH_DEFER) {
            s->pending_packet=m;
            s->pending=1;
            break;
        }
        if (s->mode==SIDE_FIFO && d.result!=MATCH_ACCEPT) cfg->reset();
        if (s->mode!=SIDE_FIFO) {
            if (d.result==MATCH_ACCEPT) {
                d.restart_streak=!fresh || !side_continues(&s->prior,s->mode,m.driver_seq,
                    d.source.epoch,m.driver_ns,m.serial,m.skipped,m.breaks);
                s->prior=(struct side_cadence){m.driver_ns,m.serial,m.breaks,m.driver_seq,d.source.epoch};
            } else {
                s->prior=(struct side_cadence){0};
                cfg->reset();
            }
        }
        if (d.result==MATCH_ACCEPT) {
            /* Bad diagnostic timestamps must not change the event decision. */
            if (m.driver_ns<=m.ready_ns && m.ready_ns<=now)
                s->match.accepted_ready_ns=m.ready_ns;
            if (d.restart_streak) cfg->reset();
            cfg->accept(&m.detection,&d.source,now);
            s->online=1;
        }
        if (s->log && s->log_rows>=SIDE_ROWS && selfpath_log(s,s->metrics_path))
            fprintf(stderr,"side metrics rotation failed, logging stopped\n");
        if (s->log) {
            ++s->log_rows;
            if (fprintf(s->log,"%u,%u,%u,%llu,%u,%u,%llu,%d,%.6f,%s,%llu,"
                "%s,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
                ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%d\n",
            s->generation,m.generation,m.driver_seq,(unsigned long long)m.driver_ns,d.source.epoch,
            d.source.seq,(unsigned long long)now,m.detection.hit,(double)m.detection.score,
            match_reason(d.result),(unsigned long long)m.ready_ns,side_name(s->mode),m.dq_ns,
            m.scale_ns,m.qbuf_ns,m.cpu_ns,m.serial,m.skipped,m.dq_total,m.q_total,m.breaks,m.send_lost,
            d.restart_streak)<0) {
                fclose(s->log);
                s->log=NULL;
                fprintf(stderr,"side metrics write failed, logging stopped\n");
            }
        }
    }
    health(s,cfg,ep_now());
    if (s->health==DETECT_SILENT) retire(s,cfg,"no_messages");
}

int selfpath_stop(struct side_session *s, const struct side_config *cfg)
{
    retire(s,cfg,"stop");
    for (int i=0;s->pid>0 && i<100;++i) {
        pid_t r=waitpid(s->pid,NULL,WNOHANG);
        if (r==s->pid || (r<0 && errno==ECHILD)) { s->pid=0; break; }
        if (i==25) kill(s->pid,SIGKILL);
        usleep(10000);
    }
    return s->pid>0 ? -1 : 0;
}
