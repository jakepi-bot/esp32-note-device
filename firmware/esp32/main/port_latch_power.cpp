#include "port.hpp"

#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "driver/usb_serial_jtag.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_timer.h"

namespace hgp {

bool LatchPower::begin(const LatchPowerConfig& cfg) {
  cfg_ = cfg;
  // A board can read the battery without a latch. Skip the enable pin then:
  // -1 would select a bogus mask and collide with the flash bus.
  if (cfg.enable >= 0) {
    // The level goes into the output register first, while the pin is still an
    // input: enabling the driver then turns it on at 1, with no low pulse. A
    // low pulse here is a board on battery that switches itself off mid-boot.
    // Written again after the configuration (a driver that clears the register
    // must not cost the supply), then read back from the pad and logged.
    //
    // INPUT_OUTPUT, not OUTPUT: an output-only pad has its input buffer off, so
    // the level cannot be read back and every check would report a supply that
    // had been lost (which is what the first build of this did, once per pass).
    if (gpio_set_level(static_cast<gpio_num_t>(cfg.enable), 1) != ESP_OK) return false;
    gpio_config_t output = {};
    output.pin_bit_mask = 1ULL << cfg.enable;
    output.mode = GPIO_MODE_INPUT_OUTPUT;
    if (gpio_config(&output) != ESP_OK) return false;
    if (gpio_set_level(static_cast<gpio_num_t>(cfg.enable), 1) != ESP_OK) return false;
    ESP_LOGI("hg.power", "battery latch on GPIO %d driven high (pad reads %d)", cfg.enable,
             gpio_get_level(static_cast<gpio_num_t>(cfg.enable)));
  }
  if (cfg.backlight >= 0) {
    gpio_reset_pin(static_cast<gpio_num_t>(cfg.backlight));
    gpio_set_direction(static_cast<gpio_num_t>(cfg.backlight), GPIO_MODE_OUTPUT);
    gpio_set_level(static_cast<gpio_num_t>(cfg.backlight), 0);
  }
  // Only some boards route the charging signal to a GPIO. Leave it unconfigured
  // otherwise: -1 would shift to a bogus pin mask and collide with the flash bus.
  if (cfg.charging >= 0) {
    gpio_config_t input = {};
    input.pin_bit_mask = 1ULL << cfg.charging;
    input.mode = GPIO_MODE_INPUT;
    input.pull_up_en = GPIO_PULLUP_ENABLE;
    if (gpio_config(&input) != ESP_OK) return false;
  }

  if (cfg.key >= 0) {
    gpio_config_t key = {};
    key.pin_bit_mask = 1ULL << cfg.key;
    key.mode = GPIO_MODE_INPUT;
    key.pull_up_en = GPIO_PULLUP_ENABLE;
    if (gpio_config(&key) != ESP_OK) return false;
  }

  if (cfg.adc < 0) {
    // The latch and power-off work without a battery reading.
    ESP_LOGI("hg.power", "battery latch enabled; no battery voltage reading");
    return true;
  }
  adc_unit_t unit;
  if (adc_oneshot_io_to_channel(cfg.adc, &unit, &channel_) != ESP_OK) return false;
  adc_oneshot_unit_init_cfg_t init = {};
  init.unit_id = unit;
  if (adc_oneshot_new_unit(&init, &adc_) != ESP_OK) return false;
  adc_oneshot_chan_cfg_t channel = {};
  channel.atten = ADC_ATTEN_DB_12;
  channel.bitwidth = ADC_BITWIDTH_DEFAULT;
  if (adc_oneshot_config_channel(adc_, channel_, &channel) != ESP_OK) {
    adc_oneshot_del_unit(adc_);
    adc_ = nullptr;
    return false;
  }
#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
  adc_cali_curve_fitting_config_t calibration = {};
  calibration.unit_id = unit;
  calibration.chan = channel_;
  calibration.atten = channel.atten;
  calibration.bitwidth = channel.bitwidth;
  if (adc_cali_create_scheme_curve_fitting(&calibration, &calibration_) != ESP_OK) calibration_ = nullptr;
#endif
  ESP_LOGI("hg.power", "%s; calibrated voltage %s", cfg.enable >= 0 ? "battery latch enabled" : "battery sense enabled",
           calibration_ ? "available" : "unavailable");
  return true;
}

std::optional<hg::PowerStatus> LatchPower::read() {
  hg::PowerStatus status;
  // Not every board brings the charging signal out to a pin.
  if (cfg_.charging >= 0) status.charging = charging_signal();
  status.external_power = external_power();
  if (!calibration_) return status;
  int total = 0;
  for (int i = 0; i < 8; ++i) {
    int raw;
    if (adc_oneshot_read(adc_, channel_, &raw) != ESP_OK) return std::nullopt;
    total += raw;
  }
  int mv;
  if (adc_cali_raw_to_voltage(calibration_, total / 8, &mv) != ESP_OK) return std::nullopt;
  // ADC measures the divided battery node. On the T-Display-S3, the charger
  // can hold this node above its no-battery threshold; it has no separate
  // presence signal, so treat that reading as unavailable.
  const int ratio = cfg_.mv_ratio > 0 ? cfg_.mv_ratio : 1;
  const int battery_mv = mv * ratio;
  if (mv >= 0 && battery_mv <= cfg_.max_battery_mv) status.battery_mv = static_cast<uint16_t>(battery_mv);
  return status;
}

bool LatchPower::charging_signal() const {
  return gpio_get_level(static_cast<gpio_num_t>(cfg_.charging)) == (cfg_.charging_active_high ? 1 : 0);
}

int LatchPower::charging_level() const {
  if (cfg_.charging < 0) return -1;
  return gpio_get_level(static_cast<gpio_num_t>(cfg_.charging));
}

std::optional<bool> LatchPower::external_power() {
  if (!cfg_.usb_external_power) return std::nullopt;
  return (cfg_.charging >= 0 && charging_signal()) || usb_serial_jtag_is_connected();
}

// Polled every ~100 ms by the app. A release before the hold time is a press;
// reaching it powers off once, and the release that follows is not a press.
bool LatchPower::take_key_press() {
  if (cfg_.key < 0) return false;
  const bool down = gpio_get_level(static_cast<gpio_num_t>(cfg_.key)) == 0;
  const int64_t now_ms = esp_timer_get_time() / 1000;
  if (down && !key_down_) {
    key_down_ = true;
    key_held_ = false;
    key_since_ms_ = now_ms;
    return false;
  }
  if (down && !key_held_ && now_ms - key_since_ms_ >= kKeyHoldMs) {
    key_held_ = true;
    ESP_LOGI("hg.power", "power key held: power off");
    power_off();
    return true;  // still running on USB: the screen goes dark as a sign
  }
  if (!down && key_down_) {
    key_down_ = false;
    return !key_held_;
  }
  return false;
}

bool LatchPower::power_off() {
  if (!cfg_.power_off_supported) return false;
  // Supported boards use a battery latch that disconnects the supply. USB may
  // still power the device independently.
  if (cfg_.enable < 0) return board_power_off ? board_power_off() : false;
  return gpio_set_level(static_cast<gpio_num_t>(cfg_.enable), 0) == ESP_OK;
}

int LatchPower::latch_level() {
  if (cfg_.enable < 0) return -1;
  return gpio_get_level(static_cast<gpio_num_t>(cfg_.enable));
}

// The pad is the supply on a battery board. Re-assert it whenever it reads low:
// a level lost to a reset, a glitch or the pin's own configuration is a board
// that dies the moment its cable leaves. True when the latch is high afterwards.
bool LatchPower::hold() {
  if (cfg_.enable < 0) return true;
  const auto pin = static_cast<gpio_num_t>(cfg_.enable);
  if (gpio_get_level(pin) == 1) return true;
  const esp_err_t err = gpio_set_level(pin, 1);
  // Once per half minute, not once per pass: a latch that really is lost is a
  // board that is already off, and a board that cannot read the pad back would
  // otherwise fill the log.
  const int64_t now = esp_timer_get_time() / 1000;
  if (now - last_latch_warn_ms_ >= 30000) {
    last_latch_warn_ms_ = now;
    ESP_LOGW("hg.power", "the battery latch on GPIO %d read low: re-asserted (%s); pad now %d", cfg_.enable,
             err == ESP_OK ? "ok" : esp_err_to_name(err), gpio_get_level(pin));
  }
  return err == ESP_OK && gpio_get_level(pin) == 1;
}

void LatchPower::hold_through_deep_sleep() {
  if (cfg_.enable < 0) return;
  const auto pin = static_cast<gpio_num_t>(cfg_.enable);
  // The key first: gpio_deep_sleep_hold_en() freezes the pads, and an RTC pull-up
  // asked for afterwards comes back INVALID_STATE and does nothing - which is how a
  // wake pin ends up floating low and firing the moment the domain drops.
  esp_err_t key_init = ESP_OK, key_pull = ESP_OK;
  if (cfg_.key >= 0) {
    const auto key = static_cast<gpio_num_t>(cfg_.key);
    key_init = rtc_gpio_init(key);
    rtc_gpio_set_direction(key, RTC_GPIO_MODE_INPUT_ONLY);
    rtc_gpio_pulldown_dis(key);
    key_pull = rtc_gpio_pullup_en(key);
  }
  gpio_set_level(pin, 1);
  gpio_hold_en(pin);
  gpio_deep_sleep_hold_en();
  // The pad hold lives in the RTC IO domain, and deep sleep switches that domain
  // off by default unless a wake source asks for it. With it goes the level the
  // latch needs, so the board powers itself down at entry rather than at wake -
  // which is what every cell test did, while every USB test passed on the cable's
  // back-feed. Keeping the domain up costs a few microamps.
  esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_ON);
  // The key is the deep-sleep wake source, and a pad whose only pull-up is the
  // digital one reads low the moment that domain drops: an ext1 ANY_LOW arm on it
  // then fires at entry, so the device reboots instead of resting - a ten-minute
  // cycle, awake almost all of it, which is what flattened the cell. An RTC pull-up
  // survives into deep sleep and holds the key high until a finger pulls it down.
  ESP_LOGI("hg.power", "latch GPIO %d held (pad %d), key %d at %d init=%d pull=%d",
           cfg_.enable, gpio_get_level(pin), cfg_.key,
           cfg_.key >= 0 ? rtc_gpio_get_level(static_cast<gpio_num_t>(cfg_.key)) : -1,
           static_cast<int>(key_init), static_cast<int>(key_pull));
}

void LatchPower::release_deep_sleep_hold() {
  if (cfg_.enable < 0) {
    gpio_deep_sleep_hold_dis();
    return;
  }
  const auto pin = static_cast<gpio_num_t>(cfg_.enable);
  // Order matters: the output register must read 1 before the hold is released.
  // Released first, the pad follows the register's reset value (0) for the few
  // cycles before gpio_set_level, the latch opens, and the board is off before
  // the app can log the wake.
  gpio_set_level(pin, 1);
  gpio_hold_dis(pin);
  gpio_deep_sleep_hold_dis();
  ESP_LOGI("hg.power", "latch GPIO %d released from deep-sleep hold (pad %d)", cfg_.enable,
           gpio_get_level(pin));
}

// The PWR key's own level, 1 when released. The console reports it, because a
// sense line that sits low on battery is a phantom press the firmware ignores.
int LatchPower::key_level() const {
  if (cfg_.key < 0) return -1;
  return gpio_get_level(static_cast<gpio_num_t>(cfg_.key));
}

}  // namespace hgp
