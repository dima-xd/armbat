package dev.armbat;

import java.io.FileInputStream;
import java.io.IOException;
import java.lang.reflect.InvocationTargetException;

/**
 * System.load for an archive, defined by the guest loader.
 *
 * <p>The platform binds a library to the class loader of the class that called
 * System.load: JNI_OnLoad's FindClass and every unregistered native method are
 * resolved through that loader afterwards. A protector registers its entry
 * points in JNI_OnLoad and names the archive's own class there, so the call has
 * to come from this loader and not from the container's class.
 *
 * <p>An ARMv7 image cannot be mapped by this process and still belongs to the
 * guest's linker, which is reached through the container.
 */
public final class GuestLoad {
    private GuestLoad() {}

    public static void load(String path) throws Throwable {
        // The archive may name its own directory, /data/data/<package>/lib.
        String file = (String) container("hostPath", path);
        if (arm32(file)) {
            container("load", file);
            return;
        }
        // The archive's own files live on the shared storage, which is outside
        // the process's linker namespace, so the container copies the image
        // under its cache first.
        System.load((String) container("stageLibrary", file));
    }

    /** Calls a method of the container's GuestNatives that takes a path. */
    private static Object container(String method, String path) throws Throwable {
        try {
            return Class.forName("dev.armbat.GuestNatives")
                    .getMethod(method, String.class)
                    .invoke(null, path);
        } catch (InvocationTargetException error) {
            Throwable cause = error.getCause();
            throw cause != null ? cause : error;
        }
    }

    /** Whether the file is an ELF32 little-endian ARM image. */
    private static boolean arm32(String path) {
        try (FileInputStream input = new FileInputStream(path)) {
            byte[] header = new byte[20];
            int total = 0;
            while (total < header.length) {
                int read = input.read(header, total, header.length - total);
                if (read < 0) {
                    return false;
                }
                total += read;
            }
            return header[0] == 0x7f && header[1] == 'E' && header[2] == 'L'
                    && header[3] == 'F' && header[4] == 1 && header[5] == 1
                    && (header[18] & 0xff) == 40 && header[19] == 0;
        } catch (IOException missing) {
            return false;
        }
    }
}
