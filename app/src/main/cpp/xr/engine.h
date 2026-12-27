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

#pragma once

#include "openxr.h"

#if defined(_DEBUG)
void GLCheckErrors(const char* file, int line);
void OXRCheckErrors(XrResult result, const char* file, int line);

#define GL(func) func; GLCheckErrors(__FILE__ , __LINE__);
#define OXR(func) OXRCheckErrors(func, __FILE__ , __LINE__);
#else
#define GL(func) func;
#define OXR(func) func;
#endif

enum
{
    XrFrameSyncStep = 12
};
enum
{
    XrMaxFrameSync = 256
};
enum
{
  XrMaxLayerCount = 9  // 5 of the app's, plus the direct transport's quads
};
enum
{
  XrMaxNumEyes = 2
};

enum XrPlatformFlag
{
  PLATFORM_CONTROLLER_PICO,
  PLATFORM_EXTENSION_INSTANCE,
  PLATFORM_EXTENSION_PASSTHROUGH,
  PLATFORM_EXTENSION_PERFORMANCE,
  PLATFORM_EXTENSION_THREAD_SETTINGS,
  PLATFORM_EXTENSION_REFRESHRATE,
  PLATFORM_EXTENSION_LAYER_SETTINGS,
  PLATFORM_EXTENSION_EQUIRECT,
  PLATFORM_EXTENSION_CYLINDER,
  PLATFORM_EXTENSION_VISIBILITY_MASK,
  PLATFORM_EXTENSION_PICO_CONTROLLERS,
  PLATFORM_EXTENSION_PICO_ULTRA,
  PLATFORM_EXTENSION_TIMESPEC,
  PLATFORM_MAX
};

typedef union
{
  XrCompositionLayerProjection projection;
  XrCompositionLayerQuad quad;
  XrCompositionLayerCylinderKHR cylinder;
  XrCompositionLayerEquirect2KHR equirect;
  XrCompositionLayerPassthroughFB passthrough;
} XrCompositorLayer;

#ifdef ANDROID
typedef struct
{
  jobject activity;
  JNIEnv* env;
  JavaVM* vm;
} xrJava;
#endif

struct XrEngine {
    XrInstance Instance;
    XrSession Session;
    XrSystemId SystemId;

    XrSpace CurrentSpace;
    XrSpace FakeSpace;
    XrSpace HeadSpace;
    XrSpace StageSpace;

    XrTime PredictedDisplayTime;
    XrDuration PredictedDisplayPeriod;
    XrBool32 ShouldRender;
    PFN_xrConvertTimespecTimeToTimeKHR ConvertTime;

    bool RefreshRateChecked;

    bool PlatformFlag[PLATFORM_MAX];
    bool Initialized;
};

XrResult XrEngineInit(struct XrEngine* engine, void* system, const char* name, int version);
void XrEngineDestroy(struct XrEngine* engine);
XrResult XrEngineEnter(struct XrEngine* engine);
void XrEngineLeave(struct XrEngine* engine);
bool XrEngineWaitForFrame(struct XrEngine* engine);
bool XrEnginePredictionLead(const struct XrEngine* engine, XrDuration* lead);
