package com.cranibox.android

import android.os.Build

/**
 * Conservative compatibility classification for user-facing background guidance.
 *
 * We intentionally do not invoke undocumented vendor settings automatically. ROMs change
 * those intents frequently; the app opens the stable Android battery/app settings and shows
 * the vendor-specific menu names as guidance instead.
 */
enum class AndroidBrandFamily(
    val labelRes: Int,
    val guidanceRes: Int,
    val needsVendorBackgroundSteps: Boolean,
) {
    XIAOMI(R.string.brand_xiaomi, R.string.battery_vendor_xiaomi, true),
    HUAWEI_HONOR(R.string.brand_huawei_honor, R.string.battery_vendor_huawei_honor, true),
    OPPO_ONEPLUS(R.string.brand_oppo_oneplus, R.string.battery_vendor_oppo_oneplus, true),
    VIVO_IQOO(R.string.brand_vivo_iqoo, R.string.battery_vendor_vivo_iqoo, true),
    SAMSUNG(R.string.brand_samsung, R.string.battery_vendor_samsung, false),
    GOOGLE_PIXEL(R.string.brand_google_pixel, R.string.battery_vendor_google_pixel, false),
    OTHER(R.string.brand_other, R.string.battery_vendor_other, false),
}

data class AndroidCompatibility(
    val family: AndroidBrandFamily,
    val manufacturer: String,
    val brand: String,
    val model: String,
) {
    companion object {
        fun current(): AndroidCompatibility = from(Build.MANUFACTURER, Build.BRAND, Build.MODEL)

        internal fun from(manufacturer: String, brand: String, model: String): AndroidCompatibility {
            return AndroidCompatibility(classify(manufacturer, brand), manufacturer, brand, model)
        }

        internal fun classify(manufacturer: String, brand: String): AndroidBrandFamily {
            val value = "$manufacturer $brand".lowercase()
            return when {
                value.contains("xiaomi") || value.contains("redmi") || value.contains("miui") ->
                    AndroidBrandFamily.XIAOMI
                value.contains("huawei") || value.contains("honor") ->
                    AndroidBrandFamily.HUAWEI_HONOR
                value.contains("oppo") || value.contains("oneplus") || value.contains("realme") || value.contains("coloros") ->
                    AndroidBrandFamily.OPPO_ONEPLUS
                value.contains("vivo") || value.contains("iqoo") ->
                    AndroidBrandFamily.VIVO_IQOO
                value.contains("samsung") -> AndroidBrandFamily.SAMSUNG
                value.contains("google") || value.contains("pixel") -> AndroidBrandFamily.GOOGLE_PIXEL
                else -> AndroidBrandFamily.OTHER
            }
        }
    }
}
