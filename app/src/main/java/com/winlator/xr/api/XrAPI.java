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
import android.content.Context;
import android.os.Build;

import com.winlator.cmod.EmbeddedRuntime;
import com.winlator.cmod.xserver.XServer;
import com.winlator.xr.XrActivity;

import java.io.File;
import java.io.IOException;
import java.net.DatagramPacket;
import java.net.DatagramSocket;
import java.net.InetAddress;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

public class XrAPI implements XrInterface, AutoCloseable {

    private static final int BUFFER_SIZE = 16384;
    private final File directory;
    private static final String SYSTEM_FILE = "system";
    private static final String MASK_FILE = "mask";
    private static final String VERSION_FILE = "version";

    private XrInterface impl = null;
    // OXRWXR is a local IPv4 peer. Tracking never needs a network interface.
    private final InetAddress localAddress = InetAddress.getByName("127.0.0.1");
    private final DatagramSocket socket = new DatagramSocket(0, localAddress);
    private final DatagramSocket[] listeners = new DatagramSocket[PortIntent.values().length];

    // Reused for sendAsync() instead of spawning a new OS thread every VR frame.
    private final ExecutorService sendExecutor = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "XrAPI-Send");
        t.setDaemon(true);
        return t;
    });

    public XrAPI(Context context) throws IOException {
        directory = EmbeddedRuntime.xrDirectory(context);
    }

    private static void publish(Path file, String data) throws IOException {
        Path stage = file.resolveSibling(file.getFileName() + ".new");
        Files.deleteIfExists(stage);
        Files.write(stage, data.getBytes(StandardCharsets.US_ASCII));
        Files.move(stage, file, StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.ATOMIC_MOVE);
    }

    // The startup worker and GL thread can both publish the display size.
    public static synchronized void writeSystemInfo(XrActivity activity) throws IOException {
        Path dir = EmbeddedRuntime.xrDirectory(activity).toPath();
        String info = "";
        info += Build.MANUFACTURER.toUpperCase() + "\n";
        info += Build.PRODUCT.toUpperCase() + "\n";
        info += Build.VERSION.RELEASE.toUpperCase() + "\n";
        info += Build.VERSION.SECURITY_PATCH.toUpperCase() + "\n";
        info += activity.getScreenSize() + "\n";
        // Per-eye size for direct PC VR frames; older runtimes stop reading at the line above
        info += activity.getDirectEyeSize() + "\n";
        // Tells a runtime that knows XrAPI 0.7 it may ask for it; one that doesn't never reads this far
        info += "BINARY_UDP\n";
        publish(dir.resolve(SYSTEM_FILE), info);

        String mask = activity.nativeGetVisibilityMask();
        if (mask != null && !mask.isEmpty()) publish(dir.resolve(MASK_FILE), mask);
    }

    public void consumeInputs(XServer xServer) {
        if (impl != null) {
            impl.consumeInputs(xServer);
        }
    }

    public void dataReceived(PortIntent intent, @NonNull String message) {
        if (impl != null) {
            impl.dataReceived(intent, message);
        }
    }

    public String encode(@NonNull float[] axes, @NonNull boolean[] buttons, int clientIndex) {
        return impl != null ? impl.encode(axes, buttons, clientIndex) : "";
    }

    public byte[] encodeBinary(@NonNull float[] axes, @NonNull boolean[] buttons, int clientIndex) {
        return impl != null ? impl.encodeBinary(axes, buttons, clientIndex) : null;
    }

    public String getFlags() {
        return impl != null ? impl.getFlags() : "";
    }

    public int getPortIn(PortIntent intent) {
        return impl != null ? impl.getPortIn(intent) : 0;
    }

    public int[] getPortsOut() {
        return impl != null ? impl.getPortsOut() : new int[] {0};
    }

    public float getValue(@NonNull AppInput index) {
        return impl != null ? impl.getValue(index) : 0.0f;
    }

    public int getIntValue(@NonNull AppInput index) {
        return (int)getValue(index);
    }

    public void setValue(@NonNull AppInput index, float value) {
        if (impl != null) {
            impl.setValue(index, value);
        }
    }

    public void send(@NonNull byte[] bytes) throws Exception {
        for (int port : getPortsOut()) {
            socket.send(new DatagramPacket(bytes, bytes.length, localAddress, port));
        }
    }

    public synchronized void sendAsync(@NonNull byte[] bytes) {
        if (socket.isClosed()) return;
        sendExecutor.execute(() -> {
            try {
                send(bytes);
            } catch (Exception e) {
                if (!socket.isClosed()) e.printStackTrace();
            }
        });
    }

    @Override
    public synchronized void close() {
        socket.close();
        sendExecutor.shutdownNow();
        for (DatagramSocket listener : listeners) {
            if (listener != null) listener.close();
        }
    }

    public synchronized void updateImplementation() {
        if (impl != null || socket.isClosed()) {
            return;
        }

        // The guest may have created the file without finishing its first line.
        Path file = directory.toPath().resolve(VERSION_FILE);
        if (Files.isRegularFile(file)) {
            try (java.io.BufferedReader reader = Files.newBufferedReader(file, StandardCharsets.US_ASCII)) {
                String version = reader.readLine();
                if (version == null) return;
                if (version.startsWith("0.1")) impl = new XrVersion01(directory);
                if (version.startsWith("0.2")) impl = new XrVersion02();
                if (version.startsWith("0.3")) impl = new XrVersion03();
                if (version.startsWith("0.4")) impl = new XrVersion04();
                if (version.startsWith("0.5")) impl = new XrVersion05();
                if (version.startsWith("0.6")) impl = new XrVersion06();
                if (version.startsWith("0.7")) impl = new XrVersion07();
            } catch (Exception e) {
                System.err.println("Error reading version file: " + e.getMessage());
            }
        }

        // Create UDP listener background threads
        if (impl != null) {
            startUDPthreads();
        }
    }

    private void startUDPthreads() {
        for (PortIntent intent : PortIntent.values()) {
            try {
                int port = getPortIn(intent);
                if (port > 0) {
                    // initialize UDP
                    byte[] buffer = new byte[BUFFER_SIZE];
                    DatagramSocket listener = new DatagramSocket(port, localAddress);
                    listeners[intent.ordinal()] = listener;
                    DatagramPacket packet = new DatagramPacket(buffer, buffer.length);

                    // Input belongs to the session, including the first frame
                    // and pauses while the headset's system menu is open.
                    Thread udpThread = new Thread(() -> {
                        try (listener) {
                            while (!listener.isClosed()) {
                                packet.setLength(buffer.length);
                                listener.receive(packet);
                                try {
                                    dataReceived(intent, new String(buffer, 0, packet.getLength(), StandardCharsets.UTF_8));
                                } catch (Exception e) {
                                    System.err.println("Error parsing UDP packet: " + e.getMessage());
                                }
                            }
                        } catch (IOException e) {
                            if (!socket.isClosed()) System.err.println("Error listening for UDP packets: " + e.getMessage());
                        }
                    }, "XrAPI-UDP-" + intent);
                    udpThread.setDaemon(true);
                    udpThread.start();
                }
            } catch (Exception e) {
                System.err.println("Error listening for UDP packets: " + e.getMessage());
            }
        }
    }
}
