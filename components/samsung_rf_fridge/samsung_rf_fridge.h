#pragma once

#include <atomic>
#include <cmath>
#include <cstdint>

#include "esphome/core/component.h"
#include "esphome/core/preferences.h"
#include "esphome/components/binary_sensor/binary_sensor.h"
#include "esphome/components/climate/climate.h"
#include "esphome/components/sensor/sensor.h"
#include "esphome/components/switch/switch.h"
#include "esphome/components/text_sensor/text_sensor.h"

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace esphome {
namespace samsung_rf_fridge {

// Key codes in byte 2 of the display's 9C reply.
static const uint8_t KEY_SELECT = 0x10;  // ○
static const uint8_t KEY_RIGHT = 0x02;   // ›
static const uint8_t KEY_LEFT = 0x80;    // ‹

class SamsungFridge;

// Fridge or freezer compartment. A target set from Home Assistant presses the panel keys (needs `inline: true`
// and key injection enabled); otherwise it is logged and reverted.
class FridgeCompartment : public climate::Climate {
 public:
  void set_name_tag(const char *tag) { this->tag_ = tag; }
  void set_parent(SamsungFridge *p, int row) {
    this->parent_ = p;
    this->row_ = row;
  }
  void init();
  void update(float current, float target);

 protected:
  climate::ClimateTraits traits() override;
  void control(const climate::ClimateCall &call) override;
  const char *tag_{"compartment"};
  SamsungFridge *parent_{nullptr};
  int row_{0};
};

// Ice maker on/off. Shows the state read from the display. Switching it from Home Assistant presses the panel
// keys for you, which needs `inline: true` and key injection enabled; otherwise the request is logged and the
// switch snaps back to the real state.
class IceMakerSwitch : public switch_::Switch {
 public:
  void set_parent(SamsungFridge *p) { this->parent_ = p; }

 protected:
  void write_state(bool state) override;
  SamsungFridge *parent_{nullptr};
};

// Master switch for pressing panel keys. Off: the ESP answers the main board's polls but never presses a key.
class KeyInjectionSwitch : public switch_::Switch {
 public:
  void set_parent(SamsungFridge *p) { this->parent_ = p; }

 protected:
  void write_state(bool state) override;
  SamsungFridge *parent_{nullptr};
};

class SamsungFridge : public Component {
 public:
  void set_inline(bool v) { this->inline_ = v; }
  void set_pins(int display_rx, int main_tx, int bus_rx) {
    this->display_rx_pin_ = display_rx;
    this->main_tx_pin_ = main_tx;
    this->bus_rx_pin_ = bus_rx;
  }
  void set_fridge(FridgeCompartment *c) { this->compartment_[0] = c; }
  void set_freezer(FridgeCompartment *c) { this->compartment_[1] = c; }
  void set_ice_maker(IceMakerSwitch *s) { this->ice_maker_ = s; }
  void request_ice_maker(bool on);
  // Change a setpoint by pressing the panel keys (row 0 = fridge, 1 = freezer). Returns false if refused.
  bool request_setpoint(int row, int target);
  void set_fridge_setpoint_sensor(sensor::Sensor *s) { this->fridge_setpoint_s_ = s; }
  void set_freezer_setpoint_sensor(sensor::Sensor *s) { this->freezer_setpoint_s_ = s; }
  void set_ice_maker_actual_sensor(binary_sensor::BinarySensor *s) { this->ice_actual_s_ = s; }
  void set_unit_sensor(text_sensor::TextSensor *s) { this->unit_s_ = s; }
  void set_pending_sensor(text_sensor::TextSensor *s) { this->pending_s_ = s; }
  void set_keep_celsius(bool v) { this->keep_celsius_ = v; }
  void set_door_alarm_sensor(binary_sensor::BinarySensor *s) { this->door_alarm_ = s; }
  void set_fridge_door_sensor(binary_sensor::BinarySensor *s) { this->fridge_door_ = s; }
  void set_main_bus_ok_sensor(binary_sensor::BinarySensor *s) { this->main_bus_ok_ = s; }
  void set_display_ok_sensor(binary_sensor::BinarySensor *s) { this->display_ok_ = s; }
  void set_key_sensor(text_sensor::TextSensor *s) { this->key_ = s; }
  void set_screen_sensor(text_sensor::TextSensor *s) { this->screen_ = s; }
  void set_icons_raw_sensor(text_sensor::TextSensor *s) { this->icons_raw_ = s; }
  void set_digits_raw_sensor(text_sensor::TextSensor *s) { this->digits_raw_ = s; }
  void set_display_ck_errors_sensor(sensor::Sensor *s) { this->display_ck_errors_s_ = s; }
  void set_bus_ck_errors_sensor(sensor::Sensor *s) { this->bus_ck_errors_s_ = s; }

  // Key injection works only with `inline: true`. Off until enabled; inject_key() does nothing while off.
  void set_injection_enabled(bool en);
  bool injection_enabled() const { return this->inject_enabled_.load(); }
  // touch_b1: byte 1 to send with injected key frames (display shows 0A idle, 08-09 when touched); -1 keeps it.
  bool inject_key(int code, int polls, int touch_b1 = -1);

  float get_setup_priority() const override { return setup_priority::BUS + 100.0f; }
  void setup() override;
  void loop() override;
  void dump_config() override;

 protected:
  static void display_task_trampoline_(void *arg);
  static void bus_task_trampoline_(void *arg);
  void display_task_();
  void bus_task_();
  void handle_bus_frame_(const uint8_t *f, size_t len);
  void store_unknown_(const uint8_t *f, size_t len);
  void send_reply_();

  void on_digits_(const uint8_t *d, uint32_t now);
  void on_icons_(const uint8_t *e, uint32_t now);
  void update_screen_(uint32_t now);
  void publish_screen_(const char *s);
  void note_edit_(uint32_t now, const char *why);
  void save_temps_();
  void ice_tick_(uint32_t now);
  void ice_finish_(const char *why, bool ok);

  // Ice maker change (closed loop). The menu rows are fridge -> freezer -> C/F -> ice maker, one setting per pass.
  // On the ice maker row e2 shows "ON OFF" (F0) with the chosen value blinking; ‹ chooses ON, › chooses OFF and
  // ○ commits and returns to ready. Steps: wake -> ○ until the ice row shows F0 -> ‹/› until the wanted value
  // blinks -> ○ commits -> verify the steady icon.
  enum IceStep : uint8_t { ICE_IDLE, ICE_WAKE, ICE_NAVIGATE, ICE_CHOOSE, ICE_COMMIT };
  IceStep ice_step_{ICE_IDLE};
  bool ice_want_{false};
  bool ice_known_{false};
  bool ice_state_{false};
  uint32_t ice_start_ms_{0};
  uint32_t ice_press_ms_{0};
  int ice_presses_{0};
  int ice_choose_presses_{0};
  uint32_t ice_row_ms_{0};        // last time e2 was F0 (ice maker row being edited)
  uint8_t ice_blink_other_{0};    // during the ice row edit: the e2 value of the blink-off phase (the label NOT chosen)
  uint32_t ice_blink_other_ms_{0};
  uint8_t ice_cand_{0};           // latest e2, accepted as the state once steady (no F0) for ICE_STEADY_MS
  uint32_t ice_cand_ms_{0};
  void ice_accept_(uint32_t now);

  // Setpoint change (closed loop): wake -> ○ until the row blinks -> ‹/› one step at a time, checking each
  // step -> ○ commits. Aborting before the commit leaves the panel to time out with nothing changed.
  enum SpStep : uint8_t { SP_IDLE, SP_WAKE, SP_NAVIGATE, SP_ADJUST, SP_COMMIT };
  SpStep sp_step_{SP_IDLE};
  int sp_row_{0};
  int sp_want_{0};
  int sp_orig_target_{0};
  int sp_last_{0};       // value shown before the last ‹/› press
  int sp_dir_{0};        // direction of the last ‹/› press (+1 = ›, -1 = ‹, 0 = none yet)
  int sp_noop_{0};
  bool sp_have_start_{false};
  uint32_t sp_start_ms_{0};
  uint32_t sp_press_ms_{0};
  uint32_t sp_sel_ms_{0};
  uint32_t last_inject_ms_{0};  // loop()/API context only
  bool wake_by_key_{false};  // blink that proved the row was selected
  int sp_presses_{0};
  uint32_t row_blink_ms_[2]{0, 0};  // last time this row was blank while the other was lit (row selected)
  uint32_t row_lit_ms_[2]{0, 0};
  int edit_cand_[2]{0, 0};
  uint32_t edit_cand_ms_[2]{0, 0};
  bool edit_cand_in_blink_[2]{false, false};
  int row_conf_value_[2]{0, 0};     // setpoint confirmed on the blinking edit screen
  uint32_t row_conf_ms_[2]{0, 0};
  void confirm_setpoint_(int r, int v, uint32_t now);    // last time this row showed a value (row_value_)
  void sp_tick_(uint32_t now);
  void sp_finish_(const char *why, bool ok);
  void start_ice_(bool on, uint32_t now);
  // Temperature unit (°F labels = d3/d7 bit 80, °C labels = e0 C0).
  bool keep_celsius_{true};
  bool unit_known_{true};  // assumed °C until the panel shows otherwise
  bool unit_published_{false};
  bool unit_f_{false};
  int unit_cand_{-1};
  uint32_t unit_cand_ms_{0};
  uint32_t cf_row_ms_{0};  // last time both unit labels were lit (C/F row of the edit menu)
  bool pend_unit_c_{false};
  enum UnitStep : uint8_t { UNIT_IDLE, UNIT_WAKE, UNIT_NAVIGATE, UNIT_CHOOSE, UNIT_COMMIT };
  UnitStep unit_step_{UNIT_IDLE};
  uint32_t unit_start_ms_{0};
  uint32_t unit_press_ms_{0};
  int unit_presses_{0};
  void unit_frame_(bool f_lbl, bool c_lbl, uint32_t now);
  void unit_tick_(uint32_t now);
  void start_unit_(uint32_t now);
  void unit_seq_tick_(uint32_t now);
  void unit_finish_(const char *why, bool ok);
  void start_sp_(int row, int target, uint32_t now);

  // Wanted values not yet seen on the panel.
  static const int PEND_NONE = -1000;
  int8_t pend_ice_{-1};  // -1 none, 0 off, 1 on
  int pend_sp_[2]{PEND_NONE, PEND_NONE};
  int pend_attempts_{0};
  uint32_t pend_change_ms_{0};
  struct SavedPending {
    uint8_t magic;
    int8_t ice;
    bool unit_c;
    int16_t sp[2];
  };
  SavedPending saved_pending_{0x5A, -1, false, {PEND_NONE, PEND_NONE}};
  ESPPreferenceObject pend_pref_;
  bool pend_dirty_{false};
  uint8_t pend_verify_{0};  // restored after a restart: bit 1 ice, 2 unit, 4 fridge, 8 freezer
  uint32_t next_try_ms_{0};  // UINT32_MAX = wait for the door to open
  void pending_result_(bool ok);
  void pending_tick_(uint32_t now);
  void publish_pending_();
  void publish_settings_(uint32_t now);
  sensor::Sensor *fridge_setpoint_s_{nullptr};
  sensor::Sensor *freezer_setpoint_s_{nullptr};
  binary_sensor::BinarySensor *ice_actual_s_{nullptr};
  text_sensor::TextSensor *unit_s_{nullptr};
  text_sensor::TextSensor *pending_s_{nullptr};
  void check_current_(uint32_t now);

  struct SavedTemps {
    float current[2];
    float target[2];
  };
  ESPPreferenceObject pref_;
  ESPPreferenceObject ice_pref_;

  bool inline_{false};
  int display_rx_pin_{32};
  int main_tx_pin_{17};
  int bus_rx_pin_{16};
  bool setup_ok_{false};

  FridgeCompartment *compartment_[2]{nullptr, nullptr};
  IceMakerSwitch *ice_maker_{nullptr};
  binary_sensor::BinarySensor *door_alarm_{nullptr};
  binary_sensor::BinarySensor *fridge_door_{nullptr};
  binary_sensor::BinarySensor *main_bus_ok_{nullptr};
  binary_sensor::BinarySensor *display_ok_{nullptr};
  text_sensor::TextSensor *key_{nullptr};
  text_sensor::TextSensor *screen_{nullptr};
  text_sensor::TextSensor *icons_raw_{nullptr};
  text_sensor::TextSensor *digits_raw_{nullptr};
  sensor::Sensor *display_ck_errors_s_{nullptr};
  sensor::Sensor *bus_ck_errors_s_{nullptr};

  // ---- shared between the UART tasks and loop() ----
  std::atomic<bool> inject_enabled_{false};
  std::atomic<uint8_t> inject_code_{0};
  std::atomic<int> inject_remaining_{0};
  std::atomic<uint32_t> injected_frames_{0};
  std::atomic<uint8_t> inject_b1_{0x0A};
  std::atomic<uint32_t> replies_sent_{0};

  std::atomic<uint32_t> display_frames_{0};
  std::atomic<uint32_t> display_ck_errors_{0};
  std::atomic<int64_t> last_display_frame_us_{0};
  std::atomic<uint8_t> display_key_{0};
  std::atomic<uint8_t> display_b1_{0};
  std::atomic<uint32_t> key_press_seq_{0};  // counts 00 -> key transitions
  std::atomic<uint8_t> key_press_code_{0};

  std::atomic<uint32_t> bus_frames_{0};
  std::atomic<uint32_t> bus_ck_errors_{0};
  std::atomic<uint32_t> bus_unknown_{0};
  std::atomic<int64_t> last_poll_us_{0};

  portMUX_TYPE mux_ = portMUX_INITIALIZER_UNLOCKED;
  uint8_t icons_[8]{};
  uint8_t digits_[8]{};
  uint8_t frame19_[3]{};
  uint8_t pend_digits_[8]{0xFF};
  uint8_t pend_icons_[8]{0xFF};
  uint8_t pend_19_[3]{0xFF};
  uint8_t unknown_[16]{};
  size_t unknown_len_{0};
  bool icons_valid_{false};
  bool digits_valid_{false};
  uint32_t icons_seq_{0};
  uint32_t digits_seq_{0};
  uint32_t frame19_seq_{0};
  uint32_t unknown_seq_{0};

  // ---- loop()-only state ----
  uint32_t icons_seen_{0};
  uint32_t digits_seen_{0};
  uint32_t frame19_seen_{0};
  uint32_t unknown_seen_{0};
  uint32_t key_seen_{0};
  int last_key_published_{-1};
  uint32_t last_alive_check_ms_{0};
  uint32_t last_counter_ms_{0};

  uint8_t cur_digits_[8]{};
  uint8_t cur_icons_[8]{};
  bool screen_on_{false};
  uint32_t wake_ms_{0};
  bool key_since_wake_{false};
  uint32_t last_key_ms_{0};
  uint32_t last_edit_ms_{0};      // last time we saw proof of the edit screen (blinking row or icon, C/F row)
  bool edit_since_wake_{false};
  uint32_t last_edit_end_ms_{0};
  bool hold_logged_{false};
  uint32_t last_bell_ms_{0};
  bool door_alarm_state_{false};
  bool door_alarm_published_{false};
  const char *screen_state_{""};
  // per row: 0 = fridge, 1 = freezer
  float target_[2]{NAN, NAN};
  float current_[2]{NAN, NAN};
  int row_value_[2]{0, 0};
  bool row_ok_[2]{false, false};
  uint32_t digits_change_ms_{0};
  bool current_taken_[2]{false, false};
};

}  // namespace samsung_rf_fridge
}  // namespace esphome
