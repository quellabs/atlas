/* Input: the first byte picks a message, the rest is its encoding. Anything that
 * decodes must encode back to exactly the same bytes. */
#include "atlas/msg.h"

#include <stdlib.h>
#include <string.h>

#define TRY(n, name)                                              \
    case n: {                                                     \
        at_##name m;                                              \
        if (at_decode_##name(&arena, data, size, &m) != AT_OK)    \
            break;                                                \
        if (at_encode_##name(&buf, &m) != AT_OK)                  \
            abort();                                              \
        if (buf.len != size || memcmp(buf.data, data, size) != 0) \
            abort();                                              \
        break;                                                    \
    }

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 1) {
        return 0;
    }
    int pick = data[0] % 37;
    data++;
    size--;
    at_arena arena = { 0 };
    at_buf   buf   = { 0 };
    switch (pick) {
        TRY(0, hello)
        TRY(1, welcome)
        TRY(2, reject)
        TRY(3, node_report)
        TRY(4, task_start)
        TRY(5, task_ref)
        TRY(6, task_status)
        TRY(7, claim)
        TRY(8, claim_result)
        TRY(9, node_info)
        TRY(10, task_info)
        TRY(11, synced)
        TRY(12, saved_task)
        TRY(13, master_list)
        TRY(14, join)
        TRY(15, master_result)
        TRY(16, raft_message)
        TRY(17, document)
        TRY(18, log_request)
        TRY(19, log_lines)
        TRY(20, program)
        TRY(21, piece)
        TRY(22, server_list)
        TRY(23, login)
        TRY(24, recovery)
        TRY(25, chain)
        TRY(26, census)
        TRY(27, block_set)
        TRY(28, block_list)
        TRY(29, saved_block)
        TRY(30, recover)
        TRY(31, recovered)
        TRY(32, task_proof)
        TRY(33, adopt)
        TRY(34, trust_list)
        TRY(35, recovery_state)
        TRY(36, manager_status)
    }
    at_arena_free(&arena);
    at_buf_free(&buf);
    return 0;
}
