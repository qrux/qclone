/* sysmem_linux.c: free and available memory from /proc/meminfo. */
#if defined(__linux__)
#include "sysmem/internal.h"

#include <ctype.h>

/* trim_space is Go's strings.TrimSpace for ASCII: s is changed in place. */
static char *trim_space(char *s)
{
	while (isspace((unsigned char)*s))
		s++;
	size_t n = strlen(s);
	while (n > 0 && isspace((unsigned char)s[n - 1]))
		s[--n] = 0;
	return s;
}

int sysmem_read(int64_t *free_b, int64_t *avail_b, qerr *err)
{
	FILE *f = fopen("/proc/meminfo", "re");
	if (f == NULL)
		return qerr_sys(err, errno, "open", "/proc/meminfo");
	int found = 0;
	char line[512];
	while (fgets(line, sizeof line, f) != NULL) {
		line[strcspn(line, "\n")] = 0;
		char *colon = strchr(line, ':');
		if (colon == NULL)
			continue;
		*colon = 0;
		char *v = trim_space(colon + 1);
		if (str_has_suffix(v, "kB"))
			v[strlen(v) - 2] = 0;
		v = trim_space(v);
		if (*v == 0)
			continue;
		char *end;
		errno = 0;
		long long n = strtoll(v, &end, 10);
		if (*end != 0 || errno != 0)
			continue;
		if (strcmp(line, "MemFree") == 0) {
			*free_b = (int64_t)n << 10;
			found++;
		} else if (strcmp(line, "MemAvailable") == 0) {
			*avail_b = (int64_t)n << 10;
			found++;
		}
	}
	fclose(f);
	if (found < 2)
		return qerr_set(err, 0, "MemFree or MemAvailable missing");
	return 0;
}
#endif
