/*
 * Android scoped-storage shim (spike).
 *
 * Without MANAGE_EXTERNAL_STORAGE, Android 11+ denies path access to user files,
 * including reopening "/proc/self/fd/N". It does allow I/O on file descriptors
 * handed out by the Storage Access Framework. This shim lets path-based code
 * (crengine, MuPDF, lfs, ...) work unchanged:
 *
 *   ko_saf_register(fd, "book.epub")  ->  "/saf/<fd>/book.epub"
 *
 * The monolibtic library is linked with -Wl,--wrap=open,... so every open/fopen/stat
 * of a "/saf/" path inside it is served from a dup() of the registered fd.
 * Everything else goes to the real libc functions.
 *
 * Read-only. Note that dup()ed descriptors share one file offset, so the shim
 * rewinds on every open. That is fine for one reader at a time.
 */

#ifdef __ANDROID__

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <android/log.h>

#define SAF_PREFIX "/saf/"
#define SAF_PREFIX_LEN 5
#define SAF_SLOTS 64
#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "KOSafShim", __VA_ARGS__)

static struct {
    int used;
    int fd;
    char path[512];
} slots[SAF_SLOTS];
static pthread_mutex_t slots_lock = PTHREAD_MUTEX_INITIALIZER;

/* -2: not a virtual path; -1: virtual but unknown; >= 0: registered fd */
static int saf_lookup(const char *path) {
    if (path == NULL || strncmp(path, SAF_PREFIX, SAF_PREFIX_LEN) != 0)
        return -2;
    int fd = -1;
    pthread_mutex_lock(&slots_lock);
    for (int i = 0; i < SAF_SLOTS; i++) {
        if (slots[i].used && strcmp(slots[i].path, path) == 0) {
            fd = slots[i].fd;
            break;
        }
    }
    pthread_mutex_unlock(&slots_lock);
    return fd;
}

__attribute__((visibility("default")))
const char *ko_saf_register(int fd, const char *name) {
    if (fd < 0 || name == NULL)
        return NULL;
    char clean[256];
    size_t n = 0;
    for (; name[n] && n < sizeof(clean) - 1; n++)
        clean[n] = (name[n] == '/') ? '_' : name[n];
    clean[n] = '\0';
    const char *ret = NULL;
    pthread_mutex_lock(&slots_lock);
    for (int i = 0; i < SAF_SLOTS; i++) {
        if (!slots[i].used || slots[i].fd == fd) {
            slots[i].used = 1;
            slots[i].fd = fd;
            snprintf(slots[i].path, sizeof(slots[i].path), SAF_PREFIX "%d/%s", fd, clean);
            ret = slots[i].path;
            break;
        }
    }
    pthread_mutex_unlock(&slots_lock);
    LOG("register fd %d -> %s", fd, ret ? ret : "(no free slot)");
    return ret;
}

static int saf_dup(int fd) {
    int nfd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (nfd >= 0)
        lseek(nfd, 0, SEEK_SET);
    return nfd;
}

static int saf_dir_lookup(const char *path, char *name, size_t len);
static int saf_is_dir(const char *path) {
    char name[256];
    return saf_dir_lookup(path, name, sizeof(name)) >= 0;
}

static int saf_open(const char *path, int fd, int flags) {
    if (fd == -1) { errno = ENOENT; return -1; }
    if ((flags & O_ACCMODE) != O_RDONLY || (flags & (O_CREAT | O_TRUNC))) {
        errno = EACCES;
        return -1;
    }
    int nfd = saf_dup(fd);
    LOG("open %s -> %d", path, nfd);
    return nfd;
}

int __real_open(const char *path, int flags, ...);
int __wrap_open(const char *path, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t) va_arg(ap, int);
        va_end(ap);
    }
    int fd = saf_lookup(path);
    if (fd == -2)
        return __real_open(path, flags, mode);
    return saf_open(path, fd, flags);
}

int __real_open64(const char *path, int flags, ...);
int __wrap_open64(const char *path, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t) va_arg(ap, int);
        va_end(ap);
    }
    int fd = saf_lookup(path);
    if (fd == -2)
        return __real_open64(path, flags, mode);
    return saf_open(path, fd, flags);
}

FILE *__real_fopen(const char *path, const char *mode);
FILE *__wrap_fopen(const char *path, const char *mode) {
    int fd = saf_lookup(path);
    if (fd == -2)
        return __real_fopen(path, mode);
    if (fd == -1) { errno = ENOENT; return NULL; }
    if (strpbrk(mode, "wa+") != NULL) { errno = EACCES; return NULL; }
    int nfd = saf_dup(fd);
    if (nfd < 0)
        return NULL;
    FILE *f = fdopen(nfd, "rb");
    if (f == NULL)
        close(nfd);
    LOG("fopen %s -> %p", path, (void *) f);
    return f;
}

#define SAF_STAT_WRAPPER(NAME, STRUCT, FSTAT)                         \
    int __real_##NAME(const char *path, struct STRUCT *st);           \
    int __wrap_##NAME(const char *path, struct STRUCT *st) {          \
        int fd = saf_lookup(path);                                    \
        if (fd == -2)                                                 \
            return __real_##NAME(path, st);                           \
        if (fd == -1) {                                               \
            if (saf_is_dir(path)) {                                   \
                memset(st, 0, sizeof(*st));                           \
                st->st_mode = S_IFDIR | 0555;                         \
                return 0;                                             \
            }                                                         \
            errno = ENOENT;                                           \
            return -1;                                                \
        }                                                             \
        return FSTAT(fd, st);                                         \
    }

SAF_STAT_WRAPPER(stat, stat, fstat)
SAF_STAT_WRAPPER(lstat, stat, fstat)
SAF_STAT_WRAPPER(stat64, stat64, fstat64)
SAF_STAT_WRAPPER(lstat64, stat64, fstat64)

int __real_access(const char *path, int mode);
int __wrap_access(const char *path, int mode) {
    int fd = saf_lookup(path);
    if (fd == -2)
        return __real_access(path, mode);
    if (fd == -1) { errno = ENOENT; return -1; }
    if (mode & W_OK) { errno = EACCES; return -1; }
    return 0;
}

/*
 * Directory view: crengine opens a document as LVOpenDirectory(dirname) + OpenStream(basename),
 * so "/saf/<fd>" (with or without a trailing slash) lists exactly one entry, the registered name.
 */
#include <dirent.h>
#include <stdlib.h>

typedef struct {
    unsigned int magic;
    int done;
    struct dirent ent;
} saf_dir;
#define SAF_DIR_MAGIC 0x5afd1e00u

/* fd for "/saf/<fd>" or "/saf/<fd>/" if registered, else -1; fills name (basename). */
static int saf_dir_lookup(const char *path, char *name, size_t len) {
    if (path == NULL || strncmp(path, SAF_PREFIX, SAF_PREFIX_LEN) != 0)
        return -1;
    char *end;
    long n = strtol(path + SAF_PREFIX_LEN, &end, 10);
    if (end == path + SAF_PREFIX_LEN || !(end[0] == '\0' || (end[0] == '/' && end[1] == '\0')))
        return -1;
    int found = -1;
    pthread_mutex_lock(&slots_lock);
    for (int i = 0; i < SAF_SLOTS; i++) {
        if (slots[i].used && slots[i].fd == (int) n) {
            const char *slash = strrchr(slots[i].path, '/');
            snprintf(name, len, "%s", slash ? slash + 1 : slots[i].path);
            found = slots[i].fd;
            break;
        }
    }
    pthread_mutex_unlock(&slots_lock);
    return found;
}

DIR *__real_opendir(const char *path);
DIR *__wrap_opendir(const char *path) {
    char name[256];
    if (path == NULL || strncmp(path, SAF_PREFIX, SAF_PREFIX_LEN) != 0)
        return __real_opendir(path);
    if (saf_dir_lookup(path, name, sizeof(name)) < 0) { errno = ENOENT; return NULL; }
    saf_dir *d = calloc(1, sizeof(*d));
    if (d == NULL) return NULL;
    d->magic = SAF_DIR_MAGIC;
    d->ent.d_type = DT_REG;
    snprintf(d->ent.d_name, sizeof(d->ent.d_name), "%s", name);
    LOG("opendir %s -> [%s]", path, name);
    return (DIR *) d;
}

static int is_saf_dir(DIR *d) {
    /* Real bionic DIR objects start with an int fd, never our magic. */
    return d != NULL && ((saf_dir *) d)->magic == SAF_DIR_MAGIC;
}

struct dirent *__real_readdir(DIR *d);
struct dirent *__wrap_readdir(DIR *d) {
    if (!is_saf_dir(d))
        return __real_readdir(d);
    saf_dir *sd = (saf_dir *) d;
    if (sd->done) return NULL;
    sd->done = 1;
    return &sd->ent;
}

int __real_closedir(DIR *d);
int __wrap_closedir(DIR *d) {
    if (!is_saf_dir(d))
        return __real_closedir(d);
    ((saf_dir *) d)->magic = 0;
    free(d);
    return 0;
}

#endif /* __ANDROID__ */
