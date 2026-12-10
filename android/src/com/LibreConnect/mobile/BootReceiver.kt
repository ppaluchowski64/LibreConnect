package com.LibreConnect.mobile

import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.os.Build
import java.io.File

class BootReceiver : BroadcastReceiver() {

    override fun onReceive(context: Context, intent: Intent) {
        if (intent.action != Intent.ACTION_BOOT_COMPLETED) return

        // Avoid waking and starting a foreground service on boot when no device is paired yet.
        val certsDir = File(context.filesDir, "certs")
        val hasPairedDevice = certsDir.isDirectory && (certsDir.listFiles()?.any { entry ->
            entry.isDirectory && entry.name != "local" && File(entry, "data.JSON").isFile
        } == true)
        if (!hasPairedDevice) {
            return
        }

        val serviceIntent = Intent(context, MainService::class.java)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            context.startForegroundService(serviceIntent)
        } else {
            context.startService(serviceIntent)
        }
    }
}
