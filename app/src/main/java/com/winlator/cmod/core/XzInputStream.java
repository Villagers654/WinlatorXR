// SPDX-License-Identifier: GPL-3.0-or-later
package com.winlator.cmod.core;

import java.io.EOFException;
import java.io.IOException;
import java.io.InputStream;
import java.util.Objects;

/** Decodes one signed runtime asset, retaining the caller's progress and cancellation checks. */
final class XzInputStream extends InputStream {
    static { System.loadLibrary("winlator"); }

    private final InputStream source;
    private final byte[] buffer = new byte[64 * 1024];
    private long decoder;
    private int position, limit;

    XzInputStream(InputStream source) throws IOException {
        this.source = Objects.requireNonNull(source);
        decoder = create();
        if (decoder == 0) throw new IOException("Could not start the XZ decoder.");
    }

    // Drain pending output before fetching more input. The decoder copies
    // compressed bytes first, so the same array can receive the result.
    private boolean ready() throws IOException {
        if (decoder == 0) throw new IOException("Stream closed");
        if (position < limit) return true;
        if (limit == -1) return false;
        if (limit < -1) throw new IOException("Invalid XZ asset");

        position = 0;
        limit = -2;  // A read failure invalidates the decoder.
        int count = 0;
        int decoded;
        while ((decoded = decode(decoder, buffer, count)) == 0) {
            count = source.read(buffer, 0, buffer.length);
            if (count <= 0) throw new EOFException("Truncated XZ asset");
        }
        if (decoded < -1) throw new IOException("Invalid XZ asset");
        if (decoded == -1 && source.read() != -1) throw new IOException("Trailing data in XZ asset");
        limit = decoded;
        return limit > 0;
    }

    @Override public synchronized int read() throws IOException {
        return ready() ? buffer[position++] & 0xff : -1;
    }

    @Override public synchronized int read(byte[] bytes, int offset, int length) throws IOException {
        if (offset < 0 || length < 0 || offset > bytes.length - length) throw new IndexOutOfBoundsException();
        if (length == 0) return 0;
        if (!ready()) return -1;
        int count = Math.min(length, limit - position);
        System.arraycopy(buffer, position, bytes, offset, count);
        position += count;
        return count;
    }

    @Override public synchronized void close() throws IOException {
        if (decoder == 0) return;
        destroy(decoder);
        decoder = 0;
        source.close();
    }

    private static native long create();
    private static native int decode(long decoder, byte[] buffer, int count);
    private static native void destroy(long decoder);
}
