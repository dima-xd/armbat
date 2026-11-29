package android.content;

/**
 * Compile-time stand-in for the platform's provider transport interface.
 *
 * The interface is public at runtime but absent from android.jar, and it is the
 * handle a ContentResolver returns from its abstract acquire methods. The
 * container only carries the handle around: every call on it is made by the
 * platform (a provider of the guest is served by the platform's own transact
 * path), so no methods have to be declared here. This declaration is only seen
 * by the compiler -- it is a compileOnly class path entry and never ends up in
 * the APK; the runtime uses the platform's own interface.
 */
public interface IContentProvider {
}
