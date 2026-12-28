/*
 * Copyright (C) 2024-2026 WinlatorXR
 *
 * This file is part of WinlatorXR.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

/*
 * Direct transport receiver: listens for tools/wxr_bridge in the Wine process,
 * keeps the eye buffers and the latest frame it sends (see direct.h), and turns
 * them into a projection layer on the render thread.
 */

#include "direct.h"
#include "direct_app.h"
#include "framebuffer.h"
#include "math.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <android/hardware_buffer.h>
#include <android/log.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "WxrDirect", __VA_ARGS__)

#define MAX_BUFFERS (WXR_DIRECT_MAX_SLOTS * WXR_DIRECT_MAX_LAYERS)
#define FRAME_TIMEOUT_MS 5000  /* no frame for this long and the caller's own layer returns */
#define LISTEN_RETRY_MS 125
#define LISTEN_MAX_RETRY_MS 2000

/* Socket ownership ends on release or reconnect. Only the render thread
 * can dispose of an EGL import, so those go into a separate retire list. */
static struct buffer {
    uint32_t slot, layer;
    uint32_t width, height, stride;
    bool upload, cached, handback;
    int read_fence;  /* last GLES use of this hardware buffer, -1 idle, -2 failed */
    AHardwareBuffer* buffer;
    EGLImageKHR image;
    GLuint texture, fbo;
} g_buffers[MAX_BUFFERS], g_retired[MAX_BUFFERS];
static int g_buffer_count, g_retired_count;
static uint8_t* g_pixels;
static size_t g_pixel_capacity;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_connection = -1;
static bool g_rejected;
static unsigned g_recovery_ms = FRAME_TIMEOUT_MS;
static struct wxr_direct_frame g_frame;
static int g_frame_fds[WXR_DIRECT_MAX_FDS];
static int g_frame_fd_count;
static bool g_has_frame;
static double g_frame_time, g_rate_start, g_unshown_since, g_last_attempt;
static float g_fps;
static int g_rate_frames;

/* The swapchain copies can be resubmitted until a newer frame replaces them. */
static struct wxr_direct_frame g_shown;
static bool g_shown_valid, g_displayed;

static XrSpace (*g_resolve_space)(uint64_t);

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1000000.0;
}

static void drop_frame_locked(void)
{
    for (int i = 0; i < g_frame_fd_count; i++) close(g_frame_fds[i]);
    g_frame_fd_count = 0;
    g_has_frame = false;
}

static bool uses_layer(const struct wxr_direct_frame* frame, const struct buffer* b)
{
    for (uint32_t v = 0; v < frame->view_count; v++)
        if (frame->views[v].slot == b->slot && frame->views[v].layer == b->layer) return true;
    for (uint32_t q = 0; q < frame->quad_count; q++)
        if (frame->quads[q].slot == b->slot && frame->quads[q].layer == b->layer) return true;
    return false;
}

static void retire_locked(int index)
{
    struct buffer* b = &g_buffers[index];
    if (g_has_frame && uses_layer(&g_frame, b)) drop_frame_locked();
    if (g_shown_valid && uses_layer(&g_shown, b)) g_shown_valid = g_displayed = false;
    if (b->read_fence >= 0) close(b->read_fence);
    /* At most MAX_BUFFERS can have imports: collect_locked drains this
     * list under the same lock before creating any new ones. */
    if (b->fbo) g_retired[g_retired_count++] = *b;
    else AHardwareBuffer_release(b->buffer);
    *b = g_buffers[--g_buffer_count];
}

static void clear_stream_locked(void)
{
    drop_frame_locked();
    g_frame_time = g_rate_start = g_unshown_since = g_last_attempt = 0;
    g_rate_frames = 0;
    g_fps = 0;
    g_shown_valid = g_displayed = false;
}

/* A queued packet alone does not mean the receiver can display it. Wake
 * the listener to retire this stream and make the guest resume preview.
 * Only the listener closes the fd, after removing it under g_lock. */
static void reject_locked(void)
{
    if (g_rejected) return;
    g_rejected = true;
    if (g_connection >= 0) shutdown(g_connection, SHUT_RDWR);
}

static unsigned reset(void)
{
    unsigned delay = 0;
    pthread_mutex_lock(&g_lock);
    g_connection = -1;
    free(g_pixels);
    g_pixels = NULL;
    g_pixel_capacity = 0;
    if (g_rejected) {
        delay = g_recovery_ms;
        if (g_recovery_ms < 4 * FRAME_TIMEOUT_MS) g_recovery_ms *= 2;
        g_rejected = false;
    }
    clear_stream_locked();
    while (g_buffer_count) retire_locked(g_buffer_count - 1);
    pthread_mutex_unlock(&g_lock);
    return delay;
}

static void release_slot(uint32_t slot)
{
    pthread_mutex_lock(&g_lock);
    for (int i = g_buffer_count - 1; i >= 0; i--)
        if (g_buffers[i].slot == slot) retire_locked(i);
    if (!g_buffer_count) clear_stream_locked();
    pthread_mutex_unlock(&g_lock);
}

static bool add_buffer(const struct wxr_direct_buffer* msg, AHardwareBuffer* buffer, bool handback)
{
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_buffer_count; i++) {
        if (g_buffers[i].slot != msg->slot || g_buffers[i].layer != msg->layer) continue;
        retire_locked(i);  /* a fresh buffer after reconnect */
        break;
    }
    bool ok = g_buffer_count < MAX_BUFFERS;
    if (ok) {
        struct buffer* b = &g_buffers[g_buffer_count++];
        *b = (struct buffer){ .slot = msg->slot, .layer = msg->layer, .buffer = buffer,
                             .width = msg->width, .height = msg->height, .read_fence = -1,
                             .upload = msg->header.type == WXR_DIRECT_UPLOAD_BUFFER, .handback = handback };
    }
    pthread_mutex_unlock(&g_lock);
    return ok;
}

static bool wait_fd(int fd, int timeout)
{
    struct pollfd p = { fd, POLLIN, 0 };
    bool ready = poll(&p, 1, timeout) == 1 && (p.revents & POLLIN);
    close(fd);
    return ready;
}

/* A writer can immediately supersede a pending frame, even when XR
 * is paused. If GLES already read the layer, wait only for its copy. */
static bool acquire_layer(const struct wxr_direct_access* msg)
{
    int fence = -1;
    bool found = false;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_buffer_count; i++) {
        struct buffer* b = &g_buffers[i];
        if (b->slot != msg->slot || b->layer != msg->layer) continue;
        if (g_has_frame && uses_layer(&g_frame, b)) drop_frame_locked();
        b->cached = false;
        fence = b->read_fence;
        b->read_fence = -1;
        found = true;
        break;
    }
    pthread_mutex_unlock(&g_lock);
    return found && (fence == -1 || (fence >= 0 && wait_fd(fence, 25)));
}

static void on_frame(const struct wxr_direct_frame* msg, const int* fds, int fd_count)
{
    pthread_mutex_lock(&g_lock);
    double now = now_ms();
    if (now - g_frame_time >= FRAME_TIMEOUT_MS) clear_stream_locked();
    else drop_frame_locked();
    g_frame = *msg;
    memcpy(g_frame_fds, fds, sizeof(int) * fd_count);
    g_frame_fd_count = fd_count;
    g_has_frame = true;
    g_frame_time = now;
    g_rate_frames++;
    if (g_frame_time - g_rate_start >= 1000.0) {
        if (g_rate_start > 0) g_fps = (float)(g_rate_frames * 1000.0 / (g_frame_time - g_rate_start));
        g_rate_frames = 0;
        g_rate_start = g_frame_time;
    }
    pthread_mutex_unlock(&g_lock);
}

static void serve(int conn)
{
    union {
        struct wxr_direct_header header;
        struct wxr_direct_hello hello;
        struct wxr_direct_buffer buffer;
        struct wxr_direct_access access;
        struct wxr_direct_frame frame;
    } msg;
    char control[CMSG_SPACE(sizeof(int) * WXR_DIRECT_MAX_FDS)];
    uint32_t version = 0;

    pthread_mutex_lock(&g_lock);
    g_connection = conn;
    pthread_mutex_unlock(&g_lock);
    for (;;) {
        struct iovec iov = { &msg, sizeof(msg) };
        struct msghdr hdr = { 0 };
        int fds[WXR_DIRECT_MAX_FDS], fd_count = 0;
        ssize_t size;

        hdr.msg_iov = &iov;
        hdr.msg_iovlen = 1;
        hdr.msg_control = control;
        hdr.msg_controllen = sizeof(control);
        size = recvmsg(conn, &hdr, MSG_CMSG_CLOEXEC);
        if (size < 0) {
            if (errno == EINTR) continue;
            LOG("Direct receive failed: %s", strerror(errno));
            return;
        }
        if (!size && !hdr.msg_controllen) return;

        for (struct cmsghdr* c = CMSG_FIRSTHDR(&hdr); c; c = CMSG_NXTHDR(&hdr, c)) {
            if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
            int n = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
            for (int i = 0; i < n; i++) {
                int fd;
                memcpy(&fd, CMSG_DATA(c) + i * sizeof(int), sizeof(int));
                if (fd_count < WXR_DIRECT_MAX_FDS) fds[fd_count++] = fd;
                else close(fd);
            }
        }

        if ((hdr.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) || size < (ssize_t)sizeof(msg.header) ||
            msg.header.size != (uint32_t)size || (!version && msg.header.type != WXR_DIRECT_HELLO) ||
            (version == 2 && msg.header.type > WXR_DIRECT_FRAME) ||
            (fd_count && msg.header.type != WXR_DIRECT_FRAME)) goto invalid;

        switch (msg.header.type) {
        case WXR_DIRECT_HELLO:
            if (version || size != sizeof(msg.hello)) goto invalid;
            version = msg.hello.version;
            LOG("bridge connected: pid %u, protocol %u", msg.hello.pid, version);
            if (version != 2 && version != WXR_DIRECT_VERSION) goto invalid;
            break;
        case WXR_DIRECT_UPLOAD_BUFFER:
        case WXR_DIRECT_BUFFER: {
            AHardwareBuffer* buffer = NULL;
            AHardwareBuffer_Desc desc;
            if (size != sizeof(msg.buffer) || msg.buffer.layer >= WXR_DIRECT_MAX_LAYERS ||
                !msg.buffer.width || !msg.buffer.height || msg.buffer.width > WXR_DIRECT_MAX_DIMENSION ||
                msg.buffer.height > WXR_DIRECT_MAX_DIMENSION)
                goto invalid;
            struct pollfd p = { conn, POLLIN, 0 };
            int result;
            do result = poll(&p, 1, FRAME_TIMEOUT_MS); while (result < 0 && errno == EINTR);
            if (result < 0 || (p.revents & (POLLHUP | POLLERR | POLLNVAL))) return;
            if (!result) {
                LOG("slot %u layer %u: hardware buffer transfer timed out", msg.buffer.slot, msg.buffer.layer);
                goto unavailable;
            }
            result = AHardwareBuffer_recvHandleFromUnixSocket(conn, &buffer);
            if (result || !buffer) {
                if (buffer) AHardwareBuffer_release(buffer);
                LOG("slot %u layer %u: missing hardware buffer, receive status %d",
                    msg.buffer.slot, msg.buffer.layer, result);
                goto unavailable;
            }
            AHardwareBuffer_describe(buffer, &desc);
            if (desc.width != msg.buffer.width || desc.height != msg.buffer.height ||
                !add_buffer(&msg.buffer, buffer, version >= 3)) {
                LOG("slot %u layer %u: cannot register %ux%u hardware buffer, expected %ux%u",
                    msg.buffer.slot, msg.buffer.layer, desc.width, desc.height, msg.buffer.width, msg.buffer.height);
                AHardwareBuffer_release(buffer);
                goto unavailable;
            }
            break;
        }
        case WXR_DIRECT_ACQUIRE: {
            if (size != sizeof(msg.access)) goto invalid;
            uint8_t ready = acquire_layer(&msg.access);
            if (send(conn, &ready, 1, MSG_NOSIGNAL | MSG_DONTWAIT) != 1 || !ready) return;
            break;
        }
        case WXR_DIRECT_RELEASE:
            if (size != sizeof(msg.access)) goto invalid;
            release_slot(msg.access.slot);
            break;
        case WXR_DIRECT_READY_FRAME:
        case WXR_DIRECT_FRAME:
            if (size != sizeof(msg.frame) || msg.frame.view_count > WXR_DIRECT_MAX_VIEWS ||
                msg.frame.quad_count > WXR_DIRECT_MAX_QUADS) goto invalid;
            on_frame(&msg.frame, fds, fd_count);  /* transfers fd ownership */
            break;
        default:
            goto invalid;
        }
        continue;

unavailable:
        pthread_mutex_lock(&g_lock);
        reject_locked();
        pthread_mutex_unlock(&g_lock);
        return;

invalid:
        LOG("malformed Direct message (%zd bytes), dropping connection", size);
        for (int i = 0; i < fd_count; i++) close(fds[i]);
        return;
    }
}

static void* listen_thread(void* unused)
{
    struct sockaddr_un addr = { 0 };
    socklen_t length = offsetof(struct sockaddr_un, sun_path) + 1 + strlen(WXR_DIRECT_SOCKET);
    unsigned retry = LISTEN_RETRY_MS;

    (void)unused;
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path + 1, WXR_DIRECT_SOCKET, strlen(WXR_DIRECT_SOCKET));  /* sun_path[0] = 0: abstract */
    for (;;) {
        int server = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
        unsigned cooldown = 0;
        if (server < 0 || bind(server, (struct sockaddr*)&addr, length) || listen(server, 1)) {
            LOG("cannot listen on @%s: %s, retrying in %u ms", WXR_DIRECT_SOCKET, strerror(errno), retry);
        } else {
            LOG("listening on @%s", WXR_DIRECT_SOCKET);
            while (!cooldown) {
                int conn = accept4(server, NULL, NULL, SOCK_CLOEXEC);
                if (conn < 0) {
                    if (errno == EINTR) continue;
                    LOG("Direct accept failed: %s, retrying in %u ms", strerror(errno), retry);
                    break;
                }
                retry = LISTEN_RETRY_MS;
                serve(conn);
                cooldown = reset();
                close(conn);
                LOG("bridge disconnected");
            }
        }
        if (server >= 0) close(server);
        /* Keep the socket unavailable long enough for preview to take
         * over. Repeated import failures back off until a layer works. */
        if (cooldown) LOG("Direct display unavailable, retrying in %u ms", cooldown);
        unsigned ms = cooldown ? cooldown : retry;
        struct timespec remaining = { ms / 1000, (long)(ms % 1000) * 1000000 };
        while (nanosleep(&remaining, &remaining) && errno == EINTR) {}
        if (!cooldown && retry < LISTEN_MAX_RETRY_MS) retry *= 2;
    }
    return NULL;
}

void XrDirectStart(void)
{
    static bool started;
    pthread_t thread;

    pthread_mutex_lock(&g_lock);
    if (!started) {
        int result = pthread_create(&thread, NULL, listen_thread, NULL);
        if (!result) {
            pthread_detach(thread);
            started = true;
        } else LOG("cannot start Direct listener: %s", strerror(result));
    }
    pthread_mutex_unlock(&g_lock);
}

void XrDirectSetSpaceResolver(XrSpace (*resolve)(uint64_t id))
{
    g_resolve_space = resolve;
}

/* ------------------------------------------------------------ render thread */

static PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC p_eglGetNativeClientBufferANDROID;
static PFNEGLCREATEIMAGEKHRPROC p_eglCreateImageKHR;
static PFNEGLDESTROYIMAGEKHRPROC p_eglDestroyImageKHR;
static PFNGLEGLIMAGETARGETTEXTURE2DOESPROC p_glEGLImageTargetTexture2DOES;
static PFNEGLCREATESYNCKHRPROC p_eglCreateSyncKHR;
static PFNEGLWAITSYNCKHRPROC p_eglWaitSyncKHR;
static PFNEGLDESTROYSYNCKHRPROC p_eglDestroySyncKHR;
static PFNEGLDUPNATIVEFENCEFDANDROIDPROC p_eglDupNativeFenceFDANDROID;

/* The eyes as last copied: resubmitted every frame until the game sends the next. */
static struct XrFramebuffer g_eyes[WXR_DIRECT_MAX_VIEWS];
static int g_eye_width, g_eye_height;
static struct XrFramebuffer g_quads[WXR_DIRECT_MAX_QUADS];
static int g_quad_width[WXR_DIRECT_MAX_QUADS], g_quad_height[WXR_DIRECT_MAX_QUADS];
bool XrDirectOpaqueEyes;
int XrDirectKeyMode;
float XrDirectKeyThreshold;

/* Colour key, kept in step with WindowMaterial.java: alpha 0 where the pixel matches the key.
 * Modes 1-3 match hue (green, blue, pink) with saturation and brightness guards, 4 is black. */
#define KEY_ALPHA_GLSL \
    "float keyAlpha(vec3 c) {\n" \
    "    if (keyMode == 0) return 1.0;\n" \
    "    float v = max(c.r, max(c.g, c.b));\n" \
    "    if (keyMode == 4) return smoothstep(keyThreshold, keyThreshold + 0.04, v);\n" \
    "    float d = v - min(c.r, min(c.g, c.b));\n" \
    "    float s = v > 0.0 ? d / v : 0.0;\n" \
    "    float h = 0.0;\n" \
    "    if (d > 0.0) {\n" \
    "        if (v == c.r) h = mod((c.g - c.b) / d, 6.0);\n" \
    "        else if (v == c.g) h = (c.b - c.r) / d + 2.0;\n" \
    "        else h = (c.r - c.g) / d + 4.0;\n" \
    "    }\n" \
    "    float key = keyMode == 1 ? 2.0 : (keyMode == 2 ? 4.0 : 5.0);\n" \
    "    float dh = abs(h - key) / 6.0;\n" \
    "    dh = min(dh, 1.0 - dh);\n" \
    "    float match = 1.0 - smoothstep(keyThreshold, keyThreshold + 0.03, dh);\n" \
    "    return 1.0 - match * smoothstep(0.2, 0.3, s) * smoothstep(0.1, 0.2, v);\n" \
    "}\n"

static const char* KEY_VS =
    "#version 300 es\n"
    "void main() {\n"
    "    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));\n"
    "    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";

static const char* KEY_FS =
    "#version 300 es\n"
    "precision highp float;\n"
    "uniform highp sampler2D src;\n"
    "uniform ivec4 rect;\n"
    "uniform vec2 size;\n"
    "uniform int keyMode;\n"
    "uniform float keyThreshold;\n"
    "out vec4 color;\n"
    KEY_ALPHA_GLSL
    "void main() {\n"
    "    vec2 st = gl_FragCoord.xy / size;\n"
    /* Same mapping as the blit: the buffer's rows run top-down */
    "    vec2 p = vec2(rect.xy) + vec2(st.x, 1.0 - st.y) * vec2(rect.zw);\n"
    "    vec3 c = texelFetch(src, ivec2(floor(p)), 0).rgb;\n"
    "    color = vec4(c, keyAlpha(c));\n"
    "}\n";

static GLuint g_key_program, g_key_vao;
static GLint g_key_rect, g_key_size, g_key_mode, g_key_threshold;

static GLuint key_shader(GLenum type, const char* source)
{
    GLint ok = 0;
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, NULL);
    glCompileShader(shader);
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(shader, sizeof(log), NULL, log);
        LOG("colour key shader: %s", log);
    }
    return shader;
}

static bool key_program(void)
{
    static bool failed;
    GLint ok = 0;
    if (g_key_program || failed) return g_key_program != 0;
    GLuint vs = key_shader(GL_VERTEX_SHADER, KEY_VS), fs = key_shader(GL_FRAGMENT_SHADER, KEY_FS);
    GLuint program = glCreateProgram();
    glAttachShader(program, vs);
    glAttachShader(program, fs);
    glLinkProgram(program);
    glDeleteShader(vs);
    glDeleteShader(fs);
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (!ok) {
        LOG("colour key program failed to link");
        glDeleteProgram(program);
        failed = true;
        return false;
    }
    g_key_rect = glGetUniformLocation(program, "rect");
    g_key_size = glGetUniformLocation(program, "size");
    g_key_mode = glGetUniformLocation(program, "keyMode");
    g_key_threshold = glGetUniformLocation(program, "keyThreshold");
    glGenVertexArrays(1, &g_key_vao);
    g_key_program = program;
    return true;
}

/* Draws rect of src into the bound target with the colour key applied; leaves GL state as found. */
static void key_copy(int width, int height, struct buffer* src, const int32_t* r)
{
    GLint program, vao, active, texture, viewport[4];
    GLboolean blend = glIsEnabled(GL_BLEND), depth = glIsEnabled(GL_DEPTH_TEST);
    GLboolean cull = glIsEnabled(GL_CULL_FACE), scissor = glIsEnabled(GL_SCISSOR_TEST);
    glGetIntegerv(GL_CURRENT_PROGRAM, &program);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
    glGetIntegerv(GL_VIEWPORT, viewport);

    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_SCISSOR_TEST);
    glViewport(0, 0, width, height);
    glUseProgram(g_key_program);
    glBindVertexArray(g_key_vao);
    glBindTexture(GL_TEXTURE_2D, src->texture);
    /* Only level 0 exists: the default mipmap filter would leave the texture incomplete */
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glUniform4i(g_key_rect, r[0], r[1], r[2], r[3]);
    glUniform2f(g_key_size, (float)width, (float)height);
    glUniform1i(g_key_mode, XrDirectKeyMode);
    glUniform1f(g_key_threshold, XrDirectKeyThreshold);
    glDrawArrays(GL_TRIANGLES, 0, 3);

    glBindTexture(GL_TEXTURE_2D, texture);
    glActiveTexture(active);
    glBindVertexArray(vao);
    glUseProgram(program);
    glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
    if (blend) glEnable(GL_BLEND);
    if (depth) glEnable(GL_DEPTH_TEST);
    if (cull) glEnable(GL_CULL_FACE);
    if (scissor) glEnable(GL_SCISSOR_TEST);
}

static bool load_egl(void)
{
    static bool loaded;
    if (!loaded) {
        p_eglGetNativeClientBufferANDROID = (PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC)eglGetProcAddress("eglGetNativeClientBufferANDROID");
        p_eglCreateImageKHR = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
        p_eglDestroyImageKHR = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
        p_glEGLImageTargetTexture2DOES = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
        p_eglCreateSyncKHR = (PFNEGLCREATESYNCKHRPROC)eglGetProcAddress("eglCreateSyncKHR");
        p_eglWaitSyncKHR = (PFNEGLWAITSYNCKHRPROC)eglGetProcAddress("eglWaitSyncKHR");
        p_eglDestroySyncKHR = (PFNEGLDESTROYSYNCKHRPROC)eglGetProcAddress("eglDestroySyncKHR");
        const char* extensions = eglQueryString(eglGetCurrentDisplay(), EGL_EXTENSIONS);
        p_eglDupNativeFenceFDANDROID = extensions && strstr(extensions, "EGL_ANDROID_native_fence_sync")
            ? (PFNEGLDUPNATIVEFENCEFDANDROIDPROC)eglGetProcAddress("eglDupNativeFenceFDANDROID") : NULL;
        loaded = p_eglGetNativeClientBufferANDROID && p_eglCreateImageKHR && p_eglDestroyImageKHR &&
                 p_glEGLImageTargetTexture2DOES;
        if (!loaded) LOG("EGL hardware buffer entry points unavailable");
    }
    return loaded;
}

static void clear_import(struct buffer* b)
{
    if (b->fbo) glDeleteFramebuffers(1, &b->fbo);
    if (b->texture) glDeleteTextures(1, &b->texture);
    if (b->image) p_eglDestroyImageKHR(eglGetCurrentDisplay(), b->image);
    b->fbo = b->texture = 0;
    b->image = EGL_NO_IMAGE_KHR;
}

static void collect_locked(void)
{
    while (g_retired_count) {
        struct buffer* b = &g_retired[--g_retired_count];
        clear_import(b);
        AHardwareBuffer_release(b->buffer);
    }
}

/* Try the native image first. Some gralloc implementations can map the
 * exact same RGBA buffer but cannot expose it as a GLES framebuffer. */
static bool attach_texture(struct buffer* b)
{
    GLint texture, read;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
    glGenTextures(1, &b->texture);
    glGenFramebuffers(1, &b->fbo);
    if (!b->texture || !b->fbo) return false;
    glBindTexture(GL_TEXTURE_2D, b->texture);
    if (b->image) p_glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, b->image);
    else glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, b->width, b->height);
    glBindTexture(GL_TEXTURE_2D, texture);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, b->fbo);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, b->texture, 0);
    GLenum status = glCheckFramebufferStatus(GL_READ_FRAMEBUFFER);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, read);
    if (status == GL_FRAMEBUFFER_COMPLETE) return true;
    LOG("slot %u layer %u: incomplete framebuffer 0x%x, GL error 0x%x", b->slot, b->layer, status, glGetError());
    return false;
}

static bool prepare_buffer(struct buffer* b)
{
    AHardwareBuffer_Desc desc;
    AHardwareBuffer_describe(b->buffer, &desc);
    if (desc.format != AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM || desc.layers != 1) return false;
    if ((desc.usage & AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE) && load_egl()) {
        static const EGLint attrs[] = { EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE };
        EGLClientBuffer client = p_eglGetNativeClientBufferANDROID(b->buffer);
        if (client) b->image = p_eglCreateImageKHR(eglGetCurrentDisplay(), EGL_NO_CONTEXT,
                                                   EGL_NATIVE_BUFFER_ANDROID, client, attrs);
        if (b->image && attach_texture(b)) return true;
        if (!b->image) LOG("slot %u layer %u: EGL import failed 0x%x", b->slot, b->layer, eglGetError());
        clear_import(b);
    }
    if (desc.stride < b->width || desc.stride > INT32_MAX || !attach_texture(b)) {
        clear_import(b);
        return false;
    }
    b->stride = desc.stride;
    LOG("slot %u layer %u: using mapped RGBA upload", b->slot, b->layer);
    return true;
}

/* Gralloc and GLES can use the same driver connection. Even glGetIntegerv
 * can block while the CPU owns an AHardwareBuffer. Pack the rows into one
 * reusable scratch image and release the lock before entering the driver. */
static bool copy_pixels(struct buffer* b)
{
    const size_t row_bytes = (size_t)b->width * 4;
    const size_t size = row_bytes * b->height;  /* bounded by WXR_DIRECT_MAX_DIMENSION */
    if (size > g_pixel_capacity) {
        uint8_t* next = realloc(g_pixels, size);
        if (!next) return false;
        g_pixels = next;
        g_pixel_capacity = size;
    }
    void* pixels = NULL;
    if (AHardwareBuffer_lock(b->buffer, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, NULL, &pixels)) return false;
    if (pixels) {
        for (uint32_t y = 0; y < b->height; ++y)
            memcpy(g_pixels + y * row_bytes, (uint8_t*)pixels + (size_t)y * b->stride * 4, row_bytes);
    }
    if (AHardwareBuffer_unlock(b->buffer, NULL) || !pixels) return false;
    GLint texture, pbo, alignment, row, skip_x, skip_y;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
    glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &pbo);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &alignment);
    glGetIntegerv(GL_UNPACK_ROW_LENGTH, &row);
    glGetIntegerv(GL_UNPACK_SKIP_PIXELS, &skip_x);
    glGetIntegerv(GL_UNPACK_SKIP_ROWS, &skip_y);
    glBindTexture(GL_TEXTURE_2D, b->texture);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, b->width, b->height, GL_RGBA, GL_UNSIGNED_BYTE, g_pixels);
    GLenum error = glGetError();
    glPixelStorei(GL_UNPACK_SKIP_ROWS, skip_y);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, skip_x);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, row);
    glPixelStorei(GL_UNPACK_ALIGNMENT, alignment);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo);
    glBindTexture(GL_TEXTURE_2D, texture);
    b->cached = error == GL_NO_ERROR;
    return b->cached;
}

/* The buffer for a view, with its texture and read framebuffer made on first use. */
static struct buffer* find_buffer(uint32_t slot, uint32_t layer, const int32_t* rect)
{
    for (int i = g_buffer_count - 1; i >= 0; i--) {
        struct buffer* b = &g_buffers[i];
        if (b->slot != slot || b->layer != layer) continue;
        for (int axis = 0; axis < 2; axis++) {
            int64_t limit = axis ? b->height : b->width;
            int64_t end = (int64_t)rect[axis] + rect[axis + 2];
            if (!rect[axis + 2] || rect[axis] < 0 || rect[axis] > limit || end < 0 || end > limit) return NULL;
        }
        if (!b->fbo && !prepare_buffer(b)) {
            LOG("slot %u layer %u: cannot attach hardware buffer", slot, layer);
            reject_locked();
            return NULL;
        }
        /* CPU uploads remain unchanged until ACQUIRE. GPU layers may
         * change every frame, but two eyes can share a double-wide one. */
        if (!b->upload) b->cached = false;
        return b;
    }
    return NULL;
}

/* Makes the GPU, not this thread, wait for the bridge's copy. Takes the fd. */
static bool gpu_wait(int fd)
{
    const EGLint attrs[] = { EGL_SYNC_NATIVE_FENCE_FD_ANDROID, fd, EGL_NONE };
    EGLDisplay display = eglGetCurrentDisplay();
    if (!p_eglCreateSyncKHR || !p_eglWaitSyncKHR || !p_eglDestroySyncKHR) return wait_fd(fd, 50);
    EGLSyncKHR sync = p_eglCreateSyncKHR(display, EGL_SYNC_NATIVE_FENCE_ANDROID, attrs);
    if (sync == EGL_NO_SYNC_KHR) return wait_fd(fd, 50);  /* EGL only takes the fd on success */
    bool queued = p_eglWaitSyncKHR(display, sync, 0) == EGL_TRUE;
    p_eglDestroySyncKHR(display, sync);
    return queued;
}

/* GL fences are cumulative on this context. Retain only the newest use of
 * each imported buffer, including a static overlay shown many times. */
static void fence_reads(struct buffer** src, uint32_t count)
{
    EGLDisplay display = eglGetCurrentDisplay();
    EGLSyncKHR sync = EGL_NO_SYNC_KHR;
    bool wait = false;
    if (p_eglDupNativeFenceFDANDROID && p_eglCreateSyncKHR && p_eglDestroySyncKHR) {
        sync = p_eglCreateSyncKHR(display, EGL_SYNC_NATIVE_FENCE_ANDROID, NULL);
        if (sync != EGL_NO_SYNC_KHR) glFlush();
    }
    for (uint32_t i = 0; i < count; i++) {
        struct buffer* b = src[i];
        if (b->read_fence >= 0) close(b->read_fence);
        b->read_fence = sync == EGL_NO_SYNC_KHR ? -1 : p_eglDupNativeFenceFDANDROID(display, sync);
        if (b->read_fence < 0) wait = true;
    }
    if (sync != EGL_NO_SYNC_KHR) p_eglDestroySyncKHR(display, sync);
    if (!wait) return;

    /* No native fence export: bound the wait here on the GL thread. A
     * timeout marks reads unsafe so the next writer uses a fresh buffer. */
    GLsync fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    GLenum status = fence ? glClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, 25000000ull) : GL_WAIT_FAILED;
    if (fence) glDeleteSync(fence);
    if (status == GL_ALREADY_SIGNALED || status == GL_CONDITION_SATISFIED) return;
    for (uint32_t i = 0; i < count; i++)
        if (src[i]->read_fence < 0) src[i]->read_fence = -2;
}

static bool ensure_eyes(XrSession session, int width, int height)
{
    /* An empty rect matches the unset size, so the swapchains would never be created and the
     * layer would then use them anyway - drop the frame instead */
    if (width <= 0 || height <= 0) return false;
    if (g_eye_width == width && g_eye_height == height) return true;
    for (int eye = 0; eye < WXR_DIRECT_MAX_VIEWS; eye++)
        XrFramebufferDestroy(&g_eyes[eye]);
    g_eye_width = g_eye_height = 0;
    for (int eye = 0; eye < WXR_DIRECT_MAX_VIEWS; eye++) {
        if (!XrFramebufferCreate(&g_eyes[eye], session, width, height)) {
            for (int i = 0; i < eye; i++) XrFramebufferDestroy(&g_eyes[i]);
            return false;
        }
    }
    g_eye_width = width;
    g_eye_height = height;
    LOG("eye swapchains %dx%d", width, height);
    return true;
}

static bool ensure_quad(XrSession session, uint32_t q, int width, int height)
{
    if (width <= 0 || height <= 0) return false;
    if (g_quad_width[q] == width && g_quad_height[q] == height) return true;
    if (g_quad_width[q]) XrFramebufferDestroy(&g_quads[q]);
    g_quad_width[q] = g_quad_height[q] = 0;
    if (!XrFramebufferCreate(&g_quads[q], session, width, height)) return false;
    g_quad_width[q] = width;
    g_quad_height[q] = height;
    return true;
}

/* Waits for the bridge's copy (taking the fd), then copies rect of src into the whole of target. */
static bool blit(struct XrFramebuffer* target, int width, int height, struct buffer* src, const int32_t* r, int fd, bool opaque, bool key)
{
    if (fd >= 0 && !(src->image ? gpu_wait(fd) : wait_fd(fd, 50))) return false;
    if (!src->image && !src->cached && !copy_pixels(src)) {
        LOG("slot %u layer %u: mapped RGBA upload failed", src->slot, src->layer);
        reject_locked();
        return false;
    }
    if (!XrFramebufferAcquire(target)) return false;
    if (key && key_program()) {
        key_copy(width, height, src, r);
        return XrFramebufferRelease(target);
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, src->fbo);
    /* The buffer's rows run top-down, a GL swapchain image's bottom-up. */
    glBlitFramebuffer(r[0], r[1], r[0] + r[2], r[1] + r[3],
                      0, height, width, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    if (opaque) {
        /* Games leave alpha 0 in their eyes (Beat Saber does), which would show passthrough through them */
        glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_TRUE);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    }
    return XrFramebufferRelease(target);
}

/* Copies a newly arrived frame into the eye and quad swapchains. Takes the fds. */
static void take_frame(XrSession session, const struct wxr_direct_frame* frame, const int* fds, int fd_count)
{
    struct buffer* src[WXR_DIRECT_MAX_FDS] = { 0 };
    const uint32_t views = frame->view_count, quads = frame->quad_count, n = views + quads;
    uint32_t v, q;
    int sync[WXR_DIRECT_MAX_FDS], used = 0;
    struct buffer* reads[WXR_DIRECT_MAX_FDS];
    uint32_t read_count = 0;
    bool ok = n && quads <= WXR_DIRECT_MAX_QUADS && (views == 0 || views == WXR_DIRECT_MAX_VIEWS);

    for (uint32_t i = 0; ok && i < n; i++) {
        if (i < views) {
            const struct wxr_direct_view* in = &frame->views[i];
            src[i] = find_buffer(in->slot, in->layer, in->rect);
        } else {
            const struct wxr_direct_quad* in = &frame->quads[i - views];
            src[i] = find_buffer(in->slot, in->layer, in->rect);
        }
        if (!src[i]) {
            ok = false;
            break;
        }
        /* A mapped upload has already consumed its bytes before ACQUIRE
         * can run. Version 2 producers never request ownership back. */
        if (src[i]->handback && src[i]->image) {
            uint32_t j = 0;
            while (j < read_count && reads[j] != src[i]) j++;
            if (j == read_count) reads[read_count++] = src[i];
        }
        if (src[i]->upload || frame->header.type == WXR_DIRECT_READY_FRAME) sync[i] = -1;
        else if (used < fd_count) sync[i] = fds[used++];
        else ok = false;
    }
    ok = ok && used == fd_count;
    /* Resizing can destroy old swapchains. Only publish a complete set of new images. */
    g_shown_valid = false;
    /* A negative extent is a flipped image (inverted texture bounds): the blit flips it back */
    if (ok && views)
        ok = ensure_eyes(session, abs(frame->views[0].rect[2]), abs(frame->views[0].rect[3]));
    for (q = 0; ok && q < quads; q++)
        ok = ensure_quad(session, q, abs(frame->quads[q].rect[2]), abs(frame->quads[q].rect[3]));
    if (!ok) {
        for (int i = 0; i < fd_count; i++) close(fds[i]);
        return;
    }

    /* Consume every fence even if one view is unavailable. */
    for (v = 0; v < views; v++)
        if (!blit(&g_eyes[v], g_eye_width, g_eye_height, src[v], frame->views[v].rect, sync[v],
                  XrDirectOpaqueEyes, XrDirectOpaqueEyes && XrDirectKeyMode)) ok = false;
    for (q = 0; q < quads; q++)
        if (!blit(&g_quads[q], g_quad_width[q], g_quad_height[q], src[views + q],
                  frame->quads[q].rect, sync[views + q], false, false)) ok = false;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);  /* the released images are not a place to draw */
    if (read_count) fence_reads(reads, read_count);
    if (!ok) return;
    g_shown = *frame;
    g_shown_valid = true;
}

static bool build_layers(XrCompositionLayerProjection* layer, XrCompositionLayerProjectionView* views,
                         XrCompositionLayerQuad* quads, int* quad_count)
{
    XrSpace space = XR_NULL_HANDLE;
    for (uint32_t q = 0; q < g_shown.quad_count; q++) {
        const struct wxr_direct_quad* in = &g_shown.quads[q];
        XrCompositionLayerQuad* out = &quads[*quad_count];
        XrSpace quad_space = g_resolve_space ? g_resolve_space(in->space) : XR_NULL_HANDLE;
        if (quad_space == XR_NULL_HANDLE) {
            static bool logged;
            if (!logged) LOG("no session space for the game's quad space %llu", (unsigned long long)in->space);
            logged = true;
            continue;
        }
        memset(out, 0, sizeof(*out));
        out->type = XR_TYPE_COMPOSITION_LAYER_QUAD;
        out->layerFlags = in->flags;
        out->space = quad_space;
        out->eyeVisibility = (XrEyeVisibility)in->eye_visibility;
        out->subImage.swapchain = g_quads[q].Handle;
        out->subImage.imageRect.extent.width = g_quad_width[q];
        out->subImage.imageRect.extent.height = g_quad_height[q];
        memcpy(&out->pose.orientation, in->orientation, sizeof(in->orientation));
        memcpy(&out->pose.position, in->position, sizeof(in->position));
        out->size.width = in->size[0];
        out->size.height = in->size[1];
        (*quad_count)++;
    }

    memset(layer, 0, sizeof(*layer));
    if (!g_shown.view_count) return *quad_count > 0;  /* quads only, as on a loading screen */

    space = g_resolve_space ? g_resolve_space(g_shown.space) : XR_NULL_HANDLE;
    if (space == XR_NULL_HANDLE) {
        static bool logged;
        if (!logged) LOG("no session space for the game's space %llu", (unsigned long long)g_shown.space);
        logged = true;
        return *quad_count > 0;
    }

    for (int v = 0; v < WXR_DIRECT_MAX_VIEWS; v++) {
        const struct wxr_direct_view* in = &g_shown.views[v];
        memset(&views[v], 0, sizeof(views[v]));
        views[v].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
        memcpy(&views[v].pose.orientation, in->orientation, sizeof(in->orientation));
        memcpy(&views[v].pose.position, in->position, sizeof(in->position));
        memcpy(&views[v].fov, in->fov, sizeof(in->fov));
        views[v].subImage.swapchain = g_eyes[v].Handle;
        views[v].subImage.imageRect.extent.width = g_eye_width;
        views[v].subImage.imageRect.extent.height = g_eye_height;
        XrQuaternionfNormalize(&views[v].pose.orientation);
    }

    /* Opaque: the game's eye textures carry alpha 0 (Beat Saber's do). */
    memset(layer, 0, sizeof(*layer));
    layer->type = XR_TYPE_COMPOSITION_LAYER_PROJECTION;
    layer->space = space;
    layer->viewCount = WXR_DIRECT_MAX_VIEWS;
    layer->views = views;
    return true;
}

bool XrDirectBuildLayer(XrSession session, XrCompositionLayerProjection* layer,
                        XrCompositionLayerProjectionView* views,
                        XrCompositionLayerQuad* quads, int* quad_count)
{
    *quad_count = 0;

    /* Serialize use with ACQUIRE and RELEASE. Only this render thread may
     * resolve guest spaces, including when reusing the last frame. */
    pthread_mutex_lock(&g_lock);
    collect_locked();
    double now = now_ms();
    bool recent = g_frame_time > 0 && now - g_frame_time < FRAME_TIMEOUT_MS;
    if (!recent || g_rejected) clear_stream_locked();
    bool fresh = g_has_frame;
    if (fresh) {
        take_frame(session, &g_frame, g_frame_fds, g_frame_fd_count);
        g_frame_fd_count = 0;
        g_has_frame = false;
    }
    bool displayed = recent && !g_rejected && g_shown_valid && build_layers(layer, views, quads, quad_count);
    if (displayed) {
        g_unshown_since = 0;
        g_recovery_ms = FRAME_TIMEOUT_MS;
    } else if (fresh && !g_rejected) {
        /* Count only newly delivered frames that cannot be displayed.
         * A busy image or recenter may recover, and a render pause starts
         * a new interval even if the game kept sending packets. */
        if (!g_unshown_since || now - g_last_attempt >= FRAME_TIMEOUT_MS) g_unshown_since = now;
        else if (now - g_unshown_since >= FRAME_TIMEOUT_MS) {
            LOG("Direct frames could not be displayed for %d ms", FRAME_TIMEOUT_MS);
            reject_locked();
        }
        g_last_attempt = now;
    }
    g_displayed = displayed;
    pthread_mutex_unlock(&g_lock);
    return displayed;
}

static enum XrDirectState state_locked(void)
{
    if (g_rejected || !g_frame_time || now_ms() - g_frame_time >= FRAME_TIMEOUT_MS) return XR_DIRECT_NONE;
    return g_displayed ? XR_DIRECT_ACTIVE : XR_DIRECT_PENDING;
}

enum XrDirectState XrDirectGetState(void)
{
    pthread_mutex_lock(&g_lock);
    enum XrDirectState state = state_locked();
    pthread_mutex_unlock(&g_lock);
    return state;
}

float XrDirectFps(void)
{
    pthread_mutex_lock(&g_lock);
    float fps = state_locked() == XR_DIRECT_ACTIVE ? g_fps : 0.0f;
    pthread_mutex_unlock(&g_lock);
    return fps;
}
