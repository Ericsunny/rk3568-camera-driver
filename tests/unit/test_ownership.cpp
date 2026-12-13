#include "../../src/resource/unique.h"
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <type_traits>
using camera::UniqueFd;
using camera::Mapping;

static_assert(!std::is_copy_constructible_v<UniqueFd> && !std::is_copy_assignable_v<Mapping>);
static_assert(std::is_nothrow_move_assignable_v<UniqueFd> &&
              std::is_nothrow_move_constructible_v<Mapping>);

static bool closed(int fd) { return fcntl(fd,F_GETFD) == -1 && errno == EBADF; }
static void* region() {
    auto p=mmap(nullptr,4096,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    assert(p!=MAP_FAILED);
    return p;
}
static bool unmapped(void* p) {
    unsigned char v=0;
    return mincore(p,4096,&v)==-1 && errno==ENOMEM;
}
int main() {
    close(STDIN_FILENO); // Only this test process.
    for (int i=0;i<100;++i) {
        auto p=region();
        try {
            UniqueFd in(open("/dev/zero",O_RDONLY|O_CLOEXEC));
            assert(in.get()==0);
            UniqueFd out(dup(in.get()));
            int old=out.get();
            assert(old>0);
            out=std::move(in);
            assert(closed(old) && in.get()==-1 && out.get()==0);
            UniqueFd final(std::move(out));
            int copy=final.release();
            assert(copy==0 && final.get()==-1);
            final.reset(copy);
            Mapping first(p,4096);
            auto discarded=region();
            Mapping second(discarded,4096);
            second=std::move(first);
            assert(unmapped(discarded) && first.get()==MAP_FAILED);
            Mapping last(std::move(second));
            assert(last.get()==p);
            throw 42;
        } catch (int code) { assert(code==42); }
        assert(closed(0) && unmapped(p));
    }
    puts("PASS 100 fault unwinds, fd zero, release, move, no live mappings");
}
