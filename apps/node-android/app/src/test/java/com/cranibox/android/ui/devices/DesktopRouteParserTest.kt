package com.cranibox.android.ui.devices

import kotlin.test.Test
import kotlin.test.assertEquals
import kotlin.test.assertNull

class DesktopRouteParserTest {
    @Test
    fun parsesDeepLinkTarget() {
        val target = DesktopRouteParser.fromDeepLink("/__cranibox/android/desktop", "node-abc", "Mac Mini")
        assertEquals(DesktopRouteParser.Target("node-abc", "Mac Mini"), target)

        val noName = DesktopRouteParser.fromDeepLink("/__cranibox/android/desktop", "node-abc", null)
        assertEquals(DesktopRouteParser.Target("node-abc", ""), noName)

        assertNull(DesktopRouteParser.fromDeepLink("/__cranibox/android/scan", "node-abc", "Mac"))
        assertNull(DesktopRouteParser.fromDeepLink("/__cranibox/android/desktop", "  ", "Mac"))
    }

    @Test
    fun parsesLegacyHashRoute() {
        assertEquals("node-123", DesktopRouteParser.fromHashFragment("/app/device/node-123/desktop"))
        assertEquals("node-123", DesktopRouteParser.fromHashFragment("#/app/device/node-123/desktop/"))
        assertNull(DesktopRouteParser.fromHashFragment("/app/device/node-123/files"))
        assertNull(DesktopRouteParser.fromHashFragment("/app/device//desktop"))
        assertNull(DesktopRouteParser.fromHashFragment("/app/device/a/b/desktop"))
    }
}
