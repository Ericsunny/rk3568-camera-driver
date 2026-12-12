#define _GNU_SOURCE
#include "../../src/storage/volume.h"
#include "../../src/storage/names.h"
#include "../../src/config/recorder_options.h"
#include <assert.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

static enum { REAL, LOW, DROP, ROOT_ONLY, READ_ONLY, ENOUGH, PROBE_FAIL, FAULT } scenario;
static unsigned queries;
int __real_fstatvfs(int fd, struct statvfs *fs);
int __wrap_fstatvfs(int fd, struct statvfs *fs)
{
    ++queries;
    if (scenario == REAL) return __real_fstatvfs(fd, fs);
    if (scenario == DROP || scenario == ROOT_ONLY || scenario == FAULT) {
        errno = scenario == FAULT ? EIO : ENOENT;
        return -1;
    }
    *fs = (struct statvfs){.f_frsize = 1024 * 1024, .f_bavail = scenario == LOW ? 500 : 2000,
                           .f_flag = scenario == READ_ONLY ? ST_RDONLY : 0};
    return 0;
}
int __wrap_statvfs(const char *path, struct statvfs *fs)
{
    fprintf(stderr, "unexpected path query: %s\n", path);
    assert(scenario == ROOT_ONLY && !strcmp(path,"/"));
    *fs = (struct statvfs){.f_frsize = 1024 * 1024, .f_bavail = 6000};
    return 0;
}
int __real_fdatasync(int fd);
int __wrap_fdatasync(int fd)
{
    if (scenario != PROBE_FAIL) return __real_fdatasync(fd);
    errno = EIO;
    return -1;
}

int main(void)
{
    assert(VOL_RECLAIM(1000)==1200 && VOL_RESUME(1000)==2000 && VOL_TARGET(1000)==2100);
    assert(recorder_number("--kbps","126322") && !recorder_number("--kbps","126323"));
    assert(recorder_number("--ts-offset","0xffffffff") && !recorder_number("--ts-offset","4294967296"));
    assert(!recorder_number("--rga-size","640x360x") && recorder_number("--rga-size","640x360"));
    assert(!recorder_number("--det-score","1e-800") && !recorder_number("--det-score","0.45x"));
    assert(!event_prefix_ok("/tmp/\xc0\xaf") && !event_prefix_ok("/tmp/\xed\xa0\x80"));
    assert(!event_prefix_ok("/tmp/\xf0\x90") && !event_prefix_ok("/tmp/bad\nname"));
    char boundary[480];
    memset(boundary,'a',sizeof boundary);
    boundary[170] = boundary[341] = '/';
    boundary[473] = 0;
    assert(!event_prefix_ok(boundary));
    boundary[472] = 0;
    assert(event_prefix_ok(boundary));
    puts("PASS numeric bounds, UTF-8 and 472/473 prefix limit");

    struct volume_policy p = {.state=VOL_READY,.minimum=1000};
    volume_update(&p,VOL_OK,1000,10,0);
    assert(volume_ready(&p,20010) && !volume_ready(&p,20011));
    volume_update(&p,VOL_OK,500,20012,0);
    volume_update(&p,VOL_LOST,-1,20013,0);
    volume_update(&p,VOL_OK,1999,20014,1);
    assert(p.low_latched && !p.consecutive && !volume_ready(&p,20015));
    volume_update(&p,VOL_OK,2000,20016,1);
    assert(!volume_ready(&p,20017));
    volume_update(&p,VOL_OK,2000,20018,1);
    assert(volume_ready(&p,20019) && !p.low_latched);
    puts("PASS 20 s expiry, 1999 blocked, two confirmed 2000 MiB samples");

    char folder[]="/tmp/entrance-disk-XXXXXX", old[96];
    assert(mkdtemp(folder));
    struct volume v;
    scenario=ENOUGH;
    assert(volume_open_at(&v,folder,1000,-1,"wrong-mount") && v.fd==-1);
    assert(!volume_open(&v,folder,1000));
    assert(v.policy.state==VOL_READY && v.policy.free_mb==2000);
    puts("PASS first freshly probed sample is immediately usable");
    scenario=LOW;
    assert(!volume_sample(&v) && v.policy.low_latched);
    scenario=DROP;
    assert(!volume_sample(&v) && v.policy.state==VOL_UNKNOWN);
    scenario=ROOT_ONLY;
    assert(!volume_sample(&v) && v.policy.low_latched);
    scenario=READ_ONLY;
    assert(!volume_sample(&v) && v.policy.state==VOL_FAILED);
    scenario=FAULT;
    assert(!volume_sample(&v) && v.policy.state==VOL_FAILED);
    scenario=PROBE_FAIL;
    assert(!volume_sample(&v) && v.policy.state==VOL_FAILED);
    scenario=ENOUGH;
    assert(!volume_sample(&v) && volume_sample(&v));
    unsigned before=queries;
    for (int i=0; i<10000; ++i) {
        int ok;
        assert(volume_space(&v,v.policy.sampled_ms,&ok)==2000 && ok);
    }
    assert(before==queries);
    puts("PASS 500 -> lost -> root-only 6000 blocked, readonly/EIO/sync fault, 10000 cached reads");
    snprintf(old,sizeof old,"%s.old",folder);
    assert(!rename(folder,old) && !mkdir(folder,0700));
    assert(!volume_sample(&v) && v.policy.state==VOL_UNKNOWN && queries==before);
    assert(!rmdir(folder) && !rename(old,folder));
    assert(!volume_sample(&v) && volume_sample(&v));
    char other[96];
    snprintf(other,sizeof other,"0/%s","other-mount");
    assert(!volume_same(folder,other));
    assert(!fchmod(v.fd,0755) && !volume_sample(&v) && !fchmod(v.fd,0700));
    puts("PASS path replaced, wrong mount identity, owner mode change, original directory recovery");

    FILE *first=volume_create(v.fd,"event.part");
    assert(first && fputs("new",first)>=0 && !fclose(first));
    assert(!volume_create(v.fd,"event.part"));
    assert(!symlinkat("event.part",v.fd,"event.h264"));
    assert(!volume_create(v.fd,"event.h264") && !volume_unused(v.fd,"event"));
    assert(volume_publish(v.fd,"event.part","event.h264")==-1 && errno==EEXIST);
    assert(!unlinkat(v.fd,"event.h264",0));
    assert(!volume_publish(v.fd,"event.part","event.h264"));
    assert(!unlinkat(v.fd,"event.h264",0));
    assert(!volume_monitor(&v) && volume_monitor(&v)<0);
    assert(!volume_close(&v) && v.fd==-1 && v.wake==-1 && !rmdir(folder));
    puts("PASS sampler stop and descriptor release");
    puts("PASS exclusive create and no-replace publish");
    return 0;
}
