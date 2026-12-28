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
package com.winlator.xr.api;

import androidx.annotation.NonNull;

import com.winlator.xr.XrActivity;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/**
 * XrAPI 0.6 with the tracking packet sent as binary instead of text: the same values in the same
 * order, as little-endian floats and ints, so neither side formats or parses numbers every frame.
 * Newer guests read an optional native display and eye data trailer after the v7 poses.
 */
public class XrVersion07 extends XrVersion06 {

    // Has to match kBinaryMagic in the runtime's WinXrApiUDP.cpp
    private static final byte[] MAGIC = {'W', 'X', 'R', 7};
    private static final int HEADER_BYTES = MAGIC.length + 12 * 4 + 4 * 4;
    private static final int FRAME_BYTES = 128; // TrackingFrame in main.cpp

    @Override
    public void dataReceived(PortIntent intent, @NonNull String message) {
        if (intent != PortIntent.HMD_STATE || !message.startsWith("H ")) {
            super.dataReceived(intent, message);
            return;
        }

        // H <hand mask> <amplitude in millionths> <ns> <microhertz>.
        // Integer fields avoid locale-dependent decimal separators. A duration
        // of -1 requests the runtime minimum, and zero cancels the pulse.
        String[] fields = message.split(" ", 6);
        if (fields.length != 5) return;
        try {
            int hands = Integer.parseInt(fields[1]);
            int amplitude = Integer.parseInt(fields[2]);
            long duration = Long.parseLong(fields[3]);
            long frequency = Long.parseLong(fields[4]);
            if (hands < 1 || hands > 3 || amplitude < 0 || amplitude > 1_000_000 ||
                    duration < -1 || frequency < 0) return;
            XrActivity instance = XrActivity.getInstance();
            if (instance != null && !XrActivity.isShutDown()) {
                instance.vibrateGameControllers(hands, duration, amplitude / 1_000_000f, frequency / 1_000_000f);
            }
        } catch (NumberFormatException ignored) {
            // Ignore malformed datagrams without changing the active pulse.
        }
    }

    @Override
    public byte[] encodeBinary(@NonNull float[] axes, @NonNull boolean[] buttons, int clientIndex) {
        XrActivity instance = XrActivity.getInstance();
        // One XrSpaceLocationFlags byte per requested pair follows the display trailer.
        ByteBuffer out = ByteBuffer.allocate(HEADER_BYTES + poseCount * POSE_BYTES + FRAME_BYTES + poseCount);
        out.order(ByteOrder.LITTLE_ENDIAN);
        out.put(MAGIC);
        out.putFloat(axes[ControllerAxis.L_THUMBSTICK_X.ordinal()]);
        out.putFloat(axes[ControllerAxis.L_THUMBSTICK_Y.ordinal()]);
        out.putFloat(axes[ControllerAxis.R_THUMBSTICK_X.ordinal()]);
        out.putFloat(axes[ControllerAxis.R_THUMBSTICK_Y.ordinal()]);
        out.putFloat(axes[ControllerAxis.L_TRIGGER.ordinal()]);
        out.putFloat(axes[ControllerAxis.L_SQUEEZE.ordinal()]);
        out.putFloat(axes[ControllerAxis.R_TRIGGER.ordinal()]);
        out.putFloat(axes[ControllerAxis.R_SQUEEZE.ordinal()]);
        out.putFloat(axes[ControllerAxis.HMD_IPD.ordinal()]);
        out.putFloat(axes[ControllerAxis.HMD_FOVX.ordinal()]);
        out.putFloat(axes[ControllerAxis.HMD_FOVY.ordinal()]);
        out.putFloat(instance.getDisplayRefreshRate());
        out.putInt((int)axes[ControllerAxis.HMD_SYNC.ordinal()]);
        out.putInt((int)axes[ControllerAxis.HMD_RECENTER.ordinal()]);

        int buttonBits = 0;
        for (int i = 0; i < GUEST_BUTTON_COUNT; i++) {
            if (buttons[i]) buttonBits |= 1 << i;
        }
        out.putInt(buttonBits);
        out.putInt(poseCount);
        instance.writeTrackingFrame(out.array(), out.position(), true);
        return out.array();
    }
}
