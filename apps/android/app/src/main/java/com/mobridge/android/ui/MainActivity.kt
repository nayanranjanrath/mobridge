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
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.navigationBarsPadding
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.requiredSize
import androidx.compose.foundation.layout.statusBarsPadding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.Surface as ComposeSurface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.darkColorScheme
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.draw.clipToBounds
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.compose.ui.viewinterop.AndroidView
import androidx.core.content.ContextCompat
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import com.mobridge.android.capability.DeviceCapabilityProbe
import com.mobridge.android.connection.TriStreamUsbServer
import com.mobridge.android.security.TrustedHostStore
import kotlin.math.abs

class MainActivity : ComponentActivity() {
    private var displaySurface: Surface? = null
    private var surfaceViewRef: SurfaceView? = null
    private var statusText by mutableStateOf("Waiting for USB host...")
    private var videoAspect by mutableStateOf(16f / 9f)
    private var fullscreen by mutableStateOf(false)
    // Fullscreen scale mode: "Smart" (edge-to-edge, tiny ~3% crop), "Full" (0% crop), "Fit" (exact AR).
    private var scaleMode by mutableStateOf("Smart")
    private var dispResLabel by mutableStateOf("720p")
    private var dispFpsSel by mutableStateOf(30)
    private var dispBitrateLabel by mutableStateOf("Balanced")
    private var lensLabel by mutableStateOf("Rear")
    private var showQualityPanel by mutableStateOf(false)
    private var camResLabel by mutableStateOf("480p")
    private var camFpsSel by mutableStateOf(30)
    private var camBitrateLabel by mutableStateOf("Balanced")
    private var camSmoothFps by mutableStateOf(true)
    private var micRateSel by mutableStateOf(48_000)
    private var micChannelsSel by mutableStateOf(1)
    private var micGainSel by mutableStateOf(0)
    private var pendingSasCode by mutableStateOf<String?>(null)
    private var thermalNotice by mutableStateOf("")
    private lateinit var trustedHostStore: TrustedHostStore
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
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
            window.attributes = window.attributes.apply {
                layoutInDisplayCutoutMode =
                    WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES
            }
        }
        WindowCompat.setDecorFitsSystemWindows(window, false)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        trustedHostStore = TrustedHostStore(this)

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

        val scheme = darkColorScheme(
            primary = Color(0xFF4F8EF7),
            secondary = Color(0xFF2CC295),
            background = Color(0xFF0E1117),
            surface = Color(0xFF161B24),
            surfaceVariant = Color(0xFF1F2633),
            onPrimary = Color.White,
            onSecondary = Color(0xFF071A14),
            onBackground = Color(0xFFEAF0F7),
            onSurface = Color(0xFFEAF0F7),
            onSurfaceVariant = Color(0xFF9AA8BA),
        )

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
                    controller.isAppearanceLightStatusBars = false
                    controller.isAppearanceLightNavigationBars = false
                }
            }

            MaterialTheme(colorScheme = scheme) {
                ComposeSurface(
                    modifier = Modifier.fillMaxSize(),
                    color = if (fullscreen) Color.Black else scheme.background,
                ) {
                    // Keep ONE single persistent SurfaceView instance across Portrait <-> Fullscreen
                    // and Smart/Full/Fit toggles so the active MediaCodec decoder never loses its surface!
                    BoxWithConstraints(
                        modifier = Modifier
                            .fillMaxSize()
                            .clipToBounds(),
                        contentAlignment = Alignment.TopCenter,
                    ) {
                        val rootW = maxWidth
                        val rootH = maxHeight
                        val rootAr = if (rootH.value > 0f) rootW.value / rootH.value else videoAspect

                        // Reserved portrait top header height so the single persistent SurfaceView
                        // sits right between the header and the action buttons cleanly.
                        val portraitPreviewTopPadding = 64.dp
                        val portraitPreviewW = (rootW - 24.dp).coerceAtLeast(160.dp)
                        val portraitPreviewH = (portraitPreviewW / videoAspect).coerceAtMost(240.dp)

                        // Fullscreen surface sizing vs clean portrait preview placement
                        val svModifier = if (fullscreen) {
                            when (scaleMode) {
                                "Full" -> Modifier
                                    .align(Alignment.Center)
                                    .requiredSize(rootW, rootH)
                                "Fit" -> {
                                    val fitMod = if (rootAr > videoAspect) {
                                        Modifier.requiredSize(rootH * videoAspect, rootH)
                                    } else {
                                        Modifier.requiredSize(rootW, rootW / videoAspect)
                                    }
                                    Modifier.align(Alignment.Center).then(fitMod)
                                }
                                // "Smart": edge-to-edge, zero borders, tiny ~3% top/bottom crop
                                else -> Modifier
                                    .align(Alignment.Center)
                                    .requiredSize(rootW, rootH * 1.06f)
                            }
                        } else {
                            Modifier
                                .statusBarsPadding()
                                .padding(top = portraitPreviewTopPadding)
                                .requiredSize(portraitPreviewW, portraitPreviewH)
                                .clip(RoundedCornerShape(12.dp))
                                .border(1.dp, Color(0xFF2B3547), RoundedCornerShape(12.dp))
                        }

                        // Render the persistent SurfaceView FIRST in portrait (inside its reserved slot),
                        // and edge-to-edge centered in fullscreen.
                        AndroidView(
                            modifier = svModifier,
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

                        if (!fullscreen) {
                            // 1. Clean safe-area header ABOVE the preview slot
                            Column(
                                modifier = Modifier
                                    .fillMaxWidth()
                                    .statusBarsPadding()
                                    .padding(horizontal = 14.dp, vertical = 8.dp),
                            ) {
                                Row(
                                    modifier = Modifier.fillMaxWidth(),
                                    horizontalArrangement = Arrangement.SpaceBetween,
                                    verticalAlignment = Alignment.CenterVertically,
                                ) {
                                    Text(
                                        text = "MoBridge",
                                        fontSize = 20.sp,
                                        fontWeight = FontWeight.Bold,
                                        color = scheme.onBackground,
                                    )
                                    val isLive = statusText.contains("Display:") || statusText.contains("Encrypted")
                                    Text(
                                        text = if (isLive) "USB Encrypted" else "USB Ready",
                                        fontSize = 11.sp,
                                        fontWeight = FontWeight.Medium,
                                        color = if (isLive) Color(0xFF4ADE80) else Color(0xFFFBBF24),
                                        modifier = Modifier
                                            .clip(RoundedCornerShape(20.dp))
                                            .background(
                                                if (isLive) Color(0xFF133322) else Color(0xFF332914),
                                            )
                                            .padding(horizontal = 10.dp, vertical = 3.dp),
                                    )
                                }
                                Text(
                                    text = statusText,
                                    fontSize = 11.sp,
                                    color = scheme.onSurfaceVariant,
                                    maxLines = 1,
                                    overflow = TextOverflow.Ellipsis,
                                )
                            }

                            // 2. Action buttons + scrollable Device & Quality cards cleanly BELOW preview
                            Column(
                                modifier = Modifier
                                    .fillMaxSize()
                                    .statusBarsPadding()
                                    .navigationBarsPadding()
                                    .padding(
                                        top = portraitPreviewTopPadding + portraitPreviewH + 12.dp,
                                        start = 12.dp,
                                        end = 12.dp,
                                        bottom = 12.dp,
                                    ),
                                verticalArrangement = Arrangement.spacedBy(10.dp),
                            ) {
                                // Crisp equal-width 3-button row (zero wrapping on any phone width!)
                                Row(
                                    modifier = Modifier.fillMaxWidth(),
                                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                                ) {
                                    Button(
                                        onClick = { fullscreen = true },
                                        modifier = Modifier.weight(1f).height(42.dp),
                                        shape = RoundedCornerShape(10.dp),
                                        contentPadding = PaddingValues(horizontal = 6.dp, vertical = 0.dp),
                                    ) {
                                        Text("Fullscreen", fontSize = 12.sp, maxLines = 1, softWrap = false)
                                    }
                                    Button(
                                        onClick = {
                                            usbServer?.switchCameraLens()
                                            lensLabel = usbServer?.currentCameraLens() ?: lensLabel
                                        },
                                        modifier = Modifier.weight(1f).height(42.dp),
                                        shape = RoundedCornerShape(10.dp),
                                        colors = ButtonDefaults.buttonColors(
                                            containerColor = scheme.surfaceVariant,
                                            contentColor = scheme.onSurface,
                                        ),
                                        contentPadding = PaddingValues(horizontal = 6.dp, vertical = 0.dp),
                                    ) {
                                        Text("Cam: $lensLabel", fontSize = 12.sp, maxLines = 1, softWrap = false)
                                    }
                                    if (showQualityPanel) {
                                        Button(
                                            onClick = { showQualityPanel = false },
                                            modifier = Modifier.weight(1f).height(42.dp),
                                            shape = RoundedCornerShape(10.dp),
                                            colors = ButtonDefaults.buttonColors(
                                                containerColor = scheme.secondary,
                                                contentColor = scheme.onSecondary,
                                            ),
                                            contentPadding = PaddingValues(horizontal = 6.dp, vertical = 0.dp),
                                        ) {
                                            Text("Quality ▲", fontSize = 12.sp, maxLines = 1, softWrap = false)
                                        }
                                    } else {
                                        OutlinedButton(
                                            onClick = { showQualityPanel = true },
                                            modifier = Modifier.weight(1f).height(42.dp),
                                            shape = RoundedCornerShape(10.dp),
                                            contentPadding = PaddingValues(horizontal = 6.dp, vertical = 0.dp),
                                        ) {
                                            Text("Quality ▼", fontSize = 12.sp, maxLines = 1, softWrap = false)
                                        }
                                    }
                                }

                                // Scrollable info & quality section below buttons
                                Column(
                                    modifier = Modifier
                                        .weight(1f)
                                        .fillMaxWidth()
                                        .verticalScroll(rememberScrollState()),
                                    verticalArrangement = Arrangement.spacedBy(10.dp),
                                ) {
                                    if (showQualityPanel) {
                                        val activeCam = probe.cameras.firstOrNull {
                                            if (lensLabel.equals("Front", true)) it.lensFacing == "FRONT" else it.lensFacing == "REAR"
                                        } ?: probe.cameras.firstOrNull()
                                        val resCandidates = listOf(
                                            Triple("360p", 640, 360),
                                            Triple("480p", 854, 480),
                                            Triple("720p", 1280, 720),
                                            Triple("1080p", 1920, 1080),
                                        ).mapNotNull { (label, tw, th) ->
                                            val match = activeCam?.sizes?.firstOrNull {
                                                it.visibleWidth == tw && it.visibleHeight == th
                                            } ?: activeCam?.sizes?.filter {
                                                abs(it.visibleHeight - th) <= 32 && it.visibleWidth >= tw - 80
                                            }?.minByOrNull { abs(it.visibleWidth - tw) }
                                            match?.let { Triple(label, it.visibleWidth, it.visibleHeight) }
                                        }.distinctBy { Pair(it.second, it.third) }
                                        val selectedSizeObj = activeCam?.sizes?.firstOrNull { sz ->
                                            resCandidates.firstOrNull { it.first == camResLabel }?.let {
                                                sz.visibleWidth == it.second && sz.visibleHeight == it.third
                                            } ?: false
                                        }
                                        val supportedFps = selectedSizeObj?.supportedFps
                                            ?: activeCam?.sizes?.flatMap { it.supportedFps }?.distinct()?.sorted()
                                            ?: listOf(30)

                                        fun bitrateFor(label: String, tier: String): Int = when (label) {
                                            "360p" -> when (tier) { "Low" -> 350; "High" -> 800; else -> 550 }
                                            "480p" -> when (tier) { "Low" -> 600; "High" -> 1600; else -> 1200 }
                                            "720p" -> when (tier) { "Low" -> 1200; "High" -> 3500; else -> 2200 }
                                            else -> when (tier) { "Low" -> 2200; "High" -> 6000; else -> 4000 }
                                        }

                                        Card(
                                            modifier = Modifier.fillMaxWidth(),
                                            colors = CardDefaults.cardColors(containerColor = scheme.surface),
                                            shape = RoundedCornerShape(12.dp),
                                        ) {
                                            Column(
                                                modifier = Modifier.padding(12.dp),
                                                verticalArrangement = Arrangement.spacedBy(8.dp),
                                            ) {
                                                Text("Screen Streaming Quality", fontSize = 13.sp, fontWeight = FontWeight.SemiBold, color = scheme.onSurface)
                                                val hwDec = probe.avcDecoders.firstOrNull { it.isHardwareAccelerated }
                                                val maxDecW = hwDec?.maxWidth ?: 1920
                                                val maxDecH = hwDec?.maxHeight ?: 1080
                                                val dispResOptions = listOf(
                                                    Triple("720p", 1280, 720),
                                                    Triple("1080p", 1920, 1080),
                                                ).filter { it.second <= maxDecW && it.third <= maxDecH }
                                                fun dispBitrateFor(tier: String): Int = when (tier) {
                                                    "Low" -> 1500
                                                    "High" -> 4500
                                                    "Ultra" -> 6000
                                                    else -> 2500
                                                }
                                                Row(
                                                    modifier = Modifier.horizontalScroll(rememberScrollState()),
                                                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                                                ) {
                                                    dispResOptions.forEach { (label, w, h) ->
                                                        ChipPill("$label · ${w}×${h}", dispResLabel == label, scheme.primary, scheme.surfaceVariant) {
                                                            dispResLabel = label
                                                            usbServer?.requestDisplayQuality(
                                                                width = w,
                                                                height = h,
                                                                fps = dispFpsSel,
                                                                bitrateKbps = dispBitrateFor(dispBitrateLabel),
                                                            )
                                                        }
                                                    }
                                                }
                                                Row(
                                                    modifier = Modifier.horizontalScroll(rememberScrollState()),
                                                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                                                ) {
                                                    listOf(30, 60).forEach { f ->
                                                        ChipPill("${f} FPS", dispFpsSel == f, scheme.primary, scheme.surfaceVariant) {
                                                            dispFpsSel = f
                                                            val wh = dispResOptions.firstOrNull { it.first == dispResLabel }
                                                                ?: dispResOptions.first()
                                                            usbServer?.requestDisplayQuality(
                                                                width = wh.second,
                                                                height = wh.third,
                                                                fps = f,
                                                                bitrateKbps = dispBitrateFor(dispBitrateLabel),
                                                            )
                                                        }
                                                    }
                                                    listOf("Low", "Balanced", "High", "Ultra").forEach { tier ->
                                                        ChipPill(tier, dispBitrateLabel == tier, scheme.secondary, scheme.surfaceVariant) {
                                                            dispBitrateLabel = tier
                                                            val wh = dispResOptions.firstOrNull { it.first == dispResLabel }
                                                                ?: dispResOptions.first()
                                                            usbServer?.requestDisplayQuality(
                                                                width = wh.second,
                                                                height = wh.third,
                                                                fps = dispFpsSel,
                                                                bitrateKbps = dispBitrateFor(tier),
                                                            )
                                                        }
                                                    }
                                                }

                                                Text("Screen Fill Mode", fontSize = 13.sp, fontWeight = FontWeight.SemiBold, color = scheme.onSurface)
                                                Row(horizontalArrangement = Arrangement.spacedBy(6.dp)) {
                                                    listOf("Smart", "Full", "Fit").forEach { mode ->
                                                        val sel = scaleMode == mode
                                                        ChipPill(mode, sel, scheme.primary, scheme.surfaceVariant) {
                                                            scaleMode = mode
                                                        }
                                                    }
                                                }

                                                Text("Camera Quality (device-supported)", fontSize = 13.sp, fontWeight = FontWeight.SemiBold, color = scheme.onSurface)
                                                Row(
                                                    modifier = Modifier.horizontalScroll(rememberScrollState()),
                                                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                                                ) {
                                                    resCandidates.forEach { (label, w, h) ->
                                                        val sel = camResLabel == label
                                                        ChipPill("$label · ${w}×${h}", sel, scheme.primary, scheme.surfaceVariant) {
                                                            camResLabel = label
                                                            usbServer?.applyCameraConfig(
                                                                width = w,
                                                                height = h,
                                                                fps = camFpsSel,
                                                                bitrateKbps = bitrateFor(label, camBitrateLabel),
                                                                smoothFps = camSmoothFps,
                                                            )
                                                        }
                                                    }
                                                }
                                                Row(
                                                    modifier = Modifier.horizontalScroll(rememberScrollState()),
                                                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                                                ) {
                                                    supportedFps.forEach { f ->
                                                        ChipPill("${f} FPS", camFpsSel == f, scheme.primary, scheme.surfaceVariant) {
                                                            camFpsSel = f
                                                            usbServer?.applyCameraConfig(fps = f)
                                                        }
                                                    }
                                                    listOf("Low", "Balanced", "High").forEach { tier ->
                                                        ChipPill(tier, camBitrateLabel == tier, scheme.secondary, scheme.surfaceVariant) {
                                                            camBitrateLabel = tier
                                                            usbServer?.applyCameraConfig(bitrateKbps = bitrateFor(camResLabel, tier))
                                                        }
                                                    }
                                                    ChipPill(
                                                        if (camSmoothFps) "Smooth" else "Low-Light",
                                                        true,
                                                        if (camSmoothFps) Color(0xFF2E7D32) else Color(0xFF6A1B9A),
                                                        scheme.surfaceVariant,
                                                    ) {
                                                        camSmoothFps = !camSmoothFps
                                                        usbServer?.applyCameraConfig(smoothFps = camSmoothFps)
                                                    }
                                                }

                                                Text("Microphone Quality", fontSize = 13.sp, fontWeight = FontWeight.SemiBold, color = scheme.onSurface)
                                                Row(
                                                    modifier = Modifier.horizontalScroll(rememberScrollState()),
                                                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                                                ) {
                                                    probe.audio.sampleRatesHz.forEach { rate ->
                                                        ChipPill("${rate / 1000} kHz", micRateSel == rate, scheme.primary, scheme.surfaceVariant) {
                                                            micRateSel = rate
                                                            usbServer?.applyMicrophoneConfig(sampleRateHz = rate)
                                                        }
                                                    }
                                                    if (probe.audio.stereoSupported) {
                                                        listOf(1 to "Mono", 2 to "Stereo").forEach { (ch, label) ->
                                                            ChipPill(label, micChannelsSel == ch, scheme.secondary, scheme.surfaceVariant) {
                                                                micChannelsSel = ch
                                                                usbServer?.applyMicrophoneConfig(channels = ch)
                                                            }
                                                        }
                                                    }
                                                    listOf(-6, 0, 6, 12).forEach { g ->
                                                        ChipPill(
                                                            "${if (g >= 0) "+" else ""}${g} dB",
                                                            micGainSel == g,
                                                            scheme.primary,
                                                            scheme.surfaceVariant,
                                                        ) {
                                                            micGainSel = g
                                                            usbServer?.applyMicrophoneConfig(gainDb = g)
                                                        }
                                                    }
                                                }
                                            }
                                        }
                                    }

                                    // Clean compact hardware info card
                                    Card(
                                        modifier = Modifier.fillMaxWidth(),
                                        colors = CardDefaults.cardColors(containerColor = scheme.surface),
                                        shape = RoundedCornerShape(12.dp),
                                    ) {
                                        Column(
                                            modifier = Modifier.padding(12.dp),
                                            verticalArrangement = Arrangement.spacedBy(4.dp),
                                        ) {
                                            Text(
                                                "${probe.model} · Android ${probe.androidRelease}",
                                                fontSize = 13.sp,
                                                fontWeight = FontWeight.SemiBold,
                                                color = scheme.onSurface,
                                            )
                                            Text(
                                                "RAM: ${probe.totalRamMb} MB total · ${probe.availRamMb} MB free",
                                                fontSize = 12.sp,
                                                color = scheme.onSurfaceVariant,
                                            )
                                            Text(
                                                "HW H.264 Enc: ${probe.avcEncoders.count { it.isHardwareAccelerated }}  |  " +
                                                    "Dec: ${probe.avcDecoders.count { it.isHardwareAccelerated }}  |  " +
                                                    "Cameras: ${probe.cameras.size}",
                                                fontSize = 12.sp,
                                                color = scheme.onSurfaceVariant,
                                            )
                                            Text(
                                                "Audio: ${probe.audio.sampleRatesHz.joinToString("/") { "${it / 1000}k" }} Hz  |  " +
                                                    "Opus: ${if (probe.audio.opusEncoderAvailable) "Yes" else "No"}",
                                                fontSize = 12.sp,
                                                color = scheme.onSurfaceVariant,
                                            )
                                        }
                                    }

                                    Spacer(modifier = Modifier.height(8.dp))
                                }
                            }
                        } else {
                            // Subtle translucent corner pills in fullscreen landscape
                            Row(
                                modifier = Modifier
                                    .align(Alignment.TopEnd)
                                    .padding(8.dp),
                                horizontalArrangement = Arrangement.spacedBy(6.dp),
                            ) {
                                Text(
                                    text = scaleMode,
                                    color = Color.White.copy(alpha = 0.92f),
                                    fontSize = 11.sp,
                                    modifier = Modifier
                                        .clip(RoundedCornerShape(12.dp))
                                        .background(Color.Black.copy(alpha = 0.48f))
                                        .clickable {
                                            scaleMode = when (scaleMode) {
                                                "Smart" -> "Full"
                                                "Full" -> "Fit"
                                                else -> "Smart"
                                            }
                                        }
                                        .padding(horizontal = 10.dp, vertical = 4.dp),
                                )
                                Text(
                                    text = "Exit",
                                    color = Color.White.copy(alpha = 0.92f),
                                    fontSize = 11.sp,
                                    modifier = Modifier
                                        .clip(RoundedCornerShape(12.dp))
                                        .background(Color.Black.copy(alpha = 0.48f))
                                        .clickable { fullscreen = false }
                                        .padding(horizontal = 10.dp, vertical = 4.dp),
                                )
                            }
                        }
                    }

                    val sasToConfirm = pendingSasCode
                    if (sasToConfirm != null) {
                        AlertDialog(
                            onDismissRequest = {},
                            title = { Text("Authorize Windows PC", fontWeight = FontWeight.Bold) },
                            text = {
                                Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                                    Text(
                                        "Confirm this 6-digit security code matches MoBridge on your laptop before starting Camera, Microphone, or Display:",
                                        fontSize = 13.sp,
                                    )
                                    Text(
                                        text = sasToConfirm,
                                        fontSize = 30.sp,
                                        fontWeight = FontWeight.Bold,
                                        letterSpacing = 4.sp,
                                        color = Color(0xFF4F8EF7),
                                    )
                                    if (thermalNotice.isNotEmpty()) {
                                        Text(thermalNotice, color = Color(0xFFF59E0B), fontSize = 12.sp)
                                    }
                                    Text(
                                        "Remembered hosts are encrypted locally with Android Keystore (AES-256-GCM).",
                                        fontSize = 11.sp,
                                        color = Color(0xFF9AA8BA),
                                    )
                                }
                            },
                            confirmButton = {
                                Button(
                                    onClick = {
                                        trustedHostStore.remember(
                                            hostId = "usb-host-primary",
                                            label = "Authorized USB PC",
                                            sasCode = sasToConfirm,
                                        )
                                        usbServer?.approveCurrentSession()
                                    },
                                ) {
                                    Text("Approve & Remember")
                                }
                            },
                            dismissButton = {
                                Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                                    TextButton(onClick = { usbServer?.approveCurrentSession() }) {
                                        Text("Allow Once")
                                    }
                                    TextButton(onClick = { usbServer?.rejectCurrentSession() }) {
                                        Text("Reject", color = Color(0xFFEF4444))
                                    }
                                }
                            },
                        )
                    }
                }
            }
        }
    }

    @androidx.compose.runtime.Composable
    private fun ChipPill(
        text: String,
        selected: Boolean,
        activeBg: Color,
        idleBg: Color,
        onClick: () -> Unit,
    ) {
        Text(
            text = text,
            color = if (selected) Color.White else Color(0xFFC8D2E0),
            fontSize = 11.sp,
            fontWeight = if (selected) FontWeight.SemiBold else FontWeight.Normal,
            maxLines = 1,
            softWrap = false,
            modifier = Modifier
                .clip(RoundedCornerShape(8.dp))
                .background(if (selected) activeBg else idleBg)
                .clickable(onClick = onClick)
                .padding(horizontal = 10.dp, vertical = 6.dp),
        )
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
            onCameraLensSynced = { lens ->
                runOnUiThread { lensLabel = lens }
            },
            onDisplayConfigSynced = { w, _, fps, kbps ->
                runOnUiThread {
                    dispResLabel = if (w >= 1900) "1080p" else "720p"
                    dispFpsSel = fps
                    dispBitrateLabel = when {
                        kbps >= 5500 -> "Ultra"
                        kbps >= 3500 -> "High"
                        kbps <= 1800 -> "Low"
                        else -> "Balanced"
                    }
                }
            },
            onSasPrompt = { sas ->
                runOnUiThread { pendingSasCode = sas }
            },
            onThermalNotice = { _, msg ->
                runOnUiThread {
                    thermalNotice = msg
                    if (msg.isNotEmpty()) statusText = msg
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
