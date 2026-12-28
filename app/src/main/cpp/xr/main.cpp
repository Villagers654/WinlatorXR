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
#include <string>
#include <vector>
#include <mutex>
#include <unistd.h>
#include <android/bitmap.h>

#include "openxr.h"

// Keep one reusable record per requested pair, in the original WXR7 wire
// order. Unavailable spaces retain the pair's IDs with a zero pose.
struct TrackingPose {
    int32_t space, base;
    float pose[7];     // position xyz, orientation xyzw
    float velocity[7]; // flags, linear xyz, angular xyz
};
static_assert(sizeof(TrackingPose) == 64, "WXR7 pose size");
std::vector<TrackingPose> xr_locate_spaces;
static std::vector<jbyte> xr_location_flags;

struct GuestSpace {
    XrSpace handle;
    XrReferenceSpaceCreateInfo reference; // zero for action spaces
    bool used;
    bool retiring;
};
std::map<int, GuestSpace> xr_spaces;
bool xr_spaces_updated = false;
int xr_last_recenter = 0;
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

void updatePoses() {
    for (size_t i = 0; i < xr_locate_spaces.size(); ++i) {
        auto& record = xr_locate_spaces[i];
        xr_location_flags[i] = 0;
        record = {record.space, record.base, {}, {}};
        auto base = xr_spaces.find(record.base);
        if (base == xr_spaces.end()) continue;

        // Space zero is the head. Using the left eye's orientation here would
        // apply the eye's cant twice when the guest composes its view poses.
        XrSpace source = xr_module_engine.HeadSpace;
        if (record.space != 0) {
            auto it = xr_spaces.find(record.space);
            if (it == xr_spaces.end()) continue;
            source = it->second.handle;
        }
        XrSpaceVelocity velocity = {XR_TYPE_SPACE_VELOCITY};
        XrSpaceLocation loc = {XR_TYPE_SPACE_LOCATION, &velocity};
        if (XR_FAILED(xrLocateSpace(source, base->second.handle, xr_module_engine.PredictedDisplayTime, &loc)) ||
            !(loc.locationFlags & (XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT))) continue;

        // A controller can keep reporting its rotation after it leaves the
        // tracking volume. Do not turn that into a tracked position at zero.
        xr_location_flags[i] = static_cast<jbyte>(loc.locationFlags);
        const auto pos = (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) ? loc.pose.position : XrVector3f{};
        const auto q = (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)
                         ? loc.pose.orientation : XrQuaternionf{0, 0, 0, 1};
        const auto v = (velocity.velocityFlags & XR_SPACE_VELOCITY_LINEAR_VALID_BIT) ? velocity.linearVelocity : XrVector3f{};
        const auto w = (velocity.velocityFlags & XR_SPACE_VELOCITY_ANGULAR_VALID_BIT) ? velocity.angularVelocity : XrVector3f{};
        record = {record.space, record.base,
                  {pos.x, pos.y, pos.z, q.x, q.y, q.z, q.w},
                  {(float)velocity.velocityFlags, v.x, v.y, v.z, w.x, w.y, w.z}};
        // A single nonfinite sample would invalidate the entire packet.
        for (float& value : record.pose) if (!std::isfinite(value)) value = 0;
        for (float& value : record.velocity) if (!std::isfinite(value)) value = 0;
    }
}

// Optional little-endian trailer following the last WXR7 pose. A reader
// that knows only the original layout stops at the advertised pose count.
struct TrackingFrame {
    uint8_t magic[4] = {'W', 'X', 'R', 8};
    enum : uint32_t { Eyes = 1, Bounds = 2, ShouldRender = 4, Timing = 8, Lead = 16, Locations = 32 };
    uint32_t flags;
    XrTime displayTime;
    XrDuration period;
    XrDuration lead;
    XrExtent2Df bounds;
    struct {
        XrVector3f position;
        XrQuaternionf orientation;
        XrFovf fov;
    } eyes[XrMaxNumEyes];
};
static_assert(sizeof(TrackingFrame) == 128, "WXR8 tracking trailer size");

static float scaled_angle(float angle, float scale) {
    // A wide or canted lens can already approach 90 degrees. Keep its
    // native edge if overscan would invert the projection's tangent.
    float scaled = angle * scale;
    return fabsf(scaled) < M_PI_2 ? scaled : angle;
}

static TrackingFrame trackingFrame(const XrEngine& engine, const XrRenderer& renderer) {
    TrackingFrame frame{};
    frame.displayTime = engine.PredictedDisplayTime;
    frame.period = engine.PredictedDisplayPeriod;
    if (frame.displayTime > 0 && frame.period > 0) frame.flags |= TrackingFrame::Timing;
    if (engine.ShouldRender) frame.flags |= TrackingFrame::ShouldRender;
    frame.bounds = renderer.StageBounds;
    if (frame.bounds.width > 0 && frame.bounds.height > 0) frame.flags |= TrackingFrame::Bounds;

    // Tracking status is relative to the world. The eye transforms, however,
    // must be relative to VIEW, even before the guest has created any spaces.
    frame.flags |= (uint32_t)(renderer.ViewStateFlags & 0xf) << 16;
    XrViewLocateInfo info = {XR_TYPE_VIEW_LOCATE_INFO};
    info.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    info.displayTime = frame.displayTime;
    info.space = engine.HeadSpace;
    XrView views[XrMaxNumEyes] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    XrViewState state = {XR_TYPE_VIEW_STATE};
    uint32_t count = 0;
    const XrViewStateFlags valid = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
    if (XR_SUCCEEDED(xrLocateViews(engine.Session, &info, &state, XrMaxNumEyes, &count, views)) &&
        count == XrMaxNumEyes && (state.viewStateFlags & valid) == valid) {
        const float scaleX = renderer.ConfigFloat[CONFIG_VIEWPORT_FOV_SCALE];
        const float scaleY = renderer.ConfigFloat[CONFIG_VIEWPORT_FOV_SCALE_Y];
        for (int i = 0; i < XrMaxNumEyes; ++i) {
            const XrFovf& fov = views[i].fov;
            frame.eyes[i] = {views[i].pose.position, views[i].pose.orientation,
                             {scaled_angle(fov.angleLeft, scaleX), scaled_angle(fov.angleRight, scaleX),
                              scaled_angle(fov.angleUp, scaleY), scaled_angle(fov.angleDown, scaleY)}};
        }
        frame.flags |= TrackingFrame::Eyes;
    }

    // XrTime and Wine's performance counter need not have the same epoch.
    // Only send an absolute prediction lead when the runtime can convert it.
    timespec display{}, now{};
    if ((frame.flags & TrackingFrame::Timing) && engine.ConvertTimeToTimespec &&
        engine.ConvertTimeToTimespec(engine.Instance, frame.displayTime, &display) == XR_SUCCESS &&
        clock_gettime(CLOCK_MONOTONIC, &now) == 0) {
        frame.lead = (display.tv_sec - now.tv_sec) * 1000000000LL + display.tv_nsec - now.tv_nsec;
        frame.flags |= TrackingFrame::Lead;
    }
    return frame;
}

// Space snapshots and Direct submissions arrive independently. The GL thread
// keeps a space alive while either the game or the currently shown layer uses it.
static XrSpace use_space(int id) {
    auto it = xr_spaces.find(id);
    if (it == xr_spaces.end()) return XR_NULL_HANDLE;
    it->second.used = true;
    return it->second.handle;
}

static XrSpace direct_space(uint64_t id) {
    return use_space((int)id);
}

static void retire_spaces() {
    if (!xr_spaces_updated) return;
    xr_spaces_updated = false;
    for (auto it = xr_spaces.begin(); it != xr_spaces.end();) {
        GuestSpace& space = it->second;
        // Give a delayed Direct frame one full snapshot to claim its spaces.
        if (!space.used && space.retiring) {
            xrDestroySpace(space.handle);
            it = xr_spaces.erase(it);
        } else {
            space.retiring = !space.used;
            space.used = false;
            ++it;
        }
    }
}

// The headset recenter only moves LOCAL, so standing (STAGE) games get the head's yaw and floor spot applied here
static XrPosef xr_stage_recenter = {{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};

static XrReferenceSpaceCreateInfo stage_recentered(XrReferenceSpaceCreateInfo info) {
    if (info.referenceSpaceType != XR_REFERENCE_SPACE_TYPE_STAGE) return info;
    info.referenceSpaceType = xr_module_engine.FloorType;
    if (info.referenceSpaceType != XR_REFERENCE_SPACE_TYPE_STAGE) return info;
    XrPosef pose = info.poseInReferenceSpace;
    XrQuaternionf q = xr_stage_recenter.orientation;
    float c = 1.0f - 2.0f * q.y * q.y, s = 2.0f * q.w * q.y;
    info.poseInReferenceSpace.orientation = XrQuaternionfMultiply(q, pose.orientation);
    info.poseInReferenceSpace.position.x = xr_stage_recenter.position.x + pose.position.x * c + pose.position.z * s;
    info.poseInReferenceSpace.position.z = xr_stage_recenter.position.z - pose.position.x * s + pose.position.z * c;
    return info;
}

static void recenter_stage_spaces() {
    if (xr_module_engine.FloorType != XR_REFERENCE_SPACE_TYPE_STAGE) return;
    XrPosef head = xr_module_renderer.HmdStage;
    XrQuaternionf h = head.orientation;
    // Yaw about +Y that turns -Z (OpenXR forward) to where the head faces
    float yaw = atan2f(2.0f * (h.x * h.z + h.w * h.y), 1.0f - 2.0f * (h.x * h.x + h.y * h.y));
    xr_stage_recenter.orientation = {0.0f, sinf(yaw / 2), 0.0f, cosf(yaw / 2)};
    xr_stage_recenter.position = {head.position.x, 0.0f, head.position.z};

    for (auto& it : xr_spaces) {
        GuestSpace& space = it.second;
        if (space.reference.referenceSpaceType != XR_REFERENCE_SPACE_TYPE_STAGE) continue;
        XrReferenceSpaceCreateInfo space_info = stage_recentered(space.reference);
        XrSpace output = XR_NULL_HANDLE;
        if (xrCreateReferenceSpace(xr_module_engine.Session, &space_info, &output) != XR_SUCCESS) continue;
        xrDestroySpace(space.handle);
        space.handle = output;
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
    xr_spaces_updated = false;
    xr_last_recenter = 0;
    xr_locate_spaces.clear();
    xr_location_flags.clear();
    xr_stage_recenter = {{0.0f, 0.0f, 0.0f, 1.0f}, {}};
    xr_camera_offset = {};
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
    xr_module_renderer.ConfigFloat[CONFIG_VIEWPORT_FOV_SCALE] = 1.1f * xr_fov_scale / 100.0f;
    xr_module_renderer.ConfigFloat[CONFIG_VIEWPORT_FOV_SCALE_Y] = 1.1f * xr_fov_scale_y / 100.0f;
    if (XrRendererInitFrame(&xr_module_engine, &xr_module_renderer)) {
        // Update controllers state
        XrInputUpdate(&xr_module_engine, &xr_module_input);

        if (xr_last_recenter != xr_module_renderer.RecenterCount) {
            xr_last_recenter = xr_module_renderer.RecenterCount;
            recenter_stage_spaces();
        }

        // Get poses for XrAPI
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

JNIEXPORT jint JNICALL Java_com_winlator_xr_XrActivity_submitFrame(JNIEnv *env, jobject obj, jboolean overlayOnly) {
    XrRendererEndFrame(&xr_module_renderer);
    const int content = XrRendererFinishFrame(&xr_module_engine, &xr_module_renderer, overlayOnly);
    retire_spaces();
    return content;
}

JNIEXPORT jfloatArray JNICALL Java_com_winlator_xr_XrActivity_getAxes(JNIEnv *env, jobject obj) {
    XrPosef lPose = XrInputGetPose(&xr_module_input, 0);
    XrPosef rPose = XrInputGetPose(&xr_module_input, 1);
    XrPosef lgPose = XrInputGetPose(&xr_module_input, 2);
    XrPosef rgPose = XrInputGetPose(&xr_module_input, 3);
    XrVector2f lThumbstick = XrInputGetJoystickState(&xr_module_input, 0);
    XrVector2f rThumbstick = XrInputGetJoystickState(&xr_module_input, 1);
    XrQuaternionf quat = xr_module_renderer.Projections[0].pose.orientation;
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

    jfloatArray output = env->NewFloatArray(count);
    if (output) env->SetFloatArrayRegion(output, 0, count, data);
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

    jbooleanArray output = env->NewBooleanArray(count);
    if (output) env->SetBooleanArrayRegion(output, 0, count, reinterpret_cast<const jboolean*>(data));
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
Java_com_winlator_xr_XrActivity_applyVibration(JNIEnv *, jobject, jint hand, jlong duration,
                                              jfloat amplitude, jfloat frequency) {
    if (xr_initialized && xr_module_renderer.SessionActive)
        XrInputVibrate(&xr_module_input, xr_module_engine.Session, hand, duration, amplitude, frequency);
}

JNIEXPORT void JNICALL
Java_com_winlator_xr_XrActivity_setLocateSpaces(JNIEnv *env, jobject, jintArray pairs, jboolean previewEyes) {
    // Only called on the GL thread after a complete space snapshot.
    const jsize count = env->GetArrayLength(pairs) / 2;
    xr_locate_spaces.resize(count);
    xr_location_flags.assign(count, 0);
    if (count) {
        jint* ids = env->GetIntArrayElements(pairs, nullptr);
        if (!ids) return;
        for (jsize i = 0; i < count; ++i)
            xr_locate_spaces[i] = {ids[2 * i], ids[2 * i + 1], {}, {}};
        env->ReleaseIntArrayElements(pairs, ids, JNI_ABORT);
    }
    xr_module_renderer.PreviewEyes = previewEyes;
    xr_spaces_updated = true;
}

JNIEXPORT void JNICALL
Java_com_winlator_xr_XrActivity_writeTrackingFrame(JNIEnv *env, jobject, jbyteArray packet, jint offset,
                                                   jboolean includeDisplay) {
    if (!xr_initialized || !xr_module_renderer.SessionActive || !packet || offset < 0) return;
    const size_t bytes = xr_locate_spaces.size() * sizeof(TrackingPose);
    const jsize available = env->GetArrayLength(packet) - offset;
    const size_t trailer = includeDisplay ? sizeof(TrackingFrame) + xr_location_flags.size() : 0;
    if (available < 0 || (size_t)available != bytes + trailer) return;
    if (bytes) env->SetByteArrayRegion(packet, offset, (jsize)bytes,
                                      reinterpret_cast<const jbyte*>(xr_locate_spaces.data()));
    if (includeDisplay) {
        TrackingFrame frame = trackingFrame(xr_module_engine, xr_module_renderer);
        // Keep the exact scaled frusta sent to the game alongside the poses
        // indexed by the preview's sync pixel. The image arrives frames later.
        // Like the guest, retain the last valid optics during tracking loss.
        auto& preview = xr_module_renderer.LastPreviewFov;
        if (frame.flags & TrackingFrame::Eyes) {
            preview.Valid = true;
            for (int i = 0; i < XrMaxNumEyes; ++i) preview.Eye[i] = frame.eyes[i].fov;
        }
        xr_module_renderer.PreviewFov[xr_module_renderer.FrameSync] = preview;
        // Follow the fixed WXR8 display header with one location mask per
        // pose. The WXR7 records and legacy text protocol remain unchanged.
        frame.flags |= TrackingFrame::Locations;
        offset += (jsize)bytes;
        env->SetByteArrayRegion(packet, offset, sizeof(frame), reinterpret_cast<const jbyte*>(&frame));
        if (!xr_location_flags.empty())
            env->SetByteArrayRegion(packet, offset + sizeof(frame), (jsize)xr_location_flags.size(), xr_location_flags.data());
    }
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

    for (auto& it : xr_spaces) {
        GuestSpace& space = it.second;
        XrSpace output = {};
        XrReferenceSpaceCreateInfo space_info = space.reference;
        if (!space_info.type || space_info.referenceSpaceType == XR_REFERENCE_SPACE_TYPE_VIEW) {
            continue;
        }
        space_info.poseInReferenceSpace = XrPosefMultiply(space_info.poseInReferenceSpace, offset);

        XrReferenceSpaceCreateInfo recentered = stage_recentered(space_info);
        if (xrCreateReferenceSpace(xr_module_engine.Session, &recentered, &output) != XR_SUCCESS) continue;
        xrDestroySpace(space.handle);
        space.reference = space_info;
        space.handle = output;
    }
}

// The runtime sends poses to 3 decimals, which the Pico runtime rejects as not unit length (recenter)
static void normalize_orientation(XrQuaternionf* q) {
    float len = sqrtf(q->x * q->x + q->y * q->y + q->z * q->z + q->w * q->w);
    if (len > 0.0f) { q->x /= len; q->y /= len; q->z /= len; q->w /= len; }
    else *q = {0.0f, 0.0f, 0.0f, 1.0f};
}

JNIEXPORT void JNICALL
Java_com_winlator_xr_XrActivity_updateActionSpace(JNIEnv *env, jobject thiz, jint space, jint type,
                                                  jint grip, jfloat x, jfloat y, jfloat z,
                                                  jfloat qx, jfloat qy, jfloat qz, jfloat qw) {
    if (!xr_initialized) return;
    if (!use_space(space)) {
        ALOGV("Creating action space %d", space);
        XrSpace output = {};
        XrActionSpaceCreateInfo space_info = {};
        space_info.type = XR_TYPE_ACTION_SPACE_CREATE_INFO;
        space_info.action = XrInputGetControllerAction(&xr_module_input, type, grip);
        space_info.subactionPath = XrInputGetControllerPath(&xr_module_input, type);
        space_info.poseInActionSpace.orientation.x = qx;
        space_info.poseInActionSpace.orientation.y = qy;
        space_info.poseInActionSpace.orientation.z = qz;
        space_info.poseInActionSpace.orientation.w = qw;
        normalize_orientation(&space_info.poseInActionSpace.orientation);
        space_info.poseInActionSpace.position.x = x;
        space_info.poseInActionSpace.position.y = y;
        space_info.poseInActionSpace.position.z = z;
        if (xrCreateActionSpace(xr_module_engine.Session, &space_info, &output) != XR_SUCCESS) {
            ALOGE("Failed to create action space %d", space);
            return;
        }
        xr_spaces[space] = {output, {}, true, false};
    }
}

JNIEXPORT void JNICALL
Java_com_winlator_xr_XrActivity_updateReferenceSpace(JNIEnv *env, jobject thiz, jint space,
                                                     jint type, jfloat x, jfloat y, jfloat z,
                                                     jfloat qx, jfloat qy, jfloat qz, jfloat qw) {
    if (!xr_initialized) return;
    if (!use_space(space)) {
        ALOGV("Creating reference space %d", space);
        XrSpace output = {};
        XrReferenceSpaceCreateInfo space_info = {};
        space_info.type = XR_TYPE_REFERENCE_SPACE_CREATE_INFO;
        space_info.referenceSpaceType = (XrReferenceSpaceType)type;
        space_info.poseInReferenceSpace.orientation.x = qx;
        space_info.poseInReferenceSpace.orientation.y = qy;
        space_info.poseInReferenceSpace.orientation.z = qz;
        space_info.poseInReferenceSpace.orientation.w = qw;
        normalize_orientation(&space_info.poseInReferenceSpace.orientation);
        space_info.poseInReferenceSpace.position.x = x;
        space_info.poseInReferenceSpace.position.y = y;
        space_info.poseInReferenceSpace.position.z = z;
        XrReferenceSpaceCreateInfo recentered = stage_recentered(space_info);
        if (xrCreateReferenceSpace(xr_module_engine.Session, &recentered, &output) != XR_SUCCESS) {
            ALOGE("Failed to create reference space %d", space);
            return;
        }
        xr_spaces[space] = {output, space_info, true, false};
    }
}

}
