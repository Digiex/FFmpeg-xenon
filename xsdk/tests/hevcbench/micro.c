// Instruction costs on the console's core: each loop runs ITERATIONS times, 8 of the instruction a pass, timed with
// the wall clock; cycles = ns x 3.2 (Xenon's 3.2 GHz), the loop's own branch and counter included.
#include <stdint.h>
#include <xsdk/log.h>

#include "check.h"
#include "micro.h"

enum { ITERATIONS = 20 * 1000 * 1000 };

static int16_t halfwords[64] __attribute__((aligned(128))) = { 1, 2, 3, 4, 5, 6, 7, 8 };
static uint8_t bytes[64] __attribute__((aligned(128))) = { 1, 2, 3, 4, 5, 6, 7, 8 };

#define LOOP(name, body, ...)                                                                                       \
	static double name(void)                                                                                       \
	{                                                                                                              \
		int n = ITERATIONS;                                                                                        \
		int a = 3, b = 5, c = 7, d = 9, e = 11, f = 13, g = 15, h = 17, k = 3;                                     \
		const double start = check_now();                                                                          \
		__asm__ volatile("mtctr %[n]\n"                                                                            \
		                 "1:\n" body "bdnz 1b\n"                                                                   \
		                 : [a] "+r"(a), [b] "+r"(b), [c] "+r"(c), [d] "+r"(d), [e] "+r"(e), [f] "+r"(f),           \
		                   [g] "+r"(g), [h] "+r"(h)                                                                \
		                 : [n] "r"(n), [k] "r"(k), [hw] "b"(halfwords), [by] "b"(bytes)                            \
		                 : "ctr", "memory");                                                                       \
		const double seconds = check_now() - start;                                                                \
		return seconds * 1e9 / ((double)ITERATIONS * 8) * 3.2;                                                     \
	}

LOOP(mullw_independent, "mullw %[a],%[a],%[k]\nmullw %[b],%[b],%[k]\nmullw %[c],%[c],%[k]\nmullw %[d],%[d],%[k]\n"
	"mullw %[e],%[e],%[k]\nmullw %[f],%[f],%[k]\nmullw %[g],%[g],%[k]\nmullw %[h],%[h],%[k]\n")
LOOP(mullw_chain, "mullw %[a],%[a],%[k]\nmullw %[a],%[a],%[k]\nmullw %[a],%[a],%[k]\nmullw %[a],%[a],%[k]\n"
	"mullw %[a],%[a],%[k]\nmullw %[a],%[a],%[k]\nmullw %[a],%[a],%[k]\nmullw %[a],%[a],%[k]\n")
LOOP(mulli_independent, "mulli %[a],%[a],58\nmulli %[b],%[b],58\nmulli %[c],%[c],58\nmulli %[d],%[d],58\n"
	"mulli %[e],%[e],58\nmulli %[f],%[f],58\nmulli %[g],%[g],58\nmulli %[h],%[h],58\n")
LOOP(add_independent, "add %[a],%[a],%[k]\nadd %[b],%[b],%[k]\nadd %[c],%[c],%[k]\nadd %[d],%[d],%[k]\n"
	"add %[e],%[e],%[k]\nadd %[f],%[f],%[k]\nadd %[g],%[g],%[k]\nadd %[h],%[h],%[k]\n")
LOOP(slwi_add_pairs, "slwi %[a],%[b],6\nadd %[c],%[c],%[a]\nslwi %[d],%[e],2\nsubf %[c],%[d],%[c]\n"
	"slwi %[f],%[g],1\nsubf %[c],%[f],%[c]\nslwi %[h],%[b],4\nadd %[c],%[c],%[h]\n")
LOOP(lha_independent, "lha %[a],0(%[hw])\nlha %[b],2(%[hw])\nlha %[c],4(%[hw])\nlha %[d],6(%[hw])\n"
	"lha %[e],8(%[hw])\nlha %[f],10(%[hw])\nlha %[g],12(%[hw])\nlha %[h],14(%[hw])\n")
LOOP(lhz_independent, "lhz %[a],0(%[hw])\nlhz %[b],2(%[hw])\nlhz %[c],4(%[hw])\nlhz %[d],6(%[hw])\n"
	"lhz %[e],8(%[hw])\nlhz %[f],10(%[hw])\nlhz %[g],12(%[hw])\nlhz %[h],14(%[hw])\n")
LOOP(lbz_independent, "lbz %[a],0(%[by])\nlbz %[b],1(%[by])\nlbz %[c],2(%[by])\nlbz %[d],3(%[by])\n"
	"lbz %[e],4(%[by])\nlbz %[f],5(%[by])\nlbz %[g],6(%[by])\nlbz %[h],7(%[by])\n")
LOOP(lbz_use, "lbz %[a],0(%[by])\nadd %[b],%[b],%[a]\nlbz %[c],1(%[by])\nadd %[d],%[d],%[c]\n"
	"lbz %[e],2(%[by])\nadd %[f],%[f],%[e]\nlbz %[g],3(%[by])\nadd %[h],%[h],%[g]\n")
LOOP(extsb_independent, "extsb %[a],%[a]\nextsb %[b],%[b]\nextsb %[c],%[c]\nextsb %[d],%[d]\n"
	"extsb %[e],%[e]\nextsb %[f],%[f]\nextsb %[g],%[g]\nextsb %[h],%[h]\n")
LOOP(vaddshs_vmx, "vaddshs 0,0,1\nvaddshs 2,2,1\nvaddshs 3,3,1\nvaddshs 4,4,1\n"
	"vaddshs 5,5,1\nvaddshs 6,6,1\nvaddshs 7,7,1\nvaddshs 8,8,1\n")
LOOP(vslh_vmx, "vslh 0,0,1\nvslh 2,2,1\nvslh 3,3,1\nvslh 4,4,1\nvslh 5,5,1\nvslh 6,6,1\nvslh 7,7,1\nvslh 8,8,1\n")

void micro_run(void)
{
	static const struct {
		const char *name;
		double (*run)(void);
	} tests[] = {
		{ "add, independent", add_independent },
		{ "mullw, independent", mullw_independent },
		{ "mullw, dependent chain", mullw_chain },
		{ "mulli 58, independent", mulli_independent },
		{ "slwi+add/subf (a x58 as shifts)", slwi_add_pairs },
		{ "lbz, independent", lbz_independent },
		{ "lbz then use", lbz_use },
		{ "lhz, independent", lhz_independent },
		{ "lha, independent", lha_independent },
		{ "extsb, independent", extsb_independent },
		{ "vaddshs (VMX), independent", vaddshs_vmx },
		{ "vslh (VMX), independent", vslh_vmx },
	};
	for (unsigned i = 0; i < sizeof(tests) / sizeof(tests[0]); i++)
		xsdk_log_write("micro: %-34s %.2f cycles each", tests[i].name, tests[i].run());
}
