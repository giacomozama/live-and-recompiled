package io.github.giacomozama.liveandrecompiled

import android.Manifest
import android.content.ContentValues
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.pm.ActivityInfo
import android.content.pm.PackageManager
import android.media.MediaScannerConnection
import android.os.BatteryManager
import android.os.Build
import android.os.Bundle
import android.os.Environment
import android.os.PowerManager
import android.os.SystemClock
import android.provider.MediaStore
import android.system.Os
import android.util.Log
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.view.WindowManager
import org.libsdl.app.SDLActivity
import java.io.File

// SDL's activity, running the game in libmain.so (SDL_main, src/runtime/app/main_sdl.cpp), over the whole screen.
//
// Two switches, files in the app's external files folder (/sdcard/Android/data/<package>/files), made with adb:
//   bench  the game logs its frame and GPU times once a second (XBE_BENCH), and this activity the battery's draw,
//          temperature and the device's thermal state (tag LRBench), for adb logcat
//   eco    Android's performance hints and sleeping pacing (XBE_ECO, app::Pace)
//   env    lines NAME=VALUE setting the game's XBE_ switches (below)
class GameActivity : SDLActivity() {
    private var sampler: Thread? = null

    // SDL is linked into libmain.so, there is no libSDL3.so
    override fun getLibraries(): Array<String> = arrayOf("main")

    override fun finish() {
        Log.i(TAG, "finish", Throwable())
        super.finish()
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        // before SDL's onCreate loads libmain.so and starts the game, which reads them once
        val dir = getExternalFilesDir(null)
        // the headset's app opens on this activity (an immersive app is one activity: a hop through another one made the
        // system close it); with no files to play it shows where to send them instead
        if (resources.getBoolean(R.bool.vr) && !File(filesDir, "assets/" + SetupActivity.READY).exists() && !headsetFilesSent(this)) {
            super.onCreate(savedInstanceState)
            startActivity(Intent(this, SetupActivity::class.java))
            finish()
            return
        }
        val bench = dir != null && File(dir, "bench").exists()
        val eco = dir != null && File(dir, "eco").exists()
        // the headset's app (the quest flavor): VR theater mode through OpenXR, the game on a virtual screen. The env file
        // below may set XBE_VR=0 (or =1 in the phone's, to try it)
        if (resources.getBoolean(R.bool.vr)) Os.setenv("XBE_VR", "1", true)
        if (bench) Os.setenv("XBE_BENCH", "1", true)
        if (eco) Os.setenv("XBE_ECO", "1", true)
        // env: lines NAME=VALUE, the game's XBE_ switches (XBE_MOTION=0, XBE_HUD_SPLIT=0, XBE_LOD_BIAS=0...), for trying
        // what a feature costs without a build
        val env = if (dir != null) File(dir, "env") else null
        if (env != null && env.exists()) {
            for (line in env.readLines()) {
                val at = line.indexOf('=')
                val name = if (at > 0) line.substring(0, at).trim() else ""
                if (name.startsWith("XBE_")) {
                    Os.setenv(name, line.substring(at + 1).trim(), true)
                    Log.i(TAG, "env $name=${line.substring(at + 1).trim()}")
                }
            }
        }
        Log.i(TAG, "bench ${if (bench) "on" else "off"}, eco ${if (eco) "on" else "off"}")
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
            window.attributes.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES
        }
        hideBars()
        enableHdr()
        if (bench) startSampler()
    }

    // an HDR10 swap chain (PQ, Rec.2020) is shown as HDR only in a window in the HDR colour mode: in the default one the
    // system maps it into the SDR range, which flattens and clips its highlights. The panel's own peak is the game's
    // HDR peak setting's default (the display has no other way to be asked for it)
    @Suppress("DEPRECATION")
    private fun enableHdr() {
        val display = (if (Build.VERSION.SDK_INT >= 30) display else windowManager.defaultDisplay) ?: return
        if (!display.isHdr) return
        window.colorMode = ActivityInfo.COLOR_MODE_HDR
        val caps = display.hdrCapabilities
        val peak = caps?.desiredMaxLuminance ?: 0f
        Log.i(TAG, "HDR display, peak $peak nits (average ${caps?.desiredMaxAverageLuminance})")
        if (peak > 0) Native.setDisplayHdr(peak.toInt())
    }

    // the game is held while the activity is paused or its window lacks the focus: the notification shade and, at
    // first, the overview take the focus alone. Not at the start: Google Play Games' overlay, which the system makes for
    // a game, takes the focus at a tap while it is being set up and keeps it until another tap, the game still in view
    private val createdAt = SystemClock.uptimeMillis()
    private var resumed = false
    private var focused = true

    private fun holdGame() = Native.setPaused(!resumed || !focused)

    override fun onPause() {
        resumed = false
        holdGame()
        super.onPause()
    }

    override fun onResume() {
        super.onResume()
        resumed = true
        holdGame()
    }

    override fun onDestroy() {
        sampler?.interrupt()
        sampler = null
        super.onDestroy()
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        focused = hasFocus || SystemClock.uptimeMillis() - createdAt < START_FOCUS_MS
        holdGame()
        if (hasFocus) hideBars()
    }

    // a screenshot's PNG into the gallery's Pictures; called by native code (screenshot.cpp). Android 9 has to be given
    // the storage permission first: asked at the first screenshot, which is not saved
    @Suppress("DEPRECATION")
    fun saveScreenshot(name: String, png: ByteArray): Boolean = try {
        if (Build.VERSION.SDK_INT >= 29) {
            val values = ContentValues().apply {
                put(MediaStore.Images.Media.DISPLAY_NAME, name)
                put(MediaStore.Images.Media.MIME_TYPE, "image/png")
                put(MediaStore.Images.Media.RELATIVE_PATH, Environment.DIRECTORY_PICTURES)
                put(MediaStore.Images.Media.IS_PENDING, 1)
            }
            val uri = contentResolver.insert(MediaStore.Images.Media.EXTERNAL_CONTENT_URI, values)!!
            try {
                contentResolver.openOutputStream(uri)!!.use { it.write(png) }
            } catch (e: Exception) {
                contentResolver.delete(uri, null, null)
                throw e
            }
            values.clear()
            values.put(MediaStore.Images.Media.IS_PENDING, 0)
            contentResolver.update(uri, values, null, null)
            true
        } else if (checkSelfPermission(Manifest.permission.WRITE_EXTERNAL_STORAGE) != PackageManager.PERMISSION_GRANTED) {
            runOnUiThread { requestPermissions(arrayOf(Manifest.permission.WRITE_EXTERNAL_STORAGE), 1) }
            false
        } else {
            val dir = Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_PICTURES)
            dir.mkdirs()
            val file = File(dir, name)
            file.writeBytes(png)
            MediaScannerConnection.scanFile(this, arrayOf(file.path), arrayOf("image/png"), null)
            true
        }
    } catch (e: Exception) {
        Log.e(TAG, "screenshot not saved", e)
        false
    }

    // once a second: the battery's draw in watts (unplugged, or it is the charger's), its temperature, and the
    // device's thermal status (0 none to 6 shutdown) and headroom (1.0 is throttling) where Android has them
    private fun startSampler() {
        val battery = getSystemService(Context.BATTERY_SERVICE) as BatteryManager
        val power = getSystemService(Context.POWER_SERVICE) as PowerManager
        sampler = Thread {
            try {
                while (!Thread.currentThread().isInterrupted) {
                    val sticky = registerReceiver(null, IntentFilter(Intent.ACTION_BATTERY_CHANGED))
                    val mv = sticky?.getIntExtra(BatteryManager.EXTRA_VOLTAGE, 0) ?: 0
                    val temp = (sticky?.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, 0) ?: 0) / 10.0
                    val plugged = (sticky?.getIntExtra(BatteryManager.EXTRA_PLUGGED, 0) ?: 0) != 0
                    var ua = battery.getLongProperty(BatteryManager.BATTERY_PROPERTY_CURRENT_NOW)
                    if (ua == Long.MIN_VALUE) ua = 0
                    // some devices report mA: anything under 20 A in mA terms is taken as such
                    if (kotlin.math.abs(ua) in 1 until 20_000) ua *= 1000
                    val watts = kotlin.math.abs(ua) / 1e6 * (mv / 1e3)
                    val status = if (Build.VERSION.SDK_INT >= 29) power.currentThermalStatus else -1
                    val headroom = if (Build.VERSION.SDK_INT >= 30) power.getThermalHeadroom(0) else Float.NaN
                    Log.i(TAG, String.format(
                        "power %.2f W, battery %.1f C, thermal %d, headroom %.2f%s",
                        watts, temp, status, headroom, if (plugged) " (plugged in)" else ""))
                    Thread.sleep(1000)
                }
            } catch (_: InterruptedException) {
            }
        }.apply { name = "bench"; isDaemon = true; start() }
    }

    // the status and navigation bars away until swiped in
    private fun hideBars() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            window.insetsController?.let {
                it.hide(WindowInsets.Type.systemBars())
                it.systemBarsBehavior = WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
            }
        }
    }

    private companion object {
        const val TAG = "LRBench"
        const val START_FOCUS_MS = 10_000L
    }
}
