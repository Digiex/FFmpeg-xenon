// Runs on the PC: whether h264_lists.h's limits on far vectors read the same samples as the standard's, which repeats a
// picture's edge without end, and stay within what the border shader fills. x264's clips never reach that far.
//
//   gcc -O2 -I <repo> -o /tmp/far far_vectors.c && /tmp/far
#include <stdio.h>

#include "xsdk/gpu/h264_lists.h"

static int inside(int v, int size)
{
	return v < 0 ? 0 : v >= size ? size - 1 : v;
}

// Blocks of 8 luma samples with the filter's 2 before and 3 after; of 4 chroma samples with 1 after. Shaders read whole words.
static long check(int size, int chroma, int down, long *wrong)
{
	const int pad = chroma ? JX_CHROMA_PAD : JX_LUMA_PAD, block = chroma ? 4 : 8;
	const int from = chroma ? 0 : -2, to = chroma ? 5 : 11;
	long cases = 0;
	for (int at = 0; at < size; at += block / 2)
		for (int v = -2600; v <= 2600; v++, cases++) {
			const int real = at + v;
			const int start = chroma ? down ? jx_clip(real, -8, size) : jx_within(real, size, 8, 0)
				: down ? jx_clip(real, -16, size + 4) : jx_within(real, size, 16, 4);
			int bad = !down && ((start ^ real) & 3);
			for (int i = from; i < to; i++)
				bad |= inside(real + i, size) != inside(start + i, size);
			const int first = down ? start + from : (start + from) & ~3, last = down ? start + to - 1 : (start + to - 1) | 3;
			bad |= first < -pad || last >= size + pad;
			if (bad && !(*wrong)++)
				printf("%s %s: size %d, at %d, vector %d: read from %d\n", chroma ? "chroma" : "luma", down ? "down" : "across", size, at, v, start);
		}
	return cases;
}

int main(void)
{
	long wrong = 0, cases = 0;
	for (int mbs = 2; mbs <= 120; mbs += mbs < 24 ? 1 : 24)
		for (int down = 0; down < 2; down++)
			cases += check(mbs * 16, 0, down, &wrong) + check(mbs * 8, 1, down, &wrong);
	printf("far vectors: %ld cases, %ld wrong\n", cases, wrong);
	return wrong != 0;
}
