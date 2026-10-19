/* clone_darwin.c: cloning a file on macOS. */
#if defined(__APPLE__)
#include "copier/internal.h"

#include <sys/clonefile.h>

/* cp_clone_file makes dst a copy of src: an APFS clone when the volume can
 * (no data copied, blocks shared until changed), a plain copy otherwise. */
int cp_clone_file(const char *src, const char *dst, qerr *err)
{
	if (clonefile(src, dst, CLONE_NOFOLLOW) == 0)
		return 0;
	return cp_copy_plain(src, dst, err);
}
#endif
