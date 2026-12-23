package dev.armbat;

import android.content.pm.ApplicationInfo;
import android.os.Bundle;

/**
 * Presents an archive's manifest entry as an application installed in this
 * process.
 *
 * Manifest fields (SDK levels, theme, labels, component names) stay the
 * archive's. Runtime identity (uid, storage and installed state) comes from
 * the container, as do the source paths the runtime answers for the archive
 * and its data directory.
 */
final class GuestApplicationInfo {
    private GuestApplicationInfo() {
    }

    static ApplicationInfo present(ApplicationInfo archive, ApplicationInfo installed,
            String archivePath, String presentedLibraryDir, String dataDir,
            boolean metadataRequested) {
        ApplicationInfo info = archive != null
                ? new ApplicationInfo(archive)
                : new ApplicationInfo(installed);
        // A package is never debuggable on the device it was installed on. An
        // archive that a repacker signed with android:debuggable="true" carries
        // the bit in its own manifest, and the guest must not be told that the
        // application it runs is a debug build.
        info.flags = (info.flags & ~ApplicationInfo.FLAG_DEBUGGABLE)
                | (installed.flags & ApplicationInfo.FLAG_INSTALLED);
        info.uid = installed.uid;
        info.dataDir = dataDir;
        info.deviceProtectedDataDir = installed.deviceProtectedDataDir;
        info.storageUuid = installed.storageUuid;
        info.sourceDir = archivePath;
        info.publicSourceDir = archivePath;
        // The directory a device installs an application's libraries into,
        // not the container's own: the runtime answers that path from the
        // directory the archive's libraries were unpacked into.
        if (presentedLibraryDir != null) {
            info.nativeLibraryDir = presentedLibraryDir;
        }
        if (archive != null && archive.metaData != null) {
            info.metaData = metadataRequested ? new Bundle(archive.metaData) : null;
        } else if (!metadataRequested) {
            info.metaData = null;
        }
        return info;
    }
}
