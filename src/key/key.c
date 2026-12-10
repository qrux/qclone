/* key.c: see key.h. */
#include "key/key.h"

#include "key/se.h"

#include "blake3.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __APPLE__
#include <Security/SecRandom.h>
#else
#include <sys/random.h>
#endif

void key_wipe(void *p, size_t n)
{
	volatile uint8_t *v = p;
	while (n--)
		*v++ = 0;
}

/* --- paths ----------------------------------------------------------------- */

char *key_path(void)
{
	const char *f = getenv("TREEFLOW_FILE_KEY");
	if (f != NULL && f[0] != 0)
		return xstrdup(f);
	const char *h = getenv("HOME");
	if (h == NULL || h[0] == 0)
		return NULL;
	return path_join(h, ".config/treeflow.ai/file-key.json");
}

char *key_shown(const char *path)
{
	const char *h = getenv("HOME");
	size_t n = h != NULL ? strlen(h) : 0;
	while (n > 1 && h[n - 1] == '/')
		n--;
	if (n > 0 && strncmp(path, h, n) == 0 && (path[n] == '/' || path[n] == 0))
		return xasprintf("~%s", path + n);
	return xstrdup(path);
}

/* --- base64 ------------------------------------------------------------------ */

static const char b64tab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

char *key_b64(const uint8_t *s, size_t n)
{
	sbuf b = {0};
	for (size_t i = 0; i < n; i += 3) {
		uint32_t v = (uint32_t)s[i] << 16;
		if (i + 1 < n)
			v |= (uint32_t)s[i + 1] << 8;
		if (i + 2 < n)
			v |= s[i + 2];
		sb_addc(&b, b64tab[v >> 18 & 63]);
		sb_addc(&b, b64tab[v >> 12 & 63]);
		sb_addc(&b, i + 1 < n ? b64tab[v >> 6 & 63] : '=');
		sb_addc(&b, i + 2 < n ? b64tab[v & 63] : '=');
	}
	return b.s != NULL ? sb_take(&b) : xstrdup("");
}

static int b64val(char c)
{
	const char *p = c != 0 ? strchr(b64tab, c) : NULL;
	return p != NULL ? (int)(p - b64tab) : -1;
}

uint8_t *key_unb64(const char *s, size_t *n)
{
	size_t len = strlen(s);
	*n = 0;
	if (len % 4 != 0)
		return NULL;
	uint8_t *out = xmalloc(len / 4 * 3 + 1);
	size_t o = 0;
	for (size_t i = 0; i < len; i += 4) {
		bool last = i + 4 == len;
		int a = b64val(s[i]), b = b64val(s[i + 1]);
		int c = s[i + 2] == '=' && last && s[i + 3] == '=' ? -2 : b64val(s[i + 2]);
		int d = s[i + 3] == '=' && last ? -2 : b64val(s[i + 3]);
		if (a < 0 || b < 0 || c == -1 || d == -1 || (c == -2 && d != -2)) {
			free(out);
			return NULL;
		}
		uint32_t v = (uint32_t)a << 18 | (uint32_t)b << 12 | (uint32_t)(c < 0 ? 0 : c) << 6 | (uint32_t)(d < 0 ? 0 : d);
		out[o++] = (uint8_t)(v >> 16);
		if (c >= 0)
			out[o++] = (uint8_t)(v >> 8);
		if (d >= 0)
			out[o++] = (uint8_t)v;
	}
	*n = o;
	return out;
}

/* --- the file's text: a small JSON reader for the one shape it has ------------ */

typedef struct {
	const char *s, *end;
	char *why;
} rd;

static int bad(rd *r, const char *what)
{
	snprintf(r->why, 128, "%s", what);
	return -1;
}

static void ws(rd *r)
{
	while (r->s < r->end && (*r->s == ' ' || *r->s == '\t' || *r->s == '\n' || *r->s == '\r'))
		r->s++;
}

static bool lit(rd *r, const char *w)
{
	ws(r);
	size_t n = strlen(w);
	if ((size_t)(r->end - r->s) >= n && memcmp(r->s, w, n) == 0) {
		r->s += n;
		return true;
	}
	return false;
}

/* str reads a string into *out (the caller frees it). Escapes: \" \\ \/
 * only; the file never needs others. */
static int str(rd *r, char **out)
{
	ws(r);
	if (r->s >= r->end || *r->s != '"')
		return bad(r, "a string was expected");
	r->s++;
	sbuf b = {0};
	while (r->s < r->end && *r->s != '"') {
		char c = *r->s++;
		if ((unsigned char)c < 0x20) {
			sb_free(&b);
			return bad(r, "a control character in a string");
		}
		if (c == '\\') {
			if (r->s >= r->end || (*r->s != '"' && *r->s != '\\' && *r->s != '/')) {
				sb_free(&b);
				return bad(r, "an escape the key file never uses");
			}
			c = *r->s++;
		}
		sb_addc(&b, c);
	}
	if (r->s >= r->end) {
		sb_free(&b);
		return bad(r, "a string doesn't end");
	}
	r->s++;
	*out = b.s != NULL ? sb_take(&b) : xstrdup("");
	return 0;
}

/* skip passes over any one value (for slots this build doesn't read). */
static int skip(rd *r, int depth)
{
	if (depth > 16)
		return bad(r, "nested too deeply");
	ws(r);
	if (r->s >= r->end)
		return bad(r, "a value was expected");
	char c = *r->s;
	if (c == '"') {
		char *s;
		if (str(r, &s) != 0)
			return -1;
		free(s);
		return 0;
	}
	if (c == '{' || c == '[') {
		char close = c == '{' ? '}' : ']';
		r->s++;
		if (lit(r, close == '}' ? "}" : "]"))
			return 0;
		for (;;) {
			if (c == '{') {
				char *k;
				if (str(r, &k) != 0)
					return -1;
				free(k);
				if (!lit(r, ":"))
					return bad(r, "a ':' was expected");
			}
			if (skip(r, depth + 1) != 0)
				return -1;
			if (lit(r, ","))
				continue;
			if (lit(r, close == '}' ? "}" : "]"))
				return 0;
			return bad(r, "a ',' or the end was expected");
		}
	}
	if (lit(r, "null") || lit(r, "true") || lit(r, "false"))
		return 0;
	if (c == '-' || (c >= '0' && c <= '9')) {
		while (r->s < r->end && strchr("+-.eE0123456789", *r->s) != NULL)
			r->s++;
		return 0;
	}
	return bad(r, "a value was expected");
}

static int bytes_of(rd *r, uint8_t **p, size_t *n, const char *what)
{
	char *s;
	if (str(r, &s) != 0)
		return -1;
	*p = key_unb64(s, n);
	free(s);
	if (*p == NULL) {
		snprintf(r->why, 128, "se.%s isn't base64", what);
		return -1;
	}
	return 0;
}

/* num reads a small non-negative integer. */
static int num(rd *r, int *out)
{
	ws(r);
	long v = 0;
	const char *start = r->s;
	while (r->s < r->end && *r->s >= '0' && *r->s <= '9' && v < 1000000)
		v = v * 10 + (*r->s++ - '0');
	if (r->s == start)
		return bad(r, "a number was expected");
	*out = (int)v;
	return 0;
}

/* fixed reads base64 that must decode to exactly n bytes into out. */
static int fixed(rd *r, uint8_t *out, size_t n, const char *what)
{
	char *s;
	if (str(r, &s) != 0)
		return -1;
	size_t got;
	uint8_t *p = key_unb64(s, &got);
	free(s);
	if (p == NULL || got != n) {
		free(p);
		snprintf(r->why, 128, "recovery: a code's %s isn't %zu bytes of base64", what, n);
		return -1;
	}
	memcpy(out, p, n);
	free(p);
	return 0;
}

static int one_code(rd *r, recovery_wrap *w)
{
	bool id = false, salt = false, box = false;
	if (!lit(r, "{"))
		return bad(r, "recovery: a code must be an object");
	for (;;) {
		char *name;
		if (str(r, &name) != 0)
			return -1;
		if (!lit(r, ":")) {
			free(name);
			return bad(r, "a ':' was expected");
		}
		int rc;
		if (strcmp(name, "id") == 0 && !id) {
			id = true;
			rc = num(r, &w->id);
		} else if (strcmp(name, "salt") == 0 && !salt) {
			salt = true;
			rc = fixed(r, w->salt, RECOVERY_SALT, "salt");
		} else if (strcmp(name, "box") == 0 && !box) {
			box = true;
			rc = fixed(r, w->box, RECOVERY_BOX, "box");
		} else {
			rc = bad(r, "recovery: a code has a field this qclone doesn't know, or one twice");
		}
		free(name);
		if (rc != 0)
			return -1;
		if (lit(r, ","))
			continue;
		if (lit(r, "}"))
			break;
		return bad(r, "a ',' or the end was expected");
	}
	if (!id || !salt || !box || w->id < 1 || w->id > RECOVERY_CODES)
		return bad(r, "recovery: a code is missing its id, salt or box");
	return 0;
}

static int recovery_slot(rd *r, key_file *k)
{
	bool made = false, kdf = false, alg = false, codes = false;
	if (!lit(r, "{"))
		return bad(r, "\"recovery\" must be an object or null");
	for (;;) {
		char *name;
		if (str(r, &name) != 0)
			return -1;
		if (!lit(r, ":")) {
			free(name);
			return bad(r, "a ':' was expected");
		}
		int rc = 0;
		char *v = NULL;
		if (strcmp(name, "made") == 0 && !made) {
			made = true;
			if ((rc = str(r, &v)) == 0)
				snprintf(k->rec_made, sizeof k->rec_made, "%s", v);
		} else if (strcmp(name, "kdf") == 0 && !kdf) {
			kdf = true;
			if ((rc = str(r, &v)) == 0 && strcmp(v, RECOVERY_KDF) != 0)
				rc = bad(r, "recovery: a key stretch this qclone doesn't know");
		} else if (strcmp(name, "alg") == 0 && !alg) {
			alg = true;
			if ((rc = str(r, &v)) == 0 && strcmp(v, RECOVERY_ALG) != 0)
				rc = bad(r, "recovery: a box this qclone doesn't know");
		} else if (strcmp(name, "codes") == 0 && !codes) {
			codes = true;
			if (!lit(r, "["))
				rc = bad(r, "recovery: \"codes\" must be a list");
			else if (!lit(r, "]")) {
				for (;;) {
					if (k->ncodes == RECOVERY_CODES) {
						rc = bad(r, "recovery: more codes than qclone makes");
						break;
					}
					if ((rc = one_code(r, &k->codes[k->ncodes])) != 0)
						break;
					for (size_t i = 0; i < k->ncodes; i++)
						if (k->codes[i].id == k->codes[k->ncodes].id)
							rc = bad(r, "recovery: two codes with one id");
					k->ncodes++;
					if (rc != 0 || lit(r, "]"))
						break;
					if (!lit(r, ",")) {
						rc = bad(r, "a ',' or the end was expected");
						break;
					}
				}
			}
		} else {
			rc = bad(r, "\"recovery\" has a field this qclone doesn't know, or one twice");
		}
		free(v);
		free(name);
		if (rc != 0)
			return -1;
		if (lit(r, ","))
			continue;
		if (lit(r, "}"))
			break;
		return bad(r, "a ',' or the end was expected");
	}
	if (!kdf || !alg || !codes)
		return bad(r, "\"recovery\" is missing kdf, alg or codes");
	return 0;
}

static int se_slot(rd *r, key_file *k)
{
	if (!lit(r, "{"))
		return bad(r, "\"se\" must be an object");
	if (lit(r, "}"))
		return bad(r, "\"se\" is empty");
	for (;;) {
		char *name;
		if (str(r, &name) != 0)
			return -1;
		if (!lit(r, ":")) {
			free(name);
			return bad(r, "a ':' was expected");
		}
		int rc;
		if (strcmp(name, "alg") == 0) {
			char *a = NULL;
			rc = str(r, &a);
			if (rc == 0)
				snprintf(k->alg, sizeof k->alg, "%s", a);
			free(a);
		} else if (strcmp(name, "toid") == 0 && k->toid == NULL) {
			rc = bytes_of(r, &k->toid, &k->ntoid, "toid");
		} else if (strcmp(name, "pub") == 0 && k->pub == NULL) {
			rc = bytes_of(r, &k->pub, &k->npub, "pub");
		} else if (strcmp(name, "box") == 0 && k->box == NULL) {
			rc = bytes_of(r, &k->box, &k->nbox, "box");
		} else {
			rc = bad(r, "\"se\" has a field this qclone doesn't know, or one twice");
		}
		free(name);
		if (rc != 0)
			return -1;
		if (lit(r, ","))
			continue;
		if (lit(r, "}"))
			break;
		return bad(r, "a ',' or the end was expected");
	}
	if (k->toid == NULL || k->pub == NULL || k->box == NULL || k->alg[0] == 0)
		return bad(r, "\"se\" is missing alg, toid, pub or box");
	if (strcmp(k->alg, SE_ALG) != 0)
		return bad(r, "\"se\" was sealed with an algorithm this qclone doesn't know");
	return 0;
}

int key_file_parse(const char *text, size_t n, key_file *k, char why[128])
{
	memset(k, 0, sizeof *k);
	why[0] = 0;
	rd r = {text, text + n, why};
	bool seen_v = false, seen_se = false, seen_made = false, seen_yk = false, seen_rec = false;
	if (!lit(&r, "{"))
		return bad(&r, "not a JSON object");
	if (!lit(&r, "}")) {
		for (;;) {
			char *name;
			if (str(&r, &name) != 0)
				goto fail;
			if (!lit(&r, ":")) {
				free(name);
				bad(&r, "a ':' was expected");
				goto fail;
			}
			int rc = 0;
			if (strcmp(name, "v") == 0 && !seen_v) {
				seen_v = true;
				ws(&r);
				if (lit(&r, "2"))
					k->v = 2;
				else
					rc = bad(&r, "a key file version this qclone doesn't know (\"v\" isn't 2)");
			} else if (strcmp(name, "made") == 0 && !seen_made) {
				seen_made = true;
				char *m = NULL;
				rc = str(&r, &m);
				if (rc == 0)
					snprintf(k->made, sizeof k->made, "%s", m);
				free(m);
			} else if (strcmp(name, "se") == 0 && !seen_se) {
				seen_se = true;
				rc = se_slot(&r, k);
			} else if (strcmp(name, "yk") == 0 && !seen_yk) {
				seen_yk = true;
				k->has_yk = !lit(&r, "null");
				if (k->has_yk)
					rc = skip(&r, 0);
			} else if (strcmp(name, "recovery") == 0 && !seen_rec) {
				seen_rec = true;
				if (!lit(&r, "null"))
					rc = recovery_slot(&r, k);
			} else {
				rc = bad(&r, "a field this qclone doesn't know, or one twice");
			}
			free(name);
			if (rc != 0)
				goto fail;
			if (lit(&r, ","))
				continue;
			if (lit(&r, "}"))
				break;
			bad(&r, "a ',' or the end was expected");
			goto fail;
		}
	}
	ws(&r);
	if (r.s != r.end) {
		bad(&r, "something after the object");
		goto fail;
	}
	if (!seen_v) {
		bad(&r, "no \"v\"");
		goto fail;
	}
	if (!seen_se) {
		bad(&r, "no \"se\": this build opens the key only through the Secure Enclave");
		goto fail;
	}
	return 0;
fail:
	key_file_free(k);
	return -1;
}

static void put_str(sbuf *b, const char *s)
{
	sb_addc(b, '"');
	for (; *s; s++) {
		if (*s == '"' || *s == '\\')
			sb_addc(b, '\\');
		sb_addc(b, *s);
	}
	sb_addc(b, '"');
}

char *key_file_text(const key_file *k)
{
	sbuf b = {0};
	char *toid = key_b64(k->toid, k->ntoid), *pub = key_b64(k->pub, k->npub), *box = key_b64(k->box, k->nbox);
	sb_printf(&b, "{\n  \"v\": 2,\n  \"made\": ");
	put_str(&b, k->made);
	sb_add(&b, ",\n  \"se\": {\n    \"alg\": ");
	put_str(&b, k->alg);
	sb_printf(&b, ",\n    \"toid\": \"%s\",\n    \"pub\": \"%s\",\n    \"box\": \"%s\"\n  },\n", toid, pub, box);
	sb_add(&b, "  \"yk\": null,\n  \"recovery\": ");
	if (k->ncodes == 0) {
		sb_add(&b, "null\n}\n");
	} else {
		sb_add(&b, "{\n    \"made\": ");
		put_str(&b, k->rec_made);
		sb_add(&b, ",\n    \"kdf\": \"" RECOVERY_KDF "\",\n    \"alg\": \"" RECOVERY_ALG "\",\n    \"codes\": [\n");
		for (size_t i = 0; i < k->ncodes; i++) {
			char *salt = key_b64(k->codes[i].salt, RECOVERY_SALT), *rbox = key_b64(k->codes[i].box, RECOVERY_BOX);
			sb_printf(&b, "      {\"id\": %d, \"salt\": \"%s\", \"box\": \"%s\"}%s\n", k->codes[i].id, salt, rbox,
			          i + 1 < k->ncodes ? "," : "");
			free(salt);
			free(rbox);
		}
		sb_add(&b, "    ]\n  }\n}\n");
	}
	free(toid);
	free(pub);
	free(box);
	return sb_take(&b);
}

void key_file_free(key_file *k)
{
	if (k == NULL)
		return;
	free(k->toid);
	free(k->pub);
	free(k->box);
	memset(k, 0, sizeof *k);
}

/* --- reading the file ---------------------------------------------------------- */

/* load reads and parses path. NULL, or a refusal: 23 when it isn't there,
 * 27 when it can't be read or parsed. */
static exit_refusal *load(const char *path, key_file *k)
{
	memset(k, 0, sizeof *k);
	int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0) {
		if (errno == ENOENT)
			return exit_new(EXIT_NOKEY, "there's no key file; make one with --make-key");
		return exit_new(EXIT_BADKEY, "the key file can't be read");
	}
	struct stat st;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > 1 << 20) {
		close(fd);
		return exit_new(EXIT_BADKEY, "the key file isn't a plain file of a sensible size");
	}
	size_t n = (size_t)st.st_size;
	char *text = xmalloc(n + 1);
	ssize_t got = pread_full(fd, text, n, 0);
	close(fd);
	if (got < 0 || (size_t)got != n) {
		free(text);
		return exit_new(EXIT_BADKEY, "the key file can't be read");
	}
	char why[128];
	int rc = key_file_parse(text, n, k, why);
	free(text);
	if (rc != 0)
		return exit_new(EXIT_BADKEY, "the key file is damaged: %s", why);
	return NULL;
}

static se_sealed sealed_of(const key_file *k)
{
	/* borrowed: se.h's functions only read these */
	return (se_sealed){.toid = k->toid, .pub = k->pub, .box = k->box,
	                   .ntoid = k->ntoid, .npub = k->npub, .nbox = k->nbox};
}

static exit_refusal *se_refusal(int rc, const char *why)
{
	switch (rc) {
	case SE_NO_ENCLAVE: return exit_new(EXIT_NOENCLAVE, "no Secure Enclave can make or load qclone's key (%s)", why);
	case SE_NO_SESSION:
		return exit_new(EXIT_NOSESSION, "Touch ID can't be asked for here, with no login session on screen (%s)", why);
	case SE_CANCELED: return exit_new(EXIT_CANCELED, "Touch ID was canceled; qclone's key wasn't opened");
	case SE_DAMAGED: return exit_new(EXIT_BADKEY, "the key file is damaged, or isn't sealed to this Mac (%s)", why);
	default: return exit_new(EXIT_BADKEY, "qclone's key couldn't be opened (%s)", why);
	}
}

/* --- making it ------------------------------------------------------------------- */

static int random_bytes(uint8_t *p, size_t n)
{
#ifdef __APPLE__
	return SecRandomCopyBytes(kSecRandomDefault, n, p) == errSecSuccess ? 0 : -1;
#else
	return getrandom(p, n, 0) == (ssize_t)n ? 0 : -1;
#endif
}

/* write_file writes text beside path, 0600, and puts it in place: linked
 * when the file mustn't exist yet (replace false), renamed over it when it
 * must (replace true). NULL, or why not. */
static exit_refusal *write_file(const char *path, const char *text, bool replace)
{
	char *dir = path_dir(path);
	char *tmp = xasprintf("%s.%d.tmp", path, (int)getpid());
	exit_refusal *ref = NULL;
	int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0) {
		ref = exit_new(EXIT_CREATE, "the key file can't be created");
	} else {
		bool ok = fchmod(fd, 0600) == 0 && write_all(fd, text, strlen(text)) == 0 && fsync(fd) == 0;
		ok = close(fd) == 0 && ok;
		if (!ok)
			ref = exit_new(EXIT_CREATE, "the key file can't be written");
		else if (replace ? rename(tmp, path) != 0 : link(tmp, path) != 0)
			ref = !replace && errno == EEXIST
			          ? exit_new(EXIT_EXISTS, "the key file already exists; --make-key never replaces one")
			          : exit_new(EXIT_CREATE, "the key file can't be %s", replace ? "replaced" : "created");
		if (!replace || ref != NULL)
			unlink(tmp);
		if (ref == NULL) {
			int dfd = open(dir, O_RDONLY | O_CLOEXEC);
			if (dfd >= 0) {
				fsync(dfd);
				close(dfd);
			}
		}
	}
	free(tmp);
	free(dir);
	return ref;
}

exit_refusal *key_make(const char *path, char codes[RECOVERY_CODES][RECOVERY_SHOWN])
{
	memset(codes, 0, sizeof(char[RECOVERY_CODES][RECOVERY_SHOWN]));
	struct stat st;
	if (lstat(path, &st) == 0)
		return exit_new(EXIT_EXISTS, "the key file already exists; --make-key never replaces one");
	char *dir = path_dir(path);
	bool dir_ok = stat(dir, &st) == 0 && S_ISDIR(st.st_mode);
	if (!dir_ok) {
		free(dir);
		return exit_new(EXIT_CREATE, "the key file's folder doesn't exist; qclone doesn't make it");
	}
	uint8_t key[KEY_LEN];
	if (random_bytes(key, sizeof key) != 0) {
		free(dir);
		return exit_new(EXIT_INTERNAL, "the system's random source failed");
	}
	se_sealed s;
	char why[128];
	int rc = se_seal(key, &s, why);
	if (rc != SE_OK) {
		key_wipe(key, sizeof key);
		free(dir);
		return se_refusal(rc, why);
	}
	key_file k = {.v = 2, .toid = s.toid, .pub = s.pub, .box = s.box,
	              .ntoid = s.ntoid, .npub = s.npub, .nbox = s.nbox, .ncodes = RECOVERY_CODES};
	rc = recovery_make(key, codes, k.codes);
	key_wipe(key, sizeof key);
	if (rc != 0) {
		se_sealed_free(&s);
		free(dir);
		return exit_new(EXIT_INTERNAL, "the recovery codes couldn't be made");
	}
	/* the reload trap: check the wrapped key comes back as itself before
	 * anything is written */
	if ((rc = se_check(&s, why)) != SE_OK) {
		se_sealed_free(&s);
		key_wipe(codes, sizeof(char[RECOVERY_CODES][RECOVERY_SHOWN]));
		free(dir);
		return se_refusal(rc, why);
	}
	snprintf(k.alg, sizeof k.alg, "%s", SE_ALG);
	fmt_rfc3339(k.made, wall_ns());
	memcpy(k.rec_made, k.made, sizeof k.made);
	char *text = key_file_text(&k);
	se_sealed_free(&s);
	/* linked into place: link() never replaces a file, so one made
	 * meanwhile isn't lost */
	exit_refusal *ref = write_file(path, text, false);
	free(text);
	free(dir);
	if (ref != NULL)
		key_wipe(codes, sizeof(char[RECOVERY_CODES][RECOVERY_SHOWN]));
	return ref;
}

exit_refusal *key_recover(const char *path, const char *typed, int *left)
{
	*left = 0;
	key_file k;
	exit_refusal *ref = load(path, &k);
	if (ref != NULL)
		return ref;
	if (k.ncodes == 0) {
		key_file_free(&k);
		return exit_new(EXIT_BADKEY, "the key file has no recovery codes left");
	}
	char code[RECOVERY_CHARS + 1];
	if (recovery_normalize(typed, code) != 0) {
		key_file_free(&k);
		return exit_new(EXIT_BADKEY, "that isn't a recovery code: 25 letters and digits, in five groups");
	}
	uint8_t key[KEY_LEN];
	size_t used = k.ncodes;
	for (size_t i = 0; i < k.ncodes && used == k.ncodes; i++)
		if (recovery_open(&k.codes[i], code, key) == 0)
			used = i;
	key_wipe(code, sizeof code);
	if (used == k.ncodes) {
		key_file_free(&k);
		return exit_new(EXIT_BADKEY, "that code doesn't open this key file (used up, mistyped, or another key's)");
	}
	se_sealed s;
	char why[128];
	int rc = se_seal(key, &s, why);
	key_wipe(key, sizeof key);
	if (rc == SE_OK && (rc = se_check(&s, why)) != SE_OK)
		se_sealed_free(&s);
	if (rc != SE_OK) {
		key_file_free(&k);
		return se_refusal(rc, why);
	}
	free(k.toid);
	free(k.pub);
	free(k.box);
	k.toid = s.toid, k.pub = s.pub, k.box = s.box;
	k.ntoid = s.ntoid, k.npub = s.npub, k.nbox = s.nbox;
	memmove(&k.codes[used], &k.codes[used + 1], (k.ncodes - used - 1) * sizeof k.codes[0]);
	k.ncodes--;
	key_wipe(&k.codes[k.ncodes], sizeof k.codes[0]);
	char *text = key_file_text(&k);
	ref = write_file(path, text, true);
	free(text);
	if (ref == NULL)
		*left = (int)k.ncodes;
	key_file_free(&k);
	return ref;
}

/* --- showing it ------------------------------------------------------------------- */

exit_refusal *key_show(const char *path, strvec *lines)
{
	key_file k;
	exit_refusal *ref = load(path, &k);
	if (ref != NULL)
		return ref;
	/* an id for the enclave key: BLAKE3 of its public key, which says
	 * nothing about the 32 bytes */
	uint8_t h[32];
	blake3_hasher bh;
	blake3_hasher_init(&bh);
	blake3_hasher_update(&bh, k.pub, k.npub);
	blake3_hasher_finalize(&bh, h, sizeof h);
	char id[17];
	for (int i = 0; i < 8; i++)
		snprintf(id + 2 * i, 3, "%02x", h[i]);
	se_sealed s = sealed_of(&k);
	char why[128];
	int rc = se_check(&s, why);
	char *shown = key_shown(path);
	vec_push(lines, xasprintf("qclone's key: %s", shown));
	free(shown);
	vec_push(lines, xasprintf("  made:           %s", k.made[0] != 0 ? k.made : "(not recorded)"));
	if (rc == SE_OK)
		vec_push(lines, xasprintf("  Secure Enclave: sealed to this Mac; Touch ID opens it (enclave key %s)", id));
	else
		vec_push(lines, xasprintf("  Secure Enclave: sealed, but this Mac can't load it (enclave key %s; %s)", id, why));
	vec_push(lines, xstrdup(k.has_yk ? "  YubiKey:        a slot this qclone can't use yet" : "  YubiKey:        none"));
	if (k.ncodes == 0)
		vec_push(lines, xstrdup("  recovery codes: none"));
	else
		vec_push(lines, xasprintf("  recovery codes: %zu of %d left (made %s)", k.ncodes, RECOVERY_CODES,
		                          k.rec_made[0] != 0 ? k.rec_made : "when not recorded"));
	key_file_free(&k);
	return NULL;
}

/* --- opening it ------------------------------------------------------------------- */

#ifdef QCLONE_KEY_TEST_HOOK
static bool test_set;
static uint8_t test_key[KEY_LEN];

void key_test_use(const uint8_t k[KEY_LEN])
{
	memcpy(test_key, k, KEY_LEN);
	test_set = true;
}

void key_test_clear(void)
{
	key_wipe(test_key, KEY_LEN);
	test_set = false;
}
#endif

exit_refusal *key_open(const char *path, uint8_t out[KEY_LEN])
{
	memset(out, 0, KEY_LEN);
#ifdef QCLONE_KEY_TEST_HOOK
	if (test_set) {
		memcpy(out, test_key, KEY_LEN);
		return NULL;
	}
#endif
	key_file k;
	exit_refusal *ref = load(path, &k);
	if (ref != NULL)
		return ref;
	se_sealed s = sealed_of(&k);
	char why[128];
	int rc = se_open(&s, KEY_REASON, out, why);
	key_file_free(&k);
	if (rc != SE_OK) {
		key_wipe(out, KEY_LEN);
		return se_refusal(rc, why);
	}
	return NULL;
}
