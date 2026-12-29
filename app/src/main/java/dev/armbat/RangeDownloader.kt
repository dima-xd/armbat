package dev.armbat

import java.io.File
import java.io.IOException
import java.io.RandomAccessFile
import java.security.MessageDigest
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.job
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import okhttp3.ConnectionPool
import okhttp3.HttpUrl.Companion.toHttpUrlOrNull
import okhttp3.OkHttpClient
import okhttp3.Request
import org.json.JSONArray
import org.json.JSONObject

internal enum class DownloadOutcome { DONE, IGNORED, RETRY, FAILED }

internal class DownloadVerificationException(message: String) : IOException(message)

/** Parallel HTTP Range downloader shared by microG and update workers. */
internal object RangeDownloader {
    private const val WORKERS = 8
    private const val MAX_CHUNK_BYTES = 8L * 1024L * 1024L
    private const val TIMEOUT_MS = 30_000L
    private const val STATE_LAYOUT = "v3"
    private const val STATE_LAYOUT_KEY = "layout"
    private const val STATE_COMPLETED_KEY = "completed"

    private data class Chunk(val start: Long, val end: Long) {
        val size: Long get() = end - start
    }

    private val client: OkHttpClient by lazy {
        OkHttpClient.Builder()
            .connectionPool(ConnectionPool(WORKERS, 5, TimeUnit.MINUTES))
            .followRedirects(false)
            .followSslRedirects(false)
            .connectTimeout(TIMEOUT_MS, TimeUnit.MILLISECONDS)
            .readTimeout(TIMEOUT_MS, TimeUnit.MILLISECONDS)
            .writeTimeout(TIMEOUT_MS, TimeUnit.MILLISECONDS)
            .build()
    }

    fun stateFile(part: File): File = File(part.path + ".state")

    suspend fun download(
        url: String,
        part: File,
        expectedSize: Long,
        expectedSha256: String,
        onProgress: (downloaded: Long, total: Long) -> Unit,
    ) {
        if (!url.startsWith("https://", ignoreCase = true)) {
            throw IOException("Only HTTPS downloads are allowed")
        }
        val parent = part.parentFile
        if (parent != null && !parent.exists() && !parent.mkdirs()) {
            throw IOException("Cannot create ${parent.absolutePath}")
        }
        val resolvedUrl = resolveFinalUrl(url)
        if (expectedSize > 0L) {
            downloadRanges(resolvedUrl, part, expectedSize, onProgress)
        } else {
            downloadStream(resolvedUrl, part, onProgress)
        }
        verify(part, expectedSize, expectedSha256)
    }

    suspend fun verify(file: File, expectedSize: Long, expectedSha256: String) {
        if (!file.isFile) throw DownloadVerificationException("Downloaded file is missing")
        if (expectedSize > 0L && file.length() != expectedSize) {
            throw DownloadVerificationException("size ${file.length()}, expected $expectedSize")
        }
        if (expectedSha256.isEmpty()) return
        val digest = MessageDigest.getInstance("SHA-256")
        file.inputStream().buffered(64 * 1024).use { input ->
            val buffer = ByteArray(64 * 1024)
            while (true) {
                currentCoroutineContext().ensureActive()
                val count = input.read(buffer)
                if (count < 0) break
                digest.update(buffer, 0, count)
            }
        }
        val actual = digest.digest().joinToString("") { "%02x".format(it) }
        if (!actual.equals(expectedSha256, ignoreCase = true)) {
            throw DownloadVerificationException("digest $actual, expected $expectedSha256")
        }
    }

    private suspend fun downloadRanges(
        url: String,
        part: File,
        expectedSize: Long,
        onProgress: (Long, Long) -> Unit,
    ) {
        val stateFile = stateFile(part)
        if (part.length() != expectedSize) {
            part.delete()
            stateFile.delete()
            RandomAccessFile(part, "rw").use { it.setLength(expectedSize) }
        }
        if (!part.isFile || part.length() != expectedSize) {
            throw IOException("Cannot allocate ${part.absolutePath}")
        }
        val chunkList = chunks(expectedSize)
        val chunks = chunkList.size
        val completed: MutableSet<Int> = ConcurrentHashMap.newKeySet()
        loadState(stateFile, chunks, completed)
        val downloaded = AtomicLong(completed.sumOf { chunkList[it].size })
        onProgress(downloaded.get(), expectedSize)
        val stateMutex = Mutex()
        val next = AtomicInteger(0)
        kotlinx.coroutines.coroutineScope {
            repeat(minOf(WORKERS, chunks)) {
                launch {
                    while (true) {
                        currentCoroutineContext().ensureActive()
                        val index = next.getAndIncrement()
                        if (index >= chunks) break
                        if (completed.contains(index)) continue
                        val chunk = chunkList[index]
                        downloadChunk(url, part, chunk.start, chunk.end - 1, chunk.size) { count ->
                            onProgress(downloaded.addAndGet(count), expectedSize)
                        }
                        stateMutex.withLock {
                            completed.add(index)
                            saveState(stateFile, completed)
                        }
                    }
                }
            }
        }
        if (completed.size != chunks) {
            throw IOException("Downloaded ${completed.size} of $chunks chunks")
        }
    }

    private suspend fun downloadChunk(
        url: String,
        part: File,
        start: Long,
        end: Long,
        expected: Long,
        onBytes: (Long) -> Unit,
    ) {
        val request = Request.Builder()
            .url(url)
            .header("User-Agent", "Armbat/${BuildConfig.VERSION_NAME}")
            .header("Accept", "application/octet-stream")
            .header("Accept-Encoding", "identity")
            .header("Range", "bytes=$start-$end")
            .build()
        val call = client.newCall(request)
        val cancellation = currentCoroutineContext().job.invokeOnCompletion { cause ->
            if (cause != null) call.cancel()
        }
        try {
            call.execute().use { response ->
                if (response.code != 206) throw IOException("HTTP ${response.code} for range")
                val body = response.body ?: throw IOException("Empty range response")
                val length = body.contentLength()
                if (length >= 0 && length != expected) {
                    throw IOException("Unexpected range size $length, expected $expected")
                }
                RandomAccessFile(part, "rw").use { file ->
                    file.seek(start)
                    var written = 0L
                    body.byteStream().use { input ->
                        val buffer = ByteArray(64 * 1024)
                        while (true) {
                            currentCoroutineContext().ensureActive()
                            val count = input.read(buffer)
                            if (count < 0) break
                            if (written + count > expected) {
                                throw IOException("Range exceeds expected size")
                            }
                            file.write(buffer, 0, count)
                            written += count
                            onBytes(count.toLong())
                        }
                    }
                    if (written != expected) {
                        throw IOException("Range has $written bytes, expected $expected")
                    }
                }
            }
        } finally {
            cancellation.dispose()
        }
    }

    private suspend fun downloadStream(
        url: String,
        part: File,
        onProgress: (Long, Long) -> Unit,
    ) {
        part.delete()
        val request = Request.Builder()
            .url(url)
            .header("User-Agent", "Armbat/${BuildConfig.VERSION_NAME}")
            .header("Accept", "application/octet-stream")
            .header("Accept-Encoding", "identity")
            .build()
        val call = client.newCall(request)
        val cancellation = currentCoroutineContext().job.invokeOnCompletion { cause ->
            if (cause != null) call.cancel()
        }
        try {
            call.execute().use { response ->
                if (response.code != 200) throw IOException("HTTP ${response.code}")
                val body = response.body ?: throw IOException("Empty response")
                val total = body.contentLength().takeIf { it > 0L } ?: 0L
                var read = 0L
                onProgress(0L, total)
                body.byteStream().use { input ->
                    part.outputStream().buffered(64 * 1024).use { output ->
                        val buffer = ByteArray(64 * 1024)
                        while (true) {
                            currentCoroutineContext().ensureActive()
                            val count = input.read(buffer)
                            if (count < 0) break
                            output.write(buffer, 0, count)
                            read += count
                            onProgress(read, total)
                        }
                    }
                }
            }
        } finally {
            cancellation.dispose()
        }
    }

    private fun resolveFinalUrl(url: String): String {
        var current = url.toHttpUrlOrNull() ?: throw IOException("Invalid download URL")
        if (!current.scheme.equals("https", ignoreCase = true)) {
            throw IOException("Only HTTPS downloads are allowed")
        }
        for (attempt in 0 until 6) {
            val request = Request.Builder()
                .url(current)
                .header("User-Agent", "Armbat/${BuildConfig.VERSION_NAME}")
                .header("Accept", "application/octet-stream")
                .header("Accept-Encoding", "identity")
                .header("Range", "bytes=0-0")
                .build()
            client.newCall(request).execute().use { response ->
                val code = response.code
                if (code in 300..399) {
                    val location = response.header("Location")
                        ?: throw IOException("Missing redirect location for $url")
                    val next = current.resolve(location)
                        ?: throw IOException("Invalid redirect location for $url")
                    if (!next.scheme.equals("https", ignoreCase = true)) {
                        throw IOException("Only HTTPS downloads are allowed")
                    }
                    current = next
                } else {
                    if (code !in 200..299) throw IOException("HTTP $code for $url")
                    return current.toString()
                }
            }
        }
        throw IOException("Too many redirects for $url")
    }

    private fun chunks(total: Long): List<Chunk> {
        if (total <= 0L) return emptyList()
        val minChunks = (total - 1L) / MAX_CHUNK_BYTES + 1L
        val waves = (minChunks + WORKERS - 1L) / WORKERS
        val count = minOf(waves * WORKERS, total).toInt()
        val base = total / count
        val remainder = (total % count).toInt()
        val result = ArrayList<Chunk>(count)
        var position = 0L
        for (index in 0 until count) {
            val size = base + if (index < remainder) 1L else 0L
            val end = position + size
            result.add(Chunk(position, end))
            position = end
        }
        return result
    }

    private fun loadState(stateFile: File, chunks: Int, completed: MutableSet<Int>) {
        if (!stateFile.isFile) return
        try {
            val json = JSONObject(stateFile.readText())
            if (json.optString(STATE_LAYOUT_KEY) != STATE_LAYOUT) {
                completed.clear()
                stateFile.delete()
                return
            }
            val array = json.optJSONArray(STATE_COMPLETED_KEY) ?: return
            for (index in 0 until array.length()) {
                val chunk = array.optInt(index, -1)
                if (chunk in 0 until chunks) completed.add(chunk)
            }
        } catch (_: Exception) {
            completed.clear()
            stateFile.delete()
        }
    }

    private fun saveState(stateFile: File, completed: Set<Int>) {
        val array = JSONArray()
        completed.sorted().forEach { array.put(it) }
        val json = JSONObject()
            .put(STATE_LAYOUT_KEY, STATE_LAYOUT)
            .put(STATE_COMPLETED_KEY, array)
        val temp = File(stateFile.path + ".tmp")
        temp.writeText(json.toString())
        if (stateFile.exists() && !stateFile.delete()) {
            temp.delete()
            throw IOException("Cannot save download state")
        }
        if (!temp.renameTo(stateFile)) {
            temp.delete()
            throw IOException("Cannot save download state")
        }
    }
}
