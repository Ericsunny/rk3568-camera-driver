#include "../../src/health/readiness.h"
#include "../../src/health/result_age.h"
#include <cassert>
#include <iostream>
int main() {
    using namespace readiness;
    Snapshot s{};
    s.schema_version=status_v2::schema; s.length=sizeof s; s.instance=42;
    s.owner=100; s.recorder=101; s.now_ns=5000000000;
    auto& f=s.frame;
    f.version=PROGRESS_VERSION; f.size=sizeof f; f.phase=CAPTURING;
    f.serial=1; f.instance=42; f.preroll_ready=1; f.epoch=f.generation=1;
    f.sent_ns=f.complete_ns=f.valid_ns=s.now_ns;
    f.health=DETECT_OK; f.accepted=10; f.completed=100;
    f.volume_state=VOL_READY; f.volume_sample_ms=5000; f.free_mb=1001;
    result_age::Sample age{};
    assert(!result_age::read(s,s.now_ns,age));
    f.result_source_ns=f.valid_ns-53480024;
    f.result_ready_ns=f.valid_ns-1050584;
    assert(result_age::read(s,s.now_ns+500000000,age));
    assert(age.to_ready==52429440 && age.delivery==1050584 && age.to_accept==53480024);
    assert(!result_age::read(s,s.now_ns+2000000001,age) && !age.to_accept);
    assert(!result_age::read(s,s.now_ns-1,age));
    auto invalid=s;
    invalid.frame.result_ready_ns=f.valid_ns+1;
    assert(!result_age::read(invalid,s.now_ns,age));
    invalid.frame.result_ready_ns=f.result_source_ns-1;
    assert(!result_age::read(invalid,s.now_ns,age));
    invalid=s; invalid.frame.result_source_ns=f.valid_ns-MATCH_AGE_NS;
    assert(result_age::read(invalid,s.now_ns,age));
    --invalid.frame.result_source_ns;
    assert(!result_age::read(invalid,s.now_ns,age));
    invalid=s; invalid.frame.phase=REOPENING;
    assert(!result_age::read(invalid,s.now_ns,age));
    invalid=s; invalid.frame.health=DETECT_SILENT;
    assert(!result_age::read(invalid,s.now_ns,age));
    std::cout<<"PASS result age: 200 ms limit, freshness, clock order, offline, recovery\n";
    assert(usable(s,100,s.now_ns) && !usable(s,101,s.now_ns) && !usable(s,100,s.now_ns+2000000000));
    f.preroll_ready=0; assert(!usable(s,100,s.now_ns)); f.preroll_ready=1;
    f.free_mb=999; assert(!usable(s,100,s.now_ns)); f.free_mb=1001;
    f.health=DETECT_SILENT; assert(!usable(s,100,s.now_ns)); f.health=DETECT_OK;
    assert(!advancing(s,s));
    auto b=s; ++b.frame.completed; ++b.frame.accepted; ++b.frame.valid_ns;
    assert(advancing(s,b)); ++b.instance; assert(!advancing(s,b));
    std::string frames="#tb 0: 1/90000\n";
    for (int i=0;i<31;++i) frames+="0, 0, "+std::to_string(i*3000)+", 0, 0, data\n";
    assert(cadence(frames) && !cadence(frames+"0,0,93000,\n"));
    frames.replace(frames.find("9000,"),4,"8000"); assert(!cadence(frames));
    std::cout<<"PASS readiness: identity, detection, freshness, storage, preroll, progress and 31 frame cadence\n";
}
