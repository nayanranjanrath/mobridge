package com.mobridge.android.ui

import android.Manifest
import android.content.pm.ActivityInfo
import android.content.pm.PackageManager
import android.os.Build
import android.os.Bundle
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.WindowManager
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.aspectRatio
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.material3.Button
import androidx.compose.material3.Card
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface as ComposeSurface
import androidx.compose.material3.Text
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.unit.dp
import androidx.compose.ui.viewinterop.AndroidView
import androidx.core.content.ContextCompat
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import com.mobridge.android.capability.DeviceCapabilityProbe
import com.mobridge.android.connection.TriStreamUsbServer

class MainActivity : ComponentActivity() {
    private var displaySurface: Surface? = null
    private var surfaceViewRef: SurfaceView? = null
    private var statusText by mutableStateOf("Initializing USB bridge...")
    private var videoAspect by mutableStateOf(16f / 9f)
    private var fullscreen by mutableStateOf(false)
    private var usbServer: TriStreamUsbServer? = null

    private val permLauncher = registerForActivityResult(
        ActivityResultContracts.RequestMultiplePermissions(),
    ) {
        startUsbServer()
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O_MR1) {
            setShowWhenLocked(true)
            setTurnScreenOn(true)
        }
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)

        val probe = DeviceCapabilityProbe.collect(this)
        val neededPerms = mutableListOf<String>()
        if (ContextCompat.checkSelfPermission(this, Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) {
            neededPerms += Manifest.permission.CAMERA
        }
        if (ContextCompat.checkSelfPermission(this, Manifest.permission.RECORD_AUDIO) != PackageManager.PERMISSION_GRANTED) {
            neededPerms += Manifest.permission.RECORD_AUDIO
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU &&
            ContextCompat.checkSelfPermission(this, Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED
        ) {
            neededPerms += Manifest.permission.POST_NOTIFICATIONS
        }

        if (neededPerms.isEmpty()) {
            startUsbServer()
        } else {
            permLauncher.launch(neededPerms.toTypedArray())
        }

        setContent {
            LaunchedEffect(fullscreen) {
                val controller = WindowCompat.getInsetsController(window, window.decorView)
                controller.systemBarsBehavior =
                    WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
                if (fullscreen) {
                    requestedOrientation = ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE
                    controller.hide(WindowInsetsCompat.Type.systemBars())
                } else {
                    requestedOrientation = ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED
                    controller.show(WindowInsetsCompat.Type.systemBars())
                }
            }

            MaterialTheme {
                ComposeSurface(modifier = Modifier.fillMaxSize()) {
                    // Keep ONE single SurfaceView instance across portrait/fullscreen so the
                    // active MediaCodec H.264 decoder never loses its output surface!
                    Box(
                        modifier = Modifier
                            .fillMaxSize()
                            .background(if (fullscreen) Color.Black else MaterialTheme.colorScheme.background),
                    ) {
                        Column(
                            modifier = Modifier
                                .fillMaxSize()
                                .padding(if (fullscreen) 0.dp else 16.dp),
                            verticalArrangement = if (fullscreen) Arrangement.Center else Arrangement.spacedBy(10.dp),
                            horizontalAlignment = Alignment.CenterHorizontally,
                        ) {
                            if (!fullscreen) {
                                Text("MoBridge (USB-Only · Encrypted)", style = MaterialTheme.typography.headlineSmall)
                                Text(statusText, style = MaterialTheme.typography.bodySmall)

                                Card(modifier = Modifier.fillMaxWidth()) {
                                    Column(
                                        modifier = Modifier.padding(12.dp),
                                        verticalArrangement = Arrangement.spacedBy(2.dp),
                                    ) {
                                        Text("Device: ${probe.model} (Android ${probe.androidRelease})")
                                        Text("RAM: ${probe.totalRamMb} MB total / ${probe.availRamMb} MB free")
                                        Text(
                                            "HW H.264 Enc: ${probe.avcEncoders.count { it.isHardwareAccelerated }} | " +
                                                "Dec: ${probe.avcDecoders.count { it.isHardwareAccelerated }} | " +
                                                "Cameras: ${probe.cameras.size}",
                                        )
                                        Text("Audio rates: ${probe.audio.sampleRatesHz.joinToString()} Hz | Opus: ${probe.audio.opusEncoderAvailable}")
                                    }
                                }

                                Button(onClick = { fullscreen = true }) {
                                    Text("Fullscreen Landscape")
                                }
                            }

                            AndroidView(
                                modifier = Modifier
                                    .fillMaxWidth()
                                    .aspectRatio(videoAspect),
                                factory = { ctx ->
                                    SurfaceView(ctx).apply {
                                        surfaceViewRef = this
                                        holder.addCallback(object : SurfaceHolder.Callback {
                                            override fun surfaceCreated(h: SurfaceHolder) {
                                                displaySurface = h.surface
                                            }
                                            override fun surfaceChanged(h: SurfaceHolder, f: Int, w: Int, ht: Int) {
                                                displaySurface = h.surface
                                            }
                                            override fun surfaceDestroyed(h: SurfaceHolder) {
                                                displaySurface = null
                                            }
                                        })
                                    }
                                },
                            )
                        }

                        if (fullscreen) {
                            Button(
                                onClick = { fullscreen = false },
                                modifier = Modifier
                                    .align(Alignment.TopEnd)
                                    .padding(12.dp),
                            ) {
                                Text("Exit")
                            }
                        }
                    }
                }
            }
        }
    }

    private fun startUsbServer() {
        if (usbServer != null) return
        usbServer = TriStreamUsbServer(
            context = this,
            getDisplaySurface = { displaySurface },
            onVideoFormatChanged = { w, h ->
                if (w > 0 && h > 0) {
                    runOnUiThread {
                        videoAspect = w.toFloat() / h.toFloat()
                        surfaceViewRef?.holder?.setFixedSize(w, h)
                    }
                }
            },
            onStatusUpdate = { msg -> runOnUiThread { statusText = msg } },
        ).also { it.start(27183) }
    }

    override fun onDestroy() {
        usbServer?.stop()
        usbServer = null
        super.onDestroy()
    }
}
