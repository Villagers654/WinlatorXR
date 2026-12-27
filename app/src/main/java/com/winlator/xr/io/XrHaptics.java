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
package com.winlator.xr.io;

import android.content.Intent;
import android.util.Pair;

import com.drbeef.externalhapticsservice.HapticServiceClient;
import com.drbeef.externalhapticsservice.HapticsConstants;
import com.winlator.xr.XrActivity;
import com.winlator.xr.api.XrAPI;
import com.winlator.xr.api.XrInterface;

import java.util.Vector;
import java.util.concurrent.atomic.AtomicReferenceArray;

public class XrHaptics {
    private boolean isExternalHapticsRunning = false;
    private final float[] lastVibration = new float[2];
    private final Vector<HapticServiceClient> externalHapticsServiceClients = new Vector<>();
    private final XrInterface.AppInput[] haptics = {XrInterface.AppInput.L_HAPTICS, XrInterface.AppInput.R_HAPTICS};

    // Socket input and emulated mouse clicks can originate off the OpenXR
    // thread. Keep only the most recent command for each hand until update().
    private static final class Pulse {
        final long duration;
        final float amplitude, frequency;

        Pulse(long duration, float amplitude, float frequency) {
            this.duration = duration;
            this.amplitude = amplitude;
            this.frequency = frequency;
        }
    }

    private static final AtomicReferenceArray<Pulse> pending = new AtomicReferenceArray<>(2);

    public static void vibrate(int millis, int hand, float amplitude) {
        if (hand < 0 || hand >= pending.length() || !Float.isFinite(amplitude) || millis < -1) return;
        long duration = millis == -1 ? -1L : millis * 1_000_000L;
        pending.set(hand, new Pulse(duration, Math.min(1.0f, Math.max(0.0f, amplitude)), 150));
    }

    /** WXR8 uses integer millionths so the guest's numeric locale cannot affect the wire. */
    public static void receive(String message) {
        String[] parts = message.split("\\s+");
        if (parts.length != 5 || !"H".equals(parts[0])) return;
        try {
            int mask = Integer.parseInt(parts[1]);
            int amplitude = Integer.parseInt(parts[2]);
            long duration = Long.parseLong(parts[3]);
            long frequency = Long.parseLong(parts[4]);
            if (mask < 1 || mask > 3 || amplitude < 0 || amplitude > 1_000_000 ||
                    duration < -1 || frequency < 0) return;
            Pulse pulse = new Pulse(duration, amplitude / 1_000_000f, frequency / 1_000_000f);
            for (int hand = 0; hand < pending.length(); hand++) {
                if ((mask & (1 << hand)) != 0) pending.set(hand, pulse);
            }
        } catch (NumberFormatException ignored) {}
    }

    public XrHaptics() {
        Vector<Pair<String, String>> externalHapticsServiceDetails = new Vector<>();
        externalHapticsServiceDetails.add(Pair.create(HapticsConstants.BHAPTICS_PACKAGE, HapticsConstants.BHAPTICS_ACTION_FILTER));
        externalHapticsServiceDetails.add(Pair.create(HapticsConstants.FORCETUBE_PACKAGE, HapticsConstants.FORCETUBE_ACTION_FILTER));
        for (Pair<String, String> serviceDetail : externalHapticsServiceDetails) {
            Intent intent = new Intent(serviceDetail.second).setPackage(serviceDetail.first);
            HapticServiceClient client = new HapticServiceClient(XrActivity.getInstance(), (state, desc) -> {}, intent);
            client.bindService();
            externalHapticsServiceClients.add(client);
        }
    }

    public void unload() {
        for (int i = 0; i < pending.length(); i++) pending.set(i, null);
        try {
            for (HapticServiceClient externalHapticsServiceClient : externalHapticsServiceClients) {
                externalHapticsServiceClient.stopBinding();
            }
        } catch (Exception e) {
            e.printStackTrace();
        }
    }

    public void update(XrAPI xrAPI) {
        String[] sendEvent = defineHaptics(xrAPI);
        updateExternalHaptics(sendEvent);
    }

    private String[] defineHaptics(XrAPI xrAPI) {
        String[] sendEvent = {null, null};
        for (int i = 0; i < haptics.length; i++) {
            XrInterface.AppInput haptic = haptics[i];
            Pulse pulse = pending.getAndSet(i, null);
            if (pulse != null) {
                XrActivity.getInstance().applyHaptic(i, pulse.duration, pulse.amplitude, pulse.frequency);
                if (pulse.duration != 0 && pulse.amplitude > 0) sendEvent[i] = "pistol_fire";
                xrAPI.setValue(haptic, 0.0f);
                lastVibration[i] = 0.0f;
                continue;
            }
            float value = xrAPI.getValue(haptic);
            if (value > 0.0f) {
                // External haptics (scheme from Doom3Quest)
                if (lastVibration[i] < value) {
                    sendEvent[i] = value > 1 ? "shotgun_fire" : "pistol_fire";
                }
                // Controller haptics
                XrActivity.getInstance().applyHaptic(i, 1_000_000L, Math.min(value, 1.0f), 150);
                xrAPI.setValue(haptic, value - 0.1f);
                lastVibration[i] = value;
            } else {
                xrAPI.setValue(haptic, 0.0f);
                lastVibration[i] = 0.0f;
            }
        }
        return sendEvent;
    }

    private void updateExternalHaptics(String[] sendEvent) {
        for (HapticServiceClient externalHapticsServiceClient : externalHapticsServiceClients) {
            if (externalHapticsServiceClient.hasService()) {
                try {
                    if (isExternalHapticsRunning != XrActivity.isUDP) {
                        if (XrActivity.isUDP) {
                            externalHapticsServiceClient.getHapticsService().hapticEnable();
                        } else {
                            externalHapticsServiceClient.getHapticsService().hapticDisable();
                        }
                    } else if (isExternalHapticsRunning) {
                        for (int i = 0; i < haptics.length; i++) {
                            if (sendEvent[i] != null) {
                                externalHapticsServiceClient.getHapticsService().hapticEvent("Doom3Quest", sendEvent[i], i + 1, 0, 100, 0, 0);
                            }
                        }
                        externalHapticsServiceClient.getHapticsService().hapticFrameTick();
                    }
                } catch (Exception e) {
                    e.printStackTrace();
                }
            }
        }
        isExternalHapticsRunning = XrActivity.isUDP;
    }
}
