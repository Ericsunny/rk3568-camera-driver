#include "rate_control.hpp"
#include <cassert>
int main() {
    preview_lab::RateControl j;
    auto first = j.plan(0, true);
    assert(first.kb == 800 && first.qp == 32 && j.budget == 12000);
    j.prev = first;
    for (int s = 0; s < 4; s++)
        j.feedback({s, 0, s == 3 ? 400 : 800, 60, 100000, 6000});
    auto weak = j.plan(1, false);
    assert(weak.kb == 440 && weak.qp == 36 && j.budget == 8000);
    j.feedback({3, 0, 0, -2, 0, 0});
    assert(j.plan(2, false).kb == 800 && j.budget == 12000);
    j.feedback({-1, Q, 0, 0, 0, 0});
    assert(j.want && j.plan(3, false).qp < rescue_qp);
    auto emergency = j.plan(4, true);
    assert(emergency.qp == rescue_qp && !j.want && !j.rescue);
    j.feedback({0, 4, 800, 80, 400000, 2600});
    auto next = j.plan(19, true);
    assert(next.qp == 39);
    j.feedback({-1, P, 0, 0, 0, 0});
    assert(j.plan(27, true).qp == 39);
    j.feedback({3, 0, 0, -1, 0, 0});
    j.feedback({3, 1, 900, 70, 500000, 0});
    assert(j.plan(28, false).kb == 440);
    j.feedback({3, 2, 900, 70, 850000, 0});
    assert(j.plan(29, false).kb == 800);
}
