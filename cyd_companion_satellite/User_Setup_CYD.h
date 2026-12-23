// TFT_eSPI setup for the ESP32-2432S028 "Cheap Yellow Display" (2.8" ILI9341 320x240, resistive XPT2046 touch).
//
// TFT_eSPI reads its display settings from its own library folder, so copy this file over
// User_Setup.h there before building:
//   cp User_Setup_CYD.h ~/Arduino/libraries/TFT_eSPI/User_Setup.h
// (Use the same path in other tools; the CI workflow does this for you.)
//
// The driver is ILI9341_2, which is the init sequence this board needs. With the standard
// ILI9341 driver the picture came out wrong at every rotation.

#define USER_SETUP_ID 2432

#define ILI9341_2_DRIVER

#define TFT_WIDTH  240
#define TFT_HEIGHT 320

#define TFT_MISO 12
#define TFT_MOSI 13
#define TFT_SCLK 14
#define TFT_CS   15
#define TFT_DC    2
#define TFT_RST  -1

#define TOUCH_CS  33
#define TOUCH_IRQ 36

#define LOAD_GLCD
#define LOAD_FONT2
#define LOAD_FONT4
#define LOAD_FONT6
#define LOAD_FONT7
#define LOAD_FONT8
#define LOAD_GFXFF
#define SMOOTH_FONT

#define SPI_FREQUENCY       40000000
#define SPI_READ_FREQUENCY  20000000
#define SPI_TOUCH_FREQUENCY  2500000
