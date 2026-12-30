/*
 * SHA-256's block function with the processor's own instructions (ARMv8 SHA2: sha256h, sha256h2, sha256su0, sha256su1).
 * Every page of a signed program is hashed when it is first read, so each program's start pays for this function; the
 * plain C one took 5.6 % of SpringBoard's processor time while it started (12-29).
 */
#include <arm_neon.h>

#ifdef __clang__
#define SHA256_ARMV8_TARGET __attribute__((target("sha2"), noinline))
#else
#define SHA256_ARMV8_TARGET __attribute__((noinline))    /* (-march=armv8-a+crypto) */
#endif

static const uint32_t sha256_armv8_k[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
	0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
	0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
	0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
	0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
	0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
	0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

SHA256_ARMV8_TARGET static void
sha256_armv8_compress(uint32_t *state, size_t nblocks, const uint8_t *in)
{
	uint32x4_t abcd = vld1q_u32(state), efgh = vld1q_u32(state + 4);

	for (; nblocks != 0; nblocks--, in += 64) {
		uint32x4_t abcd0 = abcd, efgh0 = efgh, w[4], wk, t;

		for (int i = 0; i < 4; i++) {
			w[i] = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(in + 16 * i)));
		}
		for (int r = 0; r < 16; r++) {          /* four rounds each */
			if (r >= 4) {
				w[r & 3] = vsha256su1q_u32(vsha256su0q_u32(w[r & 3], w[(r + 1) & 3]), w[(r + 2) & 3], w[(r + 3) & 3]);
			}
			wk = vaddq_u32(w[r & 3], vld1q_u32(sha256_armv8_k + 4 * r));
			t = abcd;
			abcd = vsha256hq_u32(abcd, efgh, wk);
			efgh = vsha256h2q_u32(efgh, t, wk);
		}
		abcd = vaddq_u32(abcd, abcd0);
		efgh = vaddq_u32(efgh, efgh0);
	}
	vst1q_u32(state, abcd);
	vst1q_u32(state + 4, efgh);
}
