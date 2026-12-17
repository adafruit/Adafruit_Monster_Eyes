# Adafruit Monster Eyes [![Build Status](https://github.com/adafruit/Adafruit_Monster_Eyes/workflows/Arduino%20Library%20CI/badge.svg)](https://github.com/adafruit/Adafruit_Monster_Eyes/actions)[![Documentation](https://github.com/adafruit/ci-arduino/blob/master/assets/doxygen_badge.svg)](http://adafruit.github.io/Adafruit_Monster_Eyes/html/index.html)

Arduino library to show moving, blinking eyes on various displays. Ported from the [M4_Eyes for the MONSTER M4SK by Phil B. for Adafruit Industries](https://github.com/adafruit/Adafruit_Learning_System_Guides/tree/main/M4_Eyes)

## Steps for uploading graphics

1. Upload the sketch to your board and keep your board plugged into your computer via USB. You'll see an EYES drive appear on your computer. The sketch creates this small FAT filesystem into a region of flash during setup.
2. Drag and drop your chosen [EYES artwork](https://github.com/adafruit/Adafruit_Learning_System_Guides/tree/main/M4_Eyes/eyes) to the EYES drive.
3. Then, eject the EYES drive from your computer. This unmounts the drive and allows the sketch to start running.
4. You should see the eyes blink to life. If you need to access the EYES drive again, click reset on your board and it will remount.

## MCU and Display Support with Expected Performance

The following microcontrollers have been tested:

* RP2040
* RP2350
* ESP32-S2
* ESP32-S3

TFT support currently includes:
* ST7789
* GC9A01A

DVI output is only available on RP2 (PicoDVI).

You can also sync two boards together. Examples are available for PicoDVI and Qualia.

Expected performance (avg):

| MCU:Display    |  1 eye  |  2 eyes |
| :------------- | :-----: | ------: |
| RP2040 : TFT   | 24 FPS  | 13 FPS  |
| RP2350 : TFT   | 37 FPS  | 19 FPS  |
| RP2040 : DVI   | 180 FPS | 100 FPS |
| ESP32-S2 : TFT | 32 FPS  | 16 FPS  |
| ESP32-S3 : TFT | 39 FPS  | 20 FPS  |

On average, adding a second eye will halve the frame rate seen while showing one eye.
