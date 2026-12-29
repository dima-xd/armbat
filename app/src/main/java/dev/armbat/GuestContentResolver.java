package dev.armbat;

import android.content.ContentResolver;
import android.content.Context;
import android.content.IContentProvider;

import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;

/**
 * The ContentResolver a guest sees.
 *
 * The platform's resolver answers every authority from the system's provider
 * registry, and an archive's own providers are not in that registry because the
 * archive is never installed: the call ends in
 * {@code IllegalArgumentException: Unknown URL content://...}. Piano Tiles 2
 * queries its own provider from the main thread and dies at startup.
 *
 * The class extends ContentResolver, hands out the guest's hosted provider
 * (see GuestContentProviders) when the authority is one the archive declares,
 * and otherwise calls the same method on the host's resolver. The choice can
 * only be made here: query/insert/update/delete are final in ContentResolver,
 * and the protected acquire methods are the point where the platform asks for
 * a provider. Those methods are hidden API -- absent from android.jar, and
 * greylisted rather than blocked -- hence reflection to keep the system's own
 * answer for every other authority.
 */
final class GuestContentResolver extends ContentResolver {
    private static final String TAG = "Armbat";

    private final ContentResolver system;
    private final GuestContentProviderSource providers;

    private final Method acquire;
    private final Method acquireUnstable;
    private final Method release;
    private final Method releaseUnstable;
    private final Method died;

    GuestContentResolver(Context context, ContentResolver system, GuestContentProviderSource providers) {
        super(context);
        this.system = system;
        this.providers = providers;
        this.acquire = find("acquireProvider", new Class<?>[] {Context.class, String.class});
        this.acquireUnstable =
                find("acquireUnstableProvider", new Class<?>[] {Context.class, String.class});
        this.release = find("releaseProvider", new Class<?>[] {IContentProvider.class});
        this.releaseUnstable =
                find("releaseUnstableProvider", new Class<?>[] {IContentProvider.class});
        this.died = find("unstableProviderDied", new Class<?>[] {IContentProvider.class});
    }

    // Not annotated: android.jar does not declare these, they are abstract in
    // the platform class this inherits from.

    protected IContentProvider acquireProvider(Context context, String name) {
        Object local = providers.acquire(name);
        if (local != null) {
            return (IContentProvider) local;
        }
        return (IContentProvider) invoke(acquire, new Object[] {context, name});
    }

    protected IContentProvider acquireUnstableProvider(Context context, String name) {
        Object local = providers.acquire(name);
        if (local != null) {
            return (IContentProvider) local;
        }
        return (IContentProvider) invoke(acquireUnstable, new Object[] {context, name});
    }

    public boolean releaseProvider(IContentProvider provider) {
        // The guest's provider is a local object with no registry entry: there
        // is nothing to release, and answering "not released" keeps a client
        // from closing it.
        if (providers.owns(provider)) {
            return false;
        }
        Object result = invoke(release, new Object[] {provider});
        return result instanceof Boolean && (Boolean) result;
    }

    public boolean releaseUnstableProvider(IContentProvider provider) {
        if (providers.owns(provider)) {
            return false;
        }
        Object result = invoke(releaseUnstable, new Object[] {provider});
        return result instanceof Boolean && (Boolean) result;
    }

    public void unstableProviderDied(IContentProvider provider) {
        if (providers.owns(provider)) {
            return;
        }
        invoke(died, new Object[] {provider});
    }

    private Object invoke(Method method, Object[] args) {
        if (method == null) {
            return null;
        }
        try {
            return method.invoke(system, args);
        } catch (InvocationTargetException error) {
            Throwable cause = error.getCause();
            if (cause instanceof RuntimeException) {
                throw (RuntimeException) cause;
            }
            if (cause instanceof Error) {
                throw (Error) cause;
            }
            throw new IllegalStateException(cause);
        } catch (IllegalAccessException | IllegalArgumentException error) {
            // A failed system call is answered as an absent provider, which is
            // what the caller already handles as "not installed".
            ArmbatLog.INSTANCE.e(TAG, "content resolver: " + method.getName() + " failed", error);
            return null;
        }
    }

    private static Method find(String name, Class<?>[] types) {
        try {
            Method method = ContentResolver.class.getDeclaredMethod(name, types);
            method.setAccessible(true);
            return method;
        } catch (NoSuchMethodException | RuntimeException error) {
            ArmbatLog.INSTANCE.e(TAG, "content resolver: no " + name, error);
            return null;
        }
    }
}
