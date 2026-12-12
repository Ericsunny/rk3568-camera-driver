#include "yolo.h"
#include <cmath>
#include <cstdlib>
#include <cstring>
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

static int cmp_box(const void *a, const void *b)
{
	const auto *x = static_cast<const yolo_box*>(a);
	const auto *y = static_cast<const yolo_box*>(b);

	return (x->score < y->score) - (x->score > y->score);
}
static float box_iou(const yolo_box *a, const yolo_box *b)
{
	float xx1 = a->x1 > b->x1 ? a->x1 : b->x1;
	float yy1 = a->y1 > b->y1 ? a->y1 : b->y1;
	float xx2 = a->x2 < b->x2 ? a->x2 : b->x2;
	float yy2 = a->y2 < b->y2 ? a->y2 : b->y2;
	float w = xx2 - xx1 > 0 ? xx2 - xx1 : 0;
	float h = yy2 - yy1 > 0 ? yy2 - yy1 : 0;
	float inter = w * h;
	float ua = (a->x2 - a->x1) * (a->y2 - a->y1) +
		   (b->x2 - b->x1) * (b->y2 - b->y1) - inter;

	return ua > 0 ? inter / ua : 0;
}
int yolo_decode(const yolo_plane *oa, unsigned count, int contiguous, float threshold,
                yolo_box *res, int maxn, float *p_maxscore)
{
	if (!oa || !res || !p_maxscore || count != YOLO_OUTPUTS || maxn < 1 ||
	    !std::isfinite(threshold) || threshold < 0 || threshold > 1) return -1;
	for (unsigned i = 0; i < count; ++i) {
		const auto& a = oa[i];
		const unsigned grid = 80u >> (i / 3);
		const unsigned channels = i % 3 == 0 ? 64 : i % 3 == 1 ? 80 : 1;
		if (!a.data || a.height != grid || a.width != grid || a.channels != channels ||
		    a.bytes < grid * grid * channels || a.zp < -128 || a.zp > 127 ||
		    !std::isfinite(a.scale) || a.scale <= 0) return -1;
	}
	static const int strides[3] = { 8, 16, 32 };
	int n = 0, s, y, x, k, side, c;

	*p_maxscore = 0;

	for (s = 0; s < 3; s++) {
		const yolo_plane *areg = &oa[s * 3 + 0];
		const yolo_plane *acls = &oa[s * 3 + 1];
		const int gh = areg->height, gw = areg->width;
		const int stride = strides[s];
		int idx;
		const int8_t *reg = areg->data, *cls = acls->data;
		int8_t maxima[80 * 80];
		uint8_t winners[80 * 80];
		if (contiguous) {
			int cells = gh * gw;
			memcpy(maxima, cls, (size_t)cells);
			memset(winners, 0, (size_t)cells);
			for (c = 1; c < 80; ++c) {
				const int8_t *plane = cls + (size_t)c * cells;
				int pos = 0;
#if defined(__aarch64__) && defined(__ARM_NEON)
				// Keep the first class on ties, including equal INT8 extrema.
				const auto label = vdupq_n_u8(static_cast<uint8_t>(c));
				for (; pos + 16 <= cells; pos += 16) {
					const auto value = vld1q_s8(plane + pos);
					const auto prior = vld1q_s8(maxima + pos);
					const auto winner = vld1q_u8(winners + pos);
					const auto changed = vcgtq_s8(value, prior);
					vst1q_s8(maxima + pos, vmaxq_s8(value, prior));
					vst1q_u8(winners + pos, vbslq_u8(changed, label, winner));
				}
#endif
				for (; pos < cells; ++pos) {
					if (plane[pos] > maxima[pos]) {
						maxima[pos] = plane[pos];
						winners[pos] = (uint8_t)c;
					}
				}
			}
		}
		for (y = 0; y < gh; y++) {
			for (x = 0; x < gw; x++) {
				float bestv = 0, conf, d[4] = { 0, 0, 0, 0 };
				int best = -1;

				idx = y * gw + x;
				if (contiguous) {
					float v = (maxima[idx] - acls->zp) * acls->scale;
					if (v > 0) { bestv = v; best = winners[idx]; }
				} else for (c = 0; c < 80; c++) {
					float v = (cls[(size_t)c * gh * gw + idx] - acls->zp) *
						  acls->scale;

					if (v > bestv) {
						bestv = v;
						best = c;
					}
				}
				// score_sum is not an objectness probability.
				conf = bestv;
				if (conf > *p_maxscore)
					*p_maxscore = conf;
				if (best < 0 || conf < threshold)
					continue;
				for (side = 0; side < 4; side++) {
					float p[16], mx = -1e9f, sum = 0, acc = 0;

					for (k = 0; k < 16; k++) {
						float v = (reg[((size_t)side * 16 + k) * gh * gw + idx] -
							   areg->zp) * areg->scale;

						p[k] = v;
						if (v > mx)
							mx = v;
					}
					for (k = 0; k < 16; k++) {
						p[k] = expf(p[k] - mx);
						sum += p[k];
					}
					for (k = 0; k < 16; k++)
						acc += (p[k] / sum) * k;
					d[side] = acc;
				}
				if (n < maxn) {
					float cx = (x + 0.5f) * stride, cy = (y + 0.5f) * stride;

					res[n].x1 = cx - d[0] * stride;
					res[n].y1 = cy - d[1] * stride;
					res[n].x2 = cx + d[2] * stride;
					res[n].y2 = cy + d[3] * stride;
					res[n].score = conf;
					res[n].cls = best;
					n++;
				}
			}
		}
	}
	/* 贪心 NMS */
	if (n > 1) {
		int keep = 0, i, j;

		qsort(res, (size_t)n, sizeof(res[0]), cmp_box);
		for (i = 0; i < n; i++) {
			int drop = 0;

			for (j = 0; j < keep; j++) {
				if (res[i].cls == res[j].cls && box_iou(&res[i], &res[j]) > 0.45f) {
					drop = 1;
					break;
				}
			}
			if (!drop)
				res[keep++] = res[i];
		}
		n = keep;
	}
	return n;
}
