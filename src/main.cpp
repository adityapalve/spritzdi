#include <Arduino.h>
#include <SPI.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7789.h>
#include <JPEGDEC.h>
#include <AnimatedGIF.h>
#include <esp_system.h>

#if __has_include("secrets.h")
#include "secrets.h"
#else
// const char* WIFI_SSID = "YOUR_WIFI_SSID";
// const char* WIFI_PASSWORD = "YOUR_WIFI_PASSWORD";
#endif

Adafruit_ST7789 tft = Adafruit_ST7789(TFT_CS, TFT_DC, TFT_RST);
JPEGDEC jpeg;
AnimatedGIF gif;

const char* TEST_JPEG_URL = "https://picsum.photos/id/237/240/240.jpg";
const char* TEST_GIF_URL = "https://play.pokemonshowdown.com/sprites/ani/abra.gif";
const size_t MAX_JPEG_BYTES = 350000;
const size_t MAX_GIF_BYTES = 180000;
const bool ENABLE_WIFI_TEST = true;
const bool ENABLE_JPEG_TEST = false;
const bool ENABLE_SPRITE_TEST = false;
const bool ENABLE_GIF_TEST = true;
const uint32_t JPEG_DECODE_TIMEOUT_MS = 5000;

enum RenderMode {
  RENDER_FIT,
  RENDER_FILL_CROP,
};

const RenderMode IMAGE_RENDER_MODE = RENDER_FIT;

uint8_t* jpegData = nullptr;
size_t jpegSize = 0;
uint32_t jpegDecodeStartMs = 0;
uint32_t jpegBlocksDrawn = 0;
const char* jpegAbortReason = nullptr;

uint8_t* gifData = nullptr;
size_t gifSize = 0;
bool gifLoaded = false;
uint32_t gifNextFrameMs = 0;

struct GifRenderContext {
  int16_t offsetX;
  int16_t offsetY;
};

GifRenderContext gifCtx = {0, 0};
uint16_t gifLineBuffer[240];

// Normalize mixed library return conventions:
// - JPEGDEC uses bool-ish success (1=true)
// - AnimatedGIF open/playFrame use bool-ish success (1=true)
// - AnimatedGIF alloc/setDrawType use GIF_SUCCESS (0=true)
bool gifStatusOk(const char* step, int rc) {
  if (rc == GIF_SUCCESS) {
    return true;
  }
  Serial.printf("%s failed, rc: %d err: %d\n", step, rc, gif.getLastError());
  return false;
}

bool gifBoolOk(const char* step, int rc) {
  if (rc) {
    return true;
  }
  Serial.printf("%s failed, rc: %d err: %d\n", step, rc, gif.getLastError());
  return false;
}

const uint16_t COLOR_LEMON_YELLOW = 0xFFCF;
const int SPRITE_W = 16;
const int SPRITE_H = 16;

const uint8_t lemonSprite16x16[] PROGMEM = {
  0x07, 0xE0,
  0x1F, 0xF8,
  0x3F, 0xFC,
  0x7F, 0xFE,
  0x7F, 0xFE,
  0xFF, 0xFF,
  0xFF, 0xFF,
  0xFF, 0xFF,
  0xFF, 0xFF,
  0xFF, 0xFF,
  0x7F, 0xFE,
  0x7F, 0xFE,
  0x3F, 0xFC,
  0x1F, 0xF8,
  0x07, 0xE0,
  0x03, 0xC0,
};

int spriteX = 0;
int spriteY = 0;
int spriteVX = 2;
int spriteVY = 1;
uint32_t lastSpriteFrameMs = 0;

const char* wifiStatusToText(wl_status_t status) {
  switch (status) {
    case WL_IDLE_STATUS: return "IDLE";
    case WL_NO_SSID_AVAIL: return "NO_SSID";
    case WL_SCAN_COMPLETED: return "SCAN_DONE";
    case WL_CONNECTED: return "CONNECTED";
    case WL_CONNECT_FAILED: return "CONNECT_FAILED";
    case WL_CONNECTION_LOST: return "CONNECTION_LOST";
    case WL_DISCONNECTED: return "DISCONNECTED";
    default: return "UNKNOWN";
  }
}

int jpegDrawCallback(JPEGDRAW* draw) {
  if (draw == nullptr || draw->pPixels == nullptr || draw->iWidth <= 0 || draw->iHeight <= 0) {
    jpegAbortReason = "Bad JPEG block";
    return 0;
  }

  if ((millis() - jpegDecodeStartMs) > JPEG_DECODE_TIMEOUT_MS) {
    jpegAbortReason = "Decode timeout";
    return 0;
  }

  int x = draw->x;
  int y = draw->y;
  // For cropped/edge MCU blocks, only iWidthUsed pixels are valid per row.
  int w = (draw->iWidthUsed > 0) ? draw->iWidthUsed : draw->iWidth;
  int h = draw->iHeight;

  if (x < 0 || y < 0 || x >= tft.width() || y >= tft.height()) {
    return 1;
  }

  if (x + w > tft.width()) {
    w = tft.width() - x;
  }
  if (y + h > tft.height()) {
    h = tft.height() - y;
  }
  if (w <= 0 || h <= 0) {
    return 1;
  }

  uint16_t* pixels = reinterpret_cast<uint16_t*>(draw->pPixels);
  tft.setAddrWindow(x, y, w, h);
  tft.writePixels(pixels, static_cast<uint32_t>(w) * static_cast<uint32_t>(h), true, true);

  jpegBlocksDrawn++;
  if ((jpegBlocksDrawn & 0x7) == 0) {
    yield();
  }
  return 1;
}

void* gifAlloc(uint32_t size) {
  return malloc(size);
}

void gifFree(void* ptr) {
  free(ptr);
}

void gifDrawCallback(GIFDRAW* draw) {
  if (draw == nullptr || draw->pPixels == nullptr || draw->iWidth <= 0) {
    return;
  }

  int xBase = gifCtx.offsetX + draw->iX;
  int y = gifCtx.offsetY + draw->iY + draw->y;
  int w = draw->iWidth;
  uint8_t* src = draw->pPixels;
  uint16_t* palette = draw->pPalette;

  if (y < 0 || y >= tft.height() || xBase >= tft.width() || xBase + w <= 0) {
    return;
  }

  // Left clip
  if (xBase < 0) {
    int clip = -xBase;
    if (clip >= w) {
      return;
    }
    src += clip;
    w -= clip;
    xBase = 0;
  }
  // Right clip
  if (xBase + w > tft.width()) {
    w = tft.width() - xBase;
  }
  if (w <= 0) {
    return;
  }

  if (draw->ucDisposalMethod == 2) {
    for (int i = 0; i < w; i++) {
      if (src[i] == draw->ucTransparent) {
        src[i] = draw->ucBackground;
      }
    }
    draw->ucHasTransparency = 0;
  }

  if (draw->ucHasTransparency) {
    int x = 0;
    while (x < w) {
      // Skip transparent run
      while (x < w && src[x] == draw->ucTransparent) {
        x++;
      }
      if (x >= w) {
        break;
      }

      // Collect opaque run
      int runStart = x;
      int runLen = 0;
      while (x < w && src[x] != draw->ucTransparent) {
        if (runLen < static_cast<int>(sizeof(gifLineBuffer) / sizeof(gifLineBuffer[0]))) {
          gifLineBuffer[runLen] = palette[src[x]];
        }
        runLen++;
        x++;
      }

      if (runLen > 0) {
        tft.startWrite();
        tft.setAddrWindow(xBase + runStart, y, runLen, 1);
        tft.writePixels(gifLineBuffer, runLen, false, false);
        tft.endWrite();
      }
    }
  } else {
    for (int i = 0; i < w; i++) {
      gifLineBuffer[i] = palette[src[i]];
    }
    tft.startWrite();
    tft.setAddrWindow(xBase, y, w, 1);
    tft.writePixels(gifLineBuffer, w, false, false);
    tft.endWrite();
  }
}

const char* resetReasonToText(esp_reset_reason_t reason) {
  switch (reason) {
    case ESP_RST_POWERON: return "POWERON";
    case ESP_RST_SW: return "SW_RESET";
    case ESP_RST_PANIC: return "PANIC";
    case ESP_RST_INT_WDT: return "INT_WDT";
    case ESP_RST_TASK_WDT: return "TASK_WDT";
    case ESP_RST_WDT: return "WDT";
    case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
    case ESP_RST_BROWNOUT: return "BROWNOUT";
    case ESP_RST_SDIO: return "SDIO";
    default: return "OTHER";
  }
}

void drawStatus(const char* line1, const char* line2 = nullptr) {
  tft.fillScreen(ST77XX_BLACK);
  tft.setTextColor(ST77XX_WHITE);
  tft.setTextSize(2);
  tft.setCursor(10, 20);
  tft.println("Feather S2 TFT");
  tft.setTextSize(1);
  tft.setCursor(10, 55);
  tft.println(line1);
  if (line2 != nullptr) {
    tft.setCursor(10, 72);
    tft.println(line2);
  }
}

void connectWiFi() {
  if (String(WIFI_SSID) == "YOUR_WIFI_SSID") {
    Serial.println("Set WIFI_SSID/WIFI_PASSWORD in include/secrets.h first.");
    drawStatus("Set WIFI creds in", "include/secrets.h");
    return;
  }

  WiFi.mode(WIFI_STA);
  WiFi.disconnect(true, true);
  delay(200);

  Serial.println("Scanning nearby Wi-Fi networks...");
  int count = WiFi.scanNetworks();
  Serial.printf("Found %d network(s)\n", count);
  bool foundTarget = false;
  for (int i = 0; i < count; i++) {
    const String ssid = WiFi.SSID(i);
    const int32_t rssi = WiFi.RSSI(i);
    const bool encrypted = (WiFi.encryptionType(i) != WIFI_AUTH_OPEN);
    Serial.printf("  %2d) %s | RSSI %ld | %s\n", i + 1, ssid.c_str(), (long)rssi,
                  encrypted ? "secured" : "open");
    if (ssid == WIFI_SSID) {
      foundTarget = true;
    }
  }
  WiFi.scanDelete();

  if (!foundTarget) {
    Serial.println("Target SSID not found in scan. Check hotspot/router name and distance.");
    drawStatus("SSID not found", "Check hotspot name");
    return;
  }

  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print("Connecting to Wi-Fi");
  drawStatus("Connecting to Wi-Fi...", WIFI_SSID);

  const uint32_t timeoutMs = 35000;
  const uint32_t started = millis();
  while (WiFi.status() != WL_CONNECTED && (millis() - started) < timeoutMs) {
    delay(300);
    Serial.print(".");
  }
  Serial.println();

  const wl_status_t finalStatus = WiFi.status();
  if (finalStatus == WL_CONNECTED) {
    const String ip = WiFi.localIP().toString();
    Serial.print("Connected. IP: ");
    Serial.println(ip);
    drawStatus("Wi-Fi connected", ip.c_str());
  } else {
    Serial.printf("Wi-Fi failed. Final status: %s (%d)\n", wifiStatusToText(finalStatus), finalStatus);
    Serial.println("Check SSID/password, 2.4GHz hotspot mode, and signal strength.");
    drawStatus("Wi-Fi failed", wifiStatusToText(finalStatus));
  }
}

bool downloadJpeg(const char* url) {
  if (jpegData != nullptr) {
    free(jpegData);
    jpegData = nullptr;
    jpegSize = 0;
  }

  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;
  Serial.println("Starting HTTPS GET...");
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  if (!http.begin(client, url)) {
    Serial.println("HTTP begin failed");
    drawStatus("HTTP begin failed");
    return false;
  }

  int code = http.GET();
  if (code != HTTP_CODE_OK) {
    Serial.printf("HTTP GET failed, code: %d\n", code);
    drawStatus("HTTP GET failed");
    http.end();
    return false;
  }

  int len = http.getSize();
  if (len <= 0 || static_cast<size_t>(len) > MAX_JPEG_BYTES) {
    Serial.printf("Bad content length: %d\n", len);
    drawStatus("JPEG too big/unknown");
    http.end();
    return false;
  }

  jpegData = static_cast<uint8_t*>(malloc(len));
  if (jpegData == nullptr) {
    Serial.println("Failed to allocate JPEG buffer");
    drawStatus("JPEG alloc failed");
    http.end();
    return false;
  }

  WiFiClient* stream = http.getStreamPtr();
  int offset = 0;
  while (http.connected() && offset < len) {
    size_t available = stream->available();
    if (available > 0) {
      int toRead = static_cast<int>(min(available, static_cast<size_t>(len - offset)));
      int readNow = stream->readBytes(jpegData + offset, toRead);
      offset += readNow;
    } else {
      delay(1);
    }
  }
  http.end();

  jpegSize = static_cast<size_t>(offset);
  if (jpegSize != static_cast<size_t>(len)) {
    Serial.printf("Short read: got %u of %d bytes\n", static_cast<unsigned>(jpegSize), len);
    drawStatus("JPEG short read");
    free(jpegData);
    jpegData = nullptr;
    jpegSize = 0;
    return false;
  }

  if (jpegSize < 4 || jpegData[0] != 0xFF || jpegData[1] != 0xD8) {
    Serial.println("Downloaded data is not a JPEG");
    drawStatus("Not a JPEG file");
    free(jpegData);
    jpegData = nullptr;
    jpegSize = 0;
    return false;
  }

  Serial.printf("Downloaded JPEG: %u bytes\n", static_cast<unsigned>(jpegSize));
  return true;
}

bool downloadGif(const char* url) {
  if (gifData != nullptr) {
    free(gifData);
    gifData = nullptr;
    gifSize = 0;
  }

  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;
  Serial.println("Starting GIF HTTPS GET...");
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  if (!http.begin(client, url)) {
    Serial.println("GIF HTTP begin failed");
    drawStatus("GIF HTTP begin fail");
    return false;
  }

  const int code = http.GET();
  if (code != HTTP_CODE_OK) {
    Serial.printf("GIF HTTP GET failed, code: %d\n", code);
    drawStatus("GIF HTTP GET fail");
    http.end();
    return false;
  }

  const int len = http.getSize();
  if (len <= 0 || static_cast<size_t>(len) > MAX_GIF_BYTES) {
    Serial.printf("GIF bad length: %d\n", len);
    drawStatus("GIF too big/unknown");
    http.end();
    return false;
  }

  gifData = static_cast<uint8_t*>(malloc(len));
  if (gifData == nullptr) {
    Serial.println("GIF alloc failed");
    drawStatus("GIF alloc failed");
    http.end();
    return false;
  }

  WiFiClient* stream = http.getStreamPtr();
  int offset = 0;
  while (http.connected() && offset < len) {
    const size_t available = stream->available();
    if (available > 0) {
      const int toRead = static_cast<int>(min(available, static_cast<size_t>(len - offset)));
      const int readNow = stream->readBytes(gifData + offset, toRead);
      offset += readNow;
    } else {
      delay(1);
    }
  }
  http.end();

  gifSize = static_cast<size_t>(offset);
  if (gifSize != static_cast<size_t>(len)) {
    Serial.printf("GIF short read: got %u of %d bytes\n", static_cast<unsigned>(gifSize), len);
    drawStatus("GIF short read");
    free(gifData);
    gifData = nullptr;
    gifSize = 0;
    return false;
  }

  if (gifSize < 6 || !(memcmp(gifData, "GIF89a", 6) == 0 || memcmp(gifData, "GIF87a", 6) == 0)) {
    Serial.println("Downloaded data is not a GIF");
    drawStatus("Not a GIF file");
    free(gifData);
    gifData = nullptr;
    gifSize = 0;
    return false;
  }

  Serial.printf("Downloaded GIF: %u bytes\n", static_cast<unsigned>(gifSize));
  return true;
}

bool startGifPlayback() {
  gif.begin(LITTLE_ENDIAN_PIXELS);
  if (!gifBoolOk("GIF open", gif.open(gifData, static_cast<int>(gifSize), gifDrawCallback))) {
    drawStatus("GIF open failed");
    return false;
  }

  const int canvasW = gif.getCanvasWidth();
  const int canvasH = gif.getCanvasHeight();
  gifCtx.offsetX = (tft.width() - canvasW) / 2;
  gifCtx.offsetY = (tft.height() - canvasH) / 2;
  if (gifCtx.offsetX < 0) gifCtx.offsetX = 0;
  if (gifCtx.offsetY < 0) gifCtx.offsetY = 0;

  tft.fillScreen(ST77XX_BLACK);
  int frameDelayMs = 0;
  if (!gifBoolOk("GIF first frame", gif.playFrame(false, &frameDelayMs, &gifCtx))) {
    drawStatus("GIF frame fail");
    gif.close();
    return false;
  }

  if (frameDelayMs < 20) frameDelayMs = 20;
  gifNextFrameMs = millis() + static_cast<uint32_t>(frameDelayMs);
  Serial.printf("GIF playback started (%dx%d), first delay=%dms\n", canvasW, canvasH, frameDelayMs);
  return true;
}

void updateGifPlayback() {
  if (!gifLoaded) {
    return;
  }

  const uint32_t now = millis();
  if (now < gifNextFrameMs) {
    return;
  }

  int frameDelayMs = 0;
  const bool hasMore = gif.playFrame(false, &frameDelayMs, &gifCtx);
  if (!hasMore) {
    gif.reset();
    gif.playFrame(false, &frameDelayMs, &gifCtx);
  }

  if (frameDelayMs < 20) frameDelayMs = 20;
  gifNextFrameMs = now + static_cast<uint32_t>(frameDelayMs);
}

bool drawDownloadedJpeg() {
  if (jpegData == nullptr || jpegSize == 0) {
    return false;
  }

  if (!jpeg.openRAM(jpegData, static_cast<int>(jpegSize), jpegDrawCallback)) {
    Serial.printf("JPEG open failed, err: %d\n", jpeg.getLastError());
    drawStatus("JPEG open failed");
    return false;
  }

  jpeg.setPixelType(RGB565_BIG_ENDIAN);
  // Keep decode chunks small so USB/Wi-Fi tasks can run between callbacks.
  jpeg.setMaxOutputSize(4);

  const int screenW = tft.width();
  const int screenH = tft.height();
  const int imageW = jpeg.getWidth();
  const int imageH = jpeg.getHeight();
  int options = 0;
  int drawX = 0;
  int drawY = 0;

  if (IMAGE_RENDER_MODE == RENDER_FILL_CROP) {
    int divisor = 1;
    if (imageW / 8 >= screenW && imageH / 8 >= screenH) {
      divisor = 8;
      options = JPEG_SCALE_EIGHTH;
    } else if (imageW / 4 >= screenW && imageH / 4 >= screenH) {
      divisor = 4;
      options = JPEG_SCALE_QUARTER;
    } else if (imageW / 2 >= screenW && imageH / 2 >= screenH) {
      divisor = 2;
      options = JPEG_SCALE_HALF;
    }

    const int scaledW = imageW / divisor;
    const int scaledH = imageH / divisor;
    if (scaledW >= screenW && scaledH >= screenH) {
      const int cropX = (scaledW - screenW) / 2;
      const int cropY = (scaledH - screenH) / 2;
      jpeg.setCropArea(cropX, cropY, screenW, screenH);
      Serial.printf("Render mode: fill crop (%dx%d -> %dx%d, scale 1/%d)\n",
                    imageW, imageH, screenW, screenH, divisor);
    } else {
      // Fallback to fit when source image is too small to fill the display.
      if (imageW > screenW * 4 || imageH > screenH * 4) {
        options = JPEG_SCALE_EIGHTH;
      } else if (imageW > screenW * 2 || imageH > screenH * 2) {
        options = JPEG_SCALE_QUARTER;
      } else if (imageW > screenW || imageH > screenH) {
        options = JPEG_SCALE_HALF;
      }
      const int fitDivisor = (options == JPEG_SCALE_EIGHTH) ? 8 :
                             (options == JPEG_SCALE_QUARTER) ? 4 :
                             (options == JPEG_SCALE_HALF) ? 2 : 1;
      const int fitW = imageW / fitDivisor;
      const int fitH = imageH / fitDivisor;
      drawX = (screenW - fitW) / 2;
      drawY = (screenH - fitH) / 2;
      if (drawX < 0) drawX = 0;
      if (drawY < 0) drawY = 0;
      Serial.printf("Render mode: fit fallback (%dx%d -> %dx%d, scale 1/%d)\n",
                    imageW, imageH, fitW, fitH, fitDivisor);
    }
  } else {
    if (imageW > screenW * 4 || imageH > screenH * 4) {
      options = JPEG_SCALE_EIGHTH;
    } else if (imageW > screenW * 2 || imageH > screenH * 2) {
      options = JPEG_SCALE_QUARTER;
    } else if (imageW > screenW || imageH > screenH) {
      options = JPEG_SCALE_HALF;
    }

    const int divisor = (options == JPEG_SCALE_EIGHTH) ? 8 :
                        (options == JPEG_SCALE_QUARTER) ? 4 :
                        (options == JPEG_SCALE_HALF) ? 2 : 1;
    const int scaledW = imageW / divisor;
    const int scaledH = imageH / divisor;
    drawX = (screenW - scaledW) / 2;
    drawY = (screenH - scaledH) / 2;
    if (drawX < 0) drawX = 0;
    if (drawY < 0) drawY = 0;
    Serial.printf("Render mode: fit (%dx%d -> %dx%d, scale 1/%d)\n",
                  imageW, imageH, scaledW, scaledH, divisor);
  }

  jpegDecodeStartMs = millis();
  jpegBlocksDrawn = 0;
  jpegAbortReason = nullptr;

  tft.fillScreen(ST77XX_BLACK);
  tft.startWrite();
  const bool ok = jpeg.decode(drawX, drawY, options);
  tft.endWrite();
  jpeg.close();

  if (!ok) {
    Serial.printf("JPEG decode failed, err: %d\n", jpeg.getLastError());
    if (jpegAbortReason != nullptr) {
      Serial.printf("JPEG decode aborted: %s\n", jpegAbortReason);
      drawStatus("JPEG decode aborted", jpegAbortReason);
    } else {
      drawStatus("JPEG decode failed");
    }
    return false;
  }

  const uint32_t decodeMs = millis() - jpegDecodeStartMs;
  Serial.printf("JPEG rendered to TFT in %lu ms, blocks=%lu\n",
                static_cast<unsigned long>(decodeMs),
                static_cast<unsigned long>(jpegBlocksDrawn));
  Serial.println("JPEG rendered to TFT");
  return true;
}

void setup() {
  Serial.begin(115200);
  const uint32_t serialWaitStart = millis();
  while (!Serial && (millis() - serialWaitStart) < 3000) {
    delay(10);
  }
  delay(500);

  Serial.println("Booting...");
  const esp_reset_reason_t reason = esp_reset_reason();
  Serial.printf("Reset reason: %s (%d)\n", resetReasonToText(reason), reason);

  pinMode(TFT_I2C_POWER, OUTPUT);
  digitalWrite(TFT_I2C_POWER, HIGH);

  pinMode(TFT_BACKLITE, OUTPUT);
  digitalWrite(TFT_BACKLITE, HIGH);

  tft.init(135, 240);
  tft.setRotation(3);

  tft.fillScreen(ST77XX_BLACK);
  delay(300);
  tft.fillScreen(ST77XX_RED);
  delay(300);
  tft.fillScreen(ST77XX_GREEN);
  delay(300);
  tft.fillScreen(ST77XX_BLUE);
  delay(300);

  tft.fillScreen(ST77XX_BLACK);
  tft.drawRect(10, 10, 220, 115, ST77XX_YELLOW);

  tft.setTextColor(ST77XX_WHITE);
  tft.setTextSize(2);

  tft.setCursor(20, 50);
  tft.println("TFT OK");

  Serial.println("Setup complete");
  delay(600);

  if (ENABLE_WIFI_TEST) {
    connectWiFi();
  }

  if (ENABLE_JPEG_TEST && WiFi.status() == WL_CONNECTED) {
    drawStatus("Downloading test JPG...");
    if (downloadJpeg(TEST_JPEG_URL)) {
      drawStatus("Rendering JPG...");
      delay(200);
      drawDownloadedJpeg();
    }
  }

  if (ENABLE_GIF_TEST && WiFi.status() == WL_CONNECTED) {
    drawStatus("Downloading Abra GIF...");
    if (downloadGif(TEST_GIF_URL)) {
      drawStatus("Starting GIF...");
      delay(150);
      gifLoaded = startGifPlayback();
    }
  }

  if (jpegData != nullptr) {
    free(jpegData);
    jpegData = nullptr;
    jpegSize = 0;
  }

  if (ENABLE_SPRITE_TEST) {
    tft.fillScreen(ST77XX_BLACK);
    spriteX = (tft.width() - SPRITE_W) / 2;
    spriteY = (tft.height() - SPRITE_H) / 2;
    tft.drawBitmap(spriteX, spriteY, lemonSprite16x16, SPRITE_W, SPRITE_H, COLOR_LEMON_YELLOW);
    Serial.println("Sprite test enabled (lemon yellow).");
  }
}

void loop() {
  if (ENABLE_GIF_TEST) {
    updateGifPlayback();
  }

  if (ENABLE_SPRITE_TEST) {
    const uint32_t now = millis();
    if (now - lastSpriteFrameMs >= 33) { // ~30 FPS
      lastSpriteFrameMs = now;

      tft.fillRect(spriteX, spriteY, SPRITE_W, SPRITE_H, ST77XX_BLACK);

      spriteX += spriteVX;
      spriteY += spriteVY;

      if (spriteX <= 0 || spriteX + SPRITE_W >= tft.width()) {
        spriteVX = -spriteVX;
        spriteX += spriteVX;
      }
      if (spriteY <= 0 || spriteY + SPRITE_H >= tft.height()) {
        spriteVY = -spriteVY;
        spriteY += spriteVY;
      }

      tft.drawBitmap(spriteX, spriteY, lemonSprite16x16, SPRITE_W, SPRITE_H, COLOR_LEMON_YELLOW);
    }
  }

  static uint32_t last = 0;
  if (millis() - last > 2000) {
    last = millis();
    Serial.println("alive");
  }
}
