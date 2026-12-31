package com.cranibox.android.ui.phone

import kotlin.test.Test
import kotlin.test.assertEquals
import kotlin.test.assertFalse
import kotlin.test.assertNotNull
import kotlin.test.assertNull
import kotlin.test.assertTrue

class VirtualScreenGeometryTest {
    @Test
    fun rejectsZeroDimensions() {
        assertNull(VirtualScreenGeometry.map(0, 800, 1080, 1920, 100f, 100f))
        assertNull(VirtualScreenGeometry.map(400, 0, 1080, 1920, 100f, 100f))
        assertNull(VirtualScreenGeometry.map(400, 800, 0, 1920, 100f, 100f))
        assertNull(VirtualScreenGeometry.map(400, 800, 1080, 0, 100f, 100f))
    }

    @Test
    fun mapsLetterboxedCenterAndClampsOutsideEdges() {
        // 1000x1000 view displaying a 500x1000 portrait virtual display -> scale 1.0, left offset 250.
        val center = VirtualScreenGeometry.map(1000, 1000, 500, 1000, 500f, 500f)
        assertNotNull(center)
        assertTrue(center.inside)
        assertEquals(250, center.x)
        assertEquals(500, center.y)

        val leftBar = VirtualScreenGeometry.map(1000, 1000, 500, 1000, 100f, 500f)
        assertNotNull(leftBar)
        assertFalse(leftBar.inside)
        assertEquals(0, leftBar.x)
        assertEquals(500, leftBar.y)

        val rightBar = VirtualScreenGeometry.map(1000, 1000, 500, 1000, 900f, 1200f)
        assertNotNull(rightBar)
        assertFalse(rightBar.inside)
        assertEquals(499, rightBar.x)
        assertEquals(999, rightBar.y)
    }

    @Test
    fun fractionalLetterboxEdgeIsOutside() {
        val edge = VirtualScreenGeometry.map(1000, 1000, 500, 1000, 249.5f, 500f)
        assertNotNull(edge)
        assertFalse(edge.inside)
        assertEquals(0, edge.x)
    }
}
