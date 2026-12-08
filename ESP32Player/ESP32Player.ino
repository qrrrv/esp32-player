// Bluetooth-плеер на ESP32: WAV с microSD -> Bluetooth-наушники (A2DP)
// Экран: OLED 128x64 I2C + 4 кнопки. Версия 2.2: под аккумулятор (TP4056 + MT3608) и CS на TX2
// Библиотеки: ESP32-A2DP (pschatzmann), U8g2
// Плата: ESP32 Dev Module, Partition Scheme: Huge APP (3MB No OTA)
//
// Кнопки:
//   K1 - предыдущий трек      K2 - следующий трек
//   K3 - пауза / играть       K4 - громкость + (короткое нажатие), - (удержание)

#include <Arduino.h>
#include <SPI.h>
#include <SD.h>
#include <Wire.h>
#include <U8g2lib.h>
#include "BluetoothA2DPSource.h"

// ================== НАСТРОЙКИ ==================
// Впишите точное Bluetooth-имя ваших наушников (как оно отображается в настройках телефона)
const char* HEADPHONES_NAME = "QCY-T13";

// Пины 4 кнопок (замыкаются на GND)
#define BTN_K1 32   // предыдущий трек
#define BTN_K2 33   // следующий трек
#define BTN_K3 25   // пауза / играть
#define BTN_K4 26   // громкость

// Пин CS модуля MicroSD припаян к TX2 (GPIO 17)
// Остальные пины SPI: SCK=18, MISO=19, MOSI=23
#define SD_CS 17

// Если на экране мусор или картинка сдвинута по горизонтали, закомментируйте SSD1306 и раскомментируйте SH1106:
// U8G2_SH1106_128X64_NONAME_F_HW_I2C u8g2(U8G2_R0, U8X8_PIN_NONE);
U8G2_SSD1306_128X64_NONAME_F_HW_I2C u8g2(U8G2_R0, U8X8_PIN_NONE);
// ===============================================

#define FONT_RU    u8g2_font_6x12_t_cyrillic   // русский текст
#define FONT_SMALL u8g2_font_5x7_tr            // мелкие цифры/латиница

BluetoothA2DPSource a2dp;

#define MAX_TRACKS 100
String tracks[MAX_TRACKS];
int trackCount = 0;

volatile int current = 0;
volatile bool playing = false;
volatile bool reqLoad = true;        // нужно (пере)открыть текущий трек
volatile bool trackOk = false;
volatile uint32_t remaining = 0;     // сколько байт аудио осталось
volatile float audioLevel = 0;       // пик звука (0..1) для визуализатора
volatile int8_t slideDir = 1;        // направление смены трека (+1 вперёд, -1 назад)
uint32_t dataSize = 1;
File wavFile;
const char* errMsg = "";             // короткое сообщение об ошибке
int volPct = 50;                     // громкость 0..100 %

// ---------- состояние анимаций ----------
#define NB        21                 // столбиков визуализатора
#define VIZ_SEGS  6                  // сегментов в столбике
float barH[NB];
float capH[NB];
float lvl = 0;
float slideX = 0;
int lastCurrent = -1;
String titleText;
int titleW = 0;
uint32_t titleStart = 0;
uint32_t flashStart = 0;
bool flashPlay = false;
float overlayY = -16;
uint32_t overlayUntil = 0;
uint8_t overlayKind = 0;             // 1 = громкость, 2 = "Подключено"
bool wasConnected = false;

// ================== WAV ==================
bool openTrack(const String& path) {
  if (wavFile) wavFile.close();
  errMsg = "";
  wavFile = SD.open(path.c_str(), FILE_READ);
  if (!wavFile) { errMsg = "нет файла"; return false; }

  char id[4];
  uint32_t size;
  wavFile.read((uint8_t*)id, 4);           // RIFF
  wavFile.read((uint8_t*)&size, 4);
  wavFile.read((uint8_t*)id, 4);           // WAVE
  if (memcmp(id, "WAVE", 4) != 0) { errMsg = "не WAV"; return false; }

  bool fmtOk = false;
  while (wavFile.available()) {
    if (wavFile.read((uint8_t*)id, 4) != 4) break;
    wavFile.read((uint8_t*)&size, 4);
    if (memcmp(id, "fmt ", 4) == 0) {
      uint16_t fmt, ch, bits;
      uint32_t rate;
      uint8_t buf[16];
      wavFile.read(buf, 16);
      memcpy(&fmt, buf, 2);
      memcpy(&ch, buf + 2, 2);
      memcpy(&rate, buf + 4, 4);
      memcpy(&bits, buf + 14, 2);
      fmtOk = (fmt == 1 && ch == 2 && rate == 44100 && bits == 16);
      if (size > 16) wavFile.seek(wavFile.position() + (size - 16));
    } else if (memcmp(id, "data", 4) == 0) {
      if (!fmtOk) { errMsg = "нужен 44.1кГц 16бит"; return false; }
      dataSize = size ? size : 1;
      remaining = size;
      return true;
    } else {
      wavFile.seek(wavFile.position() + size + (size & 1));
    }
  }
  errMsg = "битый WAV";
  return false;
}

// ---------- колбэк: Bluetooth просит аудио ----------
int32_t getFrames(Frame* frame, int32_t count) {
  if (reqLoad) {
    reqLoad = false;
    trackOk = openTrack(tracks[current]);
  }
  int32_t bytes = count * 4;
  if (!playing || !trackOk || !wavFile) {
    memset(frame, 0, bytes);
    audioLevel = 0;
    return count;
  }
  int32_t want = bytes;
  if ((uint32_t)want > remaining) want = remaining;
  int32_t got = wavFile.read((uint8_t*)frame, want);
  if (got < 0) got = 0;
  remaining -= got;

  // пик громкости для визуализатора (берём каждый 8-й отсчёт)
  if (got > 0) {
    const int16_t* s = (const int16_t*)frame;
    int n = got / 2;
    int peak = 0;
    for (int i = 0; i < n; i += 8) {
      int v = abs((int)s[i]);
      if (v > peak) peak = v;
    }
    audioLevel = peak / 32768.0f;
  }

  if (got < bytes) {
    memset(((uint8_t*)frame) + got, 0, bytes - got);
    if (remaining == 0 || got < want) {          // трек закончился
      current = (current + 1) % trackCount;
      slideDir = 1;
      reqLoad = true;
    }
  }
  return count;
}

// ---------- поиск наушников ----------
bool onFound(const char* ssid, esp_bd_addr_t address, int rssi) {
  Serial.printf("Найдено устройство: %s (RSSI %d)\n", ssid, rssi);
  return strcmp(ssid, HEADPHONES_NAME) == 0;
}

// ---------- список треков ----------
void scanTracks() {
  File root = SD.open("/");
  while (trackCount < MAX_TRACKS) {
    File f = root.openNextFile();
    if (!f) break;
    String n = f.name();
    bool isDir = f.isDirectory();
    f.close();
    if (isDir) continue;
    if (n.startsWith("/")) n = n.substring(1);
    if (n.startsWith(".")) continue;                 // служебные файлы macOS
    String l = n; l.toLowerCase();
    if (!l.endsWith(".wav")) continue;
    tracks[trackCount++] = "/" + n;
    Serial.println("Трек: " + n);
  }
  root.close();
}

// ================== ИКОНКИ ==================
// Bluetooth-руна, размер (6*s+1) x (10*s+1)
void drawBT(int x, int y, int s) {
  const int8_t P[6][2] = {{0, 3}, {6, 7}, {3, 10}, {3, 0}, {6, 3}, {0, 7}};
  for (int k = 0; k < 5; k++) {
    int x1 = x + P[k][0] * s,     y1 = y + P[k][1] * s;
    int x2 = x + P[k + 1][0] * s, y2 = y + P[k + 1][1] * s;
    u8g2.drawLine(x1, y1, x2, y2);
    if (s > 1) u8g2.drawLine(x1 + 1, y1, x2 + 1, y2);
  }
}

// Динамик 13x10 с "волнами" по уровню громкости
void drawSpeaker(int x, int y, int pct) {
  u8g2.drawBox(x, y + 3, 3, 4);
  u8g2.drawTriangle(x + 3, y + 3, x + 7, y, x + 7, y + 9);
  u8g2.drawTriangle(x + 3, y + 3, x + 3, y + 6, x + 7, y + 9);
  if (pct == 0) {
    u8g2.drawLine(x + 9, y + 3, x + 12, y + 7);
    u8g2.drawLine(x + 12, y + 3, x + 9, y + 7);
  } else {
    u8g2.drawCircle(x + 7, y + 5, 3, U8G2_DRAW_UPPER_RIGHT | U8G2_DRAW_LOWER_RIGHT);
    if (pct >= 50)
      u8g2.drawCircle(x + 7, y + 5, 5, U8G2_DRAW_UPPER_RIGHT | U8G2_DRAW_LOWER_RIGHT);
  }
}

void drawPlay(int x, int y, int s) {
  u8g2.drawTriangle(x, y, x, y + s - 1, x + (s * 3) / 4, y + (s - 1) / 2);
}

void drawPause(int x, int y, int s) {
  u8g2.drawBox(x, y, s / 3, s);
  u8g2.drawBox(x + (s * 2) / 3, y, s / 3, s);
}

int centerX(const char* text) {          // для кириллицы (UTF-8)
  return (128 - u8g2.getUTF8Width(text)) / 2;
}

// ================== ЭКРАНЫ ==================
// Заставка при включении: расходящиеся волны + печатающееся название
void splash() {
  const char* title = "ESP32 PLAYER";
  int len = strlen(title);
  for (int f = 0; f < 44; f++) {
    u8g2.clearBuffer();
    for (int k = 0; k < 3; k++) {
      int r = (f * 2 + k * 11) % 33;
      if (r > 0) u8g2.drawCircle(64, 22, r);
    }
    u8g2.setDrawColor(0);
    u8g2.drawBox(0, 44, 128, 20);
    u8g2.drawDisc(64, 22, 13);
    u8g2.setDrawColor(1);
    if (f > 4) drawBT(61 - 3, 12, 2);   // иконка появляется чуть позже
    u8g2.setFont(u8g2_font_helvB10_tr);
    int w = u8g2.getStrWidth(title);
    int n = (f - 10) / 2 + 1;
    if (n < 0) n = 0;
    if (n > len) n = len;
    char buf[16];
    memcpy(buf, title, n);
    buf[n] = 0;
    u8g2.drawStr((128 - w) / 2, 60, buf);
    u8g2.sendBuffer();
    delay(30);
  }
  delay(250);
}

// Экран ошибки (мигающий треугольник) - навсегда
void errorScreen(const char* l1, const char* l2) {
  while (true) {
    u8g2.clearBuffer();
    if ((millis() / 500) % 2 == 0) {
      u8g2.drawTriangle(64, 1, 51, 24, 77, 24);
      u8g2.setDrawColor(0);
      u8g2.drawBox(63, 8, 2, 8);
      u8g2.drawBox(63, 18, 2, 2);
      u8g2.setDrawColor(1);
    }
    u8g2.setFont(FONT_RU);
    u8g2.drawUTF8(centerX(l1), 42, l1);
    u8g2.drawUTF8(centerX(l2), 58, l2);
    u8g2.sendBuffer();
    delay(50);
  }
}

void message(const char* l1) {
  u8g2.clearBuffer();
  u8g2.setFont(FONT_RU);
  u8g2.drawUTF8(centerX(l1), 36, l1);
  u8g2.sendBuffer();
}

// Экран поиска наушников: радар вокруг иконки Bluetooth
void drawSearching(uint32_t now) {
  const int cx = 64, cy = 22;
  float base = (now % 28000UL) * 0.028f;
  for (int k = 0; k < 3; k++) {
    float r = 12 + fmodf(base + k * 9.0f, 28.0f);
    u8g2.drawCircle(cx, cy, (int)r);
  }
  drawBT(cx - 3, cy - 10, 2);

  u8g2.setDrawColor(0);
  u8g2.drawBox(0, 46, 128, 18);
  u8g2.setDrawColor(1);

  u8g2.setFont(FONT_RU);
  const char* base_txt = "Ищу наушники";
  int w = u8g2.getUTF8Width(base_txt);
  int x = (128 - w - 18) / 2;
  int dots = (now / 350) % 4;
  char buf[32];
  snprintf(buf, sizeof(buf), "%s%.*s", base_txt, dots, "...");
  u8g2.drawUTF8(x, 56, buf);

  u8g2.setFont(FONT_SMALL);
  int nw = u8g2.getStrWidth(HEADPHONES_NAME);
  u8g2.drawStr((128 - nw) / 2, 63, HEADPHONES_NAME);
}

// Основной экран плеера
void drawPlayer(uint32_t now) {
  int cur = current;

  // --- смена трека: пересчёт заголовка + анимация "въезда" ---
  if (cur != lastCurrent) {
    lastCurrent = cur;
    String n = tracks[cur];
    if (n.startsWith("/")) n.remove(0, 1);
    int dot = n.lastIndexOf('.');
    if (dot > 0) n.remove(dot);
    titleText = n;
    u8g2.setFont(FONT_RU);
    titleW = u8g2.getUTF8Width(titleText.c_str());
    titleStart = now;
    slideX = 50.0f * slideDir;
  }

  // --- верхняя панель ---
  drawBT(0, 0, 1);
  u8g2.setFont(FONT_SMALL);
  char buf[24];
  snprintf(buf, sizeof(buf), "%d/%d", cur + 1, trackCount);
  u8g2.drawStr((128 - u8g2.getStrWidth(buf)) / 2, 8, buf);
  drawSpeaker(90, 0, volPct);
  snprintf(buf, sizeof(buf), "%d%%", volPct);
  u8g2.drawStr(106, 8, buf);
  u8g2.drawHLine(0, 12, 128);

  // --- название трека (бегущая строка) ---
  u8g2.setFont(FONT_RU);
  slideX *= 0.75f;
  if (fabsf(slideX) < 0.5f) slideX = 0;
  int sx = (int)slideX;
  if (titleW <= 124) {
    u8g2.drawUTF8((128 - titleW) / 2 + sx, 27, titleText.c_str());
  } else {
    const int GAP = 30;
    const float SPEED = 0.03f;                       // пикселей в мс
    uint32_t scrollMs = (uint32_t)((titleW + GAP) / SPEED);
    uint32_t cycle = 1200 + scrollMs;                // пауза в начале + прокрутка
    uint32_t tt = (now - titleStart) % cycle;
    int off = tt < 1200 ? 0 : (int)((tt - 1200) * SPEED);
    int x = 2 - off + sx;
    u8g2.drawUTF8(x, 27, titleText.c_str());
    u8g2.drawUTF8(x + titleW + GAP, 27, titleText.c_str());
  }

  // --- визуализатор ---
  float raw = (playing && trackOk) ? audioLevel * 1.6f : 0.0f;
  if (raw > 1.0f) raw = 1.0f;
  lvl += (raw - lvl) * (raw > lvl ? 0.6f : 0.15f);
  float t = (now % 600000UL) / 1000.0f;
  for (int i = 0; i < NB; i++) {
    float env = 0.45f + 0.55f * sinf(PI * (i + 0.5f) / NB);
    float wob = 0.5f + 0.5f * sinf(t * (3.0f + i * 0.45f) + i * 1.9f);
    float target = lvl * env * (0.3f + 0.7f * wob) * (VIZ_SEGS + 0.5f);
    if (target > VIZ_SEGS) target = VIZ_SEGS;
    barH[i] += (target - barH[i]) * (target > barH[i] ? 0.7f : 0.25f);
    capH[i] -= 0.12f;
    if (capH[i] < 0) capH[i] = 0;
    if (barH[i] > capH[i]) capH[i] = barH[i];

    int x = 2 + i * 6;
    int segs = (int)(barH[i] + 0.5f);
    for (int s = 0; s < segs; s++) u8g2.drawBox(x, 48 - s * 3, 4, 2);
    if (segs == 0) u8g2.drawHLine(x, 49, 4);
    int c = (int)(capH[i] + 0.5f);
    if (c > segs && c > 0) u8g2.drawBox(x, 48 - (c - 1) * 3, 4, 2);
  }

  // --- вспышка иконки при play/pause ---
  uint32_t ft = now - flashStart;
  if (flashStart && ft < 500) {
    float e = ft < 150 ? ft / 150.0f : 1.0f;
    e = 1 - (1 - e) * (1 - e);
    int r = 3 + (int)(7 * e);
    if (ft > 350) r = 3 + (int)(7 * (500 - ft) / 150.0f);
    const int cx = 64, cy = 40;
    u8g2.setDrawColor(0);
    u8g2.drawDisc(cx, cy, r + 2);
    u8g2.setDrawColor(1);
    u8g2.drawDisc(cx, cy, r);
    if (r > 7) {
      u8g2.setDrawColor(0);
      if (flashPlay) drawPlay(cx - 3, cy - 4, 9);
      else           drawPause(cx - 4, cy - 4, 9);
      u8g2.setDrawColor(1);
    }
  }

  // --- нижняя строка: иконка, время, прогресс ---
  const char* em = errMsg;
  if (em[0]) {
    if ((now / 500) % 2 == 0) u8g2.drawTriangle(4, 53, 0, 61, 8, 61);
    u8g2.setFont(FONT_RU);
    u8g2.drawUTF8(12, 62, em);
  } else {
    if (playing) drawPlay(0, 53, 9);
    else         drawPause(0, 53, 9);

    uint32_t el = 0, tot = 0;
    float frac = 0;
    if (trackOk) {
      uint32_t ds = dataSize;
      uint32_t rem = remaining;
      if (rem > ds) rem = ds;
      el = (ds - rem) / 176400UL;           // 44100 * 2 канала * 2 байта
      tot = ds / 176400UL;
      frac = (float)(ds - rem) / (float)ds;
    }
    u8g2.setFont(FONT_SMALL);
    bool showTime = playing || ((now / 500) % 2 == 0);   // в паузе время мигает
    if (showTime) {
      snprintf(buf, sizeof(buf), "%02u:%02u", (unsigned)min(el / 60, 99UL), (unsigned)(el % 60));
      u8g2.drawStr(12, 61, buf);
    }
    snprintf(buf, sizeof(buf), "%02u:%02u", (unsigned)min(tot / 60, 99UL), (unsigned)(tot % 60));
    u8g2.drawStr(96, 61, buf);

    const int bx = 43, bw = 46;
    u8g2.drawHLine(bx, 57, bw);
    int fw = (int)(frac * bw);
    u8g2.drawBox(bx, 56, fw, 3);
    u8g2.drawDisc(bx + fw, 57, 3);
  }
}

// Всплывающая плашка сверху (громкость / подключено)
void drawOverlay(uint32_t now) {
  float target = (now < overlayUntil) ? 0 : -16;
  overlayY += (target - overlayY) * 0.35f;
  if (overlayY < -15) return;
  int y = (int)overlayY;

  u8g2.setDrawColor(0);
  u8g2.drawBox(0, y, 128, 16);
  u8g2.setDrawColor(1);
  u8g2.drawHLine(0, y + 15, 128);

  if (overlayKind == 1) {
    drawSpeaker(4, y + 3, volPct);
    u8g2.drawRFrame(24, y + 3, 78, 10, 3);
    int w = volPct * 74 / 100;
    if (w > 0) u8g2.drawBox(26, y + 5, w, 6);
    char buf[8];
    snprintf(buf, sizeof(buf), "%d%%", volPct);
    u8g2.setFont(FONT_SMALL);
    u8g2.drawStr(106, y + 11, buf);
  } else if (overlayKind == 2) {
    drawBT(22, y + 2, 1);
    u8g2.setFont(FONT_RU);
    u8g2.drawUTF8(34, y + 12, "Подключено");
  }
}

void draw(uint32_t now) {
  bool conn = a2dp.is_connected();
  if (conn && !wasConnected) {
    overlayKind = 2;
    overlayUntil = now + 1800;
  }
  wasConnected = conn;

  u8g2.clearBuffer();
  if (conn) drawPlayer(now);
  else      drawSearching(now);
  drawOverlay(now);
  u8g2.sendBuffer();
}

// ================== КНОПКИ ==================
const uint8_t btnPins[4] = {BTN_K1, BTN_K2, BTN_K3, BTN_K4};
bool btnDown[4] = {false, false, false, false};
uint32_t btnT[4] = {0, 0, 0, 0};
bool volLongDone = false;
uint32_t volRepeatT = 0;

void setVolumePct(int p) {
  volPct = constrain(p, 0, 100);
  a2dp.set_volume(volPct * 127 / 100);
  overlayKind = 1;
  overlayUntil = millis() + 1500;
}

void doAction(int i) {
  Serial.printf("Нажата K%d\n", i + 1);
  switch (i) {
    case 0:
      slideDir = -1;
      current = (current + trackCount - 1) % trackCount;
      reqLoad = true;
      break;
    case 1:
      slideDir = 1;
      current = (current + 1) % trackCount;
      reqLoad = true;
      break;
    case 2:
      playing = !playing;
      flashStart = millis() | 1;
      flashPlay = playing;
      break;
  }
}

void handleButtons() {
  uint32_t now = millis();
  for (int i = 0; i < 4; i++) {
    bool pressed = (digitalRead(btnPins[i]) == LOW);
    if (pressed && !btnDown[i] && now - btnT[i] > 40) {
      btnDown[i] = true;
      btnT[i] = now;
      if (i == 3) volLongDone = false;
      else doAction(i);
    } else if (!pressed && btnDown[i] && now - btnT[i] > 40) {
      btnDown[i] = false;
      btnT[i] = now;
      if (i == 3 && !volLongDone) setVolumePct(volPct + 10);   // короткое нажатие
    } else if (pressed && btnDown[i] && i == 3 && now - btnT[i] > 600) {
      // удержание K4 - громкость вниз (с повтором)
      if (!volLongDone || now - volRepeatT > 250) {
        volLongDone = true;
        volRepeatT = now;
        setVolumePct(volPct - 10);
      }
    }
  }
}

// ================== SETUP / LOOP ==================
void setup() {
  // Оптимизация энергопотребления для работы от Li-ion + MT3608 + TP4056
  setCpuFrequencyMhz(160);

  Serial.begin(115200);
  for (int i = 0; i < 4; i++) pinMode(btnPins[i], INPUT_PULLUP);

  u8g2.begin();
  u8g2.setContrast(180);             // ниже пиковый ток дисплея без потери яркости
  u8g2.setBusClock(400000);          // быстрый I2C - плавные анимации
  u8g2.enableUTF8Print();
  splash();

  message("Читаю карту...");
  if (!SD.begin(SD_CS)) {
    Serial.println("SD: ОШИБКА");
    errorScreen("SD: ошибка!", "карта/провода?");
  }
  Serial.println("SD: ok");
  scanTracks();
  if (trackCount == 0) {
    errorScreen("Нет .wav файлов", "в корне карты");
  }

  delay(150);                        // разделяем пусковой ток SD и радиомодуля BT
  // false = искать наушники по имени заново (удобно при первой привязке или смене гарнитуры)
  // После успешного подключения можно поменять на true для быстрого автоподключения по MAC
  a2dp.set_auto_reconnect(false);
  a2dp.set_ssid_callback(onFound);
  a2dp.set_data_callback_in_frames(getFrames);
  a2dp.set_volume(volPct * 127 / 100);
  a2dp.start(HEADPHONES_NAME);
}

void loop() {
  handleButtons();
  uint32_t now = millis();
  static uint32_t lastDraw = 0;
  if (now - lastDraw >= 33) {          // ~30 кадров/с
    lastDraw = now;
    draw(now);
  }
  delay(2);
}
