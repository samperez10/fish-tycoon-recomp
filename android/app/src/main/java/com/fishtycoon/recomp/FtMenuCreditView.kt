package com.fishtycoon.recomp

import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.RectF
import android.graphics.Typeface
import android.view.View
import android.view.WindowInsets

/**
 * Borderless, crisp drop-shadowed "v1.0.0 · xnote12" version & credits badge embedded
 * directly inside the top-right open-water corner of Fish Tycoon's 800x600 Main Menu.
 *
 * Shown only when on the Main Menu with no modal dialog open; smoothly fades out on
 * scene change or modal open.
 */
class FtMenuCreditView(context: Context) : View(context) {

    private val density = resources.displayMetrics.density
    private val vpRect = RectF()
    private var menuVisible = false
    private var safeTopPx = 0f
    private var safeRightPx = 0f

    private val textPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        typeface = Typeface.create(Typeface.SANS_SERIF, Typeface.BOLD)
        textAlign = Paint.Align.LEFT
    }

    private val versionLabel: String by lazy {
        val raw = runCatching {
            @Suppress("DEPRECATION")
            context.packageManager.getPackageInfo(context.packageName, 0).versionName
        }.getOrNull().orEmpty().trim()
        val v = raw.ifBlank { "1.0.0" }
        if (v.startsWith("v", ignoreCase = true)) v else "v$v"
    }

    init {
        isClickable = false
        isFocusable = false
        importantForAccessibility = IMPORTANT_FOR_ACCESSIBILITY_NO
        alpha = 0f
        visibility = GONE
    }

    fun setViewportRect(left: Int, top: Int, right: Int, bottom: Int) {
        val l = left.toFloat()
        val t = top.toFloat()
        val r = right.toFloat()
        val b = bottom.toFloat()
        if (vpRect.left != l || vpRect.top != t || vpRect.right != r || vpRect.bottom != b) {
            vpRect.set(l, t, r, b)
            invalidate()
        }
    }

    fun setMenuVisible(show: Boolean) {
        if (menuVisible == show) return
        menuVisible = show
        animate().cancel()
        if (show) {
            visibility = VISIBLE
            animate().alpha(1f).setDuration(180L).start()
        } else {
            animate()
                .alpha(0f)
                .setDuration(120L)
                .withEndAction {
                    if (!menuVisible) visibility = GONE
                }
                .start()
        }
    }

    override fun onApplyWindowInsets(insets: WindowInsets): WindowInsets {
        val cutout = insets.displayCutout
        safeTopPx = (cutout?.safeInsetTop ?: 0).toFloat()
        safeRightPx = (cutout?.safeInsetRight ?: 0).toFloat()
        invalidate()
        return insets
    }

    override fun onDraw(canvas: Canvas) {
        super.onDraw(canvas)
        val hasVp = vpRect.width() > 1f && vpRect.height() > 1f
        val rightEdge = if (hasVp) vpRect.right.coerceAtMost(width - safeRightPx) else (width - safeRightPx)
        val topEdge = if (hasVp) vpRect.top.coerceAtLeast(safeTopPx) else safeTopPx
        if (rightEdge <= 0f) return

        val verText = versionLabel
        val dotText = " · "
        val authorText = "xnote12"

        textPaint.textSize = dp(12f)
        textPaint.letterSpacing = 0.02f
        textPaint.fontFeatureSettings = "tnum"

        val verW = textPaint.measureText(verText)
        val dotW = textPaint.measureText(dotText)
        val authW = textPaint.measureText(authorText)
        val totalW = verW + dotW + authW

        val x0 = rightEdge - dp(12f) - totalW
        val baseline = topEdge + dp(10f) - textPaint.ascent()

        // Crisp 1.2dp drop shadow for clear legibility over the blue ocean backdrop
        val shDx = dp(1.2f)
        val shDy = dp(1.4f)
        textPaint.color = Color.argb(215, 0, 0, 0)
        canvas.drawText(verText + dotText + authorText, x0 + shDx, baseline + shDy, textPaint)

        var x = x0
        textPaint.color = Color.argb(242, 242, 248, 250) // Crisp off-white version
        canvas.drawText(verText, x, baseline, textPaint)
        x += verW

        textPaint.color = Color.argb(235, 56, 217, 192) // Reef aqua dot
        canvas.drawText(dotText, x, baseline, textPaint)
        x += dotW

        textPaint.color = Color.argb(245, 255, 200, 69) // Fish Tycoon warm gold author
        canvas.drawText(authorText, x, baseline, textPaint)
    }

    private fun dp(v: Float): Float = v * density
}
