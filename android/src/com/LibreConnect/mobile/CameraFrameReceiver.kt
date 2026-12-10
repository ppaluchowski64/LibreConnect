package com.LibreConnect.mobile

import android.content.Context
import android.hardware.camera2.*
import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaCodecList
import android.media.MediaFormat
import android.os.*
import android.util.Log
import android.util.Range
import android.util.Size
import android.view.Surface
import org.json.JSONArray
import org.json.JSONObject
import java.nio.ByteBuffer
import java.util.concurrent.atomic.AtomicBoolean

object CameraFrameReceiver {
    private const val TAG = "CameraFrameReceiver"
    private const val CAMERA_FALLBACK_FPS = 30
    private const val FULL_HD_PIXELS = 1920 * 1080

    private val cameraReceiverLock = Any()
    private var cameraDevice: CameraDevice? = null
    private var captureSession: CameraCaptureSession? = null
    private var videoEncoder: MediaCodec? = null
    private var videoEncoderInputSurface: Surface? = null
    private var backgroundThread: HandlerThread? = null
    private var backgroundHandler: Handler? = null
    private val isRunning = AtomicBoolean(false)

    @Volatile
    private var cachedVideoCapabilities: Map<String, MediaCodecInfo.VideoCapabilities>? = null

    private fun getVideoEncoderCapabilities(): Map<String, MediaCodecInfo.VideoCapabilities> {
        cachedVideoCapabilities?.let { return it }
        val result = HashMap<String, MediaCodecInfo.VideoCapabilities>()
        try {
            val codecList = MediaCodecList(MediaCodecList.REGULAR_CODECS)
            val mimes = arrayOf(MediaFormat.MIMETYPE_VIDEO_AVC, MediaFormat.MIMETYPE_VIDEO_HEVC)
            for (mime in mimes) {
                var bestCaps: MediaCodecInfo.VideoCapabilities? = null
                for (info in codecList.codecInfos) {
                    if (!info.isEncoder) continue
                    val isHardware = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                        info.isHardwareAccelerated
                    } else {
                        !info.name.startsWith("OMX.google.", ignoreCase = true) &&
                            !info.name.startsWith("c2.android.", ignoreCase = true)
                    }
                    if (!info.supportedTypes.any { it.equals(mime, ignoreCase = true) }) continue
                    val caps = try {
                        info.getCapabilitiesForType(mime)?.videoCapabilities
                    } catch (_: Throwable) {
                        null
                    } ?: continue
                    if (isHardware) {
                        bestCaps = caps
                        break
                    } else if (bestCaps == null) {
                        bestCaps = caps
                    }
                }
                if (bestCaps != null) {
                    result[mime] = bestCaps
                }
            }
        } catch (t: Throwable) {
            Log.w(TAG, "Failed querying MediaCodecList capabilities", t)
        }
        cachedVideoCapabilities = result
        return result
    }

    fun queryAvailableCameraConfigurations(context: Context): String {
        return try {
            val cameraManager = context.getSystemService(Context.CAMERA_SERVICE) as CameraManager
            val encoderCaps = getVideoEncoderCapabilities()
            val avcCaps = encoderCaps[MediaFormat.MIMETYPE_VIDEO_AVC]
            val hevcCaps = encoderCaps[MediaFormat.MIMETYPE_VIDEO_HEVC]
            val cameraArray = JSONArray()

            cameraManager.cameraIdList.forEach { cameraId ->
                val chars = cameraManager.getCameraCharacteristics(cameraId)
                val configMap = chars.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP) ?: return@forEach

                val outputSizes = configMap.getOutputSizes(MediaCodec::class.java).orEmpty()
                if (outputSizes.isEmpty()) return@forEach

                val fpsRanges = chars.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES)
                val fallbackFps = resolveFallbackFps(fpsRanges)
                val uniqueFormats = HashSet<String>()
                val formats = JSONArray()

                outputSizes.forEach sizeLoop@{ size ->
                    if (size.width < 320 || size.height < 240) return@sizeLoop

                    val minFrameDurationNs = configMap.getOutputMinFrameDuration(MediaCodec::class.java, size)
                    val rawFps = if (minFrameDurationNs > 0L) {
                        (1_000_000_000L / minFrameDurationNs).toInt().coerceIn(1, 60)
                    } else {
                        fallbackFps.coerceIn(1, 60)
                    }

                    // Normalize to standard rates supported by the AE ranges (e.g. 30, 60)
                    val candidateRates = LinkedHashSet<Int>()
                    if (rawFps >= 60 && supportsFpsUpper(fpsRanges, 60)) candidateRates.add(60)
                    if (rawFps >= 30 && supportsFpsUpper(fpsRanges, 30)) candidateRates.add(30)
                    if (candidateRates.isEmpty()) candidateRates.add(rawFps)

                    val pixels = size.width.toLong() * size.height.toLong()
                    val targetCaps = if (pixels > FULL_HD_PIXELS) (hevcCaps ?: avcCaps) else avcCaps

                    for (fps in candidateRates) {
                        if (targetCaps != null && !targetCaps.areSizeAndRateSupported(size.width, size.height, fps.toDouble())) {
                            continue
                        }

                        val dedupeKey = "${size.width}x${size.height}@$fps"
                        if (!uniqueFormats.add(dedupeKey)) continue

                        val formatObject = JSONObject()
                        formatObject.put("width", size.width)
                        formatObject.put("height", size.height)
                        formatObject.put("framerate", fps)
                        formats.put(formatObject)
                    }
                }

                if (formats.length() == 0) return@forEach

                val cameraObject = JSONObject()
                cameraObject.put("id", cameraId)
                cameraObject.put("description", resolveCameraDescription(chars, cameraId))
                cameraObject.put("isDefault", chars.get(CameraCharacteristics.LENS_FACING) == CameraCharacteristics.LENS_FACING_BACK)
                cameraObject.put("formats", formats)
                cameraArray.put(cameraObject)
            }

            cameraArray.toString()
        } catch (t: Throwable) {
            Log.e(TAG, "Camera2 queryAvailableCameraConfigurations failed", t)
            "[]"
        }
    }

    fun start(
        context: Context,
        requestedCameraId: String? = null,
        requestedWidth: Int = 1280,
        requestedHeight: Int = 720,
        requestedFps: Int = 30,
        requestedBitrate: Int = 2_000_000,
        onEncodedSample: (ByteBuffer, Int, Int, Int, Long) -> Unit
    ): Boolean {
        val threadToJoin: HandlerThread?
        synchronized(cameraReceiverLock) {
            threadToJoin = stopLocked()
        }
        joinBackgroundThreadIfExternal(threadToJoin)

        synchronized(cameraReceiverLock) {
            try {
                val cameraManager = context.getSystemService(Context.CAMERA_SERVICE) as CameraManager
                val cameraId = requestedCameraId ?: cameraManager.cameraIdList.firstOrNull {
                    cameraManager.getCameraCharacteristics(it).get(CameraCharacteristics.LENS_FACING) == CameraCharacteristics.LENS_FACING_BACK
                } ?: cameraManager.cameraIdList.firstOrNull()
                if (cameraId == null) {
                    Log.e(TAG, "Failed to start camera: No camera IDs found on this device")
                    return false
                }

                val chars = cameraManager.getCameraCharacteristics(cameraId)
                val availableFpsRanges = chars.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES)

                val width = requestedWidth.coerceAtLeast(320)
                val height = requestedHeight.coerceAtLeast(240)
                val fps = requestedFps.coerceIn(1, 60)
                val bitrate = requestedBitrate.coerceAtLeast(300_000)

                startBackgroundThread()

                val encoder = createHardwareEncoder(width, height, fps, bitrate, onEncodedSample)
                if (encoder == null || videoEncoderInputSurface == null) {
                    Log.e(TAG, "Failed to start camera: hardware encoder or input surface creation failed")
                    stopLocked()
                    return false
                }

                isRunning.set(true)

                cameraManager.openCamera(cameraId, object : CameraDevice.StateCallback() {
                    override fun onOpened(camera: CameraDevice) {
                        synchronized(cameraReceiverLock) {
                            if (!isRunning.get()) {
                                camera.close()
                                return
                            }
                            cameraDevice = camera
                            createCaptureSession(camera, fps, availableFpsRanges)
                        }
                    }

                    override fun onDisconnected(camera: CameraDevice) {
                        stop()
                    }

                    override fun onError(camera: CameraDevice, error: Int) {
                        Log.e(TAG, "CameraDevice error: $error")
                        stop()
                    }
                }, backgroundHandler)

                return true
            } catch (t: Throwable) {
                Log.e(TAG, "Failed to start Camera2 frame receiver", t)
                stopLocked()
                return false
            }
        }
    }

    fun requestSyncFrame() {
        synchronized(cameraReceiverLock) {
            val encoder = videoEncoder ?: return
            if (!isRunning.get()) return
            try {
                val params = Bundle().apply {
                    putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0)
                }
                encoder.setParameters(params)
            } catch (t: Throwable) {
                Log.w(TAG, "Failed to request sync frame", t)
            }
        }
    }

    fun updateBitrate(bitrateBps: Int) {
        synchronized(cameraReceiverLock) {
            val encoder = videoEncoder ?: return
            if (!isRunning.get()) return
            val clamped = bitrateBps.coerceIn(300_000, 15_000_000)
            try {
                val params = Bundle().apply {
                    putInt(MediaCodec.PARAMETER_KEY_VIDEO_BITRATE, clamped)
                }
                encoder.setParameters(params)
            } catch (t: Throwable) {
                Log.w(TAG, "Failed to update encoder bitrate to $clamped", t)
            }
        }
    }

    fun stop() {
        val threadToJoin: HandlerThread?
        synchronized(cameraReceiverLock) {
            threadToJoin = stopLocked()
        }
        joinBackgroundThreadIfExternal(threadToJoin)
    }

    private fun stopLocked(): HandlerThread? {
        isRunning.set(false)

        try {
            captureSession?.stopRepeating()
            captureSession?.close()
        } catch (_: Throwable) {}
        captureSession = null

        try {
            cameraDevice?.close()
        } catch (_: Throwable) {}
        cameraDevice = null

        try {
            videoEncoder?.stop()
        } catch (_: Throwable) {}
        try {
            videoEncoder?.release()
        } catch (_: Throwable) {}
        videoEncoder = null

        try {
            videoEncoderInputSurface?.release()
        } catch (_: Throwable) {}
        videoEncoderInputSurface = null

        val thread = backgroundThread
        backgroundThread = null
        backgroundHandler = null
        thread?.quitSafely()
        return thread
    }

    private fun joinBackgroundThreadIfExternal(thread: HandlerThread?) {
        if (thread == null) return
        if (Thread.currentThread() === thread) {
            return
        }
        try {
            thread.join(2000)
        } catch (_: InterruptedException) {}
    }

    private fun startBackgroundThread() {
        backgroundThread = HandlerThread("CameraFrameReceiverThread", Process.THREAD_PRIORITY_URGENT_DISPLAY).apply { start() }
        backgroundHandler = Handler(backgroundThread!!.looper)
    }

    private fun pickTargetFpsRange(requestedFps: Int, ranges: Array<Range<Int>>?): Range<Int>? {
        if (ranges.isNullOrEmpty()) return null
        // Prefer flexible range [min, requestedFps] (e.g., [15, 30]) so auto-exposure works in low light;
        // fallback to exact [requestedFps, requestedFps] or closest upper bound.
        val matchingUpper = ranges.filter { it.upper == requestedFps }
        if (matchingUpper.isNotEmpty()) {
            return matchingUpper.minByOrNull { it.lower } ?: matchingUpper.first()
        }
        return ranges.minByOrNull { kotlin.math.abs(it.upper - requestedFps) }
    }

    private fun createCaptureSession(camera: CameraDevice, fps: Int, availableFpsRanges: Array<Range<Int>>?) {
        val surface = videoEncoderInputSurface ?: return

        val captureRequestBuilder = camera.createCaptureRequest(CameraDevice.TEMPLATE_RECORD).apply {
            addTarget(surface)
            pickTargetFpsRange(fps, availableFpsRanges)?.let { range ->
                set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, range)
            }
            set(CaptureRequest.CONTROL_CAPTURE_INTENT, CaptureRequest.CONTROL_CAPTURE_INTENT_VIDEO_RECORD)
            set(CaptureRequest.NOISE_REDUCTION_MODE, CaptureRequest.NOISE_REDUCTION_MODE_FAST)
            set(CaptureRequest.EDGE_MODE, CaptureRequest.EDGE_MODE_FAST)
        }

        @Suppress("DEPRECATION")
        camera.createCaptureSession(listOf(surface), object : CameraCaptureSession.StateCallback() {
            override fun onConfigured(session: CameraCaptureSession) {
                synchronized(cameraReceiverLock) {
                    if (!isRunning.get()) {
                        session.close()
                        return
                    }
                    captureSession = session
                    try {
                        session.setRepeatingRequest(captureRequestBuilder.build(), null, backgroundHandler)
                    } catch (e: CameraAccessException) {
                        Log.e(TAG, "Failed to start repeating request", e)
                        stop()
                    }
                }
            }

            override fun onConfigureFailed(session: CameraCaptureSession) {
                Log.e(TAG, "CameraCaptureSession configuration failed")
                stop()
            }
        }, backgroundHandler)
    }

    private fun buildVideoFormat(
        mimeType: String,
        width: Int,
        height: Int,
        fps: Int,
        bitrate: Int,
        useCbr: Boolean,
        includeLowLatencyHints: Boolean
    ): MediaFormat {
        return MediaFormat.createVideoFormat(mimeType, width, height).apply {
            setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface)
            setInteger(MediaFormat.KEY_BIT_RATE, bitrate)
            setInteger(MediaFormat.KEY_FRAME_RATE, fps)
            setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 2)
            setInteger(
                MediaFormat.KEY_BITRATE_MODE,
                if (useCbr) MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_CBR
                else MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_VBR
            )
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                setInteger(MediaFormat.KEY_PREPEND_HEADER_TO_SYNC_FRAMES, 1)
                setInteger(MediaFormat.KEY_MAX_B_FRAMES, 0)
            }
            if (includeLowLatencyHints) {
                setInteger(MediaFormat.KEY_PRIORITY, 0) // Realtime priority
                setInteger(MediaFormat.KEY_LATENCY, 1)
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                    setInteger(MediaFormat.KEY_LOW_LATENCY, 1)
                }
            }
        }
    }

    private fun createHardwareEncoder(
        width: Int,
        height: Int,
        fps: Int,
        bitrate: Int,
        onEncodedSample: (ByteBuffer, Int, Int, Int, Long) -> Unit
    ): MediaCodec? {
        val pixels = width.toLong() * height.toLong()
        val mimeType = if (pixels > FULL_HD_PIXELS) MediaFormat.MIMETYPE_VIDEO_HEVC else MediaFormat.MIMETYPE_VIDEO_AVC

        // Try CBR + low-latency first (best for UDP/Wi-Fi), then VBR + low-latency, then basic VBR for very old/quirky SoCs.
        val attempts = listOf(
            Pair(true, true),
            Pair(false, true),
            Pair(false, false)
        )

        for ((useCbr, lowLatencyHints) in attempts) {
            var codec: MediaCodec? = null
            var surface: Surface? = null
            try {
                codec = MediaCodec.createEncoderByType(mimeType)
                val format = buildVideoFormat(mimeType, width, height, fps, bitrate, useCbr, lowLatencyHints)

                codec.setCallback(object : MediaCodec.Callback() {
                    override fun onInputBufferAvailable(codec: MediaCodec, index: Int) {
                        // Surface input mode
                    }

                    override fun onOutputBufferAvailable(codec: MediaCodec, index: Int, info: MediaCodec.BufferInfo) {
                        if (info.size > 0 && isRunning.get()) {
                            codec.getOutputBuffer(index)?.let { buffer ->
                                onEncodedSample(buffer, info.offset, info.size, info.flags, info.presentationTimeUs)
                            }
                        }
                        try {
                            codec.releaseOutputBuffer(index, false)
                        } catch (_: Throwable) {}
                    }

                    override fun onError(codec: MediaCodec, e: MediaCodec.CodecException) {
                        Log.e(TAG, "MediaCodec error", e)
                        stop()
                    }

                    override fun onOutputFormatChanged(codec: MediaCodec, format: MediaFormat) {
                        Log.i(TAG, "Encoder output format changed: $format")
                    }
                }, backgroundHandler)

                codec.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
                surface = codec.createInputSurface()
                codec.start()
                videoEncoder = codec
                videoEncoderInputSurface = surface
                Log.i(
                    TAG,
                    "Hardware encoder configured: codec=${codec.name}, ${width}x${height}@${fps}, bitrate=$bitrate, cbr=$useCbr, lowLatency=$lowLatencyHints"
                )
                return codec
            } catch (t: Throwable) {
                Log.w(TAG, "Encoder configure attempt failed (cbr=$useCbr, lowLatency=$lowLatencyHints): ${t.message}")
                try {
                    codec?.release()
                } catch (_: Throwable) {}
                try {
                    surface?.release()
                } catch (_: Throwable) {}
            }
        }

        Log.e(TAG, "All hardware encoder configurations failed for $mimeType ${width}x${height}@$fps")
        return null
    }

    private fun supportsFpsUpper(ranges: Array<Range<Int>>?, targetFps: Int): Boolean {
        if (ranges.isNullOrEmpty()) return targetFps <= CAMERA_FALLBACK_FPS
        return ranges.any { it.upper >= targetFps }
    }

    private fun resolveFallbackFps(ranges: Array<Range<Int>>?): Int {
        val maxFps = ranges?.maxOfOrNull { range -> maxOf(range.lower, range.upper) } ?: CAMERA_FALLBACK_FPS
        return maxFps.coerceIn(1, 60)
    }

    private fun resolveCameraDescription(chars: CameraCharacteristics, cameraId: String): String {
        val facing = chars.get(CameraCharacteristics.LENS_FACING)
        val facingLabel = when (facing) {
            CameraCharacteristics.LENS_FACING_FRONT -> "Front camera"
            CameraCharacteristics.LENS_FACING_BACK -> "Back camera"
            else -> "External camera"
        }
        return "$facingLabel ($cameraId)"
    }
}
