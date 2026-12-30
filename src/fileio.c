#include "fileio.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef __linux__
#include <sys/file.h> // flock: only where there is no open-file-description lock (macOS)
#ifndef LOCK_EX
/* strict POSIX feature macros (the GCC analyzer step passes them) hide these on macOS */
#define LOCK_EX 2
#define LOCK_NB 4
int flock(int fd, int operation);
#endif
#endif
#include <sys/stat.h>
#include <sys/types.h> // IWYU pragma: keep (ssize_t; IWYU 0.23 wants it, 0.21 calls it unused)
#include <time.h>
#include <unistd.h>

#if defined(__linux__) && !defined(F_OFD_SETLK)
#define F_OFD_SETLK 37 /* the Linux value (kernel 3.15+); glibc hides it without _GNU_SOURCE */
#endif

static const unsigned NIBBLE_BITS = 4U;
static const unsigned NIBBLE_MASK = 0xFU;

enum {
    RANDOM_BYTES = 8,
    HEX_LEN = 2 * RANDOM_BYTES,
    DECIMAL_BASE = 10,
    EXPORT_FILE_MODE = 0600,
    EXPORT_DIR_MODE = 0700,
    READ_FIRST_CAP = 8192
};

#ifdef REMEMBER_TEST_CLI
/* Test CLI only: REMEMBER_TEST_EXPORT_FAIL=<site>[#N][:<errno>] fails the Nth
   call at that site (N defaults to 1) with errno (default EIO). Sites:
   random, alloc, join, fdopen, write (after the document is written), close,
   rename (rename#2 is the second D17 rename), read (a buffer of
   fileio_read_regular). */
static bool fault(const char *site)
{
    static unsigned hit;
    // NOLINTNEXTLINE(concurrency-mt-unsafe) single-threaded CLI
    const char *v = getenv("REMEMBER_TEST_EXPORT_FAIL");
    size_t n = strlen(site);
    unsigned want = 1U;
    const char *rest = NULL;
    char *end = NULL;

    if (v == NULL || strncmp(v, site, n) != 0) {
        return false;
    }
    rest = v + n;
    if (rest[0] == '#') {
        want = (unsigned)strtoul(rest + 1, &end, DECIMAL_BASE);
        rest = end;
    }
    if (rest[0] != '\0' && rest[0] != ':') {
        return false;
    }
    hit++;
    if (hit != want) {
        return false;
    }
    errno = (rest[0] == ':') ? (int)strtol(rest + 1, NULL, DECIMAL_BASE) : EIO;
    return true;
}
#define FAULT(site) fault(site)

/* Test CLI only: REMEMBER_TEST_EXPORT_CRASH=1 stops the process between the
   two D17 renames, as a crash would. exit, not _exit, so a coverage build
   still writes its profile; no atexit handler touches the files. */
static void test_crash_between_renames(void)
{
    // NOLINTNEXTLINE(concurrency-mt-unsafe) single-threaded CLI
    if (getenv("REMEMBER_TEST_EXPORT_CRASH") != NULL) {
        exit(1); // NOLINT(concurrency-mt-unsafe) single-threaded CLI
    }
}
#else
/* Release builds have no fault sites. */
#define FAULT(site) false

static void test_crash_between_renames(void) {}
#endif

bool fileio_fault_hit(const char *site)
{
    (void)site; /* unused in a release build */
    return FAULT(site);
}

static int random_hex(char out[HEX_LEN + 1], int *sys_errno)
{
    static const char hex[] = "0123456789abcdef";
    unsigned char b[RANDOM_BYTES];
    size_t i = 0;
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    ssize_t got = (fd < 0 || FAULT("random")) ? -1 : read(fd, b, sizeof b);
    int read_errno = errno;

    if (fd >= 0) {
        (void)close(fd);
    }
    if (got != (ssize_t)sizeof b) {
        *sys_errno = (got < 0) ? read_errno : EIO;
        return -1;
    }
    for (i = 0; i < sizeof b; i++) {
        out[2U * i] = hex[b[i] >> NIBBLE_BITS];
        out[(2U * i) + 1U] = hex[b[i] & NIBBLE_MASK];
    }
    out[HEX_LEN] = '\0';
    return 0;
}

char *fileio_sibling_name(const char *path, const char *tag, int *sys_errno)
{
    char rnd[HEX_LEN + 1];
    size_t n = 0;
    char *out = NULL;

    if (random_hex(rnd, sys_errno) != 0) {
        return NULL;
    }
    n = strlen(path) + strlen(tag) + sizeof rnd + 2U;
    if (!FAULT("alloc")) {
        out = (char *)malloc(n);
    }
    if (out == NULL) {
        *sys_errno = ENOMEM;
        return NULL;
    }
    (void)snprintf(out, n, "%s.%s-%s", path, tag, rnd);
    return out;
}

bool fileio_exists(const char *path)
{
    struct stat st;

    return lstat(path, &st) == 0;
}

bool fileio_same_file(const char *a, const char *b)
{
    struct stat first;
    struct stat second;

    if (stat(a, &first) != 0 || stat(b, &second) != 0 || first.st_dev != second.st_dev) {
        return false;
    }
    return first.st_ino == second.st_ino;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the file, then the bytes it starts with
bool fileio_starts_with(const char *path, const char *prefix)
{
    /* macOS fopen has no 'e' (O_CLOEXEC) mode; CLI is short-lived. */
    // NOLINTNEXTLINE(android-cloexec-fopen)
    FILE *f = fopen(path, "rb");
    const char *p = prefix;

    if (f == NULL) {
        return false;
    }
    while (*p != '\0') {
        int ch = fgetc(f);

        if (ch == EOF || ch != (unsigned char)*p) {
            break;
        }
        p++;
    }
    (void)fclose(f);
    return *p == '\0';
}

bool fileio_is_dir(const char *path)
{
    struct stat st;

    if (stat(path, &st) != 0) {
        return false;
    }
    return S_ISDIR(st.st_mode) != 0;
}

int fileio_write_new(const char *path, FileWriteFn fn, const void *ctx, int *sys_errno)
{
    FILE *f = NULL;
    /* O_CREAT | O_EXCL refuses any existing path, a symlink included. */
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, EXPORT_FILE_MODE);

    if (fd < 0) {
        *sys_errno = errno;
        return -1;
    }
    if (!FAULT("fdopen")) {
        f = fdopen(fd, "wb");
    }
    if (f == NULL) {
        *sys_errno = errno;
        (void)close(fd);
        (void)unlink(path);
        return -1;
    }
    errno = 0;
    if (fn(f, ctx) != 0 || fflush(f) != 0 || fsync(fd) != 0 || FAULT("write")) {
        *sys_errno = (errno != 0) ? errno : EIO;
        (void)fclose(f);
        (void)unlink(path);
        return -1;
    }
    if (fclose(f) != 0 || FAULT("close")) {
        *sys_errno = errno;
        (void)unlink(path);
        return -1;
    }
    return 0;
}

int fileio_rename(const char *from, const char *to, int *sys_errno)
{
    if (FAULT("rename") || rename(from, to) != 0) {
        *sys_errno = errno;
        return -1;
    }
    return 0;
}

char *fileio_join(const char *dir, const char *name, int *sys_errno)
{
    size_t n = strlen(dir) + strlen(name) + 2U;
    char *out = NULL;

    if (!FAULT("join")) {
        out = (char *)malloc(n);
    }

    if (out == NULL) {
        *sys_errno = ENOMEM;
        return NULL;
    }
    (void)snprintf(out, n, "%s/%s", dir, name);
    return out;
}

int fileio_mkdir(const char *path, int *sys_errno)
{
    if (mkdir(path, EXPORT_DIR_MODE) != 0) {
        *sys_errno = errno;
        return -1;
    }
    return 0;
}

#ifdef REMEMBER_TEST_CLI
static int race_text(FILE *out, const void *ctx)
{
    (void)ctx;
    return fputs("keep\n", out) < 0 ? -1 : 0;
}

/* Test CLI only: REMEMBER_TEST_EXPORT_RACE=1 puts a folder holding race.txt
   at path just before the Markdown folder goes there, as another process
   could after the existence check. */
static void test_race_before_swap(const char *path)
{
    int unused = 0;
    char *file = NULL;

    // NOLINTNEXTLINE(concurrency-mt-unsafe) single-threaded CLI
    if (getenv("REMEMBER_TEST_EXPORT_RACE") == NULL) {
        return;
    }
    (void)mkdir(path, EXPORT_DIR_MODE);
    file = fileio_join(path, "race.txt", &unused);
    if (file != NULL) {
        (void)fileio_write_new(file, race_text, NULL, &unused);
    }
    free(file);
}
#else
static void test_race_before_swap(const char *path)
{
    (void)path;
}
#endif

int fileio_replace_dir(const char *tmp, const char *path, bool force, int *sys_errno)
{
    char *old = NULL;

    test_race_before_swap(path);
    /* Without force nothing at path moves: a folder that appeared since the
       existence check makes the rename fail. */
    if (!force || !fileio_exists(path)) {
        return fileio_rename(tmp, path, sys_errno);
    }
    old = fileio_sibling_name(path, "old", sys_errno);
    if (old == NULL || fileio_rename(path, old, sys_errno) != 0) {
        free(old);
        return -1;
    }
    test_crash_between_renames();
    if (fileio_rename(tmp, path, sys_errno) != 0) {
        (void)rename(old, path);
        free(old);
        return -1;
    }
    fileio_remove_tree(old);
    free(old);
    return 0;
}

/* ---- remove tree ----------------------------------------------------------------------------- */

enum { WALK_FRAMES_FIRST = 16 }; /* frames in the first allocation of the stack */

/* One folder of the walk. The root has no name and no parent. */
typedef struct {
    char *name; /* this folder in its parent */
    unsigned long long parent_dev;
    unsigned long long parent_ino;
    char **skip; /* folders in this one that stay: listed again, never entered again */
    size_t nskip;
} WalkFrame;

typedef struct {
    WalkFrame *frames; /* heap, so the depth of a tree is not a depth of the C stack */
    size_t n;
    size_t cap;
} WalkStack;

#ifdef REMEMBER_TEST_HOOKS
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) the test seam
static FileioWalkHook g_walk_hook = NULL;

void fileio_test_walk_hook(FileioWalkHook hook)
{
    g_walk_hook = hook;
}
#endif

static int walk_open_dir(int at, const char *name)
{
    return openat(at, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
}

/* Closes fd when it is one (an open that failed is -1). */
static void walk_close(int fd)
{
    if (fd >= 0) {
        (void)close(fd);
    }
}

static bool walk_push(WalkStack *stack, WalkFrame frame)
{
    if (stack->n == stack->cap) {
        size_t cap = stack->cap == 0U ? WALK_FRAMES_FIRST : stack->cap * 2U;
        WalkFrame *grown = (WalkFrame *)realloc((void *)stack->frames, cap * sizeof(*grown));

        if (grown == NULL) {
            return false;
        }
        stack->frames = grown;
        stack->cap = cap;
    }
    stack->frames[stack->n++] = frame;
    return true;
}

static int walk_name_cmp(const void *key, const void *item)
{
    return strcmp((const char *)key, *(const char *const *)item);
}

/* The index in frame->skip where name is, or where it would go to keep the list sorted. */
static size_t walk_skip_at(const WalkFrame *frame, const char *name)
{
    size_t lo = 0U;
    size_t hi = frame->nskip;

    while (lo < hi) {
        size_t mid = lo + ((hi - lo) / 2U);

        if (strcmp(frame->skip[mid], name) < 0) {
            lo = mid + 1U;
        } else {
            hi = mid;
        }
    }
    return lo;
}

/* Remembers that the folder name of frame stays; takes name. The list is kept sorted, so a name
   is found in O(log n). */
static bool walk_skip(WalkFrame *frame, char *name)
{
    char **grown = (char **)realloc((void *)frame->skip, (frame->nskip + 1U) * sizeof(*grown));
    size_t at = 0U;

    if (grown == NULL) {
        free(name);
        return false;
    }
    frame->skip = grown;
    /* the position is never above nskip; the modulo says so to the analyzer */
    at = walk_skip_at(frame, name) % (frame->nskip + 1U);
    memmove((void *)(frame->skip + at + 1U), (const void *)(frame->skip + at),
            (frame->nskip - at) * sizeof(*frame->skip));
    frame->skip[at] = name;
    frame->nskip++;
    return true;
}

static bool walk_skipped(const WalkFrame *frame, const char *name)
{
    if (frame->nskip == 0U) {
        return false;
    }
    if (bsearch(name, (const void *)frame->skip, frame->nskip, sizeof(*frame->skip),
                walk_name_cmp) != NULL) {
        return true;
    }
    return false;
}

static void walk_frame_free(WalkFrame *frame)
{
    while (frame->nskip > 0U) {
        free(frame->skip[--frame->nskip]);
    }
    free((void *)frame->skip);
    free(frame->name);
}

/* One pass over the folder cur: files and links are unlinked. Returns the name (heap) of the first
   folder found that is not in frame->skip, with its stat, or NULL when there is none. *removed
   counts what was unlinked. */
static char *walk_pass(int cur, const WalkFrame *frame, struct stat *found, size_t *removed)
{
    int again = walk_open_dir(cur, ".");
    DIR *dir = again >= 0 ? fdopendir(again) : NULL;
    const struct dirent *entry = NULL;
    char *name = NULL;

    if (dir == NULL) {
        walk_close(again);
        return NULL;
    }
    // NOLINTNEXTLINE(concurrency-mt-unsafe) -- single-threaded CLI
    while (name == NULL && (entry = readdir(dir)) != NULL) {
        struct stat st;

        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0 ||
            walk_skipped(frame, entry->d_name) ||
            fstatat(cur, entry->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            name = strdup(entry->d_name);
            *found = st;
        } else if (unlinkat(cur, entry->d_name, 0) == 0) {
            (*removed)++;
        }
    }
    (void)closedir(dir);
    return name;
}

/* Enters the folder name of cur: the descriptor of the child, or -1. The child must be the folder
   that was listed (device and inode), and is opened with O_NOFOLLOW, so a folder swapped for a
   link after the listing is not entered, and it must be searchable (see below). */
static int walk_enter(int cur, const char *name, const struct stat *listed)
{
    int child = -1;
    struct stat now;

#ifdef REMEMBER_TEST_HOOKS
    if (g_walk_hook != NULL) {
        g_walk_hook(cur, name);
    }
#endif
    child = walk_open_dir(cur, name);
    if (child >= 0 && fstat(child, &now) == 0 && now.st_dev == listed->st_dev &&
        now.st_ino == listed->st_ino) {
        /* A folder that can be read but not searched (mode 0400, 0600) opens, yet it can be neither
           listed again nor left through "..": probe it now, so it stays like any other folder
           that cannot be entered. */
        int probe = walk_open_dir(child, ".");

        if (probe >= 0) {
            walk_close(probe);
            return child;
        }
    }
    walk_close(child);
    return -1;
}

/* The folder above cur, checked to be the one cur was entered from. */
static int walk_leave(int cur, const WalkFrame *level)
{
    int above = walk_open_dir(cur, "..");
    struct stat now;

    if (above >= 0 && fstat(above, &now) == 0 &&
        (unsigned long long)now.st_dev == level->parent_dev &&
        (unsigned long long)now.st_ino == level->parent_ino) {
        return above;
    }
    walk_close(above);
    return -1;
}

/* Not enterable: a link put there since the listing goes, an empty folder that cannot be opened
   goes, anything else stays and is not listed again. Takes name. False when the list is full. */
static bool walk_drop(int cur, WalkFrame *frame, char *name)
{
    if (unlinkat(cur, name, 0) != 0 && unlinkat(cur, name, AT_REMOVEDIR) != 0) {
        return walk_skip(frame, name);
    }
    free(name);
    return true;
}

/* Empties the folder root (a descriptor, consumed) and everything under it. An entry that will not
   go is left, and the walk goes on with the rest. */
static void walk_tree(int root)
{
    WalkStack stack = {NULL, 0U, 0U};
    int cur = root;
    bool more = walk_push(&stack, (WalkFrame){NULL, 0U, 0U, NULL, 0U});

    while (more) {
        size_t removed = 0U;
        struct stat found;
        char *name = walk_pass(cur, &stack.frames[stack.n - 1U], &found, &removed);

        if (name != NULL) {
            struct stat here;
            int child = walk_enter(cur, name, &found);
            bool pushed = false;

            if (child >= 0 && fstat(cur, &here) == 0) {
                pushed = walk_push(&stack, (WalkFrame){name, (unsigned long long)here.st_dev,
                                                       (unsigned long long)here.st_ino, NULL, 0U});
            }

            if (pushed) {
                (void)close(cur);
                cur = child;
                continue; /* the stack owns name now */
            }
            walk_close(child);
            more = walk_drop(cur, &stack.frames[stack.n - 1U], name);
        } else if (removed > 0U) {
            continue; /* the pass changed the folder: list it again */
        } else if (stack.n == 1U) {
            more = false;
        } else {
            WalkFrame *top = &stack.frames[stack.n - 1U];
            int above = walk_leave(cur, top);

            more = above >= 0; /* not the folder it came from: nothing above is touched */
            if (more) {
                (void)close(cur);
                cur = above;
                if (unlinkat(cur, top->name, AT_REMOVEDIR) != 0) {
                    char *left = top->name;

                    top->name = NULL;
                    more = walk_skip(&stack.frames[stack.n - 2U], left);
                }
                walk_frame_free(top);
                stack.n--;
            }
        }
    }
    (void)close(cur);
    while (stack.n > 0U) {
        walk_frame_free(&stack.frames[--stack.n]);
    }
    free((void *)stack.frames);
}

void fileio_remove_tree(const char *path)
{
    /* Guaranteed: a symlink is never followed, the root included (it is unlinked), and every folder
       below is entered by descriptor with O_NOFOLLOW and checked to be the folder that was listed
       (device and inode), so a folder swapped for a link during the walk is not entered; climbing
       out of a folder checks the folder above is the one it was entered from, or the walk stops.
       An entry that cannot be removed is left (and its parents with it) and the walk goes on with
       the rest. Not guaranteed: the path of the root is resolved once, by open, and the root itself
       is removed by rmdir(path) at the end, so a swap of the root's own path in between is not
       detected (rmdir does not follow a link). A file that will not go is left behind as a stray
       sibling, the same state a crash leaves (D17). */
    int root = walk_open_dir(AT_FDCWD, path);

    if (root < 0) {
        (void)unlink(path); /* a link, or a file; nothing when there is nothing */
        return;
    }
    walk_tree(root);
    (void)rmdir(path);
}

/* realloc, or NULL at the test fault site "read" (its errno is the seam's). Out of
   fileio_read_regular to keep it under the complexity limit. */
static char *grow_read_buffer(char *buf, size_t next)
{
    return FAULT("read") ? NULL : (char *)realloc(buf, next);
}

/* Double the buffer (first call: READ_FIRST_CAP). -1 with errno on overflow or no memory. */
static int grow_buffer(char **buf, size_t *cap)
{
    /* Past SIZE_MAX / 2 the doubling would wrap, so ask for SIZE_MAX: realloc fails with ENOMEM. */
    size_t doubled = (*cap > SIZE_MAX / 2U) ? SIZE_MAX : (*cap * 2U);
    size_t next = (*cap == 0U) ? (size_t)READ_FIRST_CAP : doubled;
    char *grown = grow_read_buffer(*buf, next);

    if (grown == NULL) {
        return -1; /* realloc sets ENOMEM */
    }
    *buf = grown;
    *cap = next;
    return 0;
}

/* True for a FIFO that this process holds non-blocking, so its reads need the poll wait. A pipe
   reached as /dev/fd/N (a macOS dup) is blocking: its reads wait by themselves and 0 is the end. */
static bool fd_needs_poll(int fd)
{
    struct stat st;
    int flags = fcntl(fd, F_GETFL);

    if (fstat(fd, &st) != 0 || !S_ISFIFO(st.st_mode) || flags < 0) {
        return false;
    }
    return ((unsigned)flags & (unsigned)O_NONBLOCK) != 0U;
}

/* 0 when the file at fd may be read: a regular file (or, when allow_pipe, a FIFO) and, when
   owner_only, owned by the effective user and not writable by group or others. Else the errno to
   fail with. */
static int refused_errno(int fd, bool owner_only, bool allow_pipe)
{
    struct stat st;
    unsigned others_write = (unsigned)S_IWGRP | (unsigned)S_IWOTH;

    if (fstat(fd, &st) != 0 || !(S_ISREG(st.st_mode) || (allow_pipe && S_ISFIFO(st.st_mode)))) {
        return EINVAL;
    }
    if (owner_only && (st.st_uid != geteuid() || ((unsigned)st.st_mode & others_write) != 0U)) {
        return EPERM;
    }
    return 0;
}

/* A FIFO was opened O_NONBLOCK, so a read of 0 bytes is the end only when a writer has been and
   gone. Wait until there is data or the writer has gone. 1: read again. 0: end of input. -1: error.
   Linux reports POLLHUP once a writer has come and gone, and not before one came, so a named FIFO
   with no writer yet waits. macOS never reports POLLHUP on a FIFO: a read of 0 after data is the
   end, but a writer that connects and sends nothing is not seen, and the wait does not end. */
enum { FIFO_POLL_MS = 100 };

static int fifo_wait(int fd)
{
    struct pollfd watch = {.fd = fd, .events = POLLIN, .revents = 0};
    int ready = 0;

    /* A bounded wait, not forever: on macOS a wake-up can be missed, and the caller reads again. */
    ready = poll(&watch, 1, FIFO_POLL_MS);
    if (ready <= 0) {
        return (ready < 0 && errno != EINTR) ? -1 : 1; /* a timeout or a signal: read again */
    }
    if (((unsigned)watch.revents & (unsigned)POLLIN) == 0U &&
        ((unsigned)watch.revents & (unsigned)POLLHUP) != 0U) {
        return 0;
    }
    return 1;
}

enum { READ_AGAIN = -2 };

/* The result of one read() of a FIFO opened O_NONBLOCK, settled. No data yet (EAGAIN), or 0
   bytes before any data, means wait; READ_AGAIN says read again. 0 is the end. Anything else is
   as read. A folder-entry FIFO nobody writes to reads as empty (empty_unwritten). */
static ssize_t settle_fifo_read(int fd, bool fifo, bool first, bool empty_unwritten, ssize_t got)
{
    bool none_yet = false;
    int waited = 0;

    if (got < 0 && errno == EAGAIN) {
        none_yet = true;
    }
    if (empty_unwritten && fifo && first && got == 0) {
        return 0;
    }
    if (!fifo || !(none_yet || (got == 0 && first))) {
        return got;
    }
    waited = fifo_wait(fd);
    if (waited < 0) {
        return -1;
    }
    return (waited > 0) ? READ_AGAIN : 0;
}

/* Open path for a whole-file read. Folder entries never follow a symlink. */
static int open_read_fd(const char *path, bool nofollow)
{
    if (nofollow) {
        return open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    }
    return open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
}

/* True when path names a socket: open() on one fails with a system-specific errno, and the
   caller reports it as a source that cannot be read, like a device. */
static bool is_socket(const char *path)
{
    struct stat st;

    if (stat(path, &st) != 0) {
        return false;
    }
    return S_ISSOCK(st.st_mode) != 0;
}

bool fileio_is_not_regular(const char *path)
{
    struct stat st;
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    bool refused = false;

    if (fd < 0) {
        return is_socket(path);
    }
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        refused = true;
    }
    (void)close(fd);
    return refused;
}

typedef struct {
    bool owner_only;
    bool allow_pipe;
    bool nofollow;             /* folder entry: never follow a symlink */
    bool empty_unwritten_fifo; /* folder entry: a FIFO with no writer reads as empty */
} ReadRule;

static int read_regular(const char *path, size_t max_bytes, ReadRule rule, char **out_bytes,
                        size_t *out_len, int *sys_errno)
{
    char *buf = NULL;
    size_t cap = 0;
    size_t n = 0;
    int fd = open_read_fd(path, rule.nofollow);
    bool fifo = false;

    *out_bytes = NULL;
    *out_len = 0;
    if (fd < 0) {
        int open_errno = errno;

        errno = open_errno;
        if (is_socket(path)) {
            errno = EINVAL;
        }
        goto fail;
    }
    errno = refused_errno(fd, rule.owner_only, rule.allow_pipe);
    if (errno != 0) {
        goto fail;
    }
    fifo = fd_needs_poll(fd);
    for (;;) {
        ssize_t got = 0;

        if (n + 1U >= cap && grow_buffer(&buf, &cap) != 0) {
            goto fail; /* errno is set */
        }
        got = read(fd, buf + n, (cap - n - 1U > (size_t)INT_MAX) ? (size_t)INT_MAX : cap - n - 1U);
        got = settle_fifo_read(fd, fifo, n == 0U, rule.empty_unwritten_fifo, got);
        if (got == READ_AGAIN) {
            continue;
        }
        if (got < 0) {
            goto fail;
        }
        if (got == 0) {
            break;
        }
        n += (size_t)got;
        if (n > max_bytes) {
            errno = EFBIG;
            goto fail;
        }
    }
    (void)close(fd);
    buf[n] = '\0';
    *out_bytes = buf;
    *out_len = n;
    return 0;

fail:
    /* errno holds the failure; the analyzer cannot see that every goto set it. */
    // NOLINTNEXTLINE(clang-analyzer-unix.Errno)
    *sys_errno = (errno != 0) ? errno : EIO;
    if (fd >= 0) {
        (void)close(fd);
    }
    free(buf);
    return -1;
}

int fileio_read_regular(const char *path, size_t max_bytes, char **out_bytes, size_t *out_len,
                        int *sys_errno)
{
    return read_regular(path, max_bytes, (ReadRule){false, false, false, false}, out_bytes, out_len,
                        sys_errno);
}

int fileio_read_private(const char *path, size_t max_bytes, char **out_bytes, size_t *out_len,
                        int *sys_errno)
{
    return read_regular(path, max_bytes, (ReadRule){true, false, false, false}, out_bytes, out_len,
                        sys_errno);
}

int fileio_read_source(const char *path, size_t max_bytes, char **out_bytes, size_t *out_len,
                       int *sys_errno)
{
    return read_regular(path, max_bytes, (ReadRule){false, true, false, false}, out_bytes, out_len,
                        sys_errno);
}

int fileio_read_entry(const char *path, char **out_bytes, size_t *out_len, int *sys_errno)
{
    return read_regular(path, SIZE_MAX, (ReadRule){false, true, true, true}, out_bytes, out_len,
                        sys_errno);
}

int fileio_mkdir_parents(char *file_path, int *sys_errno)
{
    size_t i = 0;

    for (i = 1; file_path[i] != '\0'; i++) {
        int failed = 0;

        if (file_path[i] != '/') {
            continue;
        }
        file_path[i] = '\0';
        /* A component that exists and is not a folder fails at the next step, or at the open. */
        failed = mkdir(file_path, EXPORT_DIR_MODE) != 0 && errno != EEXIST;
        file_path[i] = '/';
        if (failed) {
            *sys_errno = errno;
            return -1;
        }
    }
    return 0;
}

enum { LOCK_MODE = 0600, LOCK_POLL_MS = 10, NS_PER_MS = 1000000 };

/* One try at the lock. Linux: an open-file-description lock (F_OFD_SETLK). It belongs to this
   open() alone, so another thread or open of this process is excluded and closing some other
   descriptor does not drop it; it still conflicts with an older remember's classic F_SETLK, and
   works on NFS. A kernel without it (EINVAL) is a failure like any other: busy, no fallback.
   macOS has no such lock: flock is per open file description there and is the same lock as
   fcntl's, so it excludes older processes too. */
static bool try_lock(int fd)
{
#ifdef __linux__
    struct flock whole = {.l_type = F_WRLCK, .l_whence = SEEK_SET};

    return fcntl(fd, F_OFD_SETLK, &whole) == 0;
#else
    return flock(fd, LOCK_EX | LOCK_NB) == 0;
#endif
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the descriptor, then the wait in ms
static int wait_for_lock(int fd, int timeout_ms)
{
    const struct timespec pause = {.tv_nsec = (long)LOCK_POLL_MS * NS_PER_MS};
    int waited = 0;

    while (!try_lock(fd)) {
        if (waited >= timeout_ms) {
            return FILEIO_LOCK_BUSY;
        }
        (void)nanosleep(&pause, NULL);
        waited += LOCK_POLL_MS;
    }
    return 0;
}

int fileio_lock_open(const char *lock_path, int timeout_ms)
{
    struct stat st;
    int fd = open(lock_path, O_RDWR | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, LOCK_MODE);
    int rc = FILEIO_LOCK_IO;

    if (fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
        /* Any lock failure is retried: a lock that never comes is busy, and the command
           fails visibly. */
        rc = wait_for_lock(fd, timeout_ms);
        if (rc == 0) {
            return fd;
        }
    }
    if (fd >= 0) {
        (void)close(fd);
    }
    return rc;
}
