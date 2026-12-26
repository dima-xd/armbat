package dev.armbat

import android.content.Intent.FLAG_ACTIVITY_CLEAR_TASK
import android.content.Intent.FLAG_ACTIVITY_CLEAR_TOP
import android.content.Intent.FLAG_ACTIVITY_MULTIPLE_TASK
import android.content.Intent.FLAG_ACTIVITY_NEW_DOCUMENT
import android.content.Intent.FLAG_ACTIVITY_NEW_TASK
import android.content.Intent.FLAG_ACTIVITY_REORDER_TO_FRONT
import android.content.pm.ActivityInfo.LAUNCH_MULTIPLE
import android.content.pm.ActivityInfo.LAUNCH_SINGLE_INSTANCE
import android.content.pm.ActivityInfo.LAUNCH_SINGLE_INSTANCE_PER_TASK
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
        assertFalse(
            reordersToFront(LAUNCH_SINGLE_INSTANCE_PER_TASK, FLAG_ACTIVITY_REORDER_TO_FRONT),
        )
        assertFalse(reordersInANewTask(FLAG_ACTIVITY_CLEAR_TASK))
    }

    @Test
    fun aNewTaskOrDocumentWins() {
        assertTrue(reordersInANewTask(0))
        assertFalse(reordersInANewTask(FLAG_ACTIVITY_MULTIPLE_TASK))
        val document = FLAG_ACTIVITY_REORDER_TO_FRONT or FLAG_ACTIVITY_NEW_DOCUMENT
        assertFalse(reordersToFront(LAUNCH_MULTIPLE, document))
    }

    /** Both flags count only together with FLAG_ACTIVITY_NEW_TASK. */
    private fun reordersInANewTask(flag: Int): Boolean {
        val flags = FLAG_ACTIVITY_REORDER_TO_FRONT or flag
        assertTrue(reordersToFront(LAUNCH_MULTIPLE, flags))
        return reordersToFront(LAUNCH_MULTIPLE, flags or FLAG_ACTIVITY_NEW_TASK)
    }
}
