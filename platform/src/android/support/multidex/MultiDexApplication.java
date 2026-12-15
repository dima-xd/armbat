package android.support.multidex;

import android.app.Application;

/**
 * The {@code MultiDexApplication} an archive built against the old support
 * library names in its manifest.
 *
 * A protector's shell ships a stub Application only, so the real class lives
 * in the dex the shell decrypts at run time. While that dex cannot reach the
 * runtime (see GuestLauncher.recoverProtectorDex), the platform's attempt to
 * instantiate the Application fails, and the shell, which does not expect the
 * call to return with a pending exception, aborts the process. This stand-in
 * lets the Application exist; it has nothing to install because the container
 * puts every dex of an archive in the class path up front. An archive that
 * carries its own copy resolves that one first, since archive dexes precede
 * the platform dex.
 */
public class MultiDexApplication extends Application {
}
