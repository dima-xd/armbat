package dev.armbat

import android.content.Intent.FLAG_ACTIVITY_CLEAR_TOP
import android.content.Intent.FLAG_ACTIVITY_NEW_TASK
import android.content.Intent.FLAG_ACTIVITY_REORDER_TO_FRONT
import android.content.pm.ActivityInfo.LAUNCH_MULTIPLE
import android.content.pm.ActivityInfo.LAUNCH_SINGLE_INSTANCE
import android.content.pm.ActivityInfo.LAUNCH_SINGLE_TASK
import android.content.pm.ActivityInfo.LAUNCH_SINGLE_TOP
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class GuestReorderTest {
    @Test
    fun theFlagMovesAnActivityToTheFront() {
        assertTrue(reordersToFront(LAUNCH_MULTIPLE, FLAG_ACTIVITY_REORDER_TO_FRONT))
        assertTrue(reordersToFront(LAUNCH_SINGLE_TOP, FLAG_ACTIVITY_REORDER_TO_FRONT))
        assertFalse(reordersToFront(LAUNCH_MULTIPLE, 0))
        assertFalse(reordersToFront(LAUNCH_MULTIPLE, FLAG_ACTIVITY_NEW_TASK))
    }

    @Test
    fun clearingTheTaskWins() {
        val both = FLAG_ACTIVITY_REORDER_TO_FRONT or FLAG_ACTIVITY_CLEAR_TOP
        assertFalse(reordersToFront(LAUNCH_MULTIPLE, both))
        assertFalse(reordersToFront(LAUNCH_SINGLE_TASK, FLAG_ACTIVITY_REORDER_TO_FRONT))
        assertFalse(reordersToFront(LAUNCH_SINGLE_INSTANCE, FLAG_ACTIVITY_REORDER_TO_FRONT))
    }
}
