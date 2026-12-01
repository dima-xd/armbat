package com.nvidia.nvsi;

import android.app.Activity;

/**
 * The Java half the NVIDIA vendor library looks up by name.
 *
 * The library finds this class through the class loader of whoever calls it and
 * then resolves the members below one by one. On the vendor's own hardware the
 * shipped copy talks to services this device does not have: it posts the
 * licence question to a server and binds the store's licensing service, so a
 * call made against it waits for answers that never come. This copy answers
 * everything locally and never calls back into the library, which is what the
 * library itself does on a build that was made to run without those services:
 * the archive this container loads ships the fake licence mode on, so the
 * question is expected to be answered without a network.
 *
 * An archive that brings its own copy keeps it: the class loader only prefers
 * this one when the archive's native half runs as a host image, where the
 * vendor's own Java side can no longer work.
 */
public final class NvSecureInterfaceUtil {

    private static final NvSecureInterfaceUtil INSTANCE = new NvSecureInterfaceUtil();


    private Activity activity;
    private volatile long callbackStatus = -4;
    private String googleResponse;
    private String googleSignature;

    private NvSecureInterfaceUtil() {
    }

    public static NvSecureInterfaceUtil getInstance() {
        return INSTANCE;
    }

    public void setActivity(Activity value) {
        activity = value;
    }

    private void checkLicense(long nonce) {
        googleResponse = null;
        googleSignature = null;
        callbackStatus = -4;
    }

    private long getCallbackStatus() {
        return callbackStatus;
    }

    private String getLicenseCheckResponse() {
        return googleResponse;
    }

    private String getLicenseCheckSignature() {
        return googleSignature;
    }

    // The archive carries a licence key resource that reads "0", which is how
    // the vendor's own build asks for the local answer.
    private boolean isFakeLicenseCheckMode() {
        return true;
    }

    private boolean isOnline() {
        return false;
    }

    private String getFilesPath() {
        return activity != null ? activity.getFilesDir().getAbsolutePath() : "";
    }

    private String getCachePath() {
        return activity != null ? activity.getCacheDir().getAbsolutePath() : "";
    }

    private String getPackageName() {
        return activity != null ? activity.getPackageName() : "";
    }

    private String getGPUClassFeature() {
        return "unknown";
    }

    private String getUniqueID() {
        return "";
    }

    private String getSourceChecksum() {
        return "";
    }

    private byte[] getSnippetCode() {
        return null;
    }

    private byte[] getSnippetData() {
        return null;
    }

    private byte[] httpGetResult() {
        return null;
    }

    private void httpPost(String url, String type, byte[] data) {
    }

    private void showProgressDialog() {
    }

    private void dismissProgressDialog(boolean ok, String message) {
    }

    private void showNetworkFailedToast() {
    }

    private void showFakeModeWarningDialog() {
    }

    private void setUIFlags(int flags) {
    }

    private void setSharedSegSize(int size) {
    }

    private void cleanup() {
    }

    private void native_nvsiCancelVerification() {
    }

    private void native_nvsiContextLoaded() {
    }

    public static int nvsiInit(int mode) {
        return 0;
    }

    public static int nvsiInitEx(int mode, int flags) {
        return 0;
    }

    public static int nvsiCheckStatus() {
        return 0;
    }

    public static int nvsiClose() {
        return 0;
    }

    public static int nvsiPause() {
        return 0;
    }

    public static int nvsiResume() {
        return 0;
    }

    public static int nvsiForceRecheck() {
        return 0;
    }

    public static int nvsiForceRecheckEx(int flags) {
        return 0;
    }

    public static void nvsiLock() {
    }

    public static void nvsiUnlock() {
    }
}
