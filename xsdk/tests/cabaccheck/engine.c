// One of the two CABAC engines behind plain functions: build.sh compiles this file with CABAC_WINDOW 0 and 1.
#include "libavcodec/cabac.c"
#include "libavcodec/cabac_functions.h"

#define NAME2(engine, name) engine##name
#define NAME1(engine, name) NAME2(engine, name)
#define NAME(name) NAME1(ENGINE, name)

int NAME(init)(CABACContext *c, const uint8_t *buf, int size);
int NAME(bin)(CABACContext *c, uint8_t *state);
int NAME(bypass)(CABACContext *c);
int NAME(sign)(CABACContext *c, int value);
int NAME(bits)(CABACContext *c, int n);
int NAME(terminate)(CABACContext *c);
const uint8_t *NAME(skip)(CABACContext *c, int n);
const uint8_t *NAME(next)(const CABACContext *c);
const uint8_t *NAME(position)(const CABACContext *c);

int NAME(init)(CABACContext *c, const uint8_t *buf, int size) { return ff_init_cabac_decoder(c, buf, size); }
int NAME(bin)(CABACContext *c, uint8_t *state) { return get_cabac_inline(c, state); }
int NAME(bypass)(CABACContext *c) { return get_cabac_bypass(c); }
int NAME(sign)(CABACContext *c, int value) { return get_cabac_bypass_sign(c, value); }
int NAME(terminate)(CABACContext *c) { return !!get_cabac_terminate(c); }
const uint8_t *NAME(skip)(CABACContext *c, int n) { return skip_bytes(c, n); }
const uint8_t *NAME(next)(const CABACContext *c) { return cabac_next_byte(c); }
const uint8_t *NAME(position)(const CABACContext *c) { return cabac_read_position(c); }

int NAME(bits)(CABACContext *c, int n)
{
#if CABAC_WINDOW
	return get_cabac_bypass_bits(c, n);
#else
	int value = 0;
	while (n--)
		value = value * 2 + get_cabac_bypass(c);
	return value;
#endif
}
