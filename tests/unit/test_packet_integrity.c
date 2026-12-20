#include <assert.h>
#include <stdio.h>
#include "../../tools/evrec_integrity.h"

static void exercise(size_t n)
{
    struct ev_identity id = { 7, 8, 9, 10, 123456789 };
    struct ev_proof proof;
    unsigned char src[8193], copy[8193], expected[32], actual[32];
    SHA256_CTX stream;

    for (size_t i = 0; i < n; i++) src[i] = (unsigned char)(i * 37);
    assert(!ev_copy_bound(&proof, id, copy, src, n));
    assert(proof.bytes == n && !memcmp(src, copy, n));
    assert(SHA256_Init(&stream));
    assert(ev_verify_packet(&stream, &proof, id, copy, n - 1) == EBADMSG);
    copy[n - 1] ^= 1;
    assert(ev_verify_packet(&stream, &proof, id, copy, n) == EBADMSG);
    copy[n - 1] ^= 1;

    struct ev_identity wrong[] = { id, id, id, id, id };
    wrong[0].epoch++;
    wrong[1].seq++;
    wrong[2].pkt++;
    wrong[3].driver++;
    wrong[4].media_ns++;
    for (size_t i = 0; i < sizeof wrong / sizeof *wrong; ++i)
        assert(ev_verify_packet(&stream, &proof, wrong[i], copy, n) == EBADMSG);

    /* Even replacing the data and its tag together must not cross identities. */
    struct ev_proof other;
    src[0] ^= 1;
    assert(!ev_copy_bound(&other, wrong[1], copy, src, n));
    assert(ev_verify_packet(&stream, &other, id, copy, n) == EBADMSG);
    src[0] ^= 1;
    assert(!ev_verify_packet(&stream, &proof, id, src, n));
    assert(SHA256_Final(actual, &stream));
    assert(SHA256(src, n, expected) && !memcmp(expected, actual, 32));
}

int main(void)
{
    const size_t sizes[] = { 1, 4095, 4096, 4097, 8192, 8193 };
    for (size_t i = 0; i < sizeof sizes / sizeof *sizes; i++) exercise(sizes[i]);
    puts("PASS packet identity, copy boundaries and failed updates");
    return 0;
}
