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
#include <jni.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "udf_fs.h"
#include "udf_usbhost.h"

#define TAG "udf26-engine"

static JavaVM *vm;
static jobject drive;           /* global reference: the UsbDrive in use */
static jmethodID scsi_method;

/* --- the engine's stderr, to the log --- */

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
        dup2(p[1], STDERR_FILENO);
        close(p[1]);
        if (pthread_create(&t, NULL, log_pump, (void *)(intptr_t)p[0]) == 0)
            pthread_detach(t);
    }
    return JNI_VERSION_1_6;
}

/* --- SCSI commands, to Java --- */

static JNIEnv *env_of_thread(bool *attached)
{
    JNIEnv *env = NULL;
    *attached = false;
    if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) == JNI_OK)
        return env;
    if ((*vm)->AttachCurrentThread(vm, &env, NULL) != JNI_OK)
        return NULL;
    *attached = true;
    return env;
}

static int to_java(void *ctx, const uint8_t *cdb, unsigned cdb_len, int dir, void *buf, size_t len,
                   unsigned timeout_ms, uint8_t sense[3])
{
    (void)ctx;
    bool attached;
    JNIEnv *env = env_of_thread(&attached);
    if (!env || !drive) {
        __android_log_print(ANDROID_LOG_WARN, TAG, "command %02Xh: no %s", cdb[0], env ? "drive" : "JNI thread");
        return -ENODEV;
    }
    int r = -ENOMEM;
    jbyteArray c = (*env)->NewByteArray(env, (jsize)cdb_len);
    jbyteArray d = (*env)->NewByteArray(env, (jsize)len);
    jbyteArray s = (*env)->NewByteArray(env, 3);
    if (c && d && s) {
        (*env)->SetByteArrayRegion(env, c, 0, (jsize)cdb_len, (const jbyte *)cdb);
        if (dir == 2 && len)
            (*env)->SetByteArrayRegion(env, d, 0, (jsize)len, (const jbyte *)buf);
        r = (*env)->CallIntMethod(env, drive, scsi_method, c, d, (jint)len, (jint)dir, (jint)timeout_ms, s);
        if ((*env)->ExceptionCheck(env)) {
            (*env)->ExceptionDescribe(env);
            (*env)->ExceptionClear(env);
            r = -EIO;
        }
        if (r == 0 && dir == 1 && len)
            (*env)->GetByteArrayRegion(env, d, 0, (jsize)len, (jbyte *)buf);
        if (r == -EIO && sense)
            (*env)->GetByteArrayRegion(env, s, 0, 3, (jbyte *)sense);
    }
    if (c) (*env)->DeleteLocalRef(env, c);
    if (d) (*env)->DeleteLocalRef(env, d);
    if (s) (*env)->DeleteLocalRef(env, s);
    if (attached)
        (*vm)->DetachCurrentThread(vm);
    return r;
}

/* --- the file system --- */

#define FS(h) ((udf_fs_t *)(intptr_t)(h))

__attribute__((visibility("default"))) JNIEXPORT jlong JNICALL Java_net_cdrecord_udf26_Udf_mount(JNIEnv *env, jclass cls, jobject usb, jboolean ro)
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
    udf_fs_options_t o;
    memset(&o, 0, sizeof(o));
    o.read_only = ro;
    o.uid = getuid();
    o.gid = getgid();
    udf_fs_t *fs = NULL;
    int err = udf_fs_mount(UDF_USBHOST_PATH, &o, &fs);
    return err ? err : (jlong)(intptr_t)fs;
}

__attribute__((visibility("default"))) JNIEXPORT jint JNICALL Java_net_cdrecord_udf26_Udf_unmount(JNIEnv *env, jclass cls, jlong h)
{
    (void)cls;
    int err = udf_fs_unmount(FS(h));
    udf_usbhost_set(NULL, NULL);
    if (drive) {
        (*env)->DeleteGlobalRef(env, drive);
        drive = NULL;
    }
    return err;
}

/* An entry for Java: name, inode, mode (octal), size, mtime, tab-separated. */
static jstring entry(JNIEnv *env, const char *name, const udf_stat_t *st)
{
    char b[1024];
    snprintf(b, sizeof(b), "%s\t%llu\t%o\t%lld\t%lld", name, (unsigned long long)st->st_ino,
             (unsigned)st->st_mode, (long long)st->st_size, (long long)UDF_ST_TIME(st, m).tv_sec);
    return (*env)->NewStringUTF(env, b);
}

typedef struct {
    JNIEnv *env;
    jobjectArray out;
    jsize n, cap;
} list_t;

static int fill(void *ctx, const char *name, const udf_stat_t *st, off_t next)
{
    (void)next;
    list_t *l = ctx;
    if (!strcmp(name, ".") || !strcmp(name, ".."))
        return 0;
    if (l->n == l->cap)
        return 1;
    jstring s = entry(l->env, name, st);
    (*l->env)->SetObjectArrayElement(l->env, l->out, l->n++, s);
    (*l->env)->DeleteLocalRef(l->env, s);
    return 0;
}

/* The entries of directory INO (null: error), each as entry() writes it. */
__attribute__((visibility("default"))) JNIEXPORT jobjectArray JNICALL Java_net_cdrecord_udf26_Udf_list(JNIEnv *env, jclass cls, jlong h, jlong ino)
{
    (void)cls;
    jclass str = (*env)->FindClass(env, "java/lang/String");
    udf_stat_t st;
    if (udf_fs_getattr(FS(h), (uint64_t)ino, &st))
        return NULL;
    /* entries counted first: an upper bound from the directory's own link count is not reliable */
    jsize cap = 4096;
    list_t l = { env, (*env)->NewObjectArray(env, cap, str, NULL), 0, cap };
    if (!l.out)
        return NULL;
    if (udf_fs_readdir(FS(h), (uint64_t)ino, 0, fill, &l) < 0)
        return NULL;
    jobjectArray out = (*env)->NewObjectArray(env, l.n, str, NULL);
    for (jsize i = 0; i < l.n; i++) {
        jobject o = (*env)->GetObjectArrayElement(env, l.out, i);
        (*env)->SetObjectArrayElement(env, out, i, o);
        (*env)->DeleteLocalRef(env, o);
    }
    return out;
}

/* NAME in directory PARENT, as entry() writes it (null: not there). */
__attribute__((visibility("default"))) JNIEXPORT jstring JNICALL Java_net_cdrecord_udf26_Udf_lookup(JNIEnv *env, jclass cls, jlong h, jlong parent,
                                                             jstring name)
{
    (void)cls;
    const char *n = (*env)->GetStringUTFChars(env, name, NULL);
    udf_stat_t st;
    int err = udf_fs_lookup(FS(h), (uint64_t)parent, n, &st);
    jstring r = err ? NULL : entry(env, n, &st);
    (*env)->ReleaseStringUTFChars(env, name, n);
    return r;
}

__attribute__((visibility("default"))) JNIEXPORT jint JNICALL Java_net_cdrecord_udf26_Udf_open(JNIEnv *env, jclass cls, jlong h, jlong ino)
{
    (void)env, (void)cls;
    return udf_fs_open(FS(h), (uint64_t)ino, false);
}

__attribute__((visibility("default"))) JNIEXPORT jint JNICALL Java_net_cdrecord_udf26_Udf_release(JNIEnv *env, jclass cls, jlong h, jlong ino)
{
    (void)env, (void)cls;
    return udf_fs_release(FS(h), (uint64_t)ino);
}

/* LEN bytes of file INO from OFF into BUF; bytes read or -errno. */
__attribute__((visibility("default"))) JNIEXPORT jint JNICALL Java_net_cdrecord_udf26_Udf_read(JNIEnv *env, jclass cls, jlong h, jlong ino,
                                                        jbyteArray buf, jlong off, jint len)
{
    (void)cls;
    void *b = malloc(len > 0 ? (size_t)len : 1);
    if (!b)
        return -ENOMEM;
    ssize_t n = udf_fs_read(FS(h), (uint64_t)ino, b, (size_t)len, (off_t)off);
    if (n > 0)
        (*env)->SetByteArrayRegion(env, buf, 0, (jsize)n, b);
    free(b);
    return (jint)n;
}

/* { block size, blocks, free blocks } of the volume. */
__attribute__((visibility("default"))) JNIEXPORT jlongArray JNICALL Java_net_cdrecord_udf26_Udf_statfs(JNIEnv *env, jclass cls, jlong h)
{
    (void)cls;
    struct statvfs s;
    if (udf_fs_statfs(FS(h), &s))
        return NULL;
    jlong v[3] = { (jlong)s.f_frsize, (jlong)s.f_blocks, (jlong)s.f_bavail };
    jlongArray a = (*env)->NewLongArray(env, 3);
    (*env)->SetLongArrayRegion(env, a, 0, 3, v);
    return a;
}

__attribute__((visibility("default"))) JNIEXPORT jstring JNICALL Java_net_cdrecord_udf26_Udf_error(JNIEnv *env, jclass cls, jint err)
{
    (void)cls;
    return (*env)->NewStringUTF(env, strerror(err < 0 ? -err : err));
}

/* --- writing --- */

static udf_fs_ctx_t ctx_of_app(void)
{
    udf_fs_ctx_t c = { getuid(), getgid(), 022 };
    return c;
}

/* A new directory (DIR true) or empty file NAME in PARENT, as entry() writes it; null: failed. */
__attribute__((visibility("default"))) JNIEXPORT jstring JNICALL
Java_net_cdrecord_udf26_Udf_create(JNIEnv *env, jclass cls, jlong h, jlong parent, jstring name, jboolean dir)
{
    (void)cls;
    const char *n = (*env)->GetStringUTFChars(env, name, NULL);
    udf_fs_ctx_t c = ctx_of_app();
    udf_stat_t st;
    int err = dir ? udf_fs_mkdir(FS(h), &c, (uint64_t)parent, n, 0755, &st)
                  : udf_fs_mknod(FS(h), &c, (uint64_t)parent, n, S_IFREG | 0644, &st);
    jstring r = err ? NULL : entry(env, n, &st);
    if (err)
        fprintf(stderr, "udf: cannot create %s: %s\n", n, strerror(-err));
    (*env)->ReleaseStringUTFChars(env, name, n);
    return r;
}

/* LEN bytes of BUF into file INO at OFF; bytes written or -errno. */
__attribute__((visibility("default"))) JNIEXPORT jint JNICALL
Java_net_cdrecord_udf26_Udf_write(JNIEnv *env, jclass cls, jlong h, jlong ino, jbyteArray buf, jlong off, jint len)
{
    (void)cls;
    jbyte *b = (*env)->GetByteArrayElements(env, buf, NULL);
    if (!b)
        return -ENOMEM;
    ssize_t n = udf_fs_write(FS(h), (uint64_t)ino, b, (size_t)len, (off_t)off);
    (*env)->ReleaseByteArrayElements(env, buf, b, JNI_ABORT);
    return (jint)n;
}

__attribute__((visibility("default"))) JNIEXPORT jint JNICALL
Java_net_cdrecord_udf26_Udf_unlink(JNIEnv *env, jclass cls, jlong h, jlong parent, jstring name)
{
    (void)cls;
    const char *n = (*env)->GetStringUTFChars(env, name, NULL);
    int err = udf_fs_unlink(FS(h), (uint64_t)parent, n);
    (*env)->ReleaseStringUTFChars(env, name, n);
    return err;
}

__attribute__((visibility("default"))) JNIEXPORT jint JNICALL
Java_net_cdrecord_udf26_Udf_sync(JNIEnv *env, jclass cls, jlong h)
{
    (void)env, (void)cls;
    return udf_fs_sync(FS(h));
}

__attribute__((visibility("default"))) JNIEXPORT jboolean JNICALL
Java_net_cdrecord_udf26_Udf_writable(JNIEnv *env, jclass cls, jlong h)
{
    (void)env, (void)cls;
    return udf_fs_writable(FS(h));
}
