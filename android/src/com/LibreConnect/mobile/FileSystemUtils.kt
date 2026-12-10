package com.LibreConnect.mobile

import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.Canvas
import android.graphics.drawable.Drawable
import android.media.ThumbnailUtils
import android.net.Uri
import android.os.Build
import android.provider.MediaStore
import android.util.DisplayMetrics
import android.util.LruCache
import android.util.Size
import android.webkit.MimeTypeMap
import android.widget.Toast
import androidx.core.content.FileProvider
import androidx.core.graphics.createBitmap
import java.io.ByteArrayOutputStream
import java.io.File

object FileSystemUtils {
    private const val MAX_THUMB_PX = 128
    private const val JPEG_QUALITY = 75
    private const val ICON_CACHE_BYTES = 4 * 1024 * 1024 // 4 MB encoded icon/thumbnail cache

    private val encodedIconCache = object : LruCache<String, ByteArray>(ICON_CACHE_BYTES) {
        override fun sizeOf(key: String, value: ByteArray): Int = value.size
    }

    @JvmStatic
    fun shareLogs(context: Context) {
        val storageDir = context.getExternalFilesDir(null) ?: context.filesDir
        val logFiles = storageDir
            .walkTopDown()
            .filter { it.isFile && it.extension.equals("log", ignoreCase = true) }
            .toList()

        if (logFiles.isEmpty()) {
            Toast.makeText(context, context.getString(R.string.no_logs_found), Toast.LENGTH_SHORT).show()
            return
        }

        val uris = ArrayList<Uri>()
        for (file in logFiles) {
            try {
                val contentUri = FileProvider.getUriForFile(
                    context,
                    "com.LibreConnect.mobile.fileprovider",
                    file
                )
                uris.add(contentUri)
            } catch (_: Exception) {
                // Skip if couldn't get URI
            }
        }

        if (uris.isEmpty()) {
            Toast.makeText(context, context.getString(R.string.no_logs_found), Toast.LENGTH_SHORT).show()
            return
        }

        val intent = Intent(Intent.ACTION_SEND_MULTIPLE).apply {
            type = "text/plain"
            putParcelableArrayListExtra(Intent.EXTRA_STREAM, uris)
            addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
        }

        val chooser = Intent.createChooser(intent, context.getString(R.string.export_logs))
        chooser.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
        context.startActivity(chooser)
    }

    @JvmStatic
    fun getFileIconAsPngBytes(context: Context, filePath: String, density: Int): ByteArray? {
        val file = File(filePath)
        if (!file.exists()) return null

        val extension = file.extension.lowercase()
        val mimeType = MimeTypeMap.getSingleton().getMimeTypeFromExtension(extension) ?: "*/*"
        val isMediaThumbnail = mimeType.startsWith("image/") || mimeType.startsWith("video/")
        val isApk = extension == "apk"

        val cacheKey = if (isMediaThumbnail || isApk) {
            "file:$filePath:${file.lastModified()}:$density"
        } else {
            "mime:$mimeType:$density"
        }

        encodedIconCache.get(cacheKey)?.let { return it }

        val bitmap = getFileIcon(context, file, filePath, mimeType, isMediaThumbnail, isApk, density) ?: return null
        val bytes = try {
            val format = if (isMediaThumbnail) Bitmap.CompressFormat.JPEG else Bitmap.CompressFormat.PNG
            val quality = if (isMediaThumbnail) JPEG_QUALITY else 100
            ByteArrayOutputStream().use { stream ->
                if (!bitmap.compress(format, quality, stream) || stream.size() == 0) {
                    null
                } else {
                    stream.toByteArray()
                }
            }
        } finally {
            if (!bitmap.isRecycled) {
                bitmap.recycle()
            }
        }

        if (bytes != null) {
            encodedIconCache.put(cacheKey, bytes)
        }
        return bytes
    }

    private fun getFileIcon(
        context: Context,
        file: File,
        filePath: String,
        mimeType: String,
        isMediaThumbnail: Boolean,
        isApk: Boolean,
        density: Int
    ): Bitmap? {
        val pm = context.packageManager
        val thumbSize = getThumbnailSize(context, density)

        if (isApk) {
            val pi = pm.getPackageArchiveInfo(filePath, 0)
            if (pi != null) {
                pi.applicationInfo.sourceDir = filePath
                pi.applicationInfo.publicSourceDir = filePath
                val drawable = pm.getResourcesForApplication(pi.applicationInfo)
                    .getDrawableForDensity(pi.applicationInfo.icon, density, null)
                if (drawable != null) return drawableToBitmap(drawable, thumbSize)
            }
            return null
        }

        if (isMediaThumbnail) {
            return try {
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                    val size = Size(thumbSize, thumbSize)
                    if (mimeType.startsWith("image/")) {
                        ThumbnailUtils.createImageThumbnail(file, size, null)
                    } else {
                        ThumbnailUtils.createVideoThumbnail(file, size, null)
                    }
                } else if (mimeType.startsWith("image/")) {
                    getSafeImageThumbnailPreQ(filePath, thumbSize, thumbSize)
                } else {
                    @Suppress("DEPRECATION")
                    val thumbnail = ThumbnailUtils.createVideoThumbnail(filePath, MediaStore.Video.Thumbnails.MINI_KIND)
                    thumbnail?.let {
                        ThumbnailUtils.extractThumbnail(
                            it,
                            thumbSize,
                            thumbSize,
                            ThumbnailUtils.OPTIONS_RECYCLE_INPUT
                        )
                    }
                }
            } catch (_: Exception) {
                null
            }
        }

        val intent = Intent(Intent.ACTION_VIEW).apply {
            setDataAndType(Uri.fromFile(file), mimeType)
        }

        val resolveInfo = pm.resolveActivity(intent, PackageManager.MATCH_DEFAULT_ONLY)
        if (resolveInfo != null) {
            val appInfo = resolveInfo.activityInfo.applicationInfo
            val drawable = pm.getResourcesForApplication(appInfo)
                .getDrawableForDensity(appInfo.icon, density, null)
            if (drawable != null) return drawableToBitmap(drawable, thumbSize)
        }

        return null
    }

    private fun getThumbnailSize(context: Context, density: Int): Int {
        val targetDensity = if (density > 0) density else context.resources.displayMetrics.densityDpi
        return ((targetDensity * 48) / DisplayMetrics.DENSITY_MEDIUM).coerceIn(32, MAX_THUMB_PX)
    }

    private fun getSafeImageThumbnailPreQ(filePath: String, reqWidth: Int, reqHeight: Int): Bitmap? {
        val options = BitmapFactory.Options()
        options.inJustDecodeBounds = true
        BitmapFactory.decodeFile(filePath, options)

        var inSampleSize = 1
        if (options.outHeight > reqHeight || options.outWidth > reqWidth) {
            val halfHeight = options.outHeight / 2
            val halfWidth = options.outWidth / 2
            while (halfHeight / inSampleSize >= reqHeight && halfWidth / inSampleSize >= reqWidth) {
                inSampleSize *= 2
            }
        }

        options.inJustDecodeBounds = false
        options.inSampleSize = inSampleSize

        val bitmap = BitmapFactory.decodeFile(filePath, options) ?: return null
        return ThumbnailUtils.extractThumbnail(
            bitmap,
            reqWidth,
            reqHeight,
            ThumbnailUtils.OPTIONS_RECYCLE_INPUT
        )
    }

    private fun drawableToBitmap(drawable: Drawable, fallbackSize: Int): Bitmap {
        val width = if (drawable.intrinsicWidth > 0) minOf(drawable.intrinsicWidth, MAX_THUMB_PX) else fallbackSize
        val height = if (drawable.intrinsicHeight > 0) minOf(drawable.intrinsicHeight, MAX_THUMB_PX) else fallbackSize
        val bitmap = createBitmap(width, height)
        val canvas = Canvas(bitmap)
        drawable.setBounds(0, 0, canvas.width, canvas.height)
        drawable.draw(canvas)
        return bitmap
    }
}
