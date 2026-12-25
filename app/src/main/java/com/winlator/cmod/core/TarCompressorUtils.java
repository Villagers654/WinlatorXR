package com.winlator.cmod.core;

import org.apache.commons.compress.archivers.tar.TarArchiveEntry;
import org.apache.commons.compress.archivers.tar.TarArchiveInputStream;
import org.apache.commons.compress.utils.IOUtils;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.RandomAccessFile;
import java.util.Arrays;

/** Extracts the signed PC VR runtime archives packaged by the host. */
public final class TarCompressorUtils {
    private TarCompressorUtils() {}

    private static final byte[] ZERO_PAGE = new byte[4096];

    // ARM64EC Wine DLLs align sections to 64 KiB. Leave zero pages as holes
    // on the private filesystem, preserving the PE bytes and section offsets.
    private static void extractSparse(InputStream tar, File file, long size, byte[] page) throws IOException {
        try (RandomAccessFile out = new RandomAccessFile(file, "rw")) {
            long written = 0;
            for (long pos = 0; pos < size; pos += page.length) {
                int length = (int) Math.min(page.length, size - pos);
                if (IOUtils.readFully(tar, page, 0, length) != length)
                    throw new IOException("Truncated archive entry " + file.getName());
                if (length == page.length && Arrays.equals(page, ZERO_PAGE)) continue;
                if (written != pos) out.seek(pos);
                out.write(page, 0, length);
                written = pos + length;
            }
            if (written != size) out.setLength(size);
        }
    }

    public static boolean extract(InputStream source, File destination) throws IOException {
        return extract(source, destination, null);
    }

    public static boolean extract(InputStream source, File destination,
                                  OnExtractFileListener listener) throws IOException {
        try (InputStream inStream = new XzInputStream(source);
             TarArchiveInputStream tar = new TarArchiveInputStream(inStream)) {
            // The system image contains thousands of small files. Reuse
            // one copy buffer instead of allocating two for every member.
            byte[] buffer = new byte[StreamUtils.BUFFER_SIZE];
            byte[] page = new byte[ZERO_PAGE.length];
            TarArchiveEntry entry;
            while ((entry = tar.getNextTarEntry()) != null) {
                if (!tar.canReadEntryData(entry)) return false;
                File file = new File(destination, entry.getName());
                if (!file.toPath().normalize().startsWith(destination.toPath())) return false;

                if (listener != null) {
                    file = listener.onExtractFile(file, entry.getSize());
                    if (file == null) continue;
                }

                // Compact archives may retain a notice without an explicit
                // directory entry for every parent.
                File directory = entry.isDirectory() ? file : file.getParentFile();
                if (!directory.isDirectory() && !directory.mkdirs())
                    throw new IOException("Could not create " + directory);
                if (!entry.isDirectory()) {
                    // DXVK and other overlays must not truncate a shared Proton binary.
                    java.nio.file.Files.deleteIfExists(file.toPath());
                    if (entry.isSymbolicLink()) {
                        java.nio.file.Files.createSymbolicLink(file.toPath(), new File(entry.getLinkName()).toPath());
                    } else if (entry.getName().startsWith("lib/wine/aarch64-windows/")) {
                        extractSparse(tar, file, entry.getSize(), page);
                    } else {
                        try (OutputStream out = new FileOutputStream(file)) {
                            int count;
                            while ((count = tar.read(buffer)) != -1) out.write(buffer, 0, count);
                        }
                    }
                }

                if (!entry.isSymbolicLink()) FileUtils.chmod(file, 0771);
            }
            // The tar end markers can precede the frame footer. A truncated
            // or corrupt frame must not leave an apparently complete install.
            while (inStream.read(buffer) != -1) {}
            return true;
        }
    }
}
