/* sysmem.c: see sysmem.h. */
#include "sysmem/sysmem.h"
#include "sysmem/internal.h"

int64_t sysmem_default(void)
{
	int64_t free_b, avail_b;
	if (sysmem_read(&free_b, &avail_b, NULL) != 0)
		return 0;
	return sysmem_pick(free_b, avail_b);
}

int64_t sysmem_pick(int64_t free_b, int64_t avail_b) { return QC_MIN(free_b, avail_b / 2); }

int64_t sysmem_half_available(void)
{
	int64_t free_b, avail_b;
	if (sysmem_read(&free_b, &avail_b, NULL) != 0)
		return 0;
	return avail_b / 2;
}
