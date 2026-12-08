/*
 * CYD Game Boy — emulador dedicado ao Pokémon Red
 * Placa: ESP32-2432S028R "CYD" (versão com 2 portas USB)
 *
 * - Núcleo de emulação: Peanut-GB (peanut_gb.h, MIT) — baixe e coloque na pasta do sketch
 * - ROM e saves ficam no cartão SD (FAT32): /pokemon_red.gb  e  /pokemon_red.sav
 * - Tela em retrato (240x320): jogo em 1.5x (240x216) no topo, botões digitais embaixo
 * - Touch XPT2046 lido por bit-bang (não conflita com o SD nem com o display)
 *
 * Bibliotecas: LovyanGFX (lovyan03) + SD/SPI (já vêm com o core ESP32)
 */

#include <Arduino.h>
#include <SPI.h>
#include <SD.h>
#include "esp_heap_caps.h"

// ======================= CONFIGURAÇÃO =======================
#define PANEL_ST7789     1          // CYD "2 USB" costuma ser ST7789. Se a imagem sair errada, tente 0 (ILI9341)
#define PANEL_INVERT     0          // inverte cores do painel (ajuste se o fundo preto sair branco)
#define PANEL_RGB_ORDER  0          // troque para 1 se vermelho e azul estiverem trocados
#define TFT_ROTATION     0          // 0 = retrato; 2 = retrato de cabeça para baixo
#define TFT_SPI_FREQ     40000000   // se aparecer ruído na imagem, baixe para 27000000
#define SD_SPI_FREQ      25000000
#define USE_DMA          1          // 0 desliga o DMA do display (mais lento, mais compatível)
#define MAX_FRAMESKIP    2          // quadros pulados em sequência quando o ESP32 não acompanha
#define USE_GREEN_PALETTE 1         // 1 = verde clássico do Game Boy, 0 = tons de cinza
#define ROM_PATH         "/pokemon_red.gb"   // se não existir, usa o primeiro .gb da raiz do SD
#define EXIT_HOLD_MS     1500       // segurar SELECT por este tempo salva e reinicia (volta ao Launcher)

// ======================= PINOS DO CYD =======================
#define SD_SCK   18
#define SD_MISO  19
#define SD_MOSI  23
#define SD_CS     5

#define T_CLK    25
#define T_MOSI   32
#define T_MISO   39
#define T_CS     33
#define T_IRQ    36

// ======================= PEANUT-GB =======================
#define ENABLE_SOUND 0
#define ENABLE_LCD 1
#define PEANUT_GB_HIGH_LCD_ACCURACY 0
#define PEANUT_FULL_GBC_SUPPORT 0
#include "peanut_gb.h"

// ======================= DISPLAY (LovyanGFX) =======================
#define LGFX_USE_V1
#include <LovyanGFX.hpp>

class LGFX : public lgfx::LGFX_Device {
#if PANEL_ST7789
  lgfx::Panel_ST7789 _panel;
#else
  lgfx::Panel_ILI9341 _panel;
#endif
  lgfx::Bus_SPI _bus;
  lgfx::Light_PWM _light;

public:
  LGFX() {
    {
      auto cfg = _bus.config();
      cfg.spi_host = SPI2_HOST;          // HSPI: só o display. O SD usa a VSPI.
      cfg.spi_mode = 0;
      cfg.freq_write = TFT_SPI_FREQ;
      cfg.freq_read = 16000000;
      cfg.spi_3wire = false;
      cfg.use_lock = true;
      cfg.dma_channel = SPI_DMA_CH_AUTO;
      cfg.pin_sclk = 14;
      cfg.pin_mosi = 13;
      cfg.pin_miso = 12;
      cfg.pin_dc = 2;
      _bus.config(cfg);
      _panel.setBus(&_bus);
    }
    {
      auto cfg = _panel.config();
      cfg.pin_cs = 15;
      cfg.pin_rst = -1;
      cfg.pin_busy = -1;
      cfg.memory_width = 240;
      cfg.memory_height = 320;
      cfg.panel_width = 240;
      cfg.panel_height = 320;
      cfg.offset_x = 0;
      cfg.offset_y = 0;
      cfg.offset_rotation = 0;
      cfg.dummy_read_pixel = 8;
      cfg.dummy_read_bits = 1;
      cfg.readable = false;
      cfg.invert = PANEL_INVERT;
      cfg.rgb_order = PANEL_RGB_ORDER;
      cfg.dlen_16bit = false;
      cfg.bus_shared = false;
      _panel.config(cfg);
    }
    {
      auto cfg = _light.config();
      cfg.pin_bl = 21;
      cfg.invert = false;
      cfg.freq = 44100;
      cfg.pwm_channel = 7;
      _light.config(cfg);
      _panel.setLight(&_light);
    }
    setPanel(&_panel);
  }
};

static LGFX tft;

// ======================= LAYOUT (retrato 240x320) =======================
//  y=0..215    jogo (160x144 escalado 1.5x => 240x216)
//  y=216..319  botões digitais
#define SRC_W        160
#define SRC_H        144
#define DST_W        240
#define DST_H        216
#define STRIP_SRC    8     // linhas do GB por faixa enviada ao display
#define STRIP_DST    12    // 8 * 1.5

#define DPAD_CX      48
#define DPAD_CY      274
#define DPAD_CELL    28
#define DPAD_ZONE    58    // raio de toque do D-pad

#define BTN_A_X      212
#define BTN_A_Y      262
#define BTN_B_X      170
#define BTN_B_Y      282
#define BTN_R        22
#define BTN_ZONE     32

#define PILL_W       48
#define PILL_H       22
#define PILL_Y       222
#define SELECT_X     76
#define START_X      132

// Bits do joypad do Peanut-GB (nível 0 = pressionado)
#define BTN_A        0x01
#define BTN_B        0x02
#define BTN_SELECT   0x04
#define BTN_START    0x08
#define BTN_RIGHT    0x10
#define BTN_LEFT     0x20
#define BTN_UP       0x40
#define BTN_DOWN     0x80

static uint16_t C_BG, C_BTN, C_BTN_ON, C_AB, C_AB_ON, C_TXT;

// ======================= ESTADO GLOBAL =======================
static SPIClass sdSPI(VSPI);

static struct gb_s *gb = nullptr;

// --- ROM com cache de bancos de 16KB ---
#define BANK_SIZE   0x4000
#define MAX_SLOTS   24
struct RomSlot { int32_t bank; uint32_t stamp; uint8_t *data; };
static RomSlot slots[MAX_SLOTS];
static int numSlots = 0;
static uint8_t *bank0 = nullptr;
static RomSlot *curSlot = nullptr;
static uint32_t stampClock = 0;
static File romFile;
static uint32_t romSize = 0;
static String romPath, savePath;

// --- Save (RAM do cartucho) ---
static uint8_t *cartRam = nullptr;
static uint32_t saveSize = 0;
static volatile bool saveDirty = false;
static volatile uint32_t lastSramWrite = 0;

// --- Vídeo ---
static uint16_t *stripBuf[2] = {nullptr, nullptr};
static int stripCur = 0;
static uint16_t pal[4];                 // já com bytes trocados (big-endian) para o painel
static bool renderThisFrame = true;

// --- Touch ---
struct TouchCal { uint32_t magic; int32_t swap; int32_t ax0, ax1, ay0, ay1; };
static TouchCal cal;
#define CAL_MAGIC 0xCAFE0001u
#define CAL_FILE  "/cyd_touch.cal"
#define CAL_X0 20
#define CAL_X1 220
#define CAL_Y0 20
#define CAL_Y1 300

// ======================= UTILITÁRIOS DE TELA =======================
static void fatal(const char *l1, const char *l2 = "", const char *l3 = "") {
  tft.fillScreen(tft.color565(120, 0, 0));
  tft.setFont(&fonts::Font2);
  tft.setTextColor(TFT_WHITE, tft.color565(120, 0, 0));
  tft.setTextDatum(textdatum_t::top_left);
  tft.drawString(l1, 8, 60);
  tft.drawString(l2, 8, 90);
  tft.drawString(l3, 8, 120);
  Serial.printf("ERRO: %s %s %s\n", l1, l2, l3);
  while (true) delay(1000);
}

static void msg(const char *l1, const char *l2 = "") {
  tft.fillScreen(TFT_BLACK);
  tft.setFont(&fonts::Font2);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.setTextDatum(textdatum_t::top_left);
  tft.drawString(l1, 8, 120);
  tft.drawString(l2, 8, 146);
}

// ======================= TOUCH (XPT2046 por bit-bang) =======================
static uint16_t xptRead(uint8_t cmd) {
  digitalWrite(T_CS, LOW);
  for (int i = 7; i >= 0; i--) {
    digitalWrite(T_MOSI, (cmd >> i) & 1);
    digitalWrite(T_CLK, HIGH);
    digitalWrite(T_CLK, LOW);
  }
  uint16_t v = 0;
  for (int i = 0; i < 16; i++) {
    digitalWrite(T_CLK, HIGH);
    v = (v << 1) | (digitalRead(T_MISO) ? 1 : 0);
    digitalWrite(T_CLK, LOW);
  }
  digitalWrite(T_CS, HIGH);
  return (v >> 3) & 0x0FFF;
}

static int med3(int a, int b, int c) {
  if (a > b) { int t = a; a = b; b = t; }
  if (b > c) { b = c; }
  return a > b ? a : b;
}

static bool readRaw(int &rx, int &ry) {
  if (digitalRead(T_IRQ) != LOW) return false;
  int xs[3], ys[3];
  for (int i = 0; i < 3; i++) {
    ys[i] = xptRead(0x90);
    xs[i] = xptRead(0xD0);
  }
  if (digitalRead(T_IRQ) != LOW) return false;
  rx = med3(xs[0], xs[1], xs[2]);
  ry = med3(ys[0], ys[1], ys[2]);
  if (rx <= 0 || rx >= 4095 || ry <= 0 || ry >= 4095) return false;
  return true;
}

static void drawCross(int x, int y, uint16_t c) {
  tft.drawFastHLine(x - 12, y, 25, c);
  tft.drawFastVLine(x, y - 12, 25, c);
  tft.drawCircle(x, y, 6, c);
}

static void captureTarget(int tx, int ty, int &rx, int &ry) {
  tft.fillScreen(TFT_BLACK);
  tft.setFont(&fonts::Font2);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.setTextDatum(textdatum_t::middle_center);
  tft.drawString("Calibracao do toque", 120, 150);
  tft.drawString("Toque no centro da cruz", 120, 172);
  drawCross(tx, ty, TFT_GREEN);

  while (digitalRead(T_IRQ) == LOW) delay(10);
  delay(250);
  while (true) {
    while (digitalRead(T_IRQ) != LOW) delay(10);
    delay(120);
    long sx = 0, sy = 0;
    int n = 0;
    for (int i = 0; i < 20; i++) {
      int x, y;
      if (readRaw(x, y)) { sx += x; sy += y; n++; }
      delay(8);
    }
    if (n >= 8) { rx = sx / n; ry = sy / n; break; }
  }
  tft.fillScreen(TFT_BLACK);
}

static bool saveCal() {
  File f = SD.open(CAL_FILE, FILE_WRITE);
  if (!f) return false;
  size_t w = f.write((const uint8_t *)&cal, sizeof(cal));
  f.close();
  return w == sizeof(cal);
}

static bool loadCal() {
  if (!SD.exists(CAL_FILE)) return false;
  File f = SD.open(CAL_FILE, FILE_READ);
  if (!f) return false;
  size_t r = f.read((uint8_t *)&cal, sizeof(cal));
  f.close();
  return r == sizeof(cal) && cal.magic == CAL_MAGIC &&
         cal.ax0 != cal.ax1 && cal.ay0 != cal.ay1;
}

static void runCalibration() {
  while (true) {
    int tlx, tly, trx, try_, blx, bly;
    captureTarget(CAL_X0, CAL_Y0, tlx, tly);
    captureTarget(CAL_X1, CAL_Y0, trx, try_);
    captureTarget(CAL_X0, CAL_Y1, blx, bly);

    // Qual eixo bruto varia quando andamos no eixo X da tela?
    bool swap = abs(trx - tlx) < abs(try_ - tly);
    int aTL = swap ? tly : tlx, aTR = swap ? try_ : trx;
    int bTL = swap ? tlx : tly, bBL = swap ? blx : bly;

    if (abs(aTR - aTL) < 300 || abs(bBL - bTL) < 300) {
      msg("Calibracao invalida", "Tente de novo");
      delay(1200);
      continue;
    }
    cal.magic = CAL_MAGIC;
    cal.swap = swap ? 1 : 0;
    cal.ax0 = aTL; cal.ax1 = aTR;
    cal.ay0 = bTL; cal.ay1 = bBL;
    saveCal();
    return;
  }
}

static void rawToScreen(int rx, int ry, int &sx, int &sy) {
  int a = cal.swap ? ry : rx;
  int b = cal.swap ? rx : ry;
  sx = CAL_X0 + (int32_t)(a - cal.ax0) * (CAL_X1 - CAL_X0) / (cal.ax1 - cal.ax0);
  sy = CAL_Y0 + (int32_t)(b - cal.ay0) * (CAL_Y1 - CAL_Y0) / (cal.ay1 - cal.ay0);
}

static inline bool inRect(int x, int y, int rx, int ry, int rw, int rh) {
  return x >= rx && x < rx + rw && y >= ry && y < ry + rh;
}
static inline int dist2(int x1, int y1, int x2, int y2) {
  int dx = x1 - x2, dy = y1 - y2;
  return dx * dx + dy * dy;
}

// Converte o toque atual na máscara do joypad (nível 0 = pressionado)
static uint8_t readInput() {
  uint8_t m = 0xFF;
  int rx, ry;
  if (!readRaw(rx, ry)) return m;
  int x, y;
  rawToScreen(rx, ry, x, y);

  // Start / Select
  if (inRect(x, y, SELECT_X - 6, PILL_Y - 6, PILL_W + 12, PILL_H + 12)) return m & ~BTN_SELECT;
  if (inRect(x, y, START_X - 6, PILL_Y - 6, PILL_W + 12, PILL_H + 12)) return m & ~BTN_START;

  // A / B (vence o mais próximo)
  int dA = dist2(x, y, BTN_A_X, BTN_A_Y);
  int dB = dist2(x, y, BTN_B_X, BTN_B_Y);
  const int z2 = BTN_ZONE * BTN_ZONE;
  if (dA <= z2 || dB <= z2) {
    return (dA <= dB) ? (m & ~BTN_A) : (m & ~BTN_B);
  }

  // D-pad (8 direções por ângulo)
  int dx = x - DPAD_CX, dy = y - DPAD_CY;
  int d2 = dx * dx + dy * dy;
  if (d2 > 6 * 6 && d2 <= DPAD_ZONE * DPAD_ZONE) {
    int adx = abs(dx), ady = abs(dy);
    if (adx * 10 > ady * 4) m &= (dx > 0) ? ~BTN_RIGHT : ~BTN_LEFT;
    if (ady * 10 > adx * 4) m &= (dy > 0) ? ~BTN_DOWN : ~BTN_UP;
  }
  return m;
}

// ======================= DESENHO DOS BOTÕES =======================
static void arrow(int cx, int cy, int dir, uint16_t c) {
  // dir: 0 cima, 1 baixo, 2 esquerda, 3 direita
  switch (dir) {
    case 0: tft.fillTriangle(cx, cy - 6, cx - 6, cy + 5, cx + 6, cy + 5, c); break;
    case 1: tft.fillTriangle(cx, cy + 6, cx - 6, cy - 5, cx + 6, cy - 5, c); break;
    case 2: tft.fillTriangle(cx - 6, cy, cx + 5, cy - 6, cx + 5, cy + 6, c); break;
    case 3: tft.fillTriangle(cx + 6, cy, cx - 5, cy - 6, cx - 5, cy + 6, c); break;
  }
}

static void drawDpad(uint8_t m) {
  const int c = DPAD_CELL, x = DPAD_CX, y = DPAD_CY;
  bool up = !(m & BTN_UP), dn = !(m & BTN_DOWN), lf = !(m & BTN_LEFT), rt = !(m & BTN_RIGHT);
  tft.fillRect(x - c / 2, y - c / 2, c, c, C_BTN);
  tft.fillRoundRect(x - c / 2, y - c / 2 - c, c, c, 5, up ? C_BTN_ON : C_BTN);
  tft.fillRoundRect(x - c / 2, y + c / 2,     c, c, 5, dn ? C_BTN_ON : C_BTN);
  tft.fillRoundRect(x - c / 2 - c, y - c / 2, c, c, 5, lf ? C_BTN_ON : C_BTN);
  tft.fillRoundRect(x + c / 2,     y - c / 2, c, c, 5, rt ? C_BTN_ON : C_BTN);
  arrow(x, y - c, 0, C_TXT);
  arrow(x, y + c, 1, C_TXT);
  arrow(x - c, y, 2, C_TXT);
  arrow(x + c, y, 3, C_TXT);
}

static void drawRound(int cx, int cy, const char *label, bool on) {
  tft.fillCircle(cx, cy, BTN_R, on ? C_AB_ON : C_AB);
  tft.setTextColor(C_TXT);
  tft.drawString(label, cx, cy);
}

static void drawPill(int x, const char *label, bool on) {
  tft.fillRoundRect(x, PILL_Y, PILL_W, PILL_H, 10, on ? C_BTN_ON : C_BTN);
  tft.setTextColor(C_TXT);
  tft.drawString(label, x + PILL_W / 2, PILL_Y + PILL_H / 2);
}

static void drawControls(uint8_t m) {
  tft.setFont(&fonts::Font2);
  tft.setTextDatum(textdatum_t::middle_center);
  drawDpad(m);
  drawRound(BTN_A_X, BTN_A_Y, "A", !(m & BTN_A));
  drawRound(BTN_B_X, BTN_B_Y, "B", !(m & BTN_B));
  drawPill(SELECT_X, "SELECT", !(m & BTN_SELECT));
  drawPill(START_X, "START", !(m & BTN_START));
}

static void saveDot(bool on) {
  tft.fillCircle(230, 226, 4, on ? tft.color565(255, 60, 60) : C_BG);
}

static void drawUI() {
  C_BG     = tft.color565(22, 22, 30);
  C_BTN    = tft.color565(72, 72, 90);
  C_BTN_ON = tft.color565(150, 150, 185);
  C_AB     = tft.color565(150, 30, 80);
  C_AB_ON  = tft.color565(225, 80, 135);
  C_TXT    = tft.color565(235, 235, 245);
  tft.fillScreen(TFT_BLACK);
  tft.fillRect(0, DST_H, 240, 320 - DST_H, C_BG);
  drawControls(0xFF);
}

// ======================= ROM / SAVE =======================
static RomSlot *loadBank(uint32_t bank) {
  for (int i = 0; i < numSlots; i++) {
    if (slots[i].bank == (int32_t)bank) { slots[i].stamp = ++stampClock; return &slots[i]; }
  }
  RomSlot *v = &slots[0];
  for (int i = 1; i < numSlots; i++) if (slots[i].stamp < v->stamp) v = &slots[i];
  romFile.seek((uint32_t)bank * BANK_SIZE);
  int n = romFile.read(v->data, BANK_SIZE);
  if (n < BANK_SIZE) memset(v->data + (n > 0 ? n : 0), 0xFF, BANK_SIZE - (n > 0 ? n : 0));
  v->bank = bank;
  v->stamp = ++stampClock;
  return v;
}

static uint8_t gb_rom_read(struct gb_s *, const uint_fast32_t addr) {
  if (addr < BANK_SIZE) return bank0[addr];
  uint32_t bank = addr >> 14;
  RomSlot *s = curSlot;
  if (s->bank != (int32_t)bank) { s = loadBank(bank); curSlot = s; }
  return s->data[addr & (BANK_SIZE - 1)];
}

static uint8_t gb_cart_ram_read(struct gb_s *, const uint_fast32_t addr) {
  return cartRam[addr];
}

static void gb_cart_ram_write(struct gb_s *, const uint_fast32_t addr, const uint8_t val) {
  if (cartRam[addr] != val) {
    cartRam[addr] = val;
    saveDirty = true;
    lastSramWrite = millis();
  }
}

static bool writeSave() {
  String tmp = savePath + ".tmp";
  String bak = savePath + ".bak";
  File f = SD.open(tmp.c_str(), FILE_WRITE);
  if (!f) return false;
  size_t w = f.write(cartRam, saveSize);
  f.close();
  if (w != saveSize) { SD.remove(tmp.c_str()); return false; }
  if (SD.exists(savePath.c_str())) {
    SD.remove(bak.c_str());
    SD.rename(savePath.c_str(), bak.c_str());
  }
  return SD.rename(tmp.c_str(), savePath.c_str());
}

static bool readSaveFile(const String &path) {
  if (!SD.exists(path.c_str())) return false;
  File f = SD.open(path.c_str(), FILE_READ);
  if (!f) return false;
  size_t n = f.size();
  if (n > saveSize) n = saveSize;
  size_t r = f.read(cartRam, n);
  f.close();
  return r == n && n > 0;
}

static void loadSave() {
  if (readSaveFile(savePath)) { Serial.println("Save carregado"); return; }
  if (readSaveFile(savePath + ".bak")) { Serial.println("Save carregado do backup"); return; }
  Serial.println("Nenhum save encontrado (jogo novo)");
}

static void doSave() {
  saveDot(true);
  bool ok = writeSave();
  saveDirty = false;
  saveDot(false);
  Serial.println(ok ? "Save gravado" : "FALHA ao gravar save");
}

static bool findRom() {
  if (SD.exists(ROM_PATH)) { romPath = ROM_PATH; return true; }
  File root = SD.open("/");
  if (!root) return false;
  while (true) {
    File f = root.openNextFile();
    if (!f) break;
    String n = f.name();
    bool dir = f.isDirectory();
    f.close();
    if (dir) continue;
    int p = n.lastIndexOf('/');
    String base = n.substring(p + 1);
    if (base.startsWith(".")) continue;
    String low = base;
    low.toLowerCase();
    if (low.endsWith(".gb")) {
      romPath = "/" + base;
      root.close();
      return true;
    }
  }
  root.close();
  return false;
}

static void gb_error(struct gb_s *, const enum gb_error_e err, const uint16_t addr) {
  Serial.printf("Erro do emulador %d em 0x%04X\n", (int)err, addr);
  if (saveDirty) writeSave();
  char b[40];
  snprintf(b, sizeof(b), "Codigo %d  addr 0x%04X", (int)err, addr);
  fatal("Erro no emulador", b, "Reinicie a placa");
}

// ======================= VÍDEO =======================
static void setupPalette() {
#if USE_GREEN_PALETTE
  const uint8_t rgb[4][3] = {{224, 248, 208}, {136, 192, 112}, {52, 104, 86}, {8, 24, 32}};
#else
  const uint8_t rgb[4][3] = {{245, 245, 245}, {170, 170, 170}, {85, 85, 85}, {10, 10, 10}};
#endif
  for (int i = 0; i < 4; i++) {
    uint16_t c = ((rgb[i][0] & 0xF8) << 8) | ((rgb[i][1] & 0xFC) << 3) | (rgb[i][2] >> 3);
    pal[i] = (c >> 8) | (c << 8);    // bytes trocados: formato do fio do painel
  }
}

// Chamada pelo Peanut-GB a cada linha (0..143). Escala 1.5x: 2 linhas -> 3 linhas; 2 colunas -> 3 colunas
static void lcd_draw_line(struct gb_s *, const uint8_t *px, const uint_fast8_t line) {
  if (!renderThisFrame) return;
  uint16_t *base = stripBuf[stripCur];
  const uint32_t j = line & 7;                         // linha dentro da faixa
  const uint32_t r = (j >> 1) * 3 + ((j & 1) ? 2 : 0); // linha de destino
  uint16_t *row = base + r * DST_W;
  for (int k = 0; k < SRC_W / 2; k++) {
    uint16_t a = pal[px[2 * k] & 3];
    uint16_t b = pal[px[2 * k + 1] & 3];
    row[3 * k] = a;
    row[3 * k + 1] = a;
    row[3 * k + 2] = b;
  }
  if (!(j & 1)) memcpy(row + DST_W, row, DST_W * 2);   // linhas pares ocupam 2 linhas de destino
  if (j == 7) {
    int y0 = (line >> 3) * STRIP_DST;
#if USE_DMA
    tft.waitDMA();
    tft.pushImageDMA(0, y0, DST_W, STRIP_DST, (const lgfx::swap565_t *)base);
#else
    tft.pushImage(0, y0, DST_W, STRIP_DST, (const lgfx::swap565_t *)base);
#endif
    stripCur ^= 1;
  }
}

// ======================= SETUP =======================
static void colorTest() {
  tft.fillScreen(TFT_BLACK);
  tft.fillRect(0, 0, 240, 40, TFT_RED);
  tft.fillRect(0, 40, 240, 40, TFT_GREEN);
  tft.fillRect(0, 80, 240, 40, TFT_BLUE);
  tft.setFont(&fonts::Font2);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.setTextDatum(textdatum_t::top_left);
  tft.drawString("Cores corretas? R / G / B", 8, 140);
  tft.drawString("Texto branco, fundo preto?", 8, 162);
  tft.drawString("Senao ajuste no .ino:", 8, 190);
  tft.drawString("PANEL_INVERT / RGB_ORDER", 8, 212);
  tft.drawString("Toque agora p/ recalibrar", 8, 250);
}

void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println("\nCYD Game Boy - Pokemon Red");

  pinMode(T_CLK, OUTPUT);
  pinMode(T_MOSI, OUTPUT);
  pinMode(T_MISO, INPUT);
  pinMode(T_CS, OUTPUT);
  pinMode(T_IRQ, INPUT);
  digitalWrite(T_CS, HIGH);
  digitalWrite(T_CLK, LOW);

  tft.init();
  tft.setRotation(TFT_ROTATION);
  tft.setBrightness(220);

  // Teste de cores + janela para pedir recalibração do touch
  colorTest();
  bool forceCal = false;
  uint32_t t0 = millis();
  while (millis() - t0 < 2500) {
    if (digitalRead(T_IRQ) == LOW) { forceCal = true; break; }
    delay(10);
  }

  // SD
  msg("Iniciando cartao SD...");
  sdSPI.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);
  if (!SD.begin(SD_CS, sdSPI, SD_SPI_FREQ)) {
    fatal("Cartao SD nao encontrado", "Use FAT32 (nao exFAT)", "e reinicie a placa");
  }

  // Touch
  if (forceCal || !loadCal()) runCalibration();

  // ROM
  if (!findRom()) fatal("ROM nao encontrada", "Coloque pokemon_red.gb", "na raiz do cartao SD");
  romFile = SD.open(romPath.c_str(), FILE_READ);
  if (!romFile) fatal("Nao abriu a ROM", romPath.c_str());
  romSize = romFile.size();
  if (romSize < 0x8000) fatal("ROM invalida", "Arquivo muito pequeno");
  uint32_t romBanks = romSize / BANK_SIZE;
  Serial.printf("ROM: %s (%u KB)\n", romPath.c_str(), (unsigned)(romSize / 1024));

  savePath = romPath.substring(0, romPath.lastIndexOf('.')) + ".sav";

  // Memória
  gb = (struct gb_s *)heap_caps_calloc(1, sizeof(struct gb_s), MALLOC_CAP_8BIT);
  bank0 = (uint8_t *)heap_caps_malloc(BANK_SIZE, MALLOC_CAP_8BIT);
  cartRam = (uint8_t *)heap_caps_calloc(1, 32768, MALLOC_CAP_8BIT);
  stripBuf[0] = (uint16_t *)heap_caps_malloc(DST_W * STRIP_DST * 2, MALLOC_CAP_DMA);
  stripBuf[1] = (uint16_t *)heap_caps_malloc(DST_W * STRIP_DST * 2, MALLOC_CAP_DMA);
  if (!gb || !bank0 || !cartRam || !stripBuf[0] || !stripBuf[1]) fatal("Sem memoria", "(alocacao inicial)");

  // Cache de bancos: usa a memória livre, deixando ~60KB de folga
  size_t freeHeap = heap_caps_get_free_size(MALLOC_CAP_8BIT);
  int want = freeHeap > 60000 ? (int)((freeHeap - 60000) / BANK_SIZE) : 0;
  if (want > MAX_SLOTS) want = MAX_SLOTS;
  if (want > (int)romBanks - 1) want = (int)romBanks - 1;
  for (int i = 0; i < want; i++) {
    uint8_t *d = (uint8_t *)heap_caps_malloc(BANK_SIZE, MALLOC_CAP_8BIT);
    if (!d) break;
    slots[numSlots].bank = -1;
    slots[numSlots].stamp = 0;
    slots[numSlots].data = d;
    numSlots++;
  }
  if (numSlots < 4) fatal("Memoria insuficiente", "para o cache da ROM");
  curSlot = &slots[0];
  Serial.printf("Cache de ROM: %d bancos (%d KB)\n", numSlots, numSlots * 16);

  romFile.seek(0);
  romFile.read(bank0, BANK_SIZE);

  // Título do cartucho (0x134..0x143)
  char title[17];
  memcpy(title, bank0 + 0x134, 16);
  title[16] = 0;
  for (int i = 0; i < 16; i++) if (title[i] < 32 || title[i] > 126) title[i] = 0;
  Serial.printf("Titulo: %s\n", title);

  enum gb_init_error_e ret = gb_init(gb, &gb_rom_read, &gb_cart_ram_read, &gb_cart_ram_write, &gb_error, nullptr);
  if (ret != GB_INIT_NO_ERROR) {
    char b[32];
    snprintf(b, sizeof(b), "Codigo %d", (int)ret);
    fatal("Falha ao iniciar o Game Boy", b, "ROM correta?");
  }

  saveSize = gb_get_save_size(gb);
  if (saveSize > 32768) fatal("Save maior que 32KB", "nao suportado");
  Serial.printf("Tamanho do save: %u bytes\n", (unsigned)saveSize);
  if (saveSize > 0) loadSave();

  setupPalette();
  gb_init_lcd(gb, &lcd_draw_line);
  gb->direct.joypad = 0xFF;

  drawUI();
  Serial.printf("Heap livre apos init: %u\n", (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
}

// ======================= SAIR PARA O LAUNCHER =======================
// Salva e reinicia a placa. Com o Launcher instalado, o reinício mostra a tela inicial dele.
static void exitToLauncher() {
  if (saveDirty && saveSize > 0) writeSave();
  msg("Salvo.", "Voltando ao Launcher...");
  delay(600);
  ESP.restart();
}

// ======================= LOOP PRINCIPAL =======================
void loop() {
  static const uint32_t FRAME_US = 16743;   // 59.73 Hz
  static uint32_t nextFrame = micros();
  static uint8_t skipCount = 0;
  static uint8_t lastMask = 0xFF;
  static uint32_t statT = millis(), statFrames = 0, statDrawn = 0;

  // Entrada
  uint8_t mask = readInput();
  if (mask != lastMask) {
    drawControls(mask);
    lastMask = mask;
  }
  gb->direct.joypad = mask;

  // Segurar SELECT sozinho por EXIT_HOLD_MS = sair (salva e reinicia)
  static uint32_t selSince = 0;
  if (!(mask & BTN_SELECT)) {
    if (selSince == 0) selSince = millis();
    else if (millis() - selSince > EXIT_HOLD_MS) exitToLauncher();
  } else {
    selSince = 0;
  }

  // Um quadro de emulação
  renderThisFrame = (skipCount == 0);
  if (renderThisFrame) {
    tft.startWrite();
    gb_run_frame(gb);
#if USE_DMA
    tft.waitDMA();
#endif
    tft.endWrite();
    statDrawn++;
  } else {
    gb_run_frame(gb);
  }
  statFrames++;

  // Grava o save depois de 2 s sem escritas na SRAM
  if (saveDirty && saveSize > 0 && (millis() - lastSramWrite) > 2000) doSave();

  // Controle de tempo + pulo de quadros
  nextFrame += FRAME_US;
  int32_t d = (int32_t)(nextFrame - micros());
  if (d > 0) {
    skipCount = 0;
    if (d > 2000) delay((d - 1000) / 1000);
    while ((int32_t)(nextFrame - micros()) > 0) { }
  } else {
    if (d < -(int32_t)(FRAME_US * 3)) { nextFrame = micros(); skipCount = 0; }
    else skipCount = (skipCount < MAX_FRAMESKIP) ? skipCount + 1 : 0;
  }

  // Estatística no Serial a cada 3 s
  if (millis() - statT >= 3000) {
    Serial.printf("emulados %.1f/s  desenhados %.1f/s  (100%% = 59.7)\n",
                  statFrames * 1000.0f / (millis() - statT),
                  statDrawn * 1000.0f / (millis() - statT));
    statT = millis();
    statFrames = statDrawn = 0;
  }
}
