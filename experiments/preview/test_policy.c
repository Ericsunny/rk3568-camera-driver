#include <assert.h>
#include "policy.h"
int main(void) {
    assert(!slow_run(3, 1099, 20000));
    assert(!slow_run(3, 1100, 11999));
    int late = slow_run(0, 1100, 12000);
    assert(!abandon_hd(P, late, 12000, 0) && abandon_hd(Q, late, 12000, 0));
    assert(abandon_hd(P, slow_run(late, 1400, 16000), 28000, 0));
    assert(!abandon_hd(Q, 0, 60000, 0) && abandon_hd(Q, 0, 60001, 0));
    assert(!abandon_hd(P, 0, 45000, 3500) && abandon_hd(P, 0, 45000, 3499));
    assert(same_source(10, 22) && same_source(22, 10) && !same_source(22, 9));
    assert(!can_upgrade(110000, 8000, 349999) && can_upgrade(129999, 8000, 350000));
    assert(!can_upgrade(130000, 8000, 370000) && !can_upgrade(110000, 7999, 370000));
    assert(emergency_qp(32, 1, 1) == 42 && emergency_qp(32, 1, 0) == 32 &&
           emergency_qp(32, 0, 1) == 32);
}
