/* se_other.c: se.h where there's no Secure Enclave (every platform but
 * macOS): qclone has no key there, so every call refuses. */
#ifndef __APPLE__
#include "key/se.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int none(char why[128])
{
	snprintf(why, 128, "qclone's key needs a Mac's Secure Enclave");
	return SE_NO_ENCLAVE;
}

int se_seal(const uint8_t key[32], se_sealed *out, char why[128])
{
	(void)key;
	memset(out, 0, sizeof *out);
	return none(why);
}

int se_check(const se_sealed *s, char why[128])
{
	(void)s;
	return none(why);
}

int se_open(const se_sealed *s, const char *reason, uint8_t key[32], char why[128])
{
	(void)s;
	(void)reason;
	memset(key, 0, 32);
	return none(why);
}

void se_sealed_free(se_sealed *s)
{
	if (s == NULL)
		return;
	free(s->toid);
	free(s->pub);
	free(s->box);
	memset(s, 0, sizeof *s);
}
#endif
