// The notes-only app's entry point (docs/notes-only-firmware-plan.md, section
// 3, option B). Built by the PlatformIO env `notes` (HG_APP=notes), which
// compiles main.cpp out and links this instead.
//
// It carries the hardware and nothing above it: the board table, the e-paper
// panel, the card, the codec, the console, the clock and the radio. There is no
// hg::App here, no core UI, no i18n, no faces, no Opus and no WebSocket, so no
// symbol from any of those is linked. What it does carry from the core is the
// canvas and the font the screens draw through (hg::Canvas in ui_render.cpp),
// which is the renderer's, not the Hermes UI's.
//
// What this file is: the loop. It owns the board's pieces and the two keys; the
// non-UI work (recording, the queue, the radio's duty cycle, power) is
// notes_app/runtime.cpp, and the screens (notes_app/ui_app.*, ui_state.*, drawn
// by ui_render.cpp over ui_device.cpp's ports) answer the keys.
#include "port.hpp"  // first: pulls in FreeRTOS.h ahead of task.h/queue.h

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

#include "device_config.hpp"
#include "key_poll.hpp"
#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_pm.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_phy_init.h"
#include "lwip/timeouts.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "notes/sd_mount.hpp"
#include "runtime.hpp"
#include "notes_app/audio_path.hpp"
#include "notes_app/ui_keys.hpp"
#include "port_display_epd.hpp"
#include "ui_device.hpp"
#include "sdkconfig.h"

namespace {

const char* TAG = "hg.notes";

// One instance per peripheral, the way main.cpp holds them: the ports are
// stateful and reachable from their own tasks.
hgp::EspSystem g_system;
hgp::NvsStorage g_storage;
hgp::EpdDisplay g_epd;
hgp::CodecAudio g_codec;
hgp::CodecMic g_codec_mic;
hgp::CodecSpeaker g_codec_speaker;
hgp::LatchPower g_latch;
hgp::TimePort g_time;
// The Bluetooth stack and its services (port_ble.cpp). The notes app advertises
// the note service, and the same stack carries the pair ask.
hgp::PhoneLink g_radio;
hgp::NoteLink g_notelink;
// The station and the phone's setup page (port_wifi.cpp, port_wifi_setup.cpp).
hgp::Wifi g_net;
hgp::DeviceConfig g_config;
hgn::Runtime g_runtime;
// The screens own the store they browse and delete from. It is path logic only
// (notes/notes_store.hpp), so a second instance over the same root as the
// runtime's is two windows on one card, not a second card.
hgp::notes::Store g_store;
// The screens: the key map, the screen machine, the copy, the panel, and the
// note player. The runtime keeps what the screens cannot see - the upload, the
// radio's windows, the retention rule, the shutdown.
hgp::NotesUi g_ui;
// What the audio path is doing: the one owner of the codec, the microphone, the
// amplifier and the panel rail, and the one place a transition is computed
// (notes_app/audio_path.hpp). The flags that used to be spread over this file,
// port_codec.cpp and ui_state cost three regressions in a day.
hgn::AudioPath g_audio;

// BOOT's two jobs and PWR's. A PWR hold hands over before the latch's own
// hardware cutoff (2.5 s): the flush needs the time, and the release is
// immediate once the card is quiet.
constexpr uint32_t kBootHoldMs = 2000;
// Nothing has been touched for this long, on the cell, with no work in flight:
// the device goes idle - the panel's rail drops and every render is refused until
// a key or a console line comes back. Sixty seconds is past the point where a
// person is still reading the screen (2026-11-24: 6 hours idle on a cell).
constexpr uint32_t kIdleEnterMs = 60000;
// The loop's wait while idle: the key interrupt wakes it, so this only sets how
// often the timers check in, and ten seconds is cheap against a 2 s heartbeat.
// An idle device sleeps a whole minute at a time. Ten seconds was six exits and
// six 150 ms cable checks a minute for nothing; every exit costs the wake, the
// crystal settling and the loop's own pass. A key still wakes it on its GPIO edge
// in microseconds, so the person never waits for this timer.
constexpr uint32_t kIdleWaitMs = 60000;
// Off by default, and it has to earn its way back on. Deep sleep shuts the flash and
// PSRAM down, but on this board the supply latch is a GPIO, and the wake is a reset:
// the pad hold dies with it, the latch opens, and the board is dark before the app
// can re-drive the pin. That was the RTC IO domain, which deep sleep switches off
// unless something asks for it: `hold_through_deep_sleep()` now keeps it on, and a
// two-minute cell hold came back by itself (`deephole end wake=7` in the log).
// Ten minutes of rest, then deep sleep. PWR wakes it; BOOT cannot, because GPIO0 is
// the ROM strap. 0 = doze only.
uint32_t g_deep_idle_ms = 10u * 60u * 1000u;
constexpr uint32_t kPowerHoldMs = 1500;
// A power source that changes under the firmware must not read as a finger on
// PWR for this long: the sense line is part of the power circuit on this board.
constexpr uint32_t kKeyLockMs = 2000;

enum class Link : uint8_t { Closed, Up, Down };
Link g_link = Link::Closed;  // the station's window: closed, associated, joining

std::string device_name() {
  auto stored = g_storage.get("name");
  return stored && !stored->empty() ? *stored : std::string(CONFIG_HG_DEFAULT_NAME);
}

void init_nvs() {
  esp_err_t err = nvs_flash_init();
  if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    err = nvs_flash_init();
  }
  ESP_ERROR_CHECK(err);
}

// Supplies switched straight from a GPIO go on before anything talks to the
// parts behind them (the e-paper rail and the audio rail on this board).
void power_rails_on(const hgp::BoardConfig& b) {
  bool any = false;
  for (const hgp::PowerRail& rail : b.power_rails) {
    if (rail.gpio < 0) continue;
    const auto pin = static_cast<gpio_num_t>(rail.gpio);
    gpio_reset_pin(pin);
    gpio_set_direction(pin, GPIO_MODE_OUTPUT);
    gpio_set_level(pin, rail.on_level ? 1 : 0);
    any = true;
  }
  // One tick more than the rounded-down count, so the wait is never shorter.
  if (any && b.power_rails_settle_ms) vTaskDelay(pdMS_TO_TICKS(b.power_rails_settle_ms) + 1);
}

// What the screens cannot do themselves goes to the runtime: it owns the
// recording, the sync window and the shutdown. Anything it declines (playback,
// delete) the screens perform on their own ports.
bool run_effect(hgp::notesui::Effect effect, uint16_t note) {
  using hgp::notesui::Action;
  using hgp::notesui::Effect;
  switch (effect) {
    case Effect::BeginRecording: {
      const std::string answer = g_runtime.on_action(static_cast<int>(Action::StartRecording));
      // Runtime::start_note logs its own reason on every refusal, so this is
      // the summary line: the glass goes back to Home and the log says why.
      if (answer.empty()) ESP_LOGW(TAG, "the runtime refused to start a recording");
      return !answer.empty();
    }
    case Effect::EndRecording: {
      const std::string answer = g_runtime.on_action(static_cast<int>(Action::StopKeep));
      if (answer.empty()) ESP_LOGW(TAG, "the runtime was not recording: nothing to commit");
      return !answer.empty();
    }
    case Effect::DiscardRecording:
      return !g_runtime.on_action(static_cast<int>(Action::Discard)).empty();
    case Effect::SyncNow:
      g_runtime.sync_now(g_system.now_ms());
      return true;
    case Effect::WipeNotes: {
      // The menu's Wipe notes, after its confirm: the runtime checks the guard
      // and starts the wipe on its own task (t_0070a731), so this returns in
      // milliseconds and the glass draws its busy frame from the effect.
      const std::string answer = g_runtime.on_action(static_cast<int>(Action::WipeNotes));
      if (answer.empty()) ESP_LOGW(TAG, "the runtime refused the wipe: its reason is above");
      return !answer.empty();
    }
    case Effect::FormatCard: {
      const std::string answer = g_runtime.on_action(static_cast<int>(Action::FormatCard));
      if (answer.empty()) ESP_LOGW(TAG, "the runtime refused the format: its reason is above");
      return !answer.empty();
    }
    case Effect::PowerOff:
      // The screens' power-off from Home. The sleeping face goes on the panel
      // first: this is the last frame the device draws, and the e-paper keeps
      // it, so an off gadget has to say so (t_41477fd1). It has to land before
      // shutdown(): that closes the radio and unmounts the card, and the full
      // refresh needs the panel driver and the time the latch leaves.
      g_ui.sleep_face();
      g_runtime.shutdown();
      return true;
    case Effect::None:
    case Effect::StartPlayback:
    case Effect::StopPlayback:
    case Effect::OpenWifiSetup:
    case Effect::PairingAllow:
    case Effect::PairingRefuse:
    case Effect::DeleteNote:
    case Effect::UnpairPeer:
      (void)note;
      return false;  // the screens' own: playback, the ports' windows, the card, the bond store
    case Effect::OpenPhoneWindow:
    case Effect::ClosePhoneWindow:
      // The screens' own too, and the one this bench could not see: the runtime
      // declined the Phone window while the UI pushed it at a second, different
      // call, so a window that never opened left no line anywhere. It is logged
      // here and answered by port_ble, which is the only place that can say why
      // (t_9972e2a1).
      (void)note;
      ESP_LOGI(TAG, "the Phone window is the screens' own: port_ble opens it and says why not");
      return false;
  }
  return false;
}

// One key's edge, both jobs: a press under the hold time is a tap, a press that
// reaches it is the hold. `key_since` is 0 when the key is up.
//
// Two rules keep a key that is not being pressed from firing. A key that is
// already down when the firmware starts looking (or right after the power source
// changed) is ignored until it is let go: on this board the PWR sense line is
// part of the power circuit, and a level that sits low while the board changes
// from cable to battery must not read as a finger. The board then powers down
// 1.5 s later, on a press nobody made, and will not come back on.
// KeyPoll and its timing rules live in key_poll.hpp so the host tests can drive
// them without a chip: the sleep-gap rule is the one that broke.
using hgp::KeyPoll;
KeyPoll g_pwr, g_boot;
// A press the bench can make without a finger: the same poll path a GPIO level
// takes, so the timing rules are exercised for real (`key virtual boot down`).
bool g_virtual_boot = false, g_virtual_pwr = false;
// A press arrived with the screen dark - from the GPIO or from the console's
// `key` verb, which is a press for a bench with no finger on the board. The loop
// consumes it on the next pass, so a scripted press wakes idle exactly like a
// real one.
bool g_key_while_idle = false;
// Light sleep the loop itself took (microseconds), reported once a minute by the
// power log: esp_pm no longer sleeps on its own, so its counters stay at zero.
uint64_t g_manual_sleep_us = 0;
// Bench A/B (see `abtest`): -1 until the first phase is applied.
// Bench: `idle now` takes the battery's idle path while the cable supplies it, so
// the sleep face and the codec close can be seen without unplugging.
bool g_force_idle = false;
bool g_force_idle_latched = false;  // `idle hold`: survives console events
// The last demand the audio path was given, so `audio` can show which field is
// holding the device awake instead of guessing from the outside.
hgn::PathDemand g_last_demand;
// Seconds the audio path has been resting without a break, which is what a night's
// rows are read for: 0 says it is awake, and a number that keeps climbing across
// hours says the rest held.
uint32_t g_rest_since_ms = 0;
// Set when a press ended the sleep: that press wakes, the next one acts.
bool g_swallow_press = false;
// Bench holds: one long sleep measures the state's own current, which the loop's
// minute cycles cannot resolve past the gauge's 1% step. Set by `sleephold <min>`
// / `deephole <min>`, spent on the cell, reported into hg-power.log.
uint32_t g_sleephold_min = 0;
uint32_t g_deephole_min = 0;
// One unplug, both answers: light sleep for N minutes, then deep sleep for N.
bool g_holdtest = false;
uint32_t g_deeptest_sec = 0;
// Arms the PWR wake alongside the timer, so the arm that only ever ran on a cell
// can be proven on a cable.
bool g_deeptest_pwr = false;
// Phase probe: alternate the rest state every N minutes inside one run, so the two
// slopes share a cell, a temperature and a voltage region. Comparing across builds
// or across unplugs is what produced two irreconcilable numbers before.
hgn::PathCaps g_base_caps;
bool g_probe_on = false;
uint32_t g_probe_min = 20;
uint32_t g_probe_t0 = 0;
int g_probe_phase = 0;
uint32_t g_power_log_ms = 600000;
bool g_bench_log = false;
// Filled by the boot path, reported from the loop where the runtime is up.
int g_deep_end_cause = -1;
int g_wake_report_cause = -1;
int g_wake_report_left = 0;
// What ended the last deep sleep, read at boot and reported from the first loop
// pass (the boot path never logs). -1 means this boot was a power-on or a reset,
// not a wake, so there is nothing to explain.
int g_boot_wake_cause = -1;
uint64_t g_boot_wake_mask = 0;
int g_boot_pwr_level = -1;      // the PWR pad, as the first lines of boot read it
bool g_deep_spurious = false;    // a non-key wake ended the last rest: deep is off this boot

namespace {
// A wake test that needs no cable pull: sleep N seconds, wake, log, repeat. The
// marker is the only state that survives, so the cycles run themselves across resets.
void arm_deeptest_marker(uint32_t sec, int cycles_left) {
  if (FILE* m = std::fopen("/sdcard/hg-deeptest.mark", "w")) {
    std::fprintf(m, "%u %d\n", static_cast<unsigned>(sec), cycles_left);
    std::fclose(m);
  }
}

void arm_deep_hold_marker(uint32_t mins) {
  if (FILE* m = std::fopen("/sdcard/hg-hold.mark", "w")) {
    std::fprintf(m, "deephole %u\n", static_cast<unsigned>(mins));
    std::fclose(m);
  }
}
// One line into the battery bench's file, with the status string that carries the
// battery reading. The card is the only witness on the cell.
void power_log_note(const char* what) {
  FILE* f = std::fopen("/sdcard/hg-power.log", "a");
  if (f == nullptr) return;
  const std::string st = g_runtime.console("status");
  const char* path = g_audio.idle() ? "idle" : (g_audio.awake() ? "awake" : "asleep");
  std::fprintf(f, "%lu %s audio=%s codec=%s released=%d %s\n",
               static_cast<unsigned long>(g_system.now_ms() / 1000), what, path,
               g_audio.codec_closed() ? "closed" : "open", g_audio.released() ? 1 : 0,
               st.c_str());
  std::fclose(f);
}
}  // namespace
bool g_ab_on = false;
int g_ab_phase = -1;
uint32_t g_ab_start_ms = 0;
esp_pm_lock_handle_t g_key_awake = nullptr;  // held while a key is down
uint32_t g_keys_ready_ms = 0;  // no press counts before this (boot, power change)
bool g_keys_locked = false;    // a key is being ignored until it is released

// The codec is released while the device rests (see the idle branch of the main
// loop), and a capture started on disabled I2S channels stores nothing for about
// two seconds: measured on the unit with the latency line, `key boot` from the
// released state reached its first frame in 2,219 and 2,229 ms against 189 and
// 216 ms awake. A finger is safe - the loop restores before poll_keys() runs -
// but the console's `key` and `key virtual` verbs press synchronously inside
// their own dispatch, which is before that block, so they restore here first.
// A bench measuring the first-press latency must measure what a finger does.
// Light sleep drops the USB CDC port: the host sees the device go away and only
// gets it back when it re-enumerates, so every flash was a coin toss against the
// sleep timer (and `pio` really does fail with "device reports readiness to read
// but returned no data"). A cable means a desk or a bench - somewhere a person
// wants the port - so while one is plugged in the chip stays awake and the port
// stays put. On the cell nothing changes: light sleep is the whole point there.
void apply_power_management(bool on_cable) {
  esp_pm_config_t pm = {};
  pm.max_freq_mhz = 240;
  pm.min_freq_mhz = 80;
  // A cable is a desk or a bench, so the port stays up and the chip does not
  // sleep. HG_BENCH_LIGHT_SLEEP lifts that rule for a bench build: the sleeping
  // path can then be measured and heard on the cable, which is the only way to
  // reach it without a cell and a person to unplug one.
  bool may_sleep = hgp::board_config().light_sleep && !on_cable;
#if defined(HG_BENCH_LIGHT_SLEEP)
  may_sleep = hgp::board_config().light_sleep;
#endif
  // Automatic light sleep stays OFF even on the cell: it chops every idle wait
  // into whatever the shortest task deadline is (lwIP keeps 1000 ms armed from
  // lwip_init until reboot), and the loop below takes one deliberate sleep of its
  // own length instead. CPU frequency scaling still applies.
  (void)may_sleep;
  pm.light_sleep_enable = false;
  if (esp_pm_configure(&pm) != ESP_OK) {
    ESP_LOGW(TAG, "power management unavailable; the CPU stays at full speed");
    return;
  }
  ESP_LOGI(TAG, "power management: %d-%d MHz, light sleep %s (%s)", static_cast<int>(pm.min_freq_mhz),
           static_cast<int>(pm.max_freq_mhz), pm.light_sleep_enable ? "on" : "off",
           on_cable ? "cable: the USB port stays up" : "on the cell");
}

// The one place a PathActions is turned into port calls. The machine
// (notes_app/audio_path.*) decides; this applies the decision in the order that
// keeps it inaudible - mute, amplifier, microphone, then the I2S channels - and
// moves the two views that follow the rail (the glass and the runtime's idle
// flag) with it, so no caller has to remember them.
void apply_actions(const hgn::PathActions& act) {
  if (!act.any()) return;
  if (act.mute_dac) g_codec_speaker.mute_for_idle();
  if (act.pa_off) g_codec_speaker.amp_off();
  if (act.suspend_mic) g_codec_mic.set_suspended(true);
  if (act.release_i2s) {
    // A release that fails leaves the microphone reading disabled channels: give
    // it back rather than let it spin on the error path.
    if (!g_codec.release_idle()) g_codec_mic.set_suspended(false);
  }
  if (act.power_down_codec) {
    // The whole idle drain: measured 135-148 mV/h open against flat closed.
    ESP_LOGI(TAG, "idle: codec closed (the cell's one resting load)");
    g_codec_speaker.power_down();
  }
  if (act.restore_i2s) g_codec.restore_idle();
  if (act.resume_mic) g_codec_mic.set_suspended(false);
  if (act.power_up_codec) {
    ESP_LOGI(TAG, "codec reopened: a press brought the sound back");
    g_codec_speaker.power_up();
  }
  if (act.rail_down) {
    g_ui.idle(true);
    g_runtime.set_idle(true);
  }
  if (act.rail_up) {
    g_ui.idle(false);
    g_runtime.set_idle(false);
  }
}

// A press arrived with the screen dark - from a GPIO, or from the console's `key`
// verb, which is a press for a bench with no finger on the board. The sound comes
// back before anything can read a microphone: the capture that follows starts on
// live channels (measured: 2,219 ms to the first frame without this, 189-216 ms
// with it).
void restore_codec_for_press() { apply_actions(g_audio.press()); }

// PWR + BOOT: whatever is down now is not a press. Called at boot and when the
// power source changes under a finger that is not there.
void lock_keys(uint32_t now) {
  g_keys_ready_ms = now + kKeyLockMs;
  g_keys_locked = true;
  g_pwr.down = g_boot.down = false;
  g_pwr.armed = g_boot.armed = false;
  g_pwr.ignored = g_boot.ignored = false;
}

template <typename OnTap, typename OnHold>
void poll_key(int pin, KeyPoll& k, uint32_t now, uint32_t hold_ms, bool virtual_down, OnTap tap, OnHold hold) {
  if (pin < 0 && !virtual_down) return;
  const bool pressed = virtual_down || (pin >= 0 && gpio_get_level(static_cast<gpio_num_t>(pin)) == 0);
  // Light sleep is time nobody can hold a key through: the chip is asleep, the
  // clock is not. Take exactly that out of the press, and only that - a loop busy
  // with an upload step is still a finger on the key (Jake, 2026-11-24: a tap
  // opened the menu because the release landed after a doze).
  const uint32_t slept = hgp::EspSystem::slept_ms_total();
  if (slept != k.slept_at) {
    hgp::discount_sleep(k, slept - k.slept_at);
    k.slept_at = slept;
  }
  k.polled_at = now;
  if (!pressed) {
    k.armed = true;
    if (!k.down) return;
    k.down = false;
    if (k.ignored) {  // the tail of a press that never counted
      k.ignored = false;
      return;
    }
    if (now - k.since >= hold_ms) hold(now - k.since);
    else tap();
    return;
  }
  if (k.down) return;
  k.down = true;
  k.since = now;
  if (!k.armed || now < g_keys_ready_ms) {
    // Held through boot or a power change, or the lock is still running: the
    // press is not a finger, and its release must not become a tap either.
    k.ignored = true;
    if (g_keys_locked) {
      ESP_LOGW(TAG, "a key is down but ignored until it is released");
      g_keys_locked = false;
    }
  }
}

// The PWR hold, the one power gesture: the screens own the policy (a hold
// powers off from Home and from nowhere else), the runtime does the shutting
// down, and the sleeping face goes on the glass in between - it is the last
// frame the device draws, and the e-paper keeps it, so an off gadget has to say
// so (t_41477fd1). Order matters: sleep_face() waits for the panel's full
// waveform, and shutdown() then drops the radio, unmounts the card and lets the
// latch go, after which nothing can draw.
void power_hold(uint32_t held) {
  // Flush the card, close the radio and drop the latch before the latch's own
  // 2.5 s cutoff. A hold in a submenu is still a press the hardware will cut at
  // 2.5 s, and a dirty card is not the price of that: the face is drawn and the
  // shutdown run whatever the screens answer.
  ESP_LOGW(TAG, "PWR held %u ms: powering off", static_cast<unsigned>(held));
  const hgp::notesui::Outcome out = g_ui.press(hgp::notesui::Key::PowerHold);
  if (out.effect == hgp::notesui::Effect::PowerOff) return;  // the effect did it
  g_ui.sleep_face();
  g_runtime.shutdown();
}

// A key edge is an event, not something to wait for: without this the loop's
// resting wait (2 s) was also the delay before a press was even sampled, so a tap
// had to be held about a second to be caught at all, and the hold gesture needed
// three (Jake, 2026-11-24). The ISR only queues a KeyEdge; the poll does the rest.
void on_key_edge(void*) { hgp::events::post_from_isr(hgp::EventType::KeyEdge); }

void arm_key_edges() {
  const auto& b = hgp::board_config();
  if (!hgp::gpio_isr_service()) {
    ESP_LOGW(TAG, "no GPIO interrupt service: keys are polled only");
    return;
  }
  for (int pin : {b.buttons.record, b.latch_power.key}) {
    if (pin < 0) continue;
    const auto gpio = static_cast<gpio_num_t>(pin);
    // Keep the input connected through light sleep, or the wake and the edge
    // interrupt both see a disconnected pin.
    gpio_sleep_sel_dis(gpio);
    gpio_set_intr_type(gpio, GPIO_INTR_ANYEDGE);
    if (gpio_isr_handler_add(gpio, &on_key_edge, nullptr) != ESP_OK) {
      ESP_LOGW(TAG, "key GPIO %d has no edge interrupt; polling it", pin);
      continue;
    }
    gpio_intr_enable(gpio);
  }
}

// True while a finger is on either key: the loop polls faster and light sleep
// waits, so a press is measured from the moment it was seen.
bool key_down_now() { return g_boot.down || g_pwr.down; }

void poll_keys(uint32_t now) {
  const auto& board = hgp::board_config();
  poll_key(board.latch_power.key, g_pwr, now, kPowerHoldMs, g_virtual_pwr,
           // A PWR tap is never a power-off: ui_keys decides what the screen does
           // with it (open, select, refuse, stop and go back) and the effect
           // takes it from there. The tap used to reach Action::PowerOff from
           // Home, Recording, About and the player, so one press switched the
           // device off (t_dec6f9ef).
           [now] { g_ui.press(hgp::notesui::Key::Power); }, power_hold);
  poll_key(board.buttons.record, g_boot, now, kBootHoldMs, g_virtual_boot,
           [now] { g_ui.press(hgp::notesui::Key::BootTap); },
           [now](uint32_t held) {
             ESP_LOGI(TAG, "BOOT held %u ms", static_cast<unsigned>(held));
             g_ui.press(hgp::notesui::Key::BootHold);
           });
  // Keep the CPU awake for as long as the key is down, and give it back the
  // moment it is released.
  if (g_key_awake != nullptr) {
    static bool held = false;
    const bool down = key_down_now();
    if (down && !held) { esp_pm_lock_acquire(g_key_awake); held = true; }
    else if (!down && held) { esp_pm_lock_release(g_key_awake); held = false; }
  }
  (void)now;
}

// "Off" on a board whose latch cannot cut the supply (a board on USB): deep
// sleep, with the power key as the wake source, so a device put away does not
// flatten its cell. The key is active low; waking reboots into a normal boot.
void sleep_until_power_key() {
  const auto& b = hgp::board_config();
  // EXT0 is the deep-sleep wake source for one pin held low: the PWR key on this
  // board is active low, and GPIO 17 is an RTC pin on the S3.
  if (b.latch_power.key >= 0) {
    esp_sleep_enable_ext0_wakeup(static_cast<gpio_num_t>(b.latch_power.key), 0);
  }
  esp_deep_sleep_start();
}

// The station's window: the runtime says whether this pass needs the network,
// and the port is started and stopped around it. Outside a window the device
// holds no association at all (plan section 4).
void poll_network(uint32_t now) {
  const bool want = g_runtime.wants_network(now);
  // A start that did not take is not a station that is joining. `g_link` used to
  // be set Down unconditionally after radio_on(), so a refused start (esp_wifi
  // out of memory at boot, a chip that never came back from a failed join) left
  // the state machine convinced the link was on its way: `want` stayed true,
  // `g_link` was never Closed again, radio_on() was never called again, and the
  // station stayed off until a reboot — 11 notes stranded, "wifi on" a no-op
  // (Jake, 2026-11-22). Ask again, on a slow clock so a dead radio cannot spin.
  static uint32_t last_try = 0;
  const bool radio_dead = want && !g_net.radio_running();
  if (want && (g_link == Link::Closed || radio_dead)) {
    if (g_link == Link::Closed || static_cast<int32_t>(now - last_try) > 20000) {
      last_try = now;
      g_net.radio_on();
      // `radio_on()` is the only thing that knows whether the chip started; ask
      // it rather than assuming.
      g_link = g_net.radio_running() ? Link::Down : Link::Closed;
    }
  } else if (!want && g_link != Link::Closed) {
    if (g_net.setup_open()) return;  // a phone is on the setup page: its window
    g_net.radio_off();
    g_link = Link::Closed;
  }
  if (g_link == Link::Closed) {
    g_time.set_network(false);
    return;
  }
  g_net.tick(now);
  const bool up = !g_net.current().empty();
  if (up != (g_link == Link::Up)) {
    g_link = up ? Link::Up : Link::Down;
    // SNTP runs only while the association does: no link, no time traffic.
    g_time.set_network(up);
  }
}

// The phone asks and the transfer's state arrive as events (port_ble.cpp).
void on_phone(const hgp::PhoneSample& sample) {
  using Kind = hgp::PhoneSample::Kind;
  switch (sample.kind) {
    case Kind::Ask:
      // The ask owns the glass until a key answers it: BOOT allows, PWR refuses.
      // The asking phone's address goes with it, so the bond that lands later is
      // matched to the question it answers (t_da500270).
      g_ui.on_pairing_ask(sample.peer);
      ESP_LOGW(TAG, "a phone asks to pair: BOOT allows, PWR refuses");
      break;
    case Kind::Passkey:
      // The code goes on the glass: the user compares it with the phone's.
      ESP_LOGI(TAG, "pairing passkey %06u", static_cast<unsigned>(sample.passkey));
      g_ui.on_pairing_passkey(sample.passkey);
      break;
    case Kind::Paired:
      // The bond is made - by a key, or by the console's `phone allow`, which
      // never touches the screen: either way the ask is answered and the glass
      // leaves it without a key.
      ESP_LOGI(TAG, "phone paired");
      g_ui.on_pairing_paired(sample.peer);
      break;
    case Kind::Failed:
      ESP_LOGW(TAG, "pairing failed");
      break;
    case Kind::Status:
      ESP_LOGI(TAG, "phone: %u paired, %s", static_cast<unsigned>(sample.paired),
               sample.connected ? "one connected" : "none connected");
      break;
  }
}

// The settings the phone's setup page posts ("set server …") and the console's
// own `set`. The notes app keeps the few keys it reads; the rest are answered
// and dropped rather than stored behind a module that is not in this image.
std::string set_line(std::string_view line) {
  const size_t sp = line.find(' ');
  if (sp == std::string_view::npos) return "@error usage: set <key> <value>";
  const std::string key(line.substr(0, sp));
  std::string value(line.substr(sp + 1));
  if (key == "tailnet" || key == "ts_key") return "@ok ignored: this build has no tailnet";
  // `set wifi on|off` is the phone setup page's spelling, and it is the same
  // switch as the console's `wifi on|off`: the choice is stored in NVS and
  // survives a power cycle.
  if (key == "wifi") {
    if (value != "on" && value != "off") return "@error wifi must be on or off";
    g_runtime.set_wifi_stay(value == "on");
    return std::string("@ok wifi ") + value;
  }
  if (key == "device_key") {
    // The device's identity is derived from this key, and an NVS wipe makes a new
    // one: the hub then answers "device ... is not enrolled" to every note. This
    // puts a known key back (from the hub's devices.json) so the device is itself
    // again. Base64, 32 bytes; a reboot is what loads it (load_identity() runs
    // once, in begin()).
    std::vector<uint8_t> raw;
    if (!hg::crypto::base64_decode(value, raw) || raw.size() != 32)
      return "@error device_key must be base64 of 32 bytes";
    if (!g_storage.set("device_key", value)) return "@error cannot store device_key";
    return "@ok device key stored; reboot to use it";
  }
  // `wifi_ssid` and `wifi_password` are the setup page's own keys. Accepting them
  // here is the way back from `wifideinit`, which leaves the station with nothing
  // to join and no way to put the credentials back but the phone page.
  if (key != "server" && key != "token" && key != "name" && key != "notes_url" &&
      key != "timezone" && key != "wifi_ssid" && key != "wifi_password")
    return "@error unknown setting " + key;
  if (!g_storage.set(key, value)) return "@error cannot store " + key;
  if (key == "timezone") g_time.apply_timezone(g_storage);
  ESP_LOGI(TAG, "setting %s stored", key.c_str());
  return "@ok " + key;
}

std::string console_line(std::string_view line) {
  if (line.empty()) return {};
  const auto& board = hgp::board_config();
  if (line == "about") {
    char out[200];
    std::snprintf(out, sizeof out, "notes app %s on %s, sd %s, radio %s, wifi %s", esp_app_get_description()->version,
                  board.name, hgp::sd_mount::mounted() ? "mounted" : "none",
                  g_radio.radio_up() ? g_radio.radio_reason() : "down",
                  g_net.radio_running() ? "on" : "off");
    return out;
  }
  if (line == "sd") {
    uint64_t total = 0, free_bytes = 0;
    if (!hgp::sd_mount::space(&total, &free_bytes)) return std::string("@error no card");
    char out[96];
    std::snprintf(out, sizeof out, "sd %.1f GB free of %.1f GB", static_cast<double>(free_bytes) / 1e9,
                  static_cast<double>(total) / 1e9);
    return out;
  }
  if (line == "keys" || line.rfind("ui", 0) == 0) {
    // `ui` is the screens' own report: the screen, the counts, the card and the
    // link. `ui home` forces the full-refresh hand-over `screen` can measure.
    const std::string answer = g_ui.console(line == "keys" ? "ui" : line);
    if (!answer.empty()) return answer;
  }
  if (line == "radio") {
    char out[160];
    std::snprintf(out, sizeof out, "@radio ble %s (%s), wifi %s (%s)", g_radio.radio_up() ? "up" : "down",
                  g_radio.radio_reason(), g_net.radio_running() ? "on" : "off", g_runtime.net_reason());
    return out;
  }
  if (line == "wifi-setup" || line.rfind("wifi-setup ", 0) == 0) {
    // The menu's row on the glass, for a host with no finger on the board: the
    // phone's setup page is the only way to give a device a network when none is
    // saved, and QA has to be able to reach it without the keys.
    if (line.size() > 11) {
      g_net.stop_setup();
      return std::string("@ok setup page closed");
    }
    if (g_net.setup_open()) return std::string("@error the setup page is already open");
    const std::string answer = g_net.start_setup();
    return answer.empty() ? std::string("@error the setup page did not start (see log)") : "@ok " + answer;
  }
  if (line == "phone") {
    // What the pairing table holds: three slots on this build, and a full table
    // refuses every new phone until one is removed.
    const auto window = g_radio.phone_window();
    char out[128];
    std::snprintf(out, sizeof out, "@phone %u of %u paired%s, radio %s", static_cast<unsigned>(window.paired),
                  static_cast<unsigned>(window.slots), window.connected ? ", one connected" : "",
                  g_radio.radio_up() ? "up" : "down");
    return out;
  }
  if (line == "phone forget" || line == "phone clear") {
    // Every saved phone goes: the bond store in NVS is emptied, so the next phone
    // that asks is new again. This is the way out of a full table (3 of 3) on a
    // device whose three phones are gone, lost or replaced.
    g_radio.forget();
    return "@ok every paired phone removed; the table is empty";
  }
  if (line == "phone pair") return g_radio.open_pairing() ? "@ok pairing open, two minutes" : "@error no radio";
  // The two answers the pairing ask takes from a key (BOOT allows, PWR refuses),
  // for a host with no finger on the board: the QA path and the desk bench.
  if (line == "phone allow") {
    g_radio.answer_pairing(true);
    return "@ok ask allowed";
  }
  if (line == "phone refuse") {
    g_radio.answer_pairing(false);
    return "@ok ask refused";
  }
  if (line == "phone wake") {
    g_radio.wake();
    char out[96];
    std::snprintf(out, sizeof out, "@ok wake: ble %s (%s)", g_radio.radio_up() ? "up" : "down",
                  g_radio.radio_reason());
    return out;
  }
  if (line.rfind("notes", 0) == 0 && (line.size() == 5 || line[5] == ' ')) {
    return g_runtime.console(line.size() > 6 ? line.substr(6) : std::string_view());
  }
  // `wifi` and its arguments: the runtime owns on/off and the status line. Only
  // the bare verb used to reach it, so `wifi off` - which the usage advertises -
  // answered "unknown command" (2026-11-23).
  if (line == "battery" || line == "clock") return g_runtime.console(line);
  std::string wtrim(line);
  while (!wtrim.empty() && (wtrim.back() == '\r' || wtrim.back() == '\n' || wtrim.back() == ' '))
    wtrim.pop_back();
  // `wifi` is the one verb port_console re-quotes, because a Wi-Fi password may
  // hold spaces: the app sees `wifi "off"`, quotes and all. Unquote before
  // matching, or the one spelling the usage advertises never works (2026-11-23).
  if (wtrim.rfind("wifi ", 0) == 0) {
    std::string arg = wtrim.substr(5);
    if (arg.size() >= 2 && arg.front() == '"' && arg.back() == '"') arg = arg.substr(1, arg.size() - 2);
    if (arg == "on" || arg == "off") {
      const bool on = arg == "on";
      g_runtime.set_wifi_stay(on);
      return std::string("@ok wifi ") + (on ? "on: the station stays associated while plugged in"
                                            : "off: windows only");
    }
    return "@error usage: wifi [on | off]";
  }
  if (wtrim == "wifi") return g_runtime.console(wtrim);
  if (line.rfind("sleephold ", 0) == 0 || line.rfind("deephole ", 0) == 0 ||
      line.rfind("holdtest ", 0) == 0) {
    // Run this, then unplug: the hold starts as soon as the cable is gone, so the
    // measurement is on the cell without a second trip to the console.
    const bool deep = line[0] == 'd';
    const bool chain = line[0] == 'h';
    const std::string arg(line.substr(line.find(' ') + 1));
    const unsigned long mins = std::strtoul(arg.c_str(), nullptr, 10);
    if (mins == 0 || mins > 480) return "@error 1..480 minutes";
    if (deep) g_deephole_min = static_cast<uint32_t>(mins);
    else g_sleephold_min = static_cast<uint32_t>(mins);
    if (chain) g_holdtest = true;
    char out[120];
    std::snprintf(out, sizeof out, "@ok %s hold armed for %lu min, unplug now",
                  deep ? "deep" : (chain ? "light+deep" : "light"), mins);
    return out;
  }
  if (line == "pmsleep") {
    // Force one light sleep with a one-second timer: if this works, the hardware
    // and the clocks are fine and something is keeping the idle task off the CPU.
    // The codec is powered down first so the i2s APB_FREQ_MAX lock is released
    // (that is the whole point of the codec power-down work).
    g_codec_speaker.power_down();
    esp_sleep_enable_timer_wakeup(1000000);
    const int64_t before = static_cast<int64_t>(g_system.now_us());
    const esp_err_t err = esp_light_sleep_start();
    g_codec_speaker.power_up();
    char out[160];
    std::snprintf(out, sizeof out, "@ok light sleep: %s, awake after %lld ms, slept total %u ms",
                  esp_err_to_name(err), (static_cast<int64_t>(g_system.now_us()) - before) / 1000,
                  static_cast<unsigned>(hgp::EspSystem::slept_ms_total()));
    return out;
  }
  if (line.rfind("logpart ", 0) == 0) {
    // A whole night does not fit one console reply: `logpart <offset>` returns the
    // next 24 KB of hg-power.log so the file can be pulled in pieces and read on
    // the host. The card keeps the night; only the tail came back before this.
    const std::string arg(line.substr(8));
    char* end = nullptr;
    const unsigned long parsed = std::strtoul(arg.c_str(), &end, 10);
    if (end == arg.c_str()) return "@error use: logpart <offset>";
    unsigned off = static_cast<unsigned>(parsed);
    FILE* f = std::fopen("/sdcard/hg-power.log", "rb");
    if (f == nullptr) return "@error no power log on the card";
    std::fseek(f, 0, SEEK_END);
    const long total = std::ftell(f);
    if (off > static_cast<unsigned>(total)) off = static_cast<unsigned>(total);
    std::fseek(f, static_cast<long>(off), SEEK_SET);
    std::string chunk(24000, '\0');
    const size_t got = std::fread(&chunk[0], 1, chunk.size(), f);
    std::fclose(f);
    chunk.resize(got);
    return "@ok logpart " + std::to_string(off) + "/" + std::to_string(total) + "\n" + chunk;
  }
  if (line == "powerlog") {
    // The battery bench's record, tail first: what the device saw while it was
    // on the cell, which is the only place the idle duty cycle can be measured.
    std::string all;
    if (FILE* f = std::fopen("/sdcard/hg-power.log", "r")) {
      char buf[240];
      while (std::fgets(buf, sizeof buf, f) != nullptr) all += buf;
      std::fclose(f);
    }
    if (all.empty()) return "@error no power log on the card";
    const size_t keep = 24000;
    if (all.size() > keep) all = all.substr(all.size() - keep);
    return "@ok power log (tail):\n" + all;
  }
  if (line == "pm") {
    // Who is keeping the CPU awake. Light sleep that never engages has a holder,
    // and this names it: the battery work needs the holder, not a guess.
    esp_pm_dump_locks(stdout);
    return "@ok power-management locks dumped above";
  }
  if (line.rfind("wakes", 0) == 0) {
    // The rest measured, not guessed: how often the chip left light sleep, how
    // often the speaker task's resting wait returned, and how much of the time
    // since boot was actually spent asleep. A resting device should show one
    // light-sleep exit per idle wait (10 s) and no speaker waits at all; a rate
    // near one a second is a task polling the CPU awake, and every exit is a
    // current step through the codec's supply.
    //
    // `wakes reset` zeroes the two counters and leaves them where a reset cannot
    // reach (RTC memory): a device that is genuinely resting cannot answer this
    // console at all, so the reading has to survive the USB reset that brings
    // it back.
    const std::string_view arg(line.size() > 6 ? line.substr(6) : std::string_view());
    if (arg == "reset") {
      hgp::EspSystem::reset_light_sleep_exits();
      hgp::CodecSpeaker::reset_idle_waits();
      return "@ok counters zeroed; read them after the rest with `wakes`";
    }
    const uint32_t uptime = g_system.now_ms() / 1000;
    const auto mix = hgp::EspSystem::light_sleep_wakes();
    char out[320];
    std::snprintf(out, sizeof out,
                  "@wakes %u light-sleep exits (%u timer, %u gpio, %u other), %u speaker idle waits, %u s since boot, "
                  "%u ms asleep, cycles %u-%u ms",
                  static_cast<unsigned>(hgp::EspSystem::light_sleep_exits()), static_cast<unsigned>(mix.timer),
                  static_cast<unsigned>(mix.gpio), static_cast<unsigned>(mix.other),
                  static_cast<unsigned>(hgp::CodecSpeaker::idle_waits()), static_cast<unsigned>(uptime),
                  static_cast<unsigned>(mix.asleep_ms), static_cast<unsigned>(mix.shortest_ms),
                  static_cast<unsigned>(mix.longest_ms));
    return out;
  }
  if (line == "tasks") {
    // Which task is waiting on a clock. `wakes` says how often the chip leaves
    // light sleep; this says who is still holding a deadline, because the idle
    // task sleeps only until the next one is due. A task waiting with a timeout
    // reads state `B` (it is on the delayed list, counting down); one waiting on
    // an event for ever reads `S`. So a resting device should show no `B` but the
    // ones the product means to have, and an extra `B` is a poll.
    char* buf = static_cast<char*>(std::malloc(2048));
    if (!buf) return "@error no memory for the task list";
    std::printf("name state prio stack\n");
    vTaskList(buf);
    std::printf("%s", buf);
    std::free(buf);
    return "@ok tasks listed above";
  }
  if (line.rfind("amp", 0) == 0) {
#if defined(HG_BENCH_LIGHT_SLEEP)
    // Bench only: force the amplifier's enable, which the resting path drives
    // low. With the enable high and the DAC muted - the state every board was in
    // before the idle path took the enable over - a light-sleep exit is a load
    // step the speaker can pass. That is the click, and the only way to hear the
    // difference on a cable is to be able to put the enable back.
    const int pin = hgp::board_config().codec.pa;
    if (pin < 0) return "@error this board has no amplifier enable";
    const std::string_view arg(line.size() > 3 ? line.substr(4) : std::string_view());
    if (arg != "on" && arg != "off") return "@error usage: amp [on | off]";
    gpio_set_level(static_cast<gpio_num_t>(pin), arg == "on" ? 1 : 0);
    char out[80];
    std::snprintf(out, sizeof out, "@ok amplifier %s (GPIO %d) - the resting path may take it back",
                  arg == "on" ? "enabled" : "disabled", pin);
    return out;
#else
    return "@error bench builds only";
#endif
  }
  if (line == "lwip") {
    // How long until lwIP's own next timer. lwIP re-arms its cyclic timers from
    // *now* on every fire, so a 1000 ms answer here is a 1 s deadline that the
    // idle task must respect for ever - one light-sleep exit per second, with no
    // esp_timer anywhere in sight (its ARP timer is exactly that). -1 means lwIP
    // is holding no deadline at all.
    const int32_t sleep_ms = sys_timeouts_sleeptime();
    char out[96];
    std::snprintf(out, sizeof out, "@lwip next timeout in %ld ms", static_cast<long>(sleep_ms));
    return out;
  }
  if (line == "hold") {
#if defined(HG_BENCH_LIGHT_SLEEP)
    // Bench only: hold the chip awake with a power-management lock so a console
    // can be read past the point where the device would otherwise go under.
    // Without it, `timers`/`tasks`/`pm` can only be read in the first few
    // seconds of a boot, while the radio window is still open - which is exactly
    // the wrong moment to ask what a *resting* device is waiting on.
    static esp_pm_lock_handle_t hold = nullptr;
    if (!hold && esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "hg-bench-hold", &hold) != ESP_OK) hold = nullptr;
    if (!hold) return "@error no power-management lock";
    esp_pm_lock_acquire(hold);
    return "@ok awake: light sleep held off until reset";
#else
    return "@error bench builds only";
#endif
  }
  if (line.rfind("peek ", 0) == 0) {
    // Bench: read the esp_timer struct at the address `timers` printed. In this
    // IDF the layout is alarm(+0), period:56|flags:8(+8), callback(+16), arg(+20),
    // so word 4 is the function to name with addr2line.
    unsigned long addr = 0;
    unsigned words = 8;
    const std::string arg(line.substr(5));
    if (std::sscanf(arg.c_str(), "%lx %u", &addr, &words) < 1) return "@error peek <hexaddr> [words]";
    if (words > 32) words = 32;
    const uint32_t* p = reinterpret_cast<const uint32_t*>(addr);
    for (unsigned i = 0; i < words; ++i) {
      std::printf("%08lx: %08lx\n", static_cast<unsigned long>(addr + i * 4), static_cast<unsigned long>(p[i]));
    }
    return "@ok memory dumped above";
  }
  if (line == "tasks") {
    // Every task and its accumulated CPU time: a device that wakes once a second
    // while its own loop waits ten gives the waker away by what it burns.
    static char list[1600];
    std::printf("\n--- tasks ---\n");
    vTaskList(list);
    std::printf("%s", list);
    static char stats[1600];
    std::printf("\n--- cpu time ---\n");
    vTaskGetRunTimeStats(stats);
    std::printf("%s", stats);
    return "@ok tasks dumped above";
  }
  if (line.rfind("abtest", 0) == 0) {
    // Phase 0: everything as the device rests. Phase 1: the speaker codec closed.
    // Alternating 15-minute phases put both states in one drain run, so a 1.5 h
    // window prices the codec's idle bias instead of guessing at it.
    g_ab_on = line.find("off") == std::string_view::npos;
    g_ab_start_ms = g_system.now_ms();
    g_ab_phase = -1;
    return g_ab_on ? "@ok ab test on: 15 min phases, codec closed on odd" : "@ok ab test off";
  }
  if (line == "idle now") {
    g_force_idle = true;
    return "@ok idle path taken (bench)";
  }
  if (line == "idle hold" || line == "idle release") {
    // `idle now` is spent by the first event, and the console's own reply is one,
    // so a scripted check could never see the rest state. This one latches.
    g_force_idle_latched = line == "idle hold";
    return g_force_idle_latched ? "@ok rest state held (bench)" : "@ok rest state released";
  }
  if (line == "audio") {
    // Where the audio path stands and, if it is not resting, which demand field
    // says so. `playing` and `capturing` are the machine's own latches.
    char out[220];
    std::snprintf(out, sizeof out,
                  "@audio state=%s codec=%s released=%s | asked=%d on_cable=%d capturing=%d "
                  "playing=%d key_down=%d busy=%d | latched playing=%d capturing=%d",
                  g_audio.idle() ? "idle" : (g_audio.awake() ? "awake" : "asleep"),
                  g_audio.codec_closed() ? "closed" : "open", g_audio.released() ? "yes" : "no",
                  g_last_demand.asked, g_last_demand.on_cable, g_last_demand.capturing,
                  g_last_demand.playing, g_last_demand.key_down, g_last_demand.busy,
                  g_audio.latched_playing(), g_audio.latched_capturing());
    return out;
  }
  if (line == "cable") {
    // The three answers `external_power()` is built from, separately: with 10 s
    // sleeps the USB-JTAG flag is false almost always, so the charging pin is the
    // only signal that can survive sleep - and it read low while the cell was
    // charging 22% -> 53%.
    char out[128];
    std::snprintf(out, sizeof out, "@ok charging pin level=%d  external_power=%d",
                  g_latch.charging_level(), g_latch.external_power().value_or(false) ? 1 : 0);
    return out;
  }
  if (line == "phydown") {
    // Bench probe: after esp_wifi_init the PHY stays powered until reboot - stop
    // the station does not release it - and a live RF block is tens of milliamps
    // on the cell. This drops the Wi-Fi reference without touching the driver.
    esp_phy_disable(PHY_MODEM_WIFI);
    return "@ok phy: wi-fi reference dropped";
  }
  if (line == "phyup") {
    esp_phy_enable(PHY_MODEM_WIFI);
    return "@ok phy: wi-fi reference restored";
  }
  if (line == "wifideinit") {
    // Bench probe for the 1 s timer that survives `wifi closed`: esp_wifi_stop()
    // leaves the driver's own timers armed, so tear the driver down and dump again.
    esp_wifi_stop();
    const esp_err_t e = esp_wifi_deinit();
    return std::string("@ok esp_wifi_deinit -> ") + esp_err_to_name(e);
  }
  if (line == "timers") {
    // What alarm is next, by name. A resting device that wakes once a second is
    // waiting on something; a count says how often, never who - and the answer
    // decides whether the fix is a task's timeout or a timer a subsystem left
    // armed. Registered esp_timers print with their own name, period and next
    // fire; a FreeRTOS task's wait is not a timer and shows up as none of these.
    const int64_t next = esp_timer_get_next_alarm();
    std::printf("next alarm in %lld ms\n",
                next > 0 ? static_cast<long long>((next - esp_timer_get_time()) / 1000) : -1LL);
    esp_timer_dump(stdout);
    return "@ok timers dumped above";
  }
  if (line.rfind("deeptest", 0) == 0) {
    g_deeptest_pwr = line.find("pwr") != std::string::npos;
    // Proves the latch survives a deep-sleep reset without a trip to the cell.
    unsigned sec = 15;
    int cycles = 3;
    const std::string arg(line.substr(std::min<size_t>(line.size(), 8)));
    std::sscanf(arg.c_str(), "%u %d", &sec, &cycles);
    if (sec < 5) sec = 5;
    if (sec > 600) sec = 600;
    if (cycles < 1) cycles = 1;
    if (cycles > 20) cycles = 20;
    arm_deeptest_marker(sec, cycles - 1);
    g_deeptest_sec = sec;
    char out[120];
    std::snprintf(out, sizeof out, "@ok deeptest: %u s x %d cycles, watching the latch", sec, cycles);
    return out;
  }
  if (line.rfind("powerprobe", 0) == 0) {
    // The two-hour run: A closes the codec at rest, B leaves it powered. Read the
    // slopes back from the rows, not from the battery percentage.
    const std::string arg(line.substr(std::min<size_t>(line.size(), 10)));
    if (arg.find("off") != std::string::npos) {
      g_probe_on = false;
      return "@ok probe off";
    }
    unsigned mins = 20;
    std::sscanf(arg.c_str(), " on %u", &mins);
    if (mins < 5) mins = 5;
    g_probe_on = true;
    g_probe_min = mins;
    g_probe_t0 = 0;
    g_probe_phase = 0;
    char out[110];
    std::snprintf(out, sizeof out, "@ok probe: %u min phases, codec closed then left up", mins);
    return out;
  }
  if (line.rfind("lograte", 0) == 0) {
    unsigned secs = 600;
    std::sscanf(std::string(line.substr(std::min<size_t>(line.size(), 7))).c_str(), " %u", &secs);
    if (secs < 10) secs = 10;
    g_power_log_ms = secs * 1000;
    char out[80];
    std::snprintf(out, sizeof out, "@ok a power row every %u s", secs);
    return out;
  }
  if (line.rfind("benchlog", 0) == 0) {
    g_bench_log = line.find("off") == std::string_view::npos;
    return g_bench_log ? "@ok a row a minute (bench)" : "@ok product logging";
  }
  if (line.rfind("deepidle", 0) == 0) {
    // 0 keeps the doze forever; the default is ten minutes of rest.
    const unsigned secs = static_cast<unsigned>(
        std::strtoul(std::string(line.substr(std::min<size_t>(line.size(), 8))).c_str(), nullptr, 10));
    g_deep_idle_ms = static_cast<uint32_t>(secs) * 1000;
    char out[96];
    std::snprintf(out, sizeof out, "@ok deep sleep after %u s of rest", secs);
    return out;
  }
  if (line == "pins") {
    // What the board's power-bearing pins are actually at: a pin kept through sleep
    // holds whatever level it had, so "is the amp still enabled" is a question the
    // console can answer without a meter.
    const auto& b = hgp::board_config();
    char out[320];
    std::snprintf(out, sizeof out,
                  "@ok pins: latch en=%d pwr key=%d amp pa=%d epd pwr=%d rec key=%d touch int=%d",
                  b.latch_power.enabled ? gpio_get_level(static_cast<gpio_num_t>(b.latch_power.enable)) : -1,
                  b.latch_power.key >= 0 ? gpio_get_level(static_cast<gpio_num_t>(b.latch_power.key)) : -1,
                  b.codec.pa >= 0 ? gpio_get_level(static_cast<gpio_num_t>(b.codec.pa)) : -1,
                  b.epd.pwr >= 0 ? gpio_get_level(static_cast<gpio_num_t>(b.epd.pwr)) : -1,
                  b.buttons.record >= 0 ? gpio_get_level(static_cast<gpio_num_t>(b.buttons.record)) : -1,
                  b.touch.int_gpio >= 0 ? gpio_get_level(static_cast<gpio_num_t>(b.touch.int_gpio)) : -1);
    return out;
  }
  if (line == "power") {
    // The three lines that decide whether a board on battery stays up: the
    // latch's pad level, the PWR key's own level, and what the port thinks the
    // supply is. A latch that reads 0 with a charged cell is a power cut the
    // moment the cable leaves; a key that reads 0 while nobody touches it is the
    // phantom press the loop now ignores.
    const auto ext = g_latch.external_power();
    char out[180];
    std::snprintf(out, sizeof out, "@power latch gpio%d=%d (held %s) | pwr key gpio%d=%d (%s) | supply %s", board.latch_power.enable,
                  g_latch.latch_level(), g_latch.hold() ? "yes" : "NO",
                  board.latch_power.key, g_latch.key_level(),
                  g_latch.key_level() == 0 ? "down" : "released",
                  ext.has_value() ? (*ext ? "cable" : "battery") : "unknown");
    return out;
  }
  if (line.rfind("key virtual ", 0) == 0) {
    // A press held down and released by the console, through the poll path a GPIO
    // level takes - including the light sleep in between, which is where a tap
    // used to be measured as a hold and open the menu instead of recording.
    const std::string_view arg(line.substr(12));
    const bool down = arg.size() > 5 && arg.substr(arg.size() - 5) == " down";
    const bool up = arg.size() > 3 && arg.substr(arg.size() - 3) == " up";
    if (!down && !up) return "@error usage: key virtual boot|pwr down|up";
    const bool value = down;
    if (down) restore_codec_for_press();
    if (arg.rfind("boot", 0) == 0) g_virtual_boot = value;
    else if (arg.rfind("pwr", 0) == 0) g_virtual_pwr = value;
    else return "@error usage: key virtual boot|pwr down|up";
    return down ? "@ok key down" : "@ok key up";
  }
  if (line.rfind("key ", 0) == 0) {
    // A scripted press counts as a finger, so it also ends an idle the console
    // put the device into (otherwise the state moves and the glass stays dark).
    g_key_while_idle = true;
    restore_codec_for_press();
    // The same press the keys make, for a bench with no finger on the board.
    // `press()` runs the screen machine and the effect synchronously, so the
    // screen this prints is the one the glass was handed, not a guess.
    const std::string_view which(line.substr(4));
    if (which == "boot") {
      g_ui.press(hgp::notesui::Key::BootTap);
      return std::string("@ok boot tap -> screen ") + g_ui.screen_word();
    }
    if (which == "hold") {
      g_ui.press(hgp::notesui::Key::BootHold);
      return std::string("@ok boot hold -> screen ") + g_ui.screen_word();
    }
    if (which == "pwr") {
      g_ui.press(hgp::notesui::Key::Power);
      return std::string("@ok pwr tap");
    }
    return std::string("@error usage: key boot|hold|pwr");
  }
  if (line.rfind("wifi-set ", 0) == 0) {
    // Provision the station from a host at a desk: the same credentials the
    // phone's setup page writes, through the same provision() path that saves
    // them and joins. Without this, a wiped NVS needs a phone just to get back
    // on the network (2026-11-22).
    const std::string args(line.substr(9));
    const size_t sp = args.find(' ');
    if (sp == std::string::npos || sp == 0) return "@error usage: wifi-set <ssid> <password>";
    hg::WifiCredentials cred;
    const std::string ssid = args.substr(0, sp);
    const std::string psk = args.substr(sp + 1);
    if (ssid.size() >= sizeof cred.ssid || psk.size() >= sizeof cred.password)
      return "@error too long for the stored field";
    std::snprintf(cred.ssid, sizeof cred.ssid, "%s", ssid.c_str());
    std::snprintf(cred.password, sizeof cred.password, "%s", psk.c_str());
    g_net.set_credentials(ssid, psk);
    return "@ok credentials stored; joining";
  }
  if (line.rfind("epd ", 0) == 0) {
    // The glass's own knob: `epd full` clears the residue now (a demo wants a
    // clean page), `epd ghost N` trades charge for cleanliness - 1 is a full
    // refresh every frame, 10 the default.
    const std::string_view rest(line.substr(4));
    if (rest.rfind("idle", 0) == 0) {
      // The bench has to see the idle state without unplugging: on the cable the
      // device never idles by design (somebody is at the desk with a meter). It
      // takes the machine's own transition, so what is measured here is what a
      // resting device does - two copies of this sequence is how the bench and
      // the device came to differ.
      const bool on = rest != "idle off";
      apply_actions(g_audio.force_idle(on));
      return on ? "@ok idle: panel rail down, a key wakes it (epd idle off)"
                : "@ok awake: rail up, full redraw";
    }
    if (rest == "wake") {
      g_ui.wake_from_sleep_face();
      return "@ok awake again (full redraw)";
    }
    if (rest == "sleep") {
      // Draw the sleeping face without powering off: the bench has to photograph
      // it, and `notes poweroff` on USB now deep-sleeps until someone presses a
      // key (2026-11-23).
      g_ui.sleep_face();
      return "@ok sleeping face drawn (the device is still on)";
    }
    if (rest == "full") {
      g_epd.request_full_refresh();
      return "@ok the next frame is a full refresh";
    }
    if (rest.rfind("ghost ", 0) == 0) {
      const int n = std::atoi(std::string(rest.substr(6)).c_str());
      g_epd.set_full_every(n);
      char out[64];
      std::snprintf(out, sizeof out, "@ok full refresh every %d partials", g_epd.full_every());
      return out;
    }
    return "@error usage: epd full | epd sleep | epd wake | epd idle [on|off] | epd ghost <1..100>";
  }
  if (line.rfind("set ", 0) == 0) return set_line(line.substr(4));
  // `screen` proves what the panel is showing without a camera pointed at it;
  // one console write takes about 4,000 characters and the image is 5,000, so
  // the slice form is how a host walks it.
  if (line == "screen") return g_epd.image_hex();
  if (line.rfind("screen ", 0) == 0) {
    unsigned first = 0, count = 0;
    const std::string args(line.substr(7));
    if (std::sscanf(args.c_str(), "%u %u", &first, &count) != 2) {
      return std::string("@error usage: screen <first byte> <count> (0 = to the end)");
    }
    return g_epd.image_slice(first, count);
  }
  return std::string("@error unknown command; about, battery, clock, key, keys, menu, notes, phone, radio, screen, sd, set, wifi [on|off]");
}

// Console lines arrive as events, answered on this task.
void answer_console(hgp::Event& ev) {
  if (ev.console == nullptr) return;
  const char* text = reinterpret_cast<const char*>(ev.data);
  ev.console->answer(console_line(std::string_view(text ? text : "", ev.len)));
}

void dispatch(hgp::Event& ev) {
  switch (ev.type) {
    case hgp::EventType::Console:
      answer_console(ev);
      break;
    case hgp::EventType::Mic:
      // 20 ms of PCM16 mono: the runtime's recording takes it, or drops it.
      g_runtime.on_mic(reinterpret_cast<const int16_t*>(ev.data), ev.len / sizeof(int16_t));
      break;
    case hgp::EventType::TimeSynced:
      g_runtime.on_clock_synced();
      break;
    case hgp::EventType::Phone:
      if (ev.data && ev.len == sizeof(hgp::PhoneSample)) on_phone(*reinterpret_cast<const hgp::PhoneSample*>(ev.data));
      break;
    default:
      break;  // link events: the station's state is read from the port, not carried
  }
}

}  // namespace

extern "C" void app_main(void) {
  hgp::diag::begin();  // first, so `diag log` has the whole boot
  init_nvs();
  hgp::events::init();
  ESP_ERROR_CHECK(g_storage.begin() ? ESP_OK : ESP_FAIL);

  static hgp::BoardConfig board_store;
  board_store = hgp::board_config();
  const hgp::BoardConfig& board = board_store;

  power_rails_on(board);
  // The battery latch holds the supply while the board is on battery; a 2.5 s
  // hold on PWR releases it in hardware, so the shutdown below is the graceful
  // path and comes first (flush, close, drop the latch).
  const bool latched = board.latch_power.enabled && g_latch.begin(board.latch_power);
  // The PWR pad read before anything else drives it: a spurious wake that ended
  // a rest with the pad already low points at the pad, not at the sleep config.
  if (latched && board.latch_power.key >= 0)
    g_boot_pwr_level = gpio_get_level(static_cast<gpio_num_t>(board.latch_power.key));
  // A deep sleep before this one left a pad hold on the latch line; release it or
  // the pin stays frozen at whatever level the last run left.
  if (latched) g_latch.release_deep_sleep_hold();
  if (board.latch_power.enabled && !latched) ESP_LOGE(TAG, "battery latch did not answer");

  const i2c_master_bus_handle_t i2c_bus = hgp::i2c::bus(board.i2c);

  if (board.epd.enabled && g_epd.begin(board.epd)) {
    ESP_LOGI(TAG, "e-paper %s, %ux%u", g_epd.controller_name(), board.epd.width, board.epd.height);
  } else {
    ESP_LOGE(TAG, "the panel did not start: the screens have nothing to draw on");
  }

  if (board.codec.enabled && g_codec.begin(board.codec, i2c_bus)) {
    const bool mic = g_codec_mic.begin(g_codec.in(), board.codec.rmnm_mics, g_codec.mic_link());
    g_codec_speaker.es8311_fade_ramp = board.codec.dac_fade_ramp && board.codec.speaker == hgp::SpeakerCodec::Es8311;
    const bool speaker = g_codec_speaker.begin(g_codec.out(), board.codec.stereo32, board.codec.pa);
    if (speaker) g_codec_speaker.allow_power_down(g_codec.out_format());
    ESP_LOGI(TAG, "codec %s: mic %s, speaker %s", g_codec.mic_name(), mic ? "up" : "none", speaker ? "up" : "none");
  } else {
    ESP_LOGW(TAG, "no codec: recording and playback stay off");
  }

  // The card: configure() before the first ensure(), and a failure is not
  // cached, so a card pushed in later still mounts (notes/sd_mount.hpp). A card
  // that is slow to answer after power-on is retried here, quickly, instead of
  // being left to the runtime's 30 s clock: five attempts over about four
  // seconds at boot, then the runtime's own retry takes over.
  hgp::sd_mount::configure(board.sd);
  std::string sd_error;
  bool sd_ok = false;
  for (int attempt = 0; attempt < 5 && !sd_ok; ++attempt) {
    sd_ok = hgp::sd_mount::ensure(false, &sd_error);
    if (!sd_ok) vTaskDelay(pdMS_TO_TICKS(250));  // the ensure() throttle is one attempt per second
  }
  if (sd_ok) {
    uint64_t total = 0, free_bytes = 0;
    ESP_LOGI(TAG, "card mounted%s", hgp::sd_mount::space(&total, &free_bytes) ? "" : " (the volume did not report its size)");
    if (total) {
      ESP_LOGI(TAG, "card %.1f GB free of %.1f GB", static_cast<double>(free_bytes) / 1e9,
               static_cast<double>(total) / 1e9);
    }
  } else {
    ESP_LOGW(TAG, "no card after five attempts: %s", sd_error.empty() ? "the slot did not answer" : sd_error.c_str());
  }

  g_config.begin(g_storage);
  // What this board's audio path can do, before anything asks it to move: a codec
  // the microphone shares is never closed (closing it resets the chip under a
  // capture), the amplifier has an enable of its own, and the panel rail is ours.
  {
    hgn::PathCaps caps;
    // This board's microphone IS the ES8311, so the path's default is to keep the
    // codec powered at rest and it never closes. Measured with the A/B: open costs
    // 135-148 mV/h of the cell, closed is flat - the codec is the entire idle drain.
    // It is closed at idle now, and a press reopens it before anything can read a
    // microphone: restore_codec_for_press() runs before poll_keys(), which the
    // skill records as 189-216 ms to the first frame against 2,219 ms without it.
    // The empty-note bug came from closing it with a capture already running.
    caps.codec_shared = false;
    caps.pa_pin = board.codec.pa >= 0;
    caps.panel_rail = board.epd.enabled;
    g_base_caps = caps;  // the probe flips one field of this between phases
    g_audio = hgn::AudioPath(caps);
  }
  // Power management: the full gadget app configures it, and the notes build
  // inherited the Kconfig without the call - so the CPU sat at 240 MHz and light
  // sleep never engaged. With the radio off this app idled at 39 mA (meter,
  // 2026-11-23), which is a processor awake for nothing.
  {
    apply_power_management(g_latch.external_power().value_or(false));
    // Both markers are read here but reported from the loop. Nothing in this block
    // may call the runtime: it has not started yet, and power_log_note here hung the
    // board with its marker still on the card - enumerated on USB, console silent,
    // which reads exactly like a dead device.
    if (FILE* m = std::fopen("/sdcard/hg-hold.mark", "r")) {
      std::fclose(m);
      std::remove("/sdcard/hg-hold.mark");
      g_deep_end_cause = static_cast<int>(esp_sleep_get_wakeup_cause());
    }
    // The wake test continues itself, one reset at a time.
    if (FILE* m = std::fopen("/sdcard/hg-deeptest.mark", "r")) {
      unsigned sec = 15;
      int left = 0;
      if (std::fscanf(m, "%u %d", &sec, &left) != 2) left = 0;
      std::fclose(m);
      std::remove("/sdcard/hg-deeptest.mark");
      g_wake_report_cause = static_cast<int>(esp_sleep_get_wakeup_cause());
      g_wake_report_left = left;
      if (left > 0 && sec >= 5) {
        arm_deeptest_marker(sec, left - 1);
        esp_sleep_enable_timer_wakeup(static_cast<uint64_t>(sec) * 1000000ULL);
        g_latch.hold_through_deep_sleep();
        esp_deep_sleep_start();  // does not return
      }
    }
    // Every boot that a deep sleep ended says what woke it, into the power log
    // from the first loop pass. A rest the key did not end is the ten-minute
    // boot loop's signature, and the cause only survives until something reads
    // it - so it is captured here, at the first line that can.
    if (esp_sleep_get_wakeup_cause() != ESP_SLEEP_WAKEUP_UNDEFINED) {
      g_boot_wake_cause = static_cast<int>(esp_sleep_get_wakeup_cause());
      g_boot_wake_mask = esp_sleep_get_gpio_wakeup_status();
    }
    // Light sleep disconnects every GPIO it was not told to keep, and this board
    // is latch-powered: without this the battery latch drops mid-sleep, the
    // supply opens and the chip is gone - it vanished from USB the first time
    // light sleep engaged (2026-11-26). The gadget app has always called it.
    hgp::keep_pins_through_sleep(board);
    // The keys are polled, and a chip in light sleep cannot poll: without a wake
    // source a press waits for the next timer (up to 2 s) and a short tap is lost
    // entirely - "I cannot start a recording" (Jake, 2026-11-24). Both keys are
    // active low, so the low level is the wake.
    const auto& b = hgp::board_config();
    for (int pin : {b.buttons.record, b.latch_power.key}) {
      if (pin >= 0) gpio_wakeup_enable(static_cast<gpio_num_t>(pin), GPIO_INTR_LOW_LEVEL);
    }
    if (esp_sleep_enable_gpio_wakeup() != ESP_OK) {
      ESP_LOGW(TAG, "the keys cannot wake light sleep: presses wait for the next timer");
    }
    // And the CPU is kept awake while a finger is on a key, so the release is
    // sampled instead of slept through (a hold would otherwise read as a tap).
    if (esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "hg-key", &g_key_awake) != ESP_OK) g_key_awake = nullptr;
    // The key timing subtracts the light sleep this app actually took, so the
    // counter has to be running even though this app never takes the doze lock.
    hgp::EspSystem::enable_sleep_accounting();
    arm_key_edges();
    // Enable automatic power management: allow the codec to power down while the
    // chip light-sleeps, so the i2s APB_FREQ_MAX lock is released and the chip can
    // actually enter light sleep. Only taken when the board allows it.
    // The light-sleep callbacks are the machine's own transitions now, not a
    // second opinion beside them: from a resting device they touch nothing (that
    // reopen was the pop heard once per sleep cycle), and an awake one only loses
    // what the machine says it may lose.
    g_system.on_doze_start = [] { apply_actions(g_audio.doze_start()); };
    g_system.on_doze_end = [] {
      const hgn::PathActions act = g_audio.doze_end();
      apply_actions(act);
      // The network retry belongs to a device that is about to be looked at, not
      // to one that rests: an idle wake is not the user coming back.
      if (act.any()) g_net.retry_now();
    };
  }
  // The clock wants network time: this board has no RTC, so every note recorded
  // before the first sync is stamped 1970 (the uploader restamps it later).
  g_time.begin(board.rtc, i2c_bus, g_storage);
  g_time.set_wanted(true);

  // The station comes up stopped: the runtime's first window decides whether it
  // associates at all (docs/notes-only-firmware-plan.md §4).
  g_net.begin(g_storage);
  g_net.on_battery = [] { return g_latch.external_power() == std::optional<bool>(false); };
  g_net.on_console = [](std::string_view line) { return console_line(line); };
  g_net.in_turn = [] { return false; };  // nothing here makes a live turn
  g_net.dozing = [] { return g_ui.idle(); };
  g_net.deep_sleep_ok = [] { return true; };
  g_net.radio_off();

  if (board.bluetooth && g_radio.begin(device_name())) {
    ESP_LOGI(TAG, "radio up as %s", device_name().c_str());
    // The boot window lets a phone that is looking find a new device, and the
    // ask it sends is what the glass shows (plan §4.2). The passkey is the
    // boundary: nothing pairs without a key press on this device.
    g_radio.open_pairing();
  } else {
    ESP_LOGW(TAG, "the radio did not start: the phone path is off");
  }

  hgn::Runtime::Io io;
  io.sleep_now = &sleep_until_power_key;
  io.mic = &g_codec_mic;
  io.power = &g_latch;
  io.ble = &g_notelink;
  io.wifi = &g_net;
  io.time = &g_time;
  io.config = &g_config;
  io.storage = &g_storage;
  io.sd = board.sd;
  io.battery_curve = board.battery_curve;
  io.board_name = board.name;
  if (!g_runtime.begin(io)) {
    ESP_LOGE(TAG, "the runtime did not start: the device can neither record nor upload");
  }

  // The screens take the panel: one full frame of Home, built from the card the
  // runtime just mounted. The recording, the sync window and the shutdown stay
  // the runtime's, which is what run_effect() hands it.
  hgp::NotesUi::Ports ui_ports;
  ui_ports.display = &g_epd;
  ui_ports.speaker = &g_codec_speaker;
  ui_ports.power = &g_latch;
  ui_ports.radio = &g_radio;
  ui_ports.wifi = &g_net;
  ui_ports.time = &g_time;
  ui_ports.system = &g_system;
  ui_ports.storage = &g_storage;
  ui_ports.config = &g_config;
  ui_ports.store = &g_store;
  // The band's level is the runtime's percentage: one conversion, one curve.
  ui_ports.battery_curve = board.battery_curve;
  ui_ports.firmware = esp_app_get_description()->version;
  g_ui.set_effect_hook(run_effect);
  // The runtime is the truth about the capture: the screens follow its answer,
  // so a recording stopped from the console leaves the recording face, and one
  // started there reaches it.
  g_ui.set_capture_probe({[] { return g_runtime.recording(); }, [] { return g_runtime.record_elapsed_s(); },
                          [] { return g_runtime.recording_queued(); }, [] { return g_runtime.record_cap_s(); },
                          [] { return g_runtime.record_cap_bytes(); },
                          [] { return g_runtime.busy_reason(); }});
  // The wipe and the format run on the runtime's own task, so the glass hears
  // their counts and their end here instead of waiting inside the effect
  // (t_0070a731): a 114-note wipe is ~90 s of card work and a format 22.8 s.
  hgp::NotesUi::CardJobProbe card_job_probe;
  card_job_probe.active = [](bool* format, uint32_t* done, uint32_t* total) {
    const hgn::Runtime::CardJob job = g_runtime.card_job();
    if (!job.active) return false;
    *format = job.format;
    *done = job.done;
    *total = job.total;
    return true;
  };
  card_job_probe.result = [](bool* ok, std::string* why) { return g_runtime.take_card_job_result(ok, why); };
  g_ui.set_card_job_probe(card_job_probe);
  g_ui.begin(ui_ports);

  // The runtime's other half reaches the glass through these (QA D1): a note
  // committed after power-on, a delete, an upload step and a lost card all
  // publish into the screens' snapshot instead of waiting for the next reboot.
  // Set after begin(), so the first frame is the screens' own read of the card.
  hgn::Runtime::UiHooks ui_hooks;
  ui_hooks.changed = [] { g_ui.on_runtime_change(); };
  ui_hooks.upload = [](bool active, uint8_t done, uint8_t total) { g_ui.on_upload(active, done, total); };
  ui_hooks.upload_failed = [] { g_ui.on_upload_failed(); };
  // A stop that found no audio throws the capture away and stays on Home: with
  // the counts unchanged, the line under the hero is the only thing that can say
  // why nothing was saved.
  ui_hooks.discarded = [] { g_ui.on_discarded(); };
  g_runtime.set_ui_hooks(ui_hooks);

  hgp::console::begin();
  ESP_LOGI(TAG, "notes app ready");

  // Nothing on the keys counts for the first couple of seconds: a key held
  // through the boot (or a sense line that is low while the board settles) is
  // not a press, and a phantom one would power the board off on battery.
  lock_keys(g_system.now_ms());

  bool power_known = false, power_cable = false;
  uint32_t last_touch_ms = g_system.now_ms();
  for (;;) {
    // A cable plugged in after boot: the console starts here rather than from a
    // poll of its own (port_console.cpp). One branch, no new wake.
    hgp::console::start_if_host();
    // Wake reports deferred from the boot path, where the runtime is not up yet.
    if (g_wake_report_cause >= 0) {
      char what[96];
      std::snprintf(what, sizeof what, "deeptest wake=%d mask=%llx left=%d", g_wake_report_cause,
                    static_cast<unsigned long long>(esp_sleep_get_gpio_wakeup_status()),
                    g_wake_report_left);
      power_log_note(what);
      if (g_wake_report_left <= 0) power_log_note("deeptest done");
      g_wake_report_cause = -1;
    }
    if (g_deep_end_cause >= 0) {
      char what[64];
      std::snprintf(what, sizeof what, "deephole end wake=%d", g_deep_end_cause);
      power_log_note(what);
      g_deep_end_cause = -1;
    }
    if (g_boot_wake_cause >= 0) {
      const int cause = g_boot_wake_cause;
      const uint64_t mask = g_boot_wake_mask;
      g_boot_wake_cause = -1;
      const int key_pin = hgp::board_config().latch_power.key;
      const bool by_key = cause == static_cast<int>(ESP_SLEEP_WAKEUP_GPIO) && key_pin >= 0 &&
                          (mask & (1ULL << key_pin)) != 0;
      char what[96];
      std::snprintf(what, sizeof what, "deep wake=%d mask=%llx pwr@boot=%d%s", cause,
                    static_cast<unsigned long long>(mask), g_boot_pwr_level,
                    by_key ? "" : " spurious");
      power_log_note(what);
      if (!by_key) {
        // A rest that anything other than the key ended is a fault. Deep sleep is
        // off for the rest of this boot, so a bad pad costs one boot instead of a
        // ten-minute loop of them; the next finger on a key re-arms it.
        g_deep_spurious = true;
        power_log_note("deep rests off this boot");
      }
    }
    hgp::Event ev;
    // A resting notes device has nothing to animate: the panel is bistable and
    // the work arrives as an event (a key, a console line, a phone, the clock).
    // A key's edge ends the wait at once, so the poll below runs at once too.
    // A working device polls five times a second; a resting one, once.
    // 10 ms while a finger is on a key: a 100 ms tap is then three samples and
    // the release is seen at once. A resting device still waits two seconds.
    const uint32_t wait_ms = key_down_now() ? hgp::kKeyPollMs
                            : g_ui.idle()    ? kIdleWaitMs
                            : g_runtime.busy(g_system.now_ms()) ? 200
                                                                : 2000;
    // On the cell at rest, take one deliberate sleep instead of a timed wait.
    // esp_pm would otherwise chop this wait into ~1 s pieces: lwIP's ARP cyclic
    // timer keeps a 1000 ms deadline armed from lwip_init until reboot, and IDF
    // documents the teardown as "deinit of LwIP not supported" (esp_netif_deinit
    // returns ESP_ERR_NOT_SUPPORTED), while suspending the tcpip thread deadlocked
    // this app. Nothing on the stack has work while the radio is closed, so an RTC
    // timer wake at the loop's own period costs one exit instead of ten. The
    // touch controller's INT line is armed for a GPIO wake in port_touch, so a
    // press still ends the sleep at once.
    // A hold, if one is armed and the cable is gone: one long sleep, the only way
    // the gauge's 1% step can resolve a state whose current is a few mA.
    if (g_deeptest_sec != 0) {
      const uint32_t sec = g_deeptest_sec;
      g_deeptest_sec = 0;
      power_log_note("deeptest sleep");
      if (sec > 0) esp_sleep_enable_timer_wakeup(static_cast<uint64_t>(sec) * 1000000ULL);
      g_latch.hold_through_deep_sleep();
      esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
      if (g_deeptest_pwr && hgp::board_config().latch_power.key >= 0) {
        char note[64];
        const auto key = static_cast<gpio_num_t>(hgp::board_config().latch_power.key);
        if (hgp::board_config().buttons.record >= 0)
          gpio_wakeup_disable(static_cast<gpio_num_t>(hgp::board_config().buttons.record));
        gpio_wakeup_enable(key, GPIO_INTR_LOW_LEVEL);
        const esp_err_t rc = esp_sleep_enable_gpio_wakeup();
        std::snprintf(note, sizeof note, "entry key=%ld rc=%d", static_cast<long>(gpio_get_level(key)),
                      static_cast<int>(rc));
        power_log_note(note);
        g_deeptest_pwr = false;
      }
      esp_deep_sleep_start();  // does not return
    }
    if ((g_sleephold_min != 0 || g_deephole_min != 0 || g_holdtest) &&
        g_latch.external_power() == std::optional<bool>(false)) {
      const bool deep = g_deephole_min != 0;
      const bool chain = g_holdtest;
      const uint32_t mins = deep ? g_deephole_min : (g_sleephold_min ? g_sleephold_min : g_deephole_min);
      g_deephole_min = 0;
      g_sleephold_min = 0;
      g_holdtest = false;
      if (deep) {
        power_log_note("deephole begin");
        esp_sleep_enable_timer_wakeup(static_cast<uint64_t>(mins) * 60ULL * 1000000ULL);
        arm_deep_hold_marker(mins);
        g_latch.hold_through_deep_sleep();
        esp_deep_sleep_start();  // does not return
      }
      power_log_note("sleephold begin");
      esp_sleep_enable_timer_wakeup(static_cast<uint64_t>(mins) * 60ULL * 1000000ULL);
      {
        const int64_t began_us = esp_timer_get_time();
        esp_light_sleep_start();
        const uint64_t slept_us = static_cast<uint64_t>(esp_timer_get_time() - began_us);
        g_manual_sleep_us += slept_us;
        hgp::EspSystem::note_light_sleep_exit(static_cast<uint32_t>(slept_us / 1000));
      }
      power_log_note("sleephold end");
      if (chain) {
        // Second half of `holdtest`: the same minutes in deep sleep. The marker
        // outlives the reset, so the boot after it closes the measurement.
        power_log_note("deephole begin");
        esp_sleep_enable_timer_wakeup(static_cast<uint64_t>(mins) * 60ULL * 1000000ULL);
        arm_deep_hold_marker(mins);
        g_latch.hold_through_deep_sleep();
        esp_deep_sleep_start();  // does not return
      }
    }
    if (g_ab_on) {
      const int phase = static_cast<int>(((g_system.now_ms() - g_ab_start_ms) / 900000u) % 2u);
      if (phase != g_ab_phase) {
        g_ab_phase = phase;
        if (phase == 1) g_codec_speaker.force_power_down();
        else g_codec_speaker.power_up();
      }
    }
    const bool deep_idle =
#if defined(HG_BENCH_SLEEP_ON_CABLE)
        wait_ms == kIdleWaitMs;  // bench: prove the sleep path without the cell
#else
        wait_ms == kIdleWaitMs && g_latch.external_power() == std::optional<bool>(false);
#endif
    bool got = false;
    if (deep_idle) {
      // PWR is the only key that can wake a deep sleep: BOOT is GPIO0, the strap
      // pin, and a wake with it held comes up in the ROM's download mode. The face
      // already reads ASLEEP, and the panel rail is down by the time this runs.
      const auto& board_pins = hgp::board_config();
      const uint32_t pending_notes = g_runtime.status(g_system.now_ms()).pending;
      if (g_deep_idle_ms != 0 && !g_deep_spurious && g_ui.idle() &&
          board_pins.latch_power.key >= 0 && pending_notes == 0 &&
          g_latch.external_power() == std::optional<bool>(false) &&
          g_system.now_ms() - last_touch_ms >= g_deep_idle_ms) {
        const auto key = static_cast<gpio_num_t>(board_pins.latch_power.key);
        // Two ways a rest goes wrong at entry, and both cost a boot a minute:
        // a pad that already reads low (its wake fires at once, and the board
        // reboot ten minutes later is the loop Jake watched on the bench), and
        // a doze timer our disable failed to clear. Neither may be entered;
        // both are logged, and the idle clock restarts so the next attempt is a
        // full period away, never a fast cycle.
        if (gpio_get_level(key) == 0) {
          power_log_note("deep skip: pwr pad low");
          last_touch_ms = g_system.now_ms();
        } else if ((esp_sleep_get_wakeup_causes() & (1u << ESP_SLEEP_WAKEUP_TIMER)) != 0) {
          power_log_note("deep skip: timer still armed");
          last_touch_ms = g_system.now_ms();
        } else {
        // Only PWR may wake this. Start-up arms both keys for the polled light
        // sleep, and on this chip that arm reaches deep sleep too; BOOT is GPIO0,
        // whose pull-up is a digital one, so it floats low the moment that domain
        // drops and the wake fires at entry. That was the ten-minute cycle: mask=1,
        // cause 7, panel and radio up every time. ext0 and ext1 cannot help here -
        // the GPIO trigger is already taken, so they log a conflict and do nothing.
        // The light doze above armed a timer wake, and that arm outlives the sleep
        // it was meant for: deep sleep inherited it and came back every three
        // minutes (39 boots in one night, every one wake=4). Deep rest is meant to
        // end on the key alone.
        esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
        if (board_pins.buttons.record >= 0)
          gpio_wakeup_disable(static_cast<gpio_num_t>(board_pins.buttons.record));
        gpio_wakeup_enable(key, GPIO_INTR_LOW_LEVEL);
        g_latch.hold_through_deep_sleep();
        // Bit 4 set here means a timer survived into the rest and will pull it back
        // out; bit 7 alone is the key, which is the only thing that should.
        char armed[48];
        std::snprintf(armed, sizeof armed, "deep sources=%02x",
                      static_cast<unsigned>(esp_sleep_get_wakeup_causes()));
        power_log_note(armed);
        esp_deep_sleep_start();  // does not return; the next boot is the wake
        }
      }
      esp_sleep_enable_timer_wakeup(static_cast<uint64_t>(kIdleWaitMs) * 1000);
      const int64_t began_us = esp_timer_get_time();
      esp_light_sleep_start();
      const uint64_t slept_us = static_cast<uint64_t>(esp_timer_get_time() - began_us);
      g_manual_sleep_us += slept_us;
      hgp::EspSystem::note_light_sleep_exit(static_cast<uint32_t>(slept_us / 1000));
      // Give the USB-JTAG flag a moment before the next pass decides to sleep again.
      // This board has no charging pin (LatchPower reports level -1), so
      // external_power() is ONLY usb_serial_jtag_is_connected() - and that reads
      // false while the chip is asleep. Without this settle the device convinced
      // itself it was on the cell for as long as the cable was plugged in (the log
      // showed usb=0 straight through a 22% -> 53% charge), which is also why the
      // console only appeared on some plug-ins.
      vTaskDelay(pdMS_TO_TICKS(150));
      got = hgp::events::receive(ev, 0);
    } else {
      got = hgp::events::receive(ev, pdMS_TO_TICKS(wait_ms));
    }
    if (got) {
      // A bench `idle now` is spent by the first event: the wake that follows is
      // the one a person would get.
      g_force_idle = false;
      const bool was_asleep = g_ui.idle();
      do {
        // Only a finger ends idle. A console line is somebody at a bench too,
        // but counting it would mean a script polling `ui` keeps the panel powered
        // forever, and the console's own way out is `epd idle off`.
        const bool person = ev.type == hgp::EventType::KeyEdge || ev.type == hgp::EventType::Key;
        dispatch(ev);
        hgp::events::release(ev);
        if (person) {
          last_touch_ms = g_system.now_ms();
          g_deep_spurious = false;  // a finger is present: trust the deep rest again
          g_key_while_idle = true;
          // The press that ended the sleep is the wake, not a command. Jake's
          // gesture: one press brings it back, the next one records - and the
          // panel's full refresh (~2.1 s) is exactly the time the codec needs to
          // reopen behind it (measured 1.96 s to the first microphone frame).
          // Without this the wake press also started a recording on a cold mic.
          if (was_asleep) g_swallow_press = true;
        }
      } while (hgp::events::receive(ev, 0));
    }
    // A finger arriving while the I2S channels are released for sleep: sound
    // first, then the wake. poll_keys() below can start a recording on this very
    // pass, and the microphone reads a channel that is disabled until this runs.
    if (g_key_while_idle) restore_codec_for_press();
    const uint32_t now = g_system.now_ms();
    // The supply changed: plugging or unplugging the cable moves the PWR sense
    // line, and that edge is not a finger. Lock the keys and say so.
    if (const auto cable = g_latch.external_power(); cable.has_value()) {
      if (power_known && *cable != power_cable) {
        ESP_LOGW(TAG, "power source: %s; keys locked for %u ms", *cable ? "cable" : "battery",
                 static_cast<unsigned>(kKeyLockMs));
        lock_keys(now);
        // Light sleep follows the supply, now and at boot: plugged in keeps the
        // USB port enumerated so a flash is not a race with the sleep timer.
        apply_power_management(*cable);
      }
      power_known = true;
      power_cable = *cable;
    }
    // The pad is the supply on a battery board: keep it driven high. Cheap, and
    // it only logs when the level was lost.
    g_latch.hold();
    g_radio.tick(now);  // the Bluetooth window: up inside it, off at rest
    poll_network(now);
    g_runtime.tick(now, g_link == Link::Up);
    if (g_swallow_press)
      g_swallow_press = false;  // the wake press: the panel is redrawing anyway
    else
      poll_keys(now);
    // What the audio path is doing, one owner: the demand is built from what the
    // loop knows, and the machine answers with the actions to apply and the rail
    // transition the glass and the runtime follow. The idle timeout stays here - a
    // person has stopped reading the screen - and is passed as `asked`.
    hgn::PathDemand demand;
    demand.capturing = g_runtime.recording();
    demand.playing = g_codec_speaker.busy();
    demand.key_down = key_down_now();
    demand.busy = g_runtime.busy(now);
    // A bench `idle now` has to reach the battery's rest path, and may_rest()
    // refuses to rest on a cable - that guard is what keeps a bench from closing
    // the codec under the console.
    const bool rest_bench = g_force_idle || g_force_idle_latched;
    demand.on_cable = power_cable && !rest_bench;
    demand.asked = (rest_bench || (!power_cable && now - last_touch_ms > kIdleEnterMs)) &&
                   !g_runtime.busy(now);
    if (demand.asked && !g_audio.idle())
      ESP_LOGI(TAG, "idle after %u s: panel rail down, a key wakes it",
               static_cast<unsigned>((now - last_touch_ms) / 1000));
    // The probe: alternate the rest behaviour every N minutes. B leaves the codec
    // powered at rest, which is the board's shipped behaviour before the idle
    // closure existed; A is what ships now. The difference between the two slopes
    // is the codec's cost, measured on one cell at one voltage.
    if (g_probe_on) {
      if (g_probe_t0 == 0) g_probe_t0 = now;
      const uint32_t span = g_probe_min * 60000;
      const int phase = static_cast<int>((now - g_probe_t0) / span) % 2;
      if (phase != g_probe_phase) {
        g_probe_phase = phase;
        hgn::PathCaps p = g_base_caps;
        p.codec_shared = phase == 1;
        g_audio.set_caps(p);
        // Not a wake() call (that is the machine's private transition): withhold
        // the rest request for this pass and let update() bring the codec up. From
        // then on sleep() leaves it powered, which is the state being measured.
        if (phase == 1) demand.asked = false;
        power_log_note(phase == 1 ? "probe B: codec left up at rest" : "probe A: codec closed at rest");
      }
    }
    g_last_demand = demand;
    const bool was_idle = g_audio.idle();
    apply_actions(g_audio.update(demand));
    if (was_idle && !g_audio.idle()) {
      ESP_LOGI(TAG, "idle left: %s", g_key_while_idle ? "a key" : "work");
    }
    if (!g_audio.idle()) g_rest_since_ms = 0;
    else if (g_rest_since_ms == 0) g_rest_since_ms = now;
    g_key_while_idle = false;
    // The screens' heartbeat: the recording counter, the playback position and
    // the panel's own redraw request. Nothing here runs on a timer of its own.
    g_ui.tick(now);
    // The battery bench: one status line a minute on the card. A run on the cell
    // cannot be watched over the console - the cable is what disables light sleep
    // and what keeps the port alive - so the device keeps its own record and the
    // person reads it back with `powerlog` when it is plugged in again.
    // What brought this boot up: 4 is the idle timer, 7 a key, 0 a plain reset.
    // Without it a morning log cannot say whether a night was one sleep or fifty.
    static bool wake_noted = false;
    if (!wake_noted) {
      wake_noted = true;
      char woke[40];
      std::snprintf(woke, sizeof woke, "boot wake=%d",
                    static_cast<int>(esp_sleep_get_wakeup_cause()));
      power_log_note(woke);
    }
    static uint32_t next_power_log = 0;
    // Ten minutes in the field: a row a minute is 1440 card writes and status
    // builds a day for a device that is meant to last one. A bench or a probe run
    // puts it back to a minute, which is what a two-hour slope needs.
    const uint32_t log_every = (g_probe_on || g_bench_log) ? 60000 : g_power_log_ms;
    if (next_power_log == 0) next_power_log = now + log_every;
    if (static_cast<int32_t>(now - next_power_log) >= 0) {
      next_power_log = now + log_every;
      if (FILE* f = std::fopen("/sdcard/hg-power.log", "a")) {
        const std::string st = g_runtime.console("status");
        const bool usb = g_latch.external_power().value_or(false);
        // The counters that answer "does it actually sleep": total asleep since
        // boot, and since the first line the shortest and longest stretch it
        // managed plus what woke it. A one-second wake leaves shortest_ms at
        // ~1000 and w_timer climbing every minute; a fixed idle picture has
        // shortest_ms above the loop's own period and w_timer matching it.
        static bool begun = false;
        if (!begun) { hgp::EspSystem::reset_light_sleep_exits(); begun = true; }
        const auto mix = hgp::EspSystem::light_sleep_wakes();
        const unsigned long long manual_ms = static_cast<unsigned long long>(g_manual_sleep_us / 1000);
        g_manual_sleep_us = 0;
        // The audio path is the largest switchable load on this board, so the row
        // says where it stands. Without it, two runs that disagreed about the idle
        // drain by 20 mA could not be told apart after the fact.
        const char* path = g_audio.idle() ? "idle" : (g_audio.awake() ? "awake" : "asleep");
        std::fprintf(f,
                     "%lu t=%lld usb=%d phase=%c audio=%s codec=%s rest=%lu msleep=%llu slept=%lu asleep=%lu "
                     "shortest=%lu longest=%lu w_timer=%lu w_gpio=%lu ab=%d %s\n",
                     static_cast<unsigned long>(now / 1000),
                     static_cast<long long>(std::time(nullptr)), usb ? 1 : 0,
                     g_probe_on ? (g_probe_phase == 1 ? 'B' : 'A') : '-', path,
                     g_audio.codec_closed() ? "closed" : "open",
                     static_cast<unsigned long>(g_audio.idle() && g_rest_since_ms ? (now - g_rest_since_ms) / 1000 : 0),
                     manual_ms,
                     static_cast<unsigned long>(hgp::EspSystem::slept_ms_total()),
                     static_cast<unsigned long>(mix.asleep_ms), static_cast<unsigned long>(mix.shortest_ms),
                     static_cast<unsigned long>(mix.longest_ms), static_cast<unsigned long>(mix.timer),
                     static_cast<unsigned long>(mix.gpio), g_ab_phase, st.c_str());
        std::fclose(f);
      }
    }
  }
}
