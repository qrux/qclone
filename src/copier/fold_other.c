/* fold_other.c: elsewhere, names always differ by case. */
#if !defined(__APPLE__)
#include "copier/internal.h"

bool cp_case_sensitive(const char *path)
{
	(void)path;
	return true;
}
#endif
