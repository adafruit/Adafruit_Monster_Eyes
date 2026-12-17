/**
 * @file Eyes_FatFormat.h
 * @brief Create an empty FAT12/FAT16 volume on the asset flash. Internal.
 *
 * SdFat ships a formatter, but it refuses anything 6 MB or smaller -- and the
 * asset region here is 1 MB on a Pico and under 1 MB on some ESP32 partition
 * schemes. So this writes the handful of sectors a FAT volume needs itself.
 *
 * The layout is a "super floppy" (no partition table), which is what
 * CircuitPython makes and what SdFat, Windows, macOS and Linux all mount. The
 * cluster size follows FatFs' own rule of thumb, so the result looks like any
 * other small flash drive.
 *
 * Header-only and free of Arduino types on purpose: the device is any object
 * with writeSector(uint32_t, const uint8_t *), so the same code can be checked
 * on a desktop against a disk image and fsck.
 */

#ifndef _EYES_FAT_FORMAT_H_
#define _EYES_FAT_FORMAT_H_

#include <stdint.h>
#include <string.h>

/** @brief Geometry of a volume eyesFatLayout() settled on. */
struct EyesFatLayout {
  uint32_t totalSectors;     ///< Sectors in the volume
  uint32_t fatSectors;       ///< Sectors in ONE copy of the FAT
  uint32_t clusters;         ///< Data clusters
  uint8_t sectorsPerCluster; ///< Cluster size in 512-byte sectors
  uint8_t fatType;           ///< 12 or 16
};

// Fixed parts of the layout.
#define EYES_FAT_RESERVED 1       ///< Reserved sectors: just the boot sector
#define EYES_FAT_COPIES 2         ///< Two FATs, as every host expects
#define EYES_FAT_ROOT_ENTRIES 512 ///< Root directory entries
/** Sectors the root directory occupies: 32 bytes per entry. */
#define EYES_FAT_ROOT_SECTORS (EYES_FAT_ROOT_ENTRIES * 32 / 512)

// FAT12 and FAT16 are told apart ONLY by cluster count (4085 is the line).
// Some implementations round differently near the boundary, so stay clear of
// it by a margin rather than landing a volume that two hosts read differently.
/** Most clusters a FAT12 layout may have, clear of the 4085 boundary. */
#define EYES_FAT12_MAX_CLUSTERS (4085 - 16)
/** Fewest clusters a FAT16 layout may have, clear of the 4085 boundary. */
#define EYES_FAT16_MIN_CLUSTERS (4085 + 16)
/** Most clusters FAT16 can address. */
#define EYES_FAT16_MAX_CLUSTERS 65524

/**
 * @brief Work out FAT type, cluster size and FAT size for a volume.
 * @param sectors Volume size in 512-byte sectors.
 * @param out     Receives the layout.
 * @return false if no FAT12/16 layout fits (under ~40 KB, or over ~2 GB).
 */
static inline bool eyesFatLayout(uint32_t sectors, EyesFatLayout &out) {
  if (sectors < 80)
    return false;

  // FatFs' boundaries for FAT12/16, in units of 4096 sectors (2 MB): double
  // the cluster at each one. 1 MB stays at 512 bytes; 7 MB gets 1 KB.
  static const uint16_t bounds[] = {1, 4, 16, 64, 256, 512};
  uint32_t spc = 1;
  for (unsigned i = 0; i < sizeof(bounds) / sizeof(bounds[0]); i++) {
    if (sectors >= (uint32_t)bounds[i] * 4096UL)
      spc <<= 1;
  }

  const uint32_t overhead = EYES_FAT_RESERVED + EYES_FAT_ROOT_SECTORS;
  for (; spc <= 128; spc <<= 1) {
    for (uint8_t type = 12; type <= 16; type += 4) {
      // Size the FAT for the most clusters there could be, then count what is
      // actually left. Leaves at most a sector or two of FAT unused.
      const uint32_t upper = (sectors - overhead) / spc + 2;
      const uint32_t bytes = (type == 12) ? (upper * 3 + 1) / 2 : upper * 2;
      const uint32_t fat = (bytes + 511) / 512;
      if (sectors <= overhead + EYES_FAT_COPIES * fat)
        continue;
      const uint32_t clusters =
          (sectors - overhead - EYES_FAT_COPIES * fat) / spc;
      const bool ok =
          (type == 12) ? (clusters >= 16 && clusters <= EYES_FAT12_MAX_CLUSTERS)
                       : (clusters >= EYES_FAT16_MIN_CLUSTERS &&
                          clusters <= EYES_FAT16_MAX_CLUSTERS);
      if (ok) {
        out.totalSectors = sectors;
        out.fatSectors = fat;
        out.clusters = clusters;
        out.sectorsPerCluster = (uint8_t)spc;
        out.fatType = type;
        return true;
      }
    }
  }
  return false;
}

/** @brief Store a little-endian 16-bit value. */
static inline void eyesPut16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
}

/** @brief Store a little-endian 32-bit value. */
static inline void eyesPut32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16);
  p[3] = (uint8_t)(v >> 24);
}

/**
 * @brief Pad a volume label to the 11 upper-case characters FAT stores.
 * @param dst   Receives exactly 11 bytes, not terminated.
 * @param label Label text; longer than 11 is truncated.
 */
static inline void eyesFatLabel(uint8_t *dst, const char *label) {
  for (int i = 0; i < 11; i++) {
    char c = (label && *label) ? *label++ : ' ';
    if (c >= 'a' && c <= 'z')
      c = (char)(c - 'a' + 'A');
    dst[i] = (uint8_t)c;
  }
}

/**
 * @brief Write an empty FAT volume.
 *
 * Only the boot sector, both FATs and the root directory are written; the
 * data area is left as it is, since nothing points into it.
 *
 * The boot sector is written LAST. If power is lost part way through, sector
 * 0 still has no signature, so the next attempt sees blank flash and formats
 * again instead of mounting half a filesystem.
 *
 * @param dev     Anything with bool writeSector(uint32_t, const uint8_t *).
 * @param sectors Volume size in 512-byte sectors.
 * @param buf     512-byte scratch buffer.
 * @param label   Volume label, e.g. "EYES".
 * @param serial  Volume serial number; any value, ideally not constant.
 * @param layout  Optional; receives the geometry used.
 * @return false if the size is unusable or a write failed. The caller must
 *         still flush any write cache the device keeps.
 */
template <class Dev>
bool eyesFatFormat(Dev &dev, uint32_t sectors, uint8_t *buf, const char *label,
                   uint32_t serial, EyesFatLayout *layout = NULL) {
  EyesFatLayout L;
  if (!eyesFatLayout(sectors, L))
    return false;
  if (layout)
    *layout = L;

  const uint32_t fat0 = EYES_FAT_RESERVED;
  const uint32_t root = fat0 + EYES_FAT_COPIES * L.fatSectors;

  // 1. Both FATs: entries 0 and 1 are reserved (media byte, then all ones),
  //    everything else free.
  for (uint32_t copy = 0; copy < EYES_FAT_COPIES; copy++) {
    for (uint32_t s = 0; s < L.fatSectors; s++) {
      memset(buf, 0, 512);
      if (s == 0) {
        buf[0] = 0xF8;
        buf[1] = 0xFF;
        buf[2] = 0xFF;
        if (L.fatType == 16)
          buf[3] = 0xFF;
      }
      if (!dev.writeSector(fat0 + copy * L.fatSectors + s, buf))
        return false;
    }
  }

  // 2. Root directory, empty apart from the volume label entry. Windows and
  //    macOS show this entry rather than the copy in the boot sector.
  for (uint32_t s = 0; s < EYES_FAT_ROOT_SECTORS; s++) {
    memset(buf, 0, 512);
    if (s == 0) {
      eyesFatLabel(&buf[0], label);
      buf[11] = 0x08; // ATTR_VOLUME_ID
      // 2026-01-01 00:00 rather than zero, which is not a valid FAT date.
      eyesPut16(&buf[22], 0);
      eyesPut16(&buf[24], (uint16_t)(((2026 - 1980) << 9) | (1 << 5) | 1));
    }
    if (!dev.writeSector(root + s, buf))
      return false;
  }

  // 3. Boot sector, last.
  memset(buf, 0, 512);
  buf[0] = 0xEB; // Jump over the BPB, as hosts expect to see
  buf[1] = 0x3C;
  buf[2] = 0x90;
  memcpy(&buf[3], "MSDOS5.0", 8);
  eyesPut16(&buf[11], 512);
  buf[13] = L.sectorsPerCluster;
  eyesPut16(&buf[14], EYES_FAT_RESERVED);
  buf[16] = EYES_FAT_COPIES;
  eyesPut16(&buf[17], EYES_FAT_ROOT_ENTRIES);
  eyesPut16(&buf[19], (sectors < 65536) ? (uint16_t)sectors : 0);
  buf[21] = 0xF8; // Fixed disk
  eyesPut16(&buf[22], (uint16_t)L.fatSectors);
  eyesPut16(&buf[24], 63);  // Sectors per track: meaningless on flash
  eyesPut16(&buf[26], 255); // Heads: likewise
  eyesPut32(&buf[28], 0);   // No hidden sectors; no partition table
  eyesPut32(&buf[32], (sectors < 65536) ? 0 : sectors);
  buf[36] = 0x80; // Drive number
  buf[38] = 0x29; // Extended boot signature: the next three fields exist
  eyesPut32(&buf[39], serial);
  eyesFatLabel(&buf[43], label);
  memcpy(&buf[54], (L.fatType == 12) ? "FAT12   " : "FAT16   ", 8);
  buf[510] = 0x55;
  buf[511] = 0xAA;
  return dev.writeSector(0, buf);
}

/**
 * @brief Does a sector look like the start of a filesystem or partition
 *        table?
 *
 * Used to decide whether formatting is safe: only flash WITHOUT this
 * signature -- erased, or holding something that was never a FAT volume -- is
 * formatted automatically.
 *
 * @param sector0 First 512 bytes of the volume.
 * @return true if the 0x55AA boot signature is present.
 */
static inline bool eyesHasBootSignature(const uint8_t *sector0) {
  return (sector0[510] == 0x55) && (sector0[511] == 0xAA);
}

#endif // _EYES_FAT_FORMAT_H_
