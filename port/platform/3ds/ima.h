// IMA-ADPCM WAV block decoder (stereo or mono). Block: per channel 4-byte header (s16 predictor,
// u8 step index, u8 0), then for stereo 4 bytes of ch0 / 4 bytes of ch1 alternating (8 samples each).
// Output: interleaved s16, 1 + (bytes-4*ch)*2/ch samples per channel. Also compiled on the PC by test_ima.c.
#pragma once
#include <stdint.h>

static const int16_t ima_step[89] = {7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
static const int8_t ima_idx[16] = {-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8};

typedef struct { int pred, idx; } ima_st;

static inline int16_t ima_nib(ima_st *s, unsigned n) {
	int d = ((2 * (int)(n & 7) + 1) * ima_step[s->idx]) >> 3; // same rounding as ffmpeg
	s->pred += (n & 8) ? -d : d;
	if (s->pred > 32767) s->pred = 32767; else if (s->pred < -32768) s->pred = -32768;
	s->idx += ima_idx[n];
	if (s->idx < 0) s->idx = 0; else if (s->idx > 88) s->idx = 88;
	return (int16_t)s->pred;
}

// returns samples per channel written
static inline int ima_decode_block(const uint8_t *b, int bytes, int ch, int16_t *out) {
	ima_st st[2];
	for (int c = 0; c < ch; c++) {
		st[c].pred = (int16_t)(b[4 * c] | (b[4 * c + 1] << 8));
		st[c].idx = b[4 * c + 2] > 88 ? 88 : b[4 * c + 2];
		out[c] = (int16_t)st[c].pred;
	}
	int n = 1;
	for (int o = 4 * ch; o + 4 * ch <= bytes; o += 4 * ch) {
		for (int c = 0; c < ch; c++)
			for (int k = 0; k < 4; k++) {
				uint8_t v = b[o + 4 * c + k];
				out[(n + 2 * k) * ch + c] = ima_nib(&st[c], v & 15);
				out[(n + 2 * k + 1) * ch + c] = ima_nib(&st[c], v >> 4);
			}
		n += 8;
	}
	return n;
}
