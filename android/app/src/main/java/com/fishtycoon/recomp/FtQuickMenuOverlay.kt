package com.fishtycoon.recomp

import android.animation.ObjectAnimator
import android.content.Context
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.os.Handler
import android.os.Looper
import android.provider.Settings
import android.util.TypedValue
import android.view.Gravity
import android.view.HapticFeedbackConstants
import android.view.MotionEvent
import android.view.View
import android.view.ViewGroup
import android.view.WindowInsets
import android.view.animation.DecelerateInterpolator
import android.view.animation.PathInterpolator
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import kotlin.math.roundToInt

/**
 * Auto-fading right-edge Quick Menu for Fish Tycoon (modeled on WwpQuickMenuOverlay &
 * Diner Dash FloatingMenuOverlay) with a deep-reef teal & warm-gold palette.
 *
 * All cheat controls live inside [cheatsSection] and remain completely GONE unless the
 * master [Enable Cheats] toggle is switched ON.
 */
class FtQuickMenuOverlay(
    context: Context,
    private val callbacks: Callbacks
) : FrameLayout(context) {

    interface Callbacks {
        fun onToggleAspectFill(aspectFill: Boolean)
        fun onToggleMuted(muted: Boolean)
        fun onToggleHideCursor(hidden: Boolean)
        fun onToggleCheatsEnabled(enabled: Boolean)
        fun onToggleFreezeNeeds(enabled: Boolean)
        fun onToggleTurboSpeed(enabled: Boolean)
        fun onCheatAddCash()
        fun onCheatFeedHeal()
        fun onCheatGrowAdult()
        fun onCheatFinishResearch()
        fun onSaveNow()
        fun onSendEscape()
        fun onRequestExit()
        fun onMenuDismissed()
    }

    data class State(
        val aspectFill: Boolean = false,
        val muted: Boolean = false,
        val hideCursor: Boolean = true,
        val cheatsEnabled: Boolean = false,
        val freezeNeeds: Boolean = false,
        val turboSpeed: Boolean = false
    )

    private object Tokens {
        const val SURFACE_OVERLAY = 0xF20D1B24.toInt()
        const val SURFACE_ROW = 0xFF162A36.toInt()
        const val SURFACE_CHEAT_ROW = 0xFF1C2D2B.toInt()
        const val SURFACE_DANGER_ROW = 0xFF361C22.toInt()
        const val SURFACE_HANDLE = 0xE6122430.toInt()
        const val BORDER_SUBTLE = 0x2EFFFFFF
        const val BORDER_CHEAT = 0x4438D9C0
        const val BORDER_DANGER = 0x55E5484D
        const val TEXT_PRIMARY = 0xFFF2F8FA.toInt()
        const val TEXT_SECONDARY = 0xFF9EBAC6.toInt()
        const val TEXT_ON_ACCENT = 0xFF0A161D.toInt()
        const val TEXT_DANGER = 0xFFFFB4B4.toInt()
        const val ACCENT_GOLD = 0xFFFFC845.toInt()
        const val ACCENT_AQUA = 0xFF38D9C0.toInt()
        const val ACCENT_PILL_OFF = 0xFF28404F.toInt()
        const val SCRIM = 0x66000000
    }

    private val density = resources.displayMetrics.density
    private val uiHandler = Handler(Looper.getMainLooper())
    private val enterCurve = PathInterpolator(0.2f, 0f, 0f, 1f)
    private val exitCurve = DecelerateInterpolator()

    private var state = State()
    private var expanded = false
    private var rightInsetPx = 0
    private var topInsetPx = 0
    private var bottomInsetPx = 0

    private val scrimView: View
    private val handleTouchZone: FrameLayout
    private val handlePill: TextView
    private val drawerContainer: FrameLayout
    private val drawerWidthPx = dp(268)

    private val rowDisplayMode: ToggleRow
    private val rowMuteAudio: ToggleRow
    private val rowHideCursor: ToggleRow
    private val rowEnableCheats: ToggleRow
    private val cheatsSection: LinearLayout
    private val rowFreezeNeeds: ToggleRow
    private val rowTurboSpeed: ToggleRow

    private val idleFadeRunnable = Runnable {
        if (!expanded) {
            animateHandleAlpha(0.28f, 300L)
        }
    }

    val isExpanded: Boolean get() = expanded

    init {
        clipChildren = false
        clipToPadding = false

        scrimView = View(context).apply {
            setBackgroundColor(Tokens.SCRIM)
            visibility = View.GONE
            alpha = 0f
            contentDescription = "Close quick menu"
            setOnClickListener { close() }
        }
        addView(scrimView, LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT))

        handlePill = TextView(context).apply {
            text = "‹"
            setTextColor(Tokens.ACCENT_GOLD)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 18f)
            typeface = Typeface.DEFAULT_BOLD
            gravity = Gravity.CENTER
            background = GradientDrawable().apply {
                shape = GradientDrawable.RECTANGLE
                setColor(Tokens.SURFACE_HANDLE)
                setStroke(dp(1), Tokens.BORDER_SUBTLE)
                cornerRadii = floatArrayOf(
                    dp(12).toFloat(), dp(12).toFloat(),
                    0f, 0f,
                    0f, 0f,
                    dp(12).toFloat(), dp(12).toFloat()
                )
            }
        }
        handleTouchZone = FrameLayout(context).apply {
            contentDescription = "Open quick menu"
            addView(
                handlePill,
                LayoutParams(dp(22), dp(52), Gravity.END or Gravity.CENTER_VERTICAL)
            )
            setOnClickListener {
                performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
                open()
            }
        }
        addView(
            handleTouchZone,
            LayoutParams(dp(48), dp(64), Gravity.END or Gravity.CENTER_VERTICAL)
        )

        drawerContainer = FrameLayout(context).apply {
            visibility = View.GONE
            background = GradientDrawable().apply {
                shape = GradientDrawable.RECTANGLE
                setColor(Tokens.SURFACE_OVERLAY)
                setStroke(dp(1), Tokens.BORDER_SUBTLE)
                cornerRadius = dp(20).toFloat()
            }
            elevation = dp(12).toFloat()
            isClickable = true
        }

        val content = LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(12), dp(12), dp(12), dp(12))
        }

        // Header
        val header = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(dp(4), dp(2), dp(4), dp(10))
        }
        val title = TextView(context).apply {
            text = "FISH TYCOON"
            setTextColor(Tokens.ACCENT_GOLD)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 13f)
            typeface = Typeface.create(Typeface.SANS_SERIF, Typeface.BOLD)
            letterSpacing = 0.08f
        }
        val closeBtn = TextView(context).apply {
            text = "✕"
            setTextColor(Tokens.TEXT_SECONDARY)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 15f)
            gravity = Gravity.CENTER
            setPadding(dp(10), dp(4), dp(6), dp(4))
            setOnClickListener { close() }
        }
        header.addView(title, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        header.addView(closeBtn)
        content.addView(header)

        // Core Settings
        rowDisplayMode = ToggleRow("Display", "FILL", "FIT 4:3", Tokens.ACCENT_GOLD) {
            val next = !state.aspectFill
            updateState(state.copy(aspectFill = next))
            callbacks.onToggleAspectFill(next)
        }
        rowMuteAudio = ToggleRow("Audio", "MUTED", "ON", Tokens.ACCENT_GOLD) {
            val next = !state.muted
            updateState(state.copy(muted = next))
            callbacks.onToggleMuted(next)
        }
        rowHideCursor = ToggleRow("Idle Cursor", "HIDDEN", "SHOWN", Tokens.ACCENT_GOLD) {
            val next = !state.hideCursor
            updateState(state.copy(hideCursor = next))
            callbacks.onToggleHideCursor(next)
        }
        rowEnableCheats = ToggleRow("Cheats", "ON", "OFF", Tokens.ACCENT_AQUA) {
            val next = !state.cheatsEnabled
            val updated = if (next) {
                state.copy(cheatsEnabled = true)
            } else {
                state.copy(cheatsEnabled = false, freezeNeeds = false, turboSpeed = false)
            }
            updateState(updated)
            callbacks.onToggleCheatsEnabled(next)
        }

        content.addView(rowDisplayMode.view, rowLp())
        content.addView(rowMuteAudio.view, rowLp())
        content.addView(rowHideCursor.view, rowLp())
        content.addView(rowEnableCheats.view, rowLp())

        // Gated Cheats Section — completely hidden unless Enable Cheats is ON!
        cheatsSection = LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
            visibility = View.GONE
            setPadding(0, dp(6), 0, dp(4))
        }
        val cheatsHeader = TextView(context).apply {
            text = "CHEATS"
            setTextColor(Tokens.ACCENT_AQUA)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 11f)
            typeface = Typeface.create(Typeface.SANS_SERIF, Typeface.BOLD)
            letterSpacing = 0.1f
            setPadding(dp(4), dp(4), dp(4), dp(6))
        }
        cheatsSection.addView(cheatsHeader)

        rowFreezeNeeds = ToggleRow("Freeze Hunger & Sick", "ON", "OFF", Tokens.ACCENT_AQUA, cheatRow = true) {
            val next = !state.freezeNeeds
            updateState(state.copy(freezeNeeds = next))
            callbacks.onToggleFreezeNeeds(next)
        }
        rowTurboSpeed = ToggleRow("Turbo Time (5x)", "ON", "OFF", Tokens.ACCENT_AQUA, cheatRow = true) {
            val next = !state.turboSpeed
            updateState(state.copy(turboSpeed = next))
            callbacks.onToggleTurboSpeed(next)
        }
        cheatsSection.addView(rowFreezeNeeds.view, rowLp())
        cheatsSection.addView(rowTurboSpeed.view, rowLp())
        cheatsSection.addView(createActionRow("Add +$10,000 Cash", "+$10K", cheat = true) {
            callbacks.onCheatAddCash()
        }, rowLp())
        cheatsSection.addView(createActionRow("Feed & Heal All Fish", "HEAL", cheat = true) {
            callbacks.onCheatFeedHeal()
        }, rowLp())
        cheatsSection.addView(createActionRow("Grow All Fish to Adult", "ADULT", cheat = true) {
            callbacks.onCheatGrowAdult()
        }, rowLp())
        cheatsSection.addView(createActionRow("Finish Active Research", "DONE", cheat = true) {
            callbacks.onCheatFinishResearch()
        }, rowLp())

        content.addView(cheatsSection)

        // Quick Actions
        val actionsHeader = TextView(context).apply {
            text = "ACTIONS"
            setTextColor(Tokens.TEXT_SECONDARY)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 11f)
            typeface = Typeface.create(Typeface.SANS_SERIF, Typeface.BOLD)
            letterSpacing = 0.1f
            setPadding(dp(4), dp(8), dp(4), dp(6))
        }
        content.addView(actionsHeader)
        content.addView(createActionRow("Save Now", "SAVE") {
            callbacks.onSaveNow()
            close()
        }, rowLp())
        content.addView(createActionRow("Back / Menu", "ESC") {
            callbacks.onSendEscape()
            close()
        }, rowLp())
        content.addView(createActionRow("Exit Game", "QUIT", danger = true) {
            close()
            callbacks.onRequestExit()
        }, rowLp())

        val scroll = ScrollView(context).apply {
            isVerticalScrollBarEnabled = false
            overScrollMode = View.OVER_SCROLL_NEVER
            addView(content, ViewGroup.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT))
        }
        drawerContainer.addView(scroll, LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT))

        addView(
            drawerContainer,
            LayoutParams(drawerWidthPx, ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.END or Gravity.CENTER_VERTICAL).apply {
                marginEnd = dp(10)
            }
        )

        updateState(state)
        scheduleIdleFade()
    }

    override fun onApplyWindowInsets(insets: WindowInsets): WindowInsets {
        val cutout = insets.displayCutout
        rightInsetPx = cutout?.safeInsetRight ?: 0
        topInsetPx = cutout?.safeInsetTop ?: 0
        bottomInsetPx = cutout?.safeInsetBottom ?: 0
        (handleTouchZone.layoutParams as LayoutParams).marginEnd = rightInsetPx
        (drawerContainer.layoutParams as LayoutParams).apply {
            marginEnd = rightInsetPx + dp(10)
            topMargin = topInsetPx + dp(10)
            bottomMargin = bottomInsetPx + dp(10)
        }
        requestLayout()
        return insets
    }

    fun updateState(newState: State) {
        state = newState
        rowDisplayMode.setChecked(state.aspectFill)
        rowMuteAudio.setChecked(state.muted)
        rowHideCursor.setChecked(state.hideCursor)
        rowEnableCheats.setChecked(state.cheatsEnabled)
        cheatsSection.visibility = if (state.cheatsEnabled) View.VISIBLE else View.GONE
        rowFreezeNeeds.setChecked(state.freezeNeeds)
        rowTurboSpeed.setChecked(state.turboSpeed)
    }

    fun open() {
        if (expanded) return
        expanded = true
        uiHandler.removeCallbacks(idleFadeRunnable)
        handleTouchZone.visibility = View.GONE
        scrimView.visibility = View.VISIBLE
        drawerContainer.visibility = View.VISIBLE

        if (isReducedMotion()) {
            scrimView.alpha = 1f
            drawerContainer.alpha = 1f
            drawerContainer.translationX = 0f
        } else {
            scrimView.alpha = 0f
            scrimView.animate().alpha(1f).setDuration(220L).start()
            drawerContainer.alpha = 0f
            drawerContainer.translationX = dp(36).toFloat()
            drawerContainer.animate()
                .alpha(1f)
                .translationX(0f)
                .setDuration(260L)
                .setInterpolator(enterCurve)
                .start()
        }
    }

    fun close() {
        if (!expanded) return
        expanded = false
        if (isReducedMotion()) {
            scrimView.visibility = View.GONE
            drawerContainer.visibility = View.GONE
            handleTouchZone.visibility = View.VISIBLE
            handleTouchZone.alpha = 1f
            scheduleIdleFade()
            callbacks.onMenuDismissed()
        } else {
            scrimView.animate().alpha(0f).setDuration(150L).withEndAction {
                scrimView.visibility = View.GONE
            }.start()
            drawerContainer.animate()
                .alpha(0f)
                .translationX(dp(28).toFloat())
                .setDuration(150L)
                .setInterpolator(exitCurve)
                .withEndAction {
                    drawerContainer.visibility = View.GONE
                    handleTouchZone.visibility = View.VISIBLE
                    handleTouchZone.alpha = 1f
                    scheduleIdleFade()
                    callbacks.onMenuDismissed()
                }
                .start()
        }
    }

    private fun scheduleIdleFade() {
        uiHandler.removeCallbacks(idleFadeRunnable)
        uiHandler.postDelayed(idleFadeRunnable, 3000L)
    }

    private fun animateHandleAlpha(target: Float, durMs: Long) {
        ObjectAnimator.ofFloat(handleTouchZone, View.ALPHA, target).setDuration(durMs).start()
    }

    private fun isReducedMotion(): Boolean {
        val scale = runCatching {
            Settings.Global.getFloat(context.contentResolver, Settings.Global.ANIMATOR_DURATION_SCALE, 1f)
        }.getOrDefault(1f)
        return scale == 0f
    }

    private fun dp(v: Int): Int = (v * density).roundToInt()

    private fun rowLp(): LinearLayout.LayoutParams =
        LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
            bottomMargin = dp(6)
        }

    private fun applyPressScale(v: View) {
        v.setOnTouchListener { view, ev ->
            when (ev.actionMasked) {
                MotionEvent.ACTION_DOWN -> view.animate().scaleX(0.96f).scaleY(0.96f).setDuration(120L).start()
                MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL ->
                    view.animate().scaleX(1f).scaleY(1f).setDuration(150L).start()
            }
            false
        }
    }

    private fun createActionRow(
        label: String,
        badge: String,
        cheat: Boolean = false,
        danger: Boolean = false,
        onClick: () -> Unit
    ): LinearLayout {
        val bgColor = when {
            danger -> Tokens.SURFACE_DANGER_ROW
            cheat -> Tokens.SURFACE_CHEAT_ROW
            else -> Tokens.SURFACE_ROW
        }
        val strokeColor = when {
            danger -> Tokens.BORDER_DANGER
            cheat -> Tokens.BORDER_CHEAT
            else -> Tokens.BORDER_SUBTLE
        }
        val row = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(dp(12), dp(9), dp(10), dp(9))
            background = GradientDrawable().apply {
                shape = GradientDrawable.RECTANGLE
                setColor(bgColor)
                setStroke(dp(1), strokeColor)
                cornerRadius = dp(10).toFloat()
            }
            setOnClickListener {
                performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
                onClick()
            }
        }
        applyPressScale(row)

        val lbl = TextView(context).apply {
            text = label
            setTextColor(if (danger) Tokens.TEXT_DANGER else Tokens.TEXT_PRIMARY)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 13f)
            typeface = Typeface.create(Typeface.SANS_SERIF, Typeface.NORMAL)
        }
        val pill = TextView(context).apply {
            text = badge
            setTextColor(
                when {
                    danger -> Tokens.TEXT_DANGER
                    cheat -> Tokens.TEXT_ON_ACCENT
                    else -> Tokens.ACCENT_GOLD
                }
            )
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 11f)
            typeface = Typeface.create(Typeface.SANS_SERIF, Typeface.BOLD)
            setPadding(dp(8), dp(3), dp(8), dp(3))
            background = GradientDrawable().apply {
                shape = GradientDrawable.RECTANGLE
                setColor(if (cheat) Tokens.ACCENT_AQUA else Tokens.ACCENT_PILL_OFF)
                cornerRadius = dp(8).toFloat()
            }
        }
        row.addView(lbl, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        row.addView(pill)
        return row
    }

    private inner class ToggleRow(
        label: String,
        private val onLabel: String,
        private val offLabel: String,
        private val accentColor: Int,
        cheatRow: Boolean = false,
        onToggle: () -> Unit
    ) {
        private val pillBg = GradientDrawable().apply {
            shape = GradientDrawable.RECTANGLE
            cornerRadius = dp(8).toFloat()
        }
        private val pill: TextView = TextView(context).apply {
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 11f)
            typeface = Typeface.create(Typeface.SANS_SERIF, Typeface.BOLD)
            setPadding(dp(9), dp(3), dp(9), dp(3))
            background = pillBg
        }
        val view: LinearLayout = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(dp(12), dp(9), dp(10), dp(9))
            background = GradientDrawable().apply {
                shape = GradientDrawable.RECTANGLE
                setColor(if (cheatRow) Tokens.SURFACE_CHEAT_ROW else Tokens.SURFACE_ROW)
                setStroke(dp(1), if (cheatRow) Tokens.BORDER_CHEAT else Tokens.BORDER_SUBTLE)
                cornerRadius = dp(10).toFloat()
            }
            setOnClickListener {
                performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
                onToggle()
            }
        }

        init {
            applyPressScale(view)
            val lbl = TextView(context).apply {
                text = label
                setTextColor(Tokens.TEXT_PRIMARY)
                setTextSize(TypedValue.COMPLEX_UNIT_SP, 13f)
            }
            view.addView(lbl, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
            view.addView(pill)
            setChecked(false)
        }

        fun setChecked(checked: Boolean) {
            pill.text = if (checked) onLabel else offLabel
            pill.setTextColor(if (checked) Tokens.TEXT_ON_ACCENT else Tokens.TEXT_SECONDARY)
            pillBg.setColor(if (checked) accentColor else Tokens.ACCENT_PILL_OFF)
        }
    }
}
