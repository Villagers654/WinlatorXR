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

#include "engine.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static bool XrEngineHasExtension(const XrExtensionProperties* available, uint32_t count, const char* name)
{
    for (uint32_t i = 0; i < count; i++)
    {
        if (strcmp(available[i].extensionName, name) == 0)
        {
            return true;
        }
    }
    return false;
}

XrResult XrEngineInit(struct XrEngine* engine, void* system, const char* name, int version) {
    if (engine->Initialized)
        return XR_SUCCESS;
    // The caller has initialized the headset-specific flags.

#ifdef ANDROID
    PFN_xrInitializeLoaderKHR xrInitializeLoaderKHR = NULL;
    xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrInitializeLoaderKHR",
                          (PFN_xrVoidFunction *) &xrInitializeLoaderKHR);
    if (xrInitializeLoaderKHR != NULL) {
        xrJava *java = (xrJava *) system;
        XrLoaderInitInfoAndroidKHR loader_info;
        memset(&loader_info, 0, sizeof(loader_info));
        loader_info.type = XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR;
        loader_info.next = NULL;
        loader_info.applicationVM = java->vm;
        loader_info.applicationContext = java->activity;
        XrResult loaded = xrInitializeLoaderKHR((XrLoaderInitInfoBaseHeaderKHR *) &loader_info);
        if (XR_FAILED(loaded)) return loaded;
    }
#endif

    int count = 0;
    const char *extensions[32];
#ifdef XR_USE_GRAPHICS_API_OPENGL_ES
    extensions[count++] = XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME;
#endif
    // A generic Android headset may not expose the Meta or Pico extensions.
    // Only request advertised features and guard their later use with the same flags.
    bool android_instance = engine->PlatformFlag[PLATFORM_EXTENSION_INSTANCE];
    bool refresh_rate = engine->PlatformFlag[PLATFORM_EXTENSION_REFRESHRATE];
    bool convert_time = false;
    // A new instance can advertise a different set after a restart.
    for (int i = PLATFORM_EXTENSION_INSTANCE; i < PLATFORM_MAX; ++i)
        engine->PlatformFlag[i] = false;
    uint32_t available_count = 0;
    if ((xrEnumerateInstanceExtensionProperties(NULL, 0, &available_count, NULL) == XR_SUCCESS) && (available_count > 0)) {
        XrExtensionProperties* available = calloc(available_count, sizeof(XrExtensionProperties));
        if (available != NULL) {
            for (uint32_t i = 0; i < available_count; i++) {
                available[i].type = XR_TYPE_EXTENSION_PROPERTIES;
            }
            if (xrEnumerateInstanceExtensionProperties(NULL, available_count, &available_count, available) == XR_SUCCESS) {
                convert_time = XrEngineHasExtension(available, available_count, XR_KHR_CONVERT_TIMESPEC_TIME_EXTENSION_NAME);
                if (convert_time)
                    extensions[count++] = XR_KHR_CONVERT_TIMESPEC_TIME_EXTENSION_NAME;
                if (XrEngineHasExtension(available, available_count, XR_EXT_LOCAL_FLOOR_EXTENSION_NAME)) {
                    engine->PlatformFlag[PLATFORM_EXTENSION_LOCAL_FLOOR] = true;
                    extensions[count++] = XR_EXT_LOCAL_FLOOR_EXTENSION_NAME;
                }
                if (XrEngineHasExtension(available, available_count, XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME)) {
                    engine->PlatformFlag[PLATFORM_EXTENSION_CYLINDER] = true;
                    extensions[count++] = XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME;
                }
#ifdef ANDROID
                engine->PlatformFlag[PLATFORM_EXTENSION_INSTANCE] = android_instance &&
                        XrEngineHasExtension(available, available_count, XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME);
                if (engine->PlatformFlag[PLATFORM_EXTENSION_INSTANCE])
                    extensions[count++] = XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME;
                if (XrEngineHasExtension(available, available_count, XR_FB_PASSTHROUGH_EXTENSION_NAME)) {
                    engine->PlatformFlag[PLATFORM_EXTENSION_PASSTHROUGH] = true;
                    extensions[count++] = XR_FB_PASSTHROUGH_EXTENSION_NAME;
                }
                if (XrEngineHasExtension(available, available_count, XR_EXT_PERFORMANCE_SETTINGS_EXTENSION_NAME) &&
                        XrEngineHasExtension(available, available_count, XR_KHR_ANDROID_THREAD_SETTINGS_EXTENSION_NAME)) {
                    engine->PlatformFlag[PLATFORM_EXTENSION_PERFORMANCE] = true;
                    extensions[count++] = XR_EXT_PERFORMANCE_SETTINGS_EXTENSION_NAME;
                    extensions[count++] = XR_KHR_ANDROID_THREAD_SETTINGS_EXTENSION_NAME;
                }
                engine->PlatformFlag[PLATFORM_EXTENSION_REFRESHRATE] = refresh_rate &&
                        XrEngineHasExtension(available, available_count, XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);
                if (engine->PlatformFlag[PLATFORM_EXTENSION_REFRESHRATE])
                    extensions[count++] = XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME;
                if (XrEngineHasExtension(available, available_count, XR_BD_CONTROLLER_INTERACTION_EXTENSION_NAME)) {
                    engine->PlatformFlag[PLATFORM_EXTENSION_PICO_CONTROLLERS] = true;
                    extensions[count++] = XR_BD_CONTROLLER_INTERACTION_EXTENSION_NAME;
                }
                // The bundled OpenXR headers predate the Ultra profile. It only adds paths.
                const char *ultra = "XR_BD_ultra_controller_interaction";
                if (XrEngineHasExtension(available, available_count, ultra)) {
                    engine->PlatformFlag[PLATFORM_EXTENSION_PICO_ULTRA] = true;
                    extensions[count++] = ultra;
                }
#endif
                if (XrEngineHasExtension(available, available_count, XR_FB_COMPOSITION_LAYER_SETTINGS_EXTENSION_NAME)) {
                    engine->PlatformFlag[PLATFORM_EXTENSION_LAYER_SETTINGS] = true;
                    extensions[count++] = XR_FB_COMPOSITION_LAYER_SETTINGS_EXTENSION_NAME;
                }
                if (XrEngineHasExtension(available, available_count, XR_KHR_COMPOSITION_LAYER_EQUIRECT2_EXTENSION_NAME)) {
                    engine->PlatformFlag[PLATFORM_EXTENSION_EQUIRECT] = true;
                    extensions[count++] = XR_KHR_COMPOSITION_LAYER_EQUIRECT2_EXTENSION_NAME;
                }
                // The lens-hidden area, passed on to PC VR games so they can skip drawing it
                if (XrEngineHasExtension(available, available_count, XR_KHR_VISIBILITY_MASK_EXTENSION_NAME)) {
                    engine->PlatformFlag[PLATFORM_EXTENSION_VISIBILITY_MASK] = true;
                    extensions[count++] = XR_KHR_VISIBILITY_MASK_EXTENSION_NAME;
                }
            }
            free(available);
        }
    }
    ALOGV("XR_FB_composition_layer_settings %s", engine->PlatformFlag[PLATFORM_EXTENSION_LAYER_SETTINGS] ? "enabled" : "not supported");
    ALOGV("XR_KHR_composition_layer_equirect2 %s", engine->PlatformFlag[PLATFORM_EXTENSION_EQUIRECT] ? "enabled" : "not supported");
    ALOGV("XR_KHR_visibility_mask %s", engine->PlatformFlag[PLATFORM_EXTENSION_VISIBILITY_MASK] ? "enabled" : "not supported");

    // Create the OpenXR instance.
    XrApplicationInfo app_info;
    memset(&app_info, 0, sizeof(app_info));
    strcpy(app_info.applicationName, name);
    strcpy(app_info.engineName, name);
    app_info.applicationVersion = version;
    app_info.engineVersion = version;
    app_info.apiVersion = XR_API_VERSION_1_0;

    XrInstanceCreateInfo instance_info;
    memset(&instance_info, 0, sizeof(instance_info));
    instance_info.type = XR_TYPE_INSTANCE_CREATE_INFO;
    instance_info.next = NULL;
    instance_info.createFlags = 0;
    instance_info.applicationInfo = app_info;
    instance_info.enabledApiLayerCount = 0;
    instance_info.enabledApiLayerNames = NULL;
    instance_info.enabledExtensionCount = count;
    instance_info.enabledExtensionNames = extensions;

#ifdef ANDROID
    XrInstanceCreateInfoAndroidKHR instance_info_android = {XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR};
    if (engine->PlatformFlag[PLATFORM_EXTENSION_INSTANCE])
    {
        xrJava* java = (xrJava*)system;
        instance_info_android.applicationVM = java->vm;
        instance_info_android.applicationActivity = java->activity;
        instance_info.next = (XrBaseInStructure*)&instance_info_android;
    }
#endif

    XrResult result;
    OXR(result = xrCreateInstance(&instance_info, &engine->Instance));
    if (result != XR_SUCCESS)
    {
        ALOGE("Failed to create XR instance: %d", (int)result);
        return result;
    }

    engine->ConvertTimeToTimespec = NULL;
    if (convert_time) {
        PFN_xrVoidFunction convert = NULL;
        if (xrGetInstanceProcAddr(engine->Instance, "xrConvertTimeToTimespecTimeKHR", &convert) == XR_SUCCESS)
            engine->ConvertTimeToTimespec = (PFN_xrConvertTimeToTimespecTimeKHR)convert;
    }

    XrInstanceProperties instance_properties;
    instance_properties.type = XR_TYPE_INSTANCE_PROPERTIES;
    instance_properties.next = NULL;
    result = xrGetInstanceProperties(engine->Instance, &instance_properties);
    if (XR_FAILED(result)) return result;
    ALOGV("Runtime %s: Version : %d.%d.%d", instance_properties.runtimeName,
          XR_VERSION_MAJOR(instance_properties.runtimeVersion),
          XR_VERSION_MINOR(instance_properties.runtimeVersion),
          XR_VERSION_PATCH(instance_properties.runtimeVersion));

    XrSystemGetInfo system_info;
    memset(&system_info, 0, sizeof(system_info));
    system_info.type = XR_TYPE_SYSTEM_GET_INFO;
    system_info.next = NULL;
    system_info.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;

    OXR(result = xrGetSystem(engine->Instance, &system_info, &engine->SystemId));
    if (result != XR_SUCCESS)
    {
        ALOGE("Failed to get system");
        return result;
    }

    // Get the graphics requirements.
#ifdef XR_USE_GRAPHICS_API_OPENGL_ES
    PFN_xrGetOpenGLESGraphicsRequirementsKHR pfnGetOpenGLESGraphicsRequirementsKHR = NULL;
    result = xrGetInstanceProcAddr(engine->Instance, "xrGetOpenGLESGraphicsRequirementsKHR",
                                   (PFN_xrVoidFunction*)(&pfnGetOpenGLESGraphicsRequirementsKHR));
    if (XR_FAILED(result)) return result;
    if (!pfnGetOpenGLESGraphicsRequirementsKHR) return XR_ERROR_FUNCTION_UNSUPPORTED;

    XrGraphicsRequirementsOpenGLESKHR graphics_requirements = {};
    graphics_requirements.type = XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_ES_KHR;
    result = pfnGetOpenGLESGraphicsRequirementsKHR(engine->Instance, engine->SystemId, &graphics_requirements);
    if (XR_FAILED(result)) return result;
#endif

#ifdef ANDROID

    engine->MainThreadId = gettid();
#endif
    engine->Initialized = true;
    return XR_SUCCESS;
}

void XrEngineDestroy(struct XrEngine* engine)
{
    if (engine->Instance != XR_NULL_HANDLE)
    {
        xrDestroyInstance(engine->Instance);
        engine->Instance = XR_NULL_HANDLE;
        engine->Initialized = false;
    }
}

XrResult XrEngineEnter(struct XrEngine* engine)
{
    if (engine->Session)
    {
        return XR_ERROR_SESSION_RUNNING;
    }

    // Create the OpenXR Session.
    XrSessionCreateInfo session_info;
    memset(&session_info, 0, sizeof(session_info));
#ifdef XR_USE_GRAPHICS_API_OPENGL_ES
    XrGraphicsBindingOpenGLESAndroidKHR graphics_binding_gl = {};
    graphics_binding_gl.type = XR_TYPE_GRAPHICS_BINDING_OPENGL_ES_ANDROID_KHR;
    graphics_binding_gl.next = NULL;
    graphics_binding_gl.display = eglGetCurrentDisplay();
    graphics_binding_gl.context = eglGetCurrentContext();
    // Runtimes can create a shared context from the supplied config. Passing
    // NULL for a config-backed context fails on some Android EGL drivers.
    EGLint config_id;
    if (!eglQueryContext(graphics_binding_gl.display, graphics_binding_gl.context, EGL_CONFIG_ID, &config_id))
    {
        ALOGE("Unable to query the current EGL context: %#x", eglGetError());
        return XR_ERROR_GRAPHICS_DEVICE_INVALID;
    }
    if (config_id != 0) // EGL_KHR_no_config_context reports zero.
    {
        const EGLint attributes[] = {EGL_CONFIG_ID, config_id, EGL_NONE};
        EGLint count;
        if (!eglChooseConfig(graphics_binding_gl.display, attributes, &graphics_binding_gl.config, 1, &count) || count != 1)
        {
            ALOGE("Unable to find EGL config %d for OpenXR", config_id);
            return XR_ERROR_GRAPHICS_DEVICE_INVALID;
        }
    }
    session_info.next = &graphics_binding_gl;
#endif
    session_info.type = XR_TYPE_SESSION_CREATE_INFO;
    session_info.createFlags = 0;
    session_info.systemId = engine->SystemId;

    XrResult result;
    OXR(result = xrCreateSession(engine->Instance, &session_info, &engine->Session));
    if (result != XR_SUCCESS)
    {
        ALOGE("Failed to create XR session: %d", (int)result);
        return result;
    }

    // VIEW and LOCAL are mandatory. The runtime updates the origin of these
    // spaces at a recenter's changeTime, so their handles last for the session.
    XrReferenceSpaceCreateInfo space_info = {XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    space_info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    space_info.poseInReferenceSpace.orientation.w = 1.0f;
    result = xrCreateReferenceSpace(engine->Session, &space_info, &engine->HeadSpace);
    if (result != XR_SUCCESS) return result;
    space_info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    result = xrCreateReferenceSpace(engine->Session, &space_info, &engine->CurrentSpace);
    if (result != XR_SUCCESS) return result;

    // A device may expose STAGE but refuse to create it without a boundary.
    // Keep standing games usable with a local floor, or LOCAL as a last resort.
    engine->FloorType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    space_info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_STAGE;
    if (xrCreateReferenceSpace(engine->Session, &space_info, &engine->FloorSpace) == XR_SUCCESS)
        engine->FloorType = XR_REFERENCE_SPACE_TYPE_STAGE;
    else if (engine->PlatformFlag[PLATFORM_EXTENSION_LOCAL_FLOOR])
    {
        space_info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR_EXT;
        if (xrCreateReferenceSpace(engine->Session, &space_info, &engine->FloorSpace) == XR_SUCCESS)
            engine->FloorType = XR_REFERENCE_SPACE_TYPE_LOCAL_FLOOR_EXT;
    }
    if (engine->FloorType == XR_REFERENCE_SPACE_TYPE_LOCAL) engine->FloorSpace = XR_NULL_HANDLE;
    return XR_SUCCESS;
}

void XrEngineLeave(struct XrEngine* engine)
{
    if (engine->Session)
    {
        if (engine->HeadSpace != XR_NULL_HANDLE) OXR(xrDestroySpace(engine->HeadSpace));
        if (engine->FloorSpace != XR_NULL_HANDLE) OXR(xrDestroySpace(engine->FloorSpace));
        if (engine->CurrentSpace != XR_NULL_HANDLE) OXR(xrDestroySpace(engine->CurrentSpace));
        engine->HeadSpace = XR_NULL_HANDLE;
        engine->FloorSpace = XR_NULL_HANDLE;
        engine->CurrentSpace = XR_NULL_HANDLE;
        OXR(xrDestroySession(engine->Session));
        engine->Session = XR_NULL_HANDLE;
    }
}

bool XrEngineWaitForFrame(struct XrEngine* engine)
{
    XrFrameWaitInfo wait_frame_info = {};
    wait_frame_info.type = XR_TYPE_FRAME_WAIT_INFO;
    wait_frame_info.next = NULL;

    XrFrameState frame_state = {};
    frame_state.type = XR_TYPE_FRAME_STATE;
    frame_state.next = NULL;

    XrResult result;
    OXR(result = xrWaitFrame(engine->Session, &wait_frame_info, &frame_state));
    if (XR_FAILED(result)) return false;
    engine->PredictedDisplayTime = frame_state.predictedDisplayTime;
    engine->PredictedDisplayPeriod = frame_state.predictedDisplayPeriod;
    engine->ShouldRender = frame_state.shouldRender;
    return true;
}
