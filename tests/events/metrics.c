/* Exercise the real optional metadata writer, without a capture device. */
#define _GNU_SOURCE
#include "../../tools/evrec_metrics.h"
#include <assert.h>

int main(int argc, char **argv)
{
    struct evm_context m = {0};
    assert(argc == 2 && evm_open(&m, argv[1]) == 0);
    m.media_origin_ns = UINT64_C(79550000000);
    for (unsigned i = 0; i < 7; ++i) evm_new_epoch(&m);
    for (unsigned i = 0; i < 5; ++i) {
        struct evm_row *r=evm_begin(&m,108+i,158+i,0,0x2000,
            UINT64_C(89550000000)+((8+i)*1000000u+15)/30*1000u,1);
        assert(r);
        evm_encoded(r);
        evm_input_returned(r);
        evm_qbuf(r);
        evm_completed(&m,r);
    }
    assert(evm_finish(&m) == 0);
    return 0;
}
