package com.fishtycoon.recomp

import android.app.Activity
import android.app.AlertDialog
import android.content.Context
import android.content.res.AssetManager
import android.graphics.Color
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.Surface
import android.view.SurfaceHolder
import android.view.View
import android.view.ViewGroup
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.view.WindowManager
import android.view.inputmethod.InputMethodManager
import android.widget.FrameLayout
import android.widget.Toast
import android.window.OnBackInvokedCallback
import android.window.OnBackInvokedDispatcher
import java.io.File

class MainActivity : Activity(), SurfaceHolder.Callback {

    companion object {
        private var nativeLoaded = false
        private var nativeLoadError: String? = null

        init {
            try {
                System.loadLibrary("fishtycoon")
                nativeLoaded = true
            } catch (t: Throwable) {
                nativeLoadError = t.toString()
            }
        }

        private const val PREFS = "ft_recomp_prefs"
        private const val KEY_ASPECT_FILL = "aspect_fill"
        private const val KEY_MUTED = "muted"
        private const val KEY_HIDE_CURSOR = "hide_cursor"
        private const val KEY_CHEATS_ENABLED = "cheats_enabled"

        private const val BTN_LEFT = 1

        // Matches runtime/ft_runtime.h FT_STATE_*
        private const val STATE_IME_VISIBLE = 1 shl 0
        private const val STATE_IME_NUMERIC = 1 shl 1
        private const val STATE_ON_MAIN_MENU = 1 shl 2
        private const val STATE_IN_TANK = 1 shl 3
        private const val STATE_SCREENSAVER = 1 shl 4
        private const val STATE_MODAL_OPEN = 1 shl 5
        private const val STATE_QUIT = 1 shl 6

        // Matches runtime/ft_runtime.h FT_CHEAT_*
        private const val CHEAT_FREEZE_NEEDS = 1 shl 0
        private const val CHEAT_TURBO_SPEED = 1 shl 1

        private const val CHEAT_ACT_ADD_CASH = 1 shl 0
        private const val CHEAT_ACT_FEED_HEAL = 1 shl 1
        private const val CHEAT_ACT_GROW_ADULT = 1 shl 2
        private const val CHEAT_ACT_FINISH_RES = 1 shl 3

        private const val SDLK_BACKSPACE = 8
        private const val SDLK_RETURN = 13
        private const val SDLK_ESCAPE = 27
    }

    private external fun nativeStartGame(
        assetManager: AssetManager,
        saveDir: String,
        surface: Surface,
        surfW: Int,
        surfH: Int,
        aspectFill: Boolean,
        muted: Boolean,
        hideCursor: Boolean
    ): Long
    private external fun nativeSurfaceCreated(sid: Long, surface: Surface, w: Int, h: Int)
    private external fun nativeSurfaceChanged(sid: Long, w: Int, h: Int)
    private external fun nativeSurfaceDestroyed(sid: Long)
    private external fun nativeSetPaused(sid: Long, paused: Boolean)
    private external fun nativeSetDisplayOptions(
        sid: Long,
        aspectFill: Boolean,
        muted: Boolean,
        hideCursor: Boolean
    )
    private external fun nativeSetImeInset(sid: Long, imePx: Int)
    private external fun nativeMapTouch(sid: Long, sx: Float, sy: Float): Int
    private external fun nativeSendMouseMove(sid: Long, gx: Int, gy: Int)
    private external fun nativeSendMouseButton(sid: Long, btn: Int, down: Boolean, gx: Int, gy: Int)
    private external fun nativeSendKey(sid: Long, sdlSym: Int, down: Boolean, unicode: Int)
    private external fun nativeSendChar(sid: Long, ch: Int)
    private external fun nativeGetUiState(sid: Long): Int
    private external fun nativeGetLastError(sid: Long): String?
    private external fun nativeSetCheatsEnabled(sid: Long, enabled: Boolean)
    private external fun nativeSetCheatFlag(sid: Long, flag: Int, on: Boolean)
    private external fun nativeTriggerCheatAction(sid: Long, actionBit: Int)
    private external fun nativeTriggerSave(sid: Long)
    private external fun nativeRequestQuit(sid: Long)
    private external fun nativeShutdown()

    private lateinit var rootFrame: FrameLayout
    private lateinit var surfaceView: GameSurfaceView
    private lateinit var quickMenu: FtQuickMenuOverlay
    private lateinit var saveDir: File

    private val uiHandler = Handler(Looper.getMainLooper())
    private var sessionId = 0L
    private var gameStarted = false
    private var pollingActive = false
    private var imeActive = false
    private var imeNumeric = false
    private var onMainMenu = false
    private var activePointerId = MotionEvent.INVALID_POINTER_ID
    private var backCallback: OnBackInvokedCallback? = null
    private var exitDialog: AlertDialog? = null

    private var aspectFill = false
    private var muted = false
    private var hideCursor = true
    private var cheatsEnabled = false
    private var freezeNeeds = false
    private var turboSpeed = false

    private val pollRunnable = object : Runnable {
        override fun run() {
            if (!pollingActive) return
            if (nativeLoaded && gameStarted && sessionId != 0L) {
                val mask = nativeGetUiState(sessionId)
                if ((mask and STATE_QUIT) != 0) {
                    val err = nativeGetLastError(sessionId)
                    gameStarted = false
                    pollingActive = false
                    if (!err.isNullOrBlank()) {
                        AlertDialog.Builder(this@MainActivity)
                            .setTitle("Fish Tycoon Error")
                            .setMessage(err)
                            .setPositiveButton("Close") { _, _ -> finish() }
                            .setCancelable(false)
                            .show()
                    } else {
                        finish()
                    }
                    return
                }
                onMainMenu = (mask and STATE_ON_MAIN_MENU) != 0
                val wantIme = (mask and STATE_IME_VISIBLE) != 0
                val wantNumeric = (mask and STATE_IME_NUMERIC) != 0
                if (wantIme != imeActive || (wantIme && wantNumeric != imeNumeric)) {
                    imeActive = wantIme
                    imeNumeric = wantNumeric
                    surfaceView.numericMode = wantNumeric
                    if (wantIme) {
                        showSoftKeyboard()
                    } else {
                        hideSoftKeyboard()
                        applyImmersiveMode()
                    }
                }
            }
            uiHandler.postDelayed(this, 100L)
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        saveDir = File(filesDir, "saves").apply { mkdirs() }

        val prefs = getSharedPreferences(PREFS, Context.MODE_PRIVATE)
        aspectFill = prefs.getBoolean(KEY_ASPECT_FILL, false)
        muted = prefs.getBoolean(KEY_MUTED, false)
        hideCursor = prefs.getBoolean(KEY_HIDE_CURSOR, true)
        cheatsEnabled = prefs.getBoolean(KEY_CHEATS_ENABLED, false)

        if (!nativeLoaded) {
            AlertDialog.Builder(this)
                .setTitle("Fish Tycoon Native Library Error")
                .setMessage("Failed to load libfishtycoon.so:\n${nativeLoadError ?: "unknown error"}")
                .setCancelable(false)
                .setPositiveButton("Close") { _, _ -> finish() }
                .show()
            return
        }

        rootFrame = FrameLayout(this).apply {
            setBackgroundColor(Color.BLACK)
        }

        surfaceView = GameSurfaceView(
            context = this,
            onCommitText = { txt ->
                if (sessionId != 0L) {
                    for (ch in txt) {
                        val code = ch.code
                        if (code == '\n'.code) {
                            pulseKey(SDLK_RETURN, 13)
                            hideSoftKeyboard()
                        } else if (code in 32..126) {
                            nativeSendChar(sessionId, code)
                        }
                    }
                }
            },
            onBackspace = {
                if (sessionId != 0L) pulseKey(SDLK_BACKSPACE, 8)
            },
            onEnter = {
                if (sessionId != 0L) pulseKey(SDLK_RETURN, 13)
                hideSoftKeyboard()
                applyImmersiveMode()
            }
        ).apply {
            holder.addCallback(this@MainActivity)
            setOnTouchListener { _, ev -> handleTouch(ev) }
        }

        quickMenu = FtQuickMenuOverlay(this, object : FtQuickMenuOverlay.Callbacks {
            override fun onToggleAspectFill(aspectFill: Boolean) {
                this@MainActivity.aspectFill = aspectFill
                savePrefs()
                pushDisplayOptions()
            }

            override fun onToggleMuted(muted: Boolean) {
                this@MainActivity.muted = muted
                savePrefs()
                pushDisplayOptions()
            }

            override fun onToggleHideCursor(hidden: Boolean) {
                this@MainActivity.hideCursor = hidden
                savePrefs()
                pushDisplayOptions()
            }

            override fun onToggleCheatsEnabled(enabled: Boolean) {
                cheatsEnabled = enabled
                if (!enabled) {
                    freezeNeeds = false
                    turboSpeed = false
                }
                savePrefs()
                if (sessionId != 0L) nativeSetCheatsEnabled(sessionId, enabled)
            }

            override fun onToggleFreezeNeeds(enabled: Boolean) {
                freezeNeeds = enabled
                if (sessionId != 0L) nativeSetCheatFlag(sessionId, CHEAT_FREEZE_NEEDS, enabled)
            }

            override fun onToggleTurboSpeed(enabled: Boolean) {
                turboSpeed = enabled
                if (sessionId != 0L) nativeSetCheatFlag(sessionId, CHEAT_TURBO_SPEED, enabled)
            }

            override fun onCheatAddCash() {
                if (sessionId != 0L) {
                    nativeTriggerCheatAction(sessionId, CHEAT_ACT_ADD_CASH)
                    showToast("Added +$10,000 Isola-bucks")
                }
            }

            override fun onCheatFeedHeal() {
                if (sessionId != 0L) {
                    nativeTriggerCheatAction(sessionId, CHEAT_ACT_FEED_HEAL)
                    showToast("All fish fed & healed")
                }
            }

            override fun onCheatGrowAdult() {
                if (sessionId != 0L) {
                    nativeTriggerCheatAction(sessionId, CHEAT_ACT_GROW_ADULT)
                    showToast("All fish grown to adult")
                }
            }

            override fun onCheatFinishResearch() {
                if (sessionId != 0L) {
                    nativeTriggerCheatAction(sessionId, CHEAT_ACT_FINISH_RES)
                    showToast("Active research completed")
                }
            }

            override fun onSaveNow() {
                if (sessionId != 0L) {
                    nativeTriggerSave(sessionId)
                    showToast("Aquarium saved")
                }
            }

            override fun onSendEscape() {
                if (sessionId != 0L) pulseKey(SDLK_ESCAPE, 27)
            }

            override fun onRequestExit() {
                showExitPrompt()
            }

            override fun onMenuDismissed() {
                applyImmersiveMode()
            }
        }).apply {
            updateState(
                FtQuickMenuOverlay.State(
                    aspectFill = aspectFill,
                    muted = muted,
                    hideCursor = hideCursor,
                    cheatsEnabled = cheatsEnabled,
                    freezeNeeds = freezeNeeds,
                    turboSpeed = turboSpeed
                )
            )
        }

        val match = FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT,
            ViewGroup.LayoutParams.MATCH_PARENT
        )
        rootFrame.addView(surfaceView, match)
        rootFrame.addView(quickMenu, match)

        // Feed live soft-keyboard height into GLES2 renderer so text fields pan cleanly above IME
        rootFrame.setOnApplyWindowInsetsListener { v, insets ->
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                val imeBottom = insets.getInsets(WindowInsets.Type.ime()).bottom
                if (sessionId != 0L) nativeSetImeInset(sessionId, imeBottom)
            }
            v.onApplyWindowInsets(insets)
        }

        setContentView(rootFrame)
        applyImmersiveMode()

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            backCallback = OnBackInvokedCallback { handleBackNavigation() }
            onBackInvokedDispatcher.registerOnBackInvokedCallback(
                OnBackInvokedDispatcher.PRIORITY_DEFAULT,
                backCallback!!
            )
        }
    }

    private fun handleTouch(ev: MotionEvent): Boolean {
        if (sessionId == 0L || quickMenu.isExpanded) return false
        when (ev.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                activePointerId = ev.getPointerId(0)
                val packed = nativeMapTouch(sessionId, ev.x, ev.y)
                val gx = (packed ushr 16) and 0xFFFF
                val gy = packed and 0xFFFF
                // Move before press so fish-grabbing, buttons, and supplies hit-test on frame 1
                nativeSendMouseMove(sessionId, gx, gy)
                nativeSendMouseButton(sessionId, BTN_LEFT, true, gx, gy)
                return true
            }
            MotionEvent.ACTION_MOVE -> {
                val idx = ev.findPointerIndex(activePointerId)
                if (idx >= 0) {
                    val packed = nativeMapTouch(sessionId, ev.getX(idx), ev.getY(idx))
                    val gx = (packed ushr 16) and 0xFFFF
                    val gy = packed and 0xFFFF
                    nativeSendMouseMove(sessionId, gx, gy)
                }
                return true
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                val idx = ev.findPointerIndex(activePointerId)
                val sx = if (idx >= 0) ev.getX(idx) else ev.x
                val sy = if (idx >= 0) ev.getY(idx) else ev.y
                val packed = nativeMapTouch(sessionId, sx, sy)
                val gx = (packed ushr 16) and 0xFFFF
                val gy = packed and 0xFFFF
                nativeSendMouseMove(sessionId, gx, gy)
                nativeSendMouseButton(sessionId, BTN_LEFT, false, gx, gy)
                activePointerId = MotionEvent.INVALID_POINTER_ID
                return true
            }
            MotionEvent.ACTION_POINTER_UP -> {
                val upIdx = ev.actionIndex
                if (ev.getPointerId(upIdx) == activePointerId) {
                    val packed = nativeMapTouch(sessionId, ev.getX(upIdx), ev.getY(upIdx))
                    val gx = (packed ushr 16) and 0xFFFF
                    val gy = packed and 0xFFFF
                    nativeSendMouseMove(sessionId, gx, gy)
                    nativeSendMouseButton(sessionId, BTN_LEFT, false, gx, gy)
                    activePointerId = MotionEvent.INVALID_POINTER_ID
                }
                return true
            }
        }
        return false
    }

    private fun handleBackNavigation() {
        if (quickMenu.isExpanded) {
            quickMenu.close()
            return
        }
        if (imeActive) {
            if (sessionId != 0L) pulseKey(SDLK_RETURN, 13)
            hideSoftKeyboard()
            applyImmersiveMode()
            return
        }
        if (onMainMenu) {
            showExitPrompt()
        } else if (sessionId != 0L) {
            pulseKey(SDLK_ESCAPE, 27)
        }
    }

    @Deprecated("Deprecated in Java")
    override fun onBackPressed() {
        handleBackNavigation()
    }

    override fun onKeyDown(keyCode: Int, event: KeyEvent?): Boolean {
        if (sessionId != 0L && event != null) {
            when (keyCode) {
                KeyEvent.KEYCODE_BACK -> {
                    handleBackNavigation()
                    return true
                }
                KeyEvent.KEYCODE_DEL -> {
                    pulseKey(SDLK_BACKSPACE, 8)
                    return true
                }
                KeyEvent.KEYCODE_ENTER, KeyEvent.KEYCODE_NUMPAD_ENTER -> {
                    pulseKey(SDLK_RETURN, 13)
                    return true
                }
                KeyEvent.KEYCODE_ESCAPE -> {
                    pulseKey(SDLK_ESCAPE, 27)
                    return true
                }
                else -> {
                    val ch = event.unicodeChar
                    if (ch in 32..126) {
                        nativeSendChar(sessionId, ch)
                        return true
                    }
                }
            }
        }
        return super.onKeyDown(keyCode, event)
    }

    private fun pulseKey(sdlSym: Int, unicode: Int) {
        if (sessionId == 0L) return
        nativeSendKey(sessionId, sdlSym, true, unicode)
        nativeSendKey(sessionId, sdlSym, false, 0)
    }

    private fun showSoftKeyboard() {
        surfaceView.requestFocus()
        val imm = getSystemService(Context.INPUT_METHOD_SERVICE) as? InputMethodManager ?: return
        imm.restartInput(surfaceView)
        imm.showSoftInput(surfaceView, InputMethodManager.SHOW_IMPLICIT)
    }

    private fun hideSoftKeyboard() {
        val imm = getSystemService(Context.INPUT_METHOD_SERVICE) as? InputMethodManager ?: return
        imm.hideSoftInputFromWindow(surfaceView.windowToken, 0)
        if (sessionId != 0L) nativeSetImeInset(sessionId, 0)
    }

    private fun showExitPrompt() {
        if (exitDialog?.isShowing == true) return
        exitDialog = AlertDialog.Builder(this)
            .setTitle("Exit Fish Tycoon?")
            .setMessage("Your tanks and fish will be saved automatically.")
            .setPositiveButton("Exit") { _, _ ->
                if (sessionId != 0L) nativeRequestQuit(sessionId)
                finish()
            }
            .setNegativeButton("Stay") { _, _ -> applyImmersiveMode() }
            .setOnCancelListener { applyImmersiveMode() }
            .show()
    }

    private fun showToast(msg: String) {
        Toast.makeText(this, msg, Toast.LENGTH_SHORT).show()
    }

    private fun savePrefs() {
        getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit()
            .putBoolean(KEY_ASPECT_FILL, aspectFill)
            .putBoolean(KEY_MUTED, muted)
            .putBoolean(KEY_HIDE_CURSOR, hideCursor)
            .putBoolean(KEY_CHEATS_ENABLED, cheatsEnabled)
            .apply()
    }

    private fun pushDisplayOptions() {
        if (sessionId != 0L) {
            nativeSetDisplayOptions(sessionId, aspectFill, muted, hideCursor)
        }
    }

    private fun applyImmersiveMode() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            window.setDecorFitsSystemWindows(false)
            window.insetsController?.let { ctrl ->
                ctrl.hide(WindowInsets.Type.statusBars() or WindowInsets.Type.navigationBars())
                ctrl.systemBarsBehavior = WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
            }
        } else {
            @Suppress("DEPRECATION")
            window.decorView.systemUiVisibility = (
                View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY or
                    View.SYSTEM_UI_FLAG_FULLSCREEN or
                    View.SYSTEM_UI_FLAG_HIDE_NAVIGATION or
                    View.SYSTEM_UI_FLAG_LAYOUT_STABLE or
                    View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN or
                    View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                )
        }
    }

    override fun surfaceCreated(holder: SurfaceHolder) {
        val frame = holder.surfaceFrame
        val w = frame.width().coerceAtLeast(1)
        val h = frame.height().coerceAtLeast(1)
        if (!gameStarted && nativeLoaded) {
            sessionId = nativeStartGame(
                assets,
                saveDir.absolutePath,
                holder.surface,
                w,
                h,
                aspectFill,
                muted,
                hideCursor
            )
            if (sessionId != 0L) {
                gameStarted = true
                nativeSetCheatsEnabled(sessionId, cheatsEnabled)
                pollingActive = true
                uiHandler.postDelayed(pollRunnable, 120L)
            }
        } else if (sessionId != 0L) {
            nativeSurfaceCreated(sessionId, holder.surface, w, h)
        }
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        if (sessionId != 0L) {
            nativeSurfaceChanged(sessionId, width.coerceAtLeast(1), height.coerceAtLeast(1))
        }
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        if (sessionId != 0L) {
            nativeSurfaceDestroyed(sessionId)
        }
    }

    override fun onResume() {
        super.onResume()
        applyImmersiveMode()
        if (sessionId != 0L) {
            nativeSetPaused(sessionId, false)
            if (!pollingActive && gameStarted) {
                pollingActive = true
                uiHandler.postDelayed(pollRunnable, 120L)
            }
        }
    }

    override fun onPause() {
        super.onPause()
        pollingActive = false
        uiHandler.removeCallbacks(pollRunnable)
        if (sessionId != 0L) {
            nativeSetPaused(sessionId, true)
        }
    }

    override fun onDestroy() {
        pollingActive = false
        uiHandler.removeCallbacks(pollRunnable)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            backCallback?.let { onBackInvokedDispatcher.unregisterOnBackInvokedCallback(it) }
        }
        if (isFinishing && nativeLoaded) {
            nativeShutdown()
            sessionId = 0L
            gameStarted = false
        }
        super.onDestroy()
    }
}
