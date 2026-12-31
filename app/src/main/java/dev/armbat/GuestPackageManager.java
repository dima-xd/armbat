package dev.armbat;

import android.content.pm.ApplicationInfo;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.os.Bundle;

import java.util.function.Supplier;

/**
 * The package manager a guest sees.
 *
 * A guest has no installed package: every query would be answered
 * from the container's own manifest, so an SDK that reads its
 * application's <meta-data> or its version gets nothing and dies on the
 * first lookup. This wrapper answers those few queries from the archive's
 * manifest and delegates everything else to the platform.
 *
 * The delegating methods (PackageManager has about ninety abstract methods and
 * none of them matter here) are kept in sync with the platform class by hand.
 */
final class GuestPackageManager extends PackageManager {
    private final PackageManager base;
    private final ApplicationInfo archive;
    private final String archivePath;
    /**
     * The archive's resource table, the one its context resolves ids against.
     *
     * An archive is never installed, so the platform's resource lookup for its
     * package fails even though the table can be read from the APK. Libraries
     * resolve their own assets exactly that way: Amazon's GameCircle SDK reads
     * {@code assets/api_key.txt} through
     * {@code getPackageManager().getResourcesForApplication(getPackageName())}.
     */
    private final android.content.res.Resources archiveResources;
    /**
     * The directory the archive's own libraries were unpacked into, as a host
     * path the guest can open.
     *
     * It has to be a path that exists on the container's filesystem: a guest
     * checks for a library with File.exists before it loads it, and that check
     * runs on the host, not through the guest's path mapping. Native opens of
     * the same path pass the kernel's mapper unchanged because the directory
     * lives under the container's data directory.
     */
    private final String nativeLibraryDir;
    private final Supplier<String> dataDir;
    private final String hostPackage;
    private final String[] requestedPermissions;
    private volatile android.content.pm.Signature[] archiveSignatureCache;
    /**
     * The permissions the archive's manifest defines. They exist wherever the
     * archive is installed; the platform knows only the container's.
     */
    private final android.content.pm.PermissionInfo[] declaredPermissions;
    private volatile ArchiveComponents archiveComponents;
    /** microG packages; also carries hidden host microG names while disabled. */
    private final MicroGPackages microG;

    @SuppressWarnings("deprecation")
    GuestPackageManager(PackageManager base, ApplicationInfo archive, String archivePath,
                        android.content.res.Resources archiveResources, String nativeLibraryDir,
                        Supplier<String> dataDir, String hostPackage, MicroGPackages microG) {
        this.base = base;
        this.microG = microG;
        this.archive = archive;
        this.archivePath = archivePath;
        this.archiveResources = archiveResources;
        this.nativeLibraryDir = nativeLibraryDir;
        this.dataDir = dataDir;
        this.hostPackage = hostPackage;
        // The permissions the guest's own manifest asks for. The container
        // carries a pool of them, because an archive cannot be installed and the
        // runtime ones have to be held by this process; a guest that reads its
        // package, however, has to see the manifest it was built with, or an SDK
        // takes a path for a permission the application never asked for.
        String[] permissions = null;
        android.content.pm.PermissionInfo[] declared = null;
        try {
            PackageInfo archived = base.getPackageArchiveInfo(archivePath,
                    PackageManager.GET_PERMISSIONS | PackageManager.GET_META_DATA);
            if (archived != null) {
                permissions = archived.requestedPermissions;
                declared = archived.permissions;
            }
        } catch (RuntimeException ignored) {
            // An archive the platform cannot parse keeps the container's answer.
        }
        this.requestedPermissions = permissions;
        this.declaredPermissions = declared;
    }

    /** The library directory to report for the archive; see the field. */
    String presentedLibraryDir() {
        return nativeLibraryDir;
    }

    /**
     * The archive's application info with the container's identity: the guest
     * keeps its data directory and its package name, but sees the manifest it
     * was built with.
     *
     * The presentation fields (label, icon, theme, description) have to come
     * from the archive as well. They are resource ids, and a guest resolves
     * them against the archive's resource table; the container's ids point
     * into the container's table, where an archive's Context finds nothing.
     * An application that prints its own label during startup -- EA's
     * downloader does -- dies on a Resources$NotFoundException otherwise.
     */
    private ApplicationInfo merged(ApplicationInfo info, int flags) {
        if (info == null) {
            return null;
        }
        ApplicationInfo copy = new ApplicationInfo(info);
        if (archive != null) {
            if ((flags & PackageManager.GET_META_DATA) != 0 && archive.metaData != null) {
                copy.metaData = new Bundle(archive.metaData);
            }
            // The presentation fields and the source path are the archive's
            // resource table and the archive's file. Copying them onto a query
            // about another package makes the platform resolve that package's
            // ids against the archive: a colour of one table then shows up as
            // the application name of another.
            if (!archive.packageName.equals(info.packageName)) {
                return copy;
            }
            copy.labelRes = archive.labelRes;
            copy.nonLocalizedLabel = archive.nonLocalizedLabel;
            copy.icon = archive.icon;
            copy.logo = archive.logo;
            copy.banner = archive.banner;
            copy.descriptionRes = archive.descriptionRes;
            copy.theme = archive.theme;
            copy.sourceDir = archivePath;
            copy.publicSourceDir = archivePath;
            if (nativeLibraryDir != null) {
                copy.nativeLibraryDir = nativeLibraryDir;
            }
        }
        return copy;
    }

    /**
     * Packages a device without Google services does not have. Guests probe for
     * the Play Store and for Play services to decide which store or licence path
     * to take; answering from the container's phone would hand them a billing
     * service they cannot use.
     *
     * The answer has to be the same everywhere the platform is asked about a
     * package: the package manager, the store binding, and the context a guest
     * builds for another package. The Google+ view an old game may bundle asks
     * for the Play services context to read its own icons and, when the context
     * exists but the icon does not, calls Resources.getDrawable(0) and takes the
     * process down with the exception.
     */
    private static final String[] ABSENT_PACKAGES = {
            "com.android.vending",
            "com.google.android.gms",
            "com.google.android.gsf",
            "com.google.android.gsf.login",
    };

    /** Packages microG can supply when it is installed and enabled. */
    private static final String[] MICROG_PACKAGES = {
            "com.android.vending",
            "com.google.android.gms",
            "com.google.android.gsf",
    };

    /** microG packages a guest explicitly queried while they were absent. */
    private final java.util.Set<String> missingGooglePackages =
            java.util.concurrent.ConcurrentHashMap.newKeySet();

    private boolean isMicroG(String packageName) {
        return microG != null && microG.has(packageName);
    }

    private boolean isMicroGPackage(String packageName) {
        return microG != null && microG.ownsPackage(packageName);
    }

    private boolean isHiddenMicroG(String packageName) {
        return isMicroGPackage(packageName) && !isMicroG(packageName);
    }

    private boolean hidesFromPlatform(String packageName) {
        return packageName != null && (isMicroGPackage(packageName)
                || isArchivePackage(packageName) || isAbsentPackage(packageName));
    }

    /** Remembers an explicit query so a launch failure can explain the missing service. */
    void noteAbsentPackage(String packageName) {
        if (!isAbsentPackage(packageName)) {
            return;
        }
        for (String managed : MICROG_PACKAGES) {
            if (managed.equals(packageName)) {
                missingGooglePackages.add(packageName);
                return;
            }
        }
    }

    /** Whether a launch error names a Google package the guest asked for and lacked. */
    boolean missingGooglePackageMentioned(String message) {
        for (String packageName : missingGooglePackages) {
            if (mentionsPackage(message, packageName)) {
                return true;
            }
        }
        return false;
    }

    private static boolean mentionsPackage(String message, String packageName) {
        int from = 0;
        while (true) {
            int at = message.indexOf(packageName, from);
            if (at < 0) {
                return false;
            }
            int end = at + packageName.length();
            boolean startOk = at == 0 || !isPackageChar(message.charAt(at - 1));
            boolean endOk = end == message.length() || !isPackageChar(message.charAt(end));
            if (startOk && endOk) {
                return true;
            }
            from = at + 1;
        }
    }

    private static boolean isPackageChar(char value) {
        return (value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z')
                || (value >= '0' && value <= '9') || value == '_' || value == '.';
    }

    public boolean isAbsentPackage(String packageName) {
        if (isHiddenMicroG(packageName)) {
            return true;
        }
        if (isMicroG(packageName)) {
            return false;
        }
        // microG replaces the Google stack while active; legacy GCM checks GSF too.
        if (microG != null && microG.has("com.google.android.gms")
                && "com.google.android.gsf".equals(packageName)) {
            return false;
        }
        for (String absent : ABSENT_PACKAGES) {
            if (absent.equals(packageName)) {
                return true;
            }
        }
        return false;
    }

    private android.content.pm.ActivityInfo explicitArchiveActivity(android.content.Intent intent,
                                                                int flags) {
        if (intent == null) {
            return null;
        }
        android.content.ComponentName component = intent.getComponent();
        return component != null ? components().find(components().getActivities(), component, flags)
                : null;
    }

    /**
     * The package name the guest believes it has: the archive's, not the
     * container's. A game names its own activities with it when it builds a
     * ComponentName, so a query about "my activity" arrives with this package,
     * never with the container's.
     */
    private String guestPackage() {
        return archive != null ? archive.packageName : hostPackage;
    }

    /**
     * The components the archive's manifest declares, read once.
     *
     * A library asks the platform whether the host application declared the
     * component it needs -- AdMob refuses to show an ad until it finds its own
     * {@code com.google.ads.AdActivity} and checks its configChanges. The
     * archive is not installed, so the platform only knows the container's
     * components; the answer has to come from the archive's manifest, under the
     * package name the guest believes it has.
     */
    private ArchiveComponents components() {
        ArchiveComponents components = archiveComponents;
        if (components == null) {
            synchronized (this) {
                components = archiveComponents;
                if (components == null) {
                    components = new ArchiveComponents(base, archive != null ? archivePath : null,
                            archiveResources, guestPackage(), this::componentApplication,
                            componentStates, null, null);
                    archiveComponents = components;
                }
            }
        }
        return components;
    }

    /**
     * Whether a query goes to the archive: an intent that names its package,
     * by component or by package. An intent that names another package is the
     * platform's alone.
     */
    private boolean targetsArchive(android.content.Intent intent) {
        android.content.Intent matched = ArchiveComponents.matched(intent);
        android.content.ComponentName component = matched.getComponent();
        return isArchivePackage(component != null ? component.getPackageName() : matched.getPackage());
    }

    /** Whether an intent names no package, so every package's components answer it. */
    private static boolean namesNoPackage(android.content.Intent intent) {
        android.content.Intent matched = ArchiveComponents.matched(intent);
        return matched.getComponent() == null && matched.getPackage() == null;
    }

    /**
     * The platform's answer to an intent that names no package, with the
     * archive's own components added, in the order the platform gives a
     * resolution. Without an archive match the platform's answer is returned
     * as it is.
     */
    private static java.util.List<android.content.pm.ResolveInfo> withArchive(
            java.util.List<android.content.pm.ResolveInfo> platform,
            java.util.List<android.content.pm.ResolveInfo> archived) {
        if (archived.isEmpty()) {
            return platform;
        }
        java.util.List<android.content.pm.ResolveInfo> found = new java.util.ArrayList<>();
        if (platform != null) {
            found.addAll(platform);
        }
        found.addAll(archived);
        found.sort(ArchiveComponents.ORDER);
        return found;
    }

    /**
     * Whether a query names the archive's own package, the name its manifest
     * declares.
     */
    private boolean isArchivePackage(String packageName) {
        return archive != null && packageName != null && packageName.equals(archive.packageName);
    }

    /** Whether a uid is the archive's, which runs under this process's. */
    private boolean isArchiveUid(int uid) {
        return archive != null && uid == android.os.Process.myUid();
    }

    /**
     * The states the archive gave its own components. The platform refuses
     * them for a package it does not know; here they last for the session.
     */
    private final ComponentStates componentStates = new ComponentStates();

    /**
     * The archive as the installed package it believes it is: its own manifest
     * entry, its paths, and the identity of the process that runs it.
     */
    private ApplicationInfo archiveApplicationInfo(int flags)
            throws NameNotFoundException {
        ApplicationInfo installed = base.getApplicationInfo(hostPackage, flags);
        return GuestApplicationInfo.present(archive, installed, archivePath,
                nativeLibraryDir, dataDir.get(), (flags & PackageManager.GET_META_DATA) != 0);
    }

    /**
     * The application an archive's own component belongs to: the one
     * getApplicationInfo answers. A parsed component carries uid -1 and a data
     * directory that does not exist, and on a device a component's uid is its
     * process's. Only the container's own package is looked up, which is
     * always installed; the parsed archive is the fallback.
     */
    private ApplicationInfo componentApplication(int flags) {
        try {
            return archiveApplicationInfo(flags & PackageManager.GET_META_DATA);
        } catch (NameNotFoundException unreachable) {
            return merged(archive, flags);
        }
    }

    /** A permission the archive declares, as the platform answers one: a copy, metaData on request. */
    private static android.content.pm.PermissionInfo permissionInfo(
            android.content.pm.PermissionInfo declared, int flags) {
        android.content.pm.PermissionInfo copy = new android.content.pm.PermissionInfo(declared);
        if ((flags & PackageManager.GET_META_DATA) == 0) {
            copy.metaData = null;
        }
        return copy;
    }

    @Override
    public ApplicationInfo getApplicationInfo(String packageName, int flags)
            throws NameNotFoundException {
        if (isAbsentPackage(packageName)) {
            noteAbsentPackage(packageName);
            throw new NameNotFoundException(packageName + " is not installed");
        }
        if (isMicroG(packageName)) {
            return microG.applicationInfo(packageName, flags);
        }
        if (isArchivePackage(packageName)) {
            return archiveApplicationInfo(flags);
        }
        return merged(base.getApplicationInfo(packageName, flags), flags);
    }

    @Override
    public PackageInfo getPackageInfo(String packageName, int flags)
            throws NameNotFoundException {
        if (isAbsentPackage(packageName)) {
            noteAbsentPackage(packageName);
            throw new NameNotFoundException(packageName + " is not installed");
        }
        if (isMicroG(packageName)) {
            return microG.packageInfo(packageName, flags);
        }
        if (isArchivePackage(packageName)) {
            // The answer is parsed out of the archive, never taken from the
            // platform's PackageManager. Its getPackageInfo is an IPC entry
            // point a guest can replace before it asks -- the signature-killer
            // repacks do, at attachBaseContext -- and the framework's own call
            // then enters the guest's handler. On a framework whose AIDL
            // carries long flags that handler dies in its int cast (Modern
            // Combat 4: ClassCastException Long -> Integer in onStart), and the
            // activity goes down. The container must not route its own answer
            // through guest-controlled code; parsing the archive is local.
            PackageInfo archived = null;
            try {
                archived = base.getPackageArchiveInfo(archivePath, flags);
            } catch (RuntimeException ignored) {
                // An archive the platform cannot parse is answered without it.
            }
            PackageInfo info = archived != null ? archived : new PackageInfo();
            info.packageName = packageName;
            info.applicationInfo = archiveApplicationInfo(flags);
            // Parsed, each component carries an application with uid -1; on
            // a device they share the one this answer describes.
            for (android.content.pm.ComponentInfo[] components : new android.content.pm.ComponentInfo[][] {
                    info.activities, info.receivers, info.services, info.providers}) {
                if (components != null) {
                    for (android.content.pm.ComponentInfo component : components) {
                        component.applicationInfo = info.applicationInfo;
                    }
                }
            }
            // A parser that refuses the archive -- a repack whose v1 manifest
            // lists a file it dropped is the usual case -- leaves the answer
            // without certificates, and the guest would then read no signing
            // history at all. Monster Hunter kills itself on that difference at
            // start-up. The blocks under META-INF carry the same certificates
            // the parser would have collected.
            if ((flags & PackageManager.GET_SIGNATURES) != 0 &&
                    (archived == null || archived.signatures == null)) {
                android.content.pm.Signature[] signatures = archiveSignatures();
                info.signatures = signatures != null
                        ? signatures
                        : new android.content.pm.Signature[0];
            }
            if ((flags & PackageManager.GET_SIGNING_CERTIFICATES) != 0 &&
                    (archived == null || archived.signingInfo == null)) {
                // The container's signing history is not the archive's; when the
                // archive's is unreadable, "not known" is the truthful answer.
                info.signingInfo = null;
            }
            if (requestedPermissions != null) {
                info.requestedPermissions = requestedPermissions.clone();
                info.requestedPermissionsFlags = grantedFlags(requestedPermissions, hostPackage);
            }
            return info;
        }
        // Only another package reaches here, and about another package the
        // platform's own answer is the truthful one; the guest's archived
        // permissions are not its neighbours'.
        PackageInfo info = base.getPackageInfo(packageName, flags);
        if (info != null && archive != null) {
            info.applicationInfo = merged(info.applicationInfo, flags);
        }
        return info;
    }

    /**
     * The flags of the archive's permissions as this process holds them: a
     * normal permission is granted at install, a runtime one only after the
     * container asked for it before the guest started.
     */
    private int[] grantedFlags(String[] permissions, String packageName) {
        int[] granted = new int[permissions.length];
        for (int index = 0; index < permissions.length; ++index) {
            boolean held = archivedPermission(permissions[index])
                    == PackageManager.PERMISSION_GRANTED;
            if (held) {
                granted[index] = PackageInfo.REQUESTED_PERMISSION_GRANTED;
            }
        }
        return granted;
    }

    /**
     * Answers a permission query for the archive's own package.
     *
     * The archive is not installed, so the platform knows nothing about its
     * manifest and would deny every query against its package name. On a real
     * device the answer is the intersection of what the archive requested in
     * its manifest and what the process actually holds. The container carries
     * the archive's requested permissions in its own manifest and asks for the
     * runtime ones before the guest starts, so the platform's answer for
     * {@code hostPackage} is the held half.
     */
    private int archivedPermission(String permission) {
        if (requestedPermissions == null) {
            return base.checkPermission(permission, hostPackage);
        }
        boolean requested = false;
        for (String candidate : requestedPermissions) {
            if (permission.equals(candidate)) {
                requested = true;
                break;
            }
        }
        if (!requested) {
            return PackageManager.PERMISSION_DENIED;
        }
        return base.checkPermission(permission, hostPackage);
    }

    @Override
    public void addPackageToPreferred(java.lang.String arg0) {
        base.addPackageToPreferred(arg0);
    }

    @Override
    public boolean addPermission(android.content.pm.PermissionInfo arg0) {
        return base.addPermission(arg0);
    }

    @Override
    public boolean addPermissionAsync(android.content.pm.PermissionInfo arg0) {
        return base.addPermissionAsync(arg0);
    }

    @Override
    public void addPreferredActivity(android.content.IntentFilter arg0, int arg1, android.content.ComponentName[] arg2, android.content.ComponentName arg3) {
        base.addPreferredActivity(arg0, arg1, arg2, arg3);
    }

    @Override
    public boolean canRequestPackageInstalls() {
        return base.canRequestPackageInstalls();
    }

    @Override
    public java.lang.String[] canonicalToCurrentPackageNames(java.lang.String[] arg0) {
        return base.canonicalToCurrentPackageNames(arg0);
    }

    @Override
    public int checkPermission(java.lang.String arg0, java.lang.String arg1) {
        if (holdsLegacyStorage(arg0, arg1)) {
            return PackageManager.PERMISSION_GRANTED;
        }
        if (isAbsentPackage(arg1)) {
            return PackageManager.PERMISSION_DENIED;
        }
        if (isMicroG(arg1)) {
            return microG.requestsPermission(arg1, arg0)
                    ? PackageManager.PERMISSION_GRANTED
                    : base.checkPermission(arg0, hostPackage);
        }
        return isArchivePackage(arg1)
                ? archivedPermission(arg0)
                : base.checkPermission(arg0, arg1);
    }

    /**
     * Whether a permission that the platform no longer grants is nevertheless
     * satisfied here.
     *
     * READ/WRITE_EXTERNAL_STORAGE cannot be held by an application on a current
     * platform: the permission is capped by target SDK and the platform answers
     * "denied" no matter what the user chose. An archive of the Android 4 era
     * asks for it before it starts its engine and stops at its own "grant the
     * permission" screen otherwise, so the guest has to see the access it
     * actually has. The container runs only with "all files access", which is a
     * superset of what those permissions ever gave, so it is that grant the
     * guest is answered from.
     */
    private boolean holdsLegacyStorage(String permission, String packageName) {
        if (!"android.permission.READ_EXTERNAL_STORAGE".equals(permission)
                && !"android.permission.WRITE_EXTERNAL_STORAGE".equals(permission)
                && !"android.permission.ACCESS_MEDIA_LOCATION".equals(permission)) {
            return false;
        }
        // The guest asks for its own package, which is the archive's name; the
        // container's name is accepted as well because some libraries query the
        // process they run in.
        if (!isArchivePackage(packageName) && !hostPackage.equals(packageName)) {
            return false;
        }
        return android.os.Environment.isExternalStorageManager();
    }

    /**
     * The rationale query is abstract on the platform's PackageManager but
     * hidden from the public SDK, so this wrapper compiled against the SDK has
     * no slot for it: every Activity.shouldShowRequestPermissionRationale call
     * from a guest dies with AbstractMethodError. Ask the platform through
     * reflection when the hidden API is reachable, and answer "nothing to
     * explain" otherwise -- the guest goes on to request the permission, which
     * is the branch its own code takes for a first request anyway.
     */
    public boolean shouldShowRequestPermissionRationale(String permission) {
        try {
            java.lang.reflect.Method method = PackageManager.class.getMethod(
                    "shouldShowRequestPermissionRationale", String.class);
            Object answer = method.invoke(base, permission);
            return answer instanceof Boolean && (Boolean) answer;
        } catch (ReflectiveOperationException | RuntimeException unreachable) {
            return false;
        }
    }

    /**
     * The package name the permission request intent is addressed to.
     *
     * The base implementation only throws: the platform expects the permission
     * controller's own package manager to answer it, and every other context is
     * given a subclass of this wrapper. A guest's permission request
     * (Fragment.requestPermissions -> buildRequestPermissionsIntent ->
     * setPackage) reaches this virtual method, so without an override the guest
     * main thread dies before the archive can start. Ask the platform when the
     * hidden API is reachable; with no answer the intent simply carries no
     * package, and the container answers the request itself instead of handing
     * it to the platform.
     */
    public String getPermissionControllerPackageName() {
        try {
            java.lang.reflect.Method method = PackageManager.class.getMethod(
                    "getPermissionControllerPackageName");
            Object answer = method.invoke(base);
            return answer instanceof String ? (String) answer : null;
        } catch (ReflectiveOperationException | RuntimeException unreachable) {
            return null;
        }
    }

    @Override
    public int checkSignatures(int arg0, int arg1) {
        return base.checkSignatures(arg0, arg1);
    }

    /**
     * Whether two packages are signed with the same certificate.
     *
     * The archive is not installed, so the platform answers
     * {@code SIGNATURE_UNKNOWN_PACKAGE} for it -- including when a caller asks
     * about the archive against itself, which is how an anti-tamper check asks
     * "is the application I am running signed by the key I expect". The guest's
     * own package has to exist here, so the comparison is done against the
     * certificate the archive was signed with.
     */
    @Override
    public int checkSignatures(java.lang.String arg0, java.lang.String arg1) {
        if (isAbsentPackage(arg0) || isAbsentPackage(arg1)) {
            return SIGNATURE_UNKNOWN_PACKAGE;
        }
        if (isMicroG(arg0) || isMicroG(arg1)) {
            if (arg0 != null && arg0.equals(arg1)) {
                return SIGNATURE_MATCH;
            }
            final android.content.pm.Signature[] first = packageSignatures(arg0);
            final android.content.pm.Signature[] second = packageSignatures(arg1);
            if (first == null || second == null) {
                return SIGNATURE_UNKNOWN_PACKAGE;
            }
            return sameSignatures(first, second) ? SIGNATURE_MATCH : SIGNATURE_NO_MATCH;
        }
        final boolean first = isArchivePackage(arg0);
        final boolean second = isArchivePackage(arg1);
        if (!first && !second) {
            return base.checkSignatures(arg0, arg1);
        }
        if (first && second) {
            return SIGNATURE_MATCH;
        }
        final android.content.pm.Signature[] mine = archiveSignatures();
        if (mine == null) {
            return SIGNATURE_UNKNOWN_PACKAGE;
        }
        final String other = first ? arg1 : arg0;
        final PackageInfo otherInfo;
        try {
            otherInfo = base.getPackageInfo(other, PackageManager.GET_SIGNATURES);
        } catch (NameNotFoundException error) {
            return SIGNATURE_UNKNOWN_PACKAGE;
        }
        final android.content.pm.Signature[] theirs = otherInfo.signatures;
        if (theirs == null) {
            return SIGNATURE_UNKNOWN_PACKAGE;
        }
        if (theirs.length != mine.length) {
            return SIGNATURE_NO_MATCH;
        }
        for (android.content.pm.Signature one : mine) {
            boolean found = false;
            for (android.content.pm.Signature two : theirs) {
                if (one.equals(two)) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                return SIGNATURE_NO_MATCH;
            }
        }
        return SIGNATURE_MATCH;
    }

    /**
     * The certificates the archive was signed with, read once: every signature
     * question about the guest's own package needs them, and a check that runs
     * in a loop would otherwise parse the archive each time.
     */
    private android.content.pm.Signature[] packageSignatures(String packageName) {
        if (isArchivePackage(packageName)) {
            return archiveSignatures();
        }
        if (isAbsentPackage(packageName)) {
            return null;
        }
        if (isMicroG(packageName)) {
            return microG.signatures(packageName);
        }
        try {
            PackageInfo info = base.getPackageInfo(packageName, PackageManager.GET_SIGNATURES);
            return info == null ? null : info.signatures;
        } catch (NameNotFoundException error) {
            return null;
        }
    }

    private static boolean sameSignatures(android.content.pm.Signature[] first,
                                          android.content.pm.Signature[] second) {
        if (first.length != second.length) {
            return false;
        }
        for (android.content.pm.Signature one : first) {
            boolean found = false;
            for (android.content.pm.Signature two : second) {
                if (one.equals(two)) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                return false;
            }
        }
        return true;
    }

    private android.content.pm.Signature[] archiveSignatures() {
        if (archiveSignatureCache != null) {
            return archiveSignatureCache;
        }
        try {
            @SuppressWarnings("deprecation")
            PackageInfo archived = base.getPackageArchiveInfo(archivePath,
                    PackageManager.GET_SIGNATURES);
            if (archived != null && archived.signatures != null) {
                archiveSignatureCache = archived.signatures;
                return archiveSignatureCache;
            }
        } catch (RuntimeException ignored) {
            // An archive the platform cannot parse falls through to the blocks.
        }
        archiveSignatureCache = v1Signatures();
        return archiveSignatureCache;
    }

    /**
     * The certificates of the archive's v1 signature blocks.
     *
     * A repack can leave META-INF/MANIFEST.MF naming a file that is no longer
     * in the zip; the platform then refuses the whole archive and answers no
     * signatures at all, although the signature block itself is intact. The
     * certificate inside it is the one an installed application would have been
     * signed with, and it is what an anti-tamper check compares against.
     */
    private android.content.pm.Signature[] v1Signatures() {
        java.util.LinkedHashSet<android.content.pm.Signature> found =
                new java.util.LinkedHashSet<>();
        try (java.util.zip.ZipFile zip = new java.util.zip.ZipFile(archivePath)) {
            java.security.cert.CertificateFactory factory =
                    java.security.cert.CertificateFactory.getInstance("X.509");
            java.util.Enumeration<? extends java.util.zip.ZipEntry> entries = zip.entries();
            while (entries.hasMoreElements()) {
                java.util.zip.ZipEntry entry = entries.nextElement();
                String name = entry.getName();
                if (!name.startsWith("META-INF/") || name.indexOf('/', 9) >= 0) {
                    continue;
                }
                String upper = name.toUpperCase(java.util.Locale.ROOT);
                if (!upper.endsWith(".RSA") && !upper.endsWith(".DSA") &&
                        !upper.endsWith(".EC")) {
                    continue;
                }
                try (java.io.InputStream in = zip.getInputStream(entry)) {
                    for (java.security.cert.Certificate certificate :
                            factory.generateCertificates(in)) {
                        found.add(new android.content.pm.Signature(certificate.getEncoded()));
                    }
                } catch (java.security.cert.CertificateException | RuntimeException ignored) {
                    // A block that is not a certificate collection is not a signature.
                }
            }
        } catch (java.io.IOException | java.security.cert.CertificateException |
                 RuntimeException ignored) {
            return null;
        }
        return found.isEmpty() ? null : found.toArray(new android.content.pm.Signature[0]);
    }

    @Override
    public void clearInstantAppCookie() {
        base.clearInstantAppCookie();
    }

    @Override
    public void clearPackagePreferredActivities(java.lang.String arg0) {
        base.clearPackagePreferredActivities(arg0);
    }

    @Override
    public java.lang.String[] currentToCanonicalPackageNames(java.lang.String[] arg0) {
        return base.currentToCanonicalPackageNames(arg0);
    }

    @Override
    public void extendVerificationTimeout(int arg0, int arg1, long arg2) {
        base.extendVerificationTimeout(arg0, arg1, arg2);
    }

    private void rejectAbsentPackage(android.content.ComponentName component)
            throws android.content.pm.PackageManager.NameNotFoundException {
        if (component != null && isAbsentPackage(component.getPackageName())) {
            throw new NameNotFoundException(component.toString());
        }
    }

    private void rejectAbsentPackage(android.content.Intent intent)
            throws android.content.pm.PackageManager.NameNotFoundException {
        android.content.Intent matched = ArchiveComponents.matched(intent);
        if (matched.getComponent() != null) {
            rejectAbsentPackage(matched.getComponent());
            return;
        }
        if (isAbsentPackage(matched.getPackage())) {
            throw new NameNotFoundException(String.valueOf(matched.getPackage()));
        }
    }

    private android.graphics.drawable.Drawable microGDrawable(String packageName, int kind) {
        if (microG == null) return null;
        ApplicationInfo info = microG.applicationInfo(packageName, 0);
        int resId = kind == 0 ? info.icon : (kind == 1 ? info.logo : info.banner);
        return microGResourceDrawable(packageName, resId);
    }

    private android.graphics.drawable.Drawable microGResourceDrawable(
            String packageName, int resId) {
        if (microG == null || resId == 0) return null;
        android.content.res.Resources resources = microG.resources(packageName);
        if (resources == null) return null;
        try {
            return resources.getDrawable(resId, null);
        } catch (RuntimeException missing) {
            return null;
        }
    }

    private android.graphics.drawable.Drawable archiveResourceDrawable(int resId) {
        if (archiveResources == null || resId == 0) return null;
        try {
            return archiveResources.getDrawable(resId, null);
        } catch (RuntimeException missing) {
            return null;
        }
    }

    private boolean handlesActivity(android.content.ComponentName component) {
        return component != null && hidesFromPlatform(component.getPackageName());
    }

    private android.graphics.drawable.Drawable activityDrawable(
            android.content.ComponentName component, int kind)
            throws android.content.pm.PackageManager.NameNotFoundException {
        String packageName = component.getPackageName();
        if (isAbsentPackage(packageName)) {
            throw new NameNotFoundException(component.toString());
        }
        int resId;
        if (isMicroG(packageName)) {
            android.content.pm.ActivityInfo info = microG.findActivity(component, 0);
            if (info == null) throw new NameNotFoundException(component.toString());
            resId = kind == 0 ? info.icon : (kind == 1 ? info.logo : info.banner);
            android.graphics.drawable.Drawable drawable =
                    microGResourceDrawable(packageName, resId);
            if (drawable == null) {
                drawable = microGDrawable(packageName, kind);
            }
            if (drawable == null && kind == 0) {
                return base.getDefaultActivityIcon();
            }
            return drawable;
        }
        android.content.pm.ActivityInfo info =
                components().find(components().getActivities(), component, 0);
        if (info == null) throw new NameNotFoundException(component.toString());
        resId = kind == 0 ? info.icon : (kind == 1 ? info.logo : info.banner);
        android.graphics.drawable.Drawable drawable = archiveResourceDrawable(resId);
        if (drawable != null) {
            return drawable;
        }
        if (archive != null) {
            int appResId = kind == 0 ? archive.icon : (kind == 1 ? archive.logo : archive.banner);
            drawable = archiveResourceDrawable(appResId);
            if (drawable != null) {
                return drawable;
            }
        }
        return kind == 0 ? base.getDefaultActivityIcon() : null;
    }

    private android.content.ComponentName resolveActivityComponent(android.content.Intent intent)
            throws android.content.pm.PackageManager.NameNotFoundException {
        rejectAbsentPackage(intent);
        android.content.pm.ResolveInfo resolved =
                resolveActivity(intent, PackageManager.MATCH_DEFAULT_ONLY);
        if (resolved != null && resolved.activityInfo != null) {
            return new android.content.ComponentName(
                    resolved.activityInfo.packageName, resolved.activityInfo.name);
        }
        android.content.pm.ResolveInfo platform =
                base.resolveActivity(intent, PackageManager.MATCH_DEFAULT_ONLY);
        if (platform != null && hidesFromPlatform(resolvePackage(platform))) {
            throw new NameNotFoundException(intent.toString());
        }
        return null;
    }

    @Override
    public android.graphics.drawable.Drawable getActivityBanner(android.content.ComponentName arg0) throws android.content.pm.PackageManager.NameNotFoundException {
        if (handlesActivity(arg0)) {
            rejectAbsentPackage(arg0);
            return activityDrawable(arg0, 2);
        }
        return base.getActivityBanner(arg0);
    }

    @Override
    public android.graphics.drawable.Drawable getActivityBanner(android.content.Intent arg0) throws android.content.pm.PackageManager.NameNotFoundException {
        android.content.ComponentName resolved = resolveActivityComponent(arg0);
        if (resolved != null) return getActivityBanner(resolved);
        return base.getActivityBanner(arg0);
    }

    @Override
    public android.graphics.drawable.Drawable getActivityIcon(android.content.ComponentName arg0) throws android.content.pm.PackageManager.NameNotFoundException {
        if (handlesActivity(arg0)) {
            rejectAbsentPackage(arg0);
            return activityDrawable(arg0, 0);
        }
        return base.getActivityIcon(arg0);
    }

    @Override
    public android.graphics.drawable.Drawable getActivityIcon(android.content.Intent arg0) throws android.content.pm.PackageManager.NameNotFoundException {
        android.content.ComponentName resolved = resolveActivityComponent(arg0);
        if (resolved != null) return getActivityIcon(resolved);
        return base.getActivityIcon(arg0);
    }

    @Override
    public android.content.pm.ActivityInfo getActivityInfo(android.content.ComponentName arg0, int arg1) throws android.content.pm.PackageManager.NameNotFoundException {
        if (arg0 != null && isAbsentPackage(arg0.getPackageName())) {
            throw new NameNotFoundException(arg0.toString());
        }
        if (arg0 != null && isMicroG(arg0.getPackageName())) {
            android.content.pm.ActivityInfo found = microG.findActivity(arg0, arg1);
            if (found != null) return found;
            throw new NameNotFoundException(arg0.toString());
        }
        android.content.pm.ActivityInfo declared =
                components().find(components().getActivities(), arg0, arg1);
        if (declared != null) {
            return declared;
        }
        return base.getActivityInfo(arg0, arg1);
    }

    @Override
    public android.graphics.drawable.Drawable getActivityLogo(android.content.ComponentName arg0) throws android.content.pm.PackageManager.NameNotFoundException {
        if (handlesActivity(arg0)) {
            rejectAbsentPackage(arg0);
            return activityDrawable(arg0, 1);
        }
        return base.getActivityLogo(arg0);
    }

    @Override
    public android.graphics.drawable.Drawable getActivityLogo(android.content.Intent arg0) throws android.content.pm.PackageManager.NameNotFoundException {
        android.content.ComponentName resolved = resolveActivityComponent(arg0);
        if (resolved != null) return getActivityLogo(resolved);
        return base.getActivityLogo(arg0);
    }

    private android.content.pm.PermissionGroupInfo permissionGroup(
            android.content.pm.PermissionInfo info) {
        if (info == null || info.group == null) return null;
        android.content.pm.PermissionGroupInfo group = new android.content.pm.PermissionGroupInfo();
        group.name = info.group;
        group.packageName = info.packageName != null ? info.packageName : guestPackage();
        group.nonLocalizedLabel = info.group;
        return group;
    }

    private android.content.pm.PermissionGroupInfo declaredPermissionGroup(String name) {
        if (name == null) return null;
        if (declaredPermissions != null) {
            for (android.content.pm.PermissionInfo info : declaredPermissions) {
                if (name.equals(info.group)) return permissionGroup(info);
            }
        }
        if (microG != null) {
            for (android.content.pm.PermissionInfo info : microG.declaredPermissions()) {
                if (name.equals(info.group)) return permissionGroup(info);
            }
        }
        return null;
    }

    private void addDeclaredGroups(java.util.List<android.content.pm.PermissionGroupInfo> kept,
            java.util.Set<String> seen,
            java.lang.Iterable<android.content.pm.PermissionInfo> infos) {
        if (infos == null) return;
        for (android.content.pm.PermissionInfo info : infos) {
            if (info != null && info.group != null && !seen.contains(info.group)) {
                android.content.pm.PermissionGroupInfo group = permissionGroup(info);
                if (group != null) {
                    seen.add(info.group);
                    kept.add(group);
                }
            }
        }
    }

    @Override
    public java.util.List<android.content.pm.PermissionGroupInfo> getAllPermissionGroups(int arg0) {
        java.util.List<android.content.pm.PermissionGroupInfo> groups =
                base.getAllPermissionGroups(arg0);
        java.util.List<android.content.pm.PermissionGroupInfo> kept = new java.util.ArrayList<>();
        if (groups != null) {
            for (android.content.pm.PermissionGroupInfo info : groups) {
                if (info != null && !hidesFromPlatform(info.packageName)) kept.add(info);
            }
        }
        java.util.Set<String> seen = new java.util.HashSet<>();
        for (android.content.pm.PermissionGroupInfo info : kept) {
            if (info.name != null) seen.add(info.name);
        }
        if (declaredPermissions != null) {
            addDeclaredGroups(kept, seen, java.util.Arrays.asList(declaredPermissions));
        }
        if (microG != null) {
            addDeclaredGroups(kept, seen, microG.declaredPermissions());
        }
        return kept;
    }

    @Override
    public android.graphics.drawable.Drawable getApplicationBanner(android.content.pm.ApplicationInfo arg0) {
        if (arg0 != null && (isAbsentPackage(arg0.packageName) || isMicroG(arg0.packageName))) {
            if (isAbsentPackage(arg0.packageName)) return null;
            return microGDrawable(arg0.packageName, 2);
        }
        return base.getApplicationBanner(arg0);
    }

    @Override
    public android.graphics.drawable.Drawable getApplicationBanner(java.lang.String arg0) throws android.content.pm.PackageManager.NameNotFoundException {
        if (isAbsentPackage(arg0)) {
            throw new NameNotFoundException(arg0);
        }
        if (isMicroG(arg0)) {
            return microGDrawable(arg0, 2);
        }
        return base.getApplicationBanner(arg0);
    }

    @Override
    public int getApplicationEnabledSetting(java.lang.String arg0) {
        if (isAbsentPackage(arg0)) {
            return COMPONENT_ENABLED_STATE_DEFAULT;
        }
        if (isMicroG(arg0)) {
            return microG.applicationState(arg0);
        }
        if (isArchivePackage(arg0)) {
            return componentStates.getApplication(arg0);
        }
        return base.getApplicationEnabledSetting(arg0);
    }

    @Override
    public android.graphics.drawable.Drawable getApplicationIcon(android.content.pm.ApplicationInfo arg0) {
        if (arg0 != null && isAbsentPackage(arg0.packageName)) {
            return base.getDefaultActivityIcon();
        }
        if (arg0 != null && isMicroG(arg0.packageName)) {
            android.graphics.drawable.Drawable icon = microGDrawable(arg0.packageName, 0);
            return icon != null ? icon : base.getDefaultActivityIcon();
        }
        return base.getApplicationIcon(arg0);
    }

    /**
     * The icon of one package item.
     *
     * PackageItemInfo.loadIcon and ResolveInfo.loadIcon delegate here instead
     * of loading the drawable themselves, and on API 33+ this method is an
     * abstract member of PackageManager that the public SDK does not declare.
     * The wrapper therefore has no slot for it, and every icon in a guest list
     * dies with AbstractMethodError -- PicSay's legacy list is the first one to
     * hit it. The descriptor is spelled out by hand: it is the platform's
     * override point even though javac cannot see it.
     *
     * An item of the archive resolves its icon against the archive's own
     * resource table; an item of an installed package keeps the platform's
     * answer, badge included.
     */
    public android.graphics.drawable.Drawable loadItemIcon(
            android.content.pm.PackageItemInfo itemInfo,
            ApplicationInfo appInfo) {
        if (itemInfo != null && isMicroG(itemInfo.packageName)) {
            android.graphics.drawable.Drawable icon = microGItemIcon(itemInfo);
            return icon != null ? icon : base.getDefaultActivityIcon();
        }
        if (itemInfo != null && isArchivePackage(itemInfo.packageName)) {
            android.graphics.drawable.Drawable icon = archiveItemIcon(itemInfo);
            if (icon == null && archive != null) {
                icon = archiveResourceDrawable(archive.icon);
            }
            return icon != null ? icon : base.getDefaultActivityIcon();
        }
        if (itemInfo != null && (isAbsentPackage(itemInfo.packageName)
                || isMicroGPackage(itemInfo.packageName))) {
            return base.getDefaultActivityIcon();
        }
        try {
            java.lang.reflect.Method method = PackageManager.class.getMethod(
                    "loadItemIcon", android.content.pm.PackageItemInfo.class,
                    ApplicationInfo.class);
            Object answer = method.invoke(base, itemInfo, appInfo);
            if (answer instanceof android.graphics.drawable.Drawable) {
                return (android.graphics.drawable.Drawable) answer;
            }
        } catch (ReflectiveOperationException | RuntimeException unreachable) {
            // A drawable still has to come back; the platform's default is what
            // a missing icon would have produced anyway.
        }
        return base.getDefaultActivityIcon();
    }

    /** microG's drawable for one of its package items, or null. */
    private android.graphics.drawable.Drawable microGItemIcon(
            android.content.pm.PackageItemInfo itemInfo) {
        android.graphics.drawable.Drawable icon =
                microGResourceDrawable(itemInfo.packageName, itemInfo.icon);
        return icon != null ? icon : microGDrawable(itemInfo.packageName, 0);
    }

    /** The archive's drawable for one of its package items, or null. */
    private android.graphics.drawable.Drawable archiveItemIcon(
            android.content.pm.PackageItemInfo itemInfo) {
        if (archiveResources == null || itemInfo.icon == 0) {
            return null;
        }
        try {
            return archiveResources.getDrawable(itemInfo.icon, null);
        } catch (RuntimeException missing) {
            return null;
        }
    }

    @Override
    public android.graphics.drawable.Drawable getApplicationIcon(java.lang.String arg0) throws android.content.pm.PackageManager.NameNotFoundException {
        if (isAbsentPackage(arg0)) {
            throw new NameNotFoundException(arg0);
        }
        if (isMicroG(arg0)) {
            android.graphics.drawable.Drawable icon = microGDrawable(arg0, 0);
            return icon != null ? icon : base.getDefaultActivityIcon();
        }
        if (isArchivePackage(arg0)) {
            return loadItemIcon(archive, archive);
        }
        return base.getApplicationIcon(arg0);
    }

    @Override
    public java.lang.CharSequence getApplicationLabel(android.content.pm.ApplicationInfo arg0) {
        if (arg0 != null && isAbsentPackage(arg0.packageName)) {
            return arg0.packageName;
        }
        if (arg0 != null && isMicroG(arg0.packageName)) {
            return microG.label(arg0.packageName);
        }
        return base.getApplicationLabel(arg0);
    }

    @Override
    public android.graphics.drawable.Drawable getApplicationLogo(android.content.pm.ApplicationInfo arg0) {
        if (arg0 != null && isAbsentPackage(arg0.packageName)) {
            return null;
        }
        if (arg0 != null && isMicroG(arg0.packageName)) {
            return microGDrawable(arg0.packageName, 1);
        }
        return base.getApplicationLogo(arg0);
    }

    @Override
    public android.graphics.drawable.Drawable getApplicationLogo(java.lang.String arg0) throws android.content.pm.PackageManager.NameNotFoundException {
        if (isAbsentPackage(arg0)) {
            throw new NameNotFoundException(arg0);
        }
        if (isMicroG(arg0)) {
            return microGDrawable(arg0, 1);
        }
        return base.getApplicationLogo(arg0);
    }

    @Override
    public android.content.pm.ChangedPackages getChangedPackages(int arg0) {
        android.content.pm.ChangedPackages changed = base.getChangedPackages(arg0);
        if (changed == null) {
            return null;
        }
        java.util.List<String> names = changed.getPackageNames();
        if (names == null) {
            return changed;
        }
        java.util.List<String> kept = new java.util.ArrayList<>();
        for (String name : names) {
            if (!hidesFromPlatform(name)) kept.add(name);
        }
        if (kept.size() == names.size()) {
            return changed;
        }
        return new android.content.pm.ChangedPackages(changed.getSequenceNumber(), kept);
    }

    @Override
    public int getComponentEnabledSetting(android.content.ComponentName arg0) {
        String packageName = arg0.getPackageName();
        if (isAbsentPackage(packageName)) {
            return COMPONENT_ENABLED_STATE_DEFAULT;
        }
        if (isMicroG(packageName)) {
            return microG.componentState(arg0);
        }
        if (isArchivePackage(packageName)) {
            return componentStates.get(arg0);
        }
        return base.getComponentEnabledSetting(arg0);
    }

    @Override
    public android.graphics.drawable.Drawable getDefaultActivityIcon() {
        return base.getDefaultActivityIcon();
    }

    private android.content.res.Resources managedResources(String packageName) {
        if (isMicroG(packageName)) return microG.resources(packageName);
        if (isArchivePackage(packageName)) return archiveResources;
        return null;
    }

    @Override
    public android.graphics.drawable.Drawable getDrawable(java.lang.String arg0, int arg1, android.content.pm.ApplicationInfo arg2) {
        if (arg0 != null && hidesFromPlatform(arg0)) {
            android.content.res.Resources resources = managedResources(arg0);
            if (resources == null || arg1 == 0) return null;
            try {
                return resources.getDrawable(arg1, null);
            } catch (RuntimeException missing) {
                return null;
            }
        }
        return base.getDrawable(arg0, arg1, arg2);
    }

    @Override
    public java.util.List<android.content.pm.ApplicationInfo> getInstalledApplications(int arg0) {
        java.util.List<android.content.pm.ApplicationInfo> platform =
                base.getInstalledApplications(arg0);
        java.util.List<android.content.pm.ApplicationInfo> found = new java.util.ArrayList<>();
        if (platform != null) {
            for (android.content.pm.ApplicationInfo info : platform) {
                if (info != null && !isMicroGPackage(info.packageName) &&
                        !isAbsentPackage(info.packageName) &&
                        !isArchivePackage(info.packageName)) {
                    found.add(info);
                }
            }
        }
        if (microG != null) {
            for (String name : microG.getPackageNames()) {
                found.add(microG.applicationInfo(name, arg0));
            }
        }
        if (archive != null) {
            try {
                found.add(getApplicationInfo(guestPackage(), arg0));
            } catch (PackageManager.NameNotFoundException ignored) {
                // The archive package is always present; a missing one was not listed.
            }
        }
        return found;
    }

    @Override
    public java.util.List<android.content.pm.PackageInfo> getInstalledPackages(int arg0) {
        java.util.List<android.content.pm.PackageInfo> platform = base.getInstalledPackages(arg0);
        java.util.List<android.content.pm.PackageInfo> found = new java.util.ArrayList<>();
        if (platform != null) {
            for (android.content.pm.PackageInfo info : platform) {
                if (info != null && !isMicroGPackage(info.packageName) &&
                        !isAbsentPackage(info.packageName) &&
                        !isArchivePackage(info.packageName)) {
                    found.add(info);
                }
            }
        }
        if (microG != null) {
            for (String name : microG.getPackageNames()) {
                found.add(microG.packageInfo(name, arg0));
            }
        }
        if (archive != null) {
            try {
                found.add(getPackageInfo(guestPackage(), arg0));
            } catch (PackageManager.NameNotFoundException ignored) {
                // The archive package is always present; a missing one was not listed.
            }
        }
        return found;
    }

    @Override
    public java.lang.String getInstallerPackageName(java.lang.String arg0) {
        // An archive is not installed, so the platform has never heard of the
        // guest's package and answers with an IllegalArgumentException. The
        // callers are the analytics and ad SDKs a game starts with, and they do
        // not catch it: Gameloft's GoogleAnalyticsTracker takes the activity
        // down from onStart. A package installed from outside a store has no
        // installer, which is the answer the platform itself gives, and the one
        // every caller already handles.
        if (isArchivePackage(arg0) || isMicroGPackage(arg0) || isAbsentPackage(arg0)) {
            return null;
        }
        return base.getInstallerPackageName(arg0);
    }

    @Override
    public byte[] getInstantAppCookie() {
        return base.getInstantAppCookie();
    }

    @Override
    public int getInstantAppCookieMaxBytes() {
        return base.getInstantAppCookieMaxBytes();
    }

    @Override
    public android.content.pm.InstrumentationInfo getInstrumentationInfo(android.content.ComponentName arg0, int arg1) throws android.content.pm.PackageManager.NameNotFoundException {
        if (arg0 != null && hidesFromPlatform(arg0.getPackageName())) {
            throw new NameNotFoundException(arg0.toString());
        }
        return base.getInstrumentationInfo(arg0, arg1);
    }

    @Override
    public android.content.Intent getLaunchIntentForPackage(java.lang.String arg0) {
        if (isAbsentPackage(arg0)) {
            noteAbsentPackage(arg0);
            return null;
        }
        if (!isArchivePackage(arg0) && !isMicroG(arg0)) {
            return base.getLaunchIntentForPackage(arg0);
        }
        // As the platform builds it, from the archive's own activities.
        for (String category : new String[] {
                android.content.Intent.CATEGORY_INFO, android.content.Intent.CATEGORY_LAUNCHER}) {
            android.content.Intent intent =
                    new android.content.Intent(android.content.Intent.ACTION_MAIN)
                            .addCategory(category).setPackage(arg0);
            java.util.List<android.content.pm.ResolveInfo> found = queryIntentActivities(intent, 0);
            if (!found.isEmpty()) {
                return intent.setFlags(android.content.Intent.FLAG_ACTIVITY_NEW_TASK)
                        .setClassName(arg0, found.get(0).activityInfo.name);
            }
        }
        return null;
    }

    @Override
    public android.content.Intent getLeanbackLaunchIntentForPackage(java.lang.String arg0) {
        if (isAbsentPackage(arg0)) {
            noteAbsentPackage(arg0);
            return null;
        }
        if (isArchivePackage(arg0) || isMicroG(arg0)) {
            android.content.Intent intent = new android.content.Intent(
                    android.content.Intent.ACTION_MAIN)
                    .addCategory(android.content.Intent.CATEGORY_LEANBACK_LAUNCHER)
                    .setPackage(arg0);
            java.util.List<android.content.pm.ResolveInfo> found = queryIntentActivities(intent, 0);
            if (!found.isEmpty()) {
                return intent.setFlags(android.content.Intent.FLAG_ACTIVITY_NEW_TASK)
                        .setClassName(arg0, found.get(0).activityInfo.name);
            }
            return null;
        }
        return base.getLeanbackLaunchIntentForPackage(arg0);
    }

    @Override
    public java.lang.String getNameForUid(int arg0) {
        if (isArchiveUid(arg0)) {
            return archive.packageName;
        }
        String name = base.getNameForUid(arg0);
        return name != null && hidesFromPlatform(name) ? null : name;
    }

    @Override
    public int[] getPackageGids(java.lang.String arg0) throws android.content.pm.PackageManager.NameNotFoundException {
        if (isAbsentPackage(arg0)) {
            throw new NameNotFoundException(arg0);
        }
        if (isMicroG(arg0)) {
            return base.getPackageGids(hostPackage);
        }
        return base.getPackageGids(isArchivePackage(arg0) ? hostPackage : arg0);
    }

    @Override
    public int[] getPackageGids(java.lang.String arg0, int arg1) throws android.content.pm.PackageManager.NameNotFoundException {
        if (isAbsentPackage(arg0)) {
            throw new NameNotFoundException(arg0);
        }
        if (isMicroG(arg0)) {
            return base.getPackageGids(hostPackage, arg1);
        }
        return base.getPackageGids(isArchivePackage(arg0) ? hostPackage : arg0, arg1);
    }

    @Override
    public android.content.pm.PackageInfo getPackageInfo(android.content.pm.VersionedPackage arg0, int arg1) throws android.content.pm.PackageManager.NameNotFoundException {
        if (arg0 != null) {
            String packageName = arg0.getPackageName();
            if (isAbsentPackage(packageName)) {
                noteAbsentPackage(packageName);
                throw new NameNotFoundException(packageName + " is not installed");
            }
            if (isMicroG(packageName) || isArchivePackage(packageName)) {
                PackageInfo info = getPackageInfo(packageName, arg1);
                long requested = arg0.getLongVersionCode();
                if (requested != PackageManager.VERSION_CODE_HIGHEST
                        && requested != info.getLongVersionCode()) {
                    throw new NameNotFoundException(packageName);
                }
                return info;
            }
        }
        return base.getPackageInfo(arg0, arg1);
    }

    @Override
    public android.content.pm.PackageInstaller getPackageInstaller() {
        return base.getPackageInstaller();
    }

    @Override
    public int getPackageUid(java.lang.String arg0, int arg1) throws android.content.pm.PackageManager.NameNotFoundException {
        if (isAbsentPackage(arg0)) {
            throw new NameNotFoundException(arg0);
        }
        if (isMicroG(arg0)) {
            return base.getPackageUid(hostPackage, arg1);
        }
        return base.getPackageUid(isArchivePackage(arg0) ? hostPackage : arg0, arg1);
    }

    @Override
    public java.lang.String[] getPackagesForUid(int arg0) {
        java.lang.String[] raw = base.getPackagesForUid(arg0);
        java.util.List<String> filtered = new java.util.ArrayList<>();
        if (raw != null) {
            for (String name : raw) {
                if (!hidesFromPlatform(name)) filtered.add(name);
            }
        }
        java.lang.String[] platform = raw != null && filtered.size() != raw.length
                ? (filtered.isEmpty() ? null : filtered.toArray(new String[0])) : raw;
        if (!isArchiveUid(arg0)) {
            return platform;
        }
        java.util.LinkedHashSet<String> names = new java.util.LinkedHashSet<>();
        if (archive != null && archive.packageName != null) {
            names.add(archive.packageName);
        }
        if (microG != null) {
            names.addAll(microG.getPackageNames());
        }
        if (platform != null) {
            java.util.Collections.addAll(names, platform);
        }
        return names.isEmpty() ? null : names.toArray(new String[0]);
    }

    /** AOSP matches a package holding any of the requested permissions. */
    static boolean holdsAnyPermission(java.lang.String[] permissions,
            java.util.function.Predicate<String> holds) {
        if (permissions == null) return false;
        for (String permission : permissions) {
            if (holds.test(permission)) return true;
        }
        return false;
    }

    @Override
    public java.util.List<android.content.pm.PackageInfo> getPackagesHoldingPermissions(java.lang.String[] arg0, int arg1) {
        java.util.List<android.content.pm.PackageInfo> held =
                base.getPackagesHoldingPermissions(arg0, arg1);
        java.util.List<android.content.pm.PackageInfo> kept = new java.util.ArrayList<>();
        if (held != null) {
            for (android.content.pm.PackageInfo info : held) {
                if (info != null && !isMicroGPackage(info.packageName)
                        && !isArchivePackage(info.packageName)
                        && !isAbsentPackage(info.packageName)) {
                    kept.add(info);
                }
            }
        }
        if (arg0 != null && arg0.length > 0) {
            if (microG != null) {
                for (String name : microG.getPackageNames()) {
                    if (holdsAnyPermission(arg0,
                            permission -> microG.requestsPermission(name, permission))) {
                        try {
                            kept.add(getPackageInfo(name, arg1));
                        } catch (NameNotFoundException ignored) {
                            // The presented package was not available for this query.
                        }
                    }
                }
            }
            if (archive != null) {
                if (holdsAnyPermission(arg0,
                        permission -> checkPermission(permission, guestPackage())
                                == PackageManager.PERMISSION_GRANTED)) {
                    try {
                        kept.add(getPackageInfo(guestPackage(), arg1));
                    } catch (NameNotFoundException ignored) {
                        // The guest archive is always present here; ignore if not listed.
                    }
                }
            }
        }
        return kept;
    }

    @Override
    public android.content.pm.PermissionGroupInfo getPermissionGroupInfo(java.lang.String arg0, int arg1) throws android.content.pm.PackageManager.NameNotFoundException {
        android.content.pm.PermissionGroupInfo platform = null;
        NameNotFoundException missing = null;
        try {
            platform = base.getPermissionGroupInfo(arg0, arg1);
        } catch (NameNotFoundException error) {
            missing = error;
        }
        if (platform != null && !hidesFromPlatform(platform.packageName)) {
            return platform;
        }
        android.content.pm.PermissionGroupInfo synthesized = declaredPermissionGroup(arg0);
        if (synthesized != null) {
            return synthesized;
        }
        if (missing != null) throw missing;
        throw new NameNotFoundException(arg0);
    }

    @Override
    public android.content.pm.PermissionInfo getPermissionInfo(java.lang.String arg0, int arg1) throws android.content.pm.PackageManager.NameNotFoundException {
        android.content.pm.PermissionInfo platform = null;
        NameNotFoundException missing = null;
        try {
            platform = base.getPermissionInfo(arg0, arg1);
        } catch (NameNotFoundException error) {
            missing = error;
        }
        if (platform != null && !hidesFromPlatform(platform.packageName)) {
            return platform;
        }
        if (declaredPermissions != null) {
            for (android.content.pm.PermissionInfo declared : declaredPermissions) {
                if (declared.name.equals(arg0)) {
                    return permissionInfo(declared, arg1);
                }
            }
        }
        if (microG != null) {
            android.content.pm.PermissionInfo hosted = microG.declaredPermission(arg0);
            if (hosted != null) {
                return permissionInfo(hosted, arg1);
            }
        }
        if (missing != null) {
            throw missing;
        }
        throw new NameNotFoundException(arg0);
    }

    @Override
    public int getPreferredActivities(java.util.List<android.content.IntentFilter> arg0, java.util.List<android.content.ComponentName> arg1, java.lang.String arg2) {
        if (arg2 != null && hidesFromPlatform(arg2)) {
            return 0;
        }
        java.util.List<android.content.IntentFilter> filters = new java.util.ArrayList<>();
        java.util.List<android.content.ComponentName> components = new java.util.ArrayList<>();
        int found = base.getPreferredActivities(filters, components, arg2);
        int added = 0;
        for (int index = 0; index < found; index++) {
            android.content.ComponentName component = index < components.size()
                    ? components.get(index) : null;
            if (component != null && hidesFromPlatform(component.getPackageName())) {
                continue;
            }
            if (arg0 != null && index < filters.size()) {
                arg0.add(filters.get(index));
            }
            if (arg1 != null && component != null) {
                arg1.add(component);
            }
            added++;
        }
        return added;
    }

    @Override
    public java.util.List<android.content.pm.PackageInfo> getPreferredPackages(int arg0) {
        java.util.List<android.content.pm.PackageInfo> packages = base.getPreferredPackages(arg0);
        if (packages == null) {
            return null;
        }
        java.util.List<android.content.pm.PackageInfo> kept = new java.util.ArrayList<>();
        for (android.content.pm.PackageInfo info : packages) {
            if (info != null && !hidesFromPlatform(info.packageName)) {
                kept.add(info);
            }
        }
        return kept;
    }

    @Override
    public android.content.pm.ProviderInfo getProviderInfo(android.content.ComponentName arg0, int arg1) throws android.content.pm.PackageManager.NameNotFoundException {
        if (arg0 != null && isAbsentPackage(arg0.getPackageName())) {
            throw new NameNotFoundException(arg0.toString());
        }
        if (arg0 != null && isMicroG(arg0.getPackageName())) {
            android.content.pm.ProviderInfo found = microG.findProvider(arg0, arg1);
            if (found != null) return found;
            throw new NameNotFoundException(arg0.toString());
        }
        android.content.pm.ProviderInfo declared =
                components().find(components().getProviders(), arg0, arg1);
        if (declared != null) {
            return declared;
        }
        return base.getProviderInfo(arg0, arg1);
    }

    @Override
    public android.content.pm.ActivityInfo getReceiverInfo(android.content.ComponentName arg0, int arg1) throws android.content.pm.PackageManager.NameNotFoundException {
        if (arg0 != null && isAbsentPackage(arg0.getPackageName())) {
            throw new NameNotFoundException(arg0.toString());
        }
        if (arg0 != null && isMicroG(arg0.getPackageName())) {
            android.content.pm.ActivityInfo found = microG.findReceiver(arg0, arg1);
            if (found != null) return found;
            throw new NameNotFoundException(arg0.toString());
        }
        android.content.pm.ActivityInfo declared =
                components().find(components().getReceivers(), arg0, arg1);
        if (declared != null) {
            return declared;
        }
        return base.getReceiverInfo(arg0, arg1);
    }

    /**
     * The archive's own resource table.
     *
     * The platform answers resource queries about a package from its installed
     * copy, and an archive has none. A library that reads its own assets this
     * way -- GameCircle's {@code api_key.txt} is one -- would otherwise get
     * {@code NameNotFoundException} and refuse to initialize.
     */
    @Override
    public android.content.res.Resources getResourcesForActivity(android.content.ComponentName arg0) throws android.content.pm.PackageManager.NameNotFoundException {
        if (arg0 != null && isAbsentPackage(arg0.getPackageName())) {
            throw new NameNotFoundException(arg0.getPackageName());
        }
        if (arg0 != null && isMicroG(arg0.getPackageName())) {
            android.content.res.Resources found = microG.resources(arg0.getPackageName());
            if (found != null) return found;
            throw new NameNotFoundException(arg0.getPackageName());
        }
        if (archiveResources != null && arg0 != null && isArchivePackage(arg0.getPackageName())) {
            return archiveResources;
        }
        return base.getResourcesForActivity(arg0);
    }

    @Override
    public android.content.res.Resources getResourcesForApplication(android.content.pm.ApplicationInfo arg0) throws android.content.pm.PackageManager.NameNotFoundException {
        if (arg0 != null && isAbsentPackage(arg0.packageName)) {
            throw new NameNotFoundException(arg0.packageName);
        }
        if (arg0 != null && isMicroG(arg0.packageName)) {
            android.content.res.Resources found = microG.resources(arg0.packageName);
            if (found != null) return found;
            throw new NameNotFoundException(arg0.packageName);
        }
        if (archiveResources != null && arg0 != null && (isArchivePackage(arg0.packageName)
                || (archivePath != null && (archivePath.equals(arg0.sourceDir)
                || archivePath.equals(arg0.publicSourceDir))))) {
            return archiveResources;
        }
        return base.getResourcesForApplication(arg0);
    }

    @Override
    public android.content.res.Resources getResourcesForApplication(java.lang.String arg0) throws android.content.pm.PackageManager.NameNotFoundException {
        if (isAbsentPackage(arg0)) {
            throw new NameNotFoundException(arg0);
        }
        if (isMicroG(arg0)) {
            android.content.res.Resources found = microG.resources(arg0);
            if (found != null) return found;
            throw new NameNotFoundException(arg0);
        }
        if (archiveResources != null && isArchivePackage(arg0)) {
            return archiveResources;
        }
        return base.getResourcesForApplication(arg0);
    }

    @Override
    public android.content.pm.ServiceInfo getServiceInfo(android.content.ComponentName arg0, int arg1) throws android.content.pm.PackageManager.NameNotFoundException {
        if (arg0 != null && isAbsentPackage(arg0.getPackageName())) {
            throw new NameNotFoundException(arg0.toString());
        }
        if (arg0 != null && isMicroG(arg0.getPackageName())) {
            android.content.pm.ServiceInfo found = microG.findService(arg0, arg1);
            if (found != null) return found;
            throw new NameNotFoundException(arg0.toString());
        }
        android.content.pm.ServiceInfo declared =
                components().find(components().getServices(), arg0, arg1);
        if (declared != null) {
            return declared;
        }
        return base.getServiceInfo(arg0, arg1);
    }

    @Override
    public java.util.List<android.content.pm.SharedLibraryInfo> getSharedLibraries(int arg0) {
        return base.getSharedLibraries(arg0);
    }

    @Override
    public android.content.pm.FeatureInfo[] getSystemAvailableFeatures() {
        return base.getSystemAvailableFeatures();
    }

    @Override
    public java.lang.String[] getSystemSharedLibraryNames() {
        return base.getSystemSharedLibraryNames();
    }

    @Override
    public java.lang.CharSequence getText(java.lang.String arg0, int arg1, android.content.pm.ApplicationInfo arg2) {
        if (arg0 != null && hidesFromPlatform(arg0)) {
            android.content.res.Resources resources = managedResources(arg0);
            if (resources == null || arg1 == 0) return null;
            try {
                return resources.getText(arg1);
            } catch (RuntimeException missing) {
                return null;
            }
        }
        return base.getText(arg0, arg1, arg2);
    }

    @Override
    public android.graphics.drawable.Drawable getUserBadgedDrawableForDensity(android.graphics.drawable.Drawable arg0, android.os.UserHandle arg1, android.graphics.Rect arg2, int arg3) {
        return base.getUserBadgedDrawableForDensity(arg0, arg1, arg2, arg3);
    }

    @Override
    public android.graphics.drawable.Drawable getUserBadgedIcon(android.graphics.drawable.Drawable arg0, android.os.UserHandle arg1) {
        return base.getUserBadgedIcon(arg0, arg1);
    }

    @Override
    public java.lang.CharSequence getUserBadgedLabel(java.lang.CharSequence arg0, android.os.UserHandle arg1) {
        return base.getUserBadgedLabel(arg0, arg1);
    }

    @Override
    public android.content.res.XmlResourceParser getXml(java.lang.String arg0, int arg1, android.content.pm.ApplicationInfo arg2) {
        if (arg0 != null && hidesFromPlatform(arg0)) {
            android.content.res.Resources resources = managedResources(arg0);
            if (resources == null || arg1 == 0) return null;
            try {
                return resources.getXml(arg1);
            } catch (RuntimeException missing) {
                return null;
            }
        }
        return base.getXml(arg0, arg1, arg2);
    }

    @Override
    public boolean hasSystemFeature(java.lang.String arg0) {
        return base.hasSystemFeature(arg0);
    }

    @Override
    public boolean hasSystemFeature(java.lang.String arg0, int arg1) {
        return base.hasSystemFeature(arg0, arg1);
    }

    @Override
    public boolean isInstantApp() {
        return base.isInstantApp();
    }

    @Override
    public boolean isInstantApp(java.lang.String arg0) {
        if (arg0 != null && hidesFromPlatform(arg0)) return false;
        return base.isInstantApp(arg0);
    }

    @Override
    public boolean isPermissionRevokedByPolicy(java.lang.String arg0, java.lang.String arg1) {
        if (arg1 != null && hidesFromPlatform(arg1)) return false;
        return base.isPermissionRevokedByPolicy(arg0, arg1);
    }

    @Override
    public boolean isSafeMode() {
        return base.isSafeMode();
    }

    private static String resolvePackage(android.content.pm.ResolveInfo info) {
        if (info == null) return null;
        if (info.serviceInfo != null) return info.serviceInfo.packageName;
        if (info.activityInfo != null) return info.activityInfo.packageName;
        if (info.providerInfo != null) return info.providerInfo.packageName;
        return null;
    }

    private java.util.List<android.content.pm.ResolveInfo> withoutMicroG(
            java.util.List<android.content.pm.ResolveInfo> platform) {
        if (platform == null) return null;
        java.util.List<android.content.pm.ResolveInfo> kept = new java.util.ArrayList<>();
        for (android.content.pm.ResolveInfo info : platform) {
            if (!hidesFromPlatform(resolvePackage(info))) kept.add(info);
        }
        return kept;
    }

    @Override
    public java.util.List<android.content.pm.ResolveInfo> queryBroadcastReceivers(android.content.Intent arg0, int arg1) {
        // Nothing delivers a broadcast to these receivers; getPackageInfo has
        // always listed them, and the queries agree with it.
        if (microG != null && microG.ownsExplicit(arg0)) {
            return microG.queryReceivers(arg0, arg1);
        }
        if (targetsArchive(arg0)) {
            return components().query(components().getReceivers(), arg0, arg1);
        }
        java.util.List<android.content.pm.ResolveInfo> platform =
                platformResults(base::queryBroadcastReceivers, arg0, arg1);
        if (namesNoPackage(arg0)) {
            java.util.List<android.content.pm.ResolveInfo> extra = new java.util.ArrayList<>(
                    components().query(components().getReceivers(), arg0, arg1));
            if (microG != null) extra.addAll(microG.queryReceivers(arg0, arg1));
            return withArchive(platform, extra);
        }
        return platform;
    }

    @Override
    public java.util.List<android.content.pm.ProviderInfo> queryContentProviders(java.lang.String arg0, int arg1, int arg2) {
        java.util.List<android.content.pm.ProviderInfo> platform = base.queryContentProviders(arg0, arg1, arg2);
        if (platform != null) {
            java.util.List<android.content.pm.ProviderInfo> kept = new java.util.ArrayList<>();
            for (android.content.pm.ProviderInfo info : platform) {
                if (info != null && !hidesFromPlatform(info.packageName)) kept.add(info);
            }
            platform = kept;
        }
        // The uid counts only next to a process name; null asks for every provider.
        if (arg0 != null && arg1 != android.os.Process.myUid()) {
            return platform;
        }
        java.util.List<android.content.pm.ProviderInfo> archived = new java.util.ArrayList<>(
                components().providers(arg0, arg2));
        if (microG != null) archived.addAll(microG.queryContentProviders(arg0, arg2));
        if (archived.isEmpty()) {
            return platform;
        }
        java.util.List<android.content.pm.ProviderInfo> found = new java.util.ArrayList<>();
        if (platform != null) {
            found.addAll(platform);
        }
        found.addAll(archived);
        found.sort(ArchiveComponents.INIT_ORDER);
        return found;
    }

    @Override
    public java.util.List<android.content.pm.InstrumentationInfo> queryInstrumentation(java.lang.String arg0, int arg1) {
        if (arg0 != null && hidesFromPlatform(arg0)) {
            return new java.util.ArrayList<>();
        }
        java.util.List<android.content.pm.InstrumentationInfo> found =
                base.queryInstrumentation(arg0, arg1);
        if (found == null) {
            return null;
        }
        java.util.List<android.content.pm.InstrumentationInfo> kept = new java.util.ArrayList<>();
        for (android.content.pm.InstrumentationInfo info : found) {
            if (info != null && !hidesFromPlatform(info.packageName)) {
                kept.add(info);
            }
        }
        return kept;
    }

    interface PlatformQuery {
        java.util.List<android.content.pm.ResolveInfo> query(
                android.content.Intent intent, int flags);
    }

    /** Derives the filter-based default flag and clears filters unless requested. */
    java.util.List<android.content.pm.ResolveInfo> platformResults(
            PlatformQuery query, android.content.Intent intent, int flags) {
        boolean keepFilter = (flags & GET_RESOLVED_FILTER) != 0;
        java.util.List<android.content.pm.ResolveInfo> platform =
                withoutMicroG(query.query(intent, flags | GET_RESOLVED_FILTER));
        if (platform == null) return null;
        for (android.content.pm.ResolveInfo info : platform) {
            info.isDefault = info.filter != null
                    && info.filter.hasCategory(android.content.Intent.CATEGORY_DEFAULT);
            if (!keepFilter) {
                info.filter = null;
            }
        }
        return platform;
    }

    private java.util.List<android.content.pm.ResolveInfo> platformActivities(
            android.content.Intent intent, int flags) {
        return platformResults(base::queryIntentActivities, intent, flags);
    }

    @Override
    public java.util.List<android.content.pm.ResolveInfo> queryIntentActivities(android.content.Intent arg0, int arg1) {
        // The container hosts the archive's activities (GuestLauncher.startGuestActivity).
        if (microG != null && microG.ownsExplicit(arg0)) {
            return microG.queryActivities(arg0, arg1);
        }
        if (targetsArchive(arg0)) {
            return components().query(components().getActivities(), arg0, arg1);
        }
        java.util.List<android.content.pm.ResolveInfo> archived = new java.util.ArrayList<>();
        if (namesNoPackage(arg0)) {
            archived.addAll(components().query(components().getActivities(), arg0, arg1));
            if (microG != null) archived.addAll(microG.queryActivities(arg0, arg1));
        }
        java.util.List<android.content.pm.ResolveInfo> platform =
                platformActivities(arg0, arg1);
        if (archived.isEmpty()) {
            return platform;
        }
        return withArchive(platform, archived);
    }

    @Override
    public java.util.List<android.content.pm.ResolveInfo> queryIntentActivityOptions(android.content.ComponentName arg0, android.content.Intent[] arg1, android.content.Intent arg2, int arg3) {
        return withoutMicroG(base.queryIntentActivityOptions(arg0, arg1, arg2, arg3));
    }

    @Override
    public java.util.List<android.content.pm.ResolveInfo> queryIntentContentProviders(android.content.Intent arg0, int arg1) {
        if (microG != null && microG.ownsExplicit(arg0)) {
            return microG.queryProviders(arg0, arg1);
        }
        if (targetsArchive(arg0)) {
            return components().query(components().getProviders(), arg0, arg1);
        }
        java.util.List<android.content.pm.ResolveInfo> platform =
                platformResults(base::queryIntentContentProviders, arg0, arg1);
        if (namesNoPackage(arg0)) {
            java.util.List<android.content.pm.ResolveInfo> extra = new java.util.ArrayList<>(
                    components().query(components().getProviders(), arg0, arg1));
            if (microG != null) extra.addAll(microG.queryProviders(arg0, arg1));
            return withArchive(platform, extra);
        }
        return platform;
    }

    @Override
    public java.util.List<android.content.pm.ResolveInfo> queryIntentServices(android.content.Intent arg0, int arg1) {
        // The container starts no service of the archive's (see GuestLauncher's
        // refuseService); getPackageInfo has always listed them all the same.
        if (microG != null && microG.ownsExplicit(arg0)) {
            return microG.queryServices(arg0, arg1);
        }
        if (targetsArchive(arg0)) {
            return components().query(components().getServices(), arg0, arg1);
        }
        java.util.List<android.content.pm.ResolveInfo> platform =
                platformResults(base::queryIntentServices, arg0, arg1);
        if (namesNoPackage(arg0)) {
            java.util.List<android.content.pm.ResolveInfo> extra = new java.util.ArrayList<>(
                    components().query(components().getServices(), arg0, arg1));
            if (microG != null) extra.addAll(microG.queryServices(arg0, arg1));
            return withArchive(platform, extra);
        }
        return platform;
    }

    @Override
    public java.util.List<android.content.pm.PermissionInfo> queryPermissionsByGroup(java.lang.String arg0, int arg1) throws android.content.pm.PackageManager.NameNotFoundException {
        // The platform's permissions in the group, and the archive's own that it
        // does not know; a group only the archive uses is not unknown.
        java.util.List<android.content.pm.PermissionInfo> found = new java.util.ArrayList<>();
        NameNotFoundException unknown = null;
        boolean filteredPlatform = false;
        try {
            java.util.List<android.content.pm.PermissionInfo> platform =
                    base.queryPermissionsByGroup(arg0, arg1);
            if (platform != null) {
                for (android.content.pm.PermissionInfo info : platform) {
                    if (info != null && !hidesFromPlatform(info.packageName)) {
                        found.add(info);
                    } else if (info != null) {
                        filteredPlatform = true;
                    }
                }
            }
        } catch (NameNotFoundException missing) {
            unknown = missing;
        }
        if (declaredPermissions != null) {
            for (android.content.pm.PermissionInfo declared : declaredPermissions) {
                if (java.util.Objects.equals(declared.group, arg0)
                        && found.stream().noneMatch(known -> known.name.equals(declared.name))) {
                    found.add(permissionInfo(declared, arg1));
                }
            }
        }
        if (microG != null) {
            for (android.content.pm.PermissionInfo declared : microG.declaredPermissions()) {
                if (java.util.Objects.equals(declared.group, arg0)
                        && found.stream().noneMatch(known -> known.name.equals(declared.name))) {
                    found.add(permissionInfo(declared, arg1));
                }
            }
        }
        if (found.isEmpty()) {
            if (unknown != null) {
                throw unknown;
            }
            if (filteredPlatform) {
                throw new NameNotFoundException(arg0);
            }
        }
        return found;
    }

    @Override
    public void removePackageFromPreferred(java.lang.String arg0) {
        base.removePackageFromPreferred(arg0);
    }

    @Override
    public void removePermission(java.lang.String arg0) {
        base.removePermission(arg0);
    }

    @Override
    public android.content.pm.ResolveInfo resolveActivity(android.content.Intent arg0, int arg1) {
        if (microG != null && microG.ownsExplicit(arg0)) {
            java.util.List<android.content.pm.ResolveInfo> found = microG.queryActivities(arg0, arg1);
            if (found.size() == 1 || (found.size() > 1
                    && (found.get(0).priority != found.get(1).priority
                    || found.get(0).preferredOrder != found.get(1).preferredOrder
                    || found.get(0).isDefault != found.get(1).isDefault))) {
                return found.get(0);
            }
            return null;
        }
        android.content.pm.ActivityInfo declared = explicitArchiveActivity(arg0, arg1);
        if (declared != null) {
            android.content.pm.ResolveInfo info = new android.content.pm.ResolveInfo();
            info.activityInfo = declared;
            info.isDefault = true;
            return info;
        }
        boolean archiveOnly = targetsArchive(arg0);
        if (archiveOnly || namesNoPackage(arg0)) {
            // The platform picks the first match when it ranks above the next.
            java.util.List<android.content.pm.ResolveInfo> found = queryIntentActivities(arg0, arg1);
            if (found.size() == 1 || (found.size() > 1
                    && (found.get(0).priority != found.get(1).priority
                    || found.get(0).preferredOrder != found.get(1).preferredOrder
                    || found.get(0).isDefault != found.get(1).isDefault))) {
                return found.get(0);
            }
        }
        // A tie is settled by the user's choice or the platform's chooser, and
        // neither can name the archive's activities: the platform's answer stands.
        return archiveOnly ? null : resolveHostActivity(arg0, arg1);
    }

    private android.content.pm.ResolveInfo resolveHostActivity(
            android.content.Intent intent, int flags) {
        android.content.pm.ResolveInfo resolved = base.resolveActivity(intent, flags);
        if (resolved == null || !hidesFromPlatform(resolvePackage(resolved))) {
            return resolved;
        }
        java.util.List<android.content.pm.ResolveInfo> found =
                platformActivities(intent, flags);
        if (found == null || found.isEmpty()) {
            return null;
        }
        if (found.size() == 1) {
            return found.get(0);
        }
        found.sort(ArchiveComponents.ORDER);
        android.content.pm.ResolveInfo first = found.get(0);
        android.content.pm.ResolveInfo second = found.get(1);
        if (first.priority != second.priority
                || first.preferredOrder != second.preferredOrder
                || first.isDefault != second.isDefault) {
            return first;
        }
        return null;
    }

    @Override
    public android.content.pm.ProviderInfo resolveContentProvider(java.lang.String arg0, int arg1) {
        // The archive's providers are hosted in this process (GuestContentProviders)
        // and its resolver answers their authorities first; so does this.
        android.content.pm.ProviderInfo declared = components().provider(arg0, arg1);
        if (declared != null) {
            return declared;
        }
        if (microG != null) {
            android.content.pm.ProviderInfo hosted = microG.provider(arg0, arg1);
            if (hosted != null) return hosted;
        }
        android.content.pm.ProviderInfo platform = base.resolveContentProvider(arg0, arg1);
        return platform != null && hidesFromPlatform(platform.packageName) ? null : platform;
    }

    @Override
    public android.content.pm.ResolveInfo resolveService(android.content.Intent arg0, int arg1) {
        // The platform answers the first service its query finds.
        if (microG != null && microG.ownsExplicit(arg0)) {
            java.util.List<android.content.pm.ResolveInfo> found = microG.queryServices(arg0, arg1);
            return found.isEmpty() ? null : found.get(0);
        }
        if (targetsArchive(arg0)) {
            java.util.List<android.content.pm.ResolveInfo> found =
                    components().query(components().getServices(), arg0, arg1);
            return found.isEmpty() ? null : found.get(0);
        }
        if (namesNoPackage(arg0)) {
            java.util.List<android.content.pm.ResolveInfo> extra = new java.util.ArrayList<>(
                    components().query(components().getServices(), arg0, arg1));
            if (microG != null) extra.addAll(microG.queryServices(arg0, arg1));
            if (!extra.isEmpty()) {
                return withArchive(
                        platformResults(base::queryIntentServices, arg0, arg1), extra).get(0);
            }
        }
        return resolveHostService(arg0, arg1);
    }

    private android.content.pm.ResolveInfo resolveHostService(
            android.content.Intent intent, int flags) {
        android.content.pm.ResolveInfo resolved = base.resolveService(intent, flags);
        if (resolved == null || !hidesFromPlatform(resolvePackage(resolved))) {
            return resolved;
        }
        java.util.List<android.content.pm.ResolveInfo> found =
                platformResults(base::queryIntentServices, intent, flags);
        return found == null || found.isEmpty() ? null : found.get(0);
    }

    @Override
    public void setApplicationCategoryHint(java.lang.String arg0, int arg1) {
        base.setApplicationCategoryHint(arg0, arg1);
    }

    @Override
    public void setApplicationEnabledSetting(java.lang.String arg0, int arg1, int arg2) {
        if (isAbsentPackage(arg0)) {
            return;
        }
        if (isMicroG(arg0)) {
            microG.setApplicationState(arg0, arg1);
            return;
        }
        if (isArchivePackage(arg0)) {
            componentStates.setApplication(arg0, arg1);
            return;
        }
        base.setApplicationEnabledSetting(arg0, arg1, arg2);
    }

    @Override
    public void setComponentEnabledSetting(android.content.ComponentName arg0, int arg1, int arg2) {
        String packageName = arg0.getPackageName();
        if (isAbsentPackage(packageName)) {
            return;
        }
        if (isMicroG(packageName)) {
            microG.setComponentState(arg0, arg1);
            return;
        }
        if (isArchivePackage(packageName)) {
            componentStates.set(arg0, arg1);
            return;
        }
        base.setComponentEnabledSetting(arg0, arg1, arg2);
    }

    @Override
    public void setInstallerPackageName(java.lang.String arg0, java.lang.String arg1) {
        base.setInstallerPackageName(arg0, arg1);
    }

    @Override
    public void updateInstantAppCookie(byte[] arg0) {
        base.updateInstantAppCookie(arg0);
    }

    @Override
    public void verifyPendingInstall(int arg0, int arg1) {
        base.verifyPendingInstall(arg0, arg1);
    }

}
