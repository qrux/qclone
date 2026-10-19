/* spinner.c: before a spinning source is read (spec v6.2 5.6.6, 6.1): its
 * SMART pending sectors (above zero is the problem state), then, unless it
 * has a problem, a cap on its own error recovery, so a weak sector costs
 * seconds and not a minute: SCT ERC at 7 seconds (smartctl -l scterc,70,70).
 * Both need smartctl, and an enclosure that passes the commands through;
 * whatever comes of it is reported, never fatal. Never on a destination. The
 * cap lasts until the drive is powered off. */
#include "copier/internal.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* Go's strings.ToLower, from plan (src/plan/sort.c). */
char *plan_to_lower(const char *s);

static bool executable(const char *path)
{
	struct stat st;
	return stat(path, &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0111) != 0;
}

/* look_path finds smartctl as Go's exec.LookPath does, on PATH (absolute
 * entries: Go refuses what it finds through a relative one), then in the
 * usual places. The caller frees it; NULL when it isn't there. */
static char *look_path(void)
{
	const char *path = getenv("PATH");
	if (path != NULL) {
		const char *p = path;
		for (;;) {
			const char *end = strchr(p, ':');
			size_t n = end ? (size_t)(end - p) : strlen(p);
			if (n > 0 && p[0] == '/') {
				char *dir = xstrndup(p, n);
				char *full = path_join(dir, "smartctl");
				free(dir);
				if (executable(full))
					return full;
				free(full);
			}
			if (end == NULL)
				break;
			p = end + 1;
		}
	}
	static const char *const known[] = {"/opt/homebrew/sbin/smartctl", "/usr/local/sbin/smartctl", "/usr/sbin/smartctl"};
	for (size_t i = 0; i < QC_LEN(known); i++)
		if (executable(known[i]))
			return xstrdup(known[i]);
	return NULL;
}

/* default_smartctl runs smartctl with a time limit (15 s), capturing its
 * stdout (Go's exec.CommandContext(...).Output()). */
static int default_smartctl(char *const *args, size_t nargs, char **out, size_t *n)
{
	*out = NULL;
	*n = 0;
	char *path = look_path();
	if (path == NULL)
		return -2;
	char **argv = xcalloc(nargs + 2, sizeof *argv);
	argv[0] = path;
	for (size_t i = 0; i < nargs; i++)
		argv[i + 1] = args[i];
	int p[2];
	if (pipe(p) != 0) {
		free(argv);
		free(path);
		return -1;
	}
	pid_t pid = fork();
	if (pid < 0) {
		close(p[0]);
		close(p[1]);
		free(argv);
		free(path);
		return -1;
	}
	if (pid == 0) {
		int null = open("/dev/null", O_RDWR);
		dup2(null, 0);
		dup2(p[1], 1);
		dup2(null, 2); /* Go's Output keeps stderr in the error, off the terminal */
		close(p[0]);
		close(p[1]);
		execv(argv[0], argv);
		_exit(127);
	}
	close(p[1]);
	free(argv);
	free(path);
	sbuf b = {0};
	int64_t deadline = mono_ns() + 15 * NS_S;
	bool killed = false;
	for (;;) {
		int64_t left = deadline - mono_ns();
		if (left <= 0) {
			kill(pid, SIGKILL);
			killed = true;
			break;
		}
		struct pollfd pf = {p[0], POLLIN, 0};
		int r = poll(&pf, 1, (int)QC_MIN(left / NS_MS + 1, (int64_t)1000));
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			continue;
		char buf[4096];
		ssize_t k = read(p[0], buf, sizeof buf);
		if (k < 0 && errno == EINTR)
			continue;
		if (k <= 0)
			break;
		sb_addn(&b, buf, (size_t)k);
	}
	close(p[0]);
	int status = 0;
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
	}
	*n = b.n;
	*out = sb_take(&b);
	if (killed || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
		return -1;
	return 0;
}

cp_smartctl_fn cp_smartctl_run = default_smartctl;

static int smartctl(const char *a, const char *b, const char *dev, char **out, size_t *n)
{
	char *args[3] = {(char *)a, (char *)b, (char *)dev};
	return cp_smartctl_run(args, 3, out, n);
}

/* cp_prepare_spinner checks the source's SMART and caps its error
 * recovery. */
void cp_prepare_spinner(copier *e)
{
	cp_sweeper *sw = e->sw;
	if (sim_drive_ok(&e->opt.sim)) {
		atomic_store(&sw->erc, "not tried (a simulated disk)");
		return;
	}
	if (e->src_dev == NULL) {
		atomic_store(&sw->erc, "not tried (the source is on more than one disk)");
		return;
	}
	char *dev = xasprintf("/dev/%s", e->src_dev->view.info.name);
	char *out;
	size_t n;
	int rc = smartctl("-A", "-j", dev, &out, &n);
	if (rc == 0 || n > 0) {
		int64_t k;
		if (cp_pending_sectors(out, n, &k) && k > 0) {
			char why[64];
			snprintf(why, sizeof why, "SMART: %lld pending sectors", (long long)k);
			cp_src_trouble(e, why);
		}
	}
	free(out);
	if (e->opt.no_erc) {
		atomic_store(&sw->erc, "not tried (--no-erc)");
	} else if (atomic_load(&e->src_problem.on)) {
		atomic_store(&sw->erc, "not tried: the source has a problem, and qclone writes nothing to it, settings included");
	} else {
		rc = smartctl("-l", "scterc,70,70", dev, &out, &n);
		char *text = out ? out : xstrdup("");
		char *low = plan_to_lower(text);
		if (rc == -2)
			atomic_store(&sw->erc, "not tried: smartctl isn't installed");
		else if (strstr(text, "Read: 70 (7.0 seconds)") || strstr(text, "Read:     70 (7.0 seconds)"))
			atomic_store(&sw->erc, "capped at 7 s");
		else if (strstr(low, "not supported"))
			atomic_store(&sw->erc, "the drive doesn't support it");
		else
			atomic_store(&sw->erc, "smartctl couldn't reach the drive (an enclosure that doesn't pass it through?)");
		free(low);
		free(text);
	}
	free(dev);
}

/* cp_pending_sectors reads SMART attribute 197 (Current_Pending_Sector)
 * from smartctl's JSON, as Go's Unmarshal into its struct would: any value
 * of the wrong type in the fields it reads fails it. */
bool cp_pending_sectors(const char *out, size_t n, int64_t *sectors)
{
	cp_json *j = cp_json_parse(out ? out : "", n);
	if (j == NULL)
		return false;
	bool ok = true, found = false;
	int64_t value = 0;
	const cp_json *ata = NULL, *table = NULL;
	if (j->t == CP_JOBJ)
		ata = cp_json_field(j, "ata_smart_attributes");
	else if (j->t != CP_JNULL)
		ok = false;
	if (ok && ata != NULL) {
		if (ata->t == CP_JOBJ)
			table = cp_json_field(ata, "table");
		else if (ata->t != CP_JNULL)
			ok = false;
	}
	if (ok && table != NULL) {
		if (table->t == CP_JARR) {
			for (size_t i = 0; i < table->n && ok; i++) {
				const cp_json *a = &table->items[i];
				int64_t id = 0, raw = 0;
				if (a->t == CP_JOBJ) {
					ok = cp_json_int(cp_json_field(a, "id"), &id);
					const cp_json *r = cp_json_field(a, "raw");
					if (ok && r != NULL) {
						if (r->t == CP_JOBJ)
							ok = cp_json_int(cp_json_field(r, "value"), &raw);
						else if (r->t != CP_JNULL)
							ok = false;
					}
				} else if (a->t != CP_JNULL) {
					ok = false;
				}
				if (ok && id == 197 && !found) {
					found = true;
					value = raw;
				}
			}
		} else if (table->t != CP_JNULL) {
			ok = false;
		}
	}
	cp_json_free(j);
	if (!ok || !found)
		return false;
	*sectors = value;
	return true;
}
