/*
 * Display driver for M5Stack Atom S3 / S3R — Implementation
 *
 * GC9107 128×128 RGB565 LCD driven over SPI.
 * Framebuffer is double-buffered in internal DMA-capable RAM when
 * possible, falling back to regular malloc.
 *
 * Hardware variants:
 *   Atom S3R – MOSI:21 CLK:15 CS:14 DC:42 RST:48  BL: I2C 0x30
 *   Atom S3  – MOSI:21 CLK:17 CS:15 DC:33 RST:34  BL: GPIO 16
 *
 * Pin assignments come from Kconfig (Display & Button menu).
 */
#include "display.h"
#include "tuya_state.h"
#include "macon_faults.h"
#include "playback.h"
#include "wifi_manager.h"

#include "esp_log.h"
#include "esp_app_desc.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_vendor.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>
#include <stdio.h>
#include <algorithm>

static const char* TAG = "display";

// ============================================================================
// LCD constants
// ============================================================================

static constexpr int LCD_W = 128;
static constexpr int LCD_H = 128;
static constexpr int CHAR_W = 6;         // 5 pixels + 1 gap
static constexpr int CHAR_H = 9;         // 7 pixels + 2 gap

// ── Colours (RGB565, byte-swapped for big-endian SPI) ──────────────────
static inline constexpr uint16_t swap16(uint16_t v) {
    return (v >> 8) | (v << 8);
}

static constexpr uint16_t COL_BLACK     = 0x0000;
static constexpr uint16_t COL_WHITE     = swap16(0xFFFF);
static constexpr uint16_t COL_RED       = swap16(0xF800);
static constexpr uint16_t COL_GREEN     = swap16(0x07E0);
static constexpr uint16_t COL_BLUE      = swap16(0x001F);
static constexpr uint16_t COL_CYAN      = swap16(0x07FF);
static constexpr uint16_t COL_YELLOW    = swap16(0xFFE0);
static constexpr uint16_t COL_ORANGE    = swap16(0xFD20);
static constexpr uint16_t COL_GRAY      = swap16(0x8410);
static constexpr uint16_t COL_DARK_GRAY = swap16(0x4208);
static constexpr uint16_t COL_DARK_BLUE = swap16(0x0010);

// ============================================================================
// 5×7 bitmap font (ASCII 32–126)
// ============================================================================

// clang-format off
static const uint8_t FONT_5x7[] = {
    0x00,0x00,0x00,0x00,0x00, // 32  (space)
    0x00,0x00,0x5F,0x00,0x00, // 33  !
    0x00,0x07,0x00,0x07,0x00, // 34  "
    0x14,0x7F,0x14,0x7F,0x14, // 35  #
    0x24,0x2A,0x7F,0x2A,0x12, // 36  $
    0x23,0x13,0x08,0x64,0x62, // 37  %
    0x36,0x49,0x55,0x22,0x50, // 38  &
    0x00,0x05,0x03,0x00,0x00, // 39  '
    0x00,0x1C,0x22,0x41,0x00, // 40  (
    0x00,0x41,0x22,0x1C,0x00, // 41  )
    0x08,0x2A,0x1C,0x2A,0x08, // 42  *
    0x08,0x08,0x3E,0x08,0x08, // 43  +
    0x00,0x50,0x30,0x00,0x00, // 44  ,
    0x08,0x08,0x08,0x08,0x08, // 45  -
    0x00,0x60,0x60,0x00,0x00, // 46  .
    0x20,0x10,0x08,0x04,0x02, // 47  /
    0x3E,0x51,0x49,0x45,0x3E, // 48  0
    0x00,0x42,0x7F,0x40,0x00, // 49  1
    0x42,0x61,0x51,0x49,0x46, // 50  2
    0x21,0x41,0x45,0x4B,0x31, // 51  3
    0x18,0x14,0x12,0x7F,0x10, // 52  4
    0x27,0x45,0x45,0x45,0x39, // 53  5
    0x3C,0x4A,0x49,0x49,0x30, // 54  6
    0x01,0x71,0x09,0x05,0x03, // 55  7
    0x36,0x49,0x49,0x49,0x36, // 56  8
    0x06,0x49,0x49,0x29,0x1E, // 57  9
    0x00,0x36,0x36,0x00,0x00, // 58  :
    0x00,0x56,0x36,0x00,0x00, // 59  ;
    0x00,0x08,0x14,0x22,0x41, // 60  <
    0x14,0x14,0x14,0x14,0x14, // 61  =
    0x41,0x22,0x14,0x08,0x00, // 62  >
    0x02,0x01,0x51,0x09,0x06, // 63  ?
    0x32,0x49,0x79,0x41,0x3E, // 64  @
    0x7E,0x11,0x11,0x11,0x7E, // 65  A
    0x7F,0x49,0x49,0x49,0x36, // 66  B
    0x3E,0x41,0x41,0x41,0x22, // 67  C
    0x7F,0x41,0x41,0x22,0x1C, // 68  D
    0x7F,0x49,0x49,0x49,0x41, // 69  E
    0x7F,0x09,0x09,0x01,0x01, // 70  F
    0x3E,0x41,0x41,0x51,0x32, // 71  G
    0x7F,0x08,0x08,0x08,0x7F, // 72  H
    0x00,0x41,0x7F,0x41,0x00, // 73  I
    0x20,0x40,0x41,0x3F,0x01, // 74  J
    0x7F,0x08,0x14,0x22,0x41, // 75  K
    0x7F,0x40,0x40,0x40,0x40, // 76  L
    0x7F,0x02,0x04,0x02,0x7F, // 77  M
    0x7F,0x04,0x08,0x10,0x7F, // 78  N
    0x3E,0x41,0x41,0x41,0x3E, // 79  O
    0x7F,0x09,0x09,0x09,0x06, // 80  P
    0x3E,0x41,0x51,0x21,0x5E, // 81  Q
    0x7F,0x09,0x19,0x29,0x46, // 82  R
    0x46,0x49,0x49,0x49,0x31, // 83  S
    0x01,0x01,0x7F,0x01,0x01, // 84  T
    0x3F,0x40,0x40,0x40,0x3F, // 85  U
    0x1F,0x20,0x40,0x20,0x1F, // 86  V
    0x3F,0x40,0x38,0x40,0x3F, // 87  W
    0x63,0x14,0x08,0x14,0x63, // 88  X
    0x07,0x08,0x70,0x08,0x07, // 89  Y
    0x61,0x51,0x49,0x45,0x43, // 90  Z
    0x00,0x00,0x7F,0x41,0x41, // 91  [
    0x02,0x04,0x08,0x10,0x20, // 92  backslash
    0x41,0x41,0x7F,0x00,0x00, // 93  ]
    0x04,0x02,0x01,0x02,0x04, // 94  ^
    0x40,0x40,0x40,0x40,0x40, // 95  _
    0x00,0x01,0x02,0x04,0x00, // 96  `
    0x20,0x54,0x54,0x54,0x78, // 97  a
    0x7F,0x48,0x44,0x44,0x38, // 98  b
    0x38,0x44,0x44,0x44,0x20, // 99  c
    0x38,0x44,0x44,0x48,0x7F, // 100 d
    0x38,0x54,0x54,0x54,0x18, // 101 e
    0x08,0x7E,0x09,0x01,0x02, // 102 f
    0x08,0x54,0x54,0x54,0x3C, // 103 g
    0x7F,0x08,0x04,0x04,0x78, // 104 h
    0x00,0x44,0x7D,0x40,0x00, // 105 i
    0x20,0x40,0x44,0x3D,0x00, // 106 j
    0x7F,0x10,0x28,0x44,0x00, // 107 k
    0x00,0x41,0x7F,0x40,0x00, // 108 l
    0x7C,0x04,0x18,0x04,0x78, // 109 m
    0x7C,0x08,0x04,0x04,0x78, // 110 n
    0x38,0x44,0x44,0x44,0x38, // 111 o
    0x7C,0x14,0x14,0x14,0x08, // 112 p
    0x08,0x14,0x14,0x18,0x7C, // 113 q
    0x7C,0x08,0x04,0x04,0x08, // 114 r
    0x48,0x54,0x54,0x54,0x20, // 115 s
    0x04,0x3F,0x44,0x40,0x20, // 116 t
    0x3C,0x40,0x40,0x20,0x7C, // 117 u
    0x1C,0x20,0x40,0x20,0x1C, // 118 v
    0x3C,0x40,0x30,0x40,0x3C, // 119 w
    0x44,0x28,0x10,0x28,0x44, // 120 x
    0x0C,0x50,0x50,0x50,0x3C, // 121 y
    0x44,0x64,0x54,0x4C,0x44, // 122 z
    0x00,0x08,0x36,0x41,0x00, // 123 {
    0x00,0x00,0x7F,0x00,0x00, // 124 |
    0x00,0x41,0x36,0x08,0x00, // 125 }
    0x10,0x08,0x08,0x10,0x08, // 126 ~
};
// clang-format on

// ============================================================================
// State
// ============================================================================
static esp_lcd_panel_handle_t s_panel = nullptr;
static esp_lcd_panel_io_handle_t s_io = nullptr;
static uint16_t* s_fb = nullptr;
static bool s_initialized = false;

// Button debounce
static bool s_btn_last_raw  = false;
static bool s_btn_last_stable = false;
static int  s_btn_debounce  = 0;
static constexpr int DEBOUNCE_TICKS = 3;  // 3 × 50 ms = 150 ms

// ============================================================================
// Low-level drawing helpers (operate on s_fb)
// ============================================================================

static void fbClear(uint16_t color) {
    for (int i = 0; i < LCD_W * LCD_H; i++) s_fb[i] = color;
}

static void fbHLine(int x, int y, int w, uint16_t color) {
    if (y < 0 || y >= LCD_H) return;
    for (int i = x; i < x + w && i < LCD_W; i++)
        if (i >= 0) s_fb[y * LCD_W + i] = color;
}

static void fbFlush() {
    if (s_panel && s_fb)
        esp_lcd_panel_draw_bitmap(s_panel, 0, 0, LCD_W, LCD_H, s_fb);
}

// ── Scaled character drawing ───────────────────────────────────────────

static void fbDrawCharScaled(int x, int y, char c, uint16_t fg, uint16_t bg,
                              int scale) {
    if (c < 32 || c > 126) c = '?';
    const uint8_t* glyph = &FONT_5x7[(c - 32) * 5];
    for (int col = 0; col < 5; col++) {
        uint8_t bits = glyph[col];
        for (int row = 0; row < 7; row++) {
            uint16_t color = (bits & (1 << row)) ? fg : bg;
            for (int sy = 0; sy < scale; sy++) {
                for (int sx = 0; sx < scale; sx++) {
                    int px = x + col * scale + sx;
                    int py = y + row * scale + sy;
                    if (px >= 0 && px < LCD_W && py >= 0 && py < LCD_H)
                        s_fb[py * LCD_W + px] = color;
                }
            }
        }
    }
    // Spacing column(s)
    for (int sy = 0; sy < 7 * scale; sy++) {
        for (int sx = 0; sx < scale; sx++) {
            int px = x + 5 * scale + sx;
            int py = y + sy;
            if (px >= 0 && px < LCD_W && py >= 0 && py < LCD_H)
                s_fb[py * LCD_W + px] = bg;
        }
    }
}

static void fbDrawStrCentered(int y, const char* str, uint16_t fg, uint16_t bg,
                               int scale) {
    int len = (int)strlen(str);
    int charW = 6 * scale;           // (5 glyph + 1 gap) * scale
    int totalW = len * charW;
    int x = (LCD_W - totalW) / 2;
    if (x < 0) x = 0;
    for (int i = 0; i < len; i++) {
        fbDrawCharScaled(x + i * charW, y, str[i], fg, bg, scale);
    }
}

// ── Change detection state ─────────────────────────────────────────────
static uint16_t s_prev_status   = 0xFFFF;  // force initial display
static uint16_t s_prev_fault    = 0xFFFF;
static uint16_t s_prev_freq     = 0xFFFF;

// Current notification — persists until next change
static char     s_notif_line1[22] = "";   // fits 21 chars at 1x scale
static char     s_notif_line2[22] = "";
static uint16_t s_notif_color     = COL_WHITE;

// ============================================================================
// UI rendering
// ============================================================================

/// Provisioning mode — show AP name for WiFi setup.
static void renderProvisioningUI() {
    const esp_app_desc_t* app = esp_app_get_description();

    fbClear(COL_BLACK);

    // "Arctic Sim" at 2x scale, centered
    fbDrawStrCentered(8, "Arctic Sim", COL_WHITE, COL_BLACK, 2);

    // Version at 1x scale, centered
    char ver[36];
    snprintf(ver, sizeof(ver), "v%s", app->version);
    fbDrawStrCentered(30, ver, COL_GRAY, COL_BLACK, 1);

    // Separator
    fbHLine(16, 44, LCD_W - 32, COL_DARK_GRAY);

    // AP network name, centered, bright green
    const char* ap = wifi::getAPName();
    fbDrawStrCentered(58, ap, COL_GREEN, COL_BLACK, 1);

    // Hints
    fbDrawStrCentered(80, "No password", COL_DARK_GRAY, COL_BLACK, 1);
    fbDrawStrCentered(94, "192.168.4.1", COL_YELLOW, COL_BLACK, 1);
}

/// Short run-state label from the decoded state (compressor running = freq > 0).
static const char* runStateLabel(const arctic::MaconState& s) {
    if (s.compressor_freq > 0) return "Running";
    if (s.pump_on) return "Pump";
    return "Idle";
}

// Compact change key for the decoded run flags (compressor running, pump).
static uint16_t runKey(const arctic::MaconState& s) {
    return (uint16_t)((s.compressor_freq > 0 ? 1 : 0) | (s.pump_on ? 2 : 0));
}

// Compact change key for the five fault registers.
static uint16_t faultKey(const arctic::MaconState& s) {
    uint32_t h = s.fault_run & 0x0F;   // RUN bit is not a fault
    h = h * 31 + s.fault_ee; h = h * 31 + s.fault_comp;
    h = h * 31 + s.fault_elec; h = h * 31 + s.fault_ref;
    return (uint16_t)(h ^ (h >> 16));
}

/// Check key state for changes and update notification.
static void detectChanges() {
    arctic::MaconState s{};
    tuya_state::decode(&s);
    arctic::MaconFault faults[8];
    const size_t nf = arctic::macon_decode_faults(s.fault_run, s.fault_ee, s.fault_comp,
                                                  s.fault_elec, s.fault_ref, faults, 8);
    uint16_t status = runKey(s);
    uint16_t fault  = nf ? faultKey(s) : 0;
    uint16_t freq   = s.compressor_freq;

    bool changed = false;

    // Faults take priority (highest severity first, from the library catalog).
    if (fault != s_prev_fault) {
        if (nf) {
            snprintf(s_notif_line1, sizeof(s_notif_line1), "FAULT %s", faults[0].code);
            snprintf(s_notif_line2, sizeof(s_notif_line2), "%.21s", faults[0].label);
            s_notif_color = COL_RED;
        } else {
            snprintf(s_notif_line1, sizeof(s_notif_line1), "Fault Cleared");
            s_notif_line2[0] = '\0';
            s_notif_color = COL_GREEN;
        }
        changed = true;
    }

    // Run flag changes (compressor, pump).
    if (!changed && status != s_prev_status) {
        uint16_t diff = status ^ s_prev_status;
        const char* what = nullptr;
        bool is_on = false;
        struct { uint16_t bit; const char* name; } bits[] = {
            { 1, "Compressor" },
            { 2, "Water Pump" },
        };
        for (auto& b : bits) {
            if (diff & b.bit) {
                what = b.name;
                is_on = (status & b.bit) != 0;
                break;
            }
        }
        if (what) {
            snprintf(s_notif_line1, sizeof(s_notif_line1), "%s", what);
            snprintf(s_notif_line2, sizeof(s_notif_line2), "%s", is_on ? "ON" : "OFF");
            s_notif_color = is_on ? COL_GREEN : COL_DARK_GRAY;
            changed = true;
        }
    }

    // Compressor frequency change.
    if (!changed && freq != s_prev_freq) {
        snprintf(s_notif_line1, sizeof(s_notif_line1), "Comp Freq");
        snprintf(s_notif_line2, sizeof(s_notif_line2), "%u Hz", freq);
        s_notif_color = COL_CYAN;
        changed = true;
    }

    s_prev_status = status;
    s_prev_fault  = fault;
    s_prev_freq   = freq;

    (void)changed;
}

/// Normal mode — show title + latest status/error notification.
static void renderNormalUI() {
    const esp_app_desc_t* app = esp_app_get_description();

    detectChanges();

    fbClear(COL_BLACK);

    // "Arctic Sim" at 2x scale, centered
    fbDrawStrCentered(4, "Arctic Sim", COL_WHITE, COL_BLACK, 2);

    // Version at 1x scale, centered
    char ver[36];
    snprintf(ver, sizeof(ver), "v%s", app->version);
    fbDrawStrCentered(22, ver, COL_GRAY, COL_BLACK, 1);

    // Separator
    fbHLine(16, 36, LCD_W - 32, COL_DARK_GRAY);

    // Status summary line — run state + compressor frequency
    arctic::MaconState st{};
    tuya_state::decode(&st);
    bool running = st.compressor_freq > 0 || st.pump_on;
    char summary[22];
    snprintf(summary, sizeof(summary), "%s %uHz",
             runStateLabel(st), (unsigned)st.compressor_freq);
    fbDrawStrCentered(42, summary, running ? COL_GREEN : COL_ORANGE,
                      COL_BLACK, 1);

    // Notification area (center of screen)
    if (s_notif_line1[0]) {
        fbDrawStrCentered(68, s_notif_line1, s_notif_color, COL_BLACK, 2);
        if (s_notif_line2[0]) {
            fbDrawStrCentered(90, s_notif_line2, s_notif_color, COL_BLACK, 1);
        }
    }

    // IP at bottom
    if (wifi::isConnected()) {
        fbDrawStrCentered(LCD_H - 12, wifi::getIPAddress().str,
                          COL_DARK_GRAY, COL_BLACK, 1);
    }
}

static void renderUI() {
    if (wifi::getMode() == wifi::Mode::PROVISIONING) {
        renderProvisioningUI();
    } else {
        renderNormalUI();
    }
}

// ============================================================================
// Public API — init
// ============================================================================

namespace display {

esp_err_t init() {
    if (s_initialized) return ESP_OK;

    ESP_LOGI(TAG, "Initializing LCD (MOSI:%d CLK:%d CS:%d DC:%d RST:%d BL:%d)",
             CONFIG_SIMULATOR_LCD_MOSI, CONFIG_SIMULATOR_LCD_CLK,
             CONFIG_SIMULATOR_LCD_CS, CONFIG_SIMULATOR_LCD_DC,
             CONFIG_SIMULATOR_LCD_RST, CONFIG_SIMULATOR_LCD_BL);

    // ── Allocate framebuffer ───────────────────────────────────────────
    s_fb = (uint16_t*)heap_caps_malloc(LCD_W * LCD_H * sizeof(uint16_t),
                                       MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!s_fb) {
        s_fb = (uint16_t*)malloc(LCD_W * LCD_H * sizeof(uint16_t));
    }
    if (!s_fb) {
        ESP_LOGE(TAG, "Failed to allocate framebuffer (%d bytes)",
                 LCD_W * LCD_H * (int)sizeof(uint16_t));
        return ESP_ERR_NO_MEM;
    }
    memset(s_fb, 0, LCD_W * LCD_H * sizeof(uint16_t));

    // ── SPI bus ────────────────────────────────────────────────────────
    spi_bus_config_t bus_cfg = {};
    bus_cfg.mosi_io_num    = CONFIG_SIMULATOR_LCD_MOSI;
    bus_cfg.sclk_io_num    = CONFIG_SIMULATOR_LCD_CLK;
    bus_cfg.miso_io_num    = -1;
    bus_cfg.quadwp_io_num  = -1;
    bus_cfg.quadhd_io_num  = -1;
    bus_cfg.max_transfer_sz = LCD_W * LCD_H * sizeof(uint16_t);

    esp_err_t err = spi_bus_initialize(SPI2_HOST, &bus_cfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SPI bus init failed: %s", esp_err_to_name(err));
        return err;
    }

    // ── LCD panel IO (SPI) ─────────────────────────────────────────────
    esp_lcd_panel_io_handle_t io_handle = nullptr;
    esp_lcd_panel_io_spi_config_t io_cfg = {};
    io_cfg.dc_gpio_num      = (gpio_num_t)CONFIG_SIMULATOR_LCD_DC;
    io_cfg.cs_gpio_num      = (gpio_num_t)CONFIG_SIMULATOR_LCD_CS;
    io_cfg.pclk_hz          = 40 * 1000 * 1000;  // 40 MHz (matches M5GFX)
    io_cfg.lcd_cmd_bits     = 8;
    io_cfg.lcd_param_bits   = 8;
    io_cfg.spi_mode         = 0;
    io_cfg.trans_queue_depth = 10;

    err = esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)SPI2_HOST, &io_cfg,
                                   &io_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "LCD panel IO init failed: %s", esp_err_to_name(err));
        return err;
    }
    s_io = io_handle;

    // ── ST7789 panel (structural wrapper for draw_bitmap / set_gap) ────
    esp_lcd_panel_dev_config_t panel_cfg = {};
    panel_cfg.reset_gpio_num  = (gpio_num_t)CONFIG_SIMULATOR_LCD_RST;
    panel_cfg.rgb_ele_order   = LCD_RGB_ELEMENT_ORDER_BGR;
    panel_cfg.bits_per_pixel  = 16;

    err = esp_lcd_new_panel_st7789(io_handle, &panel_cfg, &s_panel);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "LCD panel create failed: %s", esp_err_to_name(err));
        return err;
    }

    // Hardware reset
    esp_lcd_panel_reset(s_panel);
    vTaskDelay(pdMS_TO_TICKS(120));

    // ── Full GC9107 init (matching M5GFX Panel_GC9107 exactly) ─────────
    // We do NOT call esp_lcd_panel_init() — it sends a SW reset (0x01)
    // that wipes registers, and its ST7789 COLMOD/MADCTL values may
    // differ from what GC9107 needs.  Instead we send the complete
    // sequence from M5GFX manually.
    {
        auto cmd0 = [&](uint8_t c) {
            esp_lcd_panel_io_tx_param(io_handle, c, nullptr, 0);
        };
        auto cmd1 = [&](uint8_t c, uint8_t d) {
            esp_lcd_panel_io_tx_param(io_handle, c, &d, 1);
        };

        // Inter Register Enable
        cmd0(0xFE); vTaskDelay(pdMS_TO_TICKS(5));
        cmd0(0xEF); vTaskDelay(pdMS_TO_TICKS(5));

        // GC9107-specific config (values from M5GFX Panel_GC9107)
        cmd1(0xB0, 0xC0);
        cmd1(0xB2, 0x2F);
        cmd1(0xB3, 0x03);
        cmd1(0xB6, 0x19);
        cmd1(0xB7, 0x01);
        cmd1(0xAC, 0xCB);
        cmd1(0xAB, 0x0E);
        cmd1(0xB4, 0x04);
        cmd1(0xA8, 0x19);
        cmd1(0xB8, 0x08);

        cmd1(0xE8, 0x24);
        cmd1(0xE9, 0x48);
        cmd1(0xEA, 0x22);
        cmd1(0xC6, 0x30);
        cmd1(0xC7, 0x18);

        // Positive gamma
        {
            const uint8_t gp[] = {
                0x01,0x2B,0x23,0x3C,0xB7,0x12,0x17,0x60,
                0x00,0x06,0x0C,0x17,0x12,0x1F
            };
            esp_lcd_panel_io_tx_param(io_handle, 0xF0, gp, sizeof(gp));
        }
        // Negative gamma
        {
            const uint8_t gn[] = {
                0x05,0x2E,0x2D,0x44,0xD6,0x15,0x17,0xA0,
                0x02,0x0D,0x0D,0x1A,0x18,0x1F
            };
            esp_lcd_panel_io_tx_param(io_handle, 0xF1, gn, sizeof(gn));
        }

        // Pixel format: RGB565
        cmd1(0x3A, 0x55);

        // MADCTL: rotation 0 + BGR
        cmd1(0x36, 0x08);

        // Sleep Out
        cmd0(0x11);
        vTaskDelay(pdMS_TO_TICKS(120));

        // Display ON
        cmd0(0x29);
        vTaskDelay(pdMS_TO_TICKS(20));

        ESP_LOGI(TAG, "GC9107 init sequence complete (M5GFX-matched)");
    }

    // GC9107 offset: 128×128 window at (0, 32) inside 128×160 memory
    esp_lcd_panel_set_gap(s_panel, 0, 32);
    // No display inversion — GC9107 defaults are correct

    // ── Backlight ON ───────────────────────────────────────────────────
    // Atom S3R: I2C LED controller at 0x30 (SDA=45, SCL=0)
    // Atom S3:  PWM on GPIO 16 (fallback)
    {
        bool bl_ok = false;
#ifdef CONFIG_SIMULATOR_LCD_BL_I2C
        // I2C backlight (Atom S3R)
        i2c_master_bus_config_t bus_cfg = {};
        bus_cfg.i2c_port          = I2C_NUM_1;
        bus_cfg.sda_io_num        = (gpio_num_t)CONFIG_SIMULATOR_LCD_BL_I2C_SDA;
        bus_cfg.scl_io_num        = (gpio_num_t)CONFIG_SIMULATOR_LCD_BL_I2C_SCL;
        bus_cfg.clk_source        = I2C_CLK_SRC_DEFAULT;
        bus_cfg.glitch_ignore_cnt = 7;
        bus_cfg.flags.enable_internal_pullup = true;

        i2c_device_config_t dev_cfg = {};
        dev_cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
        dev_cfg.device_address  = 0x30;
        dev_cfg.scl_speed_hz    = 400000;

        i2c_master_bus_handle_t bl_bus = nullptr;
        i2c_master_dev_handle_t bl_dev = nullptr;
        if (i2c_new_master_bus(&bus_cfg, &bl_bus) == ESP_OK &&
            i2c_master_bus_add_device(bl_bus, &dev_cfg, &bl_dev) == ESP_OK)
        {
            auto bl_reg = [bl_dev](uint8_t reg, uint8_t val) -> esp_err_t {
                uint8_t buf[2] = { reg, val };
                return i2c_master_transmit(bl_dev, buf, sizeof(buf), 100);
            };
            bl_reg(0x00, 0x40);              // soft reset
            vTaskDelay(pdMS_TO_TICKS(2));
            bl_reg(0x08, 0x01);              // enable output
            bl_reg(0x70, 0x00);              // direct PWM mode
            bl_reg(0x0E, 0x80);              // brightness ~50%
            bl_ok = true;
            ESP_LOGI(TAG, "Backlight: I2C (0x30) brightness=128");
        } else {
            ESP_LOGW(TAG, "I2C backlight init failed, trying GPIO fallback");
        }
#endif
        if (!bl_ok) {
            // GPIO backlight fallback (Atom S3 / custom boards)
            gpio_config_t bl = {};
            bl.pin_bit_mask = 1ULL << CONFIG_SIMULATOR_LCD_BL;
            bl.mode         = GPIO_MODE_OUTPUT;
            gpio_config(&bl);
            gpio_set_level((gpio_num_t)CONFIG_SIMULATOR_LCD_BL, 1);
            ESP_LOGI(TAG, "Backlight: GPIO %d HIGH", CONFIG_SIMULATOR_LCD_BL);
        }
    }

    // ── Button input (active-low with pull-up) ─────────────────────────
    gpio_config_t btn = {};
    btn.pin_bit_mask = 1ULL << CONFIG_SIMULATOR_BTN_GPIO;
    btn.mode         = GPIO_MODE_INPUT;
    btn.pull_up_en   = GPIO_PULLUP_ENABLE;
    btn.pull_down_en = GPIO_PULLDOWN_DISABLE;
    btn.intr_type    = GPIO_INTR_DISABLE;
    gpio_config(&btn);

    s_initialized = true;
    ESP_LOGI(TAG, "LCD initialised (%dx%d), button on GPIO %d",
             LCD_W, LCD_H, CONFIG_SIMULATOR_BTN_GPIO);

    // Draw initial frame
    renderUI();
    fbFlush();

    return ESP_OK;
}

// ============================================================================
// Public API — refresh
// ============================================================================

void refresh() {
    if (!s_initialized) return;
    renderUI();
    fbFlush();
}

// ============================================================================
// Public API — button polling
// ============================================================================

bool checkButton() {
    if (!s_initialized) return false;

    bool raw = (gpio_get_level((gpio_num_t)CONFIG_SIMULATOR_BTN_GPIO) == 0);

    if (raw != s_btn_last_raw) {
        s_btn_debounce = 0;
        s_btn_last_raw = raw;
    } else {
        if (s_btn_debounce < DEBOUNCE_TICKS) {
            s_btn_debounce++;
        }
    }

    bool stable = s_btn_last_stable;
    if (s_btn_debounce >= DEBOUNCE_TICKS) {
        stable = raw;
    }

    // Detect rising edge of "pressed" (stable transitions true)
    bool pressed = (stable && !s_btn_last_stable);
    s_btn_last_stable = stable;
    return pressed;
}

}  // namespace display
