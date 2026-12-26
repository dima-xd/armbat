package android.app;

import android.os.Bundle;
import android.util.Log;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.View;

/**
 * The container's android.app.NativeActivity.
 *
 * The platform class cannot host an armeabi-v7a archive: it looks for a 64-bit
 * library, dlopens it and hands the framework's native glue an activity whose
 * code would have to run as arm64 in this process. This class keeps the same
 * contract towards the archive (onCreate starts the native world, the window
 * arrives later, the lifecycle is forwarded) but the code behind it runs in the
 * guest world under the JIT.
 *
 * It has to carry this name: the runtime verifies that the loader resolves
 * android.app.NativeActivity to the class it is defining, and refuses anything
 * else. The container's guest class loader answers the name with this dex.
 */
public class NativeActivity extends Activity {
    private static final String TAG = "Armbat";

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        // The surface belongs to the window, as in the platform class: an archive
        // may replace the content view and still draws into the same surface.
        getWindow().takeSurface(new SurfaceHolder.Callback2() {
            @Override
            public void surfaceCreated(SurfaceHolder holder) {
                call("windowCreated", Surface.class, holder.getSurface());
            }

            @Override
            public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
                // The platform reports a surface of a new shape to a native
                // activity as resized plus redraw needed. The engine is told the
                // same way, once surfaces exist and again whenever the window is
                // re-laid out -- a rotation is exactly that.
                call("windowResized", null, null);
            }

            @Override
            public void surfaceDestroyed(SurfaceHolder holder) {
                call("windowDestroyed", null, null);
            }

            @Override
            public void surfaceRedrawNeeded(SurfaceHolder holder) {
                // surfaceChanged already asks the engine to redraw.
            }
        });
        setContentView(new View(this));

        // The native side starts before the window exists, exactly as in the
        // platform class: the engine sets itself up here and waits for the
        // surface before it draws anything. The activity object goes first:
        // ANativeActivity.clazz is part of the struct onCreate receives.
        call("activity", Object.class, this);
        call("create", Surface.class, null);
    }

    @Override
    protected void onStart() {
        super.onStart();
        send(0);
    }

    @Override
    protected void onResume() {
        super.onResume();
        send(1);
    }

    @Override
    protected void onPause() {
        send(3);
        super.onPause();
    }

    @Override
    protected void onStop() {
        send(4);
        super.onStop();
    }

    @Override
    protected void onDestroy() {
        send(5);
        super.onDestroy();
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        send(6);
    }

    /**
     * Runs the platform-side initialisation of a vendor library the archive
     * links against. That library looks its Java half up by name through the
     * class loader of the calling class, and this class belongs to the
     * archive's loader, which is where that half lives. It gets a thread of its
     * own because the library waits for a report made from Java, while the
     * thread that starts the native world has to wait for the library.
     */
    public static void nvsiInitThread() {
        Thread thread = new Thread(new Runnable() {
            @Override
            public void run() {
                call("nvsiInit", null, null);
            }
        }, "nvsi-init");
        thread.start();
    }

    /**
     * Reaches the container without a compile-time dependency: this dex is
     * built on its own and only meets dev.armbat.GuestNatives at runtime.
     */
    private static Object nativeInstance;

    private static Object natives() throws Exception {
        Object instance = nativeInstance;
        if (instance == null) {
            Class<?> type = Class.forName("dev.armbat.GuestNatives");
            instance = type.getField("INSTANCE").get(null);
            nativeInstance = instance;
        }
        return instance;
    }

    private static void send(int event) {
        try {
            Object instance = natives();
            instance.getClass().getMethod("lifecycle", int.class).invoke(instance, event);
        } catch (Throwable error) {
            Log.e(TAG, "guest lifecycle " + event + " failed", error);
        }
    }

    private static void call(String name, Class<?> type, Object argument) {
        try {
            Object instance = natives();
            if (type == null) {
                instance.getClass().getMethod(name).invoke(instance);
            } else {
                instance.getClass().getMethod(name, type).invoke(instance, argument);
            }
        } catch (Throwable error) {
            Log.e(TAG, "guest " + name + " failed", error);
        }
    }
}
