#include "pool_controller.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>

#include "esphome/core/hal.h"
#include "esphome/core/log.h"

namespace esphome {
namespace pool_controller {

static const char *const TAG = "pool_controller";
static const uint8_t RELEASE_PAYLOAD[3] = {0x00, 0x00, 0x00};

// Diagnostic toggle: when true, only count RX bytes and skip all frame parsing,
// state handling and transmission. Used to isolate a boot-time crash/rollback.
static constexpr bool LISTEN_ONLY_DIAGNOSTIC = false;

void PoolSwitch::write_state(bool state) { this->parent_->request_pump(this->pump_, state); }

void HeaterPumpSelect::control(const std::string &value) { this->parent_->request_heater(value); }

void BlowerCycleButton::press_action() { this->parent_->request_blower_cycle(); }

void KeyButton::press_action() { this->parent_->request_key(this->p0_, this->p1_, this->p2_, this->hold_ms_); }

void PoolController::setup() {
  if (this->direction_pin_ != nullptr) {
    this->direction_pin_->setup();
    this->direction_pin_->digital_write(false);
  }
  this->logical_.reserve(64);
  ESP_LOGI(TAG, "Listening for proprietary pool traffic at 19200 8N1");
}

void PoolController::dump_config() {
  ESP_LOGCONFIG(TAG, "Pool controller:");
  if (this->direction_pin_ != nullptr)
    LOG_PIN("  RS-485 direction pin: ", this->direction_pin_);
}

bool PoolController::deadline_reached_(uint32_t now, uint32_t deadline) {
  return static_cast<int32_t>(now - deadline) >= 0;
}

void PoolController::loop() {
  // Key presses must be sent immediately after a command-0x30 poll, before the controller's
  // next frame. The ESPHome main loop otherwise sleeps until woken (about once per poll), so
  // run it continuously while an action is in progress.
  if (this->phase_ == Phase::IDLE) {
    this->high_freq_.stop();
    this->fast_loop_ready_ = false;
  } else {
    this->high_freq_.start();
  }

  while (this->uart_parent_->available()) {
    uint8_t value;
    if (this->uart_parent_->read_byte(&value)) {
      this->rx_byte_count_++;
      if (this->rx_sample_.size() < 32)
        this->rx_sample_.push_back(value);
      ESP_LOGV(TAG, "RX 0x%02X", value);
      if (!LISTEN_ONLY_DIAGNOSTIC)
        this->consume_byte_(value);
    }
  }

  const uint32_t now_us = micros();
  const uint32_t now_ms = millis();
  if (this->phase_ != Phase::IDLE)
    this->fast_loop_ready_ = true;

  if (now_ms - this->last_report_ms_ >= 5000) {
    this->last_report_ms_ = now_ms;
    if (this->rx_byte_count_ == this->last_reported_bytes_) {
      ESP_LOGI(TAG, "No serial bytes received (total=%u). Check RS-485 A/B polarity, common ground, and 19200 8N1.",
               (unsigned) this->rx_byte_count_);
    } else {
      char hex[8 * 32];
      size_t pos = 0;
      for (uint8_t b : this->rx_sample_)
        pos += snprintf(hex + pos, sizeof(hex) - pos, "%02X ", b);
      ESP_LOGI(TAG, "Serial RX total_bytes=%u frames=%u checksum_errors=%u oversized_frames=%u sample=%s",
               (unsigned) this->rx_byte_count_, (unsigned) this->frame_count_, (unsigned) this->checksum_error_count_,
               (unsigned) this->oversized_frame_count_, hex);
    }
    this->last_reported_bytes_ = this->rx_byte_count_;
    this->rx_sample_.clear();
  }

  if (LISTEN_ONLY_DIAGNOSTIC)
    return;

  if (this->phase_ == Phase::PRESS_SCHEDULED && deadline_reached_(now_us, this->transmit_at_)) {
    this->send_frame_(this->action_payload_);
    this->phase_ = Phase::WAIT_PRESS_ACK;
    // The 0x38 acknowledgement arrives a few ms after the transmission ends.
    this->deadline_ = millis() + 50;
  } else if (this->phase_ == Phase::RELEASE_SCHEDULED && deadline_reached_(now_us, this->transmit_at_)) {
    this->send_frame_(RELEASE_PAYLOAD);
    this->finish_release_();
  } else if (this->phase_ == Phase::WAIT_PRESS_ACK && deadline_reached_(now_ms, this->deadline_)) {
    this->press_accepted_ = false;
    this->phase_ = Phase::WAIT_RELEASE_SLOT;
  } else if (this->phase_ == Phase::WAIT_VERIFY && deadline_reached_(now_ms, this->deadline_)) {
    this->action_failed_ = true;
    this->phase_ = Phase::WAIT_RELEASE_SLOT;
    ESP_LOGW(TAG, "Input was acknowledged without the expected state");
  } else if (this->phase_ == Phase::HOLDING && deadline_reached_(now_ms, this->deadline_)) {
    this->phase_ = Phase::WAIT_RELEASE_SLOT;
  }
}

void PoolController::consume_byte_(uint8_t value) {
  if (!this->in_frame_) {
    if (value == STX) {
      this->in_frame_ = true;
      this->escaped_ = false;
      this->awaiting_checksum_ = false;
      this->logical_.clear();
    }
    return;
  }

  if (this->awaiting_checksum_) {
    uint8_t checksum = 0;
    for (uint8_t byte : this->logical_)
      checksum ^= byte;
    if (!this->logical_.empty() && checksum == value) {
      this->frame_count_++;
      std::vector<uint8_t> payload(this->logical_.begin() + 1, this->logical_.end());
      ESP_LOGD(TAG, "Frame cmd=0x%02X payload_len=%u", this->logical_[0], (unsigned) payload.size());
      this->handle_frame_(this->logical_[0], payload);
    } else {
      // Counted only; logging every occurrence flooded the log buffer and stalled
      // the loop on a busy/noisy bus (the same cause as the earlier watchdog rollback).
      this->checksum_error_count_++;
    }
    this->in_frame_ = false;
    return;
  }

  if (this->escaped_) {
    this->logical_.push_back(value);
    this->escaped_ = false;
  } else if (value == DLE) {
    this->escaped_ = true;
  } else if (value == ETX) {
    this->awaiting_checksum_ = true;
  } else {
    this->logical_.push_back(value);
  }

  if (this->logical_.size() > 96) {
    // Counted only; see note above about avoiding per-event logging here.
    this->oversized_frame_count_++;
    this->in_frame_ = false;
  }
}

void PoolController::handle_frame_(uint8_t command, const std::vector<uint8_t> &payload) {
  if (command == 0x30) {
    this->update_equipment_(payload);
    if (this->phase_ == Phase::WAIT_VERIFY && this->expected_state_seen_())
      this->start_hold_();
    this->schedule_from_slot_();
  } else if (command == 0x38 && this->phase_ == Phase::WAIT_PRESS_ACK) {
    this->press_accepted_ = true;
    if (this->action_ == ActionKind::BLOWER || this->expected_state_seen_()) {
      this->start_hold_();
    } else {
      this->phase_ = Phase::WAIT_VERIFY;
      this->deadline_ = millis() + 100;
    }
  } else if (command == 0x21 || command == 0x22) {
    this->update_display_(command, payload);
  } else if (command == 0x25) {
    this->publish_hex_(this->cmd_25_entity_, payload, this->cmd_25_last_);
    this->update_clock_(payload);
  } else if (command == 0x28) {
    this->publish_hex_(this->cmd_28_entity_, payload, this->cmd_28_last_);
  } else if (command == 0x31) {
    this->publish_hex_(this->cmd_31_entity_, payload, this->cmd_31_last_);
  } else if (command == 0x32) {
    this->publish_hex_(this->cmd_32_entity_, payload, this->cmd_32_last_);
  }
}

void PoolController::schedule_from_slot_() {
  // Only polls read by a continuously running loop have an accurate arrival time.
  if (!this->fast_loop_ready_)
    return;
  if (this->phase_ == Phase::WAIT_PRESS_SLOT) {
    this->transmit_at_ = micros();
    this->phase_ = Phase::PRESS_SCHEDULED;
  } else if (this->phase_ == Phase::WAIT_RELEASE_SLOT) {
    this->transmit_at_ = micros();
    this->phase_ = Phase::RELEASE_SCHEDULED;
  }
}

void PoolController::send_frame_(const uint8_t payload[3]) {
  std::vector<uint8_t> frame;
  frame.reserve(10);
  frame.push_back(STX);
  uint8_t checksum = 0;
  const uint8_t logical[4] = {0x80, payload[0], payload[1], payload[2]};
  for (uint8_t value : logical) {
    checksum ^= value;
    if (value == STX || value == ETX || value == DLE)
      frame.push_back(DLE);
    frame.push_back(value);
  }
  frame.push_back(ETX);
  frame.push_back(checksum);

  if (this->direction_pin_ != nullptr) {
    this->direction_pin_->digital_write(true);
    delayMicroseconds(100);
  }
  this->uart_parent_->write_array(frame.data(), frame.size());
  this->uart_parent_->flush();
  if (this->direction_pin_ != nullptr)
    this->direction_pin_->digital_write(false);
}

void PoolController::update_equipment_(const std::vector<uint8_t> &payload) {
  if (payload.size() < 4)
    return;

  const int8_t pump_a = (payload[2] & 0x10) != 0;
  const int8_t pump_b = (payload[2] & 0x80) != 0;
  int8_t heater = 0;
  if ((payload[2] & 0x03) == 0x03)
    heater = (payload[3] & 0x04) ? 1 : 2;

  if (pump_a != this->pump_a_state_) {
    this->pump_a_state_ = pump_a;
    if (this->pump_a_entity_ != nullptr)
      this->pump_a_entity_->publish_state(pump_a == 1);
  }
  if (pump_b != this->pump_b_state_) {
    this->pump_b_state_ = pump_b;
    if (this->pump_b_entity_ != nullptr)
      this->pump_b_entity_->publish_state(pump_b == 1);
  }
  if (heater != this->heater_state_) {
    this->heater_state_ = heater;
    if (this->heater_entity_ != nullptr) {
      static const char *const STATES[3] = {"OFF", "AUTO", "LOW"};
      this->heater_entity_->publish_state(STATES[heater]);
    }
  }
}

std::string PoolController::display_text_(const std::vector<uint8_t> &payload) {
  std::string result(payload.begin(), payload.end());
  while (!result.empty() && std::isspace(static_cast<unsigned char>(result.back())))
    result.pop_back();
  return result;
}

std::string PoolController::upper_(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(), [](unsigned char character) {
    return static_cast<char>(std::toupper(character));
  });
  return value;
}

void PoolController::update_display_(uint8_t command, const std::vector<uint8_t> &payload) {
  const std::string text = display_text_(payload);
  if (command == 0x21) {
    if (text != this->display_21_ && this->display_line_1_entity_ != nullptr)
      this->display_line_1_entity_->publish_state(text);
    this->display_21_ = text;
  } else {
    if (text != this->display_22_ && this->display_line_2_entity_ != nullptr)
      this->display_line_2_entity_->publish_state(text);
    this->display_22_ = text;
  }
  this->publish_temp_(this->pool_temp_entity_, text, "POOL");
  this->publish_temp_(this->set_temp_entity_, text, "SET");

  const std::string combined = upper_(this->display_21_ + " " + this->display_22_);
  if (combined.find("BLOWER") == std::string::npos)
    return;

  std::string state;
  if (combined.find("OFF") != std::string::npos)
    state = "OFF";
  else if (combined.find("RAMPING") != std::string::npos)
    state = "RAMPING";
  else if (combined.find("ON HIGH") != std::string::npos)
    state = "ON HIGH";
  else if (combined.find("ON") != std::string::npos)
    state = "ON";
  else
    state = "UNKNOWN";

  if (state != this->blower_state_) {
    this->blower_state_ = state;
    if (this->blower_state_entity_ != nullptr)
      this->blower_state_entity_->publish_state(state);
  }
}

void PoolController::publish_temp_(sensor::Sensor *entity, const std::string &text, const char *tag) {
  if (entity == nullptr)
    return;
  const std::string upper = upper_(text);
  if (upper.find(tag) == std::string::npos || upper.find("TEMP") == std::string::npos)
    return;
  std::string number;
  bool started = false;
  for (char c : text) {
    if ((c >= '0' && c <= '9') || c == '.' || (c == '-' && !started)) {
      number.push_back(c);
      started = true;
    } else if (started) {
      break;
    }
  }
  if (number.empty())
    return;
  entity->publish_state(strtof(number.c_str(), nullptr));
}

void PoolController::publish_hex_(text_sensor::TextSensor *entity, const std::vector<uint8_t> &payload,
                                 std::string &last) {
  if (entity == nullptr)
    return;
  std::string hex;
  hex.reserve(payload.size() * 3);
  char buf[4];
  for (uint8_t b : payload) {
    snprintf(buf, sizeof(buf), "%02X ", b);
    hex += buf;
  }
  if (!hex.empty())
    hex.pop_back();
  if (hex != last) {
    last = hex;
    entity->publish_state(hex);
  }
}

// Command 0x25 carries the controller clock: byte 0 = hours, byte 1 = minutes.
void PoolController::update_clock_(const std::vector<uint8_t> &payload) {
  if (this->controller_time_entity_ == nullptr || payload.size() < 2)
    return;
  const uint8_t hours = payload[0];
  const uint8_t minutes = payload[1];
  if (hours > 23 || minutes > 59)
    return;
  char buf[6];
  snprintf(buf, sizeof(buf), "%02u:%02u", (unsigned) hours, (unsigned) minutes);
  std::string text(buf);
  if (text != this->controller_time_) {
    this->controller_time_ = text;
    this->controller_time_entity_->publish_state(text);
  }
}

bool PoolController::expected_state_seen_() const {
  if (this->action_ == ActionKind::PUMP_A)
    return this->pump_a_state_ == this->expected_state_;
  if (this->action_ == ActionKind::PUMP_B)
    return this->pump_b_state_ == this->expected_state_;
  if (this->action_ == ActionKind::HEATER)
    return this->heater_state_ == this->expected_state_;
  return true;
}

void PoolController::start_hold_() {
  this->phase_ = Phase::HOLDING;
  this->deadline_ = millis() + this->hold_ms_;
}

void PoolController::finish_release_() {
  if (this->action_failed_) {
    this->finish_action_(false, "state verification failed");
    return;
  }
  if (!this->press_accepted_) {
    this->attempt_++;
    if (this->attempt_ < 8) {
      this->phase_ = Phase::WAIT_PRESS_SLOT;
      return;
    }
    this->finish_action_(false, "not acknowledged after eight attempts");
    return;
  }
  if (this->action_ == ActionKind::HEATER && this->heater_state_ != this->desired_state_) {
    this->expected_state_ = (this->heater_state_ + 1) % 3;
    this->attempt_ = 0;
    this->press_accepted_ = false;
    this->phase_ = Phase::WAIT_PRESS_SLOT;
    return;
  }
  this->finish_action_(true, "completed");
}

void PoolController::finish_action_(bool success, const char *reason) {
  if (success)
    ESP_LOGI(TAG, "Control completed");
  else
    ESP_LOGW(TAG, "Control failed: %s", reason);
  this->action_ = ActionKind::NONE;
  this->phase_ = Phase::IDLE;
  this->desired_state_ = -1;
  this->expected_state_ = -1;
  this->press_accepted_ = false;
  this->action_failed_ = false;
}

void PoolController::publish_actual_pump_(uint8_t pump) {
  if (pump == 0 && this->pump_a_entity_ != nullptr && this->pump_a_state_ >= 0)
    this->pump_a_entity_->publish_state(this->pump_a_state_ == 1);
  if (pump == 1 && this->pump_b_entity_ != nullptr && this->pump_b_state_ >= 0)
    this->pump_b_entity_->publish_state(this->pump_b_state_ == 1);
}

void PoolController::request_pump(uint8_t pump, bool state) {
  const int8_t current = pump == 0 ? this->pump_a_state_ : this->pump_b_state_;
  if (this->phase_ != Phase::IDLE) {
    ESP_LOGW(TAG, "Another pool control is already in progress");
    this->publish_actual_pump_(pump);
    return;
  }
  if (current < 0) {
    ESP_LOGW(TAG, "Pump state is not known yet");
    return;
  }
  if (current == static_cast<int8_t>(state)) {
    this->publish_actual_pump_(pump);
    return;
  }

  this->action_ = pump == 0 ? ActionKind::PUMP_A : ActionKind::PUMP_B;
  this->action_payload_[0] = 0x00;
  this->action_payload_[1] = pump == 0 ? 0x02 : 0x04;
  this->action_payload_[2] = 0x01;
  this->hold_ms_ = 300;
  this->desired_state_ = state;
  this->expected_state_ = state;
  this->attempt_ = 0;
  this->press_accepted_ = false;
  this->action_failed_ = false;
  this->phase_ = Phase::WAIT_PRESS_SLOT;
}

void PoolController::request_heater(const std::string &state) {
  int8_t target = state == "OFF" ? 0 : state == "AUTO" ? 1 : state == "LOW" ? 2 : -1;
  if (this->phase_ != Phase::IDLE) {
    ESP_LOGW(TAG, "Another pool control is already in progress");
    return;
  }
  if (this->heater_state_ < 0 || target < 0) {
    ESP_LOGW(TAG, "Heater pump state is not known yet");
    return;
  }
  if (this->heater_state_ == target) {
    static const char *const STATES[3] = {"OFF", "AUTO", "LOW"};
    this->heater_entity_->publish_state(STATES[this->heater_state_]);
    return;
  }

  this->action_ = ActionKind::HEATER;
  this->action_payload_[0] = 0x10;
  this->action_payload_[1] = 0x00;
  this->action_payload_[2] = 0x01;
  this->hold_ms_ = 200;
  this->desired_state_ = target;
  this->expected_state_ = (this->heater_state_ + 1) % 3;
  this->attempt_ = 0;
  this->press_accepted_ = false;
  this->action_failed_ = false;
  this->phase_ = Phase::WAIT_PRESS_SLOT;
}

void PoolController::request_blower_cycle() {
  if (this->phase_ != Phase::IDLE) {
    ESP_LOGW(TAG, "Another pool control is already in progress");
    return;
  }
  this->action_ = ActionKind::BLOWER;
  this->action_payload_[0] = 0x80;
  this->action_payload_[1] = 0x00;
  this->action_payload_[2] = 0x01;
  this->hold_ms_ = 300;
  this->attempt_ = 0;
  this->press_accepted_ = false;
  this->action_failed_ = false;
  this->phase_ = Phase::WAIT_PRESS_SLOT;
}

void PoolController::request_key(uint8_t p0, uint8_t p1, uint8_t p2, uint32_t hold_ms) {
  if (this->phase_ != Phase::IDLE) {
    ESP_LOGW(TAG, "Another pool control is already in progress");
    return;
  }
  this->action_ = ActionKind::KEY;
  this->action_payload_[0] = p0;
  this->action_payload_[1] = p1;
  this->action_payload_[2] = p2;
  this->hold_ms_ = hold_ms;
  this->attempt_ = 0;
  this->press_accepted_ = false;
  this->action_failed_ = false;
  this->phase_ = Phase::WAIT_PRESS_SLOT;
}

}  // namespace pool_controller
}  // namespace esphome