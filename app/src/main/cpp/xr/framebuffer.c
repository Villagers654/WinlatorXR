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

#include "framebuffer.h"

#if XR_USE_GRAPHICS_API_OPENGL_ES
#include <GLES3/gl3.h>
#include <GLES3/gl3ext.h>
#endif

#include <stdlib.h>
#include <string.h>

bool XrFramebufferCreate(struct XrFramebuffer *framebuffer, XrSession session, int width, int height)
{
    memset(framebuffer, 0, sizeof(*framebuffer));

#if XR_USE_GRAPHICS_API_OPENGL_ES
    return XrFramebufferCreateGL(framebuffer, session, width, height, 0);
#else
    return false;
#endif
}

bool XrFramebufferCreateStatic(struct XrFramebuffer *framebuffer, XrSession session, int width, int height)
{
    memset(framebuffer, 0, sizeof(*framebuffer));

#if XR_USE_GRAPHICS_API_OPENGL_ES
    return XrFramebufferCreateGL(framebuffer, session, width, height, XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT);
#else
    return false;
#endif
}

void XrFramebufferDestroy(struct XrFramebuffer *framebuffer)
{
#if XR_USE_GRAPHICS_API_OPENGL_ES
    if (framebuffer->GLFrameBuffers)
    {
        GL(glDeleteFramebuffers(framebuffer->SwapchainLength, framebuffer->GLFrameBuffers));
    }
    free(framebuffer->GLFrameBuffers);
#endif
    if (framebuffer->Handle != XR_NULL_HANDLE)
    {
        OXR(xrDestroySwapchain(framebuffer->Handle));
    }
    free(framebuffer->SwapchainImage);
    memset(framebuffer, 0, sizeof(*framebuffer));
}

bool XrFramebufferAcquire(struct XrFramebuffer *framebuffer)
{
    if (framebuffer->Handle == XR_NULL_HANDLE) return false;
    XrResult result;
    if (!framebuffer->Acquired)
    {
        XrSwapchainImageAcquireInfo acquire_info = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO, NULL};
        OXR(result = xrAcquireSwapchainImage(framebuffer->Handle, &acquire_info, &framebuffer->SwapchainIndex));
        if (XR_FAILED(result)) return false;
        framebuffer->Acquired = true;
    }

    // xrWaitSwapchainImage always waits on the oldest outstanding acquisition.
    // Keep the same index across timeouts, with a bounded 11 ms wait per frame.
    if (!framebuffer->Ready)
    {
        XrSwapchainImageWaitInfo wait_info = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, NULL, 11000000};
        OXR(result = xrWaitSwapchainImage(framebuffer->Handle, &wait_info));
        if (result == XR_TIMEOUT_EXPIRED || XR_FAILED(result)) return false;
        framebuffer->Ready = true;
    }

    XrFramebufferSetCurrent(framebuffer);

#if XR_USE_GRAPHICS_API_OPENGL_ES
    GL(glEnable(GL_SCISSOR_TEST));
    GL(glViewport(0, 0, framebuffer->Width, framebuffer->Height));
    GL(glClearColor(0.0f, 0.0f, 0.0f, 0.0f));
    GL(glScissor(0, 0, framebuffer->Width, framebuffer->Height));
    GL(glClear(GL_COLOR_BUFFER_BIT));
    GL(glScissor(0, 0, 0, 0));
    GL(glDisable(GL_SCISSOR_TEST));
#endif
    return true;
}

bool XrFramebufferRelease(struct XrFramebuffer *framebuffer)
{
    if (!framebuffer->Ready) return false;
    const GLenum depthAttachment[1] = {GL_DEPTH_ATTACHMENT};
    glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, depthAttachment);
    XrSwapchainImageReleaseInfo release_info = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO, NULL};
    XrResult result;
    OXR(result = xrReleaseSwapchainImage(framebuffer->Handle, &release_info));
    if (XR_FAILED(result)) return false;
    framebuffer->Ready = false;
    framebuffer->Acquired = false;
    return true;
}

void XrFramebufferSetCurrent(struct XrFramebuffer *framebuffer)
{
#if XR_USE_GRAPHICS_API_OPENGL_ES
    GL(glBindFramebuffer(GL_FRAMEBUFFER, framebuffer->GLFrameBuffers[framebuffer->SwapchainIndex]));
#endif
}

#if XR_USE_GRAPHICS_API_OPENGL_ES
#define GL_FRAMEBUFFER_SRGB               0x8DB9
bool XrFramebufferCreateGL(struct XrFramebuffer *framebuffer, XrSession session, int width, int height,
                           XrSwapchainCreateFlags create_flags)
{
    // GLES only accepts this toggle with EXT_sRGB_write_control. Otherwise
    // writes are always encoded and glDisable leaves GL_INVALID_ENUM behind.
    const char *extensions = (const char *)glGetString(GL_EXTENSIONS);
    if (extensions && strstr(extensions, "GL_EXT_sRGB_write_control"))
        glDisable(GL_FRAMEBUFFER_SRGB);
    XrSwapchainCreateInfo swapchain_info;
    memset(&swapchain_info, 0, sizeof(swapchain_info));
    swapchain_info.type = XR_TYPE_SWAPCHAIN_CREATE_INFO;
    swapchain_info.sampleCount = 1;
    swapchain_info.width = width;
    swapchain_info.height = height;
    swapchain_info.faceCount = 1;
    swapchain_info.mipCount = 1;
    swapchain_info.arraySize = 1;
    swapchain_info.createFlags = create_flags;

    framebuffer->Width = swapchain_info.width;
    framebuffer->Height = swapchain_info.height;

    // Create the color swapchain.
    swapchain_info.format = GL_SRGB8_ALPHA8;
    swapchain_info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    XrResult result;
    OXR(result = xrCreateSwapchain(session, &swapchain_info, &framebuffer->Handle));
    if (XR_FAILED(result)) return false;
    OXR(result = xrEnumerateSwapchainImages(framebuffer->Handle, 0, &framebuffer->SwapchainLength, NULL));
    if (XR_FAILED(result) || !framebuffer->SwapchainLength) goto fail;
    framebuffer->SwapchainImage = calloc(framebuffer->SwapchainLength, sizeof(XrSwapchainImageOpenGLESKHR));
    if (!framebuffer->SwapchainImage) goto fail;

    // Populate the swapchain image array.
    for (uint32_t i = 0; i < framebuffer->SwapchainLength; i++)
    {
        XrSwapchainImageOpenGLESKHR* swapchain = (XrSwapchainImageOpenGLESKHR*)framebuffer->SwapchainImage;
        swapchain[i].type = XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR;
        swapchain[i].next = NULL;
    }
    OXR(result = xrEnumerateSwapchainImages(framebuffer->Handle, framebuffer->SwapchainLength,
                                            &framebuffer->SwapchainLength,
                                            (XrSwapchainImageBaseHeader*)framebuffer->SwapchainImage));
    if (XR_FAILED(result) || !framebuffer->SwapchainLength) goto fail;

    framebuffer->GLFrameBuffers = calloc(framebuffer->SwapchainLength, sizeof(GLuint));
    if (!framebuffer->GLFrameBuffers) goto fail;
    // Creating a menu overlay can happen while the screen is still being drawn.
    GLint previous_framebuffer;
    GL(glGetIntegerv(GL_FRAMEBUFFER_BINDING, &previous_framebuffer));
    for (uint32_t i = 0; i < framebuffer->SwapchainLength; i++)
    {
        GLuint color_texture = ((XrSwapchainImageOpenGLESKHR*)framebuffer->SwapchainImage)[i].image;

        // Create the frame buffer.
        GL(glGenFramebuffers(1, &framebuffer->GLFrameBuffers[i]));
        if (!framebuffer->GLFrameBuffers[i]) goto fail;
        GL(glBindFramebuffer(GL_FRAMEBUFFER, framebuffer->GLFrameBuffers[i]));
        GL(glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                                  color_texture, 0));
        GL(GLenum renderFramebufferStatus = glCheckFramebufferStatus(GL_FRAMEBUFFER));
        GL(glBindFramebuffer(GL_FRAMEBUFFER, previous_framebuffer));
        if (renderFramebufferStatus != GL_FRAMEBUFFER_COMPLETE)
        {
            ALOGE("Incomplete frame buffer object: %d", renderFramebufferStatus);
            goto fail;
        }
    }

    return true;

fail:
    XrFramebufferDestroy(framebuffer);
    return false;
}
#endif
