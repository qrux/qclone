# qclone in C: conventions

qclone v8 is a C rewrite of the Go version (spec qclone-v8, Behavior 9:
"Copy mode ... is rewritten in C with behavior unchanged ... The Go version
is retired"). The Go sources were removed once the port was whole; they are
in git history, last in the commit before "v8: retire the Go version". The
table below says where each Go file went. Everything here exists so the modules read alike and fit
together. Behavior, output text and exit codes stay exactly as the Go version
had them unless the v8 spec changes them.

## Layout

| Go | C |
|---|---|
| `internal/<pkg>/<file>.go` | `src/<pkg>/<file>.c` (same base names) |
| the package's exported API | `src/<pkg>/<pkg>.h` (guard `QCLONE_<PKG>_H`) |
| shared unexported pieces | `src/<pkg>/internal.h` |
| `<file>_darwin.go` / `_linux.go` / `_other.go` | `<file>_darwin.c` wrapped in `#if defined(__APPLE__)`, `_linux.c` in `#if defined(__linux__)`, `_other.c` in `#if !defined(__APPLE__) && !defined(__linux__)` |
| `internal/<pkg>/*_test.go` | `tests/<pkg>/test_<file>.c` (one binary per folder) |
| `cmd/qclone`, `cmd/mkdemo` | `src/cmd/qclone/*.c`, `src/cmd/mkdemo/*.c` |
| `internal/blake3`, `internal/cdc` | retired: `vendor/qachunk` (Chk-PHTE and BLAKE3, shared with RevFS) |

The Makefile finds every `src/**/*.c` (outside `src/cmd`) and every
`tests/<dir>/` by itself; nobody edits it to add a file.

## Names

- Every public function and type starts with its module's name:
  `errlog_new`, `errlog_log`, `devstat_for_path`, `plan_resolve`.
- Types are `snake_case` typedefs: `typedef struct errlog errlog;`. A Go
  method `(*Log).Count` becomes `errlog_count(errlog *l)`; on a module's
  secondary type, `<module>_<type>_<method>` (`dispatch_queue_push`).
- Go constants become `enum` values or `#define`s in capitals with the
  module's prefix: `EXIT_USAGE`, `PLAN_ORDER_HASH`.
- Keep Go's doc comments, rewritten for C where needed, with their spec
  references. Match the Go code's comment density and voice: plain, exact,
  American English.

## Base (`src/base/base.h`)

Read it first. Memory (`xmalloc` and friends: out of memory is fatal),
`VEC(T)` growable arrays, `strvec`, the `sbuf` string builder, `qerr`,
time in `int64_t` nanoseconds (`mono_ns` for intervals, `wall_ns` for what
people read), `thread_start`, `cond_wait_ns`, `waitgroup`, `stoptok`
(context cancellation), `chan` (a Go channel of pointers), `u64map`,
`hash_bytes`, paths with Go's `filepath` semantics, `write_all`,
`pread_full`. If you need something general that isn't there, write it as a
`static` helper in your module and say so in your report; don't edit base.

| Go | C |
|---|---|
| `error` | `qerr *err` out-parameter (NULL allowed), return `-1` or `NULL`; `err->code` is the errno |
| `fmt.Errorf("x: %w", err)` | `qerr_wrap(err, "x")` |
| `*os.PathError` text | `qerr_sys(err, errno, "open", path)` gives Go's wording |
| `time.Duration` | `int64_t` ns (`NS_MS`, `NS_S`) |
| `time.Time` | `int64_t` from `wall_ns()`; for elapsed time keep a `mono_ns()` too |
| goroutine | `thread_start(fn, arg)` (joinable) |
| `sync.Mutex`, `sync.Cond` | `pthread_mutex_t`, `pthread_cond_t` + `cond_wait_ns` |
| `sync/atomic` | `<stdatomic.h>` |
| `sync.WaitGroup` | `waitgroup` |
| `context.Context` | `stoptok *` |
| channel | `chan` (pointers; box values) or a mutex + cond of your own |
| `[]T` | `VEC(T)` or pointer + count |
| `map[string]T` | your own hash table keyed by `hash_str`, or `u64map` keyed by a hash with collision check |
| `string` | `char *`, NUL-terminated; byte strings that may hold NUL use pointer + length |
| `panic` on a bug | `qc_fatal` (the command's crash handler writes the backtrace) |

Ownership: a returned `char *` or struct pointer is the caller's to free
unless the header says "borrowed". Every type that owns memory has a
`<module>_free` (NULL-safe).

## Output channels (spec 5.17, Q's amendment)

- **stdout**: only `--help` and `--version`.
- **stderr**: only refusals (and a crash's backtrace).
- **/dev/tty**, when it's a terminal: everything else qclone shows.
- The error file: errors, one line each.
- Nothing private (paths, file names) in anything a log tool might record;
  the terminal may show anything.

## Platform code

macOS is the main platform; Linux must still compile (`make linux-check`,
zig cc, x86-64 and arm64). macOS frameworks: CoreFoundation and IOKit are
linked. Use `getattrlist`, `fcntl(F_LOG2PHYS_EXT)`, `fgetxattr` and the
like directly, as the Go version's cgo did.

## Build and test

```
make build/test/tests/<pkg>      # your tests, built with ASan and UBSan
build/test/tests/<pkg> -v        # run them (-run <substring> for one)
make build/race/tests/<pkg>      # the same under TSan, for threaded code
```

(From the repo root; use the absolute path `$PWD/build/...` as the make
target.) Compiled with `-std=gnu17 -Wall -Wextra -Wshadow -Werror`.

Tests use `tests/t.h`: `TEST(name)`, `CHECK`, `REQUIRE`, `CHECK_STR`,
`CHECK_INT`, `SKIP`, `t_tmpdir()` (a fresh folder per test, removed after),
`t_write_file`, `t_read_file`, `t_run` (run a command, capture its output).
Each test runs in its own child process. Port every Go test of your package
with the same intent and coverage, named after the Go test in snake_case;
where a Go test leans on something only Go has (go/ast source checks, the
race detector), write the closest C check and say what changed.

Timing-sensitive tests (simulated drives) must not be flaky: if one is,
widen its bound and say so.
