/* In-process evidence only. No digest or native integer layout is exported. */
#ifndef EVREC_INTEGRITY_H
#define EVREC_INTEGRITY_H

#include <stdint.h>
#include <errno.h>
#include <string.h>
/* Use the board's allocation-free OpenSSL 1.1 SHA-256 interface. */
#ifndef OPENSSL_API_COMPAT
#define OPENSSL_API_COMPAT 0x10100000L
#endif
#include <openssl/sha.h>

struct ev_proof {
	uint32_t bytes;
	unsigned char digest[SHA256_DIGEST_LENGTH];
};

struct ev_identity {
	uint32_t epoch, seq, pkt, driver;
	uint64_t media_ns;
};

static inline int ev_hash_begin(SHA256_CTX *ctx, struct ev_identity id, uint32_t n)
{
	const uint32_t fields[] = { id.epoch, id.seq, id.pkt, id.driver, n };
	return SHA256_Init(ctx) && SHA256_Update(ctx, fields, sizeof fields) &&
	       SHA256_Update(ctx, &id.media_ns, sizeof id.media_ns);
}

/* The first read into scratch is trusted. Hash each block before publishing
 * it to the ring. Never retain a pointer to the MPP packet. */
static inline int ev_copy_bound(struct ev_proof *proof, struct ev_identity id,
				unsigned char *dst, const void *src, size_t len)
{
	unsigned char scratch[4096] __attribute__((aligned(64)));
	const unsigned char *in = (const unsigned char *)src;
	SHA256_CTX ctx;

	if (!dst || !src || !len || len > UINT32_MAX)
		return EINVAL;
	proof->bytes = 0;
	if (!ev_hash_begin(&ctx, id, (uint32_t)len))
		return EIO;
	for (size_t off = 0; off < len; ) {
		size_t n = len - off;
		if (n > sizeof scratch)
			n = sizeof scratch;
		memcpy(scratch, in + off, n);
		if (!SHA256_Update(&ctx, scratch, n))
			return EIO;
		memcpy(dst + off, scratch, n);
		off += n;
	}
	if (!SHA256_Final(proof->digest, &ctx))
		return EIO;
	proof->bytes = (uint32_t)len;
	return 0;
}

/* Only the writer mutates the segment digest. Verify identity and payload
 * before accounting a packet. Only bytes belong in the file digest. */
static inline int ev_verify_packet(SHA256_CTX *stream, const struct ev_proof *proof,
				   struct ev_identity id, const void *data, size_t len)
{
	unsigned char got[SHA256_DIGEST_LENGTH];
	SHA256_CTX ctx;

	if (!data || !len || len != proof->bytes)
		return EBADMSG;
	if (!ev_hash_begin(&ctx, id, proof->bytes) || !SHA256_Update(&ctx, data, len) ||
	    !SHA256_Final(got, &ctx))
		return EIO;
	if (memcmp(got, proof->digest, sizeof got))
		return EBADMSG;
	return SHA256_Update(stream, data, len) ? 0 : EIO;
}
#endif
