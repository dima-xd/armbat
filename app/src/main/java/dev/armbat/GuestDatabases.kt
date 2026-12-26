package dev.armbat

import android.database.DatabaseErrorHandler
import android.database.sqlite.SQLiteDatabase

/** The SQLiteDatabase factories that take a path, see [GuestPaths.map]. */
@Suppress("unused") // called from rewritten guest dex
object GuestDatabases {

    @JvmStatic
    fun openDatabase(
        path: String?,
        factory: SQLiteDatabase.CursorFactory?,
        flags: Int,
    ): SQLiteDatabase = SQLiteDatabase.openDatabase(GuestPaths.current(path)!!, factory, flags)

    @JvmStatic
    fun openDatabase(
        path: String?,
        factory: SQLiteDatabase.CursorFactory?,
        flags: Int,
        errors: DatabaseErrorHandler?,
    ): SQLiteDatabase =
        SQLiteDatabase.openDatabase(GuestPaths.current(path)!!, factory, flags, errors)

    @JvmStatic
    fun openOrCreateDatabase(
        path: String?,
        factory: SQLiteDatabase.CursorFactory?,
    ): SQLiteDatabase = SQLiteDatabase.openOrCreateDatabase(GuestPaths.current(path)!!, factory)

    @JvmStatic
    fun openOrCreateDatabase(
        path: String?,
        factory: SQLiteDatabase.CursorFactory?,
        errors: DatabaseErrorHandler?,
    ): SQLiteDatabase =
        SQLiteDatabase.openOrCreateDatabase(GuestPaths.current(path)!!, factory, errors)
}
