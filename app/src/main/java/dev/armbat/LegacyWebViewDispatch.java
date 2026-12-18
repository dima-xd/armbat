package dev.armbat;

import android.os.Handler;
import android.os.Looper;
import android.webkit.WebView;
import java.util.HashSet;
import java.util.Set;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/**
 * Runs legacy (targetSdk < 18) WebView API calls synchronously on the
 * main thread.
 *
 * Android 4.4's Chromium provider marshalled off-UI-thread WebView API
 * calls onto the UI thread through runOnUiThreadBlocking(); modern
 * Chromium instead enforces its thread check. GuestDex rewrites virtual
 * calls made through android.webkit.WebView to these helpers for archives
 * built before API 18, restoring that transparent dispatch for both
 * programmatic and XML-inflated views without changing WebView's class
 * identity.
 */
public final class LegacyWebViewDispatch {
    private LegacyWebViewDispatch() {}

    private interface Task<T> {
        T run() throws Throwable;
    }

    private static final class Box {
        Object value;
        Throwable error;
        volatile boolean abandoned;
    }

    private static final long DEADLOCK_TIMEOUT_SECONDS = 4L;
    private static final Looper MAIN_LOOPER = Looper.getMainLooper();
    private static final Handler MAIN_HANDLER = new Handler(MAIN_LOOPER);

    private static final Set<String> SIGNATURES = new HashSet<>();

    static {
        SIGNATURES.add("addJavascriptInterface(Ljava/lang/Object;Ljava/lang/String;)V");
        SIGNATURES.add("autofill(Landroid/util/SparseArray;)V");
        SIGNATURES.add("canGoBack()Z");
        SIGNATURES.add("canGoBackOrForward(I)Z");
        SIGNATURES.add("canGoForward()Z");
        SIGNATURES.add("canZoomIn()Z");
        SIGNATURES.add("canZoomOut()Z");
        SIGNATURES.add("capturePicture()Landroid/graphics/Picture;");
        SIGNATURES.add("clearCache(Z)V");
        SIGNATURES.add("clearFormData()V");
        SIGNATURES.add("clearHistory()V");
        SIGNATURES.add("clearMatches()V");
        SIGNATURES.add("clearSslPreferences()V");
        SIGNATURES.add("clearView()V");
        SIGNATURES.add("computeScroll()V");
        SIGNATURES.add("copyBackForwardList()Landroid/webkit/WebBackForwardList;");
        SIGNATURES.add("createPrintDocumentAdapter()Landroid/print/PrintDocumentAdapter;");
        SIGNATURES.add("createPrintDocumentAdapter(Ljava/lang/String;)Landroid/print/PrintDocumentAdapter;");
        SIGNATURES.add("createWebMessageChannel()[Landroid/webkit/WebMessagePort;");
        SIGNATURES.add("destroy()V");
        SIGNATURES.add("dispatchCreateViewTranslationRequest(Ljava/util/Map;[ILandroid/view/translation/TranslationCapability;Ljava/util/List;)V");
        SIGNATURES.add("dispatchKeyEvent(Landroid/view/KeyEvent;)Z");
        SIGNATURES.add("documentHasImages(Landroid/os/Message;)V");
        SIGNATURES.add("evaluateJavascript(Ljava/lang/String;Landroid/webkit/ValueCallback;)V");
        SIGNATURES.add("findAll(Ljava/lang/String;)I");
        SIGNATURES.add("findAllAsync(Ljava/lang/String;)V");
        SIGNATURES.add("findFocus()Landroid/view/View;");
        SIGNATURES.add("findNext(Z)V");
        SIGNATURES.add("flingScroll(II)V");
        SIGNATURES.add("freeMemory()V");
        SIGNATURES.add("getAccessibilityClassName()Ljava/lang/CharSequence;");
        SIGNATURES.add("getAccessibilityNodeProvider()Landroid/view/accessibility/AccessibilityNodeProvider;");
        SIGNATURES.add("getCertificate()Landroid/net/http/SslCertificate;");
        SIGNATURES.add("getContentHeight()I");
        SIGNATURES.add("getFavicon()Landroid/graphics/Bitmap;");
        SIGNATURES.add("getHandler()Landroid/os/Handler;");
        SIGNATURES.add("getHitTestResult()Landroid/webkit/WebView$HitTestResult;");
        SIGNATURES.add("getHttpAuthUsernamePassword(Ljava/lang/String;Ljava/lang/String;)[Ljava/lang/String;");
        SIGNATURES.add("getOriginalUrl()Ljava/lang/String;");
        SIGNATURES.add("getProgress()I");
        SIGNATURES.add("getRendererPriorityWaivedWhenNotVisible()Z");
        SIGNATURES.add("getRendererRequestedPriority()I");
        SIGNATURES.add("getScale()F");
        SIGNATURES.add("getSettings()Landroid/webkit/WebSettings;");
        SIGNATURES.add("getTextClassifier()Landroid/view/textclassifier/TextClassifier;");
        SIGNATURES.add("getTitle()Ljava/lang/String;");
        SIGNATURES.add("getUrl()Ljava/lang/String;");
        SIGNATURES.add("getWebChromeClient()Landroid/webkit/WebChromeClient;");
        SIGNATURES.add("getWebViewClient()Landroid/webkit/WebViewClient;");
        SIGNATURES.add("getWebViewLooper()Landroid/os/Looper;");
        SIGNATURES.add("getWebViewRenderProcess()Landroid/webkit/WebViewRenderProcess;");
        SIGNATURES.add("getWebViewRenderProcessClient()Landroid/webkit/WebViewRenderProcessClient;");
        SIGNATURES.add("goBack()V");
        SIGNATURES.add("goBackOrForward(I)V");
        SIGNATURES.add("goForward()V");
        SIGNATURES.add("invokeZoomPicker()V");
        SIGNATURES.add("isPrivateBrowsingEnabled()Z");
        SIGNATURES.add("isVisibleToUserForAutofill(I)Z");
        SIGNATURES.add("loadData(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V");
        SIGNATURES.add("loadDataWithBaseURL(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V");
        SIGNATURES.add("loadUrl(Ljava/lang/String;)V");
        SIGNATURES.add("loadUrl(Ljava/lang/String;Ljava/util/Map;)V");
        SIGNATURES.add("onApplyWindowInsets(Landroid/view/WindowInsets;)Landroid/view/WindowInsets;");
        SIGNATURES.add("onCheckIsTextEditor()Z");
        SIGNATURES.add("onChildViewAdded(Landroid/view/View;Landroid/view/View;)V");
        SIGNATURES.add("onChildViewRemoved(Landroid/view/View;Landroid/view/View;)V");
        SIGNATURES.add("onCreateInputConnection(Landroid/view/inputmethod/EditorInfo;)Landroid/view/inputmethod/InputConnection;");
        SIGNATURES.add("onCreateVirtualViewTranslationRequests([J[ILjava/util/function/Consumer;)V");
        SIGNATURES.add("onDragEvent(Landroid/view/DragEvent;)Z");
        SIGNATURES.add("onFinishTemporaryDetach()V");
        SIGNATURES.add("onGenericMotionEvent(Landroid/view/MotionEvent;)Z");
        SIGNATURES.add("onGlobalFocusChanged(Landroid/view/View;Landroid/view/View;)V");
        SIGNATURES.add("onHoverEvent(Landroid/view/MotionEvent;)Z");
        SIGNATURES.add("onKeyDown(ILandroid/view/KeyEvent;)Z");
        SIGNATURES.add("onKeyMultiple(IILandroid/view/KeyEvent;)Z");
        SIGNATURES.add("onKeyUp(ILandroid/view/KeyEvent;)Z");
        SIGNATURES.add("onPause()V");
        SIGNATURES.add("onProvideAutofillVirtualStructure(Landroid/view/ViewStructure;I)V");
        SIGNATURES.add("onProvideContentCaptureStructure(Landroid/view/ViewStructure;I)V");
        SIGNATURES.add("onProvideVirtualStructure(Landroid/view/ViewStructure;)V");
        SIGNATURES.add("onResolvePointerIcon(Landroid/view/MotionEvent;I)Landroid/view/PointerIcon;");
        SIGNATURES.add("onResume()V");
        SIGNATURES.add("onStartTemporaryDetach()V");
        SIGNATURES.add("onTouchEvent(Landroid/view/MotionEvent;)Z");
        SIGNATURES.add("onTrackballEvent(Landroid/view/MotionEvent;)Z");
        SIGNATURES.add("onVirtualViewTranslationResponses(Landroid/util/LongSparseArray;)V");
        SIGNATURES.add("onWindowFocusChanged(Z)V");
        SIGNATURES.add("overlayHorizontalScrollbar()Z");
        SIGNATURES.add("overlayVerticalScrollbar()Z");
        SIGNATURES.add("pageDown(Z)Z");
        SIGNATURES.add("pageUp(Z)Z");
        SIGNATURES.add("pauseTimers()V");
        SIGNATURES.add("performLongClick()Z");
        SIGNATURES.add("postUrl(Ljava/lang/String;[B)V");
        SIGNATURES.add("postVisualStateCallback(JLandroid/webkit/WebView$VisualStateCallback;)V");
        SIGNATURES.add("postWebMessage(Landroid/webkit/WebMessage;Landroid/net/Uri;)V");
        SIGNATURES.add("reload()V");
        SIGNATURES.add("removeJavascriptInterface(Ljava/lang/String;)V");
        SIGNATURES.add("requestChildRectangleOnScreen(Landroid/view/View;Landroid/graphics/Rect;Z)Z");
        SIGNATURES.add("requestFocus(ILandroid/graphics/Rect;)Z");
        SIGNATURES.add("requestFocusNodeHref(Landroid/os/Message;)V");
        SIGNATURES.add("requestImageRef(Landroid/os/Message;)V");
        SIGNATURES.add("restoreState(Landroid/os/Bundle;)Landroid/webkit/WebBackForwardList;");
        SIGNATURES.add("resumeTimers()V");
        SIGNATURES.add("savePassword(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V");
        SIGNATURES.add("saveState(Landroid/os/Bundle;)Landroid/webkit/WebBackForwardList;");
        SIGNATURES.add("saveWebArchive(Ljava/lang/String;)V");
        SIGNATURES.add("saveWebArchive(Ljava/lang/String;ZLandroid/webkit/ValueCallback;)V");
        SIGNATURES.add("setBackgroundColor(I)V");
        SIGNATURES.add("setCertificate(Landroid/net/http/SslCertificate;)V");
        SIGNATURES.add("setDownloadListener(Landroid/webkit/DownloadListener;)V");
        SIGNATURES.add("setFindListener(Landroid/webkit/WebView$FindListener;)V");
        SIGNATURES.add("setHorizontalScrollbarOverlay(Z)V");
        SIGNATURES.add("setHttpAuthUsernamePassword(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V");
        SIGNATURES.add("setInitialScale(I)V");
        SIGNATURES.add("setLayerType(ILandroid/graphics/Paint;)V");
        SIGNATURES.add("setLayoutParams(Landroid/view/ViewGroup$LayoutParams;)V");
        SIGNATURES.add("setMapTrackballToArrowKeys(Z)V");
        SIGNATURES.add("setNetworkAvailable(Z)V");
        SIGNATURES.add("setOverScrollMode(I)V");
        SIGNATURES.add("setPictureListener(Landroid/webkit/WebView$PictureListener;)V");
        SIGNATURES.add("setRendererPriorityPolicy(IZ)V");
        SIGNATURES.add("setScrollBarStyle(I)V");
        SIGNATURES.add("setTextClassifier(Landroid/view/textclassifier/TextClassifier;)V");
        SIGNATURES.add("setVerticalScrollbarOverlay(Z)V");
        SIGNATURES.add("setWebChromeClient(Landroid/webkit/WebChromeClient;)V");
        SIGNATURES.add("setWebViewClient(Landroid/webkit/WebViewClient;)V");
        SIGNATURES.add("setWebViewRenderProcessClient(Landroid/webkit/WebViewRenderProcessClient;)V");
        SIGNATURES.add("setWebViewRenderProcessClient(Ljava/util/concurrent/Executor;Landroid/webkit/WebViewRenderProcessClient;)V");
        SIGNATURES.add("shouldDelayChildPressedState()Z");
        SIGNATURES.add("showFindDialog(Ljava/lang/String;Z)Z");
        SIGNATURES.add("stopLoading()V");
        SIGNATURES.add("zoomBy(F)V");
        SIGNATURES.add("zoomIn()Z");
        SIGNATURES.add("zoomOut()Z");
    }

    public static boolean hasSignature(String name, String parameters, String returnType) {
        return SIGNATURES.contains(name + '(' + parameters + ')' + returnType);
    }

    private static RuntimeException rethrow(Throwable error) {
        if (error instanceof RuntimeException) throw (RuntimeException) error;
        if (error instanceof Error) throw (Error) error;
        return new RuntimeException(error);
    }

    private static <T> T invoke(Task<T> task) {
        try {
            return task.run();
        } catch (Throwable error) {
            throw rethrow(error);
        }
    }

    @SuppressWarnings("unchecked")
    private static <T> T callOnMain(Task<T> task) {
        if (Looper.myLooper() == MAIN_LOOPER) {
            return invoke(task);
        }
        Box box = new Box();
        CountDownLatch done = new CountDownLatch(1);
        if (!MAIN_HANDLER.post(() -> {
            if (box.abandoned) {
                done.countDown();
                return;
            }
            try {
                box.value = task.run();
            } catch (Throwable error) {
                box.error = error;
            } finally {
                done.countDown();
            }
        })) {
            throw new IllegalStateException("main looper is not accepting WebView dispatch");
        }
        boolean completed;
        try {
            completed = done.await(DEADLOCK_TIMEOUT_SECONDS, TimeUnit.SECONDS);
        } catch (InterruptedException error) {
            box.abandoned = true;
            Thread.currentThread().interrupt();
            throw new RuntimeException("interrupted while dispatching WebView call", error);
        }
        if (!completed) {
            // Match the old provider's deadlock detector: an off-thread call
            // cannot make progress while the UI thread is itself blocked.
            box.abandoned = true;
            throw new RuntimeException("Probable deadlock detected due to WebView API being called "
                    + "on incorrect thread while the UI thread is blocked.");
        }
        if (box.error != null) {
            throw rethrow(box.error);
        }
        T result = (T) box.value;
        return result;
    }

    public static void addJavascriptInterface(android.webkit.WebView view, java.lang.Object p0, java.lang.String p1) {
        callOnMain(() -> {
            view.addJavascriptInterface(p0, p1);
            return null;
        });
    }

    public static void autofill(android.webkit.WebView view, android.util.SparseArray p0) {
        callOnMain(() -> {
            view.autofill(p0);
            return null;
        });
    }

    public static boolean canGoBack(android.webkit.WebView view) {
        return callOnMain(() -> view.canGoBack());
    }

    public static boolean canGoBackOrForward(android.webkit.WebView view, int p0) {
        return callOnMain(() -> view.canGoBackOrForward(p0));
    }

    public static boolean canGoForward(android.webkit.WebView view) {
        return callOnMain(() -> view.canGoForward());
    }

    public static boolean canZoomIn(android.webkit.WebView view) {
        return callOnMain(() -> view.canZoomIn());
    }

    public static boolean canZoomOut(android.webkit.WebView view) {
        return callOnMain(() -> view.canZoomOut());
    }

    public static android.graphics.Picture capturePicture(android.webkit.WebView view) {
        return callOnMain(() -> view.capturePicture());
    }

    public static void clearCache(android.webkit.WebView view, boolean p0) {
        callOnMain(() -> {
            view.clearCache(p0);
            return null;
        });
    }

    public static void clearFormData(android.webkit.WebView view) {
        callOnMain(() -> {
            view.clearFormData();
            return null;
        });
    }

    public static void clearHistory(android.webkit.WebView view) {
        callOnMain(() -> {
            view.clearHistory();
            return null;
        });
    }

    public static void clearMatches(android.webkit.WebView view) {
        callOnMain(() -> {
            view.clearMatches();
            return null;
        });
    }

    public static void clearSslPreferences(android.webkit.WebView view) {
        callOnMain(() -> {
            view.clearSslPreferences();
            return null;
        });
    }

    public static void clearView(android.webkit.WebView view) {
        callOnMain(() -> {
            view.clearView();
            return null;
        });
    }

    public static void computeScroll(android.webkit.WebView view) {
        callOnMain(() -> {
            view.computeScroll();
            return null;
        });
    }

    public static android.webkit.WebBackForwardList copyBackForwardList(android.webkit.WebView view) {
        return callOnMain(() -> view.copyBackForwardList());
    }

    public static android.print.PrintDocumentAdapter createPrintDocumentAdapter(android.webkit.WebView view) {
        return callOnMain(() -> view.createPrintDocumentAdapter());
    }

    public static android.print.PrintDocumentAdapter createPrintDocumentAdapter(android.webkit.WebView view, java.lang.String p0) {
        return callOnMain(() -> view.createPrintDocumentAdapter(p0));
    }

    public static android.webkit.WebMessagePort[] createWebMessageChannel(android.webkit.WebView view) {
        return callOnMain(() -> view.createWebMessageChannel());
    }

    public static void destroy(android.webkit.WebView view) {
        callOnMain(() -> {
            view.destroy();
            return null;
        });
    }

    public static void dispatchCreateViewTranslationRequest(android.webkit.WebView view, java.util.Map p0, int[] p1, android.view.translation.TranslationCapability p2, java.util.List p3) {
        callOnMain(() -> {
            view.dispatchCreateViewTranslationRequest(p0, p1, p2, p3);
            return null;
        });
    }

    public static boolean dispatchKeyEvent(android.webkit.WebView view, android.view.KeyEvent p0) {
        return callOnMain(() -> view.dispatchKeyEvent(p0));
    }

    public static void documentHasImages(android.webkit.WebView view, android.os.Message p0) {
        callOnMain(() -> {
            view.documentHasImages(p0);
            return null;
        });
    }

    public static void evaluateJavascript(android.webkit.WebView view, java.lang.String p0, android.webkit.ValueCallback p1) {
        callOnMain(() -> {
            view.evaluateJavascript(p0, p1);
            return null;
        });
    }

    public static int findAll(android.webkit.WebView view, java.lang.String p0) {
        return callOnMain(() -> view.findAll(p0));
    }

    public static void findAllAsync(android.webkit.WebView view, java.lang.String p0) {
        callOnMain(() -> {
            view.findAllAsync(p0);
            return null;
        });
    }

    public static android.view.View findFocus(android.webkit.WebView view) {
        return callOnMain(() -> view.findFocus());
    }

    public static void findNext(android.webkit.WebView view, boolean p0) {
        callOnMain(() -> {
            view.findNext(p0);
            return null;
        });
    }

    public static void flingScroll(android.webkit.WebView view, int p0, int p1) {
        callOnMain(() -> {
            view.flingScroll(p0, p1);
            return null;
        });
    }

    public static void freeMemory(android.webkit.WebView view) {
        callOnMain(() -> {
            view.freeMemory();
            return null;
        });
    }

    public static java.lang.CharSequence getAccessibilityClassName(android.webkit.WebView view) {
        return callOnMain(() -> view.getAccessibilityClassName());
    }

    public static android.view.accessibility.AccessibilityNodeProvider getAccessibilityNodeProvider(android.webkit.WebView view) {
        return callOnMain(() -> view.getAccessibilityNodeProvider());
    }

    public static android.net.http.SslCertificate getCertificate(android.webkit.WebView view) {
        return callOnMain(() -> view.getCertificate());
    }

    public static int getContentHeight(android.webkit.WebView view) {
        return callOnMain(() -> view.getContentHeight());
    }

    public static android.graphics.Bitmap getFavicon(android.webkit.WebView view) {
        return callOnMain(() -> view.getFavicon());
    }

    public static android.os.Handler getHandler(android.webkit.WebView view) {
        return callOnMain(() -> view.getHandler());
    }

    public static android.webkit.WebView.HitTestResult getHitTestResult(android.webkit.WebView view) {
        return callOnMain(() -> view.getHitTestResult());
    }

    public static java.lang.String[] getHttpAuthUsernamePassword(android.webkit.WebView view, java.lang.String p0, java.lang.String p1) {
        return callOnMain(() -> view.getHttpAuthUsernamePassword(p0, p1));
    }

    public static java.lang.String getOriginalUrl(android.webkit.WebView view) {
        return callOnMain(() -> view.getOriginalUrl());
    }

    public static int getProgress(android.webkit.WebView view) {
        return callOnMain(() -> view.getProgress());
    }

    public static boolean getRendererPriorityWaivedWhenNotVisible(android.webkit.WebView view) {
        return callOnMain(() -> view.getRendererPriorityWaivedWhenNotVisible());
    }

    public static int getRendererRequestedPriority(android.webkit.WebView view) {
        return callOnMain(() -> view.getRendererRequestedPriority());
    }

    public static float getScale(android.webkit.WebView view) {
        return callOnMain(() -> view.getScale());
    }

    public static android.webkit.WebSettings getSettings(android.webkit.WebView view) {
        return callOnMain(() -> view.getSettings());
    }

    public static android.view.textclassifier.TextClassifier getTextClassifier(android.webkit.WebView view) {
        return callOnMain(() -> view.getTextClassifier());
    }

    public static java.lang.String getTitle(android.webkit.WebView view) {
        return callOnMain(() -> view.getTitle());
    }

    public static java.lang.String getUrl(android.webkit.WebView view) {
        return callOnMain(() -> view.getUrl());
    }

    public static android.webkit.WebChromeClient getWebChromeClient(android.webkit.WebView view) {
        return callOnMain(() -> view.getWebChromeClient());
    }

    public static android.webkit.WebViewClient getWebViewClient(android.webkit.WebView view) {
        return callOnMain(() -> view.getWebViewClient());
    }

    public static android.os.Looper getWebViewLooper(android.webkit.WebView view) {
        return callOnMain(() -> view.getWebViewLooper());
    }

    public static android.webkit.WebViewRenderProcess getWebViewRenderProcess(android.webkit.WebView view) {
        return callOnMain(() -> view.getWebViewRenderProcess());
    }

    public static android.webkit.WebViewRenderProcessClient getWebViewRenderProcessClient(android.webkit.WebView view) {
        return callOnMain(() -> view.getWebViewRenderProcessClient());
    }

    public static void goBack(android.webkit.WebView view) {
        callOnMain(() -> {
            view.goBack();
            return null;
        });
    }

    public static void goBackOrForward(android.webkit.WebView view, int p0) {
        callOnMain(() -> {
            view.goBackOrForward(p0);
            return null;
        });
    }

    public static void goForward(android.webkit.WebView view) {
        callOnMain(() -> {
            view.goForward();
            return null;
        });
    }

    public static void invokeZoomPicker(android.webkit.WebView view) {
        callOnMain(() -> {
            view.invokeZoomPicker();
            return null;
        });
    }

    public static boolean isPrivateBrowsingEnabled(android.webkit.WebView view) {
        return callOnMain(() -> view.isPrivateBrowsingEnabled());
    }

    public static boolean isVisibleToUserForAutofill(android.webkit.WebView view, int p0) {
        return callOnMain(() -> view.isVisibleToUserForAutofill(p0));
    }

    public static void loadData(android.webkit.WebView view, java.lang.String p0, java.lang.String p1, java.lang.String p2) {
        callOnMain(() -> {
            view.loadData(p0, p1, p2);
            return null;
        });
    }

    public static void loadDataWithBaseURL(android.webkit.WebView view, java.lang.String p0, java.lang.String p1, java.lang.String p2, java.lang.String p3, java.lang.String p4) {
        callOnMain(() -> {
            view.loadDataWithBaseURL(p0, p1, p2, p3, p4);
            return null;
        });
    }

    public static void loadUrl(android.webkit.WebView view, java.lang.String p0) {
        callOnMain(() -> {
            view.loadUrl(p0);
            return null;
        });
    }

    public static void loadUrl(android.webkit.WebView view, java.lang.String p0, java.util.Map p1) {
        callOnMain(() -> {
            view.loadUrl(p0, p1);
            return null;
        });
    }

    public static android.view.WindowInsets onApplyWindowInsets(android.webkit.WebView view, android.view.WindowInsets p0) {
        return callOnMain(() -> view.onApplyWindowInsets(p0));
    }

    public static boolean onCheckIsTextEditor(android.webkit.WebView view) {
        return callOnMain(() -> view.onCheckIsTextEditor());
    }

    public static void onChildViewAdded(android.webkit.WebView view, android.view.View p0, android.view.View p1) {
        callOnMain(() -> {
            view.onChildViewAdded(p0, p1);
            return null;
        });
    }

    public static void onChildViewRemoved(android.webkit.WebView view, android.view.View p0, android.view.View p1) {
        callOnMain(() -> {
            view.onChildViewRemoved(p0, p1);
            return null;
        });
    }

    public static android.view.inputmethod.InputConnection onCreateInputConnection(android.webkit.WebView view, android.view.inputmethod.EditorInfo p0) {
        return callOnMain(() -> view.onCreateInputConnection(p0));
    }

    public static void onCreateVirtualViewTranslationRequests(android.webkit.WebView view, long[] p0, int[] p1, java.util.function.Consumer p2) {
        callOnMain(() -> {
            view.onCreateVirtualViewTranslationRequests(p0, p1, p2);
            return null;
        });
    }

    public static boolean onDragEvent(android.webkit.WebView view, android.view.DragEvent p0) {
        return callOnMain(() -> view.onDragEvent(p0));
    }

    public static void onFinishTemporaryDetach(android.webkit.WebView view) {
        callOnMain(() -> {
            view.onFinishTemporaryDetach();
            return null;
        });
    }

    public static boolean onGenericMotionEvent(android.webkit.WebView view, android.view.MotionEvent p0) {
        return callOnMain(() -> view.onGenericMotionEvent(p0));
    }

    public static void onGlobalFocusChanged(android.webkit.WebView view, android.view.View p0, android.view.View p1) {
        callOnMain(() -> {
            view.onGlobalFocusChanged(p0, p1);
            return null;
        });
    }

    public static boolean onHoverEvent(android.webkit.WebView view, android.view.MotionEvent p0) {
        return callOnMain(() -> view.onHoverEvent(p0));
    }

    public static boolean onKeyDown(android.webkit.WebView view, int p0, android.view.KeyEvent p1) {
        return callOnMain(() -> view.onKeyDown(p0, p1));
    }

    public static boolean onKeyMultiple(android.webkit.WebView view, int p0, int p1, android.view.KeyEvent p2) {
        return callOnMain(() -> view.onKeyMultiple(p0, p1, p2));
    }

    public static boolean onKeyUp(android.webkit.WebView view, int p0, android.view.KeyEvent p1) {
        return callOnMain(() -> view.onKeyUp(p0, p1));
    }

    public static void onPause(android.webkit.WebView view) {
        callOnMain(() -> {
            view.onPause();
            return null;
        });
    }

    public static void onProvideAutofillVirtualStructure(android.webkit.WebView view, android.view.ViewStructure p0, int p1) {
        callOnMain(() -> {
            view.onProvideAutofillVirtualStructure(p0, p1);
            return null;
        });
    }

    public static void onProvideContentCaptureStructure(android.webkit.WebView view, android.view.ViewStructure p0, int p1) {
        callOnMain(() -> {
            view.onProvideContentCaptureStructure(p0, p1);
            return null;
        });
    }

    public static void onProvideVirtualStructure(android.webkit.WebView view, android.view.ViewStructure p0) {
        callOnMain(() -> {
            view.onProvideVirtualStructure(p0);
            return null;
        });
    }

    public static android.view.PointerIcon onResolvePointerIcon(android.webkit.WebView view, android.view.MotionEvent p0, int p1) {
        return callOnMain(() -> view.onResolvePointerIcon(p0, p1));
    }

    public static void onResume(android.webkit.WebView view) {
        callOnMain(() -> {
            view.onResume();
            return null;
        });
    }

    public static void onStartTemporaryDetach(android.webkit.WebView view) {
        callOnMain(() -> {
            view.onStartTemporaryDetach();
            return null;
        });
    }

    public static boolean onTouchEvent(android.webkit.WebView view, android.view.MotionEvent p0) {
        return callOnMain(() -> view.onTouchEvent(p0));
    }

    public static boolean onTrackballEvent(android.webkit.WebView view, android.view.MotionEvent p0) {
        return callOnMain(() -> view.onTrackballEvent(p0));
    }

    public static void onVirtualViewTranslationResponses(android.webkit.WebView view, android.util.LongSparseArray p0) {
        callOnMain(() -> {
            view.onVirtualViewTranslationResponses(p0);
            return null;
        });
    }

    public static void onWindowFocusChanged(android.webkit.WebView view, boolean p0) {
        callOnMain(() -> {
            view.onWindowFocusChanged(p0);
            return null;
        });
    }

    public static boolean overlayHorizontalScrollbar(android.webkit.WebView view) {
        return callOnMain(() -> view.overlayHorizontalScrollbar());
    }

    public static boolean overlayVerticalScrollbar(android.webkit.WebView view) {
        return callOnMain(() -> view.overlayVerticalScrollbar());
    }

    public static boolean pageDown(android.webkit.WebView view, boolean p0) {
        return callOnMain(() -> view.pageDown(p0));
    }

    public static boolean pageUp(android.webkit.WebView view, boolean p0) {
        return callOnMain(() -> view.pageUp(p0));
    }

    public static void pauseTimers(android.webkit.WebView view) {
        callOnMain(() -> {
            view.pauseTimers();
            return null;
        });
    }

    public static boolean performLongClick(android.webkit.WebView view) {
        return callOnMain(() -> view.performLongClick());
    }

    public static void postUrl(android.webkit.WebView view, java.lang.String p0, byte[] p1) {
        callOnMain(() -> {
            view.postUrl(p0, p1);
            return null;
        });
    }

    public static void postVisualStateCallback(android.webkit.WebView view, long p0, android.webkit.WebView.VisualStateCallback p1) {
        callOnMain(() -> {
            view.postVisualStateCallback(p0, p1);
            return null;
        });
    }

    public static void postWebMessage(android.webkit.WebView view, android.webkit.WebMessage p0, android.net.Uri p1) {
        callOnMain(() -> {
            view.postWebMessage(p0, p1);
            return null;
        });
    }

    public static void reload(android.webkit.WebView view) {
        callOnMain(() -> {
            view.reload();
            return null;
        });
    }

    public static void removeJavascriptInterface(android.webkit.WebView view, java.lang.String p0) {
        callOnMain(() -> {
            view.removeJavascriptInterface(p0);
            return null;
        });
    }

    public static boolean requestChildRectangleOnScreen(android.webkit.WebView view, android.view.View p0, android.graphics.Rect p1, boolean p2) {
        return callOnMain(() -> view.requestChildRectangleOnScreen(p0, p1, p2));
    }

    public static boolean requestFocus(android.webkit.WebView view, int p0, android.graphics.Rect p1) {
        return callOnMain(() -> view.requestFocus(p0, p1));
    }

    public static void requestFocusNodeHref(android.webkit.WebView view, android.os.Message p0) {
        callOnMain(() -> {
            view.requestFocusNodeHref(p0);
            return null;
        });
    }

    public static void requestImageRef(android.webkit.WebView view, android.os.Message p0) {
        callOnMain(() -> {
            view.requestImageRef(p0);
            return null;
        });
    }

    public static android.webkit.WebBackForwardList restoreState(android.webkit.WebView view, android.os.Bundle p0) {
        return callOnMain(() -> view.restoreState(p0));
    }

    public static void resumeTimers(android.webkit.WebView view) {
        callOnMain(() -> {
            view.resumeTimers();
            return null;
        });
    }

    public static void savePassword(android.webkit.WebView view, java.lang.String p0, java.lang.String p1, java.lang.String p2) {
        callOnMain(() -> {
            view.savePassword(p0, p1, p2);
            return null;
        });
    }

    public static android.webkit.WebBackForwardList saveState(android.webkit.WebView view, android.os.Bundle p0) {
        return callOnMain(() -> view.saveState(p0));
    }

    public static void saveWebArchive(android.webkit.WebView view, java.lang.String p0) {
        callOnMain(() -> {
            view.saveWebArchive(p0);
            return null;
        });
    }

    public static void saveWebArchive(android.webkit.WebView view, java.lang.String p0, boolean p1, android.webkit.ValueCallback p2) {
        callOnMain(() -> {
            view.saveWebArchive(p0, p1, p2);
            return null;
        });
    }

    public static void setBackgroundColor(android.webkit.WebView view, int p0) {
        callOnMain(() -> {
            view.setBackgroundColor(p0);
            return null;
        });
    }

    public static void setCertificate(android.webkit.WebView view, android.net.http.SslCertificate p0) {
        callOnMain(() -> {
            view.setCertificate(p0);
            return null;
        });
    }

    public static void setDownloadListener(android.webkit.WebView view, android.webkit.DownloadListener p0) {
        callOnMain(() -> {
            view.setDownloadListener(p0);
            return null;
        });
    }

    public static void setFindListener(android.webkit.WebView view, android.webkit.WebView.FindListener p0) {
        callOnMain(() -> {
            view.setFindListener(p0);
            return null;
        });
    }

    public static void setHorizontalScrollbarOverlay(android.webkit.WebView view, boolean p0) {
        callOnMain(() -> {
            view.setHorizontalScrollbarOverlay(p0);
            return null;
        });
    }

    public static void setHttpAuthUsernamePassword(android.webkit.WebView view, java.lang.String p0, java.lang.String p1, java.lang.String p2, java.lang.String p3) {
        callOnMain(() -> {
            view.setHttpAuthUsernamePassword(p0, p1, p2, p3);
            return null;
        });
    }

    public static void setInitialScale(android.webkit.WebView view, int p0) {
        callOnMain(() -> {
            view.setInitialScale(p0);
            return null;
        });
    }

    public static void setLayerType(android.webkit.WebView view, int p0, android.graphics.Paint p1) {
        callOnMain(() -> {
            view.setLayerType(p0, p1);
            return null;
        });
    }

    public static void setLayoutParams(android.webkit.WebView view, android.view.ViewGroup.LayoutParams p0) {
        callOnMain(() -> {
            view.setLayoutParams(p0);
            return null;
        });
    }

    public static void setMapTrackballToArrowKeys(android.webkit.WebView view, boolean p0) {
        callOnMain(() -> {
            view.setMapTrackballToArrowKeys(p0);
            return null;
        });
    }

    public static void setNetworkAvailable(android.webkit.WebView view, boolean p0) {
        callOnMain(() -> {
            view.setNetworkAvailable(p0);
            return null;
        });
    }

    public static void setOverScrollMode(android.webkit.WebView view, int p0) {
        callOnMain(() -> {
            view.setOverScrollMode(p0);
            return null;
        });
    }

    public static void setPictureListener(android.webkit.WebView view, android.webkit.WebView.PictureListener p0) {
        callOnMain(() -> {
            view.setPictureListener(p0);
            return null;
        });
    }

    public static void setRendererPriorityPolicy(android.webkit.WebView view, int p0, boolean p1) {
        callOnMain(() -> {
            view.setRendererPriorityPolicy(p0, p1);
            return null;
        });
    }

    public static void setScrollBarStyle(android.webkit.WebView view, int p0) {
        callOnMain(() -> {
            view.setScrollBarStyle(p0);
            return null;
        });
    }

    public static void setTextClassifier(android.webkit.WebView view, android.view.textclassifier.TextClassifier p0) {
        callOnMain(() -> {
            view.setTextClassifier(p0);
            return null;
        });
    }

    public static void setVerticalScrollbarOverlay(android.webkit.WebView view, boolean p0) {
        callOnMain(() -> {
            view.setVerticalScrollbarOverlay(p0);
            return null;
        });
    }

    public static void setWebChromeClient(android.webkit.WebView view, android.webkit.WebChromeClient p0) {
        callOnMain(() -> {
            view.setWebChromeClient(p0);
            return null;
        });
    }

    public static void setWebViewClient(android.webkit.WebView view, android.webkit.WebViewClient p0) {
        callOnMain(() -> {
            view.setWebViewClient(p0);
            return null;
        });
    }

    public static void setWebViewRenderProcessClient(android.webkit.WebView view, android.webkit.WebViewRenderProcessClient p0) {
        callOnMain(() -> {
            view.setWebViewRenderProcessClient(p0);
            return null;
        });
    }

    public static void setWebViewRenderProcessClient(android.webkit.WebView view, java.util.concurrent.Executor p0, android.webkit.WebViewRenderProcessClient p1) {
        callOnMain(() -> {
            view.setWebViewRenderProcessClient(p0, p1);
            return null;
        });
    }

    public static boolean shouldDelayChildPressedState(android.webkit.WebView view) {
        return callOnMain(() -> view.shouldDelayChildPressedState());
    }

    public static boolean showFindDialog(android.webkit.WebView view, java.lang.String p0, boolean p1) {
        return callOnMain(() -> view.showFindDialog(p0, p1));
    }

    public static void stopLoading(android.webkit.WebView view) {
        callOnMain(() -> {
            view.stopLoading();
            return null;
        });
    }

    public static void zoomBy(android.webkit.WebView view, float p0) {
        callOnMain(() -> {
            view.zoomBy(p0);
            return null;
        });
    }

    public static boolean zoomIn(android.webkit.WebView view) {
        return callOnMain(() -> view.zoomIn());
    }

    public static boolean zoomOut(android.webkit.WebView view) {
        return callOnMain(() -> view.zoomOut());
    }
}
