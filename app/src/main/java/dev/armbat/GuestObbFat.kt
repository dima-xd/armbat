package dev.armbat

import java.io.File
import java.io.FileOutputStream
import java.io.IOException
import java.io.RandomAccessFile
import java.nio.charset.StandardCharsets

/** Extracts a read-only FAT32 OBB image into an ordinary directory tree. */
internal object ObbFat32 {
    private const val FAT_BAD = 0x0FFFFFF7L
    private const val FAT_END = 0x0FFFFFF8L
    private const val READ_CHUNK = 256 * 1024
    private const val RUN_CLUSTERS = 1024

    private data class Boot(
        val bytesPerSector: Int,
        val sectorsPerCluster: Int,
        val reservedSectors: Int,
        val fatCount: Int,
        val fatSectors: Long,
        val totalSectors: Long,
        val rootCluster: Long,
    )

    fun extract(source: File, target: File) {
        RandomAccessFile(source, "r").use { image ->
            val volumeOffset = findVolumeOffset(image)
            val sector = ByteArray(512)
            image.seek(volumeOffset)
            image.readFully(sector)
            val boot = bootFields(sector) ?: throw IOException("OBB is not a FAT32 image")
            Volume(image, volumeOffset, boot).extractRoot(target)
        }
    }

    private fun findVolumeOffset(image: RandomAccessFile): Long {
        val mbr = ByteArray(512)
        image.seek(0)
        image.readFully(mbr)
        if (bootFields(mbr) != null) {
            return 0L
        }
        val sector = ByteArray(512)
        for (index in 0 until 4) {
            val entry = 446 + index * 16
            val type = mbr[entry + 4].toInt() and 0xFF
            if (type != 0x0B && type != 0x0C) {
                continue
            }
            val offset = u32(mbr, entry + 8) * 512L
            if (offset <= 0L || offset + 512L > image.length()) {
                continue
            }
            image.seek(offset)
            image.readFully(sector)
            if (bootFields(sector) != null) {
                return offset
            }
        }
        throw IOException("OBB is not a FAT32 image")
    }

    private fun bootFields(sector: ByteArray): Boot? {
        if (u16(sector, 510) != 0xAA55) {
            return null
        }
        val bytesPerSector = u16(sector, 11)
        if (bytesPerSector !in setOf(512, 1024, 2048, 4096)) {
            return null
        }
        val sectorsPerCluster = sector[13].toInt() and 0xFF
        if (sectorsPerCluster == 0 || sectorsPerCluster and (sectorsPerCluster - 1) != 0) {
            return null
        }
        val reservedSectors = u16(sector, 14)
        val fatCount = sector[16].toInt() and 0xFF
        if (reservedSectors == 0 || fatCount == 0) {
            return null
        }
        if (u16(sector, 17) != 0 || u16(sector, 22) != 0) {
            return null
        }
        val fatSectors = u32(sector, 36)
        val totalSectors = u32(sector, 32).takeIf { it != 0L } ?: u16(sector, 19).toLong()
        val rootCluster = u32(sector, 44) and 0x0FFFFFFF
        if (fatSectors == 0L || totalSectors == 0L || rootCluster < 2) {
            return null
        }
        return Boot(
            bytesPerSector,
            sectorsPerCluster,
            reservedSectors,
            fatCount,
            fatSectors,
            totalSectors,
            rootCluster,
        )
    }

    private class Volume(
        private val image: RandomAccessFile,
        private val volumeOffset: Long,
        private val boot: Boot,
    ) {
        private val clusterSize = boot.bytesPerSector * boot.sectorsPerCluster
        private val fatStart = volumeOffset + boot.reservedSectors.toLong() * boot.bytesPerSector
        private val dataStart =
            fatStart + boot.fatCount.toLong() * boot.fatSectors * boot.bytesPerSector
        private val clusterCount: Long
        private val fat: ByteArray
        private val copyBuffer = ByteArray(minOf(READ_CHUNK, clusterSize))

        init {
            val dataSectors = boot.totalSectors -
                boot.reservedSectors.toLong() -
                boot.fatCount.toLong() * boot.fatSectors
            clusterCount = dataSectors / boot.sectorsPerCluster
            if (clusterCount <= 0L) {
                throw IOException("FAT32 volume has no data clusters")
            }
            val fatBytes = boot.fatSectors * boot.bytesPerSector
            if (fatBytes <= 0L || fatBytes > Int.MAX_VALUE) {
                throw IOException("FAT32 allocation table is too large")
            }
            fat = ByteArray(fatBytes.toInt())
            image.seek(fatStart)
            image.readFully(fat)
        }

        fun extractRoot(target: File) {
            if (!target.isDirectory && !target.mkdirs()) {
                throw IOException("cannot create OBB mount directory: $target")
            }
            extractDirectory(boot.rootCluster, target, HashSet())
        }

        private fun extractDirectory(start: Long, dir: File, ancestors: MutableSet<Long>) {
            if (!ancestors.add(start)) {
                throw IOException("FAT32 directory loop")
            }
            try {
                val buffer = ByteArray(clusterSize)
                val lfn = LinkedHashMap<Int, String>()
                var cluster = start
                var done = false
                var visited = 0L
                while (!done) {
                    readCluster(cluster, buffer)
                    visited++
                    if (visited > clusterCount) {
                        throw IOException("FAT32 directory chain is too long")
                    }
                    var offset = 0
                    while (offset + 32 <= clusterSize) {
                        val first = buffer[offset].toInt() and 0xFF
                        if (first == 0) {
                            done = true
                            break
                        }
                        val attributes = buffer[offset + 11].toInt() and 0xFF
                        if (first == 0xE5) {
                            lfn.clear()
                            offset += 32
                            continue
                        }
                        if (attributes and 0x3F == 0x0F) {
                            addLongName(buffer, offset, first, lfn)
                            offset += 32
                            continue
                        }
                        val longName = assembleLongName(lfn)
                        lfn.clear()
                        if (attributes and 0x08 != 0) {
                            offset += 32
                            continue
                        }
                        val shortName = shortName(buffer, offset)
                        val name = longName ?: shortName
                        val validName = name.isNotEmpty() && name != "." && name != ".." &&
                            !name.contains('/') && !name.contains('\u0000')
                        if (!validName) {
                            offset += 32
                            continue
                        }
                        val highCluster = u16(buffer, offset + 20).toLong()
                        val lowCluster = u16(buffer, offset + 26).toLong()
                        val firstCluster = ((highCluster shl 16) or lowCluster) and 0x0FFFFFFF
                        val fileSize = u32(buffer, offset + 28)
                        val child = File(dir, name)
                        if (attributes and 0x10 != 0) {
                            if (!child.isDirectory && !child.mkdirs()) {
                                throw IOException("cannot create OBB directory: $child")
                            }
                            if (firstCluster >= 2) {
                                extractDirectory(firstCluster, child, ancestors)
                            }
                        } else {
                            copyFile(firstCluster, fileSize, child)
                        }
                        offset += 32
                    }
                    if (done) {
                        break
                    }
                    val next = nextCluster(cluster)
                    if (next >= FAT_END) {
                        break
                    }
                    if (next < 2 || next == FAT_BAD) {
                        throw IOException("invalid FAT32 directory chain")
                    }
                    cluster = next
                }
            } finally {
                ancestors.remove(start)
            }
        }

        private fun copyFile(firstCluster: Long, size: Long, target: File) {
            FileOutputStream(target).use { output ->
                if (size == 0L) {
                    return
                }
                if (firstCluster < 2) {
                    throw IOException("FAT32 file has no clusters: $target")
                }
                var cluster = firstCluster
                var remaining = size
                while (remaining > 0L) {
                    var runClusters = 0
                    var current = cluster
                    var next = 0L
                    while (runClusters < RUN_CLUSTERS) {
                        validateCluster(current)
                        runClusters++
                        next = nextCluster(current)
                        if (next == current + 1 && next < FAT_END && next != FAT_BAD) {
                            current = next
                            continue
                        }
                        break
                    }
                    val runBytes = minOf(runClusters.toLong() * clusterSize, remaining)
                    image.seek(clusterOffset(cluster))
                    var left = runBytes
                    while (left > 0L) {
                        val count = minOf(left, copyBuffer.size.toLong()).toInt()
                        image.readFully(copyBuffer, 0, count)
                        output.write(copyBuffer, 0, count)
                        left -= count
                    }
                    remaining -= runBytes
                    if (remaining == 0L) {
                        break
                    }
                    if (next == FAT_BAD || next >= FAT_END) {
                        throw IOException("FAT32 file is shorter than its directory entry")
                    }
                    validateCluster(next)
                    cluster = next
                }
            }
        }

        private fun readCluster(cluster: Long, buffer: ByteArray) {
            validateCluster(cluster)
            image.seek(clusterOffset(cluster))
            image.readFully(buffer)
        }

        private fun validateCluster(cluster: Long) {
            if (cluster < 2 || cluster > clusterCount + 1) {
                throw IOException("FAT32 cluster out of range: $cluster")
            }
        }

        private fun nextCluster(cluster: Long): Long {
            validateCluster(cluster)
            val offset = cluster * 4
            if (offset + 4 > fat.size) {
                throw IOException("FAT32 allocation table is truncated")
            }
            return u32(fat, offset.toInt()) and 0x0FFFFFFF
        }

        private fun clusterOffset(cluster: Long): Long =
            dataStart + (cluster - 2) * clusterSize
    }

    private fun addLongName(
        buffer: ByteArray,
        offset: Int,
        first: Int,
        lfn: MutableMap<Int, String>,
    ) {
        val order = first and 0x1F
        if (order == 0) {
            return
        }
        if (first and 0x40 != 0) {
            lfn.clear()
        }
        val chars = StringBuilder(13)
        for (index in 0 until 5) {
            chars.append(u16(buffer, offset + 1 + index * 2).toChar())
        }
        for (index in 0 until 6) {
            chars.append(u16(buffer, offset + 14 + index * 2).toChar())
        }
        for (index in 0 until 2) {
            chars.append(u16(buffer, offset + 28 + index * 2).toChar())
        }
        lfn[order] = chars.toString()
    }

    private fun assembleLongName(lfn: Map<Int, String>): String? {
        if (lfn.isEmpty()) {
            return null
        }
        val last = lfn.keys.maxOrNull() ?: return null
        val name = StringBuilder()
        for (order in 1..last) {
            name.append(lfn[order] ?: return null)
        }
        var end = name.length
        while (end > 0 && (name[end - 1] == '\u0000' || name[end - 1] == '\uFFFF')) {
            end--
        }
        return name.substring(0, end)
    }

    private fun shortName(buffer: ByteArray, offset: Int): String {
        val raw = buffer.copyOfRange(offset, offset + 11)
        if (raw[0] == 0x05.toByte()) {
            raw[0] = 0xE5.toByte()
        }
        var base = String(raw, 0, 8, StandardCharsets.ISO_8859_1).trimEnd(' ', '\u0000')
        var extension = String(raw, 8, 3, StandardCharsets.ISO_8859_1).trimEnd(' ', '\u0000')
        val flags = buffer[offset + 12].toInt()
        if (flags and 0x08 != 0) {
            base = base.lowercase()
        }
        if (flags and 0x10 != 0) {
            extension = extension.lowercase()
        }
        return if (extension.isEmpty()) base else "$base.$extension"
    }

    private fun u16(bytes: ByteArray, offset: Int): Int =
        (bytes[offset].toInt() and 0xFF) or ((bytes[offset + 1].toInt() and 0xFF) shl 8)

    private fun u32(bytes: ByteArray, offset: Int): Long =
        (bytes[offset].toLong() and 0xFF) or
            ((bytes[offset + 1].toLong() and 0xFF) shl 8) or
            ((bytes[offset + 2].toLong() and 0xFF) shl 16) or
            ((bytes[offset + 3].toLong() and 0xFF) shl 24)
}
