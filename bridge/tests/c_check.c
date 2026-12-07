/* Compiles the protocol header as C11 so its static asserts run for C too. */
#include "s2q/bridge.h"

int s2q_c_check(void) {
    s2q_shared s = {0};
    s2q_seq_write_begin(&s.tracking_seq);
    s2q_seq_write_end(&s.tracking_seq);
    return (int)s.tracking_seq;
}
