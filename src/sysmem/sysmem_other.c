/* sysmem_other.c: where memory can't be read. */
#if !defined(__APPLE__) && !defined(__linux__)
#include "sysmem/internal.h"

int sysmem_read(int64_t *free_b, int64_t *avail_b, qerr *err)
{
	return qerr_set(err, 0, "not known here");
}
#endif
