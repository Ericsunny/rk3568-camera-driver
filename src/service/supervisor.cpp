// Single-threaded owner of four private process groups. File enumeration,
// decoding, hash verification and reclamation all run outside this loop.
#include "supervisor.h"
#include "backlog.h"
#include "lease.h"
#include "../resource/unique.h"
#include "../config/candidate.h"
#include "../storage/target.h"
#include "../health/channel.h"
#include "../health/status.h"
#include "../../tools/camera_process.h"
#include <algorithm>
#include <cstring>
#include <iostream>
#include <poll.h>
#include <sys/prctl.h>
#include <sys/socket.h>

namespace service {
namespace fs=std::filesystem;
using namespace camera;
namespace {
volatile sig_atomic_t exiting;
void stop(int) { exiting=1; }
uint64_t now_ns() {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC,&t);
    return uint64_t(t.tv_sec)*1000000000+t.tv_nsec;
}
constexpr uint64_t second=1000000000;
#ifdef ENTRANCE_TEST_SUPERVISOR
constexpr uint64_t unit=100000000;
#else
constexpr uint64_t unit=second;
#endif
constexpr uint64_t startup=15*unit, stall=6*unit, writer_limit=5*unit;
constexpr uint64_t capture_stop=20*unit, delivery_limit=120*unit;
#ifdef ENTRANCE_TEST_SUPERVISOR
constexpr uint64_t job_timeout=12*unit;
#else
constexpr uint64_t job_timeout=delivery_limit;
#endif
const uint64_t backoff[]={5*unit,30*unit,120*unit};

struct Pair {
    UniqueFd parent,child;
    void open_pair() {
        int s[2];
        if (socketpair(AF_UNIX,SOCK_SEQPACKET|SOCK_NONBLOCK|SOCK_CLOEXEC,0,s))
            throw std::runtime_error("socketpair failed");
        parent.reset(s[0]);
        child.reset(s[1]);
    }
    void sent() { child.reset(); }
    void reset() { child.reset(); parent.reset(); }
};

struct Group {
    pid_t pid=-1;
    int code=-1;
    uint64_t started=0, stopping=0;
    bool killed=false;
    bool active() const { return pid>0; }
    void adopt(pid_t id) {
        if (id<0) throw std::runtime_error("cannot launch child");
        pid=id;
        started=now_ns();
        code=-1;
        stopping=0;
        killed=false;
        // Both sides call setpgid so shutdown cannot race the child's exec.
        if (setpgid(pid,pid) && errno!=EACCES && errno!=ESRCH)
            throw std::runtime_error("cannot isolate child");
    }
    bool reap() {
        if (!active()) return true;
        if (code<0) {
            int status=0;
            auto got=waitpid(pid,&status,WNOHANG);
            if (!got || (got<0 && errno==EINTR)) return false;
            code=got==pid ? status_code(status) : 1;
        }
        // Subreaper receives orphaned ffmpeg/ffprobe and worker children.
        int st;
        while (waitpid(-pid,&st,WNOHANG)>0) {}
        if (!kill(-pid,0) || errno!=ESRCH) return false;
        pid=-1;
        return true;
    }
    void terminate() {
        if (stopping || !active()) return;
        stopping=now_ns();
        kill(-pid,SIGTERM);
    }
    void escalate(uint64_t now) {
        if (stopping && !killed && now>=stopping+unit) {
            kill(-pid,SIGKILL);
            killed=true;
        }
    }
};

struct Supervisor {
    fs::path bin,dir,root;
    bool once=false;
    bool managed=false, failed=false, closing=false, finished=false, final_scan=false;
    uint64_t instance=0,last_frame=0,writer_at=0,stop_at=0,drain_until=0;
    uint64_t next_scan=0,next_sweep=0,freeze_until=0,retention_budget=0;
    unsigned interval=0, peak=0,flags=0,delivered=0,errors=0,retries=0, scans=0;
    UniqueFd exclusive, archive;
    volume run{},storage{};
    Group recorder,worker,cleaner,scanner;
    Pair status,result;
    status_v2::Publisher publisher;
    progress_sample sample{};
    std::deque<Job> jobs;
    std::string cursor;
    Batch last{};
    status_v2::Archive storage_audit{};
    bool scan_final=false, audit_archive=true;
    uint64_t next_audit=0,blocked_since=0;
    unsigned retiring=0;
    pid_t service_pid=getpid();

    void setup(int argc,char **argv) {
        if (argc<4 || std::string(argv[2])!="--") throw std::runtime_error("usage: camera_service RUN -- EVREC [ARGS]");
        bin=fs::canonical("/proc/self/exe").parent_path();
        dir=fs::absolute(argv[1]);
        candidate::check_package(bin,argv[3]);
        candidate::check_output(bin,dir);
        const auto choice=recording::mode();
        once=choice==recording::Mode::Once;
        auto parent=recording::pin(dir.parent_path(),choice);
        auto output=recording::pin(dir,once ? choice : recording::Mode::Directory);
        struct stat p{}, d{};
        if (fstat(parent.get(),&p) || fstat(output.get(),&d) || p.st_dev!=d.st_dev)
            throw std::runtime_error("run must reside on the selected volume");
        retention::private_dir(dir);
        if (store::exists_at(bin/".needs-maintenance")) throw std::runtime_error("needs maintenance, launch blocked");
        exclusive.reset(open(bin.c_str(),O_DIRECTORY|O_RDONLY|O_CLOEXEC));
        if (exclusive.get()<0 || flock(exclusive.get(),LOCK_EX|LOCK_NB)) throw std::runtime_error("candidate already owns capture");
        if (prctl(PR_SET_CHILD_SUBREAPER,1)) throw std::runtime_error("cannot supervise descendants");
        unsigned minimum=VOL_LIMIT_MB;
        for (int i=4;i<argc;++i) if (!strcmp(argv[i],"--disk-min-mb")) {
            if (++i==argc || !recorder_number("--disk-min-mb",argv[i])) throw std::runtime_error("invalid recording watermarks");
            minimum=std::stoul(argv[i]);
        }
        if (volume_open_at(&run,dir.c_str(),minimum,output.get(),nullptr) || setenv("ENTRANCE_RUN_IDENTITY",run.identity,1) ||
            setenv("ENTRANCE_VOLUME_MIN_MB",std::to_string(minimum).c_str(),1))
            throw std::runtime_error("recording directory preflight failed");
        root=dir;
        if (const char *path=getenv("CAMERA_RETENTION_ROOT")) {
            managed=true;
            root=path;
            if (volume_open_at(&storage,path,minimum,parent.get(),nullptr) || setenv("ENTRANCE_ARCHIVE_IDENTITY",storage.identity,1))
                throw std::runtime_error("archive preflight failed");
            retention::Policy limits;
            interval=limits.interval;
            archive.reset(retention::enroll(root,dir));
            retention_budget=limits.high*retention::mib;
        } else retention_budget=1024*retention::mib;
        status.open_pair();
        if (!publisher.open_local()) std::cerr<<"[service] local status unavailable\n";
        instance=now_ns()^(uint64_t(service_pid)<<32);
        if (setenv("ENTRANCE_PROGRESS_ID",std::to_string(instance).c_str(),1))
            throw std::runtime_error("cannot assign instance");
        if (exiting) throw std::runtime_error("stopped during preflight");
        pid_t child=fork();
        if (!child) {
            signal(SIGTERM,SIG_DFL); signal(SIGINT,SIG_DFL);
            if (setpgid(0,0) || prctl(PR_SET_PDEATHSIG,SIGTERM) || getppid()!=service_pid) _exit(126);
            status.parent.reset();
            // If the package lock is already fd 4, move it before dup2.
            if (fcntl(exclusive.get(),F_DUPFD,6)<0 ||
                dup2(status.child.get(),PROGRESS_FD)<0 || fcntl(PROGRESS_FD,F_SETFD,0)) _exit(126);
            if (status.child.get()!=PROGRESS_FD) status.child.reset();
            execv(argv[3],argv+3);
            _exit(127);
        }
        recorder.adopt(child);
        status.sent();
        unsetenv("ENTRANCE_PROGRESS_ID");
        UniqueFd pidfile(openat(run.fd,"producer.pid",O_WRONLY|O_CREAT|O_CLOEXEC|O_NOFOLLOW|O_EXCL,0600));
        auto line=std::to_string(child)+"\n";
        if (pidfile.get()<0 || write(pidfile.get(),line.data(),line.size())!=ssize_t(line.size()))
            throw std::runtime_error("cannot publish producer.pid");
        std::cerr<<"[service] start pid="<<service_pid<<" recorder="<<child<<" instance="<<instance<<"\n";
    }

    void progress(uint64_t now) {
        for (unsigned i=0;i<16;++i) {
            progress_sample p{};
            auto n=recv(status.parent.get(),&p,sizeof p,MSG_DONTWAIT|MSG_TRUNC);
            if (n<=0) break;
            if (n!=sizeof p || !channel_valid(&sample,&p,instance,now_ns())) {
                std::cerr<<"[service] invalid progress instance="<<instance<<"\n";
                continue;
            }
            if (p.completed>sample.completed) last_frame=p.complete_ns;
            if (!p.busy || !sample.busy || p.writer_progress!=sample.writer_progress) writer_at=now;
            if (p.sealed!=sample.sealed) next_scan=0;
            if (p.health!=sample.health || p.generation!=sample.generation)
                std::cerr<<"[service] detector instance="<<instance<<" ns="<<p.sent_ns
                         <<" generation="<<p.generation<<" health="<<p.health
                         <<" received="<<p.received<<" accepted="<<p.accepted<<"\n";
            if (p.phase==REOPENING && !freeze_until) freeze_until=now+capture_stop;
            if (p.completed>sample.completed && p.phase==CAPTURING) freeze_until=0;
            if (p.phase==DRAINING && !closing) { closing=true; stop_at=now; }
            sample=p;
        }
        unsigned wanted=flags&ADMISSION_BACKLOG;
        if (sample.busy && now>=writer_at+writer_limit) wanted|=ADMISSION_WRITER;
        if (flags!=wanted) std::cerr<<"[service] writer admission="<<wanted<<" ns="<<now<<"\n";
        flags=wanted;
        if (flags!=sample.admission) {
            admission control{instance,PROGRESS_VERSION,flags};
            (void)send(status.parent.get(),&control,sizeof control,MSG_DONTWAIT|MSG_NOSIGNAL);
        }
        if (closing || finished) return;
        uint64_t deadline=freeze_until ? freeze_until : last_frame ? last_frame+stall : recorder.started+startup;
        if (now>=deadline) {
            std::cerr<<"[service] progress timeout instance="<<instance<<" ns="<<now
                     <<" phase="<<sample.phase<<" completed="<<sample.completed<<" epoch="<<sample.epoch<<"\n";
            failed=true;
            stop_capture(now);
        }
    }

    void stop_capture(uint64_t now) {
        if (!closing) {
            closing=true;
            stop_at=now;
            if (recorder.active() && recorder.code<0) kill(recorder.pid,SIGTERM);
        }
    }

    void start_scan() {
        result.open_pair();
        scan_final=finished;
        audit_archive=finished || now_ns()>=next_audit;
        retiring=0;
        for (auto& j:jobs) if (j.tries>3) { j.tries=5; ++retiring; }
        pid_t child=fork();
        if (!child) {
            signal(SIGINT,SIG_DFL); signal(SIGTERM,SIG_DFL);
            if (setpgid(0,0) || prctl(PR_SET_PDEATHSIG,SIGTERM) || getppid()!=service_pid) _exit(126);
            result.parent.reset(); status.parent.reset();
            try {
                if (!volume_same(dir.c_str(),run.identity) ||
                    (managed && !volume_same(root.c_str(),storage.identity)))
                    throw std::runtime_error("volume changed");
                auto b=scan(root,dir,managed,jobs,cursor,scan_final,audit_archive);
                auto n=send(result.child.get(),&b,sizeof b,MSG_NOSIGNAL|MSG_DONTWAIT);
                _exit(n==sizeof b ? 0 : 1);
            } catch (const std::exception& e) {
                std::cerr<<"[scan] "<<e.what()<<"\n";
                _exit(1);
            }
        }
        scanner.adopt(child);
        result.sent();
        ++scans;
    }
    void scan_step(uint64_t now) {
        if (scanner.active()) {
            if (!scanner.reap()) {
                if (now>=scanner.started+20*second) scanner.terminate();
                scanner.escalate(now);
                if (scanner.stopping && now>scanner.stopping+3*second) throw std::runtime_error("scanner not released");
                return;
            }
            Batch b{};
            bool ok=!scanner.code && recv(result.parent.get(),&b,sizeof b,MSG_DONTWAIT|MSG_TRUNC)==sizeof b &&
                    b.count+jobs.size()<=capacity;
            result.reset();
            if (!ok) {
                flags|=ADMISSION_BACKLOG;
                storage_audit.audited_ns=0;
                next_audit=0;
                std::cerr<<"[scan] unavailable, retain disk tasks\n";
                if (finished) failed=true;
                next_scan=now+second;
                return;
            }
            for (auto it=jobs.begin();it!=jobs.end();) {
                if (it->tries==5) it=jobs.erase(it); else ++it;
            }
            if (audit_archive) {
                // Only a successful, managed archive sweep supplies evidence.
                next_audit=now+60*second;
                storage_audit={managed ? scanner.started : 0,b.invalid_receipts,b.invalid_media,
                         b.failed_receipts,b.holds};
                if (b.invalid_receipts!=last.invalid_receipts || b.invalid_media!=last.invalid_media ||
                    b.failed_receipts!=last.failed_receipts)
                    std::cerr<<"[audit] invalid_receipts="<<b.invalid_receipts
                             <<" invalid_media="<<b.invalid_media
                             <<" failed_receipts="<<b.failed_receipts<<"\n";
                if (b.orphan || last.orphan)
                    std::cerr<<"[scan] orphan="<<b.orphan<<" orphan_bytes="<<b.orphan_bytes
                             <<" oldest_s="<<b.orphan_oldest<<"\n";
            } else {
                b.invalid_receipts=last.invalid_receipts;
                b.invalid_media=last.invalid_media;
                b.failed_receipts=last.failed_receipts;
                b.orphan=last.orphan;
                b.orphan_bytes=last.orphan_bytes;
                b.orphan_oldest=last.orphan_oldest;
            }
            if (scan_final && b.orphan) failed=true;
            const auto blocked=b.bytes>=retention_budget;
            if (blocked!=bool(flags&ADMISSION_BACKLOG) || b.conflicts!=last.conflicts)
                std::cerr<<"[scan] bytes="<<b.bytes<<" conflicts="<<b.conflicts<<" admission_block="<<blocked<<"\n";
            if (blocked) flags|=ADMISSION_BACKLOG; else flags&=~ADMISSION_BACKLOG;
            if (b.count || b.pending!=last.pending || (audit_archive && b.orphan))
                std::cerr<<"[scan] disk="<<b.pending<<" admit="<<b.count<<" existing="<<jobs.size()
                         <<" more="<<b.more<<" orphan="<<b.orphan<<"\n";
            for (unsigned i=0;i<b.count;i++) jobs.push_back(Job{b.keys[i]});
            cursor=b.more && b.count ? b.keys[b.count-1] : "";
            peak=std::max(peak,static_cast<unsigned>(jobs.size()));
            last=b;
            // After a full final scan with no outstanding tasks and no
            // capacity reservation, the recorder cannot seal another job.
            if (scan_final && jobs.empty() && !b.count && !b.more && !retiring) {
                final_scan=true;
                if (b.pending || b.conflicts) failed=true;
            }
            next_scan=b.more || finished || (!scan_final && closing) ? now : now+second;
        }
        if (final_scan || now<next_scan || (closing && !finished)) return;
        if (finished && !jobs.empty() && !last.more && now<scanner.started+second) return;
        bool hold=std::any_of(jobs.begin(),jobs.end(),[](auto& j){return j.tries>3;});
        if (!hold && jobs.size()==capacity && now<scanner.started+second) return;
        // Limit disk accounting passes even when all 32 places are taken.
        start_scan();
    }

    void delivery_step(uint64_t now) {
        if (worker.active()) {
            if (!worker.reap()) {
                if (!worker.stopping && now>=worker.started+job_timeout) {
                    std::cerr<<"[delivery] timeout group="<<worker.pid<<"\n";
                    worker.terminate();
                }
                worker.escalate(now);
                if (worker.stopping && now>worker.stopping+3*second)
                    throw std::runtime_error("delivery group not released");
                return;
            }
            Job item=jobs.front();
            jobs.pop_front();
            if (!worker.code && !worker.stopping) ++delivered;
            else if ((worker.code==75 || worker.stopping) && item.tries<3) {
                item.due=now+backoff[item.tries++];
                ++retries;
                std::cerr<<"[delivery] retry="<<item.tries<<" key="<<item.key<<" ns="<<item.due<<"\n";
                jobs.push_back(item);
            } else {
                ++errors;
                failed=true;
                item.tries=4;
                jobs.push_back(item);
                std::cerr<<"[delivery] hold key="<<item.key<<" code="<<worker.code<<"\n";
            }
            if (last.more || finished || worker.code) next_scan=0;
        }
        if (jobs.empty() || (closing && !finished)) return;
        auto it=std::find_if(jobs.begin(),jobs.end(),[&](auto& j){return j.tries<=3 && j.due<=now;});
        if (it==jobs.end()) return;
        if (it!=jobs.begin()) std::iter_swap(it,jobs.begin());
        auto path=root/(jobs.front().key+".json");
        worker.adopt(spawn({(bin/"camera_delivery").string(),path.string()},-1,-1,true));
    }

    void tick(uint64_t now) {
        if (!finished) {
            progress(now);
            if (exiting || (once && now>=recorder.started+15*second)) stop_capture(now);
            if (recorder.reap()) {
                finished=closing=true;
                failed|=recorder.code!=0;
                drain_until=now+delivery_limit;
                next_scan=0;
                cursor.clear();
                std::cerr<<"[service] capture exit="<<recorder.code<<" last_completed="<<sample.completed<<"\n";
            } else if (recorder.code>=0) {
                stop_capture(now);
                recorder.terminate();
            }
            if (closing && !finished && now>=stop_at+capture_stop)
                throw std::runtime_error("recorder not released");
        }
        if (cleaner.active()) {
            if (cleaner.reap()) {
                if (cleaner.code) std::cerr<<"[retention] pass incomplete\n";
                next_sweep=now+interval*second;
            } else if (closing || now>=cleaner.started+delivery_limit) {
                cleaner.terminate();
                cleaner.escalate(now);
                if (now>cleaner.stopping+3*second) throw std::runtime_error("retention not released");
            }
        }
        if (managed && !closing && !cleaner.active() && now>=next_sweep)
            cleaner.adopt(spawn({(bin/"camera_retention").string(),root.string()},-1,-1,true));
        if (finished && now>=drain_until) throw std::runtime_error("delivery drain deadline, disk jobs retained");
        scan_step(now);
        delivery_step(now);
        status_v2::Snapshot view{status_v2::schema,sizeof(status_v2::Snapshot),
            service_pid,recorder.pid,instance,now_ns(),last.pending,last.bytes,last.oldest_seconds,
            last.conflicts,static_cast<unsigned>(jobs.size()),peak,delivered,errors,retries,
            closing,flags,scanner.active(),sample};
        if (!(flags | sample.admission)) blocked_since=0;
        else if (!blocked_since) blocked_since=view.now_ns;
        view.blocked_since_ns=blocked_since;
        view.orphans=last.orphan;
        view.orphan_bytes=last.orphan_bytes;
        view.orphan_oldest_s=last.orphan_oldest;
        publisher.publish(view,storage_audit);
    }

    void release() {
        for (Group *g:{&scanner,&worker,&cleaner,&recorder}) if (g->active()) g->terminate();
        auto end=now_ns()+3*second;
        bool live;
        do {
            live=false;
            for (Group *g:{&scanner,&worker,&cleaner,&recorder}) if (g->active() && !g->reap()) {
                live=true;
                if (g!=&recorder) g->escalate(now_ns());
            }
            if (live) usleep(20000);
        } while (live && now_ns()<end);
        if (live) {
            std::cerr<<"[service] needs maintenance, no restart. groups="<<recorder.pid<<","
                     <<scanner.pid<<","<<worker.pid<<","<<cleaner.pid<<"\n";
            // Leave an explicit interlock even if the abandoned task later exits.
            if (exclusive.get()>=0) {
                int fd=openat(exclusive.get(),".needs-maintenance",O_CREAT|O_EXCL|O_CLOEXEC|O_WRONLY,0600);
                if (fd>=0) { fsync(fd); close(fd); fsync(exclusive.get()); }
                else if (errno!=EEXIST) std::cerr<<"[service] interlock could not be persisted\n";
            }
            failed=true;
        }
    }
};
} // namespace

int supervise(int argc,char **argv) {
    struct sigaction sa{};
    sa.sa_handler=stop;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT,&sa,nullptr);
    sigaction(SIGTERM,&sa,nullptr);
    Supervisor s;
    try {
        s.setup(argc,argv);
        while (!s.final_scan || s.cleaner.active()) {
            s.tick(now_ns());
            poll(nullptr,0,40);
        }
    } catch (const std::exception& e) {
        std::cerr<<"[service] "<<e.what()<<"\n";
        s.failed=true;
    }
    std::cerr<<"[service] last sample="<<s.sample.serial<<" opened="<<s.sample.opened
             <<" sealed="<<s.sample.sealed<<" seal_ns="<<s.sample.seal_ns
             <<" preview_stop_ns="<<s.sample.preview_stop_ns<<" encoder_failures="<<s.sample.encoder_failures
             <<" return_failures="<<s.sample.return_failures<<"\n";
    s.release();
    std::cerr<<"[service] peak="<<s.peak<<" delivered="<<s.delivered<<" retries="<<s.retries
             <<" errors="<<s.errors<<" scans="<<s.scans<<" failed="<<s.failed<<"\n";
    return s.failed ? 1 : 0;
}
} // namespace service
