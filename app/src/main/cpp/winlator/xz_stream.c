// SPDX-License-Identifier: GPL-3.0-or-later
#include <jni.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <xz.h>

struct decoder {
    struct xz_dec *xz;
    struct xz_buf buf;
    uint8_t input[65536], output[65536];
    bool finished;
};

static void init_crc(void)
{
    xz_crc32_init();
    xz_crc64_init();
}

JNIEXPORT jlong JNICALL
Java_com_winlator_cmod_core_XzInputStream_create(JNIEnv *env, jclass type)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, init_crc);
    struct decoder *d = calloc(1, sizeof(*d));
    if (!d) return 0;
    d->xz = xz_dec_init(XZ_DYNALLOC, 64U << 20);
    if (!d->xz) {
        free(d);
        return 0;
    }
    d->buf.in = d->input;
    d->buf.out = d->output;
    return (jlong)(intptr_t)d;
}

// Positive counts are decoded bytes, zero requests input and -1 is a
// verified end of stream. Reject corrupt data and concatenated archives.
JNIEXPORT jint JNICALL
Java_com_winlator_cmod_core_XzInputStream_decode(JNIEnv *env, jclass type, jlong handle,
                                                jbyteArray bytes, jint count)
{
    struct decoder *d = (struct decoder *)(intptr_t)handle;
    if (d->finished) return -1;
    struct xz_buf *b = &d->buf;
    jsize capacity = (*env)->GetArrayLength(env, bytes);
    if (capacity <= 0 || (size_t)capacity > sizeof(d->output) || count < 0 || count > capacity)
        return -2;
    if (count) {
        if (b->in_pos != b->in_size) return -2;
        (*env)->GetByteArrayRegion(env, bytes, 0, count, (jbyte *)d->input);
        if ((*env)->ExceptionCheck(env)) return -2;
        b->in_pos = 0;
        b->in_size = (size_t)count;
    }
    b->out_pos = 0;
    b->out_size = (size_t)capacity;
    enum xz_ret status = xz_dec_run(d->xz, b);
    if (status == XZ_STREAM_END && b->in_pos == b->in_size) {
        d->finished = true;
        if (!b->out_pos) return -1;
    } else if (status != XZ_OK) {
        return -2;
    }
    if (b->out_pos)
        (*env)->SetByteArrayRegion(env, bytes, 0, (jsize)b->out_pos, (jbyte *)d->output);
    return (jint)b->out_pos;
}

JNIEXPORT void JNICALL
Java_com_winlator_cmod_core_XzInputStream_destroy(JNIEnv *env, jclass type, jlong handle)
{
    struct decoder *d = (struct decoder *)(intptr_t)handle;
    xz_dec_end(d->xz);
    free(d);
}
