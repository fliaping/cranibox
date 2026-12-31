package com.cranibox.android

import kotlin.test.Test
import kotlin.test.assertEquals

class AndroidCompatibilityTest {
    @Test
    fun classifiesMajorChineseRomFamilies() {
        assertEquals(AndroidBrandFamily.XIAOMI, AndroidCompatibility.classify("Xiaomi", "Redmi"))
        assertEquals(AndroidBrandFamily.HUAWEI_HONOR, AndroidCompatibility.classify("HONOR", "honor"))
        assertEquals(AndroidBrandFamily.OPPO_ONEPLUS, AndroidCompatibility.classify("OnePlus", "ONEPLUS"))
        assertEquals(AndroidBrandFamily.VIVO_IQOO, AndroidCompatibility.classify("vivo", "iQOO"))
    }

    @Test
    fun classifiesCommonOverseasFamiliesAndFallback() {
        assertEquals(AndroidBrandFamily.SAMSUNG, AndroidCompatibility.classify("samsung", "SM-S918B"))
        assertEquals(AndroidBrandFamily.GOOGLE_PIXEL, AndroidCompatibility.classify("Google", "Pixel"))
        assertEquals(AndroidBrandFamily.OTHER, AndroidCompatibility.classify("Fairphone", "FP5"))
    }
}
