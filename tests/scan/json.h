/* json.h: a small JSON reader for the scan's tests, the stand-in for Go's
 * encoding/json.Unmarshal into map[string]interface{}: objects, arrays,
 * strings (\u escapes decoded to UTF-8), numbers (as double), true, false,
 * null. */
#ifndef QCLONE_TEST_SCAN_JSON_H
#define QCLONE_TEST_SCAN_JSON_H

#include "base/base.h"

typedef enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ } jtype;

typedef struct jv jv;
struct jv {
	jtype t;
	bool b;
	double num;
	char *s; /* J_STR: NUL-terminated (may hold NUL: slen) */
	size_t slen;
	jv **items;  /* J_ARR, J_OBJ: values */
	char **keys; /* J_OBJ: keys */
	size_t n;
};

/* json_parse reads one value from s[0..n); NULL with *err (caller frees) on
 * a syntax error or trailing bytes. */
jv *json_parse(const char *s, size_t n, char **err);
void json_free(jv *v);
/* json_get is o's member key (NULL: missing, or o isn't an object). */
jv *json_get(const jv *o, const char *key);
/* json_del removes o's member key, if any. */
void json_del(jv *o, const char *key);
/* json_equal is Go's reflect.DeepEqual on what Unmarshal made: objects as
 * maps (key order doesn't matter), arrays in order. */
bool json_equal(const jv *a, const jv *b);
/* Shorthands: a member's number (NAN when missing), string (NULL), bool. */
double jnum(const jv *o, const char *key);
const char *jstr(const jv *o, const char *key);
bool jis_null(const jv *o, const char *key); /* present and null */
bool jis_true(const jv *o, const char *key);
bool jis_false(const jv *o, const char *key);

#endif
