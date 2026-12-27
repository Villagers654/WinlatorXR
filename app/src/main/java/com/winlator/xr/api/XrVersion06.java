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

import android.util.Pair;

import androidx.annotation.NonNull;

import com.winlator.xr.XrActivity;

import java.util.ArrayList;
import java.util.Locale;
import java.util.concurrent.atomic.AtomicReference;

public class XrVersion06 extends XrVersion05 {

    protected final ArrayList<Pair<Integer, Integer>> spaces = new ArrayList<>();

    private final AtomicReference<String[]> pendingSpaces = new AtomicReference<>();

    private static final long[] POW10 = {1, 10, 100, 1000, 10000, 100000};

    @Override
    public void dataReceived(PortIntent intent, @NonNull String message) {
        if (intent != PortIntent.HMD_STATE) {
            super.dataReceived(intent, message);
            return;
        }

        // Single tokenization pass: parseAppInputValues() reads the leading AppInput
        // values into `input`, and we continue reading the remaining tokens (reference/
        // action/locate space data) from the same array instead of re-scanning the
        // message from scratch.
        String[] parts = parseAppInputValues(message);
        if (parts.length <= input.length) return;

        // The renderer iterates these native spaces while locating poses and drawing
        // direct layers. Only change them between frames, on the same GL thread.
        // Space updates are complete snapshots. Keep just the newest while paused.
        XrActivity instance = XrActivity.getInstance();
        var view = instance == null ? null : instance.getXServerView();
        if (view == null || XrActivity.isShutDown()) return;
        if (pendingSpaces.getAndSet(parts) != null) return;
        view.queueEvent(() -> {
            String[] latest = pendingSpaces.getAndSet(null);
            if (XrActivity.isShutDown() || XrActivity.getInstance() != instance) return;
            try {
                updateSpaces(instance, latest);
            } catch (IllegalArgumentException | IndexOutOfBoundsException e) {
                System.err.println("Invalid XrAPI space data: " + e.getMessage());
            }
        });
    }

    private void updateSpaces(XrActivity instance, String[] parts) {
        int idx = input.length;

        // Process reference spaces
        if (idx < parts.length) {
            int count = Integer.parseInt(parts[idx++]);
            if (count < 0 || count > (parts.length - idx) / 9) return;
            for (int i = 0; i < count; i++) {
                int space = Integer.parseInt(parts[idx++]);
                int type = Integer.parseInt(parts[idx++]);
                Pose p = parsePose(parts, idx);
                idx += 7;
                instance.updateReferenceSpace(space, type, p.x, p.y, p.z, p.qx, p.qy, p.qz, p.qw);
            }
        }

        // Process action spaces
        if (idx < parts.length) {
            int count = Integer.parseInt(parts[idx++]);
            if (count < 0 || count > (parts.length - idx) / 10) return;
            for (int i = 0; i < count; i++) {
                int space = Integer.parseInt(parts[idx++]);
                int type = Integer.parseInt(parts[idx++]);
                int grip = Integer.parseInt(parts[idx++]);
                Pose p = parsePose(parts, idx);
                idx += 7;
                instance.updateActionSpace(space, type, grip, p.x, p.y, p.z, p.qx, p.qy, p.qz, p.qw);
            }
        }

        // Process locate spaces
        if (idx < parts.length) {
            synchronized (spaces) {
                int count = Integer.parseInt(parts[idx++]);
                if (count < 0 || count > (parts.length - idx) / 2) return;
                int end = idx + 2 * count;
                boolean stereo = end < parts.length && "WXR8".equals(parts[end]);
                boolean changed = count != spaces.size();
                for (int i = 0; i < count; i++) {
                    int a = Integer.parseInt(parts[idx++]);
                    int b = Integer.parseInt(parts[idx++]);
                    if (i >= spaces.size()) {
                        spaces.add(new Pair<>(a, b));
                    } else if (spaces.get(i).first != a || spaces.get(i).second != b) {
                        spaces.set(i, new Pair<>(a, b));
                        changed = true;
                    }
                }
                if (changed) {
                    while (spaces.size() > count) spaces.remove(spaces.size() - 1);
                    instance.clearLocateSpaces();
                    for (Pair<Integer, Integer> pair : spaces) instance.addLocateSpace(pair.first, pair.second);
                }
                instance.finishSpaceUpdate(stereo);
            }
        }
    }

    @Override
    public String encode(@NonNull float[] axes, @NonNull boolean[] buttons, int clientIndex) {
        // One builder and no String.format: this runs every VR frame, and format made a Formatter
        // and several strings for each of the forty-odd numbers in the packet
        XrActivity instance = XrActivity.getInstance();
        StringBuilder out = new StringBuilder(512);
        out.append(MSG_CLIENT).append(clientIndex);
        appendFixed(out.append(' '), axes[ControllerAxis.L_THUMBSTICK_X.ordinal()], 2, false);
        appendFixed(out.append(' '), axes[ControllerAxis.L_THUMBSTICK_Y.ordinal()], 2, false);
        appendFixed(out.append(' '), axes[ControllerAxis.R_THUMBSTICK_X.ordinal()], 2, false);
        appendFixed(out.append(' '), axes[ControllerAxis.R_THUMBSTICK_Y.ordinal()], 2, false);
        appendFixed(out.append(' '), axes[ControllerAxis.L_TRIGGER.ordinal()], 2, false);
        appendFixed(out.append(' '), axes[ControllerAxis.L_SQUEEZE.ordinal()], 2, false);
        appendFixed(out.append(' '), axes[ControllerAxis.R_TRIGGER.ordinal()], 2, false);
        appendFixed(out.append(' '), axes[ControllerAxis.R_SQUEEZE.ordinal()], 2, false);
        appendFixed(out.append(' '), axes[ControllerAxis.HMD_IPD.ordinal()], 4, false);
        appendFixed(out.append(' '), axes[ControllerAxis.HMD_FOVX.ordinal()], 2, false);
        appendFixed(out.append(' '), axes[ControllerAxis.HMD_FOVY.ordinal()], 2, false);
        appendFixed(out.append(' '), instance.getDisplayRefreshRate(), 2, false);
        out.append(' ').append((int)axes[ControllerAxis.HMD_SYNC.ordinal()]);
        out.append(' ').append((int)axes[ControllerAxis.HMD_RECENTER.ordinal()]);

        out.append(' ');
        for (int i = 0; i < GUEST_BUTTON_COUNT; i++) {
            out.append(buttons[i] ? 'T' : 'F');
        }

        out.append(' ');
        synchronized (spaces) {
            out.append(spaces.size()).append(' ');
            for (Pair<Integer, Integer> space : spaces) {
                out.append(space.first).append(' ');
                out.append(space.second).append(' ');
                float[] pose = instance.getPose(space.first, space.second);
                if (pose.length != 7) pose = new float[7];
                for (float f : pose) {
                    // Five decimals: at three, a quaternion was rounded to about a twentieth of a degree
                    appendFixed(out, f, 5, true);
                    out.append(' ');
                }
                float[] velocity = instance.getPoseVelocity(space.first, space.second);
                if (velocity.length != 7) velocity = new float[7];
                for (float f : velocity) {
                    appendFixed(out, f, 3, true);
                    out.append(' ');
                }
            }
        }
        return out.toString();
    }

    /**
     * Appends value with a fixed number of decimals, as "%.Nf" would. With trimWhole a value that
     * rounds to a whole number is written without its decimals, which keeps the pose list short:
     * a pair that could not be located goes out as plain zeros.
     */
    static void appendFixed(StringBuilder out, float value, int decimals, boolean trimWhole) {
        if (Float.isNaN(value) || Float.isInfinite(value) || Math.abs(value) >= 1e9f) {
            out.append(String.format(Locale.US, "%." + decimals + "f", value));
            return;
        }
        long scale = POW10[decimals];
        long scaled = Math.round(Math.abs((double)value) * scale);
        if (value < 0) out.append('-');
        out.append(scaled / scale);
        long fraction = scaled % scale;
        if (trimWhole && fraction == 0) return;
        out.append('.');
        for (long digit = scale / 10; digit > 0; digit /= 10) {
            out.append((char)('0' + (fraction / digit) % 10));
        }
    }

    private Pose parsePose(String[] parts, int idx) {
        Pose output = new Pose();
        output.x = Float.parseFloat(parts[idx]);
        output.y = Float.parseFloat(parts[idx + 1]);
        output.z = Float.parseFloat(parts[idx + 2]);
        output.qx = Float.parseFloat(parts[idx + 3]);
        output.qy = Float.parseFloat(parts[idx + 4]);
        output.qz = Float.parseFloat(parts[idx + 5]);
        output.qw = Float.parseFloat(parts[idx + 6]);
        if (!(Float.isFinite(output.x) && Float.isFinite(output.y) && Float.isFinite(output.z)
                && Float.isFinite(output.qx) && Float.isFinite(output.qy) && Float.isFinite(output.qz)
                && Float.isFinite(output.qw))) throw new IllegalArgumentException("Non-finite space pose");
        return output;
    }
}
