/**
 * @file Eyes_Assets.cpp
 * @brief Everything that touches the EYES drive, including drive mode, where
 *        it is offered over USB.
 *
 * Sections, in order:
 *   1. BMP loading  -- streaming, 1-bit eyelids and 24-bit textures
 *   2. Storage      -- FatFS mount, first-time format, and USB drive mode
 *   3. Config       -- config.eye JSON
 *   4. Media        -- ties files to the renderer, with solid-colour fallback
 *
 * This is the ONLY translation unit that sees Adafruit_SPIFlash, SdFat,
 * TinyUSB or ArduinoJson, which keeps those four libraries' headers away from
 * the file holding the hot render loop. The flash, volume and MSC objects are
 * file-static rather than class members for the same reason: the public header
 * would otherwise need SdFat's types.
 *
 * Every asset is optional. A missing texture becomes a 1x1 solid colour, which
 * the renderer samples correctly and which still yields a properly sized,
 * dilating pupil; a missing eyelid leaves the sweep tables at their init
 * values, which reads as no eyelid.
 *
 * @note Requires ArduinoJson 7.x (JsonDocument). On 6.x the declaration in
 *       loadConfig() becomes StaticJsonDocument<2048>.
 */

#define ARDUINOJSON_ENABLE_COMMENTS 1 ///< Allow // comments inside config.eye

#include "Adafruit_Monster_Eyes.h"
#include "Eyes_FatFormat.h"
#include "SdFat_Adafruit_Fork.h"
#include <Adafruit_SPIFlash.h>
#include <Adafruit_TinyUSB.h>
#include <ArduinoJson.h>

// USB drive mode needs TinyUSB's DEVICE stack with the MSC class
#if CFG_TUD_ENABLED && CFG_TUD_MSC
#define EYES_HAS_DRIVE_MODE 1 ///< TinyUSB device stack: drive mode built
#else
#define EYES_HAS_DRIVE_MODE 0 ///< No device stack: drive mode compiled out
#endif
#include <SPI.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

// ---------------------------------------------------------------------------
//  WHICH FLASH REGION HOLDS THE FILESYSTEM
// ---------------------------------------------------------------------------
//
// Adapted from Adafruit's flash_config.h.

#if defined(ARDUINO_ARCH_RP2040) // Also RP2350 under arduino-pico
// The RP2 QSPI flash holds both the program and the filesystem, and the two
// schemes place the filesystem differently:
//
//   Adafruit_FlashTransport_RP2040       the partition set by
//                                        Tools > Flash Size (END of flash)
//   Adafruit_FlashTransport_RP2040_CPY   CircuitPython's layout
//                                        (start 1 MB, size = total - 1 MB)
//
// CPY is the default. CircuitPython is no longer needed to create the drive --
// drive mode formats it -- but keeping the same region means a board that was
// set up the old way keeps its files. With it, set Tools > Flash Size to an
// "FS 0MB" option so the core does not also claim the end of flash and
// overlap. Keep the sketch under 1 MB so it cannot collide with the start;
// drive mode refuses to format if it would.
#ifndef MONSTER_EYES_CIRCUITPY_PARTITION
/** Use the CircuitPython flash layout rather than the core FS. */
#define MONSTER_EYES_CIRCUITPY_PARTITION 1
#endif
// The transport keeps its default of pausing the other core during flash
// writes. Writes only ever happen before the display starts -- formatting a
// new drive, or in drive mode -- when that core is still in arduino-pico's
// setup1() wait and pauses safely. Writing while PicoDVI ran proved
// unrecoverable, which is why the two modes are kept apart (see STORAGE).
#if MONSTER_EYES_CIRCUITPY_PARTITION
static Adafruit_FlashTransport_RP2040_CPY flashTransport;
#else
static Adafruit_FlashTransport_RP2040 flashTransport;
#endif

#include <hardware/regs/addressmap.h> // XIP_BASE

// End of the program image, from the linker script. Weak, so a core whose
// linker script spells it differently builds anyway and simply skips the
// check below rather than failing to link.
extern uint8_t __flash_binary_end __attribute__((weak));
#if !MONSTER_EYES_CIRCUITPY_PARTITION
extern uint8_t _FS_start; // Start of the Tools > Flash Size filesystem
#endif

/**
 * @brief Has the sketch grown into the flash region the drive lives in?
 *
 * The CircuitPython layout starts the drive at a fixed 1 MB, so a large
 * enough sketch overlaps it. Reading is then merely confusing; FORMATTING
 * would overwrite the running program.
 *
 * @param sketchKB Receives the sketch size in KB.
 * @param driveKB  Receives the drive's start offset in KB.
 * @return true if they overlap.
 */
static bool sketchOverlapsDrive(uint32_t *sketchKB, uint32_t *driveKB) {
#if MONSTER_EYES_CIRCUITPY_PARTITION
  const uint32_t driveStart =
      XIP_BASE + Adafruit_FlashTransport_RP2040::CPY_START_ADDR;
#else
  const uint32_t driveStart = (uint32_t)(uintptr_t)&_FS_start;
#endif
  const uint32_t sketchEnd = (uint32_t)(uintptr_t)&__flash_binary_end;
  *sketchKB = (sketchEnd > XIP_BASE) ? (sketchEnd - XIP_BASE + 1023) / 1024 : 0;
  *driveKB = (driveStart - XIP_BASE) / 1024;
  if (sketchEnd == 0) // Symbol absent: cannot tell, assume fine
    return false;
  return sketchEnd > driveStart;
}

#elif defined(ARDUINO_ARCH_ESP32)
// The ESP32 keeps its filesystem in a FAT partition of the same flash as the
// program. This transport locates it by parsing the partition table, so
// Tools > Partition Scheme MUST include a FATFS partition -- for example
// "Default 4MB with ffat". Without one, flash.begin() fails and the eye falls
// back to built-in defaults (a solid-colour eye), which is the symptom to look
// for.
static Adafruit_FlashTransport_ESP32 flashTransport;

#elif defined(EXTERNAL_FLASH_USE_QSPI)
static Adafruit_FlashTransport_QSPI flashTransport;

#elif defined(EXTERNAL_FLASH_USE_SPI)
static Adafruit_FlashTransport_SPI flashTransport(EXTERNAL_FLASH_USE_CS,
                                                  EXTERNAL_FLASH_USE_SPI);
#else
#error "No flash transport for this board -- add a branch to Eyes_Assets.cpp"
#endif

#if !defined(ARDUINO_ARCH_RP2040)
/** @brief Only the RP2 shares its drive region with the program image. */
static bool sketchOverlapsDrive(uint32_t *sketchKB, uint32_t *driveKB) {
  *sketchKB = *driveKB = 0;
  return false;
}
#endif

static Adafruit_SPIFlash flash(&flashTransport); ///< Flash chip driver
static FatVolume fatfs;        ///< FAT volume holding config.eye and bitmaps
static bool fsMounted = false; ///< Is the volume currently readable?
static bool flashUp = false;   ///< flash.begin() has succeeded

// ===========================================================================
//  1. BMP LOADING
// ===========================================================================

// Angular resolution past 512 is wasted: the renderer indexes as
// (angle * width / 1024) with angle 0-1023, and distance is 0-127.
#define TEX_MAX_W 512 ///< Widest texture the renderer can address
#define TEX_MAX_H 128 ///< Tallest texture the renderer can address

/** @brief Header fields the BMP loaders need from a bitmap. */
struct BmpInfo {
  int32_t width;       ///< Image width in pixels
  int32_t height;      ///< Image height, always positive; see #topDown
  uint16_t bpp;        ///< Bits per pixel; only 1 and 24 are supported
  uint32_t dataOffset; ///< Byte offset of the first pixel row
  uint32_t rowSize;    ///< Bytes per row, padded to a 4-byte boundary
  bool topDown;        ///< true if rows are stored first-to-last
  uint8_t whiteIndex;  ///< 1-bit only: the lighter of the two palette entries
};

static uint16_t rd16(const uint8_t *p) { return p[0] | (p[1] << 8); }
static uint32_t rd32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static bool bmpReadHeader(BmpReader &r, BmpInfo &info) {
  uint8_t hdr[54];
  if (!r.seek(0))
    return false;
  if (r.read(hdr, sizeof(hdr)) != sizeof(hdr))
    return false;
  if ((hdr[0] != 'B') || (hdr[1] != 'M'))
    return false;

  info.dataOffset = rd32(&hdr[10]);
  const uint32_t dibSize = rd32(&hdr[14]);
  const int32_t w = (int32_t)rd32(&hdr[18]);
  const int32_t h = (int32_t)rd32(&hdr[22]);
  info.bpp = rd16(&hdr[28]);
  const uint32_t compression = rd32(&hdr[30]);

  if (dibSize < 40)
    return false; // BITMAPINFOHEADER+
  if (compression != 0)
    return false; // BI_RGB only
  if ((info.bpp != 1) && (info.bpp != 24))
    return false;
  if (w <= 0)
    return false;

  info.topDown = (h < 0); // Negative height means top-down rows
  info.height = info.topDown ? -h : h;
  info.width = w;
  if (info.height <= 0)
    return false;

  info.rowSize = (((uint32_t)w * info.bpp + 31) / 32) * 4; // 4-byte padded

  info.whiteIndex = 1;
  if (info.bpp == 1) {
    uint8_t pal[8]; // 2 entries, each B,G,R,reserved
    if (!r.seek(14 + dibSize))
      return false;
    if (r.read(pal, sizeof(pal)) != sizeof(pal))
      return false;
    const int lum0 = pal[0] + pal[1] + pal[2];
    const int lum1 = pal[4] + pal[5] + pal[6];
    info.whiteIndex = (lum1 > lum0) ? 1 : 0;
  }
  return true;
}

// Mirrors loadEyelid() in M4_Eyes' file.cpp: per column, find the topmost and
// bottommost lit pixel, then flip into render space where +Y is up. Unlike the
// original, which centred and CLIPPED against a fixed 240px screen, this
// scales proportionally so any source size fits any eye size.
static bool bmpLoadEyelid(BmpReader &r, uint8_t *openTable,
                          uint8_t *closedTable, int size, bool isUpper) {
  BmpInfo info;
  if (!bmpReadHeader(r, info))
    return false;
  if (info.bpp != 1)
    return false;
  if (info.height < 2)
    return false;

  const uint8_t init = isUpper ? (uint8_t)(size - 1) : 0;
  memset(openTable, init, size);
  memset(closedTable, init, size);

  uint16_t *minRow = (uint16_t *)malloc((size_t)size * 2 * sizeof(uint16_t));
  if (!minRow)
    return false;
  uint16_t *maxRow = &minRow[size];
  for (int i = 0; i < size; i++) {
    minRow[i] = 0xFFFF;
    maxRow[i] = 0;
  }

  uint8_t *row = (uint8_t *)malloc(info.rowSize);
  if (!row) {
    free(minRow);
    return false;
  }

  bool ok = true;
  for (int32_t fileRow = 0; fileRow < info.height; fileRow++) {
    if (!r.seek(info.dataOffset + (uint32_t)fileRow * info.rowSize) ||
        (r.read(row, info.rowSize) != info.rowSize)) {
      ok = false;
      break;
    }

    // Bottom-up is the BMP default: file row 0 is the image's last row.
    const int32_t imageRow =
        info.topDown ? fileRow : (info.height - 1 - fileRow);

    for (int32_t sx = 0; sx < info.width; sx++) {
      const uint8_t bit = (row[sx >> 3] >> (7 - (sx & 7))) & 1;
      if (bit != info.whiteIndex)
        continue;
      int dx = (int)((int64_t)sx * size / info.width);
      if (dx < 0)
        dx = 0;
      else if (dx >= size)
        dx = size - 1;
      if ((uint16_t)imageRow < minRow[dx])
        minRow[dx] = (uint16_t)imageRow;
      if ((uint16_t)imageRow > maxRow[dx])
        maxRow[dx] = (uint16_t)imageRow;
    }
  }
  free(row);

  if (ok) {
    for (int dx = 0; dx < size; dx++) {
      if (minRow[dx] == 0xFFFF)
        continue; // No data; keep the init value
      int my = (int)((int64_t)minRow[dx] * (size - 1) / (info.height - 1));
      int My = (int)((int64_t)maxRow[dx] * (size - 1) / (info.height - 1));
      if (my < 0)
        my = 0;
      else if (my > size - 1)
        my = size - 1;
      if (My < 0)
        My = 0;
      else if (My > size - 1)
        My = size - 1;
      if (isUpper) {
        openTable[dx] = (uint8_t)(size - 1 - my);
        closedTable[dx] = (uint8_t)(size - 1 - My);
      } else {
        closedTable[dx] = (uint8_t)(size - 1 - my);
        openTable[dx] = (uint8_t)(size - 1 - My);
      }
    }
  }
  free(minRow);
  return ok;
}

// Oversized images lose resolution rather than being rejected, so any source
// works on any board.
static bool bmpLoadTexture(BmpReader &r, uint16_t **data, uint16_t *width,
                           uint16_t *height, uint32_t maxBytes) {
  BmpInfo info;
  if (!bmpReadHeader(r, info))
    return false;
  if (info.bpp != 24)
    return false;

  // Start at the source size capped to what the renderer can address, then
  // shrink the longer dimension until it fits the budget.
  int dw = (int)info.width < TEX_MAX_W ? (int)info.width : TEX_MAX_W;
  int dh = (int)info.height < TEX_MAX_H ? (int)info.height : TEX_MAX_H;
  while (((uint32_t)dw * dh * 2 > maxBytes) && ((dw > 8) || (dh > 4))) {
    if ((dw * (int)info.height) > (dh * (int)info.width)) {
      if (dw > 8)
        dw--;
      else
        dh--;
    } else {
      if (dh > 4)
        dh--;
      else
        dw--;
    }
  }
  if ((uint32_t)dw * dh * 2 > maxBytes)
    return false;

  uint16_t *dst = (uint16_t *)eyesMalloc((size_t)dw * dh * 2);
  if (!dst)
    return false;
  uint8_t *row = (uint8_t *)malloc(info.rowSize);
  if (!row) {
    free(dst);
    return false;
  }

  bool ok = true;
  for (int dy = 0; dy < dh; dy++) {
    const int32_t imageRow = (int32_t)((int64_t)dy * info.height / dh);
    const int32_t fileRow =
        info.topDown ? imageRow : (info.height - 1 - imageRow);
    if (!r.seek(info.dataOffset + (uint32_t)fileRow * info.rowSize) ||
        (r.read(row, info.rowSize) != info.rowSize)) {
      ok = false;
      break;
    }

    uint16_t *out = &dst[(size_t)dy * dw];
    for (int dx = 0; dx < dw; dx++) {
      const int32_t sx = (int32_t)((int64_t)dx * info.width / dw);
      const uint8_t *p = &row[(size_t)sx * 3]; // Stored B, G, R
      *out++ =
          (uint16_t)(((p[2] & 0xF8) << 8) | ((p[1] & 0xFC) << 3) | (p[0] >> 3));
    }
  }
  free(row);
  if (!ok) {
    free(dst);
    return false;
  }

  *data = dst;
  *width = (uint16_t)dw;
  *height = (uint16_t)dh;
  return true;
}

// Adapter so the BMP loaders can read an SdFat File32. Note seekSet() rather
// than seek(), and read() returns a signed count (-1 on error).
/** @brief Adapts an SdFat File32 to the BmpReader interface. */
class FileBmpReader : public BmpReader {
  File32 f; ///< Open file, or a closed handle if the path did not exist

public:
  /**
   * @brief Open a file on the mounted volume.
   * @param path Absolute path on the asset filesystem.
   */
  explicit FileBmpReader(const char *path) {
    if (fsMounted)
      f = fatfs.open(path, FILE_READ);
  }
  ~FileBmpReader() {
    if (f)
      f.close();
  }
  /** @brief Did the file open? @return true if open and readable. */
  bool ok() const { return (bool)f; }
  bool seek(uint32_t pos) override { return f && f.seekSet(pos); }
  size_t read(void *buf, size_t len) override {
    if (!f)
      return 0;
    const int n = f.read(buf, len);
    return (n < 0) ? 0 : (size_t)n;
  }
};

// ===========================================================================
//  2. STORAGE
// ===========================================================================
//
// The board runs in one of two modes, chosen at boot and never mixed:
//
//   DRIVE MODE  Plugged into a computer: the EYES drive is offered over USB
//               and the display is never started. Ejecting the drive
//               restarts the board into eye mode, still plugged in.
//   EYE MODE    Otherwise: the display runs and the flash is only ever READ.
//
// Earlier versions let the computer write while the display ran. Every flash
// write stalls instruction fetch on RP2, and with PicoDVI's video on the other
// core that proved unrecoverable however it was handled. Keeping the two apart
// removes the problem instead of managing it: in eye mode nothing writes, in
// drive mode the sketch never touches the flash, so nothing here needs a lock.

#if EYES_HAS_DRIVE_MODE
static Adafruit_USBD_MSC usb_msc;
static volatile uint32_t mscWrites = 0;       ///< Bumped on every host write
static volatile uint32_t lastWriteMillis = 0; ///< millis() of the latest write

// TinyUSB calls these from an interrupt on RP2 and from its own task on
// ESP32. In drive mode the sketch never touches the flash itself, so they
// have it to themselves. Block I/O only.
static int32_t mscReadCb(uint32_t lba, void *buffer, uint32_t bufsize) {
  return flash.readBlocks(lba, (uint8_t *)buffer, bufsize / 512)
             ? (int32_t)bufsize
             : -1;
}

static int32_t mscWriteCb(uint32_t lba, uint8_t *buffer, uint32_t bufsize) {
  const bool ok = flash.writeBlocks(lba, buffer, bufsize / 512);
  lastWriteMillis = millis();
  mscWrites = mscWrites + 1;
  return ok ? (int32_t)bufsize : -1;
}

// TinyUSB runs this after every write command, so the flash cache never holds
// anything the computer has been told is written, and leaving drive mode
// needs no flush of its own.
static void mscFlushCb(void) {
  flash.syncBlocks();
  lastWriteMillis = millis();
}

/** @brief Offer the flash to the computer as a USB drive. */
static void exportDrive(void) {
  usb_msc.setID("Adafruit", "Eye Assets", "1.0");
  usb_msc.setCapacity(flash.size() / 512, 512);
  usb_msc.setReadWriteCallback(mscReadCb, mscWriteCb, mscFlushCb);
  usb_msc.setUnitReady(true);
  usb_msc.begin();

  // USB is normally up before setup() runs, and a class added after the
  // computer has enumerated the board is not seen until it enumerates again.
  if (TinyUSBDevice.mounted()) {
    TinyUSBDevice.detach();
    delay(10);
    TinyUSBDevice.attach();
  }
}
#endif // EYES_HAS_DRIVE_MODE

// ---------------------------------------------------------------------------
//  First-time format
// ---------------------------------------------------------------------------
//
// A new board's flash is blank, so there is no drive until something makes
// one. That used to be CircuitPython; now the library does it, at boot and
// before the display starts. The rule for WHEN is narrow: only if sector 0
// has no boot signature -- erased flash, or bytes that were never a
// filesystem. There is nothing on such flash to lose.
//
// A volume WITH a signature that will not mount is left alone and offered to
// the computer as-is. It may still hold someone's files, and the computer is
// better placed to repair it than we are to guess.

/** Label given to a drive this library formats. */
#ifndef MONSTER_EYES_DRIVE_LABEL
#define MONSTER_EYES_DRIVE_LABEL "EYES"
#endif

/** @brief What the first sector of the drive says about it. */
enum DriveState {
  DRIVE_UNREADABLE, ///< The flash itself could not be read
  DRIVE_BLANK,      ///< No boot signature: safe to format
  DRIVE_DAMAGED,    ///< Has a signature but does not mount: leave it alone
};

/** @brief Classify a drive that failed to mount. @return Its state. */
static DriveState unmountedDriveState(void) {
  uint8_t sector0[512];
  if (!flash.readBlocks(0, sector0, 1))
    return DRIVE_UNREADABLE;
  return eyesHasBootSignature(sector0) ? DRIVE_DAMAGED : DRIVE_BLANK;
}

#if EYES_HAS_DRIVE_MODE // Nothing formats without a USB drive to offer
/** @brief Adapts the flash driver to the formatter's one-method interface. */
struct FlashSectorWriter {
  /**
   * @brief Write one 512-byte sector through the flash cache.
   * @param s Sector number within the drive.
   * @param b Sector contents.
   * @return true on success.
   */
  bool writeSector(uint32_t s, const uint8_t *b) {
    // Cast: older SPIFlash releases take a non-const buffer.
    return flash.writeBlocks(s, (uint8_t *)b, 1);
  }
};

/** @brief Create an empty file, for the macOS markers below. */
static void touch(const char *path) {
  File32 f = fatfs.open(path, O_WRONLY | O_CREAT | O_TRUNC);
  if (f)
    f.close();
}

/**
 * @brief Leave a note on a freshly made drive, so it explains itself, and
 *        ask macOS not to fill it with indexing files.
 *
 * Written through SdFat, so it doubles as a check that what was just
 * formatted is readable and writable by the same code that loads the eyes.
 */
static void writeStarterFiles(void) {
  File32 f = fatfs.open("/README.txt", O_WRONLY | O_CREAT | O_TRUNC);
  if (f) {
    // CRLF so it reads properly in Notepad as well.
    static const char text[] =
        "This is the " MONSTER_EYES_DRIVE_LABEL
        " drive for Adafruit Monster Eyes.\r\n\r\n"
        "Copy config.eye here, along with the folders of textures and\r\n"
        "eyelid bitmaps it refers to. Paths inside config.eye start from\r\n"
        "the top of this drive, for example \"/hazel/iris.bmp\".\r\n\r\n"
        "When the files have finished copying, EJECT this drive. The\r\n"
        "board restarts and shows the eye, even while still plugged in.\r\n\r\n"
        "To change the files later, unplug the board and plug it back in\r\n"
        "(or press reset). Plugged into a computer, it always starts as\r\n"
        "this drive; on a battery or wall adapter it shows the eye.\r\n";
    f.write((const uint8_t *)text, sizeof(text) - 1);
    f.close();
  }
  // The same three markers CircuitPython writes. Without them macOS starts
  // Spotlight indexing and an event log on the drive.
  touch("/.metadata_never_index");
  touch("/.Trashes");
  fatfs.mkdir("/.fseventsd");
  touch("/.fseventsd/no_log");
}

/**
 * @brief Create an empty EYES drive and mount it.
 *
 * Callers have already established that the drive is blank; this checks only
 * what could make formatting itself unsafe. Runs at boot, before the display.
 *
 * @return true if the drive is now mounted.
 */
static bool formatDrive(void) {
  uint32_t sketchKB, driveKB;
  if (sketchOverlapsDrive(&sketchKB, &driveKB)) {
    EYES_ERR("Not formatting: the sketch (%lu KB) runs into the drive, which "
             "starts at %lu KB. Formatting would overwrite the program.\n",
             (unsigned long)sketchKB, (unsigned long)driveKB);
    return false;
  }

  const uint32_t sectors = flash.size() / 512;
  EYES_DBG("No filesystem yet; creating the " MONSTER_EYES_DRIVE_LABEL
           " drive (%lu KB)\n",
           (unsigned long)(sectors / 2));

  FlashSectorWriter dev;
  uint8_t buf[512];
  EyesFatLayout layout;
  // The serial number only needs to differ between boards, so a host that
  // has seen one EYES drive does not mistake the next for it.
  const uint32_t serial = micros() ^ (flash.getJEDECID() << 8);
  const bool ok = eyesFatFormat(dev, sectors, buf, MONSTER_EYES_DRIVE_LABEL,
                                serial, &layout);
  // Flush the flash cache whether or not it worked, so nothing half-written
  // is left sitting in RAM.
  flash.syncBlocks();
  if (!ok) {
    EYES_ERR("Formatting the drive failed.\n");
    return false;
  }
  EYES_DBG("  FAT%u, %lu clusters of %u bytes\n", (unsigned)layout.fatType,
           (unsigned long)layout.clusters,
           (unsigned)layout.sectorsPerCluster * 512u);

  if (!fatfs.begin(&flash)) {
    EYES_ERR("Formatted, but the new drive will not mount.\n");
    return false;
  }
  writeStarterFiles();
  flash.syncBlocks();
  return true;
}
#endif // EYES_HAS_DRIVE_MODE

#if !EYES_HAS_DRIVE_MODE
/** Printed wherever the advice would otherwise be "open the drive". */
#define EYES_NO_STACK_HINT                                                     \
  "This build has no USB drive: it needs the TinyUSB device stack. Choose "    \
  "Tools > USB Stack > Adafruit TinyUSB (RP2040/RP2350), or Tools > USB "      \
  "Mode > USB-OTG (TinyUSB) (ESP32-S2/S3).\n"
#endif

bool Adafruit_Monster_Eyes::storageBegin(void) {
  if (!flash.begin()) {
    EYES_ERR("Flash chip init failed.\n");
#if defined(ARDUINO_ARCH_ESP32)
    EYES_ERR("Check Tools > Partition Scheme includes a FAT partition.\n");
#endif
    flashUp = false;
    fsMounted = false;
    return false;
  }
  flashUp = true;
  EYES_DBG("Flash JEDEC ID 0x%06lX, %lu bytes\n",
           (unsigned long)flash.getJEDECID(), (unsigned long)flash.size());

  uint32_t sketchKB, driveKB;
  if (sketchOverlapsDrive(&sketchKB, &driveKB)) {
    EYES_ERR("The sketch (%lu KB) runs into the eye drive, which starts at "
             "%lu KB. Eye files there may be damaged.\n",
             (unsigned long)sketchKB, (unsigned long)driveKB);
  }

  if (fatfs.begin(&flash)) {
    fsMounted = true;
    return true;
  }
  fsMounted = false;

  const DriveState state = unmountedDriveState();
#if EYES_HAS_DRIVE_MODE
  if ((state == DRIVE_BLANK) && _driveModeEnabled) {
    // A new board. Nothing on the flash to lose, and the display has not
    // started yet, so make the drive now.
    fsMounted = formatDrive();
    return fsMounted;
  }
#endif
  if (state == DRIVE_DAMAGED) {
    EYES_ERR(
        "The eye drive holds a filesystem this library cannot read. "
        "Reformat it from your computer as FAT, named " MONSTER_EYES_DRIVE_LABEL
        ".\n");
  } else {
    EYES_ERR("No " MONSTER_EYES_DRIVE_LABEL " drive on this board yet.\n");
  }
#if !EYES_HAS_DRIVE_MODE
  EYES_ERR(EYES_NO_STACK_HINT);
#endif
  return false;
}

void Adafruit_Monster_Eyes::storageEnd(void) { fsMounted = false; }

bool Adafruit_Monster_Eyes::storageMounted(void) const { return fsMounted; }

// ---------------------------------------------------------------------------
//  Choosing the mode
// ---------------------------------------------------------------------------
//
// The USB cable decides. At power-up the board waits briefly to see whether a
// COMPUTER answers on USB -- a battery or wall adapter never does:
//
//   computer   -> drive mode. Copy files, then eject the drive: the board
//                 restarts and shows the eye, still plugged in.
//   no answer  -> eye mode.
//
// No button is read, ever. Holding BOOT at reset starts the bootloader on
// every chip here, and on a Pico even READING it stops PicoDVI's video.
//
// Eject restarts the board, and a note that survives the restart says "show
// the eye this time" -- otherwise it would come straight back up as the
// drive, since the computer is still there. The note is used once, so the
// next reset or replug opens the drive again.

#if defined(ARDUINO_ARCH_RP2040)
#include <hardware/structs/watchdog.h>
// Watchdog scratch registers survive the watchdog reboot that rp2040.reboot()
// performs. The SDK uses 4-7 for its own reboot handling; 0 is free.
#define RESTART_NOTE (watchdog_hw->scratch[0])
#elif defined(ARDUINO_ARCH_ESP32)
#include <esp_attr.h>
RTC_NOINIT_ATTR static uint32_t restartNoteStore; ///< Survives esp_restart()
#define RESTART_NOTE restartNoteStore
#endif
#define NOTE_SHOW_EYE 0x45594553UL ///< "EYES": skip the drive this once

static int8_t showEyeNote = -1; ///< -1 not yet read, else 0 or 1

/** @brief Was the last restart an eject, asking for the eye? Reads and
 *  clears the note once. */
static bool takeShowEyeNote(void) {
  if (showEyeNote < 0) {
    showEyeNote = (RESTART_NOTE == NOTE_SHOW_EYE) ? 1 : 0;
    RESTART_NOTE = 0;
  }
  return showEyeNote == 1;
}

#if EYES_HAS_DRIVE_MODE
static volatile bool ejected = false; ///< The computer ejected the drive

// TinyUSB calls this for SCSI START STOP UNIT, which is what "Eject" sends
// on Windows, macOS and Linux desktops. By then the computer has finished
// writing; the restart itself happens on the main loop.
static bool mscStartStopCb(uint8_t power_condition, bool start,
                           bool load_eject) {
  (void)power_condition;
  if (load_eject && !start)
    ejected = true;
  return true;
}

/**
 * @brief Is a computer on the other end of the USB cable?
 *
 * USB starts before setup(), so by the time this runs the computer has
 * usually finished enumerating the board already. Otherwise wait, up to
 * MONSTER_EYES_USB_WAIT_MS after power-up.
 */
static bool computerAttached(void) {
  while (!TinyUSBDevice.mounted()) {
    if (millis() >= MONSTER_EYES_USB_WAIT_MS)
      return false;
    delay(10);
  }
  return true;
}
#endif // EYES_HAS_DRIVE_MODE

bool Adafruit_Monster_Eyes::driveModeRequested(void) {
#if EYES_HAS_DRIVE_MODE
  if (!_driveModeEnabled || !_storageEnabled)
    return false;
  if (takeShowEyeNote()) {
    EYES_DBG("[usb] restarted after eject: showing the eye\n");
    return false;
  }
  const uint32_t t0 = millis();
  if (computerAttached()) {
    EYES_DBG("[usb] computer answered at %lu ms: opening "
             "the " MONSTER_EYES_DRIVE_LABEL " drive\n",
             (unsigned long)millis());
    return true;
  }
  EYES_DBG("[usb] no computer after %lu ms: showing the eye\n",
           (unsigned long)(millis() - t0));
  return false;
#else
  return false;
#endif
}

void Adafruit_Monster_Eyes::runDriveMode(void) {
#if !EYES_HAS_DRIVE_MODE
  EYES_ERR(EYES_NO_STACK_HINT);
  return;
#else
  // Failures here return rather than halt, so the eye still starts and
  // begin() reports the problem the usual way.
  if (!flashUp) {
    if (!flash.begin()) {
      EYES_ERR("Flash chip init failed; cannot offer the drive.\n");
#if defined(ARDUINO_ARCH_ESP32)
      EYES_ERR("Check Tools > Partition Scheme includes a FAT partition.\n");
#endif
      return;
    }
    flashUp = true;
  }

  // Never hand the computer a region that overlaps the program: offered an
  // unreadable disk, it would suggest formatting it.
  uint32_t sketchKB, driveKB;
  if (sketchOverlapsDrive(&sketchKB, &driveKB)) {
    EYES_ERR("Not offering the drive: the sketch (%lu KB) runs into it (it "
             "starts at %lu KB).\n",
             (unsigned long)sketchKB, (unsigned long)driveKB);
    return;
  }

  if (!fsMounted)
    fsMounted = fatfs.begin(&flash);
  if (!fsMounted) {
    switch (unmountedDriveState()) {
    case DRIVE_BLANK:
      fsMounted = formatDrive();
      break;
    case DRIVE_DAMAGED:
      EYES_ERR("The drive holds a filesystem this library cannot read. "
               "Offering it unchanged; reformat it from your computer as "
               "FAT, named " MONSTER_EYES_DRIVE_LABEL ", if it will not "
               "open.\n");
      break;
    default:
      EYES_ERR("Could not read the flash.\n");
      break;
    }
  }
  const bool haveConfig = fsMounted && fatfs.exists(_configFile);

  // From here the computer owns the drive; the sketch reads nothing more.
  fsMounted = false;
  usb_msc.setStartStopCallback(mscStartStopCb);
  exportDrive();
  EYES_DBG("[drive] offered; the display stays off until it is ejected\n");

#ifdef LED_BUILTIN
  pinMode(LED_BUILTIN, OUTPUT);
#endif
  uint32_t lastBlink = 0, lastHint = 0, reportedWrites = 0;
  bool ledState = false, hinted = false;

  for (;;) {
    const uint32_t now = millis();

    // Repeated, because the serial monitor reconnects after the drive is
    // added and would miss a single message.
    if (!hinted || ((now - lastHint) >= 5000)) {
      hinted = true;
      lastHint = now;
      EYES_DBG("\n=== " MONSTER_EYES_DRIVE_LABEL " DRIVE (display off) ===\n");
      if (!haveConfig)
        EYES_DBG("No %s on the drive yet.\n", _configFile);
      EYES_DBG("Copy config.eye and the folder it uses to the top of "
               "the " MONSTER_EYES_DRIVE_LABEL
               " drive, then EJECT the drive to "
               "show the eye.\n");
    }

    // Report copying as it happens, once it has paused for a moment.
    const uint32_t writes = mscWrites;
    if ((writes != reportedWrites) && ((now - lastWriteMillis) > 500)) {
      EYES_DBG("[drive] computer has written %lu blocks\n",
               (unsigned long)writes);
      reportedWrites = writes;
    }

    if (ejected) {
      EYES_DBG("[drive] ejected: restarting to show the eye\n");
      // Every write is already in flash (see mscFlushCb); this is only for
      // the message to get out over USB serial first.
      delay(200);
      RESTART_NOTE = NOTE_SHOW_EYE;
      eyesReboot();
    }

    // Slow blink waiting; fast blink while the computer is writing.
    const uint32_t period = ((now - lastWriteMillis) < 1000) ? 100 : 600;
    if ((now - lastBlink) >= period) {
      lastBlink = now;
      ledState = !ledState;
#ifdef LED_BUILTIN
      digitalWrite(LED_BUILTIN, ledState);
#endif
    }
    delay(5);
  }
#endif // EYES_HAS_DRIVE_MODE
}

// ===========================================================================
//  3. CONFIG
// ===========================================================================

// "Do What I Mean" decoder from M4_Eyes' file.cpp. Accepts 42, "0x2A",
// "0xF800", [255,0,0], ["0xFF",0,0], [1.0,0.0,0.0]. Unlike the original this
// returns NATIVE-endian RGB565; the backend converts on the way out.
static int32_t dwim(JsonVariantConst v, int32_t def = 0) {
  if (v.is<int>()) {
    return v.as<int>();
  } else if (v.is<float>()) {
    return (int32_t)(v.as<float>() + 0.5f);
  } else if (v.is<const char *>()) {
    return (int32_t)strtol(v.as<const char *>(), NULL, 0);
  } else if (v.is<JsonArrayConst>()) {
    JsonArrayConst a = v.as<JsonArrayConst>();
    if (a.size() >= 3) {
      long cc[3];
      for (uint8_t i = 0; i < 3; i++) {
        if (a[i].is<int>())
          cc[i] = a[i].as<int>();
        else if (a[i].is<float>())
          cc[i] = (long)(a[i].as<float>() * 255.999f);
        else if (a[i].is<const char *>())
          cc[i] = strtol(a[i].as<const char *>(), NULL, 0);
        else
          cc[i] = 0;
        if (cc[i] > 255)
          cc[i] = 255;
        else if (cc[i] < 0)
          cc[i] = 0;
      }
      return ((cc[0] & 0xF8) << 8) | ((cc[1] & 0xFC) << 3) | (cc[2] >> 3);
    }
    if (a.size() >= 1) {
      if (a[0].is<int>())
        return a[0].as<int>();
      return strtol(a[0].as<const char *>(), NULL, 0);
    }
  }
  return def;
}

static void copyStr(char *dst, JsonVariantConst v) {
  if (v.is<const char *>()) {
    strncpy(dst, v.as<const char *>(), EYES_PATH_MAX - 1);
    dst[EYES_PATH_MAX - 1] = 0;
  }
}

// Apply one JSON object: the document root, or a per-eye sub-object on top.
void Adafruit_Monster_Eyes::applyConfigRoot(const void *variantPtr) {
  JsonVariantConst o = *(const JsonVariantConst *)variantPtr;
  if (o.isNull())
    return;
  JsonVariantConst v;

  _settings.displaySize = dwim(o["displaySize"], _settings.displaySize);
  _settings.eyeRadius = dwim(o["eyeRadius"], _settings.eyeRadius);
  _settings.irisRadius = dwim(o["irisRadius"], _settings.irisRadius);
  _settings.slitPupilRadius =
      dwim(o["slitPupilRadius"], _settings.slitPupilRadius);
  _settings.gazeMax = (uint32_t)dwim(o["gazeMax"], (int32_t)_settings.gazeMax);
  _settings.fixate = dwim(o["fixate"], _settings.fixate);

  v = o["coverage"];
  if (v.is<float>() || v.is<int>()) {
    _settings.coverage = v.as<float>();
    _settings.coverageRequested = _settings.coverage;
  }

  _settings.pupilColor = (uint16_t)dwim(o["pupilColor"], _settings.pupilColor);
  _settings.backColor = (uint16_t)dwim(o["backColor"], _settings.backColor);
  _settings.irisColor = (uint16_t)dwim(o["irisColor"], _settings.irisColor);
  _settings.scleraColor =
      (uint16_t)dwim(o["scleraColor"], _settings.scleraColor);

  // Legacy eyelidIndex expands to a grey via index * 0x0101, which is
  // byte-symmetric and so survives the endianness change untouched. A full
  // 16-bit eyelidColor is also accepted.
  v = o["eyelidIndex"];
  if (!v.isNull())
    _settings.eyelidColor = (uint16_t)(dwim(v) & 0xFF) * 0x0101;
  v = o["eyelidColor"];
  if (!v.isNull())
    _settings.eyelidColor = (uint16_t)dwim(v, _settings.eyelidColor);

  v = o["pupilMin"];
  if (v.is<float>() || v.is<int>())
    _settings.pupilMin = v.as<float>();
  v = o["pupilMax"];
  if (v.is<float>() || v.is<int>())
    _settings.pupilMax = v.as<float>();
  v = o["tracking"];
  if (v.is<bool>())
    _settings.tracking = v.as<bool>();
  v = o["squint"];
  if (v.is<float>() || v.is<int>())
    _settings.trackFactor = 1.0f - v.as<float>();

  v = o["irisSpin"];
  if (v.is<float>() || v.is<int>())
    _settings.irisSpin = v.as<float>();
  v = o["scleraSpin"];
  if (v.is<float>() || v.is<int>())
    _settings.scleraSpin = v.as<float>();

  v = o["irisAngle"];
  if (v.is<int>())
    _settings.irisStartAngle = 1023 - (v.as<int>() & 1023);
  else if (v.is<float>())
    _settings.irisStartAngle = 1023 - ((int)(v.as<float>() * 1024.0f) & 1023);
  v = o["scleraAngle"];
  if (v.is<int>())
    _settings.scleraStartAngle = 1023 - (v.as<int>() & 1023);
  else if (v.is<float>())
    _settings.scleraStartAngle = 1023 - ((int)(v.as<float>() * 1024.0f) & 1023);

  v = o["irisMirror"];
  if (v.is<bool>() || v.is<int>())
    _settings.irisMirror = v.as<bool>() ? 1023 : 0;
  v = o["scleraMirror"];
  if (v.is<bool>() || v.is<int>())
    _settings.scleraMirror = v.as<bool>() ? 1023 : 0;
  v = o["eyelidMirror"];
  if (v.is<bool>() || v.is<int>())
    _settings.eyelidMirror = v.as<bool>();

  copyStr(_settings.irisFile, o["irisTexture"]);
  copyStr(_settings.scleraFile, o["scleraTexture"]);
  copyStr(_settings.upperFile, o["upperEyelid"]);
  copyStr(_settings.lowerFile, o["lowerEyelid"]);
}

// Only the values that may legitimately differ between two eyes. Geometry and
// texture keys inside a "left"/"right" block are ignored in a two-eye build,
// because both eyes share one set of polar maps and one copy of each texture.
void Adafruit_Monster_Eyes::applyConfigVariant(const void *variantPtr,
                                               EyesVariant &v) {
  JsonVariantConst o = *(const JsonVariantConst *)variantPtr;
  if (o.isNull())
    return;
  JsonVariantConst x;
  x = o["irisSpin"];
  if (x.is<float>() || x.is<int>())
    v.irisSpin = x.as<float>();
  x = o["scleraSpin"];
  if (x.is<float>() || x.is<int>())
    v.scleraSpin = x.as<float>();
  x = o["irisAngle"];
  if (x.is<int>())
    v.irisStartAngle = 1023 - (x.as<int>() & 1023);
  else if (x.is<float>())
    v.irisStartAngle = 1023 - ((int)(x.as<float>() * 1024.0f) & 1023);
  x = o["scleraAngle"];
  if (x.is<int>())
    v.scleraStartAngle = 1023 - (x.as<int>() & 1023);
  else if (x.is<float>())
    v.scleraStartAngle = 1023 - ((int)(x.as<float>() * 1024.0f) & 1023);
  x = o["irisMirror"];
  if (x.is<bool>() || x.is<int>())
    v.irisMirror = x.as<bool>() ? 1023 : 0;
  x = o["scleraMirror"];
  if (x.is<bool>() || x.is<int>())
    v.scleraMirror = x.as<bool>() ? 1023 : 0;
  x = o["eyelidMirror"];
  if (x.is<bool>() || x.is<int>())
    v.eyelidMirror = x.as<bool>();
}

bool Adafruit_Monster_Eyes::loadConfig(const char *path) {
  if (!path)
    path = _configFile;
  if (!fsMounted)
    return false;
  File32 f = fatfs.open(path, FILE_READ);
  if (!f) {
    EYES_DBG("No %s on drive; using built-in defaults\n", path);
    return false;
  }
  JsonDocument doc;
  const DeserializationError err = deserializeJson(doc, f);
  f.close();
  if (err) {
    EYES_ERR("Config parse error (%s); using built-in defaults\n", err.c_str());
    return false;
  }

  JsonVariantConst root = doc.as<JsonVariantConst>();
  applyConfigRoot(&root);
  if (_numEyes == 1) {
    // A single eye may take anything from its side's block, including geometry.
    JsonVariantConst side = doc[_sideRight ? "right" : "left"];
    applyConfigRoot(&side);
  }
  seedVariants();
  if (_numEyes > 1) {
    JsonVariantConst rightBlock = doc["right"];
    JsonVariantConst leftBlock = doc["left"];
    applyConfigVariant(&rightBlock, _variant[0]);
    applyConfigVariant(&leftBlock, _variant[1]);
  }
  EYES_DBG("Loaded %s\n", path);
  return true;
}

// ===========================================================================
//  4. MEDIA
// ===========================================================================

static void loadOneEyelid(const char *path, uint8_t *openT, uint8_t *closedT,
                          int size, bool isUpper) {
  const char *label = isUpper ? "upper" : "lower";
  (void)label;
  if (path && path[0]) {
    FileBmpReader r(path);
    if (r.ok() && bmpLoadEyelid(r, openT, closedT, size, isUpper)) {
      EYES_DBG("  %s eyelid: %s\n", label, path);
      return;
    }
    EYES_DBG("  %s eyelid: %s unusable -- no eyelid\n", label, path);
  } else {
    EYES_DBG("  %s eyelid: none specified\n", label);
  }
  // Init values mean "lid fully out of the way".
  memset(openT, isUpper ? (uint8_t)(size - 1) : 0, size);
  memset(closedT, isUpper ? (uint8_t)(size - 1) : 0, size);
}

// Release everything mediaLoad() allocated, and point the renderer back at
// the 1x1 solid-colour fallbacks so it stays valid in between.
//
// Only textures that came from a FILE are freed: when no file loaded, the
// pointer is the address of a member, not something malloc gave us.
void Adafruit_Monster_Eyes::freeMedia(void) {
  if (_lidBlock) {
    free(_lidBlock);
    _lidBlock = NULL;
  }
  _upperOpen = _upperClosed = _lowerOpen = _lowerClosed = NULL;

  if (_irisFromFile && _irisData)
    free((void *)_irisData);
  _irisFromFile = false;
  _irisSolid = out16(_settings.irisColor);
  _irisData = &_irisSolid;
  _irisW = _irisH = 1;

  if (_scleraFromFile && _scleraData)
    free((void *)_scleraData);
  _scleraFromFile = false;
  _scleraSolid = out16(_settings.scleraColor);
  _scleraData = &_scleraSolid;
  _scleraW = _scleraH = 1;
}

bool Adafruit_Monster_Eyes::mediaLoad(int size, uint32_t texBudget) {
  // Release the previous set first. Without this a second call leaks the old
  // textures, which on a 240px eye is over 100 KB a time.
  freeMedia();

  _lidBlock = (uint8_t *)eyesMalloc((size_t)size * 4); // All four tables
  if (!_lidBlock)
    return false;
  _upperOpen = &_lidBlock[0];
  _upperClosed = &_lidBlock[size];
  _lowerOpen = &_lidBlock[size * 2];
  _lowerClosed = &_lidBlock[size * 3];

  EYES_DBG("Media:\n");
  loadOneEyelid(_settings.upperFile, _upperOpen, _upperClosed, size, true);
  loadOneEyelid(_settings.lowerFile, _lowerOpen, _lowerClosed, size, false);

  uint32_t scleraBudget = texBudget / 8;
  if (scleraBudget > 4096)
    scleraBudget = 4096;

  // The iris gets the lion's share; the sclera is mostly flat colour anyway.
  struct {
    const char *path;
    const uint16_t **data;
    uint16_t *w;
    uint16_t *h;
    uint16_t *solid;
    uint16_t color;
    bool *fromFile;
    uint32_t budget;
    const char *label;
  } jobs[2] = {
      {_settings.irisFile, &_irisData, &_irisW, &_irisH, &_irisSolid,
       _settings.irisColor, &_irisFromFile,
       (texBudget > scleraBudget) ? (texBudget - scleraBudget) : 0, "iris"},
      {_settings.scleraFile, &_scleraData, &_scleraW, &_scleraH, &_scleraSolid,
       _settings.scleraColor, &_scleraFromFile, scleraBudget, "sclera"},
  };

  for (int i = 0; i < 2; i++) {
    *jobs[i].fromFile = false;
    if (jobs[i].path && jobs[i].path[0] && (jobs[i].budget > 512)) {
      FileBmpReader r(jobs[i].path);
      uint16_t *loaded = NULL;
      if (r.ok() &&
          bmpLoadTexture(r, &loaded, jobs[i].w, jobs[i].h, jobs[i].budget)) {
        if (_swapBytes) {
          // Swap once here so the render loop never has to, and so the bytes
          // are already wire-ready for a DMA.
          const uint32_t n = (uint32_t)(*jobs[i].w) * (*jobs[i].h);
          for (uint32_t p = 0; p < n; p++)
            loaded[p] = __builtin_bswap16(loaded[p]);
        }
        *jobs[i].data = loaded;
        *jobs[i].fromFile = true;
        EYES_DBG("  %s: %s -> %ux%u (%u bytes)\n", jobs[i].label, jobs[i].path,
                 *jobs[i].w, *jobs[i].h,
                 (unsigned)(*jobs[i].w * *jobs[i].h * 2));
        continue;
      }
      EYES_DBG("  %s: %s unusable -- solid colour\n", jobs[i].label,
               jobs[i].path);
    } else if (jobs[i].path && jobs[i].path[0]) {
      EYES_DBG("  %s: no RAM for %s -- solid colour\n", jobs[i].label,
               jobs[i].path);
    } else {
      EYES_DBG("  %s: none specified -- solid colour\n", jobs[i].label);
    }
    // 1x1 texture, exactly as M4_Eyes does -- but in the byte order the
    // backend wants, since the renderer samples it without conversion.
    *jobs[i].solid = out16(jobs[i].color);
    *jobs[i].data = jobs[i].solid;
    *jobs[i].w = *jobs[i].h = 1;
  }
  return true;
}
