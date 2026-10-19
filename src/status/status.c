/* status.c: the snapshot's memory: setting, copying and freeing its strings
 * and arrays. See status.h. */
#include "status/status.h"

void status_set(char **field, const char *v)
{
	char *old = *field;
	*field = v ? xstrdup(v) : NULL;
	free(old);
}

void status_active_free(status_active *a)
{
	if (a == NULL)
		return;
	free(a->show);
	memset(a, 0, sizeof *a);
}

/* Every char * field of status_snapshot: a new one goes here too, so it's
 * copied and freed. */
static const size_t str_fields[] = {
    offsetof(status_snapshot, error_file),      offsetof(status_snapshot, last_error),
    offsetof(status_snapshot, queue_how),       offsetof(status_snapshot, chunk_how),
    offsetof(status_snapshot, mode),            offsetof(status_snapshot, unit),
    offsetof(status_snapshot, src_problem),     offsetof(status_snapshot, dst_problem),
    offsetof(status_snapshot, src_profile),     offsetof(status_snapshot, dst_profile),
    offsetof(status_snapshot, src_profile_how), offsetof(status_snapshot, dst_profile_how),
    offsetof(status_snapshot, layout),          offsetof(status_snapshot, phase),
    offsetof(status_snapshot, unit_now),        offsetof(status_snapshot, erc),
};

static char **str_field(status_snapshot *s, size_t i) { return (char **)((char *)s + str_fields[i]); }

void status_snapshot_free(status_snapshot *s)
{
	if (s == NULL)
		return;
	for (size_t i = 0; i < QC_LEN(str_fields); i++)
		free(*str_field(s, i));
	for (size_t i = 0; i < s->active.n; i++)
		free(s->active.v[i].show);
	vec_free(&s->active);
	vec_free(&s->devices);
	strvec_free(&s->extra);
	memset(s, 0, sizeof *s);
}

void status_snapshot_copy(status_snapshot *dst, const status_snapshot *src)
{
	*dst = *src;
	for (size_t i = 0; i < QC_LEN(str_fields); i++) {
		char **f = str_field(dst, i);
		if (*f)
			*f = xstrdup(*f);
	}
	memset(&dst->active, 0, sizeof dst->active);
	vec_reserve(&dst->active, src->active.n);
	for (size_t i = 0; i < src->active.n; i++) {
		status_active a = src->active.v[i];
		if (a.show)
			a.show = xstrdup(a.show);
		vec_push(&dst->active, a);
	}
	memset(&dst->devices, 0, sizeof dst->devices);
	vec_reserve(&dst->devices, src->devices.n);
	for (size_t i = 0; i < src->devices.n; i++)
		vec_push(&dst->devices, src->devices.v[i]);
	memset(&dst->extra, 0, sizeof dst->extra);
	for (size_t i = 0; i < src->extra.n; i++)
		strvec_push(&dst->extra, src->extra.v[i]);
}
