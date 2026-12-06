#include "samsung_rf_fridge.h"

#include "esphome/core/hal.h"
#include "esphome/core/helpers.h"
#include "esphome/core/log.h"

#include <driver/gpio.h>
#include <driver/uart.h>
#include <esp_timer.h>

#include <cstdio>
#include <cstring>
#include <string>

namespace esphome {
namespace samsung_rf_fridge {

static const char *const TAG = "samsung_rf";
static const char *const TAG_DECODE = "samsung_rf.decode";  // protocol-decoding log, for key-press tests

static const uart_port_t DISPLAY_UART = UART_NUM_1;  // RX from display (+ TX to main board when inline)
static const uart_port_t BUS_UART = UART_NUM_2;      // RX tap of main board -> display, listen only

static const uint8_t HDR_DISPLAY = 0x9C;
static const uint8_t HDR_MAIN = 0xB3;
static const int DISPLAY_FRAME_LEN = 7;  // 9C b1 KK 00 00 00 ck
static const int64_t FRAME_GAP_US = 3000;  // a byte takes ~1.04 ms; a longer silence ends a frame
static const int64_t ALIVE_TIMEOUT_US = 1000000;
static const int64_t DISPLAY_FRESH_US = 100000;  // use the display's key/b1 only if heard this recently
static const uint8_t IDLE_B1 = 0x0A;             // b1 of an idle display reply
static const uint32_t EDIT_HOLD_MS = 1500;  // blinking repeats ~2x/s; this long without it = not editing
static const uint32_t BELL_HOLD_MS = 3000;  // bell icon blinks ~1 Hz
static const uint32_t SETPOINT_HOLD_MS = 120000;  // door screen shows setpoints this long after an edit

// ---------------------------------------------------------------------------------------------
// UART setup

static bool install_uart(uart_port_t port, int rx_pin, int tx_pin) {
  uart_config_t cfg{};
  cfg.baud_rate = 9600;
  cfg.data_bits = UART_DATA_8_BITS;
  cfg.parity = UART_PARITY_DISABLE;
  cfg.stop_bits = UART_STOP_BITS_1;
  cfg.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
  cfg.source_clk = UART_SCLK_DEFAULT;
  // tx buffer 0: uart_write_bytes() goes straight into the 128-byte hardware FIFO.
  if (uart_driver_install(port, 512, 0, 0, nullptr, 0) != ESP_OK)
    return false;
  if (uart_param_config(port, &cfg) != ESP_OK)
    return false;
  // Inversion before routing pins, so an inverted TX never glitches high (= a start bit) on the bus.
  uint32_t inv = UART_SIGNAL_RXD_INV | (tx_pin >= 0 ? UART_SIGNAL_TXD_INV : 0);
  if (uart_set_line_inverse(port, inv) != ESP_OK)
    return false;
  if (uart_set_pin(port, tx_pin >= 0 ? tx_pin : UART_PIN_NO_CHANGE, rx_pin, UART_PIN_NO_CHANGE,
                   UART_PIN_NO_CHANGE) != ESP_OK)
    return false;
  // Idle is low on this inverted bus: hold an unconnected RX at idle instead of letting it float into noise.
  gpio_pulldown_en((gpio_num_t) rx_pin);
  gpio_pullup_dis((gpio_num_t) rx_pin);
  // Hand every byte over as soon as it arrives.
  uart_set_rx_full_threshold(port, 1);
  uart_set_rx_timeout(port, 1);
  return true;
}

// Blocking read of at least one byte, then whatever else is already buffered.
static int read_burst(uart_port_t port, uint8_t *buf, size_t size, TickType_t wait) {
  int n = uart_read_bytes(port, buf, 1, wait);
  if (n <= 0)
    return n;
  size_t avail = 0;
  uart_get_buffered_data_len(port, &avail);
  if (avail > 0) {
    int m = uart_read_bytes(port, buf + 1, avail < size - 1 ? avail : size - 1, 0);
    if (m > 0)
      n += m;
  }
  return n;
}

void SamsungFridge::setup() {
  for (auto *c : this->compartment_)
    if (c != nullptr)
      c->init();
  // The display only shows temperatures when it is awake, so restore the last values seen before a reboot.
  this->pref_ = global_preferences->make_preference<SavedTemps>(fnv1_hash("srf5300sd_temps"));  // historic key name, kept so existing installs keep their saved values
  this->ice_pref_ = global_preferences->make_preference<uint8_t>(fnv1_hash("samsung_rf_ice"));
  uint8_t ice = 0;
  if (this->ice_pref_.load(&ice) && ice <= 1) {
    this->ice_known_ = true;
    this->ice_state_ = ice == 1;
    if (this->ice_maker_ != nullptr)
      this->ice_maker_->publish_state(this->ice_state_);
  }
  // Pending changes survive a restart; they are applied once the panel has been read again.
  this->pend_pref_ = global_preferences->make_preference<SavedPending>(fnv1_hash("samsung_rf_pending"));
  SavedPending sp{};
  if (this->pend_pref_.load(&sp) && sp.magic == 0x5A) {
    this->pend_ice_ = sp.ice;
    this->pend_unit_c_ = sp.unit_c;
    this->pend_sp_[0] = sp.sp[0];
    this->pend_sp_[1] = sp.sp[1];
    this->saved_pending_ = sp;
    // Cached values may be stale (a restart can cut an edit short), so restored items are not dropped as
    // "already set" from memory: each one runs its sequence, which reads the panel and only commits.
    this->pend_verify_ = (sp.ice >= 0 ? 1 : 0) | (sp.unit_c ? 2 : 0) | (sp.sp[0] != PEND_NONE ? 4 : 0) |
                         (sp.sp[1] != PEND_NONE ? 8 : 0);
    this->pend_change_ms_ = millis();
    this->next_try_ms_ = millis() + 15000;  // give the bus time to settle and the panel to be read first
    if (this->pend_ice_ >= 0 && this->ice_maker_ != nullptr)
      this->ice_maker_->publish_state(this->pend_ice_ == 1);
    ESP_LOGI(TAG, "Restored pending changes: ice %d, unit_c %d, fridge %d, freezer %d", sp.ice, sp.unit_c,
             sp.sp[0], sp.sp[1]);
  }

  SavedTemps saved{};
  if (this->pref_.load(&saved)) {
    for (int r = 0; r < 2; r++) {
      this->current_[r] = saved.current[r];
      this->target_[r] = saved.target[r];
      if (this->compartment_[r] != nullptr)
        this->compartment_[r]->update(this->current_[r], this->target_[r]);
    }
    ESP_LOGI(TAG, "Restored fridge %.0f/%.0f, freezer %.0f/%.0f (current/target)", saved.current[0],
             saved.target[0], saved.current[1], saved.target[1]);
  }

  if (!install_uart(DISPLAY_UART, this->display_rx_pin_, this->inline_ ? this->main_tx_pin_ : -1)) {
    ESP_LOGE(TAG, "Display UART setup failed");
    this->mark_failed();
    return;
  }
  xTaskCreatePinnedToCore(SamsungFridge::display_task_trampoline_, "rf_display", 4096, this, 20, nullptr, 1);

  if (!install_uart(BUS_UART, this->bus_rx_pin_, -1)) {
    ESP_LOGE(TAG, "Bus UART setup failed");
  } else {
    xTaskCreatePinnedToCore(SamsungFridge::bus_task_trampoline_, "rf_bus", 4096, this, this->inline_ ? 21 : 10,
                            nullptr, 1);
  }
  this->setup_ok_ = true;
}

void SamsungFridge::display_task_trampoline_(void *arg) { static_cast<SamsungFridge *>(arg)->display_task_(); }
void SamsungFridge::bus_task_trampoline_(void *arg) { static_cast<SamsungFridge *>(arg)->bus_task_(); }

// ---------------------------------------------------------------------------------------------
// Display -> main board. Inline: every byte is written out the moment it is read, and the parser only
// swaps the key byte (and fixes the checksum) while an injection is armed. Listen-only: just parse.

void SamsungFridge::display_task_() {
  // Display -> ESP only (GPIO32). This line is noisy, so a key counts only when the frame's checksum is valid
  // and the same key is in two consecutive frames. In inline mode the ESP never forwards these bytes: it
  // answers the main board itself (see bus_task_) and includes a key only once it is confirmed here.
  uint8_t buf[64];
  int pos = -1;  // index of the next byte within a 9C frame, -1 = not in a frame
  uint8_t xr = 0, key = 0, b1 = 0, prev_frame_key = 0, confirmed_key = 0;
  int64_t last_us = 0;

  for (;;) {
    int n = read_burst(DISPLAY_UART, buf, sizeof(buf), portMAX_DELAY);
    if (n <= 0)
      continue;
    int64_t now = esp_timer_get_time();
    if (now - last_us > FRAME_GAP_US)
      pos = -1;
    last_us = now;

    for (int i = 0; i < n; i++) {
      uint8_t b = buf[i];
      if (pos < 0) {
        if (b != HDR_DISPLAY)
          continue;
        pos = 0;
        xr = 0;
      }
      if (pos >= 1 && pos <= 5)
        xr ^= b;
      if (pos == 1)
        b1 = b;
      if (pos == 2)
        key = b;
      if (pos == DISPLAY_FRAME_LEN - 1) {
        if (xr == b) {
          this->display_frames_.fetch_add(1, std::memory_order_relaxed);
          this->last_display_frame_us_.store(now, std::memory_order_relaxed);
          if (key == prev_frame_key) {
            if (key != 0 && key != confirmed_key) {
              this->key_press_code_.store(key, std::memory_order_relaxed);
              this->key_press_seq_.fetch_add(1);
            }
            confirmed_key = key;
            this->display_key_.store(key, std::memory_order_relaxed);
            this->display_b1_.store(b1, std::memory_order_relaxed);
          }
          prev_frame_key = key;
        } else {
          this->display_ck_errors_.fetch_add(1, std::memory_order_relaxed);
        }
        pos = -1;
        continue;
      }
      pos++;
    }
  }
}

// ---------------------------------------------------------------------------------------------
// Main board -> display, listen only.

// Total frame length (header included) by command byte; 0 = unknown.
static size_t main_frame_len(uint8_t cmd) {
  switch (cmd) {
    case 0x42:
      return 3;  // poll B3 42 42
    case 0x58:
      return 11;  // digits
    case 0x5C:
      return 11;  // icons
    case 0x19:
      return 5;  // B3 19 24 37 0A
    case 0xB0:
      return 3;  // B3 B0 B0
    default:
      return 0;
  }
}

void SamsungFridge::bus_task_() {
  uint8_t rx[64];
  uint8_t f[16];
  size_t pos = 0, want = 0;
  bool unknown = false;  // inside a frame of unknown length: collect it until the line goes quiet
  int64_t last_us = 0;
  uint8_t burst[3];
  int burst_len = 0;  // bytes since the line was last quiet, for poll detection

  auto end_unknown = [&]() {
    if (unknown && pos > 0)
      this->store_unknown_(f, pos);
    unknown = false;
    pos = 0;
  };

  for (;;) {
    int n = read_burst(BUS_UART, rx, sizeof(rx), pdMS_TO_TICKS(100));
    if (n <= 0) {
      end_unknown();
      burst_len = 0;
      continue;
    }
    int64_t now = esp_timer_get_time();
    if (now - last_us > FRAME_GAP_US) {
      end_unknown();
      burst_len = 0;
    }
    last_us = now;

    for (int i = 0; i < n; i++) {
      uint8_t b = rx[i];

      // Inline: answer each poll as soon as its third byte is in. Polls are the only 3-byte bursts and are
      // matched loosely (2 of 3 bytes), so a poll with a flipped bit is still answered.
      if (burst_len < 3)
        burst[burst_len] = b;
      burst_len++;
      if (this->inline_ && burst_len == 3 &&
          (burst[0] == HDR_MAIN) + (burst[1] == 0x42) + (burst[2] == 0x42) >= 2)
        this->send_reply_();

      if (unknown) {
        if (pos < sizeof(f))
          f[pos++] = b;
        continue;
      }
      if (pos == 0) {
        if (b == HDR_MAIN)
          f[pos++] = b;
        continue;
      }
      if (pos == 1) {
        want = main_frame_len(b);
        if (want == 0) {
          this->bus_unknown_.fetch_add(1, std::memory_order_relaxed);
          unknown = true;
        }
      }
      f[pos++] = b;
      if (!unknown && pos == want) {
        this->handle_bus_frame_(f, want);
        pos = 0;
      }
    }
  }
}

// Build and send one display reply: 9C b1 KK 00 00 00 ck.
void SamsungFridge::send_reply_() {
  int64_t now = esp_timer_get_time();
  bool display_fresh = now - this->last_display_frame_us_.load(std::memory_order_relaxed) < DISPLAY_FRESH_US;
  uint8_t key = display_fresh ? this->display_key_.load(std::memory_order_relaxed) : 0;
  uint8_t b1 = display_fresh ? this->display_b1_.load(std::memory_order_relaxed) : IDLE_B1;
  if (b1 == 0)
    b1 = IDLE_B1;

  if (this->inject_remaining_.load(std::memory_order_relaxed) > 0) {
    if (key != 0 || !this->inject_enabled_.load(std::memory_order_relaxed)) {
      this->inject_remaining_.store(0);  // a real finger on the panel (or injection off) wins
    } else {
      key = this->inject_code_.load(std::memory_order_relaxed);
      b1 = this->inject_b1_.load(std::memory_order_relaxed);
      this->inject_remaining_.fetch_sub(1);
      this->injected_frames_.fetch_add(1, std::memory_order_relaxed);
    }
  }
  uint8_t r[7] = {HDR_DISPLAY, b1, key, 0, 0, 0, 0};
  r[6] = r[1] ^ r[2] ^ r[3] ^ r[4] ^ r[5];
  uart_write_bytes(DISPLAY_UART, r, sizeof(r));
  this->replies_sent_.fetch_add(1, std::memory_order_relaxed);
}

void SamsungFridge::store_unknown_(const uint8_t *f, size_t len) {
  // Keep only frames whose last byte is the XOR of the bytes after the header; the rest are bit errors
  // in known frames (e.g. a corrupted poll), not new frame types.
  if (len < 3)
    return;
  uint8_t xr = 0;
  for (size_t i = 1; i + 1 < len; i++)
    xr ^= f[i];
  if (xr != f[len - 1])
    return;
  portENTER_CRITICAL(&this->mux_);
  if (len != this->unknown_len_ || memcmp(this->unknown_, f, len) != 0) {
    memcpy(this->unknown_, f, len);
    this->unknown_len_ = len;
    this->unknown_seq_++;
  }
  portEXIT_CRITICAL(&this->mux_);
}

void SamsungFridge::handle_bus_frame_(const uint8_t *f, size_t len) {
  uint8_t xr = 0;
  for (size_t i = 1; i + 1 < len; i++)
    xr ^= f[i];
  if (xr != f[len - 1]) {
    this->bus_ck_errors_.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  this->bus_frames_.fetch_add(1, std::memory_order_relaxed);
  uint8_t *dst = nullptr;
  bool *valid = nullptr;
  uint32_t *seq = nullptr;
  size_t n = 8;
  switch (f[1]) {
    case 0x42:
      this->last_poll_us_.store(esp_timer_get_time(), std::memory_order_relaxed);
      return;
    case 0x5C:
      dst = this->icons_, valid = &this->icons_valid_, seq = &this->icons_seq_;
      break;
    case 0x58:
      dst = this->digits_, valid = &this->digits_valid_, seq = &this->digits_seq_;
      break;
    case 0x19:
      dst = this->frame19_, seq = &this->frame19_seq_, n = 3;
      break;
    default:
      return;
  }
  // The XOR checksum misses two flips of the same bit in different bytes, which the long lead does produce
  // (e.g. icons "C0 04 C0 00 04 ..." for a single frame). The main board repeats digits and icons every
  // 60 ms, so only accept a frame once it has arrived twice in a row.
  uint8_t *pend = f[1] == 0x58 ? this->pend_digits_ : f[1] == 0x5C ? this->pend_icons_ : this->pend_19_;
  bool repeat = memcmp(pend, f + 2, n) == 0;
  memcpy(pend, f + 2, n);
  if (!repeat)
    return;
  portENTER_CRITICAL(&this->mux_);
  bool first = valid != nullptr && !*valid;
  if (first || memcmp(dst, f + 2, n) != 0 || (valid == nullptr && *seq == 0)) {
    if (valid != nullptr)
      *valid = true;
    memcpy(dst, f + 2, n);
    (*seq)++;
  }
  portEXIT_CRITICAL(&this->mux_);
}

// ---------------------------------------------------------------------------------------------
// Key injection (inline only)

void SamsungFridge::set_injection_enabled(bool en) {
  if (en && !this->inline_) {
    ESP_LOGW(TAG, "Key injection needs `inline: true`; staying off");
    en = false;
  }
  if (!en)
    this->inject_remaining_.store(0);
  this->inject_enabled_.store(en);
  ESP_LOGW(TAG, "Key injection %s", en ? "ENABLED" : "disabled");
}

bool SamsungFridge::inject_key(int code, int polls, int touch_b1) {
  if (!this->inject_enabled_.load()) {
    ESP_LOGW(TAG, "inject_key(0x%02X) ignored: injection is disabled", code & 0xFF);
    return false;
  }
  // Hard safety block: only the three single keys may ever be injected. Combinations such as ‹ + › open
  // the service menus (forced-compressor test mode, demo mode that stops cooling), so any other code,
  // including two keys OR-ed together, is refused. Engineer mode is for entering by hand only.
  if (code != KEY_SELECT && code != KEY_RIGHT && code != KEY_LEFT) {
    ESP_LOGE(TAG, "inject_key(0x%02X) refused: only single keys 0x10, 0x02, 0x80 are allowed", code & 0xFF);
    return false;
  }
  if (polls <= 0) {
    ESP_LOGW(TAG, "inject_key: bad arguments code=%d polls=%d", code, polls);
    return false;
  }
  if (polls > 200)
    polls = 200;
  if (touch_b1 >= 0)
    this->inject_b1_.store((uint8_t) touch_b1);
  this->inject_code_.store((uint8_t) code);
  this->inject_remaining_.store(polls);
  this->last_inject_ms_ = millis();
  ESP_LOGI(TAG, "Injecting key 0x%02X for %d polls", code, polls);
  return true;
}

// ---------------------------------------------------------------------------------------------
// Display decoding

// Ones digits: bits 80 40 20 10 08 04 02 = segments a b c d e f g.
// Confirmed on this fridge: 0 1 2 3 5 8 9. The rest are the standard shapes, still to be confirmed.
static int decode_ones(uint8_t b) {
  switch (b) {
    case 0xFC: return 0;
    case 0x60: return 1;
    case 0xDA: return 2;
    case 0xF2: return 3;
    case 0x66: return 4;
    case 0xB6: return 5;
    case 0xBE: case 0x3E: return 6;
    case 0xE0: case 0xE4: return 7;
    case 0xFE: return 8;
    case 0xF6: case 0xE6: return 9;
    default: return -1;
  }
}

// Tens position uses another bit map: a=40 b=20 c=10 d=08 e=04 f=02 g=01, 80 = minus sign.
// Confirmed: B0 = "-1", ED = "-2", 80 = "-" (single digit), 79 = "3" (°F). The others follow from the map.
// Returns false for a byte not seen yet.
static bool decode_tens(uint8_t b, int *tens, bool *negative) {
  *negative = b & 0x80;
  switch (b & 0x7F) {
    case 0x00: *tens = 0; return true;
    case 0x30: *tens = 1; return true;
    case 0x6D: *tens = 2; return true;
    case 0x79: *tens = 3; return true;
    case 0x33: *tens = 4; return true;
    case 0x5B: *tens = 5; return true;
    case 0x5F: *tens = 6; return true;
    case 0x70: *tens = 7; return true;
    case 0x7F: *tens = 8; return true;
    case 0x7B: *tens = 9; return true;
    default: return false;
  }
}

static const char *const ROW_NAME[2] = {"fridge", "freezer"};

// 0 = blank, 1 = decoded into *value, -1 = unknown segment pattern.
static int decode_row(uint8_t tens_b, uint8_t ones_b, int *value) {
  if (tens_b == 0 && ones_b == 0)
    return 0;
  int tens;
  bool neg;
  int ones = decode_ones(ones_b);
  if (ones < 0 || !decode_tens(tens_b, &tens, &neg))
    return -1;
  *value = (neg ? -1 : 1) * (tens * 10 + ones);
  return 1;
}

static std::string hex(const uint8_t *d, size_t n) {
  std::string s;
  char t[4];
  for (size_t i = 0; i < n; i++) {
    snprintf(t, sizeof(t), i + 1 < n ? "%02X " : "%02X", d[i]);
    s += t;
  }
  return s;
}

static const char *key_name(uint8_t k) {
  switch (k) {
    case 0x00: return "none";
    case KEY_SELECT: return "select";
    case KEY_RIGHT: return "right";
    case KEY_LEFT: return "left";
    default: return nullptr;
  }
}

void SamsungFridge::note_edit_(uint32_t now, const char *why) {
  if (!this->edit_since_wake_)
    ESP_LOGI(TAG_DECODE, "edit screen detected (%s)", why);
  this->last_edit_ms_ = now;
  this->edit_since_wake_ = true;
}

void SamsungFridge::update_screen_(uint32_t now) {
  bool on = false;
  for (int i = 0; i < 8; i++)
    on = on || this->cur_digits_[i] != 0 || this->cur_icons_[i] != 0;
  if (on && !this->screen_on_) {
    this->wake_ms_ = now;
    // The display is inside the fridge, so a wake is a door opening, unless the ESP just pressed a key itself
    // (with no physical display, an injected ○ wakes the screen with the door shut).
    this->wake_by_key_ = this->last_inject_ms_ != 0 && now - this->last_inject_ms_ < 1500;
    this->key_since_wake_ = this->wake_by_key_;
    this->edit_since_wake_ = false;
    for (int r = 0; r < 2; r++)
      this->current_taken_[r] = false;
    this->hold_logged_ = false;
    ESP_LOGI(TAG_DECODE, "screen on (%s)", this->wake_by_key_ ? "woken by an injected key" : "door opened");
    if (!this->wake_by_key_ && this->next_try_ms_ == UINT32_MAX) {
      this->pend_attempts_ = 0;
      this->next_try_ms_ = now + 2000;  // the door is open: retry a change that kept failing
    }
  } else if (!on && this->screen_on_) {
    // A real edit keeps the screen on for seconds; a sub-second blip of garbled frames does not count.
    if (this->edit_since_wake_ && now - this->wake_ms_ > 1500)
      this->last_edit_end_ms_ = now;
    ESP_LOGI(TAG_DECODE, "screen off after %.1f s", (now - this->wake_ms_) / 1000.0f);
  }
  this->screen_on_ = on;
  // The display sits inside the fridge compartment: its screen is on exactly while the fridge door is open
  // (the freezer drawer does not wake it). Short garbled blips are filtered in YAML with delayed_on.
  // A screen woken by our own key press says nothing about the door (a door opened during it is missed).
  bool door = on && !this->wake_by_key_;
  if (this->fridge_door_ != nullptr && (!this->fridge_door_->has_state() || this->fridge_door_->state != door))
    this->fridge_door_->publish_state(door);

  const char *s;
  if (!on)
    s = "off";
  else if (this->edit_since_wake_ && now - this->last_edit_ms_ < EDIT_HOLD_MS)
    s = "editing";
  else if (this->key_since_wake_ || this->edit_since_wake_)
    s = "awake";
  else
    s = "showing temperatures";
  this->publish_screen_(s);
}

void SamsungFridge::publish_screen_(const char *s) {
  if (strcmp(s, this->screen_state_) == 0)
    return;
  this->screen_state_ = s;
  if (this->screen_ != nullptr)
    this->screen_->publish_state(s);
}

void SamsungFridge::on_digits_(const uint8_t *d, uint32_t now) {
  memcpy(this->cur_digits_, d, 8);
  this->update_screen_(now);  // handle a wake before looking for edit-screen evidence

  int value[2] = {0, 0};
  int st[2];
  for (int r = 0; r < 2; r++)
    st[r] = decode_row(d[r * 4], d[r * 4 + 2], &value[r]);

  // Edit screen proof: one row blinking (blank while the other is lit), or the C/F row (both unit labels).
  for (int r = 0; r < 2; r++) {
    if (st[r] == 0 && st[1 - r] != 0) {
      this->row_blink_ms_[r] = now;
      this->note_edit_(now, r == 0 ? "fridge digits blinking" : "freezer digits blinking");
    }
  }
  // d3/d7 bit 80 are the °F labels, e0 C0 the °C labels. Both lit at once = the C/F row of the edit menu.
  bool f_lbl = (d[3] & 0x80) && (d[7] & 0x80);
  bool c_lbl = (this->cur_icons_[0] & 0xC0) != 0;
  if (f_lbl && c_lbl) {
    this->cf_row_ms_ = now;
    this->note_edit_(now, "C/F row");
  }
  this->unit_frame_(f_lbl, c_lbl, now);
  this->update_screen_(now);

  bool editing = this->edit_since_wake_ && now - this->last_edit_ms_ < EDIT_HOLD_MS;
  // Values are only trusted in the accepted unit, and not around the C/F row (the unit may be changing).
  bool unit_ok = (this->unit_cand_ < 0 || this->unit_cand_ == (this->unit_f_ ? 1 : 0)) &&
                 (this->cf_row_ms_ == 0 || now - this->cf_row_ms_ > 3000);
  std::string desc[2];
  this->digits_change_ms_ = now;
  this->row_ok_[0] = this->row_ok_[1] = false;
  for (int r = 0; r < 2; r++) {
    char t[48];
    if (st[r] == 0)
      snprintf(t, sizeof(t), "blank");
    else if (st[r] < 0)
      snprintf(t, sizeof(t), "?? [%02X %02X]", d[r * 4], d[r * 4 + 2]);
    else
      snprintf(t, sizeof(t), "%d", value[r]);
    desc[r] = t;
    if (st[r] < 0)
      ESP_LOGW(TAG_DECODE, "unknown %s digit bytes tens=%02X ones=%02X: please note what the display shows",
               ROW_NAME[r], d[r * 4], d[r * 4 + 2]);
    if (st[r] != 1)
      continue;

    if (!unit_ok)
      continue;
    if (this->unit_f_)
      value[r] = (int) lroundf((value[r] - 32) * 5.0f / 9.0f);  // keep everything in °C
    this->row_ok_[r] = true;
    this->row_value_[r] = value[r];
    this->row_lit_ms_[r] = now;
    // A lit phase of a blinking row is only a setpoint if the blink goes on: it is confirmed by the next blank
    // phase. (The screen the edit times out to shows measured temperatures, and the screen before it may too.)
    this->edit_cand_[r] = value[r];
    this->edit_cand_ms_[r] = now;
    this->edit_cand_in_blink_[r] = this->row_blink_ms_[r] != 0 && now - this->row_blink_ms_[r] < 900;
  }
  (void) editing;
  for (int r = 0; r < 2; r++) {
    if (st[r] == 0 && st[1 - r] == 1 && this->row_ok_[1 - r]) {
      // Row r blinking: the other row is lit on the edit screen, showing its setpoint.
      this->confirm_setpoint_(1 - r, value[1 - r], now);
      if (this->edit_cand_in_blink_[r] && now - this->edit_cand_ms_[r] < 900)
        this->confirm_setpoint_(r, this->edit_cand_[r], now);
    }
  }
  ESP_LOGI(TAG_DECODE, "digits %s | fridge %s, freezer %s | %s", hex(d, 8).c_str(), desc[0].c_str(),
           desc[1].c_str(), this->screen_state_);
  if (this->digits_raw_ != nullptr)
    this->digits_raw_->publish_state(hex(d, 8));
}

void SamsungFridge::confirm_setpoint_(int r, int v, uint32_t now) {
  this->row_conf_value_[r] = v;
  this->row_conf_ms_[r] = now;
  if (this->target_[r] == v)
    return;
  this->target_[r] = v;
  ESP_LOGI(TAG_DECODE, "%s target = %d", ROW_NAME[r], v);
  this->save_temps_();
  if (this->compartment_[r] != nullptr)
    this->compartment_[r]->update(this->current_[r], this->target_[r]);
}

// The door-open screen shows the actual temperature. Take the first reading that has been steady for a
// moment, before the open door warms the compartment. Frames only arrive here when they change, so this
// runs from loop() rather than per frame.
void SamsungFridge::check_current_(uint32_t now) {
  bool status = this->screen_on_ && !this->key_since_wake_ && !this->edit_since_wake_;
  if (!status || now - this->wake_ms_ < 800 || now - this->digits_change_ms_ < 500)
    return;
  // After a setpoint edit the door screen keeps showing the setpoints for a while (under ~2 min),
  // then switches to the measured temperatures.
  if (this->last_edit_end_ms_ != 0 && now - this->last_edit_end_ms_ < SETPOINT_HOLD_MS) {
    if (!this->hold_logged_) {
      ESP_LOGI(TAG_DECODE, "door screen within %u s of an edit: probably setpoints, not taking current",
               (unsigned) (SETPOINT_HOLD_MS / 1000));
      this->hold_logged_ = true;
    }
    return;
  }
  for (int r = 0; r < 2; r++) {
    if (!this->row_ok_[r] || this->current_taken_[r])
      continue;
    this->current_taken_[r] = true;
    this->current_[r] = this->row_value_[r];
    ESP_LOGI(TAG_DECODE, "%s current = %d", ROW_NAME[r], this->row_value_[r]);
    this->save_temps_();
    if (this->compartment_[r] != nullptr)
      this->compartment_[r]->update(this->current_[r], this->target_[r]);
  }
}

void SamsungFridge::save_temps_() {
  SavedTemps s{};
  for (int r = 0; r < 2; r++) {
    s.current[r] = this->current_[r];
    s.target[r] = this->target_[r];
  }
  this->pref_.save(&s);  // written to flash by ESPHome's periodic preference flush
}

void SamsungFridge::on_icons_(const uint8_t *e, uint32_t now) {
  uint8_t prev_e2 = this->cur_icons_[2];
  memcpy(this->cur_icons_, e, 8);

  // e2: 30 = ice maker off, C0 = on, F0 = both labels (ice row being edited; the chosen one blinks, so the
  // other phase shows only the label NOT chosen), 00 = screen asleep. The state is taken only from a steady
  // value (see ice_accept_), never from the blink phases.
  if (e[2] == 0xF0) {
    this->ice_row_ms_ = now;
    if (this->screen_on_)
      this->note_edit_(now, "ice maker row");
  } else if ((e[2] == 0xC0 || e[2] == 0x30) && now - this->ice_row_ms_ < 1500) {
    this->ice_blink_other_ = e[2];
    this->ice_blink_other_ms_ = now;
  }
  if (e[2] != this->ice_cand_) {
    this->ice_cand_ = e[2];
    this->ice_cand_ms_ = now;
  }
  bool digits_lit = false;
  for (int i = 0; i < 8; i++)
    digits_lit = digits_lit || this->cur_digits_[i] != 0;
  if (this->screen_on_ && digits_lit && prev_e2 != 0 && e[2] == 0)
    this->note_edit_(now, "ice maker icon blinking");
  if (e[4] & 0x0C)
    this->last_bell_ms_ = now;
  {
    bool f_lbl = (this->cur_digits_[3] & 0x80) && (this->cur_digits_[7] & 0x80);
    bool c_lbl = (e[0] & 0xC0) != 0;
    if (f_lbl && c_lbl) {
      this->cf_row_ms_ = now;
      this->note_edit_(now, "C/F row");
    }
    this->unit_frame_(f_lbl, c_lbl, now);
  }

  this->update_screen_(now);
  ESP_LOGI(TAG_DECODE, "icons  %s | ice maker %s%s | %s", hex(e, 8).c_str(),
           e[2] == 0xC0 ? "on" : e[2] == 0x30 ? "off" : e[2] == 0xF0 ? "on+off" : e[2] == 0 ? "-" : "??",
           (e[4] & 0x0C) ? " | door bell" : "", this->screen_state_);
  if (this->icons_raw_ != nullptr)
    this->icons_raw_->publish_state(hex(e, 8));
}

void SamsungFridge::loop() {
  if (!this->setup_ok_)
    return;
  uint32_t now = millis();

  // Key presses first, so a wake that follows a key is attributed to it.
  uint32_t kseq = this->key_press_seq_.load();
  if (kseq != this->key_seen_) {
    this->key_seen_ = kseq;
    this->last_key_ms_ = now;
    if (this->screen_on_)
      this->key_since_wake_ = true;
    uint8_t k = this->key_press_code_.load();
    const char *kn = key_name(k);
    ESP_LOGI(TAG_DECODE, "key %s (0x%02X), b1=%02X", kn ? kn : "unknown", k, this->display_b1_.load());
  }
  int key = this->display_key_.load(std::memory_order_relaxed);
  if (key != this->last_key_published_) {
    this->last_key_published_ = key;
    if (this->key_ != nullptr) {
      const char *kn = key_name((uint8_t) key);
      char t[8];
      snprintf(t, sizeof(t), "0x%02X", key);
      this->key_->publish_state(kn ? kn : t);
    }
  }

  uint8_t icons[8], digits[8], f19[3], unk[16];
  size_t unk_len = 0;
  bool icons_new = false, digits_new = false, f19_new = false, unk_new = false;
  portENTER_CRITICAL(&this->mux_);
  if (this->icons_seq_ != this->icons_seen_) {
    memcpy(icons, this->icons_, 8);
    this->icons_seen_ = this->icons_seq_;
    icons_new = true;
  }
  if (this->digits_seq_ != this->digits_seen_) {
    memcpy(digits, this->digits_, 8);
    this->digits_seen_ = this->digits_seq_;
    digits_new = true;
  }
  if (this->frame19_seq_ != this->frame19_seen_) {
    memcpy(f19, this->frame19_, 3);
    this->frame19_seen_ = this->frame19_seq_;
    f19_new = true;
  }
  if (this->unknown_seq_ != this->unknown_seen_) {
    unk_len = this->unknown_len_;
    memcpy(unk, this->unknown_, unk_len);
    this->unknown_seen_ = this->unknown_seq_;
    unk_new = true;
  }
  portEXIT_CRITICAL(&this->mux_);

  if (digits_new)
    this->on_digits_(digits, now);
  if (icons_new)
    this->on_icons_(icons, now);
  if (f19_new)
    ESP_LOGI(TAG_DECODE, "B3 19 frame changed: 19 %s", hex(f19, 3).c_str());
  if (unk_new)
    ESP_LOGI(TAG_DECODE, "other frame: %s", hex(unk, unk_len).c_str());
  if (!digits_new && !icons_new)
    this->update_screen_(now);  // let "editing" fall back once blinking stops
  this->check_current_(now);
  this->ice_accept_(now);
  if (this->ice_step_ != ICE_IDLE)
    this->ice_tick_(now);
  if (this->sp_step_ != SP_IDLE)
    this->sp_tick_(now);
  this->unit_tick_(now);
  if (this->unit_step_ != UNIT_IDLE)
    this->unit_seq_tick_(now);
  this->pending_tick_(now);
  this->publish_settings_(now);

  if (now - this->last_alive_check_ms_ >= 1000) {
    this->last_alive_check_ms_ = now;
    int64_t t = esp_timer_get_time();
    int64_t lp = this->last_poll_us_.load(), ld = this->last_display_frame_us_.load();
    if (this->main_bus_ok_ != nullptr)
      this->main_bus_ok_->publish_state(lp != 0 && t - lp < ALIVE_TIMEOUT_US);
    if (this->display_ok_ != nullptr)
      this->display_ok_->publish_state(ld != 0 && t - ld < ALIVE_TIMEOUT_US);

    bool alarm = this->last_bell_ms_ != 0 && now - this->last_bell_ms_ < BELL_HOLD_MS;
    if (alarm != this->door_alarm_state_ || !this->door_alarm_published_) {
      this->door_alarm_state_ = alarm;
      this->door_alarm_published_ = true;
      if (alarm)
        ESP_LOGI(TAG_DECODE, "door alarm (bell icon) on");
      if (this->door_alarm_ != nullptr)
        this->door_alarm_->publish_state(alarm);
    }
  }

  if (now - this->last_counter_ms_ >= 60000 || this->last_counter_ms_ == 0) {
    this->last_counter_ms_ = now | 1;
    if (this->display_ck_errors_s_ != nullptr)
      this->display_ck_errors_s_->publish_state(this->display_ck_errors_.load());
    if (this->bus_ck_errors_s_ != nullptr)
      this->bus_ck_errors_s_->publish_state(this->bus_ck_errors_.load());
    ESP_LOGD(TAG, "display: %u good, %u bad frames; replies sent: %u (%u injected); bus: %u good, %u bad, %u other frames",
             (unsigned) this->display_frames_.load(), (unsigned) this->display_ck_errors_.load(),
             (unsigned) this->replies_sent_.load(), (unsigned) this->injected_frames_.load(), (unsigned) this->bus_frames_.load(),
             (unsigned) this->bus_ck_errors_.load(), (unsigned) this->bus_unknown_.load());
  }
}

void SamsungFridge::dump_config() {
  ESP_LOGCONFIG(TAG, "Samsung RF French-door display bus, 9600 8N1 inverted:");
  ESP_LOGCONFIG(TAG, "  Mode: %s", this->inline_ ? "INLINE (ESP answers the main board's polls itself)" : "listen only");
  ESP_LOGCONFIG(TAG, "  Display TX in: GPIO%d", this->display_rx_pin_);
  if (this->inline_)
    ESP_LOGCONFIG(TAG, "  Replies to main board: GPIO%d", this->main_tx_pin_);
  ESP_LOGCONFIG(TAG, "  Main board TX in: GPIO%d", this->bus_rx_pin_);
  ESP_LOGCONFIG(TAG, "  Key injection: %s", this->inject_enabled_.load() ? "ENABLED" : "disabled");
  if (this->is_failed())
    ESP_LOGE(TAG, "  Setup FAILED");
}

// ---------------------------------------------------------------------------------------------
// Ice maker switch

void KeyInjectionSwitch::write_state(bool state) {
  if (this->parent_ == nullptr)
    return;
  this->parent_->set_injection_enabled(state);
  this->publish_state(this->parent_->injection_enabled());
}

void IceMakerSwitch::write_state(bool state) {
  if (this->parent_ != nullptr)
    this->parent_->request_ice_maker(state);
}

static const uint32_t ICE_STEADY_MS = 1500;  // blink phases last < 1 s, so a steady icon means a settled value

void SamsungFridge::ice_accept_(uint32_t now) {
  uint8_t e2 = this->ice_cand_;
  if (e2 != 0xC0 && e2 != 0x30)
    return;
  if (now - this->ice_cand_ms_ < ICE_STEADY_MS || now - this->ice_row_ms_ < ICE_STEADY_MS)
    return;
  bool st = e2 == 0xC0;
  if (this->ice_known_ && st == this->ice_state_)
    return;
  uint8_t v = st ? 1 : 0;
  this->ice_pref_.save(&v);
  this->ice_known_ = true;
  this->ice_state_ = st;
  ESP_LOGI(TAG, "Ice maker is %s", st ? "on" : "off");
  if (this->ice_maker_ != nullptr && this->ice_step_ == ICE_IDLE && this->pend_ice_ < 0)
    this->ice_maker_->publish_state(st);
}

void SamsungFridge::request_ice_maker(bool on) {
  if (!this->inline_ || !this->inject_enabled_.load()) {
    ESP_LOGW(TAG, "Ice maker %s requested, but control needs the ESP inline with key injection enabled; "
                  "showing the real state",
             on ? "on" : "off");
    if (this->ice_known_)  // unknown until the screen has shown it once; publish nothing rather than guess
      this->ice_maker_->publish_state(this->ice_state_);
    return;
  }
  this->pend_ice_ = on ? 1 : 0;  // one slot per setting: the latest request wins
  this->pend_change_ms_ = millis();
  this->pend_attempts_ = 0;
  this->next_try_ms_ = 0;
  ESP_LOGI(TAG, "Ice maker -> %s requested", on ? "on" : "off");
  this->ice_maker_->publish_state(on);  // shown as wanted while pending
  this->publish_pending_();
}

void SamsungFridge::start_ice_(bool on, uint32_t now) {
  this->pend_verify_ &= ~1;  // the sequence reads the panel itself
  this->ice_want_ = on;
  this->ice_step_ = ICE_WAKE;
  this->ice_start_ms_ = now;
  this->ice_presses_ = 0;
  this->ice_choose_presses_ = 0;
  ESP_LOGI(TAG, "Ice maker -> %s: starting key sequence", on ? "on" : "off");
  this->ice_press_ms_ = now;
  this->ice_presses_++;
  this->inject_key(KEY_SELECT, 8);
}

void SamsungFridge::ice_finish_(const char *why, bool ok) {
  if (ok)
    ESP_LOGI(TAG, "Ice maker sequence done: %s", why);
  else
    ESP_LOGE(TAG, "Ice maker sequence aborted: %s", why);
  if (!ok)
    this->pend_verify_ |= 1;  // after a failed attempt, only a completed sequence may clear it
  this->ice_step_ = ICE_IDLE;
  this->pending_result_(ok);
}

void SamsungFridge::ice_tick_(uint32_t now) {
  if (!this->inject_enabled_.load())
    return this->ice_finish_("key injection was turned off", false);
  if (now - this->ice_start_ms_ > 30000)
    return this->ice_finish_("timed out", false);
  if (this->ice_presses_ > 10)
    return this->ice_finish_("too many presses without reaching the ice maker", false);
  bool editing = this->edit_since_wake_ && now - this->last_edit_ms_ < EDIT_HOLD_MS;
  bool ice_row = this->ice_row_ms_ != 0 && now - this->ice_row_ms_ < 1200;
  uint32_t since = now - this->ice_press_ms_;
  // The label NOT chosen is what shows in the blink-off phase: OFF showing alone means ON is chosen.
  uint8_t want_other = this->ice_want_ ? 0x30 : 0xC0;
  bool chosen_ok = ice_row && this->ice_blink_other_ms_ > this->ice_press_ms_ && this->ice_blink_other_ == want_other;

  auto press = [&](uint8_t key) {
    this->ice_press_ms_ = now;
    this->ice_presses_++;
    this->inject_key(key, 8);
  };

  switch (this->ice_step_) {
    case ICE_WAKE:
      if (editing || ice_row) {
        this->ice_step_ = ICE_NAVIGATE;
        ESP_LOGD(TAG, "ice: edit screen reached");
      } else if (since > 3000) {
        press(KEY_SELECT);  // the first press after a wake can be swallowed
      }
      break;
    case ICE_NAVIGATE:
      // ○ steps fridge -> freezer -> C/F -> ice maker. Only ○ is pressed until the ice row shows F0, so the
      // C/F setting and the temperatures are never touched.
      if (ice_row && since > 600) {
        this->ice_step_ = ICE_CHOOSE;
        ESP_LOGD(TAG, "ice: ice maker row reached");
      } else if (!ice_row && since > 1500) {
        press(KEY_SELECT);
      }
      break;
    case ICE_CHOOSE:
      if (this->pend_ice_ >= 0 && (this->pend_ice_ == 1) != this->ice_want_) {
        this->ice_want_ = this->pend_ice_ == 1;  // newer request while choosing: follow it
        this->ice_choose_presses_ = 0;
        break;  // re-check the blinking choice on the next pass
      }
      if (!ice_row)
        return this->ice_finish_("left the ice maker row before choosing", false);
      if (chosen_ok) {
        this->ice_step_ = ICE_COMMIT;
        ESP_LOGD(TAG, "ice: %s chosen, committing", this->ice_want_ ? "ON" : "OFF");
        press(KEY_SELECT);
      } else if (since > 1500) {
        if (this->ice_choose_presses_ >= 2)
          return this->ice_finish_("could not choose the value; leaving it to time out unchanged", false);
        this->ice_choose_presses_++;
        press(this->ice_want_ ? KEY_LEFT : KEY_RIGHT);
      }
      break;
    case ICE_COMMIT:
      if (this->ice_known_ && this->ice_state_ == this->ice_want_)
        return this->ice_finish_(this->ice_want_ ? "ice maker on" : "ice maker off", true);
      // After ○ the panel blinks the committed value for about 5 s before it shows it steady.
      if (since > 12000)
        return this->ice_finish_("committed, but the state did not change", false);
      break;
    default:
      break;
  }
}

// ---------------------------------------------------------------------------------------------
// Setpoint change

static const int SP_MIN[2] = {1, -23};  // °C, fridge / freezer
static const int SP_MAX[2] = {7, -14};

bool SamsungFridge::request_setpoint(int row, int target) {
  if (row < 0 || row > 1)
    return false;
  if (target < SP_MIN[row] || target > SP_MAX[row]) {
    ESP_LOGW(TAG, "%s target %d is outside %d..%d", ROW_NAME[row], target, SP_MIN[row], SP_MAX[row]);
    return false;
  }
  if (!this->inline_ || !this->inject_enabled_.load()) {
    ESP_LOGW(TAG, "%s target %d requested, but control needs the ESP inline with key injection enabled",
             ROW_NAME[row], target);
    return false;
  }
  this->pend_sp_[row] = target;  // one slot per setting: the latest request wins
  this->pend_change_ms_ = millis();
  this->pend_attempts_ = 0;
  this->next_try_ms_ = 0;
  ESP_LOGI(TAG, "%s target -> %d requested", ROW_NAME[row], target);
  this->publish_pending_();
  return true;
}

void SamsungFridge::start_sp_(int row, int target, uint32_t now) {
  this->pend_verify_ &= ~(4 << row);
  this->sp_row_ = row;
  this->sp_want_ = target;
  this->sp_orig_target_ = this->target_[row];
  this->sp_have_start_ = false;
  this->sp_dir_ = 0;
  this->sp_noop_ = 0;
  this->sp_step_ = SP_WAKE;
  this->sp_start_ms_ = now;
  this->sp_presses_ = 1;
  this->sp_press_ms_ = now;
  ESP_LOGI(TAG, "%s target -> %d: starting key sequence", ROW_NAME[row], target);
  this->inject_key(KEY_SELECT, 8);
}

void SamsungFridge::sp_finish_(const char *why, bool ok) {
  int r = this->sp_row_;
  if (ok) {
    ESP_LOGI(TAG, "%s setpoint sequence done: %s", ROW_NAME[r], why);
  } else {
    ESP_LOGE(TAG, "%s setpoint sequence aborted: %s", ROW_NAME[r], why);
    this->pend_verify_ |= 4 << r;
    this->target_[r] = this->sp_orig_target_;  // nothing was committed
    this->save_temps_();
  }
  this->sp_step_ = SP_IDLE;
  this->pending_result_(ok);
}

// ---------------------------------------------------------------------------------------------
// Pending changes: a wanted value is kept until the panel shows it. One sequence runs at a time; a failed one
// is retried with back-off (1, 2, 4, 8 min), then only when the door is next opened.

static const int PEND_MAX_ATTEMPTS = 5;
static const uint32_t PEND_SETTLE_MS = 3000;

void SamsungFridge::pending_result_(bool ok) {
  uint32_t now = millis();
  if (ok) {
    this->pend_attempts_ = 0;
    this->next_try_ms_ = now + 3000;  // let the panel return to ready before the next change
  } else {
    this->pend_attempts_++;
    if (this->pend_attempts_ >= PEND_MAX_ATTEMPTS) {
      this->next_try_ms_ = UINT32_MAX;
      ESP_LOGW(TAG, "Pending change failed %d times; will retry when the fridge door is next opened",
               this->pend_attempts_);
    } else {
      this->next_try_ms_ = now + (60000u << (this->pend_attempts_ - 1));
      ESP_LOGW(TAG, "Pending change will be retried in %u min", (unsigned) ((60000u << (this->pend_attempts_ - 1)) / 60000));
    }
  }
  this->pending_tick_(now);  // clears what is now satisfied and republishes
}

void SamsungFridge::pending_tick_(uint32_t now) {
  bool changed = false;
  if (this->pend_ice_ >= 0 && !(this->pend_verify_ & 1) && this->ice_known_ &&
      this->ice_state_ == (this->pend_ice_ == 1) && this->ice_step_ == ICE_IDLE) {
    this->pend_ice_ = -1;
    changed = true;
  }
  for (int r = 0; r < 2; r++) {
    if (this->pend_sp_[r] != PEND_NONE && !(this->pend_verify_ & (4 << r)) &&
        this->target_[r] == this->pend_sp_[r] && this->sp_step_ == SP_IDLE) {
      this->pend_sp_[r] = PEND_NONE;
      changed = true;
    }
  }
  if (this->pend_unit_c_ && this->unit_published_ && !this->unit_f_ && this->unit_step_ == UNIT_IDLE) {
    this->pend_unit_c_ = false;
    changed = true;
  }
  bool any = this->pend_unit_c_ || this->pend_ice_ >= 0 || this->pend_sp_[0] != PEND_NONE ||
             this->pend_sp_[1] != PEND_NONE;
  if (!any)
    this->pend_attempts_ = 0;
  if (changed || !any) {
    if (this->ice_maker_ != nullptr && this->ice_known_ && this->pend_ice_ < 0 && this->ice_step_ == ICE_IDLE &&
        (!this->ice_maker_->state != !this->ice_state_))
      this->ice_maker_->publish_state(this->ice_state_);
    for (int r = 0; r < 2; r++)
      if (changed && this->pend_sp_[r] == PEND_NONE && this->sp_step_ == SP_IDLE && this->compartment_[r] != nullptr)
        this->compartment_[r]->update(this->current_[r], this->target_[r]);
    this->publish_pending_();
  }
  if (!any || this->ice_step_ != ICE_IDLE || this->sp_step_ != SP_IDLE || this->unit_step_ != UNIT_IDLE ||
      !this->inject_enabled_.load())
    return;
  if (this->next_try_ms_ == UINT32_MAX || (int32_t) (now - this->next_try_ms_) < 0)
    return;
  if (now - this->pend_change_ms_ < PEND_SETTLE_MS)
    return;  // wait until requests stop arriving, so 4, 6, 4, 7, 3 in quick succession only applies 3
  // Deterministic start: never act on a panel whose state we can't vouch for. The main board must be polling,
  // and any edit left open (by a previous sequence cut short by a restart, say) must have timed out: no edit
  // evidence for 6 s. Every sequence then starts the same way, from asleep or ready, and checks each step.
  {
    int64_t lp = this->last_poll_us_.load();
    bool polling = lp != 0 && esp_timer_get_time() - lp < 500000;
    bool edit_open = this->last_edit_ms_ != 0 && now - this->last_edit_ms_ < 6000;
    if (!polling || edit_open || now < 8000)
      return;
  }
  if (this->pend_dirty_) {
    global_preferences->sync();  // one flash write per settled batch of requests
    this->pend_dirty_ = false;
  }
  if (this->pend_unit_c_) {
    this->start_unit_(now);
  } else if (this->unit_f_) {
    return;  // setpoints are only changed in °C
  } else if (this->pend_ice_ >= 0) {
    this->start_ice_(this->pend_ice_ == 1, now);
  } else {
    int r = this->pend_sp_[0] != PEND_NONE ? 0 : 1;
    this->start_sp_(r, this->pend_sp_[r], now);
  }
  this->publish_pending_();
}

void SamsungFridge::publish_pending_() {
  SavedPending now_p{0x5A, this->pend_ice_, this->pend_unit_c_, {this->pend_sp_[0], this->pend_sp_[1]}};
  const SavedPending &o = this->saved_pending_;
  if (now_p.ice != o.ice || now_p.unit_c != o.unit_c || now_p.sp[0] != o.sp[0] || now_p.sp[1] != o.sp[1]) {
    this->saved_pending_ = now_p;
    this->pend_pref_.save(&now_p);  // RAM until the next flash flush (or sync below before keys are pressed)
    this->pend_dirty_ = true;
  }
  std::string s;
  if (this->pend_unit_c_)
    s += "unit °C";
  if (this->pend_ice_ >= 0)
    s += std::string(s.empty() ? "" : ", ") + (this->pend_ice_ ? "ice maker on" : "ice maker off");
  for (int r = 0; r < 2; r++) {
    if (this->pend_sp_[r] == PEND_NONE)
      continue;
    if (!s.empty())
      s += ", ";
    s += std::string(ROW_NAME[r]) + " " + std::to_string(this->pend_sp_[r]);
  }
  if (s.empty()) {
    s = "none";
  } else if (this->ice_step_ != ICE_IDLE || this->sp_step_ != SP_IDLE || this->unit_step_ != UNIT_IDLE) {
    s += " (in progress)";
  } else if (this->pend_attempts_ > 0) {
    s += this->next_try_ms_ == UINT32_MAX ? " (waiting for the door)"
                                          : " (retry " + std::to_string(this->pend_attempts_) + ")";
  }
  if (this->pending_s_ != nullptr && (!this->pending_s_->has_state() || this->pending_s_->state != s))
    this->pending_s_->publish_state(s);
}

// ---------------------------------------------------------------------------------------------
// Temperature unit. °C: e0 has C0 and the °F labels (d3/d7 bit 80) are off; °F: the opposite. Only a steady
// picture away from the C/F row counts, because the C/F row blinks one label while showing both.

void SamsungFridge::unit_frame_(bool f_lbl, bool c_lbl, uint32_t now) {
  int cand = (f_lbl && !c_lbl) ? 1 : (c_lbl && !f_lbl) ? 0 : -1;
  if (cand < 0)
    return;
  if (cand != this->unit_cand_) {
    this->unit_cand_ = cand;
    this->unit_cand_ms_ = now;
  }
}

void SamsungFridge::unit_tick_(uint32_t now) {
  if (this->unit_cand_ < 0 || !this->screen_on_)
    return;
  if (now - this->unit_cand_ms_ < 2000 || (this->cf_row_ms_ != 0 && now - this->cf_row_ms_ < 3000))
    return;
  bool f = this->unit_cand_ == 1;
  if (this->unit_published_ && f == this->unit_f_)
    return;
  this->unit_published_ = true;
  this->unit_f_ = f;
  ESP_LOGW(TAG, "Panel temperature unit is %s", f ? "°F" : "°C");
  if (this->unit_s_ != nullptr)
    this->unit_s_->publish_state(f ? "°F" : "°C");
  if (f && this->keep_celsius_ && !this->pend_unit_c_) {
    ESP_LOGW(TAG, "Switching the panel back to °C (keep_celsius)");
    this->pend_unit_c_ = true;
    this->pend_attempts_ = 0;
    this->next_try_ms_ = now + 2000;
    this->publish_pending_();
  }
}

void SamsungFridge::start_unit_(uint32_t now) {
  this->pend_verify_ &= ~2;
  this->unit_step_ = UNIT_WAKE;
  this->unit_start_ms_ = now;
  this->unit_presses_ = 1;
  this->unit_press_ms_ = now;
  ESP_LOGI(TAG, "Unit -> °C: starting key sequence");
  this->inject_key(KEY_SELECT, 8);
}

void SamsungFridge::unit_finish_(const char *why, bool ok) {
  if (ok)
    ESP_LOGI(TAG, "Unit sequence done: %s", why);
  else
    ESP_LOGE(TAG, "Unit sequence aborted: %s", why);
  if (!ok)
    this->pend_verify_ |= 2;
  this->unit_step_ = UNIT_IDLE;
  this->pending_result_(ok);
}

void SamsungFridge::unit_seq_tick_(uint32_t now) {
  if (!this->inject_enabled_.load())
    return this->unit_finish_("key injection was turned off", false);
  if (now - this->unit_start_ms_ > 40000)
    return this->unit_finish_("timed out", false);
  if (this->unit_presses_ > 10)
    return this->unit_finish_("too many presses", false);
  bool editing = this->edit_since_wake_ && now - this->last_edit_ms_ < EDIT_HOLD_MS;
  bool cf_row = this->cf_row_ms_ != 0 && now - this->cf_row_ms_ < 1200;
  uint32_t since = now - this->unit_press_ms_;
  auto press = [&](uint8_t key) {
    this->unit_press_ms_ = now;
    this->unit_presses_++;
    this->inject_key(key, 8);
  };
  switch (this->unit_step_) {
    case UNIT_WAKE:
      if (editing) {
        this->unit_step_ = UNIT_NAVIGATE;
      } else if (since > 3000) {
        press(KEY_SELECT);
      }
      break;
    case UNIT_NAVIGATE:
      // Only ○ until the C/F row shows both labels; then › (°C is the right-hand choice) and ○ to commit.
      if (cf_row && since > 600) {
        this->unit_step_ = UNIT_CHOOSE;
        press(KEY_RIGHT);
      } else if (!cf_row && since > 1500) {
        press(KEY_SELECT);
      }
      break;
    case UNIT_CHOOSE:
      if (since > 1000) {
        this->unit_step_ = UNIT_COMMIT;
        press(KEY_SELECT);
      }
      break;
    case UNIT_COMMIT:
      if (this->unit_known_ && !this->unit_f_)
        return this->unit_finish_("panel shows °C", true);
      if (since > 12000)
        return this->unit_finish_("committed, but the panel still shows °F", false);
      break;
    default:
      break;
  }
}

void SamsungFridge::publish_settings_(uint32_t now) {
  bool editing = this->edit_since_wake_ && now - this->last_edit_ms_ < EDIT_HOLD_MS;
  if (editing || this->sp_step_ != SP_IDLE)
    return;  // the edit screen shows values that are not committed yet
  sensor::Sensor *sp[2] = {this->fridge_setpoint_s_, this->freezer_setpoint_s_};
  for (int r = 0; r < 2; r++) {
    float v = this->target_[r];
    if (sp[r] == nullptr || std::isnan(v))
      continue;
    if (!sp[r]->has_state() || sp[r]->state != v)
      sp[r]->publish_state(v);
  }
  if (this->ice_actual_s_ != nullptr && this->ice_known_ &&
      (!this->ice_actual_s_->has_state() || this->ice_actual_s_->state != this->ice_state_))
    this->ice_actual_s_->publish_state(this->ice_state_);
}

void SamsungFridge::sp_tick_(uint32_t now) {
  int r = this->sp_row_;
  if (!this->inject_enabled_.load())
    return this->sp_finish_("key injection was turned off", false);
  if (now - this->sp_start_ms_ > 45000)
    return this->sp_finish_("timed out", false);
  if (this->sp_presses_ > 25)
    return this->sp_finish_("too many presses", false);
  bool editing = this->edit_since_wake_ && now - this->last_edit_ms_ < EDIT_HOLD_MS;
  bool row_sel = this->row_blink_ms_[r] != 0 && now - this->row_blink_ms_[r] < 1500;
  bool other_sel = this->row_blink_ms_[1 - r] != 0 && now - this->row_blink_ms_[1 - r] < 1500;
  uint32_t since = now - this->sp_press_ms_;

  auto press = [&](uint8_t key) {
    this->sp_press_ms_ = now;
    this->sp_presses_++;
    this->inject_key(key, 8);
  };

  switch (this->sp_step_) {
    case SP_WAKE:
      if (editing) {
        this->sp_step_ = SP_NAVIGATE;
        ESP_LOGD(TAG, "setpoint: edit screen reached");
      } else if (since > 3000) {
        press(KEY_SELECT);  // the first press after a wake can be swallowed
      }
      break;
    case SP_NAVIGATE:
      // ○ steps fridge -> freezer -> C/F -> ice maker; with nothing changed it only moves on.
      if (row_sel && !other_sel && since > 700) {
        this->sp_step_ = SP_ADJUST;
        this->sp_sel_ms_ = this->row_blink_ms_[r];
        ESP_LOGD(TAG, "setpoint: %s row selected", ROW_NAME[r]);
      } else if (!row_sel && since > 1500) {
        press(KEY_SELECT);
      }
      break;
    case SP_ADJUST: {
      if (!row_sel && since > 3000)
        return this->sp_finish_("the row is no longer selected", false);
      // Wait for the value as shown after the last press (the row blinks, so it is lit about every 0.5 s).
      // The first value must come after the row blinked, so it is the setpoint, not the ready screen.
      if (this->row_conf_ms_[r] <= this->sp_press_ms_ + 150 || this->row_conf_ms_[r] <= this->sp_sel_ms_) {
        if (since > 4000)  // the lit phase comes about once a second, and a garbled frame can skip one
          return this->sp_finish_("no value shown after the last press", false);
        break;
      }
      if (since < 400)
        break;
      // A newer request for this setting while adjusting: follow it instead of finishing the old value.
      if (this->pend_sp_[r] != PEND_NONE && this->pend_sp_[r] != this->sp_want_) {
        ESP_LOGI(TAG, "setpoint: %s target changed to %d while adjusting", ROW_NAME[r], this->pend_sp_[r]);
        this->sp_want_ = this->pend_sp_[r];
      }
      int v = this->row_conf_value_[r];
      if (!this->sp_have_start_) {
        if (v < SP_MIN[r] - 1 || v > SP_MAX[r] + 1)
          return this->sp_finish_("panel value out of range (°F?)", false);
        this->sp_have_start_ = true;
      } else if (this->sp_dir_ != 0) {
        if (v == this->sp_last_ + this->sp_dir_) {
          this->sp_noop_ = 0;
        } else if (v == this->sp_last_) {
          if (++this->sp_noop_ > 2)
            return this->sp_finish_("value stopped changing", false);
        } else {
          return this->sp_finish_("value moved unexpectedly", false);
        }
      }
      this->sp_last_ = v;
      if (v == this->sp_want_) {
        this->sp_step_ = SP_COMMIT;
        ESP_LOGD(TAG, "setpoint: %s shows %d, committing", ROW_NAME[r], v);
        press(KEY_SELECT);
      } else {
        this->sp_dir_ = v < this->sp_want_ ? 1 : -1;
        press(this->sp_dir_ > 0 ? KEY_RIGHT : KEY_LEFT);
      }
      break;
    }
    case SP_COMMIT:
      // After ○ the panel goes back to ready mode; done once the row has stopped blinking.
      if (since > 2500 && now - this->row_blink_ms_[r] > 2500) {
        this->target_[r] = this->sp_want_;
        this->save_temps_();
        return this->sp_finish_("committed", true);
      }
      if (since > 15000) {
        this->target_[r] = this->sp_want_;
        this->save_temps_();
        return this->sp_finish_("committed (row still blinking at 15 s)", true);
      }
      break;
    default:
      break;
  }
}

// ---------------------------------------------------------------------------------------------
// Compartment (climate entity)

void FridgeCompartment::init() {
  this->mode = climate::CLIMATE_MODE_COOL;
  this->current_temperature = NAN;
  this->target_temperature = NAN;
}

void FridgeCompartment::update(float current, float target) {
  this->current_temperature = current;
  this->target_temperature = target;
  this->publish_state();
}

climate::ClimateTraits FridgeCompartment::traits() {
  climate::ClimateTraits t{};
  t.add_feature_flags(climate::CLIMATE_SUPPORTS_CURRENT_TEMPERATURE);
  t.set_supported_modes({climate::CLIMATE_MODE_COOL});
  t.set_visual_temperature_step(1.0f);
  t.set_visual_target_temperature_step(1.0f);
  return t;
}

void FridgeCompartment::control(const climate::ClimateCall &call) {
  auto t = call.get_target_temperature();
  if (t.has_value() && this->parent_ != nullptr && this->parent_->request_setpoint(this->row_, (int) lroundf(*t))) {
    this->target_temperature = *t;  // shown as requested; corrected from the panel if it doesn't stick
    this->publish_state();
    return;
  }
  this->publish_state();  // revert the UI to the real values
}

}  // namespace samsung_rf_fridge
}  // namespace esphome
