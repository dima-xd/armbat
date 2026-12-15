package dev.armbat;

import android.util.SparseArray;
import android.util.SparseBooleanArray;
import android.util.SparseIntArray;
import android.util.SparseLongArray;

/**
 * The sparse arrays an archive built before Android 10 allocates.
 *
 * Until Android 13 the no-argument constructors of these four classes
 * allocated room for ten entries; Android 14 made them start empty. An
 * application that targets Android 9 or earlier is exempt from the bounds
 * check on `valueAt`, `keyAt` and `setValueAt` (see GuestLauncher.start) and
 * reads the backing array directly, so `new SparseArray().valueAt(0)` answered
 * null on Android 13 and throws on Android 14. Fieldrunners 2 looks its first
 * touch up exactly that way.
 *
 * GuestDex points such an archive's allocations of the platform classes at
 * these subclasses, which keep the earlier default and declare the same
 * constructors, so the object is still the platform type everywhere the
 * archive or the framework expects one. LongSparseArray kept its default of
 * ten and is not replaced.
 */
public final class GuestSparseArrays {
    /** The default capacity of the no-argument constructors before Android 14. */
    static final int LEGACY_CAPACITY = 10;

    private GuestSparseArrays() {
    }

    public static class Objects<E> extends SparseArray<E> {
        public Objects() {
            super(LEGACY_CAPACITY);
        }

        public Objects(int initialCapacity) {
            super(initialCapacity);
        }
    }

    public static class Ints extends SparseIntArray {
        public Ints() {
            super(LEGACY_CAPACITY);
        }

        public Ints(int initialCapacity) {
            super(initialCapacity);
        }
    }

    public static class Booleans extends SparseBooleanArray {
        public Booleans() {
            super(LEGACY_CAPACITY);
        }

        public Booleans(int initialCapacity) {
            super(initialCapacity);
        }
    }

    public static class Longs extends SparseLongArray {
        public Longs() {
            super(LEGACY_CAPACITY);
        }

        public Longs(int initialCapacity) {
            super(initialCapacity);
        }
    }
}
