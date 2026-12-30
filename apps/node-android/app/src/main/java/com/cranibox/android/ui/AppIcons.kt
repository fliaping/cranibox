package com.cranibox.android.ui

import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.PathFillType
import androidx.compose.ui.graphics.SolidColor
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.graphics.StrokeJoin
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.graphics.vector.PathBuilder
import androidx.compose.ui.graphics.vector.path
import androidx.compose.ui.unit.dp

/**
 * Lightweight Material-style 24dp vector icons used across the Android UI.
 * Keeping only the ~20 icons we actually render avoids bundling `material-icons-extended`
 * (~40 MB of DEX classes).
 */
internal object AppIcons {
    private fun filled(name: String, block: PathBuilder.() -> Unit): ImageVector =
        ImageVector.Builder(
            name = name,
            defaultWidth = 24.dp,
            defaultHeight = 24.dp,
            viewportWidth = 24f,
            viewportHeight = 24f,
        ).apply {
            path(
                fill = SolidColor(Color.Black),
                pathFillType = PathFillType.NonZero,
                pathBuilder = block,
            )
        }.build()

    private fun stroked(name: String, block: PathBuilder.() -> Unit): ImageVector =
        ImageVector.Builder(
            name = name,
            defaultWidth = 24.dp,
            defaultHeight = 24.dp,
            viewportWidth = 24f,
            viewportHeight = 24f,
        ).apply {
            path(
                stroke = SolidColor(Color.Black),
                strokeLineWidth = 2f,
                strokeLineCap = StrokeCap.Round,
                strokeLineJoin = StrokeJoin.Round,
                pathBuilder = block,
            )
        }.build()

    val ArrowBack: ImageVector by lazy {
        filled("ArrowBack") {
            moveTo(20f, 11f); horizontalLineTo(7.83f); lineToRelative(5.59f, -5.59f)
            lineTo(12f, 4f); lineToRelative(-8f, 8f); lineToRelative(8f, 8f)
            lineToRelative(1.41f, -1.41f); lineTo(7.83f, 13f); horizontalLineTo(20f); verticalLineToRelative(-2f); close()
        }
    }

    val Add: ImageVector by lazy {
        filled("Add") {
            moveTo(19f, 13f); horizontalLineToRelative(-6f); verticalLineToRelative(6f); horizontalLineToRelative(-2f)
            verticalLineToRelative(-6f); horizontalLineTo(5f); verticalLineToRelative(-2f); horizontalLineToRelative(6f)
            verticalLineTo(5f); horizontalLineToRelative(2f); verticalLineToRelative(6f); horizontalLineToRelative(6f); verticalLineToRelative(2f); close()
        }
    }

    val Refresh: ImageVector by lazy {
        filled("Refresh") {
            moveTo(17.65f, 6.35f)
            curveTo(16.2f, 4.9f, 14.21f, 4f, 12f, 4f)
            curveToRelative(-4.42f, 0f, -7.99f, 3.58f, -7.99f, 8f)
            reflectiveCurveToRelative(3.57f, 8f, 7.99f, 8f)
            curveToRelative(3.73f, 0f, 6.84f, -2.55f, 7.73f, -6f)
            horizontalLineToRelative(-2.08f)
            curveToRelative(-0.82f, 2.33f, -3.04f, 4f, -5.65f, 4f)
            curveToRelative(-3.31f, 0f, -6f, -2.69f, -6f, -6f)
            reflectiveCurveToRelative(2.69f, -6f, 6f, -6f)
            curveToRelative(1.66f, 0f, 3.14f, 0.69f, 4.22f, 1.78f)
            lineTo(13f, 11f); horizontalLineToRelative(7f); verticalLineTo(4f); lineToRelative(-2.35f, 2.35f); close()
        }
    }

    val Send: ImageVector by lazy {
        filled("Send") {
            moveTo(4.01f, 6.03f); lineToRelative(7.51f, 3.22f); lineToRelative(-7.52f, -1f); lineToRelative(0.01f, -2.22f)
            moveTo(11.51f, 14.75f); lineTo(4f, 17.97f); verticalLineToRelative(-2.22f); lineToRelative(7.51f, -1f)
            moveTo(2.01f, 3f); lineTo(2f, 10f); lineToRelative(15f, 2f); lineToRelative(-15f, 2f)
            lineToRelative(0.01f, 7f); lineTo(23f, 12f); lineTo(2.01f, 3f); close()
        }
    }

    val Stop: ImageVector by lazy {
        filled("Stop") {
            moveTo(16f, 8f); verticalLineToRelative(8f); horizontalLineTo(8f); verticalLineTo(8f); horizontalLineToRelative(8f)
            moveTo(18f, 6f); horizontalLineTo(6f); verticalLineToRelative(12f); horizontalLineToRelative(12f); verticalLineTo(6f); close()
        }
    }

    val Settings: ImageVector by lazy {
        stroked("Settings") {
            moveTo(12f, 15f)
            arcTo(3f, 3f, 0f, isMoreThanHalf = true, isPositiveArc = false, 12f, 9f)
            arcTo(3f, 3f, 0f, isMoreThanHalf = true, isPositiveArc = false, 12f, 15f)
            moveTo(19.4f, 15f); lineToRelative(1.1f, 0.8f); lineToRelative(-1.5f, 2.6f); lineToRelative(-1.3f, -0.4f)
            lineToRelative(-1.2f, 0.7f); lineToRelative(-0.3f, 1.3f); horizontalLineToRelative(-3f); lineToRelative(-0.3f, -1.3f)
            lineToRelative(-1.2f, -0.7f); lineToRelative(-1.3f, 0.4f); lineToRelative(-1.5f, -2.6f); lineToRelative(1.1f, -0.8f)
            verticalLineToRelative(-1.4f); lineToRelative(-1.1f, -0.8f); lineToRelative(1.5f, -2.6f); lineToRelative(1.3f, 0.4f)
            lineToRelative(1.2f, -0.7f); lineToRelative(0.3f, -1.3f); horizontalLineToRelative(3f); lineToRelative(0.3f, 1.3f)
            lineToRelative(1.2f, 0.7f); lineToRelative(1.3f, -0.4f); lineToRelative(1.5f, 2.6f); lineToRelative(-1.1f, 0.8f); close()
        }
    }

    val History: ImageVector by lazy {
        filled("History") {
            moveTo(13f, 3f); curveToRelative(-4.97f, 0f, -9f, 4.03f, -9f, 9f); horizontalLineTo(1f)
            lineToRelative(3.89f, 3.89f); lineToRelative(0.07f, 0.14f); lineTo(9f, 12f); horizontalLineTo(6f)
            curveToRelative(0f, -3.87f, 3.13f, -7f, 7f, -7f); reflectiveCurveToRelative(7f, 3.13f, 7f, 7f)
            reflectiveCurveToRelative(-3.13f, 7f, -7f, 7f); curveToRelative(-1.93f, 0f, -3.68f, -0.79f, -4.94f, -2.06f)
            lineToRelative(-1.42f, 1.42f); curveTo(8.27f, 19.99f, 10.51f, 21f, 13f, 21f)
            curveToRelative(4.97f, 0f, 9f, -4.03f, 9f, -9f); reflectiveCurveToRelative(-4.03f, -9f, -9f, -9f); close()
            moveTo(12f, 8f); verticalLineToRelative(5f); lineToRelative(4.25f, 2.52f); lineToRelative(0.77f, -1.28f)
            lineToRelative(-3.52f, -2.09f); verticalLineTo(8f); horizontalLineTo(12f); close()
        }
    }

    val ContentCopy: ImageVector by lazy {
        filled("ContentCopy") {
            moveTo(16f, 1f); horizontalLineTo(4f); curveToRelative(-1.1f, 0f, -2f, 0.9f, -2f, 2f); verticalLineToRelative(14f)
            horizontalLineToRelative(2f); verticalLineTo(3f); horizontalLineToRelative(12f); verticalLineTo(1f); close()
            moveTo(19f, 5f); horizontalLineTo(8f); curveToRelative(-1.1f, 0f, -2f, 0.9f, -2f, 2f); verticalLineToRelative(14f)
            curveToRelative(0f, 1.1f, 0.9f, 2f, 2f, 2f); horizontalLineToRelative(11f); curveToRelative(1.1f, 0f, 2f, -0.9f, 2f, -2f)
            verticalLineTo(7f); curveToRelative(0f, -1.1f, -0.9f, -2f, -2f, -2f); close()
            moveTo(19f, 21f); horizontalLineTo(8f); verticalLineTo(7f); horizontalLineToRelative(11f); verticalLineToRelative(14f); close()
        }
    }

    val Dashboard: ImageVector by lazy {
        filled("Dashboard") {
            moveTo(19f, 5f); verticalLineToRelative(2f); horizontalLineToRelative(-4f); verticalLineTo(5f); horizontalLineToRelative(4f)
            moveTo(9f, 5f); verticalLineToRelative(6f); horizontalLineTo(5f); verticalLineTo(5f); horizontalLineToRelative(4f)
            moveTo(19f, 13f); verticalLineToRelative(6f); horizontalLineToRelative(-4f); verticalLineToRelative(-6f); horizontalLineToRelative(4f)
            moveTo(9f, 17f); verticalLineToRelative(2f); horizontalLineTo(5f); verticalLineToRelative(-2f); horizontalLineToRelative(4f)
            moveTo(21f, 3f); horizontalLineToRelative(-8f); verticalLineToRelative(6f); horizontalLineToRelative(8f); verticalLineTo(3f); close()
            moveTo(11f, 3f); horizontalLineTo(3f); verticalLineToRelative(10f); horizontalLineToRelative(8f); verticalLineTo(3f); close()
            moveTo(21f, 11f); horizontalLineToRelative(-8f); verticalLineToRelative(10f); horizontalLineToRelative(8f); verticalLineTo(11f); close()
            moveTo(11f, 15f); horizontalLineTo(3f); verticalLineToRelative(6f); horizontalLineToRelative(8f); verticalLineToRelative(-6f); close()
        }
    }

    val Devices: ImageVector by lazy {
        filled("Devices") {
            moveTo(4f, 6f); horizontalLineToRelative(18f); verticalLineTo(4f); horizontalLineTo(4f)
            curveToRelative(-1.1f, 0f, -2f, 0.9f, -2f, 2f); verticalLineToRelative(11f); horizontalLineTo(0f); verticalLineToRelative(3f)
            horizontalLineToRelative(14f); verticalLineToRelative(-3f); horizontalLineTo(4f); verticalLineTo(6f); close()
            moveTo(23f, 8f); horizontalLineToRelative(-6f); curveToRelative(-0.55f, 0f, -1f, 0.45f, -1f, 1f); verticalLineToRelative(10f)
            curveToRelative(0f, 0.55f, 0.45f, 1f, 1f, 1f); horizontalLineToRelative(6f); curveToRelative(0.55f, 0f, 1f, -0.45f, 1f, -1f)
            verticalLineTo(9f); curveToRelative(0f, -0.55f, -0.45f, -1f, -1f, -1f); close()
            moveTo(22f, 17f); horizontalLineToRelative(-4f); verticalLineToRelative(-7f); horizontalLineToRelative(4f); verticalLineToRelative(7f); close()
        }
    }

    val ChatBubble: ImageVector by lazy {
        filled("ChatBubble") {
            moveTo(20f, 2f); horizontalLineTo(4f); curveToRelative(-1.1f, 0f, -2f, 0.9f, -2f, 2f); verticalLineToRelative(18f)
            lineToRelative(4f, -4f); horizontalLineToRelative(14f); curveToRelative(1.1f, 0f, 2f, -0.9f, 2f, -2f)
            verticalLineTo(4f); curveToRelative(0f, -1.1f, -0.9f, -2f, -2f, -2f); close()
            moveTo(20f, 16f); horizontalLineTo(6f); lineToRelative(-2f, 2f); verticalLineTo(4f); horizontalLineToRelative(16f); verticalLineToRelative(12f); close()
        }
    }

    val Inbox: ImageVector by lazy {
        filled("Inbox") {
            moveTo(19f, 3f); horizontalLineTo(5f); curveToRelative(-1.1f, 0f, -2f, 0.9f, -2f, 2f); verticalLineToRelative(14f)
            curveToRelative(0f, 1.1f, 0.89f, 2f, 2f, 2f); horizontalLineToRelative(14f); curveToRelative(1.1f, 0f, 2f, -0.9f, 2f, -2f)
            verticalLineTo(5f); curveToRelative(0f, -1.1f, -0.9f, -2f, -2f, -2f); close()
            moveTo(19f, 19f); horizontalLineTo(5f); verticalLineToRelative(-3f); horizontalLineToRelative(3.56f)
            curveToRelative(0.69f, 1.19f, 1.97f, 2f, 3.45f, 2f); reflectiveCurveToRelative(2.75f, -0.81f, 3.45f, -2f)
            horizontalLineTo(19f); verticalLineToRelative(3f); close()
            moveTo(19f, 14f); horizontalLineToRelative(-4.99f); curveToRelative(0f, 1.1f, -0.9f, 2f, -2f, 2f)
            reflectiveCurveToRelative(-2f, -0.9f, -2f, -2f); horizontalLineTo(5f); verticalLineTo(5f); horizontalLineToRelative(14f); verticalLineToRelative(9f); close()
        }
    }

    val PhoneAndroid: ImageVector by lazy {
        filled("PhoneAndroid") {
            moveTo(16f, 1f); horizontalLineTo(8f); curveTo(6.34f, 1f, 5f, 2.34f, 5f, 4f); verticalLineToRelative(16f)
            curveToRelative(0f, 1.66f, 1.34f, 3f, 3f, 3f); horizontalLineToRelative(8f); curveToRelative(1.66f, 0f, 3f, -1.34f, 3f, -3f)
            verticalLineTo(4f); curveToRelative(0f, -1.66f, -1.34f, -3f, -3f, -3f); close()
            moveTo(17f, 18f); horizontalLineTo(7f); verticalLineTo(4f); horizontalLineToRelative(10f); verticalLineToRelative(14f); close()
            moveTo(14f, 21f); horizontalLineToRelative(-4f); verticalLineToRelative(-1f); horizontalLineToRelative(4f); verticalLineToRelative(1f); close()
        }
    }

    val CheckCircle: ImageVector by lazy {
        filled("CheckCircle") {
            moveTo(12f, 2f); curveTo(6.48f, 2f, 2f, 6.48f, 2f, 12f); reflectiveCurveToRelative(4.48f, 10f, 10f, 10f)
            reflectiveCurveToRelative(10f, -4.48f, 10f, -10f); reflectiveCurveTo(17.52f, 2f, 12f, 2f); close()
            moveTo(12f, 20f); curveToRelative(-4.41f, 0f, -8f, -3.59f, -8f, -8f); reflectiveCurveToRelative(3.59f, -8f, 8f, -8f)
            reflectiveCurveToRelative(8f, 3.59f, 8f, 8f); reflectiveCurveToRelative(-3.59f, 8f, -8f, 8f); close()
            moveTo(16.59f, 7.58f); lineTo(10f, 14.17f); lineToRelative(-2.59f, -2.58f); lineTo(6f, 13f)
            lineToRelative(4f, 4f); lineToRelative(8f, -8f); close()
        }
    }

    val Schedule: ImageVector by lazy {
        filled("Schedule") {
            moveTo(11.99f, 2f); curveTo(6.47f, 2f, 2f, 6.48f, 2f, 12f); reflectiveCurveToRelative(4.47f, 10f, 9.99f, 10f)
            curveTo(17.52f, 22f, 22f, 17.52f, 22f, 12f); reflectiveCurveTo(17.52f, 2f, 11.99f, 2f); close()
            moveTo(12f, 20f); curveToRelative(-4.42f, 0f, -8f, -3.58f, -8f, -8f); reflectiveCurveToRelative(3.58f, -8f, 8f, -8f)
            reflectiveCurveToRelative(8f, 3.58f, 8f, 8f); reflectiveCurveToRelative(-3.58f, 8f, -8f, 8f); close()
            moveTo(12.5f, 7f); horizontalLineTo(11f); verticalLineToRelative(6f); lineToRelative(5.25f, 3.15f)
            lineToRelative(0.75f, -1.23f); lineToRelative(-4.5f, -2.67f); verticalLineTo(7f); close()
        }
    }

    val ExpandMore: ImageVector by lazy {
        filled("ExpandMore") {
            moveTo(16.59f, 8.59f); lineTo(12f, 13.17f); lineTo(7.41f, 8.59f); lineTo(6f, 10f)
            lineToRelative(6f, 6f); lineToRelative(6f, -6f); close()
        }
    }

    val ExpandLess: ImageVector by lazy {
        filled("ExpandLess") {
            moveTo(12f, 8f); lineToRelative(-6f, 6f); lineToRelative(1.41f, 1.41f); lineTo(12f, 10.83f)
            lineToRelative(4.59f, 4.58f); lineTo(18f, 14f); close()
        }
    }

    val Mouse: ImageVector by lazy {
        stroked("Mouse") {
            moveTo(7f, 9f); curveToRelative(0f, -3.3f, 2.2f, -6f, 5f, -6f); reflectiveCurveToRelative(5f, 2.7f, 5f, 6f)
            verticalLineToRelative(6f); curveToRelative(0f, 3.3f, -2.2f, 6f, -5f, 6f); reflectiveCurveToRelative(-5f, -2.7f, -5f, -6f); close()
            moveTo(12f, 3f); verticalLineToRelative(6f)
        }
    }

    val Keyboard: ImageVector by lazy {
        filled("Keyboard") {
            moveTo(20f, 7f); verticalLineToRelative(10f); horizontalLineTo(4f); verticalLineTo(7f); horizontalLineToRelative(16f)
            moveTo(20f, 5f); horizontalLineTo(4f); curveToRelative(-1.1f, 0f, -2f, 0.9f, -2f, 2f); verticalLineToRelative(10f)
            curveToRelative(0f, 1.1f, 0.9f, 2f, 2f, 2f); horizontalLineToRelative(16f); curveToRelative(1.1f, 0f, 2f, -0.9f, 2f, -2f)
            verticalLineTo(7f); curveToRelative(0f, -1.1f, -0.9f, -2f, -2f, -2f); close()
            moveTo(11f, 8f); horizontalLineToRelative(2f); verticalLineToRelative(2f); horizontalLineToRelative(-2f); close()
            moveTo(11f, 11f); horizontalLineToRelative(2f); verticalLineToRelative(2f); horizontalLineToRelative(-2f); close()
            moveTo(8f, 8f); horizontalLineToRelative(2f); verticalLineToRelative(2f); horizontalLineTo(8f); close()
            moveTo(8f, 11f); horizontalLineToRelative(2f); verticalLineToRelative(2f); horizontalLineTo(8f); close()
            moveTo(5f, 11f); horizontalLineToRelative(2f); verticalLineToRelative(2f); horizontalLineTo(5f); close()
            moveTo(5f, 8f); horizontalLineToRelative(2f); verticalLineToRelative(2f); horizontalLineTo(5f); close()
            moveTo(8f, 14f); horizontalLineToRelative(8f); verticalLineToRelative(2f); horizontalLineTo(8f); close()
            moveTo(14f, 11f); horizontalLineToRelative(2f); verticalLineToRelative(2f); horizontalLineToRelative(-2f); close()
            moveTo(14f, 8f); horizontalLineToRelative(2f); verticalLineToRelative(2f); horizontalLineToRelative(-2f); close()
            moveTo(17f, 11f); horizontalLineToRelative(2f); verticalLineToRelative(2f); horizontalLineToRelative(-2f); close()
            moveTo(17f, 8f); horizontalLineToRelative(2f); verticalLineToRelative(2f); horizontalLineToRelative(-2f); close()
        }
    }

    val ScreenRotation: ImageVector by lazy {
        stroked("ScreenRotation") {
            moveTo(7.5f, 4.5f); lineTo(19.5f, 16.5f); lineTo(16.5f, 19.5f); lineTo(4.5f, 7.5f); close()
            moveTo(16f, 4f); curveToRelative(2.2f, 0.8f, 3.8f, 2.6f, 4.3f, 5f)
            moveTo(8f, 20f); curveToRelative(-2.2f, -0.8f, -3.8f, -2.6f, -4.3f, -5f)
        }
    }
}
