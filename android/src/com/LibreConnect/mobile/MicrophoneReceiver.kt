package com.LibreConnect.mobile

import android.annotation.SuppressLint
import android.media.AudioFormat
import android.media.AudioRecord
import android.media.MediaRecorder
import android.os.Process
import android.util.Log
import java.nio.ByteBuffer
import java.util.concurrent.atomic.AtomicBoolean

object MicrophoneReceiver {
    private const val TAG = "LibreConnectNative"
    private const val SAMPLE_RATE = 48000
    private const val CHANNELS = AudioFormat.CHANNEL_IN_MONO
    private const val ENCODING = AudioFormat.ENCODING_PCM_16BIT

    // 20ms Mono Frame = 48000 * 0.02 * 1 (mono) * 2 (16-bit) = 1920 bytes
    private const val FRAME_SIZE_BYTES = 1920

    private var audioRecord: AudioRecord? = null
    private val isRunning = AtomicBoolean(false)
    private var captureThread: Thread? = null
    private val lock = Any()

    @SuppressLint("MissingPermission")
    private fun createAudioRecord(bufferSize: Int): AudioRecord? {
        // Prefer VOICE_COMMUNICATION for hardware AEC/NS; fall back to MIC if unsupported
        val sources = intArrayOf(
            MediaRecorder.AudioSource.VOICE_COMMUNICATION,
            MediaRecorder.AudioSource.MIC
        )
        for (source in sources) {
            try {
                val rec = AudioRecord(source, SAMPLE_RATE, CHANNELS, ENCODING, bufferSize)
                if (rec.state == AudioRecord.STATE_INITIALIZED) {
                    Log.d(TAG, "MicrophoneReceiver: AudioRecord initialized (source=$source)")
                    return rec
                }
                rec.release()
            } catch (e: Exception) {
                Log.w(TAG, "MicrophoneReceiver: AudioSource $source failed", e)
            }
        }
        return null
    }

    @SuppressLint("MissingPermission")
    fun start(): Boolean {
        synchronized(lock) {
            Log.d(TAG, "MicrophoneReceiver: start() called")
            if (isRunning.get()) {
                Log.d(TAG, "MicrophoneReceiver: already running")
                return true
            }
            isRunning.set(true)
        }

        // Notify MainService to include microphone foreground service type
        MainService.setMicrophoneRequested(true)

        captureThread = Thread {
            Process.setThreadPriority(Process.THREAD_PRIORITY_AUDIO)
            Log.d(TAG, "MicrophoneReceiver: Capture thread started (48kHz mono, 20ms frames)")

            val minBufferSize = AudioRecord.getMinBufferSize(SAMPLE_RATE, CHANNELS, ENCODING)
            val bufferSize = maxOf(minBufferSize, FRAME_SIZE_BYTES * 4)
            Log.d(TAG, "MicrophoneReceiver: minBufferSize=$minBufferSize, bufferSize=$bufferSize")

            synchronized(lock) {
                if (!isRunning.get()) {
                    MainService.setMicrophoneRequested(false)
                    return@Thread
                }
                val rec = createAudioRecord(bufferSize)
                if (rec == null) {
                    Log.e(TAG, "MicrophoneReceiver: Failed to initialize AudioRecord")
                    isRunning.set(false)
                    MainService.setMicrophoneRequested(false)
                    return@Thread
                }
                audioRecord = rec

                try {
                    rec.startRecording()
                    Log.d(TAG, "MicrophoneReceiver: startRecording() successful")
                } catch (e: Exception) {
                    Log.e(TAG, "MicrophoneReceiver: startRecording() failed", e)
                    rec.release()
                    audioRecord = null
                    isRunning.set(false)
                    MainService.setMicrophoneRequested(false)
                    return@Thread
                }
            }

            // Single reusable direct ByteBuffer: zero GC allocations and zero JNI array copies per frame
            val directBuffer = ByteBuffer.allocateDirect(FRAME_SIZE_BYTES)
            try {
                while (isRunning.get()) {
                    val record = audioRecord ?: break
                    directBuffer.clear()
                    var totalRead = 0
                    while (totalRead < FRAME_SIZE_BYTES && isRunning.get()) {
                        val remaining = FRAME_SIZE_BYTES - totalRead
                        val read = record.read(directBuffer, remaining, AudioRecord.READ_BLOCKING)
                        if (read > 0) {
                            totalRead += read
                            directBuffer.position(totalRead)
                        } else if (read < 0) {
                            Log.e(TAG, "MicrophoneReceiver: Error reading from AudioRecord: $read")
                            totalRead = -1
                            break
                        } else {
                            break
                        }
                    }

                    if (totalRead == FRAME_SIZE_BYTES) {
                        MainService.onAudioCaptured(directBuffer, FRAME_SIZE_BYTES)
                    } else if (totalRead < 0) {
                        break
                    }
                }
            } catch (e: Exception) {
                Log.e(TAG, "MicrophoneReceiver: Exception in capture thread", e)
            } finally {
                synchronized(lock) {
                    try {
                        audioRecord?.stop()
                    } catch (_: Exception) {}
                    audioRecord?.release()
                    audioRecord = null
                    isRunning.set(false)
                }
                MainService.setMicrophoneRequested(false)
                Log.d(TAG, "MicrophoneReceiver: Capture thread exiting")
            }
        }.apply {
            name = "MicrophoneCaptureThread"
            start()
        }

        return true
    }

    fun stop() {
        Log.d(TAG, "MicrophoneReceiver: stop() called")
        isRunning.set(false)

        synchronized(lock) {
            try {
                audioRecord?.stop()
                Log.d(TAG, "MicrophoneReceiver: audioRecord.stop() successful")
            } catch (e: Exception) {
                Log.e(TAG, "MicrophoneReceiver: audioRecord.stop() failed", e)
            }
        }

        try {
            captureThread?.join(1000)
        } catch (e: InterruptedException) {
            Log.e(TAG, "MicrophoneReceiver: Interrupted while waiting for capture thread to exit", e)
        }
        captureThread = null
        Log.d(TAG, "MicrophoneReceiver: stopped")
    }
}
