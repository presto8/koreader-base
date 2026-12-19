/*
 * Android scoped-storage shim.
 *
 * Without MANAGE_EXTERNAL_STORAGE, Android 11+ denies path access to user files (even reopening
 * "/proc/self/fd/N"), but allows I/O on descriptors handed out by the Storage Access Framework.
 * libkoreader-monolibtic is linked with -Wl,--wrap=open,... so path-based code (crengine, MuPDF,
 * lfs, ...) can use two kinds of virtual paths:
 *
 *   /saf/.fd/<fd>/<name>      a single document picked with ACTION_OPEN_DOCUMENT; served from
 *                             a dup() of the registered fd (ko_saf_register).
 *   /saf/<Folder>/<rel/path>  inside a persisted ACTION_OPEN_DOCUMENT_TREE grant ("library
 *                             folder"); stat/list/open/mkdir/unlink/rmdir/rename are delegated
 *                             to the Java activity over JNI (saf* methods). Every open gets its
 *                             own fd. Writable when the folder grant includes write access.
 *
 * Single documents are read-only. Everything else goes to the real libc functions.
 */

#ifdef __ANDROID__

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <android/log.h>

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "KOSafShim", __VA_ARGS__)

#define FD_PREFIX "/saf/.fd/"
#define FD_PREFIX_LEN 9
#define SAF_SLOTS 64

enum { P_NONE, P_FD, P_TREE };

static int classify(const char *path) {
    if (path == NULL || strncmp(path, "/saf", 4) != 0 || (path[4] != '\0' && path[4] != '/'))
        return P_NONE;
    if (strncmp(path, FD_PREFIX, FD_PREFIX_LEN) == 0)
        return P_FD;
    return P_TREE;
}

/* ------------------------------------------------------------------------------------------ */
/* Single picked documents: /saf/.fd/<fd>/<name>                                              */

static struct {
    int used;
    int fd;
    char path[512];
} slots[SAF_SLOTS];
static pthread_mutex_t slots_lock = PTHREAD_MUTEX_INITIALIZER;

/* registered fd for a /saf/.fd/ file path, else -1 */
static int fd_lookup(const char *path) {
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

/* "/saf/.fd/<fd>" or "/saf/.fd/<fd>/" -> registered fd (and its basename), else -1 */
static int fd_dir_lookup(const char *path, char *name, size_t len) {
    char *end;
    long n = strtol(path + FD_PREFIX_LEN, &end, 10);
    if (end == path + FD_PREFIX_LEN || !(end[0] == '\0' || (end[0] == '/' && end[1] == '\0')))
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
            snprintf(slots[i].path, sizeof(slots[i].path), FD_PREFIX "%d/%s", fd, clean);
            ret = slots[i].path;
            break;
        }
    }
    pthread_mutex_unlock(&slots_lock);
    LOG("register fd %d -> %s", fd, ret ? ret : "(no free slot)");
    return ret;
}

static int fd_dup(int fd) {
    int nfd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (nfd >= 0)
        lseek(nfd, 0, SEEK_SET);
    return nfd;
}

/* ------------------------------------------------------------------------------------------ */
/* Library folders: JNI bridge to MainActivity.safStat/safList/safOpen                        */

static JavaVM *g_vm;
static jobject g_activity;
static jmethodID m_stat, m_list, m_open, m_mkdir, m_delete, m_rename;
static pid_t g_pid;

static JNIEnv *jni_env(int *attached) {
    JNIEnv *env = NULL;
    *attached = 0;
    if (g_vm == NULL)
        return NULL;
    jint st = (*g_vm)->GetEnv(g_vm, (void **) &env, JNI_VERSION_1_6);
    if (st == JNI_EDETACHED) {
        if ((*g_vm)->AttachCurrentThread(g_vm, &env, NULL) != JNI_OK)
            return NULL;
        *attached = 1;
    } else if (st != JNI_OK) {
        return NULL;
    }
    return env;
}

static void jni_done(int attached) {
    if (attached)
        (*g_vm)->DetachCurrentThread(g_vm);
}

/* Library folders only work in the main process: forked children (e.g. cover extraction
 * subprocesses) must not touch the JVM. */
static int tree_ready(void) {
    if (g_vm == NULL || g_activity == NULL) { errno = ENOENT; return 0; }
    if (getpid() != g_pid) { errno = EACCES; return 0; }
    return 1;
}

__attribute__((visibility("default")))
int ko_saf_init(void *vm, void *activity) {
    g_vm = (JavaVM *) vm;
    g_pid = getpid();
    int attached;
    JNIEnv *env = jni_env(&attached);
    if (env == NULL) { g_vm = NULL; return -1; }
    g_activity = (*env)->NewGlobalRef(env, (jobject) activity);
    jclass c = (*env)->GetObjectClass(env, g_activity);
    m_stat = (*env)->GetMethodID(env, c, "safStat", "(Ljava/lang/String;)Ljava/lang/String;");
    m_list = (*env)->GetMethodID(env, c, "safList", "(Ljava/lang/String;)Ljava/lang/String;");
    m_open = (*env)->GetMethodID(env, c, "safOpen", "(Ljava/lang/String;I)I");
    m_mkdir = (*env)->GetMethodID(env, c, "safMkdir", "(Ljava/lang/String;)I");
    m_delete = (*env)->GetMethodID(env, c, "safDelete", "(Ljava/lang/String;Z)I");
    m_rename = (*env)->GetMethodID(env, c, "safRename", "(Ljava/lang/String;Ljava/lang/String;)I");
    (*env)->DeleteLocalRef(env, c);
    int ok = m_stat && m_list && m_open && m_mkdir && m_delete && m_rename
        && !(*env)->ExceptionCheck(env);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    if (!ok) { g_activity = NULL; }
    jni_done(attached);
    LOG("init: %s", ok ? "ok" : "FAILED (methods not found)");
    return ok ? 0 : -1;
}

/* Returns a malloc()ed copy of the Java string result, or NULL. */
static char *j_str(jmethodID m, const char *path) {
    int attached;
    JNIEnv *env = jni_env(&attached);
    if (env == NULL) return NULL;
    char *ret = NULL;
    jstring jp = (*env)->NewStringUTF(env, path);
    if (jp != NULL) {
        jstring r = (jstring) (*env)->CallObjectMethod(env, g_activity, m, jp);
        if ((*env)->ExceptionCheck(env)) {
            (*env)->ExceptionClear(env);
            r = NULL;
        }
        if (r != NULL) {
            const char *s = (*env)->GetStringUTFChars(env, r, NULL);
            if (s) {
                ret = strdup(s);
                (*env)->ReleaseStringUTFChars(env, r, s);
            }
            (*env)->DeleteLocalRef(env, r);
        }
        (*env)->DeleteLocalRef(env, jp);
    }
    jni_done(attached);
    return ret;
}

/* Calls an int-returning Java method; kind selects the signature:
 *   'I' (String, int)   'Z' (String, boolean)   'S' (String, String)   '-' (String)
 * Java returns >= 0 on success or a negative errno. */
static int j_int(jmethodID m, char kind, const char *path, int arg, const char *path2) {
    int attached;
    JNIEnv *env = jni_env(&attached);
    if (env == NULL) return -EIO;
    int ret = -EIO;
    jstring jp = (*env)->NewStringUTF(env, path);
    jstring jp2 = (kind == 'S') ? (*env)->NewStringUTF(env, path2) : NULL;
    if (jp != NULL && (kind != 'S' || jp2 != NULL)) {
        switch (kind) {
        case 'I': ret = (*env)->CallIntMethod(env, g_activity, m, jp, (jint) arg); break;
        case 'Z': ret = (*env)->CallIntMethod(env, g_activity, m, jp, (jboolean) (arg != 0)); break;
        case 'S': ret = (*env)->CallIntMethod(env, g_activity, m, jp, jp2); break;
        default:  ret = (*env)->CallIntMethod(env, g_activity, m, jp); break;
        }
        if ((*env)->ExceptionCheck(env)) {
            (*env)->ExceptionClear(env);
            ret = -EIO;
        }
    }
    if (jp2 != NULL) (*env)->DeleteLocalRef(env, jp2);
    if (jp != NULL) (*env)->DeleteLocalRef(env, jp);
    jni_done(attached);
    return ret;
}

/* errno-style wrapper: negative Java result -> errno + -1 */
static int j_ret(int r) {
    if (r < 0) { errno = -r; return -1; }
    return r;
}

/* safStat result "d|size|mtime|w" or "f|size|mtime|r" -> struct stat (w: writable) */
static int tree_stat(const char *path, struct stat *st) {
    if (!tree_ready()) return -1;
    char *s = j_str(m_stat, path);
    if (s == NULL) { errno = ENOENT; return -1; }
    char type = s[0];
    long long size = 0, mtime = 0;
    char w = 'r';
    sscanf(s + 1, "|%lld|%lld|%c", &size, &mtime, &w);
    free(s);
    memset(st, 0, sizeof(*st));
    if (type == 'd')
        st->st_mode = S_IFDIR | ((w == 'w') ? 0755 : 0555);
    else
        st->st_mode = S_IFREG | ((w == 'w') ? 0644 : 0444);
    st->st_nlink = 1;
    st->st_size = size;
    st->st_blksize = 4096;
    st->st_blocks = (size + 511) / 512;
    st->st_mtime = st->st_atime = st->st_ctime = (time_t) mtime;
    return 0;
}

static int tree_open(const char *path, int flags) {
    if (!tree_ready()) return -1;
    int fd = j_ret(j_int(m_open, 'I', path,
                         flags & (O_ACCMODE | O_CREAT | O_EXCL | O_TRUNC), NULL));
    if (fd < 0) return -1;
    if (flags & O_CLOEXEC)
        fcntl(fd, F_SETFD, FD_CLOEXEC);
    if (flags & O_APPEND) {
        int fl = fcntl(fd, F_GETFL);
        if (fl >= 0) fcntl(fd, F_SETFL, fl | O_APPEND);
    }
    return fd;
}

static int tree_mkdir(const char *path) {
    if (!tree_ready()) return -1;
    return j_ret(j_int(m_mkdir, '-', path, 0, NULL));
}

static int tree_delete(const char *path, int dir) {
    if (!tree_ready()) return -1;
    return j_ret(j_int(m_delete, 'Z', path, dir, NULL));
}

static int tree_rename(const char *from, const char *to) {
    if (!tree_ready()) return -1;
    return j_ret(j_int(m_rename, 'S', from, 0, to));
}

/* ------------------------------------------------------------------------------------------ */
/* Pre-opened library files: the parent opens fds before fork() so a child (which can't use   */
/* the JVM) can still stat/open those paths from the inherited descriptors.                   */

#define PRE_SLOTS 256
static struct {
    int fd;
    char *path;
} pre[PRE_SLOTS];
static int pre_n;

static int pre_lookup(const char *path) {
    for (int i = 0; i < pre_n; i++)
        if (pre[i].path && strcmp(pre[i].path, path) == 0)
            return pre[i].fd;
    return -1;
}

/* length of dir (ignoring one trailing '/') if it is the parent directory of p, else 0 */
static size_t parent_len(const char *dir, const char *p) {
    size_t n = strlen(dir);
    while (n > 1 && dir[n - 1] == '/') n--;
    if (strncmp(dir, p, n) != 0 || p[n] != '/' || p[n + 1] == '\0' || strchr(p + n + 1, '/'))
        return 0;
    return n;
}

/* child: is dir the parent of some pre-opened file? */
static int pre_is_parent(const char *dir) {
    for (int i = 0; i < pre_n; i++)
        if (pre[i].path && parent_len(dir, pre[i].path))
            return 1;
    return 0;
}

/* Parent: open path through the JVM and remember the fd. Returns fd or -1. */
static int tree_open(const char *path, int flags);
__attribute__((visibility("default")))
int ko_saf_preopen(const char *path) {
    int fd = pre_lookup(path);
    if (fd >= 0) return fd;
    if (pre_n >= PRE_SLOTS) return -1;
    fd = tree_open(path, O_RDONLY);
    if (fd < 0) { LOG("preopen failed: %s", path); return -1; }
    fcntl(fd, F_SETFD, 0);  /* must survive fork() (plain fork, no exec: CLOEXEC wouldn't matter, but be explicit) */
    pre[pre_n].fd = fd;
    pre[pre_n].path = strdup(path);
    pre_n++;
    return fd;
}

/* Parent (after fork) or child (when done): close and forget all pre-opened fds. */
__attribute__((visibility("default")))
void ko_saf_preopen_clear(void) {
    for (int i = 0; i < pre_n; i++) {
        close(pre[i].fd);
        free(pre[i].path);
        pre[i].path = NULL;
    }
    pre_n = 0;
}

/* ------------------------------------------------------------------------------------------ */
/* Dispatch                                                                                   */

static int saf_stat(const char *path, struct stat *st) {
    if (classify(path) == P_FD) {
        int fd = fd_lookup(path);
        if (fd >= 0)
            return fstat(fd, st);
        char name[256];
        if (fd_dir_lookup(path, name, sizeof(name)) >= 0) {
            memset(st, 0, sizeof(*st));
            st->st_mode = S_IFDIR | 0555;
            st->st_nlink = 1;
            return 0;
        }
        errno = ENOENT;
        return -1;
    }
    int pfd = pre_lookup(path);
    if (pfd >= 0 && getpid() != g_pid)
        return fstat(pfd, st);
    if (getpid() != g_pid && pre_is_parent(path)) {
        memset(st, 0, sizeof(*st));
        st->st_mode = S_IFDIR | 0555;
        st->st_nlink = 1;
        return 0;
    }
    return tree_stat(path, st);
}

static int saf_open(const char *path, int flags) {
    if (classify(path) == P_FD) {
        int fd = fd_lookup(path);
        if (fd < 0) { errno = ENOENT; return -1; }
        if ((flags & O_ACCMODE) != O_RDONLY || (flags & (O_CREAT | O_TRUNC))) {
            errno = EACCES;
            return -1;
        }
        return fd_dup(fd);
    }
    int pfd = pre_lookup(path);
    if (pfd >= 0 && getpid() != g_pid) {
        if ((flags & O_ACCMODE) != O_RDONLY || (flags & (O_CREAT | O_TRUNC))) {
            errno = EACCES;
            return -1;
        }
        return fd_dup(pfd);
    }
    return tree_open(path, flags);
}

/* Exported for the Lua io/os overrides (Lua's io and os libraries live in libluajit, unwrapped). */
__attribute__((visibility("default")))
int ko_saf_open(const char *path) {
    if (classify(path) == P_NONE) { errno = EINVAL; return -1; }
    return saf_open(path, O_RDONLY | O_CLOEXEC);
}

__attribute__((visibility("default")))
int ko_saf_open_flags(const char *path, int flags) {
    if (classify(path) == P_NONE) { errno = EINVAL; return -1; }
    return saf_open(path, flags | O_CLOEXEC);
}

static int saf_mkdir(const char *path);
static int saf_remove(const char *path, int mode);
static int saf_rename(const char *from, const char *to);

/* mode: 0 = unlink, 1 = rmdir, 2 = remove (either) */
__attribute__((visibility("default")))
int ko_saf_remove(const char *path, int mode) {
    if (classify(path) == P_NONE) { errno = EINVAL; return -1; }
    return saf_remove(path, mode);
}

__attribute__((visibility("default")))
int ko_saf_rename(const char *from, const char *to) {
    return saf_rename(from, to);
}

__attribute__((visibility("default")))
int ko_saf_mkdir(const char *path) {
    if (classify(path) == P_NONE) { errno = EINVAL; return -1; }
    return saf_mkdir(path);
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
    if (classify(path) == P_NONE)
        return __real_open(path, flags, mode);
    return saf_open(path, flags);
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
    if (classify(path) == P_NONE)
        return __real_open64(path, flags, mode);
    return saf_open(path, flags);
}

/* fopen(3) mode string -> open(2) flags, or -1 */
static int fopen_flags(const char *mode) {
    int plus = strchr(mode, '+') != NULL;
    switch (mode[0]) {
    case 'r': return plus ? O_RDWR : O_RDONLY;
    case 'w': return (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_TRUNC;
    case 'a': return (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_APPEND;
    default:  return -1;
    }
}

FILE *__real_fopen(const char *path, const char *mode);
FILE *__wrap_fopen(const char *path, const char *mode) {
    if (classify(path) == P_NONE)
        return __real_fopen(path, mode);
    int flags = fopen_flags(mode);
    if (flags < 0) { errno = EINVAL; return NULL; }
    if (strchr(mode, 'x')) flags |= O_EXCL;
    int fd = saf_open(path, flags | O_CLOEXEC);
    if (fd < 0)
        return NULL;
    /* fdopen doesn't accept 'x'; the rest of the mode is fine */
    char m[8];
    size_t j = 0;
    for (size_t i = 0; mode[i] && j < sizeof(m) - 1; i++)
        if (mode[i] != 'x' && mode[i] != 'e') m[j++] = mode[i];
    m[j] = '\0';
    FILE *f = fdopen(fd, m);
    if (f == NULL)
        close(fd);
    return f;
}

#define SAF_STAT_WRAPPER(NAME, STRUCT)                                \
    int __real_##NAME(const char *path, struct STRUCT *st);           \
    int __wrap_##NAME(const char *path, struct STRUCT *st) {          \
        if (classify(path) == P_NONE)                                 \
            return __real_##NAME(path, st);                           \
        return saf_stat(path, (struct stat *) st);                    \
    }

/* bionic LP64: struct stat64 == struct stat */
SAF_STAT_WRAPPER(stat, stat)
SAF_STAT_WRAPPER(lstat, stat)
SAF_STAT_WRAPPER(stat64, stat64)
SAF_STAT_WRAPPER(lstat64, stat64)

int __real_access(const char *path, int mode);
int __wrap_access(const char *path, int mode) {
    if (classify(path) == P_NONE)
        return __real_access(path, mode);
    struct stat st;
    if (saf_stat(path, &st) != 0) return -1;
    if ((mode & W_OK) && !(st.st_mode & S_IWUSR)) { errno = EACCES; return -1; }
    return 0;
}

/* ------------------------------------------------------------------------------------------ */
/* Mutations (library folders only; single documents and forked children are read-only)     */

static int saf_mkdir(const char *path) {
    if (classify(path) != P_TREE || getpid() != g_pid) { errno = EACCES; return -1; }
    return tree_mkdir(path);
}

static int saf_remove(const char *path, int mode) {
    if (classify(path) != P_TREE || getpid() != g_pid) { errno = EACCES; return -1; }
    if (mode == 2) {
        struct stat st;
        if (tree_stat(path, &st) != 0) return -1;
        mode = S_ISDIR(st.st_mode) ? 1 : 0;
    }
    return tree_delete(path, mode);
}

static int saf_rename(const char *from, const char *to) {
    int a = classify(from), b = classify(to);
    if (a != b) { errno = EXDEV; return -1; }
    if (a != P_TREE || getpid() != g_pid) { errno = EACCES; return -1; }
    return tree_rename(from, to);
}

int __real_mkdir(const char *path, mode_t mode);
int __wrap_mkdir(const char *path, mode_t mode) {
    if (classify(path) == P_NONE)
        return __real_mkdir(path, mode);
    return saf_mkdir(path);
}

int __real_unlink(const char *path);
int __wrap_unlink(const char *path) {
    if (classify(path) == P_NONE)
        return __real_unlink(path);
    return saf_remove(path, 0);
}

int __real_rmdir(const char *path);
int __wrap_rmdir(const char *path) {
    if (classify(path) == P_NONE)
        return __real_rmdir(path);
    return saf_remove(path, 1);
}

int __real_remove(const char *path);
int __wrap_remove(const char *path) {
    if (classify(path) == P_NONE)
        return __real_remove(path);
    return saf_remove(path, 2);
}

int __real_rename(const char *from, const char *to);
int __wrap_rename(const char *from, const char *to) {
    if (classify(from) == P_NONE && classify(to) == P_NONE)
        return __real_rename(from, to);
    return saf_rename(from, to);
}

/* ------------------------------------------------------------------------------------------ */
/* Directories                                                                                */

typedef struct {
    unsigned int magic;
    int n, i;
    char **names;
    unsigned char *types;
    struct dirent ent;
} saf_dir;
#define SAF_DIR_MAGIC 0x5afd1e00u

static saf_dir *dir_new(int cap) {
    saf_dir *d = calloc(1, sizeof(*d));
    if (d == NULL) return NULL;
    d->magic = SAF_DIR_MAGIC;
    d->names = calloc(cap > 0 ? cap : 1, sizeof(char *));
    d->types = calloc(cap > 0 ? cap : 1, 1);
    return d;
}

DIR *__real_opendir(const char *path);
DIR *__wrap_opendir(const char *path) {
    int kind = classify(path);
    if (kind == P_NONE)
        return __real_opendir(path);
    if (kind == P_FD) {
        char name[256];
        if (fd_dir_lookup(path, name, sizeof(name)) < 0) { errno = ENOENT; return NULL; }
        saf_dir *d = dir_new(1);
        if (d == NULL) return NULL;
        d->names[0] = strdup(name);
        d->types[0] = DT_REG;
        d->n = 1;
        return (DIR *) d;
    }
    if (getpid() != g_pid && pre_is_parent(path)) {
        /* child: list only the pre-opened files in this directory */
        saf_dir *d = dir_new(pre_n);
        if (d == NULL) return NULL;
        for (int i = 0; i < pre_n; i++) {
            size_t n = pre[i].path ? parent_len(path, pre[i].path) : 0;
            if (n) {
                d->names[d->n] = strdup(pre[i].path + n + 1);
                d->types[d->n] = DT_REG;
                d->n++;
            }
        }
        return (DIR *) d;
    }
    if (!tree_ready()) return NULL;
    /* safList result: one "d\tname\n" or "f\tname\n" line per entry */
    char *s = j_str(m_list, path);
    if (s == NULL) { errno = ENOENT; return NULL; }
    int cap = 1;
    for (char *p = s; *p; p++) if (*p == '\n') cap++;
    saf_dir *d = dir_new(cap);
    if (d == NULL) { free(s); return NULL; }
    char *save = NULL;
    for (char *line = strtok_r(s, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        if (line[0] == '\0' || line[1] != '\t') continue;
        d->types[d->n] = (line[0] == 'd') ? DT_DIR : DT_REG;
        d->names[d->n] = strdup(line + 2);
        d->n++;
    }
    free(s);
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
    if (sd->i >= sd->n) return NULL;
    memset(&sd->ent, 0, sizeof(sd->ent));
    sd->ent.d_ino = (ino_t) (sd->i + 1);
    sd->ent.d_type = sd->types[sd->i];
    snprintf(sd->ent.d_name, sizeof(sd->ent.d_name), "%s", sd->names[sd->i]);
    sd->i++;
    return &sd->ent;
}

int __real_closedir(DIR *d);
int __wrap_closedir(DIR *d) {
    if (!is_saf_dir(d))
        return __real_closedir(d);
    saf_dir *sd = (saf_dir *) d;
    for (int i = 0; i < sd->n; i++) free(sd->names[i]);
    free(sd->names);
    free(sd->types);
    sd->magic = 0;
    free(sd);
    return 0;
}

#endif /* __ANDROID__ */