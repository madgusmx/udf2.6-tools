/*
 * udf26_jni.c - the UDF engine for the Android app (net.cdrecord.udf26.Udf).
 *
 * The engine sees the drive as the path "usb:" (udf_usbhost.h); every
 * SCSI/MMC command it sends comes back here and goes to the Java object
 * that holds the USB connection (UsbDrive.scsi), on whatever thread the
 * engine runs it. What the engine writes to stderr goes to the log (tag
 * udf26-engine).
 *
 * Copyright (C) 2025-2026 Gustavo Guillermo. GPL-3.0-or-later.
 */
#include <android/log.h>
#include <errno.h>
#include <getopt.h>
#include <jni.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include "udf_bcache.h"
#include "udf_dev.h"
#include "udf_fs.h"
#include "udf_iso.h"
#include "udf_usbhost.h"

#define TAG "udf26-engine"

static JavaVM *vm;
static jobject drive;           /* global reference: the UsbDrive in use */
static jmethodID scsi_method;

/* --- the engine's stderr, to the log --- */

/* The lines kept for the screen (what mkudf26 said while it formatted) */
static pthread_mutex_t said_lock = PTHREAD_MUTEX_INITIALIZER;
static char said[8192];
static size_t said_len;
static bool said_keep;

static void keep_line(const char *line)
{
    pthread_mutex_lock(&said_lock);
    size_t n = strlen(line);
    if (said_keep && said_len + n + 2 < sizeof(said)) {
        memcpy(said + said_len, line, n);
        said_len += n;
        said[said_len++] = '\n';
        said[said_len] = 0;
    }
    pthread_mutex_unlock(&said_lock);
}

static void *log_pump(void *arg)
{
    int fd = (int)(intptr_t)arg;
    char buf[1024], line[1024];
    size_t used = 0;
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        for (ssize_t i = 0; i < n; i++) {
            if (buf[i] == '\n' || used == sizeof(line) - 1) {
                line[used] = 0;
                __android_log_write(ANDROID_LOG_INFO, TAG, line);
                keep_line(line);
                used = 0;
                if (buf[i] == '\n')
                    continue;
            }
            line[used++] = buf[i];
        }
    }
    return NULL;
}

__attribute__((visibility("default"))) JNIEXPORT jint JNI_OnLoad(JavaVM *jvm, void *reserved)
{
    (void)reserved;
    vm = jvm;
    int p[2];
    pthread_t t;
    if (pipe(p) == 0) {
        setvbuf(stderr, NULL, _IOLBF, 0);
        setvbuf(stdout, NULL, _IOLBF, 0);       /* (mkudf26 prints its summary there) */
        dup2(p[1], STDERR_FILENO);
        dup2(p[1], STDOUT_FILENO);
        close(p[1]);
        if (pthread_create(&t, NULL, log_pump, (void *)(intptr_t)p[0]) == 0)
            pthread_detach(t);
    }
    return JNI_VERSION_1_6;
}

/* --- SCSI commands, to Java --- */

/* Per engine thread: attached to the VM once (a detach at every command cost 25 ms each:
 * a Java thread made and dropped), with its arrays kept from one command to the next. */
typedef struct {
    JNIEnv    *env;
    bool       attached;
    jbyteArray cdb[17];         /* by length: the CBW takes the CDB's own length */
    jbyteArray data, sense;
    size_t     cap;
} jthread_t;

static pthread_key_t  jkey;
static pthread_once_t jonce = PTHREAD_ONCE_INIT;

static void jthread_end(void *p)
{
    jthread_t *t = p;
    JNIEnv *env = t->env;
    if (env) {
        for (int i = 0; i < 17; i++)
            if (t->cdb[i])
                (*env)->DeleteGlobalRef(env, t->cdb[i]);
        if (t->data)
            (*env)->DeleteGlobalRef(env, t->data);
        if (t->sense)
            (*env)->DeleteGlobalRef(env, t->sense);
    }
    if (t->attached)
        (*vm)->DetachCurrentThread(vm);
    free(t);
}

static void jkey_make(void)
{
    pthread_key_create(&jkey, jthread_end);
}

static jthread_t *jthread(void)
{
    pthread_once(&jonce, jkey_make);
    jthread_t *t = pthread_getspecific(jkey);
    if (t)
        return t;
    if (!(t = calloc(1, sizeof(*t))))
        return NULL;
    if ((*vm)->GetEnv(vm, (void **)&t->env, JNI_VERSION_1_6) != JNI_OK) {
        if ((*vm)->AttachCurrentThread(vm, &t->env, NULL) != JNI_OK) {
            free(t);
            return NULL;
        }
        t->attached = true;             /* (detached when the thread ends: jthread_end) */
    }
    pthread_setspecific(jkey, t);
    return t;
}

static jbyteArray keep(JNIEnv *env, jsize n)
{
    jbyteArray l = (*env)->NewByteArray(env, n);
    if (!l)
        return NULL;
    jbyteArray g = (*env)->NewGlobalRef(env, l);
    (*env)->DeleteLocalRef(env, l);
    return g;
}

static int to_java(void *ctx, const uint8_t *cdb, unsigned cdb_len, int dir, void *buf, size_t len,
                   unsigned timeout_ms, uint8_t sense[3])
{
    (void)ctx;
    jthread_t *t = jthread();
    JNIEnv *env = t ? t->env : NULL;
    if (!env || !drive || cdb_len > 16) {
        __android_log_print(ANDROID_LOG_WARN, TAG, "command %02Xh: no %s", cdb[0], env ? "drive" : "JNI thread");
        return -ENODEV;
    }
    if (!t->cdb[cdb_len])
        t->cdb[cdb_len] = keep(env, (jsize)cdb_len);
    if (!t->sense)
        t->sense = keep(env, 3);
    if (len > t->cap || !t->data) {
        size_t cap = len < 65536 ? 65536 : len;
        if (t->data)
            (*env)->DeleteGlobalRef(env, t->data);
        t->data = keep(env, (jsize)cap);
        t->cap = t->data ? cap : 0;
    }
    jbyteArray c = t->cdb[cdb_len], d = t->data, s = t->sense;
    if (!c || !d || !s)
        return -ENOMEM;
    (*env)->SetByteArrayRegion(env, c, 0, (jsize)cdb_len, (const jbyte *)cdb);
    if (dir == 2 && len)
        (*env)->SetByteArrayRegion(env, d, 0, (jsize)len, (const jbyte *)buf);
    int r = (*env)->CallIntMethod(env, drive, scsi_method, c, d, (jint)len, (jint)dir, (jint)timeout_ms, s);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionDescribe(env);
        (*env)->ExceptionClear(env);
        r = -EIO;
    }
    if (r == 0 && dir == 1 && len)
        (*env)->GetByteArrayRegion(env, d, 0, (jsize)len, (jbyte *)buf);
    if (r == -EIO && sense)
        (*env)->GetByteArrayRegion(env, s, 0, 3, (jbyte *)sense);
    return r;
}

/* --- the file system: UDF (read and write, the engine) or ISO 9660 (read only) --- */

typedef struct {
    uint64_t ino, n;
} seen_t;

typedef struct {
    udf_fs_t  *udf;
    udf_iso_t *iso;
    bool       usb;             /* on the drive (else an image file) */
    /* every lookup the engine counted (a lookup, a creation, a link), handed back with
     * udf_fs_forget before unmounting, as FUSE does: else a file removed while looked up
     * stays an orphan and its blocks are never freed. An open-addressing table. */
    seen_t    *seen;
    size_t     nseen, capseen;
} vol_t;

#define V(h) ((vol_t *)(intptr_t)(h))
/* An unmounted volume keeps its (small) handle, with nothing in it: a call racing the unmount
 * (another app reading, the screen refreshing) then gets ENODEV, not freed memory. */
#define GONE(h, r) do { if (!V(h)->udf && !V(h)->iso) return r; } while (0)

static void seen(vol_t *v, uint64_t ino)
{
    if (v->nseen * 2 >= v->capseen) {
        size_t cap = v->capseen ? v->capseen * 2 : 1024;
        seen_t *t = calloc(cap, sizeof(*t));
        if (!t)
            return;                         /* (an orphan more, at worst) */
        for (size_t i = 0; i < v->capseen; i++)
            if (v->seen[i].ino) {
                size_t j = v->seen[i].ino % cap;
                while (t[j].ino)
                    j = (j + 1) % cap;
                t[j] = v->seen[i];
            }
        free(v->seen);
        v->seen = t, v->capseen = cap;
    }
    size_t j = ino % v->capseen;
    while (v->seen[j].ino && v->seen[j].ino != ino)
        j = (j + 1) % v->capseen;
    if (!v->seen[j].ino)
        v->seen[j].ino = ino, v->nseen++;
    v->seen[j].n++;
}

static void forget_all(vol_t *v)
{
    for (size_t i = 0; i < v->capseen; i++)
        if (v->seen[i].ino)
            udf_fs_forget(v->udf, v->seen[i].ino, v->seen[i].n);
    free(v->seen);
    v->seen = NULL, v->nseen = v->capseen = 0;
}
#define EXPORT __attribute__((visibility("default"))) JNIEXPORT

/* Names cross to Java as UTF-8 bytes, never through NewStringUTF (modified UTF-8:
 * what it does with 4-byte sequences and invalid bytes differs between versions). */
static char *utf8_of(JNIEnv *env, jbyteArray a)
{
    jsize n = (*env)->GetArrayLength(env, a);
    char *s = malloc((size_t)n + 1);
    if (s) {
        (*env)->GetByteArrayRegion(env, a, 0, n, (jbyte *)s);
        s[n] = 0;
    }
    return s;
}

static jbyteArray bytes_of(JNIEnv *env, const char *s)
{
    jsize n = (jsize)strlen(s);
    jbyteArray a = (*env)->NewByteArray(env, n);
    if (a)
        (*env)->SetByteArrayRegion(env, a, 0, n, (const jbyte *)s);
    return a;
}

/* An entry for Java: "INODE\tMODE(octal)\tSIZE\tMTIME\tNAME", as UTF-8 bytes. */
static jbyteArray entry(JNIEnv *env, const char *name, uint64_t ino, unsigned mode, int64_t size, int64_t mtime)
{
    size_t n = strlen(name) + 96;
    char *b = malloc(n);
    if (!b)
        return NULL;
    snprintf(b, n, "%llu\t%o\t%lld\t%lld\t%s", (unsigned long long)ino, mode, (long long)size, (long long)mtime, name);
    jbyteArray a = bytes_of(env, b);
    free(b);
    return a;
}

static jbyteArray udf_entry(JNIEnv *env, const char *name, const udf_stat_t *st)
{
    return entry(env, name, st->st_ino, (unsigned)st->st_mode, st->st_size, UDF_ST_TIME(st, m).tv_sec);
}

static jbyteArray iso_entry(JNIEnv *env, const char *name, const udf_iso_entry_t *e)
{
    return entry(env, name, e->ino, e->mode, (int64_t)e->size, e->mtime);
}

/* The app's cache folder (Context.getCacheDir): where changes that do not fit in RAM wait. */
static char spill_dir[1024];

EXPORT void JNICALL Java_net_cdrecord_udf26_Udf_cacheDir(JNIEnv *env, jclass cls, jbyteArray dir)
{
    (void)cls;
    char *d = utf8_of(env, dir);
    if (d) {
        snprintf(spill_dir, sizeof(spill_dir), "%s", d);
        free(d);
    }
}

/* A phone has 2 to 8 GB, shared with every app, and Android stops the app using most when
 * memory runs short (what it held in RAM, not yet on the disc, is then lost): changes wait in
 * RAM up to a tenth of it, without the engine's 512 MiB floor (at least 128 MiB), the rest in
 * a staging file in the app's cache folder, up to half of the space free there. */
static void phone_cache(udf_bc_config_t *c)
{
    udf_bc_default_config(c);
    long pages = sysconf(_SC_PHYS_PAGES), psz = sysconf(_SC_PAGESIZE);
    if (pages > 0 && psz > 0) {
        uint64_t tenth = (uint64_t)pages * (uint64_t)psz / 10, floor = 128ull << 20;
        c->ram_limit = (size_t)(tenth < floor ? floor : tenth);
    }
    struct statvfs st;
    if (spill_dir[0] && statvfs(spill_dir, &st) == 0) {
        uint64_t half = (uint64_t)st.f_bavail * st.f_frsize / 2;
        c->spill_dir = spill_dir;
        if (half < c->spill_limit)
            c->spill_limit = half;
    }
    fprintf(stderr, "udf: changes wait in RAM up to %zu MiB, then in %s up to %llu MiB\n", c->ram_limit >> 20,
            c->spill_dir ? c->spill_dir : "(nowhere)", (unsigned long long)(c->spill_dir ? c->spill_limit >> 20 : 0));
}

/* Advanced Settings (Udf.settings): write speed (0 the slowest offered, 1-2 steps above it, 3
 * the fastest, 4 the fastest offered up to set_x), verify (0 the engine's default, 1 only
 * after a failed write, 2 never), seconds within which changes are committed and MiB of RAM
 * for them (0: chosen here). */
static int set_speed, set_x, set_verify, set_commit, set_cache_mb;

/* The engine's speed globals, as udf26fs -o speed=, improve= set them. */
static void apply_speed_mode(int speed, int x)
{
    udf_dev_write_speed_auto = speed != 3 && speed != 4;
    udf_dev_write_speed_x = speed == 3 ? 99 : speed == 4 && x > 0 ? (unsigned)x : 4;
    udf_dev_write_speed_improve = speed == 1 || speed == 2 ? (unsigned)speed : 0;
}

static void apply_speed(void)
{
    apply_speed_mode(set_speed, set_x);
}

EXPORT void JNICALL Java_net_cdrecord_udf26_Udf_settings(JNIEnv *env, jclass cls, jintArray s)
{
    (void)cls;
    jint v[5] = { 0 };
    if ((*env)->GetArrayLength(env, s) >= 5)
        (*env)->GetIntArrayRegion(env, s, 0, 5, v);
    set_speed = v[0], set_x = v[1], set_verify = v[2], set_commit = v[3], set_cache_mb = v[4];
}

/* The media ID of the disc in the drive USB (a UsbDrive: its maker's, the same for a whole
 * spindle), before it is mounted or formatted: its settings depend on it. "" if none. */
EXPORT jstring JNICALL Java_net_cdrecord_udf26_Udf_mediaId(JNIEnv *env, jclass cls, jobject usb)
{
    (void)cls;
    char id[40] = "";
    jclass k = (*env)->GetObjectClass(env, usb);
    scsi_method = (*env)->GetMethodID(env, k, "scsi", "([B[BIII[B)I");
    if (!scsi_method)
        return (*env)->NewStringUTF(env, id);
    if (drive)
        (*env)->DeleteGlobalRef(env, drive);
    drive = (*env)->NewGlobalRef(env, usb);
    udf_usbhost_set(to_java, NULL);
    int fd = udf_usbhost_open();
    if (fd >= 0) {
        udf_mmc_info_t m;
        if (udf_mmc_probe(fd, &m) == 0)
            udf_mmc_media_id(fd, m.profile, id, sizeof(id));
        close(fd);
    }
    udf_usbhost_set(NULL, NULL);
    (*env)->DeleteGlobalRef(env, drive);
    drive = NULL;
    return (*env)->NewStringUTF(env, id);
}

static jlong mount_path(const char *path, bool ro, int charset, bool usb)
{
    vol_t *v = calloc(1, sizeof(*v));
    if (!v)
        return -ENOMEM;
    v->usb = usb;
    udf_fs_options_t o;
    memset(&o, 0, sizeof(o));
    o.read_only = ro;
    o.uid = getuid();
    o.gid = getgid();
    udf_bc_config_t cache;
    phone_cache(&cache);
    if (set_cache_mb > 0)
        cache.ram_limit = (size_t)set_cache_mb << 20;
    if (set_verify)
        cache.verify = set_verify == 1 ? UDF_BC_VERIFY_ONERROR : 0;
    if (set_commit > 0) {
        cache.max_age_ms = (unsigned)set_commit * 1000;
        if (cache.idle_ms > cache.max_age_ms)
            cache.idle_ms = cache.max_age_ms;
    }
    apply_speed();
    o.cache = &cache;
    int err = udf_fs_mount(path, &o, &v->udf);
    if (err == -ENOKEY || err == -EACCES) { /* encrypted: no passphrase, or not this one */
        free(v);
        return err;
    }
    if (err) {                              /* not UDF (or not a UDF this engine mounts): ISO 9660 */
        v->udf = NULL;
        int ierr = udf_iso_mount(path, &v->iso);
        if (ierr) {
            free(v);
            return err == -EINVAL || err == -ENOENT ? ierr : err;
        }
        udf_iso_set_charset(v->iso, charset);
    }
    return (jlong)(intptr_t)v;
}

/* The disc in the drive USB (a UsbDrive): a handle, or -errno. */
EXPORT jlong JNICALL Java_net_cdrecord_udf26_Udf_mount(JNIEnv *env, jclass cls, jobject usb, jboolean ro, jint charset)
{
    (void)cls;
    jclass k = (*env)->GetObjectClass(env, usb);
    scsi_method = (*env)->GetMethodID(env, k, "scsi", "([B[BIII[B)I");
    if (!scsi_method)
        return -ENOSYS;
    if (drive)
        (*env)->DeleteGlobalRef(env, drive);
    drive = (*env)->NewGlobalRef(env, usb);
    udf_usbhost_set(to_java, NULL);
    jlong h = mount_path(UDF_USBHOST_PATH, ro, charset, true);
    if (h < 0) {
        udf_usbhost_set(NULL, NULL);
        (*env)->DeleteGlobalRef(env, drive);
        drive = NULL;
    }
    return h;
}

/* --- formatting and repair: mkudf26 and fsck.udf26 themselves, run as functions --- */

int udf_mkudf26_main(int argc, char **argv);
int udf_fsck_main(int argc, char **argv);

/* The memory of the passphrase derivation for a new encryption: the phone that opens the
 * disc later needs as much, so a phone of 2-3 GB gets less than a computer (1024 MiB). */
static unsigned argon_mib(void)
{
    uint64_t phys = (uint64_t)sysconf(_SC_PHYS_PAGES) * (uint64_t)sysconf(_SC_PAGESIZE);
    return phys >= (6ull << 30) ? 1024 : phys >= (3ull << 30) ? 512 : 256;
}

/* PASS into a pipe; KEYFILE gets its /proc/self/fd/N (the passphrase never goes to a file).
 * 0, or -errno; *fd is the read end to close afterwards (-1: no passphrase). */
static int pass_pipe(JNIEnv *env, jbyteArray pass, char keyfile[32], int *fd)
{
    int kp[2];
    *fd = -1;
    if (!pass)
        return 0;
    jsize n = (*env)->GetArrayLength(env, pass);
    jbyte *b = (*env)->GetByteArrayElements(env, pass, NULL);
    if (!b || n <= 0 || n > 4096 || pipe(kp) < 0) {
        if (b)
            (*env)->ReleaseByteArrayElements(env, pass, b, JNI_ABORT);
        return -EINVAL;
    }
    ssize_t w = write(kp[1], b, (size_t)n);
    memset(b, 0, (size_t)n);
    (*env)->ReleaseByteArrayElements(env, pass, b, 0);
    close(kp[1]);
    if (w != n) {
        close(kp[0]);
        return -EIO;
    }
    snprintf(keyfile, 32, "/proc/self/fd/%d", kp[0]);
    *fd = kp[0];
    return 0;
}

/* Runs a tool's main on the drive USB (its path "usb:") or on a file, as a new process would. */
static int run_tool(JNIEnv *env, int (*tool)(int, char **), jobject usb, int argc, char **argv)
{
    if (usb) {
        jclass k = (*env)->GetObjectClass(env, usb);
        scsi_method = (*env)->GetMethodID(env, k, "scsi", "([B[BIII[B)I");
        if (drive)
            (*env)->DeleteGlobalRef(env, drive);
        drive = (*env)->NewGlobalRef(env, usb);
        udf_usbhost_set(to_java, NULL);
    }
    pthread_mutex_lock(&said_lock);
    said_len = 0, said[0] = 0, said_keep = true;
    pthread_mutex_unlock(&said_lock);
    optind = 1;                             /* getopt from the start, as in a new process */
#ifdef __BIONIC__
    optreset = 1;
#endif
    argv[argc] = NULL;
    int r = tool(argc, argv);
    fflush(stdout), fflush(stderr);
    if (usb) {
        udf_usbhost_set(NULL, NULL);
        (*env)->DeleteGlobalRef(env, drive);
        drive = NULL;
    }
    return r;
}

/* Formats the disc in the drive USB, or the image file IMAGE (/proc/self/fd/N) when USB is
 * null: UDF 2.60, as mkudf26 does on a computer (a BD-RE loses its spare areas, a new DVD+RW
 * is formatted, a sequential DVD-RW becomes restricted overwrite). PASS not null: encrypted
 * with it (LUKS2); null: plain, also when it was encrypted before. 0 or mkudf26's exit
 * status; what it said comes from Udf.said(). */
EXPORT jint JNICALL Java_net_cdrecord_udf26_Udf_format(JNIEnv *env, jclass cls, jobject usb, jbyteArray image,
                                                      jbyteArray label, jbyteArray pass, jobjectArray extra)
{
    (void)cls;
    /* EXTRA: mkudf26 options from Advanced Settings (ASCII), before the device */
    char *ex[16];
    int nex = 0;
    bool own_argon = false;
    jsize ne = extra ? (*env)->GetArrayLength(env, extra) : 0;
    for (jsize i = 0; i < ne && nex < 16; i++) {
        jstring js = (jstring)(*env)->GetObjectArrayElement(env, extra, i);
        const char *c = js ? (*env)->GetStringUTFChars(env, js, NULL) : NULL;
        if (c) {
            ex[nex] = strdup(c);
            if (ex[nex] && !strcmp(ex[nex], "--argon-memory"))
                own_argon = true;
            if (ex[nex])
                nex++;
            (*env)->ReleaseStringUTFChars(env, js, c);
        }
        if (js)
            (*env)->DeleteLocalRef(env, js);
    }
    apply_speed();
    char *img = image ? utf8_of(env, image) : NULL, *lab = label ? utf8_of(env, label) : NULL;
    char mem[16], keyfile[32] = "";
    int kfd = -1, err;
    if ((image && !img) || (label && !lab) || (err = pass_pipe(env, pass, keyfile, &kfd))) {
        free(img), free(lab);
        for (int i = 0; i < nex; i++)
            free(ex[i]);
        return (image && !img) || (label && !lab) ? -ENOMEM : err;
    }
    snprintf(mem, sizeof(mem), "%u", argon_mib());
    char *argv[40];
    int argc = 0;
    argv[argc++] = "mkudf26";
    argv[argc++] = "-f";                    /* (the app unmounted it; "mounted" means something else here) */
    argv[argc++] = "--noeject";
    if (lab && lab[0]) {
        argv[argc++] = "-l";
        argv[argc++] = lab;
    }
    if (!pass)
        argv[argc++] = "--plain";           /* "Encrypt" unticked: a plain disc, even one encrypted before */
    else {
        argv[argc++] = "-e";
        argv[argc++] = "--key-file";
        argv[argc++] = keyfile;
        if (!own_argon) {
            argv[argc++] = "--argon-memory";
            argv[argc++] = mem;
        }
    }
    for (int i = 0; i < nex; i++)
        argv[argc++] = ex[i];
    argv[argc++] = usb ? (char *)UDF_USBHOST_PATH : img;
    int r = run_tool(env, udf_mkudf26_main, usb, argc, argv);
    if (kfd >= 0)
        close(kfd);
    free(img), free(lab);
    for (int i = 0; i < nex; i++)
        free(ex[i]);
    return r;
}

/* Repairs the volume on the disc in USB, or in the image IMAGE, as fsck.udf26 -y does (a
 * volume not closed cleanly mounts read-only until then). PASS: an encrypted medium's. 0
 * (clean, or repaired) or fsck.udf26's exit status; what it said comes from Udf.said(). */
EXPORT jint JNICALL Java_net_cdrecord_udf26_Udf_repair(JNIEnv *env, jclass cls, jobject usb, jbyteArray image,
                                                      jbyteArray pass)
{
    (void)cls;
    char *img = image ? utf8_of(env, image) : NULL, keyfile[32] = "";
    int kfd = -1, err;
    if ((image && !img) || (err = pass_pipe(env, pass, keyfile, &kfd))) {
        free(img);
        return image && !img ? -ENOMEM : err;
    }
    char *argv[8];
    int argc = 0;
    argv[argc++] = "fsck.udf26";
    argv[argc++] = "-y";
    if (pass) {
        argv[argc++] = "--key-file";
        argv[argc++] = keyfile;
    }
    argv[argc++] = usb ? (char *)UDF_USBHOST_PATH : img;
    int r = run_tool(env, udf_fsck_main, usb, argc, argv);
    if (kfd >= 0)
        close(kfd);
    free(img);
    return r;
}

/* What mkudf26 or fsck.udf26 said in the last format or repair (UTF-8 bytes); the log pump may still be a line behind. */
EXPORT jbyteArray JNICALL Java_net_cdrecord_udf26_Udf_said(JNIEnv *env, jclass cls)
{
    (void)cls;
    usleep(200000);
    pthread_mutex_lock(&said_lock);
    said_keep = false;
    jbyteArray a = (*env)->NewByteArray(env, (jsize)said_len);
    if (a)
        (*env)->SetByteArrayRegion(env, a, 0, (jsize)said_len, (const jbyte *)said);
    pthread_mutex_unlock(&said_lock);
    return a;
}

/* An image file (PATH: its descriptor as /proc/self/fd/N, from the document the user picked). */
EXPORT jlong JNICALL Java_net_cdrecord_udf26_Udf_mountImage(JNIEnv *env, jclass cls, jbyteArray path, jboolean ro,
                                                           jint charset)
{
    (void)cls;
    char *p = utf8_of(env, path);
    if (!p)
        return -ENOMEM;
    jlong h = mount_path(p, ro, charset, false);
    free(p);
    return h;
}

EXPORT jint JNICALL Java_net_cdrecord_udf26_Udf_unmount(JNIEnv *env, jclass cls, jlong h)
{
    (void)cls;
    vol_t *v = V(h);
    int err = 0;
    GONE(h, 0);
    if (v->udf) {
        forget_all(v);                      /* (frees what was removed while looked up) */
        err = udf_fs_unmount(v->udf);
    }
    else
        udf_iso_unmount(v->iso);
    if (v->usb) {
        udf_usbhost_set(NULL, NULL);
        if (drive) {
            (*env)->DeleteGlobalRef(env, drive);
            drive = NULL;
        }
    }
    v->udf = NULL, v->iso = NULL;           /* (kept, not freed: see GONE) */
    return err;
}

/* The passphrase for the next mount of an encrypted medium (LUKS2); null forgets it. The
 * volume key found stays in this process for that medium, so the passphrase is not kept. */
EXPORT void JNICALL Java_net_cdrecord_udf26_Udf_passphrase(JNIEnv *env, jclass cls, jbyteArray pass)
{
    (void)cls;
    if (!pass) {
        udf_dev_set_passphrase(NULL, 0);
        return;
    }
    jsize n = (*env)->GetArrayLength(env, pass);
    jbyte *b = (*env)->GetByteArrayElements(env, pass, NULL);
    if (b) {
        udf_dev_set_passphrase((const char *)b, (size_t)n);
        memset(b, 0, (size_t)n);
        (*env)->ReleaseByteArrayElements(env, pass, b, 0);
    }
}

/* Why an encrypted medium did not open (empty if it is not that). */
EXPORT jstring JNICALL Java_net_cdrecord_udf26_Udf_cryptWhy(JNIEnv *env, jclass cls)
{
    (void)cls;
    return (*env)->NewStringUTF(env, udf_dev_crypt_why());
}

/* The most KiB per command to the drive, for the next mount (0: the default). */
EXPORT void JNICALL Java_net_cdrecord_udf26_Udf_maxTransfer(JNIEnv *env, jclass cls, jint kb)
{
    (void)env, (void)cls;
    udf_usbhost_set_max_kb(kb > 0 ? (unsigned)kb : 0);
}

/* "UDF" or the kind of ISO 9660, then a tab and the label (UTF-8 bytes). */
EXPORT jbyteArray JNICALL Java_net_cdrecord_udf26_Udf_kind(JNIEnv *env, jclass cls, jlong h)
{
    (void)cls;
    GONE(h, NULL);
    vol_t *v = V(h);
    char b[200];
    if (v->udf)
        snprintf(b, sizeof(b), "UDF\t");
    else
        snprintf(b, sizeof(b), "%s\t%s", udf_iso_kind(v->iso), udf_iso_label(v->iso));
    return bytes_of(env, b);
}

EXPORT void JNICALL Java_net_cdrecord_udf26_Udf_charset(JNIEnv *env, jclass cls, jlong h, jint charset)
{
    (void)env, (void)cls;
    if (V(h)->iso)
        udf_iso_set_charset(V(h)->iso, charset);
}

typedef struct {
    JNIEnv *env;
    jobject list;               /* java.util.ArrayList */
    jmethodID add;
} list_t;

static void add(list_t *l, jbyteArray a)
{
    if (!a)
        return;
    (*l->env)->CallBooleanMethod(l->env, l->list, l->add, a);
    (*l->env)->DeleteLocalRef(l->env, a);
}

/* readdir gives only the inode and its type, and an inode can be opened only once looked up:
 * the names are gathered here, then each one is looked up (below, outside the engine's lock). */
typedef struct {
    char  **name;
    size_t  n, cap;
} names_t;

static int udf_fill(void *ctx, const char *name, const udf_stat_t *st, off_t next)
{
    (void)st, (void)next;
    names_t *l = ctx;
    if (!strcmp(name, ".") || !strcmp(name, ".."))
        return 0;
    if (l->n == l->cap) {
        size_t cap = l->cap ? l->cap * 2 : 64;
        char **p = realloc(l->name, cap * sizeof(*p));
        if (!p)
            return 1;
        l->name = p, l->cap = cap;
    }
    if (!(l->name[l->n] = strdup(name)))
        return 1;
    l->n++;
    return 0;
}

static int iso_fill(void *ctx, const udf_iso_entry_t *e)
{
    add(ctx, iso_entry(((list_t *)ctx)->env, e->name, e));
    return 0;
}

/* The entries of directory INO into LIST (an ArrayList of byte[], as entry() writes them); 0 or -errno. */
EXPORT jint JNICALL Java_net_cdrecord_udf26_Udf_list(JNIEnv *env, jclass cls, jlong h, jlong ino, jobject list)
{
    (void)cls;
    GONE(h, -ENODEV);
    vol_t *v = V(h);
    list_t l = { env, list, (*env)->GetMethodID(env, (*env)->GetObjectClass(env, list), "add", "(Ljava/lang/Object;)Z") };
    if (v->iso)
        return udf_iso_readdir(v->iso, (uint64_t)ino, iso_fill, &l);
    names_t names = { 0 };
    int err = udf_fs_readdir(v->udf, (uint64_t)ino, 0, udf_fill, &names);
    for (size_t i = 0; i < names.n; i++) {
        udf_stat_t st;
        /* (the reference a lookup adds is kept, as in lookup() below) */
        if (err >= 0 && udf_fs_lookup(v->udf, (uint64_t)ino, names.name[i], &st) == 0) {
            seen(v, st.st_ino);
            add(&l, udf_entry(env, names.name[i], &st));
        }
        free(names.name[i]);
    }
    free(names.name);
    return err < 0 ? err : 0;
}

/* NAME (UTF-8 bytes) in directory PARENT, as entry() writes it (null: not there). */
EXPORT jbyteArray JNICALL Java_net_cdrecord_udf26_Udf_lookup(JNIEnv *env, jclass cls, jlong h, jlong parent,
                                                            jbyteArray name)
{
    (void)cls;
    GONE(h, NULL);
    vol_t *v = V(h);
    char *n = utf8_of(env, name);
    jbyteArray r = NULL;
    if (!n)
        return NULL;
    if (v->iso) {
        udf_iso_entry_t e;
        if (udf_iso_lookup(v->iso, (uint64_t)parent, n, &e) == 0)
            r = iso_entry(env, n, &e);
    } else {
        udf_stat_t st;
        /* (the reference a lookup adds is kept: Java may open the inode at any time later) */
        if (udf_fs_lookup(v->udf, (uint64_t)parent, n, &st) == 0) {
            seen(v, st.st_ino);
            r = udf_entry(env, n, &st);
        }
    }
    free(n);
    return r;
}

/* Where symbolic link INO points (UTF-8 bytes), or null. */
EXPORT jbyteArray JNICALL Java_net_cdrecord_udf26_Udf_readlink(JNIEnv *env, jclass cls, jlong h, jlong ino, jint dummy)
{
    (void)cls, (void)dummy;
    GONE(h, NULL);
    char b[4096];
    int r = V(h)->udf ? udf_fs_readlink(V(h)->udf, (uint64_t)ino, b, sizeof(b))
                      : udf_iso_readlink(V(h)->iso, (uint64_t)ino, b, sizeof(b));
    if (r < 0)
        return NULL;
    b[sizeof(b) - 1] = 0;
    return bytes_of(env, b);
}

EXPORT jint JNICALL Java_net_cdrecord_udf26_Udf_open(JNIEnv *env, jclass cls, jlong h, jlong ino)
{
    (void)env, (void)cls;
    return V(h)->udf ? udf_fs_open(V(h)->udf, (uint64_t)ino, false) : 0;
}

EXPORT jint JNICALL Java_net_cdrecord_udf26_Udf_release(JNIEnv *env, jclass cls, jlong h, jlong ino)
{
    (void)env, (void)cls;
    return V(h)->udf ? udf_fs_release(V(h)->udf, (uint64_t)ino) : 0;
}

/* LEN bytes of file INO from OFF into BUF; bytes read or -errno. */
EXPORT jint JNICALL Java_net_cdrecord_udf26_Udf_read(JNIEnv *env, jclass cls, jlong h, jlong ino, jbyteArray buf,
                                                    jlong off, jint len)
{
    (void)cls;
    GONE(h, -ENODEV);
    void *b = malloc(len > 0 ? (size_t)len : 1);
    if (!b)
        return -ENOMEM;
    ssize_t n = V(h)->udf ? udf_fs_read(V(h)->udf, (uint64_t)ino, b, (size_t)len, (off_t)off)
                          : udf_iso_read(V(h)->iso, (uint64_t)ino, b, (size_t)len, (uint64_t)off);
    if (n > 0)
        (*env)->SetByteArrayRegion(env, buf, 0, (jsize)n, b);
    free(b);
    return (jint)n;
}

/* { block size, blocks, free blocks } of the volume. */
EXPORT jlongArray JNICALL Java_net_cdrecord_udf26_Udf_statfs(JNIEnv *env, jclass cls, jlong h)
{
    (void)cls;
    GONE(h, NULL);
    jlong r[3];
    if (V(h)->udf) {
        struct statvfs s;
        if (udf_fs_statfs(V(h)->udf, &s))
            return NULL;
        r[0] = (jlong)s.f_frsize, r[1] = (jlong)s.f_blocks, r[2] = (jlong)s.f_bavail;
    } else {
        r[0] = 2048, r[1] = (jlong)udf_iso_blocks(V(h)->iso), r[2] = 0;
    }
    jlongArray a = (*env)->NewLongArray(env, 3);
    (*env)->SetLongArrayRegion(env, a, 0, 3, r);
    return a;
}

EXPORT jstring JNICALL Java_net_cdrecord_udf26_Udf_error(JNIEnv *env, jclass cls, jint err)
{
    (void)cls;
    return (*env)->NewStringUTF(env, strerror(err < 0 ? -err : err));
}

/* --- writing (UDF only) --- */

/* What the volume is doing, as udf26top shows it: "key value" lines (udf_fs_monitor, which
 * never waits for the drive). Not while it is being unmounted: the caller stops asking first. */
EXPORT jstring JNICALL Java_net_cdrecord_udf26_Udf_monitor(JNIEnv *env, jclass cls, jlong h)
{
    (void)cls;
    vol_t *v = V(h);
    GONE(h, NULL);
    if (!v->udf)
        return NULL;
    char buf[4096];
    buf[0] = 0;
    udf_fs_monitor(v->udf, buf, sizeof(buf));
    return (*env)->NewStringUTF(env, buf);
}

/* A disc written in order whose session can be closed (other systems read it then). */
EXPORT jboolean JNICALL Java_net_cdrecord_udf26_Udf_canClose(JNIEnv *env, jclass cls, jlong h)
{
    (void)env, (void)cls;
    vol_t *v = V(h);
    GONE(h, JNI_FALSE);
    return v->udf && udf_fs_can_close(v->udf);
}

/* Read-only because it was not closed cleanly: Udf.repair makes it writable again. */
EXPORT jboolean JNICALL Java_net_cdrecord_udf26_Udf_needsRepair(JNIEnv *env, jclass cls, jlong h)
{
    (void)env, (void)cls;
    vol_t *v = V(h);
    GONE(h, JNI_FALSE);
    return v->udf && udf_fs_unclean(v->udf);
}

/* Close that session at the next unmount. */
EXPORT void JNICALL Java_net_cdrecord_udf26_Udf_closeAtUnmount(JNIEnv *env, jclass cls, jlong h, jboolean on)
{
    (void)env, (void)cls;
    vol_t *v = V(h);
    GONE(h, );
    if (v->udf)
        udf_fs_close_at_unmount(v->udf, on);
}

EXPORT jboolean JNICALL Java_net_cdrecord_udf26_Udf_writable(JNIEnv *env, jclass cls, jlong h)
{
    (void)env, (void)cls;
    return V(h)->udf && udf_fs_writable(V(h)->udf);
}

/* A new directory (DIR true) or empty file NAME in PARENT, as entry() writes it; null: failed. */
EXPORT jbyteArray JNICALL Java_net_cdrecord_udf26_Udf_create(JNIEnv *env, jclass cls, jlong h, jlong parent,
                                                            jbyteArray name, jboolean dir)
{
    (void)cls;
    if (!V(h)->udf)
        return NULL;
    char *n = utf8_of(env, name);
    if (!n)
        return NULL;
    udf_stat_t st;
    /* no context: the owner is written as "unspecified", so that every system reads the file */
    int err = dir ? udf_fs_mkdir(V(h)->udf, NULL, (uint64_t)parent, n, 0755, &st)
                  : udf_fs_mknod(V(h)->udf, NULL, (uint64_t)parent, n, S_IFREG | 0644, &st);
    jbyteArray r = NULL;
    if (err) {
        fprintf(stderr, "udf: cannot create %s: %s\n", n, strerror(-err));
    } else {
        seen(V(h), st.st_ino), r = udf_entry(env, n, &st);
    }
    free(n);
    return r;
}

/* A symbolic link NAME in PARENT pointing at TARGET (a file or a folder, there or not). */
EXPORT jbyteArray JNICALL Java_net_cdrecord_udf26_Udf_symlink(JNIEnv *env, jclass cls, jlong h, jlong parent,
                                                             jbyteArray name, jbyteArray target)
{
    (void)cls;
    if (!V(h)->udf)
        return NULL;
    char *n = utf8_of(env, name), *t = utf8_of(env, target);
    jbyteArray r = NULL;
    udf_stat_t st;
    int err = n && t ? udf_fs_symlink(V(h)->udf, NULL, (uint64_t)parent, n, t, &st) : -ENOMEM;
    if (err)
        fprintf(stderr, "udf: cannot link %s -> %s: %s\n", n ? n : "?", t ? t : "?", strerror(-err));
    else
        seen(V(h), st.st_ino), r = udf_entry(env, n, &st);
    free(n);
    free(t);
    return r;
}

/* A second name NEWNAME in NEWPARENT for file INO (a hard link). */
EXPORT jbyteArray JNICALL Java_net_cdrecord_udf26_Udf_link(JNIEnv *env, jclass cls, jlong h, jlong ino,
                                                          jlong newparent, jbyteArray newname)
{
    (void)cls;
    if (!V(h)->udf)
        return NULL;
    char *n = utf8_of(env, newname);
    if (!n)
        return NULL;
    udf_stat_t st;
    jbyteArray r = NULL;
    int err = udf_fs_link(V(h)->udf, (uint64_t)ino, (uint64_t)newparent, n, &st);
    if (err)
        fprintf(stderr, "udf: cannot link %s: %s\n", n, strerror(-err));
    else
        seen(V(h), st.st_ino), r = udf_entry(env, n, &st);
    free(n);
    return r;
}

/* LEN bytes of BUF into file INO at OFF; bytes written or -errno. */
EXPORT jint JNICALL Java_net_cdrecord_udf26_Udf_write(JNIEnv *env, jclass cls, jlong h, jlong ino, jbyteArray buf,
                                                     jlong off, jint len)
{
    (void)cls;
    if (!V(h)->udf)
        return -EROFS;
    jbyte *b = (*env)->GetByteArrayElements(env, buf, NULL);
    if (!b)
        return -ENOMEM;
    ssize_t n = udf_fs_write(V(h)->udf, (uint64_t)ino, b, (size_t)len, (off_t)off);
    (*env)->ReleaseByteArrayElements(env, buf, b, JNI_ABORT);
    return (jint)n;
}

/* Removes NAME from PARENT: a file, or (DIR) an empty directory. */
EXPORT jint JNICALL Java_net_cdrecord_udf26_Udf_remove(JNIEnv *env, jclass cls, jlong h, jlong parent,
                                                      jbyteArray name, jboolean dir)
{
    (void)cls;
    if (!V(h)->udf)
        return -EROFS;
    char *n = utf8_of(env, name);
    if (!n)
        return -ENOMEM;
    int err = dir ? udf_fs_rmdir(V(h)->udf, (uint64_t)parent, n) : udf_fs_unlink(V(h)->udf, (uint64_t)parent, n);
    free(n);
    return err;
}

EXPORT jint JNICALL Java_net_cdrecord_udf26_Udf_rename(JNIEnv *env, jclass cls, jlong h, jlong parent,
                                                      jbyteArray name, jlong newparent, jbyteArray newname)
{
    (void)cls;
    if (!V(h)->udf)
        return -EROFS;
    char *n = utf8_of(env, name), *nn = utf8_of(env, newname);
    int err = n && nn ? udf_fs_rename(V(h)->udf, (uint64_t)parent, n, (uint64_t)newparent, nn, 0) : -ENOMEM;
    free(n);
    free(nn);
    return err;
}

EXPORT jint JNICALL Java_net_cdrecord_udf26_Udf_sync(JNIEnv *env, jclass cls, jlong h)
{
    (void)env, (void)cls;
    return V(h)->udf ? udf_fs_sync(V(h)->udf) : 0;
}
