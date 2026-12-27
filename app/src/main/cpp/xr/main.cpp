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

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>
#include <mutex>
#include <unistd.h>
#include <android/bitmap.h>

#include "openxr.h"

// The binary v7 pose array is followed by a WXR8 trailer. Android's ARM64
// ABI is little endian. Copy the two blocks separately since the v7 header
// leaves the trailer's 64-bit fields at an unaligned offset on the wire.
struct TrackingPose {
    int32_t a, b;
    float pose[7], velocity[7];
};
struct TrackingTrailer {
    char magic[4];
    uint32_t flags;
    int64_t displayTime, displayPeriod, predictionLead;
    XrExtent2Df bounds;
    struct {
        XrVector3f position;
        XrQuaternionf orientation;
        XrFovf fov;
    } eyes[2];
};
static_assert(sizeof(TrackingPose) == 64 && sizeof(TrackingTrailer) == 128, "WXR tracking layout");
static std::vector<TrackingPose> xr_locate_spaces;

struct SpaceRequest {
    XrPosef pose;
    int type, grip;
    XrTime lastSeen;
};
static std::map<int, SpaceRequest> xr_requests;
std::map<int, XrReferenceSpaceCreateInfo> xr_info;
std::map<int, XrSpace> xr_spaces;
XrVector3f xr_camera_offset = {};
bool xr_initialized = false;
static jobject xr_activity = nullptr;
bool xr_curvedScreen = false;
bool xr_usePassthrough = false;
bool xr_fovPassthrough = false;
int xr_colour_key = 0;
float xr_colour_key_threshold = 0;
int xr_sharpening = 0;
int xr_edge_glow = 0;
int xr_sbs_trim = 0;
int xr_fov_scale = 100;
int xr_fov_scale_y = 100;
bool xr_vr = false;
// xr_vr tracks whether the VR path is live this frame, so it drops out while a dialog is
// up or the VR window is not on top. This one stays set for as long as the XrAPI title
// reports VR mode, which is what the cosmetic layers have to key off: a native VR game
// has no frame time to spare for them even while its menu is up.
bool xr_vr_app = false;
std::vector<uint8_t> xr_environment_pixels;
std::mutex xr_environment_mutex;
int xr_environment_width = 0;
int xr_environment_height = 0;
bool xr_environment_pending = false;
bool xr_environment_enabled = false;
// Separate from the above: that tracks whether a panorama is loaded at all, this is the
// user switching it off without giving up their selection.
bool xr_environment_visible = true;
float xr_aspect = 0;
float xr_fovx = 0;
float xr_fovy = 0;

char gManufacturer[128] = {0};

extern "C" {

#include "direct_app.h"
#include "engine.h"
#include "input.h"
#include "math.h"
#include "renderer.h"

struct XrEngine xr_module_engine;
struct XrInput xr_module_input;
struct XrRenderer xr_module_renderer;

#if defined(_DEBUG)
#include <GLES2/gl2.h>
void GLCheckErrors(const char* file, int line) {
    for (int i = 0; i < 10; i++) {
        const GLenum error = glGetError();
        if (error == GL_NO_ERROR) {
            break;
        }
        ALOGE("OpenGL error on line %s:%d %d", file, line, error);
    }
}

void OXRCheckErrors(XrResult result, const char* file, int line) {
    if (XR_FAILED(result)) {
        char errorBuffer[XR_MAX_RESULT_STRING_SIZE];
        xrResultToString(xr_module_engine.Instance, result, errorBuffer);
        ALOGE("OpenXR error on line %s:%d %s", file, line, errorBuffer);
    }
}
#endif

static void updatePoses() {
    const XrSpaceLocationFlags valid = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
    for (auto& item : xr_locate_spaces) {
        // A failed locate must never carry a previous pose into the next packet.
        item = {item.a, item.b};
        auto base = xr_spaces.find(item.b);
        if (base == xr_spaces.end()) continue;
        XrSpace target = xr_module_engine.HeadSpace;
        if (item.a != 0) {
            auto found = xr_spaces.find(item.a);
            if (found == xr_spaces.end()) continue;
            target = found->second;
        }

        // Zero is the actual head, not the orientation of a possibly canted
        // left eye. The guest composes both head-relative eyes with this pose.
        XrSpaceVelocity velocity = {XR_TYPE_SPACE_VELOCITY};
        XrSpaceLocation loc = {XR_TYPE_SPACE_LOCATION, &velocity};
        if (XR_FAILED(xrLocateSpace(target, base->second, xr_module_engine.PredictedDisplayTime, &loc)) ||
            (loc.locationFlags & valid) != valid) continue;
        const auto& p = loc.pose.position;
        const auto& q = loc.pose.orientation;
        const auto& v = velocity.linearVelocity;
        const auto& w = velocity.angularVelocity;
        item = {item.a, item.b, {p.x, p.y, p.z, q.x, q.y, q.z, q.w},
                {(float)velocity.velocityFlags, v.x, v.y, v.z, w.x, w.y, w.z}};
        for (auto& value : item.pose) if (!std::isfinite(value)) value = 0;
        for (auto& value : item.velocity) if (!std::isfinite(value)) value = 0;
    }
}

static TrackingTrailer trackingTrailer() {
    const auto& engine = xr_module_engine;
    const auto& renderer = xr_module_renderer;
    TrackingTrailer result = {{'W', 'X', 'R', 8}};
    if (!engine.Session || !renderer.SessionActive) return result;
    result.flags = (uint32_t)(renderer.ViewFlags & 0xffff) << 16;
    int frame = renderer.FrameSync;
    if (renderer.OpticsValid[frame]) {
        result.flags |= 1;
        for (int i = 0; i < XrMaxNumEyes; ++i) {
            auto& eye = renderer.EyeInHead[i];
            result.eyes[i] = {eye.position, eye.orientation, renderer.EyeFov[i][frame]};
        }
    }
    const auto& bounds = renderer.StageBounds;
    if (std::isfinite(bounds.width) && std::isfinite(bounds.height) && bounds.width > 0 && bounds.height > 0) {
        result.bounds = bounds;
        result.flags |= 2;
    }
    if (engine.ShouldRender) result.flags |= 4;
    if (engine.PredictedDisplayTime > 0 && engine.PredictedDisplayPeriod > 0) {
        result.displayTime = engine.PredictedDisplayTime;
        result.displayPeriod = engine.PredictedDisplayPeriod;
        result.flags |= 8;
        if (XrEnginePredictionLead(&engine, &result.predictionLead)) result.flags |= 16;
    }
    return result;
}

// The direct transport names spaces by the game's id, the same key XrAPI uses
static XrSpace direct_space(uint64_t id) {
    auto it = xr_spaces.find((int)id);
    return it == xr_spaces.end() ? XR_NULL_HANDLE : it->second;
}

// The headset recenter only moves LOCAL, so standing (STAGE) games get the head's yaw and floor spot applied here
static XrPosef xr_stage_recenter = {{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};

static XrReferenceSpaceCreateInfo stage_recentered(XrReferenceSpaceCreateInfo info) {
    if (info.referenceSpaceType == XR_REFERENCE_SPACE_TYPE_STAGE)
        info.poseInReferenceSpace = XrPosefMultiply(xr_stage_recenter, info.poseInReferenceSpace);
    return info;
}

static void recenter_stage_spaces() {
    XrPosef head = xr_module_renderer.HmdStage;
    XrQuaternionf h = head.orientation;
    // Yaw about +Y that turns -Z (OpenXR forward) to where the head faces
    float yaw = atan2f(2.0f * (h.x * h.z + h.w * h.y), 1.0f - 2.0f * (h.x * h.x + h.y * h.y));
    xr_stage_recenter.orientation = {0.0f, sinf(yaw / 2), 0.0f, cosf(yaw / 2)};
    xr_stage_recenter.position = {head.position.x, 0.0f, head.position.z};

    for (auto& it : xr_info) {
        if (it.second.referenceSpaceType != XR_REFERENCE_SPACE_TYPE_STAGE) continue;
        XrReferenceSpaceCreateInfo space_info = stage_recentered(it.second);
        XrSpace output = XR_NULL_HANDLE;
        if (xrCreateReferenceSpace(xr_module_engine.Session, &space_info, &output) != XR_SUCCESS) continue;
        xrDestroySpace(xr_spaces[it.first]);
        xr_spaces[it.first] = output;
    }
}

// Averages each 2x2 block in place; every write lands at or before the pixels it reads.
static void halve_environment() {
    const int width = xr_environment_width / 2;
    const int height = xr_environment_height / 2;
    const size_t stride = (size_t) xr_environment_width * 4;
    uint8_t *pixels = xr_environment_pixels.data();
    for (int y = 0; y < height; y++) {
        const uint8_t *row0 = pixels + (size_t) (y * 2) * stride;
        const uint8_t *row1 = row0 + stride;
        uint8_t *out = pixels + (size_t) y * width * 4;
        for (int x = 0; x < width * 4; x++) {
            int c = (x / 4) * 8 + (x % 4);
            out[x] = (uint8_t) ((row0[c] + row0[c + 4] + row1[c] + row1[c + 4] + 2) / 4);
        }
    }
    xr_environment_width = width;
    xr_environment_height = height;
}

JNIEXPORT void JNICALL
Java_com_winlator_xr_XrActivity_sendManufacturer(JNIEnv *env, jobject thiz, jstring manufacturer) {
    const char *nativeStr = env->GetStringUTFChars(manufacturer, 0);
    strncpy(gManufacturer, nativeStr, sizeof(gManufacturer) - 1);
    gManufacturer[sizeof(gManufacturer) - 1] = '\0';
    env->ReleaseStringUTFChars(manufacturer, nativeStr);
}

JNIEXPORT jint JNICALL
Java_com_winlator_xr_XrActivity_init(JNIEnv *env, jobject obj, jint width, jint height,
                                     jint refresh, jint cpu, jint gpu) {

    // Do not allow second initialization
    if (xr_initialized) return XR_SUCCESS;
    memset(&xr_module_engine, 0, sizeof(xr_module_engine));
    memset(&xr_module_renderer, 0, sizeof(xr_module_renderer));
    const bool pico = !strcasecmp(gManufacturer, "PICO");
    const bool quest = !strcasecmp(gManufacturer, "META") || !strcasecmp(gManufacturer, "OCULUS");
    xr_module_engine.PlatformFlag[PLATFORM_CONTROLLER_PICO] = pico;
    xr_module_engine.PlatformFlag[PLATFORM_EXTENSION_INSTANCE] = !quest;
    xr_module_engine.PlatformFlag[PLATFORM_EXTENSION_REFRESHRATE] = strcasecmp(gManufacturer, "PLAY FOR DREAM") != 0;
    xr_module_renderer.ConfigInt[CONFIG_LEVEL_CPU] = cpu;
    xr_module_renderer.ConfigInt[CONFIG_LEVEL_GPU] = gpu;
    xr_module_renderer.ConfigInt[CONFIG_FRAMERATE] = refresh;
    xr_module_renderer.ConfigInt[CONFIG_VIEWPORT_WIDTH] = width;
    xr_module_renderer.ConfigInt[CONFIG_VIEWPORT_HEIGHT] = width; //Use square resolution
    xr_aspect = (float) width / (float) height;

    // Get Java VM
    JavaVM *vm;
    env->GetJavaVM(&vm);

    // Init XR
    xrJava java;
    java.vm = vm;
    xr_activity = env->NewGlobalRef(obj);
    java.activity = xr_activity;
    XrResult result = XrEngineInit(&xr_module_engine, &java, "Winlator", 1);
    if (result == XR_SUCCESS) result = XrEngineEnter(&xr_module_engine);
    if (result != XR_SUCCESS) {
        // The UI renderer also owns an EGL context. Do not run process exit
        // handlers on this render thread when the headset is unavailable.
        XrEngineLeave(&xr_module_engine);
        XrEngineDestroy(&xr_module_engine);
        env->DeleteGlobalRef(xr_activity);
        xr_activity = nullptr;
        return result;
    }
    XrInputInit(&xr_module_engine, &xr_module_input);
    XrRendererInit(&xr_module_engine, &xr_module_renderer);
    XrDirectSetSpaceResolver(direct_space);
    XrDirectStart();
    xr_initialized = true;
    ALOGV("Init called");
    return XR_SUCCESS;
}

JNIEXPORT jboolean JNICALL
Java_com_winlator_xr_XrActivity_nativeIsExitRequested(JNIEnv *env, jobject obj) {
    return xr_initialized && xr_module_renderer.ExitRequested;
}

// Must run on the render thread: the swapchains belong to its GL context.
JNIEXPORT void JNICALL
Java_com_winlator_xr_XrActivity_nativeShutdown(JNIEnv *env, jobject obj) {
    if (!xr_initialized) {
        return;
    }
    xr_initialized = false;

    // Ask the runtime to stop the session; its STOPPING event is answered with xrEndSession.
    // A runtime that never sends it still gets a destroyed session, which ends it implicitly.
    if (xr_module_renderer.SessionActive) {
        OXR(xrRequestExitSession(xr_module_engine.Session));
        for (int i = 0; i < 100 && xr_module_renderer.SessionActive; i++) {
            XrRendererHandleXrEvents(&xr_module_engine, &xr_module_renderer);
            if (xr_module_renderer.SessionActive) usleep(10000);
        }
    }

    // Spaces made for XrAPI clients are children of the session and die with it
    xr_spaces.clear();
    xr_info.clear();
    xr_requests.clear();
    xr_locate_spaces.clear();
    xr_camera_offset = {};
    xr_stage_recenter = {{0, 0, 0, 1}, {0, 0, 0}};
    XrRendererDestroy(&xr_module_engine, &xr_module_renderer);
    XrEngineLeave(&xr_module_engine);
    XrEngineDestroy(&xr_module_engine);
    env->DeleteGlobalRef(xr_activity);
    xr_activity = nullptr;
    ALOGV("Shutdown called");
}

JNIEXPORT void JNICALL Java_com_winlator_xr_XrActivity_bindFramebuffer(JNIEnv *env, jobject obj) {
    if (xr_initialized) {
        XrRendererBindFramebuffer(&xr_module_renderer);
    }
}

JNIEXPORT jint JNICALL Java_com_winlator_xr_XrActivity_getWidth(JNIEnv *env, jobject obj) {
    return xr_module_renderer.ConfigInt[CONFIG_VIEWPORT_WIDTH];
}
JNIEXPORT jint JNICALL Java_com_winlator_xr_XrActivity_getHeight(JNIEnv *env, jobject obj) {
    return xr_module_renderer.ConfigInt[CONFIG_VIEWPORT_HEIGHT];
}

JNIEXPORT jboolean JNICALL
Java_com_winlator_xr_XrActivity_initFrame(JNIEnv *env, jobject obj, jboolean immersive,
                                          jboolean sbs, jboolean sbsStretch, jboolean aer, jfloat distance) {
    if (XrRendererInitFrame(&xr_module_engine, &xr_module_renderer)) {
        // Update controllers state
        XrInputUpdate(&xr_module_engine, &xr_module_input);

        // Apply the same optical scale to the very first preflight sample.
        xr_module_renderer.ConfigFloat[CONFIG_VIEWPORT_FOV_SCALE] = 1.1f * xr_fov_scale / 100.0f;
        xr_module_renderer.ConfigFloat[CONFIG_VIEWPORT_FOV_SCALE_Y] = 1.1f * xr_fov_scale_y / 100.0f;
        int previousRecenter = xr_module_renderer.RecenterCount;
        if (!XrRendererLockFrame(&xr_module_engine, &xr_module_renderer)) return false;
        if (previousRecenter != xr_module_renderer.RecenterCount) recenter_stage_spaces();
        updatePoses();

        // The panorama is decoded on a background thread but can only be uploaded with a
        // current GL context, which is this thread. Drain any pending upload here.
        {
            std::lock_guard<std::mutex> lock(xr_environment_mutex);
            if (xr_environment_pending) {
                xr_environment_pending = false;
                if (xr_environment_pixels.empty()) {
                    XrRendererClearEnvironment(&xr_module_renderer);
                } else {
                    // Halve to the old 4096 cap if the runtime or GPU refuses a larger one.
                    while (!XrRendererSetEnvironment(&xr_module_engine, &xr_module_renderer,
                                                     xr_environment_pixels.data(),
                                                     xr_environment_width, xr_environment_height) &&
                           xr_module_engine.PlatformFlag[PLATFORM_EXTENSION_EQUIRECT] &&
                           (xr_environment_width > 4096)) {
                        halve_environment();
                    }
                    std::vector<uint8_t>().swap(xr_environment_pixels);
                }
            }
        }

        // Set render canvas
        xr_module_renderer.ConfigInt[CONFIG_VIEWPORT_CURVED] = !immersive && xr_curvedScreen &&
                xr_module_engine.PlatformFlag[PLATFORM_EXTENSION_CYLINDER];
        xr_module_renderer.ConfigInt[CONFIG_SHARPENING] = xr_sharpening;
        // Neither is visible under a full projection layer anyway, and both cost frame time
        // an XrAPI VR title cannot spare, so they stay off for the whole of such a session.
        xr_module_renderer.ConfigInt[CONFIG_ENVIRONMENT] =
                !xr_vr_app && xr_environment_enabled && xr_environment_visible;
        xr_module_renderer.ConfigInt[CONFIG_EDGE_GLOW] = xr_vr_app ? 0 : xr_edge_glow;
        xr_module_renderer.ConfigFloat[CONFIG_CANVAS_DISTANCE] = distance;
        xr_module_renderer.ConfigFloat[CONFIG_CANVAS_SIZE] = xr_aspect;
        if (xr_fovx > 1) xr_module_renderer.ConfigFloat[CONFIG_VIEWPORT_FOVX] = xr_fovx;
        if (xr_fovy > 1) xr_module_renderer.ConfigFloat[CONFIG_VIEWPORT_FOVY] = xr_fovy;
        // In VR it only shows where a reduced field of view leaves the view uncovered
        xr_module_renderer.ConfigInt[CONFIG_PASSTHROUGH] = xr_usePassthrough && (!xr_vr || xr_fovPassthrough || xr_colour_key);
        // The colour key only applies to the VR view, where passthrough sits under it
        XrDirectKeyMode = xr_vr ? xr_colour_key : 0;
        XrDirectKeyThreshold = xr_colour_key_threshold;
        xr_module_renderer.ConfigInt[CONFIG_IMMERSIVE] = immersive && !xr_vr;
        xr_module_renderer.ConfigInt[CONFIG_FRAMESYNC] = xr_vr;
        xr_module_renderer.ConfigInt[CONFIG_AER] = aer;
        xr_module_renderer.ConfigInt[CONFIG_SBS] = sbs;
        xr_module_renderer.ConfigInt[CONFIG_SBS_STRETCH] = sbsStretch;
        xr_module_renderer.ConfigFloat[CONFIG_SBS_TRIM] = sbs ? xr_sbs_trim / 100.0f : 0.0f;
        xr_module_renderer.ConfigInt[CONFIG_VR] = xr_vr;

        // Reset framebuffer
        XrRendererBeginFrame(&xr_module_renderer, -1);

        return true;
    }
    return false;
}

JNIEXPORT void JNICALL
Java_com_winlator_xr_XrActivity_bindFBO(JNIEnv *env, jobject obj, jint fboIndex) {
    XrRendererEndFrame(&xr_module_renderer);
    XrRendererBeginFrame(&xr_module_renderer, fboIndex);
}

JNIEXPORT jboolean JNICALL
Java_com_winlator_xr_XrActivity_beginOverlay(JNIEnv *env, jobject obj) {
    return XrRendererBeginOverlay(&xr_module_engine, &xr_module_renderer);
}

JNIEXPORT void JNICALL Java_com_winlator_xr_XrActivity_endFrame(JNIEnv *env, jobject obj) {
    XrRendererEndFrame(&xr_module_renderer);
    XrRendererFinishFrame(&xr_module_engine, &xr_module_renderer);
}

JNIEXPORT jfloatArray JNICALL Java_com_winlator_xr_XrActivity_getAxes(JNIEnv *env, jobject obj) {
    XrPosef lPose = XrInputGetPose(&xr_module_input, 0);
    XrPosef rPose = XrInputGetPose(&xr_module_input, 1);
    XrPosef lgPose = XrInputGetPose(&xr_module_input, 2);
    XrPosef rgPose = XrInputGetPose(&xr_module_input, 3);
    XrVector2f lThumbstick = XrInputGetJoystickState(&xr_module_input, 0);
    XrVector2f rThumbstick = XrInputGetJoystickState(&xr_module_input, 1);
    XrQuaternionf quat = xr_module_renderer.OpticsValid[xr_module_renderer.FrameSync]
            ? xr_module_renderer.HeadPose.orientation : xr_module_renderer.Projections[0].pose.orientation;
    XrVector3f lPosition = xr_module_renderer.Projections[0].pose.position;
    XrVector3f rPosition = xr_module_renderer.Projections[1].pose.position;
    XrVector3f angles = xr_module_renderer.HmdOrientation;
    float yaw = xr_module_renderer.ConfigFloat[CONFIG_MENU_YAW];

    int count = 0;
    float data[64];
    data[count++] = XrQuaternionfEulerAngles(lPose.orientation).x; //L_PITCH
    data[count++] = XrQuaternionfEulerAngles(lPose.orientation).y; //L_YAW
    data[count++] = XrQuaternionfEulerAngles(lPose.orientation).z; //L_ROLL
    data[count++] = lPose.orientation.x; //L_QX
    data[count++] = lPose.orientation.y; //L_QY
    data[count++] = lPose.orientation.z; //L_QZ
    data[count++] = lPose.orientation.w; //L_QW
    data[count++] = lThumbstick.x; //L_THUMBSTICK_X
    data[count++] = lThumbstick.y; //L_THUMBSTICK_Y
    data[count++] = lPose.position.x - xr_camera_offset.x; //L_X
    data[count++] = lPose.position.y - xr_camera_offset.y; //L_Y
    data[count++] = lPose.position.z - xr_camera_offset.z; //L_Z
    data[count++] = XrQuaternionfEulerAngles(rPose.orientation).x; //R_PITCH
    data[count++] = XrQuaternionfEulerAngles(rPose.orientation).y; //R_YAW
    data[count++] = XrQuaternionfEulerAngles(rPose.orientation).z; //R_ROLL
    data[count++] = rPose.orientation.x; //R_QX
    data[count++] = rPose.orientation.y; //R_QY
    data[count++] = rPose.orientation.z; //R_QZ
    data[count++] = rPose.orientation.w; //R_QW
    data[count++] = rThumbstick.x; //R_THUMBSTICK_X
    data[count++] = rThumbstick.y; //R_THUMBSTICK_Y
    data[count++] = rPose.position.x - xr_camera_offset.x; //R_X
    data[count++] = rPose.position.y - xr_camera_offset.y; //R_Y
    data[count++] = rPose.position.z - xr_camera_offset.z; //R_Z
    data[count++] = angles.x; //HMD_PITCH
    data[count++] = angles.y; //HMD_YAW
    data[count++] = angles.z; //HMD_ROLL
    data[count++] = quat.x; //HMD_QX
    data[count++] = quat.y; //HMD_QY
    data[count++] = quat.z; //HMD_QZ
    data[count++] = quat.w; //HMD_QW
    data[count++] = (lPosition.x + rPosition.x) * 0.5f - xr_camera_offset.x; //HMD_X
    data[count++] = (lPosition.y + rPosition.y) * 0.5f - xr_camera_offset.y; //HMD_Y
    data[count++] = (lPosition.z + rPosition.z) * 0.5f - xr_camera_offset.z; //HMD_Z
    data[count++] = XrVector3fDistance(lPosition, rPosition); //HMD_IPD
    data[count++] = xr_module_renderer.ConfigFloat[CONFIG_VIEWPORT_FOVX]; //HMD_FOVX
    data[count++] = xr_module_renderer.ConfigFloat[CONFIG_VIEWPORT_FOVY]; //HMD_FOVY
    data[count++] = xr_module_renderer.FrameSync; //HMD_SYNC
    data[count++] = xr_module_renderer.RecenterCount; //HMD_RECENTER
    data[count++] = xr_module_renderer.HmdStage.position.y; //HMD_ALTITUDE
    data[count++] = lgPose.orientation.x; //LG_QX
    data[count++] = lgPose.orientation.y; //LG_QY
    data[count++] = lgPose.orientation.z; //LG_QZ
    data[count++] = lgPose.orientation.w; //LG_QW
    data[count++] = rgPose.orientation.x; //RG_QX
    data[count++] = rgPose.orientation.y; //RG_QY
    data[count++] = rgPose.orientation.z; //RG_QZ
    data[count++] = rgPose.orientation.w; //RG_QW
    data[count++] = xr_module_input.TriggerLeft; //L_TRIGGER
    data[count++] = xr_module_input.TriggerRight; //R_TRIGGER
    data[count++] = yaw; //MENU_YAW
    data[count++] = xr_module_input.SqueezeLeft; //L_SQUEEZE
    data[count++] = xr_module_input.SqueezeRight; //R_SQUEEZE

    jfloat values[count];
    memcpy(values, data, count * sizeof(float));
    jfloatArray output = env->NewFloatArray(count);
    env->SetFloatArrayRegion(output, (jsize) 0, (jsize) count, values);
    return output;
}

JNIEXPORT jbooleanArray JNICALL
Java_com_winlator_xr_XrActivity_getButtons(JNIEnv *env, jobject obj) {
    uint32_t l = XrInputGetButtonState(&xr_module_input, 0);
    uint32_t r = XrInputGetButtonState(&xr_module_input, 1);

    int count = 0;
    bool data[32];
    data[count++] = l & (int) Grip; //L_GRIP
    data[count++] = l & (int) Enter; //L_MENU
    data[count++] = l & (int) LThumb; //L_THUMBSTICK_PRESS
    data[count++] = l & (int) Left; //L_THUMBSTICK_LEFT
    data[count++] = l & (int) Right; //L_THUMBSTICK_RIGHT
    data[count++] = l & (int) Up; //L_THUMBSTICK_UP
    data[count++] = l & (int) Down; //L_THUMBSTICK_DOWN
    data[count++] = l & (int) Trigger; //L_TRIGGER
    data[count++] = l & (int) X; //L_X
    data[count++] = l & (int) Y; //L_Y
    data[count++] = r & (int) A; //R_A
    data[count++] = r & (int) B; //R_B
    data[count++] = r & (int) Grip; //R_GRIP
    data[count++] = r & (int) RThumb; //R_THUMBSTICK_PRESS
    data[count++] = r & (int) Left; //R_THUMBSTICK_LEFT
    data[count++] = r & (int) Right; //R_THUMBSTICK_RIGHT
    data[count++] = r & (int) Up; //R_THUMBSTICK_UP
    data[count++] = r & (int) Down; //R_THUMBSTICK_DOWN
    data[count++] = r & (int) Trigger; //R_TRIGGER
    data[count++] = l & (int) Rest; //L_THUMBREST
    data[count++] = r & (int) Rest; //R_THUMBREST

    jboolean values[count];
    memcpy(values, data, count * sizeof(jboolean));
    jbooleanArray output = env->NewBooleanArray(count);
    env->SetBooleanArrayRegion(output, (jsize) 0, (jsize) count, values);
    return output;
}

JNIEXPORT void JNICALL
Java_com_winlator_xr_XrActivity_nativeSetFoV(JNIEnv *env, jobject obj, jfloat x, jfloat y) {
    xr_fovx = x;
    xr_fovy = y;
}

JNIEXPORT void JNICALL
Java_com_winlator_xr_XrActivity_nativeSetCurvedScreen(JNIEnv *env, jobject obj, jboolean enabled) {
    xr_curvedScreen = enabled;
}

JNIEXPORT void JNICALL
Java_com_winlator_xr_XrActivity_nativeSetUsePT(JNIEnv *env, jobject obj, jboolean enabled) {
    xr_usePassthrough = enabled;
}

JNIEXPORT void JNICALL
Java_com_winlator_xr_XrActivity_nativeSetSharpening(JNIEnv *env, jobject obj, jint level) {
    xr_sharpening = level;
}

JNIEXPORT void JNICALL
Java_com_winlator_xr_XrActivity_nativeSetEdgeGlow(JNIEnv *env, jobject obj, jint intensity) {
    xr_edge_glow = intensity < 0 ? 0 : (intensity > 100 ? 100 : intensity);
}

JNIEXPORT void JNICALL
Java_com_winlator_xr_XrActivity_nativeSetSbsTrim(JNIEnv *env, jobject obj, jint percent) {
    xr_sbs_trim = percent < 0 ? 0 : (percent > 20 ? 20 : percent);
}

JNIEXPORT void JNICALL
Java_com_winlator_xr_XrActivity_nativeSetFovScale(JNIEnv *env, jobject obj, jint percent, jint percentY) {
    xr_fov_scale = percent < 30 ? 30 : (percent > 125 ? 125 : percent);
    xr_fov_scale_y = percentY < 30 ? 30 : (percentY > 125 ? 125 : percentY);
}

JNIEXPORT void JNICALL
Java_com_winlator_xr_XrActivity_nativeSetFovPassthrough(JNIEnv *env, jobject obj, jboolean enabled) {
    xr_fovPassthrough = enabled;
}

JNIEXPORT void JNICALL
Java_com_winlator_xr_XrActivity_nativeSetColourKey(JNIEnv *env, jobject obj, jint mode, jfloat threshold) {
    xr_colour_key = mode < 0 || mode > 4 ? 0 : mode;
    xr_colour_key_threshold = threshold;
}

JNIEXPORT jboolean JNICALL
Java_com_winlator_xr_XrActivity_nativeIsSharpeningSupported(JNIEnv *env, jobject obj) {
    return xr_module_engine.PlatformFlag[PLATFORM_EXTENSION_LAYER_SETTINGS];
}

JNIEXPORT jboolean JNICALL
Java_com_winlator_xr_XrActivity_nativeIsEnvironmentSupported(JNIEnv *env, jobject obj) {
    return xr_module_engine.PlatformFlag[PLATFORM_EXTENSION_EQUIRECT];
}

JNIEXPORT void JNICALL
Java_com_winlator_xr_XrActivity_nativeSetEnvironmentEnabled(JNIEnv *env, jobject obj,
                                                            jboolean enabled) {
    // Deliberately does not touch the uploaded panorama, so switching it back on is free.
    xr_environment_visible = enabled;
}

JNIEXPORT void JNICALL
Java_com_winlator_xr_XrActivity_nativeSetEnvironment(JNIEnv *env, jobject obj, jobject bitmap) {
    if (bitmap == nullptr) {
        std::lock_guard<std::mutex> lock(xr_environment_mutex);
        std::vector<uint8_t>().swap(xr_environment_pixels);
        xr_environment_width = 0;
        xr_environment_height = 0;
        xr_environment_enabled = false;
        xr_environment_pending = true;
        return;
    }

    // Reading the bitmap directly keeps an 8K panorama from needing a copy on the Java heap.
    AndroidBitmapInfo info;
    void *source = nullptr;
    if ((AndroidBitmap_getInfo(env, bitmap, &info) != ANDROID_BITMAP_RESULT_SUCCESS) ||
        (info.format != ANDROID_BITMAP_FORMAT_RGBA_8888) ||
        (AndroidBitmap_lockPixels(env, bitmap, &source) != ANDROID_BITMAP_RESULT_SUCCESS)) {
        ALOGE("Could not read the environment bitmap");
        return;
    }

    // GL texture rows run bottom-up while the decoded bitmap is top-down, so the panorama
    // reached the compositor vertically mirrored - sky underfoot. Reverse the rows on the
    // way in. This is a vertical flip rather than a 180 degree rotation on purpose: the
    // defect is only in the row order, and mirroring horizontally as well would leave any
    // text or signage in the panorama reading backwards.
    const int width = (int) info.width;
    const int height = (int) info.height;
    const size_t stride = (size_t) width * 4;
    std::vector<uint8_t> pixels(stride * height);
    for (int y = 0; y < height; y++) {
        memcpy(pixels.data() + (size_t) (height - 1 - y) * stride,
               (const uint8_t *) source + (size_t) y * info.stride, stride);
    }
    AndroidBitmap_unlockPixels(env, bitmap);

    // Copied outside the lock, which the render thread takes every frame.
    std::lock_guard<std::mutex> lock(xr_environment_mutex);
    xr_environment_pixels.swap(pixels);
    xr_environment_width = width;
    xr_environment_height = height;
    xr_environment_enabled = true;
    xr_environment_pending = true;
}

JNIEXPORT void JNICALL
Java_com_winlator_xr_XrActivity_nativeSetPointerSmoothing(JNIEnv *env, jobject obj,
                                                          jboolean enabled) {
    xr_module_input.Smoothing = enabled;
}

JNIEXPORT void JNICALL
Java_com_winlator_xr_XrActivity_nativeSetUseVR(JNIEnv *env, jobject obj, jboolean enabled) {
    xr_vr = enabled;
}

JNIEXPORT void JNICALL
Java_com_winlator_xr_XrActivity_nativeSetVRApp(JNIEnv *env, jobject obj, jboolean enabled) {
    xr_vr_app = enabled;
}

JNIEXPORT jint JNICALL
Java_com_winlator_xr_XrActivity_nativeGetDirectState(JNIEnv *env, jobject obj) {
    return XrDirectGetState();
}

JNIEXPORT jfloat JNICALL
Java_com_winlator_xr_XrActivity_nativeGetDirectFps(JNIEnv *env, jobject obj) {
    return XrDirectFps();
}

// The headset's recommended per-eye size, or 0x0 before XR is up
JNIEXPORT jintArray JNICALL
Java_com_winlator_xr_XrActivity_nativeGetRecommendedEyeSize(JNIEnv *env, jobject obj) {
    jint size[2] = {0, 0};
    if (xr_initialized) {
        XrViewConfigurationView views[2] = {{XR_TYPE_VIEW_CONFIGURATION_VIEW}, {XR_TYPE_VIEW_CONFIGURATION_VIEW}};
        uint32_t count = 2;
        if (XR_SUCCEEDED(xrEnumerateViewConfigurationViews(xr_module_engine.Instance, xr_module_engine.SystemId,
                XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &count, views)) && count > 0) {
            size[0] = (jint)views[0].recommendedImageRectWidth;
            size[1] = (jint)views[0].recommendedImageRectHeight;
        }
    }
    jintArray result = env->NewIntArray(2);
    env->SetIntArrayRegion(result, 0, 2, size);
    return result;
}

// The part of each eye the lenses hide, from the headset's own runtime, in the text form the PC VR runtime
// reads: "eye type vertexCount indexCount", then the vertices, then the indices. Empty if the headset has none.
JNIEXPORT jstring JNICALL
Java_com_winlator_xr_XrActivity_nativeGetVisibilityMask(JNIEnv *env, jobject obj) {
    std::string out;
    PFN_xrGetVisibilityMaskKHR getMask = NULL;
    if (xr_initialized && xr_module_engine.PlatformFlag[PLATFORM_EXTENSION_VISIBILITY_MASK] &&
            xr_module_engine.Session != XR_NULL_HANDLE) {
        xrGetInstanceProcAddr(xr_module_engine.Instance, "xrGetVisibilityMaskKHR", (PFN_xrVoidFunction*)&getMask);
    }
    for (uint32_t eye = 0; getMask && eye < 2; eye++) {
        for (int type = XR_VISIBILITY_MASK_TYPE_HIDDEN_TRIANGLE_MESH_KHR; type <= XR_VISIBILITY_MASK_TYPE_LINE_LOOP_KHR; type++) {
            XrVisibilityMaskKHR mask = {XR_TYPE_VISIBILITY_MASK_KHR};
            if (XR_FAILED(getMask(xr_module_engine.Session, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, eye,
                    (XrVisibilityMaskTypeKHR)type, &mask))) continue;
            ALOGV("Visibility mask eye %u type %d: %u vertices, %u indices", eye, type, mask.vertexCountOutput, mask.indexCountOutput);
            if (mask.vertexCountOutput == 0 || mask.indexCountOutput == 0) continue;
            std::vector<XrVector2f> vertices(mask.vertexCountOutput);
            std::vector<uint32_t> indices(mask.indexCountOutput);
            mask.vertexCapacityInput = (uint32_t)vertices.size();
            mask.vertices = vertices.data();
            mask.indexCapacityInput = (uint32_t)indices.size();
            mask.indices = indices.data();
            if (XR_FAILED(getMask(xr_module_engine.Session, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, eye,
                    (XrVisibilityMaskTypeKHR)type, &mask))) continue;

            char text[64];
            snprintf(text, sizeof(text), "%u %d %u %u\n", eye, type, mask.vertexCountOutput, mask.indexCountOutput);
            out += text;
            for (uint32_t i = 0; i < mask.vertexCountOutput; i++) {
                snprintf(text, sizeof(text), "%.6f %.6f ", vertices[i].x, vertices[i].y);
                out += text;
            }
            out += "\n";
            for (uint32_t i = 0; i < mask.indexCountOutput; i++) {
                snprintf(text, sizeof(text), "%u ", indices[i]);
                out += text;
            }
            out += "\n";
        }
    }
    return env->NewStringUTF(out.c_str());
}

JNIEXPORT void JNICALL
Java_com_winlator_xr_XrActivity_nativeSetFramesync(JNIEnv *env, jobject obj, jint r, jint g, jint b,
                                                   jint a) {
    xr_module_renderer.ConfigInt[CONFIG_FRAMESYNC_R] = r;
    xr_module_renderer.ConfigInt[CONFIG_FRAMESYNC_G] = g;
    xr_module_renderer.ConfigInt[CONFIG_FRAMESYNC_B] = b;
    xr_module_renderer.ConfigInt[CONFIG_FRAMESYNC_A] = a;
}

JNIEXPORT void JNICALL
Java_com_winlator_xr_XrActivity_applyHaptic(JNIEnv*, jobject, jint hand, jlong duration,
                                             jfloat amplitude, jfloat frequency) {
    if (xr_initialized && xr_module_renderer.SessionActive)
        XrInputVibrate(&xr_module_input, xr_module_engine.Session, hand, duration, amplitude, frequency);
}

JNIEXPORT void JNICALL
Java_com_winlator_xr_XrActivity_addLocateSpace(JNIEnv*, jobject, jint a, jint b) {
    xr_locate_spaces.push_back({a, b});
}

JNIEXPORT void JNICALL
Java_com_winlator_xr_XrActivity_clearLocateSpaces(JNIEnv *env, jobject thiz) {
    xr_locate_spaces.clear();
}

JNIEXPORT void JNICALL
Java_com_winlator_xr_XrActivity_writeTracking(JNIEnv* env, jobject, jbyteArray packet, jint offset) {
    const size_t bytes = xr_locate_spaces.size() * sizeof(TrackingPose);
    if (!packet || offset < 0 || (size_t)offset + bytes + sizeof(TrackingTrailer) !=
            (size_t)env->GetArrayLength(packet)) return;
    if (bytes) env->SetByteArrayRegion(packet, offset, (jsize)bytes,
            reinterpret_cast<const jbyte*>(xr_locate_spaces.data()));
    TrackingTrailer trailer = trackingTrailer();
    env->SetByteArrayRegion(packet, offset + (jsize)bytes, sizeof(trailer),
                            reinterpret_cast<const jbyte*>(&trailer));
}

// Versions before v7 still format text one pose at a time.
static jfloatArray legacyPose(JNIEnv* env, int a, int b, bool velocity) {
    for (const auto& item : xr_locate_spaces) {
        if (item.a != a || item.b != b) continue;
        jfloatArray result = env->NewFloatArray(7);
        if (result) env->SetFloatArrayRegion(result, 0, 7, velocity ? item.velocity : item.pose);
        return result;
    }
    return env->NewFloatArray(0);
}

JNIEXPORT jfloatArray JNICALL
Java_com_winlator_xr_XrActivity_getPose(JNIEnv* env, jobject, jint a, jint b) {
    return legacyPose(env, a, b, false);
}

JNIEXPORT jfloatArray JNICALL
Java_com_winlator_xr_XrActivity_getPoseVelocity(JNIEnv* env, jobject, jint a, jint b) {
    return legacyPose(env, a, b, true);
}

JNIEXPORT jfloat JNICALL
Java_com_winlator_xr_XrActivity_getDisplayRefreshRate(JNIEnv *env, jobject thiz) {
    XrDuration period = xr_module_engine.PredictedDisplayPeriod;
    return period > 0 ? (jfloat)(1e9 / (double)period) : 0.0f;
}

JNIEXPORT void JNICALL
Java_com_winlator_xr_XrActivity_increaseReferenceSpacesOffset(JNIEnv *env, jobject thiz, jfloat x,
                                                              jfloat y, jfloat z) {
    if (!xr_initialized) return;
    double yaw = -ToRadians(xr_module_renderer.ConfigFloat[CONFIG_MENU_YAW]);
    auto c = (float)cos(yaw);
    auto s = (float)sin(yaw);

    XrPosef offset = {};
    offset.position.x = -(x * c - z * s);
    offset.position.y = -y;
    offset.position.z = -(x * s + z * c);
    offset.orientation.w = 1;
    xr_camera_offset = XrVector3fAdd(xr_camera_offset, offset.position);

    for (auto it = xr_info.begin(); it != xr_info.end(); ++it) {
        int space = it->first;
        XrSpace output = {};
        XrReferenceSpaceCreateInfo space_info = it->second;
        if (space_info.referenceSpaceType == XR_REFERENCE_SPACE_TYPE_VIEW) {
            continue;
        }
        space_info.poseInReferenceSpace = XrPosefMultiply(space_info.poseInReferenceSpace, offset);

        XrReferenceSpaceCreateInfo recentered = stage_recentered(space_info);
        if (XR_FAILED(xrCreateReferenceSpace(xr_module_engine.Session, &recentered, &output))) continue;
        xrDestroySpace(xr_spaces[space]);
        xr_info[space] = space_info;
        xr_spaces[space] = output;
    }
}

// The runtime sends poses to 3 decimals, which the Pico runtime rejects as not unit length (recenter)
static void normalize_orientation(XrQuaternionf* q) {
    float len = sqrtf(q->x * q->x + q->y * q->y + q->z * q->z + q->w * q->w);
    if (len > 0.0f) { q->x /= len; q->y /= len; q->z /= len; q->w /= len; }
    else *q = {0.0f, 0.0f, 0.0f, 1.0f};
}

// Complete snapshots arrive on the GL thread. Remember the original request
// separately from applied offsets so a reloaded guest can reuse a numeric ID.
static bool existingSpace(int id, int type, int grip, const XrPosef& pose) {
    auto& request = xr_requests[id];
    request.lastSeen = xr_module_engine.PredictedDisplayTime;
    auto previous = xr_spaces.find(id);
    if (previous != xr_spaces.end()) {
        if (request.type == type && request.grip == grip &&
                !memcmp(&request.pose, &pose, sizeof(pose))) return true;
        xrDestroySpace(previous->second);
        xr_spaces.erase(previous);
        xr_info.erase(id);
    }
    request.type = type;
    request.grip = grip;
    request.pose = pose;
    return false;
}

JNIEXPORT void JNICALL
Java_com_winlator_xr_XrActivity_finishSpaceUpdate(JNIEnv*, jobject, jboolean stereo) {
    if (!xr_initialized) return;
    xr_module_renderer.StereoPreview = stereo;
    // Keep delayed Direct submissions resolvable through the frame timeout.
    const XrTime cutoff = xr_module_engine.PredictedDisplayTime - 5000000000LL;
    for (auto it = xr_requests.begin(); it != xr_requests.end();) {
        if (it->second.lastSeen >= cutoff) {
            ++it;
            continue;
        }
        auto space = xr_spaces.find(it->first);
        if (space != xr_spaces.end()) {
            xrDestroySpace(space->second);
            xr_spaces.erase(space);
        }
        xr_info.erase(it->first);
        it = xr_requests.erase(it);
    }
}

JNIEXPORT void JNICALL
Java_com_winlator_xr_XrActivity_updateActionSpace(JNIEnv*, jobject, jint space, jint type,
                                                  jint grip, jfloat x, jfloat y, jfloat z,
                                                  jfloat qx, jfloat qy, jfloat qz, jfloat qw) {
    if (!xr_initialized) return;
    XrActionSpaceCreateInfo info = {XR_TYPE_ACTION_SPACE_CREATE_INFO};
    info.poseInActionSpace = {{qx, qy, qz, qw}, {x, y, z}};
    normalize_orientation(&info.poseInActionSpace.orientation);
    if (existingSpace(space, type, grip, info.poseInActionSpace)) return;
    info.action = XrInputGetControllerAction(&xr_module_input, type, grip);
    info.subactionPath = XrInputGetControllerPath(&xr_module_input, type);
    XrSpace output = XR_NULL_HANDLE;
    if (XR_SUCCEEDED(xrCreateActionSpace(xr_module_engine.Session, &info, &output)))
        xr_spaces[space] = output;
}

JNIEXPORT void JNICALL
Java_com_winlator_xr_XrActivity_updateReferenceSpace(JNIEnv*, jobject, jint space,
                                                     jint type, jfloat x, jfloat y, jfloat z,
                                                     jfloat qx, jfloat qy, jfloat qz, jfloat qw) {
    if (!xr_initialized) return;
    XrReferenceSpaceCreateInfo info = {XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    info.referenceSpaceType = (XrReferenceSpaceType)type;
    info.poseInReferenceSpace = {{qx, qy, qz, qw}, {x, y, z}};
    normalize_orientation(&info.poseInReferenceSpace.orientation);
    if (existingSpace(space, type, -1, info.poseInReferenceSpace)) return;
    XrReferenceSpaceCreateInfo recentered = stage_recentered(info);
    XrSpace output = XR_NULL_HANDLE;
    if (XR_SUCCEEDED(xrCreateReferenceSpace(xr_module_engine.Session, &recentered, &output))) {
        xr_info[space] = info;
        xr_spaces[space] = output;
    }
}

}