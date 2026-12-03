// See runtime.hpp.
#include "port.hpp"  // first: pulls in FreeRTOS.h ahead of task.h/queue.h
#include "notes_app/runtime.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <vector>

#include "battery_curve.hpp"
#include "device_config.hpp"
#include "esp_app_desc.h"
#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/task.h"
#include "hg/crypto.hpp"
#include "hg/protocol.hpp"
#include "notes/sd_mount.hpp"
#include "notes_app/battery_facts.hpp"
#include "notes_app/ui_keys.hpp"

namespace hgn {
namespace {

// The card's mount owner, spelled short: this module is its only user here.
namespace sd_mount = hgp::sd_mount;

const char* TAG = "hg.notes";

// How often the card is scanned for the counts, and how often a mount is
// retried while no card answers.
constexpr uint32_t kScanMs = 5000;
constexpr uint32_t kIdleScanMs = 30000;  // nothing queued: a resting card is not walked every 5 s
// A card that is missing is retried quickly for the first minute (a card that
// answers a moment after power-on is found before a recording is asked for),
// then on the slow clock that suits a device with no card at all.
constexpr uint32_t kSdRetryMs = 30000;
constexpr uint32_t kSdRetryFastMs = 5000;
constexpr uint8_t kSdFastProbes = 12;
// The retention rule's own clocks, as on the Hermes build.
constexpr uint32_t kRetentionMs = 300000;
// No byte of an upload for this long is a dead attempt, not a slow one: the socket
// timeout is 5 s, so a live transfer always shows movement well inside it.
constexpr uint32_t kSyncStallMs = 20000;
// Three failed attempts of the same note inside one window is enough radio for
// a note that is not landing. The retry then parks for a quarter hour: the
// window can close under it, and a hub that comes back is found on the next
// one. The drain loop of 2026-12-03 re-sent a 22 MB note every ~36 s for hours
// because every attempt kept the window's floor moving.
constexpr uint32_t kSyncParkMs = 900000;
constexpr uint8_t kSyncParkFails = 3;
constexpr uint32_t kRetentionLowMs = 60000;
constexpr uint32_t kBatteryMs = 30000;
// While the UI is idle the same two jobs run every five minutes instead: a card
// walk and a battery ADC read are a wake-up each, and nobody is looking.
constexpr uint32_t kIdleLongMs = 300000;
// A recording re-reads the card's free space on the counter's own cadence (the
// glass repaints at 30 s): one number, one clock, and no second timer for it.
constexpr uint32_t kSpaceCheckMs = 30000;
// How long a Wi-Fi window stays open unless it finishes early (plan section 4:
// boot with work, a note just recorded, `Sync now`, an unset clock).
constexpr uint32_t kWindowMs = 120000;
// How often a closed window comes back while there is still work for it. Fifteen
// minutes keeps the duty cycle honest (two minutes up, a quarter hour down)
// without leaving a note on the card until the next reboot.
constexpr uint32_t kNetRetryMs = 900000;
// With notes waiting, the down half of the duty cycle is a minute, not fifteen:
// ten notes sat pending for a quarter of an hour while a person watched the queue
// (Jake, 2026-11-24). A minute still leaves the radio off most of the time.
constexpr uint32_t kNetRetryBusyMs = 60000;
// 2020-01-01: an earlier system clock means no clock has been set yet.
constexpr int64_t kMinPlausibleUnix = 1577836800;
constexpr const char* kLowSpaceError = "SD almost full, no synced notes to delete";
constexpr const char* kSeqKey = "note_seq";
constexpr const char* kNotesUrlKey = "notes_url";
constexpr uint16_t kDefaultNotesPort = 8766;
// The card job's worker (t_0070a731). 6 KB is the wipe's own walk (a directory
// scan, std::vector/std::string, and the FAT VFS's opendir/remove paths) with
// room to spare; priority 3 keeps it above the console's own reads and below the
// recorder's writer, so a key or a console line still lands within its 10 s
// window while a 90 s wipe runs.
constexpr uint32_t kCardJobStack = 6144;
constexpr UBaseType_t kCardJobPriority = 3;

uint32_t now_ms() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); }

bool clock_ok() { return std::time(nullptr) >= static_cast<time_t>(kMinPlausibleUnix); }

std::string trim(std::string_view text) {
  size_t b = 0, e = text.size();
  while (b < e && (text[b] == ' ' || text[b] == '\t')) ++b;
  while (e > b && (text[e - 1] == ' ' || text[e - 1] == '\t')) --e;
  return std::string(text.substr(b, e - b));
}

// The card as the Bluetooth transfer reads it (notes_ble.hpp): pending/ notes
// only, and a note moves to sent/ only when the phone says Hermes took it.
class CardBleSource final : public notes::BleSource {
 public:
  CardBleSource(notes::Store& store, std::function<bool()> card_ready)
      : store_(store), card_ready_(std::move(card_ready)) {}
  ~CardBleSource() override { close(); }

  bool ready() const override { return card_ready_(); }

  std::vector<notes::BleNote> pending() override {
    std::vector<notes::BleNote> out;
    if (!ready()) return out;
    for (const auto& id : store_.pending_ids()) {
      notes::Meta meta;
      if (!store_.read_meta(id, meta)) continue;
      out.push_back({meta.note_id, meta.bytes, meta.duration_s, meta.sha256, meta.recorded_at});
    }
    return out;
  }

  bool open(std::string_view id, notes::BleNote& out) override {
    close();
    if (!ready()) return false;
    notes::NoteState state = notes::NoteState::Pending;
    if (!store_.locate(id, state) || state != notes::NoteState::Pending) return false;
    notes::Meta meta;
    if (!store_.read_meta(id, meta)) return false;
    file_ = std::fopen(store_.audio_path(notes::NoteState::Pending, id).c_str(), "rb");
    if (!file_) return false;
    out = {meta.note_id, meta.bytes, meta.duration_s, meta.sha256, meta.recorded_at};
    return true;
  }

  size_t read(uint8_t* out, size_t max) override { return file_ ? std::fread(out, 1, max, file_) : 0; }

  bool seek(uint32_t offset) override {
    return file_ && std::fseek(file_, static_cast<long>(offset), SEEK_SET) == 0;
  }

  void close() override {
    if (file_) std::fclose(file_);
    file_ = nullptr;
  }

  bool mark_synced(std::string_view id) override {
    notes::NoteState state = notes::NoteState::Pending;
    if (!store_.locate(id, state)) return false;
    if (state == notes::NoteState::Sent) return true;  // a repeated `done`: already home
    if (state != notes::NoteState::Pending) return false;
    if (!store_.move(id, notes::NoteState::Pending, notes::NoteState::Sent)) return false;
    store_.prune_sent();
    return true;
  }

 private:
  notes::Store& store_;
  std::function<bool()> card_ready_;
  FILE* file_ = nullptr;
};

}  // namespace

// ---------------------------------------------------------------------------
// Boot

bool Runtime::begin(const Io& io) {
  io_ = io;
  if (!io_.storage || !io_.config) {
    ESP_LOGE(TAG, "no storage: there is no device identity to upload with");
    return false;
  }
  sd_mount::configure(io_.sd);
  if (!load_identity()) return false;

  // The phone's note sync, when the board has Bluetooth (notes_ble.hpp).
  if (io_.ble && io_.ble->available()) {
    ble_source_ = std::make_unique<CardBleSource>(store_, [this] { return sd_ready_; });
    ble_sync_.begin(ble_source_.get());
    // The control link carries a challenge/response over the device key instead of
    // relying on BLE pairing: an iPhone's Web Bluetooth cannot pair, so a phone
    // would connect and be dropped before it ever saw the gadget (2026-11-24).
    ble_sync_.set_auth([this](const std::string& nonce, const std::string& mac) {
      const std::string want = sign("hg-ble|" + nonce);
      if (want.empty() || want.size() != mac.size()) return false;
      // Constant time: the comparison is a secret and a phone may retry at will.
      unsigned diff = 0;
      for (size_t i = 0; i < want.size(); ++i) diff |= static_cast<unsigned>(want[i] ^ mac[i]);
      return diff == 0;
    });
  }
  writer_ready_ = writer_.begin();
  writer_.bind(&capture_);
  if (!writer_ready_) ESP_LOGW(TAG, "no writer task: a recording writes its audio on the app task");

  ensure_sd();
  // Settle the folders a power cut left half-committed, before the counts are
  // read: a folder with no note.json is invisible to the planner but was counted
  // as pending, which is a queue that says "10 to send" and sends nothing.
  if (sd_ready_) {
    const notes::Store::Recover fixed = store_.recover();
    if (fixed.repaired || fixed.dropped)
      ESP_LOGW(TAG, "card recovery: %u note(s) had their metadata rebuilt, %u empty folder(s) dropped",
               static_cast<unsigned>(fixed.repaired), static_cast<unsigned>(fixed.dropped));
  }
  refresh_counts();
  refresh_battery();
  // The radio's standing choice: on by default, and whatever it was last set to
  // survives the power cycle (`set wifi off`, or `wifi off` on the console,
  // stores it). On means the station stays associated, not just long enough to
  // upload: the hub, the phone's page and the clock keep it reachable.
  wifi_stay_ = io_.config->get("wifi").value_or("on") != "off";
  ready_ = true;
  ESP_LOGI(TAG, "runtime ready: device %s, %u pending, %u sent, %u failed, wifi %s",
           device_id_.c_str(), static_cast<unsigned>(pending_), static_cast<unsigned>(sent_),
           static_cast<unsigned>(failed_), wifi_stay_ ? "stays on" : "windows only");

  // A boot with something to do opens the first window itself; an unset clock
  // always does, because every note recorded before it is stamped 1970.
  // A failed note (rejected by the server) is a person's work, not the radio's,
  // so it opens no window.
  if (stay_net()) open_net(now_ms(), Net::Stay);
  else if (pending_ > 0 || !clock_ok()) open_net(now_ms(), clock_ok() ? Net::Boot : Net::Clock);
  return true;
}

bool Runtime::load_identity() {
  auto stored = io_.storage->get("device_key");
  if (stored) {
    if (!hg::crypto::base64_decode(*stored, key_) || key_.size() != 32) key_.clear();
  }
  if (key_.size() != 32) {
    // First boot: the key this device signs with, kept the way the Hermes app
    // keeps it (`device_key`, base64, generated once).
    key_.assign(32, 0);
    esp_fill_random(key_.data(), key_.size());
    if (!io_.storage->set("device_key", hg::crypto::base64_encode(key_.data(), key_.size())))
      ESP_LOGW(TAG, "the device key was not stored: every boot makes a new one");
  }
  device_id_ = hg::proto::device_id_for_key(key_.data(), key_.size());
  token_ = io_.storage->get("token").value_or("");
  device_name_ = io_.storage->get("name").value_or(CONFIG_HG_DEFAULT_NAME);
  return true;
}

// ---------------------------------------------------------------------------
// Power

void Runtime::refresh_battery() {
  if (!io_.power) {
    battery_pct_ = -1;
    return;
  }
  const auto status = io_.power->read();
  if (!status) {
    battery_pct_ = -1;
    return;
  }
  if (status->charging) {
    charging_ = *status->charging;
    charging_known_ = true;
  } else {
    charging_known_ = false;  // this board brings no charge signal out to a pin
  }
  external_ = status->external_power.value_or(false);
  if (status->battery_mv) battery_mv_ = *status->battery_mv;
  // One conversion, shared with the band (notes_app/battery_facts.hpp): the
  // console and the glass cannot disagree about the level.
  battery_pct_ = hgp::battery_percent(*status, io_.battery_curve);
}

void Runtime::shutdown() {
  const uint32_t now = now_ms();
  ESP_LOGW(TAG, "power off asked: flushing the card, closing the radio, dropping the latch");
  // A wipe or a format owns the card right now: ask it to stop and give it a
  // moment before the mount is released under it. The hardware latch cuts the
  // rail at 2.5 s whatever this decides, so the wait is short on purpose, and a
  // format (one esp_vfs_fat_sdcard_format call) cannot be interrupted at all -
  // it is reported rather than hidden (t_0070a731).
  if (card_job_running_.load()) {
    card_job_cancel_.store(true);
    for (int i = 0; i < 24 && card_job_running_.load(); ++i) vTaskDelay(pdMS_TO_TICKS(50));
    ESP_LOGW(TAG, "power off with the card job %s", card_job_running_.load() ? "still running" : "stopped");
  }
  // A recording becomes a note here: its note.json is the commit, and a partial
  // one that never reached it is the only thing that may be lost.
  if (mode_ == Mode::Recording) finish_note(now, "power off");
  // An upload in flight stays pending/: cancelled now, resent from the top on
  // the next boot, which is what the queue's idempotency key is for.
  if (mode_ == Mode::Syncing) uploader_.cancel();
  mode_ = Mode::Idle;
  pending_record_ = false;
  close_net(now);
  if (io_.wifi && io_.wifi->setup_open()) io_.wifi->stop_setup();
  if (io_.wifi && io_.wifi->radio_running()) io_.wifi->radio_off();
  // Nothing holds the card now: the writer drained in finish_note, the files
  // are closed, the uploader let go of its handle.
  if (sd_ready_ || sd_mount::mounted()) sd_mount::release();
  sd_ready_ = false;
  ready_ = false;

  // On USB the latch is not what feeds the board: `LatchPower::power_off()`
  // writes the pin and returns true, and on this board the card sits on the
  // latched rail, so dropping it there kills the card and leaves the device
  // running without storage. A shutdown with external power therefore flushes
  // and reports, and the latch stays up (a person unplugs it).
  const bool external = io_.power && io_.power->external_power().value_or(false);
  if (external) ESP_LOGW(TAG, "external power: the latch is not the supply, so the board stays on");
  if (!io_.power || external || !io_.power->power_off()) {
    // "Power off" has to mean off. On USB the latch cannot cut the supply, and
    // this used to remount the card and keep running: a device on a shelf with
    // its screen blanked but its cell draining. Deep sleep is the honest off
    // (~10 uA) and the power key is what wakes it, into a normal boot.
    if (io_.sleep_now != nullptr) {
      ESP_LOGW(TAG, "power off: the supply cannot be cut here, sleeping until the power key");
      io_.sleep_now();
      return;  // not reached: deep sleep does not come back
    }
    ESP_LOGW(TAG, "no sleep source on this port: the board stays up");
  }
}

// ---------------------------------------------------------------------------
// Network windows

void Runtime::open_net(uint32_t now, Net why) {
  // A person asking, or a fresh recording, means "now": the note in backoff is
  // not the queue's turn to wait. Without this a 5-minute retry outlived the
  // window that caused it and `notes sync` opened a window that uploaded nothing
  // (bench, 2026-11-24).
  if (why == Net::Manual || why == Net::Note) {
    retry_waiting_ = false;
    retry_at_ms_ = 0;
    attempt_ = 0;
  }
  const uint32_t until = now + kWindowMs;
  if (net_ == Net::Closed || static_cast<int32_t>(until - net_until_ms_) > 0) net_until_ms_ = until;
  net_ = why;
  net_was_up_ = false;
  ESP_LOGI(TAG, "Wi-Fi window open (%s) for %u s", net_reason(),
           static_cast<unsigned>((net_until_ms_ - now) / 1000));
}

bool Runtime::net_open(uint32_t now) const {
  // Nothing keeps the station up once shutdown has begun: shutdown() calls this
  // path after it dropped the radio, and `ready_` is the door that stays shut.
  if (!ready_) return false;
  // A phone's setup page holds the station up whatever the window is doing: it
  // is the only way to give the device a network when none is saved, and it has
  // its own deadline in the port.
  if (setup_window()) return true;
  // The standing choice: associate and stay associated, with no window to close
  // - on external power only (stay_net()).
  if (stay_net()) return true;
  if (net_ == Net::Closed) return false;
  return static_cast<int32_t>(net_until_ms_ - now) > 0;
}

void Runtime::close_net(uint32_t now) {
  if (net_ == Net::Closed) return;
  ESP_LOGI(TAG, "Wi-Fi window closed (%s): %u pending, clock %s", net_reason(),
           static_cast<unsigned>(pending_), clock_ok() ? "set" : "not set");
  net_ = Net::Closed;
  net_until_ms_ = 0;
  net_was_up_ = false;
  // A new window gets a fresh strike budget: three failed attempts is enough
  // radio for one window's note, not a property of the note itself.
  sync_fails_ = 0;
  // The retry clock starts from the close, not from the boot: that is the duty
  // cycle's down half.
  next_net_retry_ms_ = now + (pending_ > 0 ? kNetRetryBusyMs : kNetRetryMs);
  // The bar belongs to the window: a closed window has no batch to draw.
  if (batch_running_) {
    batch_running_ = false;
    notify_upload();
  }
}

const char* Runtime::net_reason() const {
  switch (net_) {
    case Net::Boot: return "boot";
    case Net::Note: return "note saved";
    case Net::Manual: return "asked";
    case Net::Clock: return "clock unset";
    case Net::Retry: return "retry";
    case Net::Stay: return "always on";
    case Net::Closed: break;
  }
  return "closed";
}

void Runtime::set_wifi_stay(bool on) {
  const uint32_t now = now_ms();
  wifi_stay_ = on;
  if (io_.config && io_.config->get("wifi").value_or("on") != (on ? "on" : "off"))
    io_.config->set("wifi", on ? "on" : "off");
  if (on) {
    // Associated from this pass on, and kept there while the board is plugged in
    // (step_window never closes it). On the cell the choice is remembered and
    // applies when the cable is back: an association held on battery is the
    // load that empties it (stay_net()).
    if (net_ == Net::Closed && stay_net()) open_net(now, Net::Stay);
  } else {
    // Back to the duty cycle: with nothing left to do the window closes now,
    // otherwise it finishes its work and closes on its own clock.
    ESP_LOGI(TAG, "Wi-Fi: stays on no more; windows only from here");
    if (net_ != Net::Closed && mode_ == Mode::Idle && pending_ == 0) close_net(now);
  }
  notify_ui();
}

void Runtime::sync_now(uint32_t now) {
  open_net(now, Net::Manual);
  retry_waiting_ = false;
  retry_at_ms_ = 0;
}

bool Runtime::setup_window() const { return io_.wifi && io_.wifi->setup_open(); }

// ---------------------------------------------------------------------------
// The pass

void Runtime::tick(uint32_t now, bool wifi_link) {
  if (!ready_) return;
  const uint32_t dt = last_tick_ms_ ? now - last_tick_ms_ : 0;
  last_tick_ms_ = now;
  if (net_open(now)) radio_ms_ += dt;
  if (wifi_link) net_was_up_ = true;

  // A wipe or a format owns the card (t_0070a731): the counts scan, the
  // retention pass, the Bluetooth source and the upload planner all touch the
  // volume the worker is inside, so this pass only keeps the radio's own clock.
  if (mode_ == Mode::Wiping || mode_ == Mode::Formatting) {
    step_window(now);
    return;
  }

  // The phone first: a transfer is driven by the commands the link queued.
  step_ble(now);

  if (mode_ == Mode::Recording) {
    // The note's own cap: the byte budget it started with, spent. A capture the
    // card cut short says so (`space_out`) and is committed the same way - the
    // note exists, with the audio it has.
    if (capture_.full()) {
      finish_note(now, capture_.space_out() ? "the card filled" : "cap");
      step_window(now);
      return;
    }
    // The card's free space, on the counter's own 30 s cadence: no second timer,
    // and the same clock the glass repaints the counter on. The budget read at
    // the start keeps a note off the reserve by arithmetic; this catches the
    // card that fills for a reason the start could not see, and stops the note
    // cleanly instead of letting the next write fail.
    if (next_space_ms_ == 0) next_space_ms_ = now + kSpaceCheckMs;
    if (static_cast<int32_t>(now - next_space_ms_) >= 0) {
      next_space_ms_ = now + kSpaceCheckMs;
      uint64_t total = 0, free_now = 0;
      if (sd_mount::space(&total, &free_now) && free_now <= notes::kNoteReserveBytes) {
        ESP_LOGW(TAG, "note %s: the card is down to %s free (the reserve is %s): stopping it and keeping what it holds",
                 meta_.note_id.c_str(), notes::human_bytes(free_now).c_str(),
                 notes::human_bytes(notes::kNoteReserveBytes).c_str());
        finish_note(now, "the card filled");
      }
    }
    // A recording does not defer the window's clock, its close or the retry that
    // follows it (QA D4): only the upload planner waits for the microphone. The
    // station itself already powers down at the deadline through wants_network().
    step_window(now);
    return;
  }
  if (mode_ == Mode::Syncing) {
    step_sync(now);
  }

  if (static_cast<int32_t>(now - next_scan_ms_) >= 0) {
    next_scan_ms_ = now + (idle_ ? kIdleLongMs
                                 : ((pending_ == 0 && failed_ == 0) ? kIdleScanMs : kScanMs));
    refresh_counts();
  }
  if (static_cast<int32_t>(now - next_battery_ms_) >= 0) {
    next_battery_ms_ = now + (idle_ ? kIdleLongMs : kBatteryMs);
    refresh_battery();
  }
  if (static_cast<int32_t>(now - next_retention_ms_) >= 0) run_retention(now, false);

  // A tap that waited for this upload fires before the planner takes the next
  // note: a person who asked to record is not made to wait for a queue that
  // refills itself.
  if (mode_ == Mode::Idle && pending_record_) {
    pending_record_ = false;
    start_note(now);
  }
  if (mode_ == Mode::Idle) begin_sync(now);
  step_window(now);
}

void Runtime::step_window(uint32_t now) {
  // The standing choice has no deadline: keep the window open with a fresh one,
  // so nothing below (or the port) treats it as expired.
  if (stay_net() && ready_ && net_ != Net::Closed) {
    net_until_ms_ = now + kWindowMs;
    return;
  }
  // Unplugged with nothing to send: the association was for the hub, and it is
  // now the biggest load on the cell. Close it; the duty cycle brings it back
  // when a note needs it.
  if (net_ == Net::Stay && !stay_net() && mode_ == Mode::Idle && pending_ == 0 && clock_ok()) {
    close_net(now);
  }
  // A transfer in flight keeps its window: closing the station under the
  // uploader would waste the bytes it has already sent (`step_sync` above may
  // have left the mode Syncing).
  if (mode_ == Mode::Syncing && net_ != Net::Closed) {
    const uint32_t floor = now + 30000;
    if (static_cast<int32_t>(floor - net_until_ms_) > 0) net_until_ms_ = floor;
  }
  // The window closes as soon as there is nothing left for it to do, or when
  // its deadline passes; the retry clock then brings it back if work remains.
  if (net_ != Net::Closed && !setup_window()) {
    const bool done = net_was_up_ && clock_ok() && pending_ == 0 && mode_ == Mode::Idle &&
                      !ble_sync_.progress().active;
    if (done || static_cast<int32_t>(now - net_until_ms_) >= 0) close_net(now);
  }
  if (net_ == Net::Closed && static_cast<int32_t>(now - next_net_retry_ms_) >= 0 &&
      (pending_ > 0 || !clock_ok())) {
    open_net(now, Net::Retry);
  }
}

void Runtime::notify_ui() {
  if (ui_.changed) ui_.changed();
}

void Runtime::notify_upload() {
  if (ui_.upload) ui_.upload(batch_running_, batch_done_, batch_total_);
}

void Runtime::on_mic(const int16_t* samples, size_t count) {
  if (mode_ != Mode::Recording || samples == nullptr || count == 0) return;
  // Record first frame timestamp for latency measurement, once per recording
  if (first_frame_us_ == 0) {
    first_frame_us_ = esp_timer_get_time();
    if (key_press_us_ > 0) {
      const int64_t delta_ms = (first_frame_us_ - key_press_us_) / 1000;
      ESP_LOGI(TAG, "latency: key press %lld us, first frame %lld us, delta %lld ms",
               (long long)key_press_us_, (long long)first_frame_us_, (long long)delta_ms);
    }
  }
  if (writer_ready_) writer_.push(samples, count);
  else capture_.feed(samples, count);
}

void Runtime::on_clock_synced() {
  if (io_.time) io_.time->on_synced();
  ESP_LOGI(TAG, "clock synced");
  // Home draws the clock's state: it has to hear that it moved.
  notify_ui();
}

// ---------------------------------------------------------------------------
// Recording

const char* Runtime::busy_reason() const {
  switch (mode_) {
    case Mode::Recording: return "BUSY RECORDING";
    case Mode::Syncing: return "BUSY UPLOADING";
    case Mode::Wiping: return "BUSY WIPING";
    case Mode::Formatting: return "BUSY FORMATTING";
    case Mode::Idle: break;
  }
  return nullptr;
}

// ---------------------------------------------------------------------------
// The card's two jobs
//
// Both used to run inside the key's effect, on the app task: a measured wipe of
// 114 note folders took ~90 s (four remove/rmdir a note on this card's 1-bit SD
// link) and a 64 GB format 22.8 s, and for the whole of either the glass kept the
// confirm frame and every console command answered `@error device busy` (the
// console waits 10 s for the app task's reply). The work is now a worker task:
// the two begin_* calls validate, start it and return in milliseconds, and the
// screens poll card_job() for the counts and take_card_job_result() for the end
// (t_0070a731).

Runtime::CardJob Runtime::card_job() const {
  CardJob job;
  job.active = card_job_running_.load();
  job.format = card_job_format_.load();
  job.done = card_job_done_.load();
  job.total = card_job_total_.load();
  return job;
}

bool Runtime::take_card_job_result(bool* ok, std::string* error) {
  if (!card_job_finished_.load(std::memory_order_acquire)) return false;
  card_job_finished_.store(false);
  const bool good = card_job_ok_.load();
  const bool format = card_job_format_.load();
  if (ok) *ok = good;
  if (error) *error = card_job_error_;
  if (format) {
    // sd_mount::format recycles its own mount when it fails: let the next
    // ensure() rebuild it rather than trusting the flag.
    sd_ready_ = good;
    if (!good) {
      sd_probe_ms_ = 0;
      sd_probes_ = 0;
      sd_error_ = card_job_error_[0] != '\0' ? card_job_error_ : "format failed";
    } else {
      sd_error_.clear();
    }
  }
  if (mode_ == Mode::Wiping || mode_ == Mode::Formatting) mode_ = Mode::Idle;
  // The screens re-read the card for the frame that follows; this only keeps the
  // console's own numbers right, and it publishes nothing: the Home frame the
  // screens owe is the only one the panel should take.
  refresh_counts(false);
  return true;
}

bool Runtime::start_card_job(bool format, std::string* error) {
  card_job_cancel_.store(false);
  card_job_finished_.store(false);
  card_job_ok_.store(false);
  card_job_format_.store(format);
  card_job_done_.store(0);
  card_job_total_.store(0);
  card_job_error_[0] = '\0';
  card_job_running_.store(true);
  if (xTaskCreate(&Runtime::card_job_task, "hg-card-job", kCardJobStack, this, kCardJobPriority, nullptr) != pdPASS) {
    card_job_running_.store(false);
    if (error) *error = "no memory for the card job";
    return false;
  }
  return true;
}

void Runtime::card_job_task(void* arg) { static_cast<Runtime*>(arg)->run_card_job(false); }

void Runtime::run_card_job(bool /*format*/) {
  // The flag is read here, not passed: card_job_task is a plain task entry and
  // the job on the runtime is the only one, so the caller's parameter is the
  // task's own and the value that matters is the one start_card_job stored.
  const bool format = card_job_format_.load();
  bool ok = false;
  if (format) {
    std::string reason;
    const uint32_t started = now_ms();
    ok = sd_mount::format(&reason);
    const uint32_t spent = now_ms() - started;
    if (!ok) {
      std::snprintf(card_job_error_, sizeof card_job_error_, "%s", reason.empty() ? "format failed" : reason.c_str());
      ESP_LOGW(TAG, "the card format failed after %u ms: %s", static_cast<unsigned>(spent), card_job_error_);
    } else if (!store_.ensure()) {
      ok = false;
      std::snprintf(card_job_error_, sizeof card_job_error_, "%s", "the card is not writable");
      ESP_LOGW(TAG, "formatted /sdcard in %u ms, but the note tree could not be made", static_cast<unsigned>(spent));
    } else {
      ESP_LOGI(TAG, "formatted /sdcard in %u ms: every note and the log are gone", static_cast<unsigned>(spent));
    }
  } else {
    // The counts the glass draws, straight from the store's own walk: the total
    // arrives with the first call (every folder is listed before the first
    // removal), then one pair a note. A false answer stops the walk, which is
    // what a shutdown asks for.
    notes::Store::WipeProgress progress = [this](uint32_t done, uint32_t total) {
      card_job_done_.store(done);
      card_job_total_.store(total);
      return !card_job_cancel_.load();
    };
    const uint32_t gone = store_.wipe(progress);
    ok = true;  // a wipe that emptied what it could is not a failure
    ESP_LOGI(TAG, "wiped %u notes from the card (the settings stay)", static_cast<unsigned>(gone));
  }
  card_job_ok_.store(ok);
  card_job_finished_.store(true, std::memory_order_release);
  card_job_running_.store(false, std::memory_order_release);
  vTaskDelete(nullptr);
}

// Every note, and nothing else: the settings are NVS, and the three state folders
// survive, so the store is usable the moment the worker returns. This call only
// checks and starts it.
bool Runtime::begin_wipe(std::string* error) {
  const char* why = busy_reason();
  if (why != nullptr) {
    if (error) *error = why;
    return false;
  }
  if (!ensure_sd()) {
    if (error) *error = sd_error_.empty() ? std::string("no card") : sd_error_;
    return false;
  }
  if (!start_card_job(false, error)) return false;
  mode_ = Mode::Wiping;
  ESP_LOGI(TAG, "wiping every note: the card work runs on its own task (the glass says WIPING)");
  return true;
}

// The volume itself, through sd_mount's own format. The worker re-creates the
// note tree when it succeeds, so Home's number is read from a usable store.
bool Runtime::begin_format(std::string* error) {
  const char* why = busy_reason();
  if (why != nullptr) {
    if (error) *error = why;
    return false;
  }
  if (!start_card_job(true, error)) return false;
  mode_ = Mode::Formatting;
  ESP_LOGI(TAG, "formatting the card: the volume work runs on its own task (the glass says FORMATTING)");
  return true;
}

std::string Runtime::on_action(int action) {
  const auto a = static_cast<hgp::notesui::Action>(action);
  const uint32_t now = now_ms();
  switch (a) {
    case hgp::notesui::Action::StartRecording:
      key_press_us_ = esp_timer_get_time();
      start_note(now);
      if (mode_ == Mode::Recording) return "recording " + meta_.note_id;
      return pending_record_ ? std::string("recording queued") : std::string();
    case hgp::notesui::Action::StopKeep: {
      // A tap on the queued face cancels the wait: the glass says RECORDING, so
      // the press must end it, and there is no capture to stop yet.
      if (pending_record_) {
        pending_record_ = false;
        ESP_LOGI(TAG, "queued recording cancelled before it started");
        notify_ui();
        return "queued recording cancelled";
      }
      if (mode_ != Mode::Recording) return {};
      const std::string id = meta_.note_id;
      finish_note(now, "button");
      return stop_error_.empty() ? "stored " + id : std::string();
    }
    case hgp::notesui::Action::Discard:
      if (pending_record_) {
        pending_record_ = false;
        ESP_LOGI(TAG, "queued recording cancelled before it started");
        notify_ui();
        return "queued recording cancelled";
      }
      if (mode_ != Mode::Recording) return {};
      abort_note("button hold");
      return "dropped";
    case hgp::notesui::Action::PowerOff:
      shutdown();
      return "power off";
    case hgp::notesui::Action::WipeNotes: {
      std::string why;
      if (!begin_wipe(&why)) {
        ESP_LOGW(TAG, "wipe refused: %s", why.c_str());
        return {};
      }
      return "wiping every note";
    }
    case hgp::notesui::Action::FormatCard: {
      std::string why;
      if (!begin_format(&why)) {
        ESP_LOGW(TAG, "format refused: %s", why.c_str());
        return {};
      }
      return "formatting the card";
    }
    default:
      return {};
  }
}

void Runtime::start_note(uint32_t now) {
  // Every refusal is logged where it happens, so the console's answer for a
  // BOOT tap that started nothing is never "its reason is above" over an empty
  // log. A quiet return here is what let a tap look like a dead key.
  if (mode_ == Mode::Recording) {
    ESP_LOGW(TAG, "not recording: a recording is already running");
    return;
  }
  if (mode_ == Mode::Wiping || mode_ == Mode::Formatting) {
    // The card is being emptied on the worker task: a capture started now would
    // write into a tree that is being removed under it (t_0070a731).
    ESP_LOGW(TAG, "not recording: the card is being emptied");
    return;
  }
  // A new recording is not the previous stop's story: a refusal below must not
  // answer with the last discard's reason.
  stop_error_.clear();
  stop_discarded_ = false;
  // An upload in flight is not a reason to drop the press. It is a reason not to
  // honour it yet: the microphone's samples reach this task, and this task is
  // inside the uploader's socket writes for seconds at a time - a capture
  // started now stores a fraction of what the microphone delivered (measured:
  // 21 s of a 36 s capture as the app task waited on a 25 KB/s POST). So the tap
  // is kept, drawn on the glass, and started on the pass the upload ends.
  if (mode_ == Mode::Syncing) {
    if (!pending_record_) {
      pending_record_ = true;
      ESP_LOGI(TAG, "recording queued: the upload in flight finishes first");
      notify_ui();
    } else {
      ESP_LOGI(TAG, "recording is already queued for this upload");
    }
    return;
  }
  stop_error_.clear();
  if (!io_.mic) {
    ESP_LOGW(TAG, "not recording: this board brought up no microphone");
    error_ = "No microphone";
    notify_ui();
    return;
  }
  if (!ensure_sd()) {
    ESP_LOGW(TAG, "not recording: %s", sd_error_.empty() ? "no SD card" : sd_error_.c_str());
    error_ = sd_error_.empty() ? "No SD card" : sd_error_;
    notify_ui();
    return;
  }
  run_retention(now, true);
  if (low_space_) {
    ESP_LOGW(TAG, "not recording: %s", kLowSpaceError);
    error_ = kLowSpaceError;
    notify_ui();
    return;
  }

  // The id is resolved against the card: a reboot inside the same second must
  // not reuse a folder.
  const std::string seq = io_.config->get(kSeqKey).value_or("0");
  uint32_t counter = static_cast<uint32_t>(std::strtoul(seq.c_str(), nullptr, 10));
  notes::Meta meta;
  bool created = false;
  std::string error;
  for (int tries = 0; tries < 5 && !created; ++tries) {
    ++counter;
    meta.note_id = notes::make_note_id(device_id_, std::time(nullptr), counter);
    created = capture_.start(store_, meta.note_id, io_.config->note_max_s(), error);
  }
  if (!created) {
    error_ = error.empty() ? "Cannot write to the card" : error;
    ESP_LOGW(TAG, "not recording: %s", error_.c_str());
    sd_ready_ = false;
    sd_mount::release();
    notify_ui();
    return;
  }
  io_.config->set(kSeqKey, std::to_string(counter));

  meta.device_id = device_id_;
  meta.device_name = device_name_;
  meta.firmware = esp_app_get_description()->version;
  meta.created_ms = static_cast<int64_t>(std::time(nullptr)) * 1000;
  meta.recorded_at = notes::iso8601_utc(std::time(nullptr));
  meta.idempotency_key = meta.note_id;
  if (battery_mv_) meta.battery_mv = battery_mv_;
  meta_ = std::move(meta);
  writer_.reset_dropped();
  mode_ = Mode::Recording;
  error_.clear();
  // Latency window: key press -> first frame. Reset the first-frame marker so
  // each recording in a run measures its own delta.
  first_frame_us_ = 0;
  io_.mic->start(notes::kSampleRate);
  // The screens moved to the recording face on the key; the runtime says so too,
  // so a console-started recording (`notes record`) reaches the glass.
  notify_ui();
  // The note's real budget, not the setting: the card may be what limits it, and
  // a log line that says 86400 s while the face says `OF 1:30·2.2G` is the kind
  // of disagreement that costs an afternoon (t_5adbd726's handoff).
  ESP_LOGI(TAG, "recording %s (cap %u s, %s of room)", meta_.note_id.c_str(),
           static_cast<unsigned>(record_cap_s()), notes::human_bytes(record_cap_bytes()).c_str());
}

void Runtime::finish_note(uint32_t now, const char* why) {
  if (mode_ != Mode::Recording) return;
  if (io_.mic) io_.mic->stop();
  mode_ = Mode::Idle;
  next_space_ms_ = 0;
  stop_discarded_ = false;
  // The microphone is stopped, so nothing new is pushed: wait for the writer to
  // have the rest on the card before the file is finished.
  if (writer_ready_ && !writer_.drain(30000))
    ESP_LOGW(TAG, "note %s: the card did not take the rest of the audio in 30 s", meta_.note_id.c_str());
  std::string error;
  const bool capped = capture_.full();
  const bool space_out = capture_.space_out();
  if (!capture_.finish(meta_, error)) {
    if (capture_.discarded()) {
      // A tap that was let go, or a microphone that never delivered: nothing was
      // said and nothing is kept. finish() removed the partial file and the note
      // folder and wrote no note.json, so no row reaches pending/ and the
      // uploader's no-recording sweep never sees this note. Not a card fault:
      // the mount stays, the glass stays on Home, and the log carries the one
      // line saying why nothing was saved.
      ESP_LOGW(TAG, "note %s discarded: no audio", meta_.note_id.c_str());
      stop_error_ = "no audio";
      stop_discarded_ = true;
      error_.clear();
      refresh_counts();
      // Before the counts publish: the screens' Home carries this line on the
      // frame the stop owes, so a discarded tap is explained on the glass rather
      // than by an unchanged READY and a log nobody on the bench reads.
      if (ui_.discarded) ui_.discarded();
      notify_ui();
      return;
    }
    ESP_LOGW(TAG, "note not saved (%s): %s", why, error.c_str());
    stop_error_ = error.empty() ? "the recording was not usable" : error;
    error_ = error;
    sd_ready_ = false;
    sd_mount::release();
    refresh_counts();
    notify_ui();
    return;
  }
  // note.json is the commit: until it lands the note does not exist.
  if (!store_.write_meta(meta_.note_id, meta_, error)) {
    ESP_LOGE(TAG, "note.json not written: %s", error.c_str());
    stop_error_ = "card write failed: " + error;
    store_.discard(notes::NoteState::Pending, meta_.note_id);
    sd_ready_ = false;
    sd_mount::release();
    refresh_counts();
    notify_ui();
    return;
  }
  error_.clear();
  ESP_LOGI(TAG, "note %s stored: %s, %u s%s", meta_.note_id.c_str(), notes::human_bytes(meta_.bytes).c_str(),
           static_cast<unsigned>(meta_.duration_s),
           space_out ? " (the card filled: kept what it holds)"
                     : capped ? " (the note's budget reached: kept what it holds)"
                              : "");
  // A phone in range can take it in the port's short advertising window; a
  // network window can upload it.
  if (io_.ble) io_.ble->note_saved();
  open_net(now, Net::Note);
  if (const uint32_t lost = writer_.dropped_bytes()) {
    ESP_LOGW(TAG, "note %s lost %u bytes of audio: the card could not keep up", meta_.note_id.c_str(),
             static_cast<unsigned>(lost));
    writer_.discard();
  }
  refresh_counts();
}

void Runtime::abort_note(const char* why) {
  if (io_.mic) io_.mic->stop();
  writer_.discard();
  if (capture_.active()) capture_.abort();
  mode_ = Mode::Idle;
  next_space_ms_ = 0;
  ESP_LOGW(TAG, "recording dropped: %s", why);
  notify_ui();
}

// ---------------------------------------------------------------------------
// The queue: one POST at a time, sliced

void Runtime::begin_sync(uint32_t now) {
  if (mode_ != Mode::Idle) return;
  if (!net_open(now) || !clock_ok()) return;
  if (!io_.wifi || io_.wifi->current().empty()) return;  // no association this pass
  if (notes_url().empty()) return;  // no endpoint: nothing to POST to
  if (!ensure_sd()) return;
  if (retry_waiting_ && static_cast<int32_t>(now - retry_at_ms_) < 0) return;
  if (pending_ == 0) return;

  const auto ids = store_.pending_ids();
  // `notes retry` re-arms one terminal note and pins the queue to it. If that
  // note has since been deleted or moved on, drop the pin: a stale pin would
  // skip every other note and stall the queue until a reboot.
  if (!forced_id_.empty()) {
    bool present = false;
    for (const auto& id : ids) present = present || id == forced_id_;
    if (!present) forced_id_.clear();
  }
  for (const auto& id : ids) {
    if (!forced_id_.empty() && id != forced_id_) continue;
    if (id == sync_id_ && retry_waiting_) continue;  // this one is in its backoff
    notes::Meta meta;
    if (!store_.read_meta(id, meta)) continue;
    // A recording that is gone or empty will not come back: the note is
    // terminal, so it moves to failed/ once instead of being rescanned forever.
    const uint64_t audio_bytes = store_.audio_bytes(notes::NoteState::Pending, id);
    if (notes::plan_upload(audio_bytes) != notes::QueueAction::Upload) {
      ESP_LOGW(TAG, "note %s has no recording (%s): moving it to failed/", id.c_str(),
               notes::human_bytes(audio_bytes).c_str());
      store_.move(id, notes::NoteState::Pending, notes::NoteState::Failed);
      refresh_counts();
      continue;
    }
    // A note recorded before the first clock sync carries a 1970 recorded_at.
    // It goes out stamped with the time it is finally sent, written back first
    // so every retry resends the same strings; the id and key never move.
    notes::Meta wire = notes::stamped_for_upload(meta, static_cast<int64_t>(std::time(nullptr)));
    if (wire.recorded_at != meta.recorded_at) {
      ESP_LOGW(TAG, "note %s was recorded at %s, before the clock was set; uploading it as %s", id.c_str(),
               meta.recorded_at.c_str(), wire.recorded_at.c_str());
      std::string error;
      if (!store_.write_meta(id, wire, error))
        ESP_LOGW(TAG, "note %s: cannot record the upload time: %s", id.c_str(), error.c_str());
    }
    // Part progress belongs to one note: a different note starts at part 0.
    if (sync_part_id_ != id) {
      sync_part_id_ = id;
      sync_part_ = 0;
    }
    std::string error;
    if (!uploader_.begin(wire, store_.audio_path(notes::NoteState::Pending, id), notes_url(), std::time(nullptr),
                         token_, [this](std::string_view canonical) { return sign(canonical); }, error,
                         sync_part_)) {
      sync_id_ = id;
      retry_waiting_ = true;
      attempt_ += 1;
      const uint32_t wait_ms = notes::retry_delay_ms(attempt_);
      retry_at_ms_ = now + wait_ms;
      ESP_LOGW(TAG, "cannot upload %s: %s; next try in %u ms", id.c_str(), error.c_str(),
               static_cast<unsigned>(wait_ms));
      continue;
    }
    meta_ = wire;
    sync_id_ = id;
    attempt_ = wire.attempts;
    retry_waiting_ = false;
    // The batch the glass draws: one bar for this window's work, not a note.
    if (!batch_running_) {
      batch_running_ = true;
      batch_done_ = 0;
      batch_total_ = static_cast<uint8_t>(pending_ > 255 ? 255 : pending_);
      notify_upload();
    }
    mode_ = Mode::Syncing;
    sync_seen_sent_ = uploader_.sent();
    sync_progress_at_ = now;
    ESP_LOGI(TAG, "uploading %s (%s)", id.c_str(), notes::human_bytes(meta_.bytes).c_str());
    return;
  }
}

void Runtime::step_sync(uint32_t now) {
  notes::Uploader::Step step = uploader_.step();
  if (step == notes::Uploader::Step::Running) {
    // A transfer that stops moving must not hold the note, the network window or
    // the whole device. It did: 21 MB sat at the same byte count for minutes,
    // `mode` stayed syncing, the runtime stayed busy, and every key was ignored
    // until the note was deleted by hand. No progress for long enough is a failed
    // attempt, and a failed attempt is something the retry path already knows.
    // Headway, not just sent bytes: hashing a large part is work, and it is the
    // work a 16 MB note spends its first twenty seconds doing (2026-12-02).
    const uint32_t moved = uploader_.worked();
    if (moved != sync_seen_sent_) {
      sync_seen_sent_ = moved;
      sync_progress_at_ = now;
      return;
    }
    if (sync_progress_at_ == 0) sync_progress_at_ = now;
    if (now - sync_progress_at_ <= kSyncStallMs) return;
    ESP_LOGW(TAG, "upload %s: no progress for %u ms, dropping this attempt", sync_id_.c_str(),
             static_cast<unsigned>(kSyncStallMs));
    uploader_.cancel();
    step = notes::Uploader::Step::Retry;
  }

  const std::string id = sync_id_;
  mode_ = Mode::Idle;
  sync_id_.clear();
  if (id == forced_id_) forced_id_.clear();
  if (id.empty()) {
    retry_waiting_ = false;
    return;
  }
  if (step == notes::Uploader::Step::Done) {
    sync_part_ = 0;
    if (!store_.move(id, notes::NoteState::Pending, notes::NoteState::Sent))
      ESP_LOGW(TAG, "%s synced but could not be moved to sent/", id.c_str());
    store_.prune_sent();
    attempt_ = 0;
    sync_fails_ = 0;
    retry_waiting_ = false;
    error_.clear();
    refresh_counts();
    // A sent note loses its mark and the bar moves: one publish for both.
    if (batch_done_ < 255) ++batch_done_;
    if (pending_ == 0) batch_running_ = false;
    notify_upload();
    ESP_LOGI(TAG, "note %s synced (HTTP %d)", id.c_str(), uploader_.http_status());
    return;
  }
  if (step == notes::Uploader::Step::Rejected) {
    ESP_LOGW(TAG, "note %s rejected (HTTP %d): %s", id.c_str(), uploader_.http_status(), uploader_.error().c_str());
    sync_part_ = 0;
    store_.move(id, notes::NoteState::Pending, notes::NoteState::Failed);
    retry_waiting_ = false;
    attempt_ = 0;
    batch_running_ = false;
    refresh_counts();
    if (ui_.upload_failed) ui_.upload_failed();
    return;
  }

  // Retry: the note stays pending, the backoff doubles from 5 s to 5 min. The
  // part that failed is the one retried: the parts the hub already stored are
  // not sent again (§2.5).
  retry_waiting_ = true;
  sync_part_ = uploader_.part_index();
  retry_at_ms_ = now + notes::retry_delay_ms(attempt_ + 1);
  if (++sync_fails_ >= kSyncParkFails) {
    // A window that keeps failing the same note spends its radio on nothing.
    // Park the note past the window's own lifetime so the station can close;
    // the next window (or `notes retry`) picks it up with a fresh budget.
    sync_fails_ = 0;
    retry_at_ms_ = now + kSyncParkMs;
    ESP_LOGW(TAG, "note %s: parking the retry for %u s after %u failed attempts",
             id.c_str(), static_cast<unsigned>(kSyncParkMs / 1000),
             static_cast<unsigned>(kSyncParkFails));
  }
  attempt_ += 1;
  notes::Meta meta = uploader_.meta();
  meta.attempts = attempt_;
  std::string error;
  store_.write_meta(id, meta, error);
  ESP_LOGW(TAG, "note %s: %s; attempt %u, retrying in %u ms", id.c_str(), uploader_.error().c_str(),
           static_cast<unsigned>(attempt_), static_cast<unsigned>(notes::retry_delay_ms(attempt_)));
}

std::string Runtime::sign(std::string_view canonical) const {
  if (key_.size() != 32) return {};
  const auto mac = hg::crypto::hmac_sha256(key_.data(), key_.size(),
                                           reinterpret_cast<const uint8_t*>(canonical.data()), canonical.size());
  return hg::crypto::base64_encode(mac.data(), mac.size());
}

std::string Runtime::notes_url() const {
  // `notes_url` overrides everything (a host behind a different port or a
  // proxy); otherwise the configured server's host, on the notes port.
  if (io_.config) {
    if (auto stored = io_.config->get(kNotesUrlKey); stored && !stored->empty()) return *stored;
  }
  std::string base = io_.storage->get("server").value_or(std::string(CONFIG_HG_DEFAULT_SERVER_URL));
  const size_t scheme = base.find("://");
  if (scheme == std::string::npos) return {};
  std::string host = base.substr(scheme + 3);
  const size_t slash = host.find('/');
  if (slash != std::string::npos) host.resize(slash);
  const size_t colon = host.rfind(':');
  if (colon != std::string::npos) host.resize(colon);
  if (host.empty()) return {};
  char buf[128];
  std::snprintf(buf, sizeof buf, "http://%s:%u/notes/v1", host.c_str(), static_cast<unsigned>(kDefaultNotesPort));
  return buf;
}

// ---------------------------------------------------------------------------
// The phone's transfer

void Runtime::step_ble(uint32_t) {
  if (!io_.ble || !ble_source_ || !io_.ble->available()) return;
  const uint32_t now = now_ms();
  if (!io_.ble->connected()) {
    if (ble_linked_) {
      ble_linked_ = false;
      // The note stays pending/: the phone resumes from the offset it
      // acknowledged, so a dropped link costs the bytes in flight, nothing more.
      ble_sync_.disconnected();
      // A new link proves itself again: the handshake is per connection, so a
      // second phone cannot inherit the first one's success.
      ble_sync_.reset_auth();
      refresh_counts();
    }
    return;
  }
  ble_linked_ = true;
  ble_sync_.set_mtu(io_.ble->mtu());

  std::string line;
  while (io_.ble->poll_command(line)) {
    if (!sd_ready_) ensure_sd();
    ESP_LOGI(TAG, "phone: %s", line.c_str());
    ble_sync_.command(line, now);
  }
  ble_sync_.tick(now, [this](const uint8_t* data, size_t len) { return io_.ble->send_frame(data, len); });

  if (ble_sync_.took_delivery()) {
    ESP_LOGI(TAG, "note delivered over Bluetooth");
    retry_waiting_ = false;
    refresh_counts();
  }
}

// ---------------------------------------------------------------------------
// The card

bool Runtime::ensure_sd() {
  if (sd_ready_) return true;
  const uint32_t now = now_ms();
  const uint32_t retry = sd_probes_ < kSdFastProbes ? kSdRetryFastMs : kSdRetryMs;
  if (sd_probe_ms_ != 0 && static_cast<int32_t>(now - sd_probe_ms_) < static_cast<int32_t>(retry)) return false;
  sd_probe_ms_ = now == 0 ? 1 : now;
  if (sd_probes_ < 255) ++sd_probes_;
  std::string error;
  if (!sd_mount::ensure(false, &error)) {
    sd_error_ = error.empty() ? "No SD card" : error;
    return false;
  }
  if (!store_.ensure()) {
    sd_error_ = "The card is not writable";
    return false;
  }
  sd_ready_ = true;
  sd_error_.clear();
  return true;
}

// `notify` false is the job-result path: the screens are about to draw Home from
// their own read of the card, and a publish from inside the poll that took the
// result would paint a Wiping frame first (t_0070a731).
void Runtime::refresh_counts(bool notify) {
  const bool was_ready = sd_ready_;
  const uint32_t was_pending = pending_, was_sent = sent_, was_failed = failed_;
  if (!ensure_sd()) {
    // The card went away: the glass draws NO CARD, so it has to hear about it
    // even though no count moved.
    if (was_ready && notify) notify_ui();
    return;
  }
  // Pending means "the planner can send this". A folder without note.json was
  // counted here and skipped by the planner, so the glass said "10 to send" while
  // the queue was empty (Jake, 2026-11-24). `recover()` repairs what it can at
  // boot; this keeps the count honest if one ever appears again.
  pending_ = static_cast<uint32_t>(store_.pending_ids().size());
  sent_ = store_.count(notes::NoteState::Sent);
  failed_ = store_.count(notes::NoteState::Failed);
  // A waiting note is the reason to advertise: the port opens a window for it.
  if (io_.ble) io_.ble->pending(pending_);
  // The screens cache these; a scan that found the same numbers costs no frame.
  if (notify && (!was_ready || was_pending != pending_ || was_sent != sent_ || was_failed != failed_)) notify_ui();
}

void Runtime::run_retention(uint32_t now, bool force) {
  next_retention_ms_ = now + kRetentionMs;
  if (mode_ != Mode::Idle) return;
  if (!ensure_sd()) {
    low_space_ = false;
    next_retention_ms_ = now + kSdRetryMs;
    return;
  }
  notes::CardSpace card;
  uint64_t total = 0, free_bytes = 0;
  if (sd_mount::space(&total, &free_bytes)) {
    card.total = total;
    card.free = free_bytes;
  }
  retention_last_ = notes::enforce(store_, card, static_cast<int64_t>(std::time(nullptr)), retention_);
  if (retention_last_.deleted) {
    ESP_LOGI(TAG, "retention%s: deleted %u synced notes, %s freed", force ? " (asked)" : "",
             static_cast<unsigned>(retention_last_.deleted),
             notes::human_bytes(retention_last_.deleted_bytes).c_str());
    refresh_counts();
  }
  int pct = retention_last_.free_pct_after;
  bool tight = retention_last_.low_space;
  uint64_t total_now = 0, free_now = 0;
  bool known = false;
  if (sd_mount::space(&total_now, &free_now) && total_now) {
    pct = static_cast<int>(free_now * 100ull / total_now);
    tight = pct < retention_.min_free_pct;
    known = true;
  }
  retention_last_.free_pct_after = pct;
  // The percentage is the retention rule's own trigger (below it, synced notes
  // go oldest first) and what `notes retention` prints.
  retention_last_.low_space = tight;
  if (tight && !retention_tight_ && retention_last_.deleted == 0)
    ESP_LOGW(TAG, "card %d%% free and no synced notes left to delete", pct);
  retention_tight_ = tight;
  // Whether a *note may start* is a different question, and it is the reserve,
  // not a percentage: a 32 GB card at 9 % free has 2.9 GB in front of it, which
  // is an hour of audio, and the old shared threshold refused it. A card that
  // cannot spare kNoteReserveBytes is the one with no room for a recording.
  const bool no_room = known && free_now <= notes::kNoteReserveBytes;
  if (no_room && !low_space_)
    ESP_LOGW(TAG, "card has %s free, less than the %s a note may not spend", notes::human_bytes(free_now).c_str(),
             notes::human_bytes(notes::kNoteReserveBytes).c_str());
  low_space_ = no_room;
  error_ = no_room ? kLowSpaceError : (error_ == kLowSpaceError ? std::string() : error_);
  if (tight) next_retention_ms_ = now + kRetentionLowMs;
}

// ---------------------------------------------------------------------------
// Status and console

Status Runtime::status(uint32_t now) const {
  Status s;
  s.pending = pending_;
  s.sent = sent_;
  s.failed = failed_;
  s.stored = pending_ + sent_ + failed_;
  s.sd_ready = sd_ready_;
  s.clock_set = clock_ok();
  s.battery_pct = battery_pct_;
  s.battery_mv = battery_mv_;
  s.charging = charging_;
  s.external_power = external_;
  s.wifi_window = net_open(now);
  s.wifi = io_.wifi ? io_.wifi->current() : std::string();
  s.error = error_;
  switch (mode_) {
    case Mode::Recording:
      s.phase = Status::Phase::Recording;
      s.recording_s = capture_.seconds();
      break;
    case Mode::Syncing:
      s.phase = Status::Phase::Uploading;
      break;
    case Mode::Wiping:
    case Mode::Formatting:
      // Not a status phase of its own: the card job is reported by `mode` in
      // `notes status` and by the glass's busy face (t_0070a731).
      s.phase = s.error.empty() ? Status::Phase::Idle : Status::Phase::Error;
      break;
    case Mode::Idle:
      s.phase = s.error.empty() ? Status::Phase::Idle : Status::Phase::Error;
      break;
  }
  if (ble_sync_.progress().active && s.phase == Status::Phase::Idle) s.phase = Status::Phase::Uploading;
  return s;
}

// The wall clock in the device's own timezone, for `notes why`: the console's
// `clock` verb prints UTC, and "is the timezone applied?" had no answer here.
static const char* local_stamp() {
  static char stamp[40] = "unset";
  const std::time_t now = std::time(nullptr);
  struct tm tm {};
  if (localtime_r(&now, &tm) != nullptr) {
    std::snprintf(stamp, sizeof stamp, "%04d-%02d-%02d %02d:%02d", tm.tm_year + 1900, tm.tm_mon + 1,
                  tm.tm_mday, tm.tm_hour, tm.tm_min);
  }
  return stamp;
}

std::string Runtime::console(std::string_view args) {
  const std::string line = trim(args);
  const size_t sp = line.find(' ');
  const std::string cmd = line.substr(0, sp);
  const std::string rest = sp == std::string::npos ? std::string() : trim(std::string_view(line).substr(sp + 1));
  const uint32_t now = now_ms();

  if (cmd == "why") {
    // Why the queue is not moving, in the planner's own terms: the console could
    // say "10 pending" and nothing about what was holding them (2026-11-24).
    const int32_t retry_in = retry_waiting_ ? static_cast<int32_t>(retry_at_ms_ - now) : 0;
    // The planner's own first step, so "nothing uploaded" has a reason instead of
    // a shrug: how many ids the store hands back, and what the first one says.
    const auto ids = store_.pending_ids();
    std::string first = "none";
    if (!ids.empty()) {
      notes::Meta meta;
      const bool meta_ok = store_.read_meta(ids[0], meta);
      const uint64_t audio = store_.audio_bytes(notes::NoteState::Pending, ids[0]);
      first = ids[0] + " meta " + (meta_ok ? "ok" : "unreadable") + ", " +
              notes::human_bytes(audio) + ", plan " +
              (notes::plan_upload(audio) == notes::QueueAction::Upload ? "upload" : "skip");
    }
    char buf[420];
    std::snprintf(buf, sizeof buf,
                  "@why pending %u, ids %u, first %s, net %s, clock %s, retry %s %d ms, attempt %u, "
                  "sync %s, next window %d ms, url %s, slept %u ms, local %s",
                  static_cast<unsigned>(pending_), static_cast<unsigned>(ids.size()), first.c_str(),
                  net_open(now) ? net_reason() : "closed", clock_ok() ? "set" : "1970",
                  retry_waiting_ ? "waiting" : "clear", static_cast<int>(retry_in),
                  static_cast<unsigned>(attempt_), sync_id_.empty() ? "none" : sync_id_.c_str(),
                  static_cast<int>(static_cast<int32_t>(next_net_retry_ms_ - now)),
                  notes_url().empty() ? "none" : "set",
                  static_cast<unsigned>(hgp::EspSystem::slept_ms_total()),
                  // Local, not UTC: the setting is a POSIX TZ string, and this is
                  // the only way to see from a console what the glass shows.
                  local_stamp());
    return buf;
  }
  if (cmd.empty() || cmd == "status") {
    char buf[400];
    std::snprintf(buf, sizeof buf,
                  "@notes stored %u pending %u sent %u failed %u | card %s | %s | mode %s | %u B queued | ble %s | "
                  "net %s | wifi %s | clock %s | battery %d%% (%u mV) | radio %u/%u ms",
                  static_cast<unsigned>(pending_ + sent_ + failed_), static_cast<unsigned>(pending_),
                  static_cast<unsigned>(sent_), static_cast<unsigned>(failed_),
                  sd_ready_ ? "ok" : (sd_error_.empty() ? "down" : sd_error_.c_str()),
                  notes_url().empty() ? "no url" : notes_url().c_str(),
                  mode_ == Mode::Recording ? "recording"
                  : mode_ == Mode::Syncing ? (pending_record_ ? "syncing+record-queued" : "syncing")
                  : mode_ == Mode::Wiping ? "wiping"
                  : mode_ == Mode::Formatting ? "formatting"
                                           : "idle",
                  static_cast<unsigned>(mode_ == Mode::Idle ? store_.pending_bytes() : meta_.bytes),
                  io_.ble && io_.ble->available() ? (io_.ble->connected() ? "link" : "ready") : "off",
                  net_open(now) ? net_reason() : "closed",
                  io_.wifi && !io_.wifi->current().empty() ? io_.wifi->current().c_str() : "none",
                  clock_ok() ? "set" : "1970", battery_pct_, static_cast<unsigned>(battery_mv_),
                  static_cast<unsigned>(radio_ms_), static_cast<unsigned>(now));
    return buf;
  }
  if (cmd == "get") {
    // `get <id> <offset> <len>`: base64 of the audio, so a note can be pulled off
    // the card over the console when the radio cannot reach the ingest host. The
    // queue only deletes a note after the server confirms it, so this never races
    // an upload - it reads what is still on the card.
    char name[96] = {0};
    unsigned long off = 0, want = 0;
    if (std::sscanf(rest.c_str(), "%95s %lu %lu", name, &off, &want) != 3 || want == 0)
      return "@error get <id> <offset> <len>";
    if (want > 8192) want = 8192;
    static uint8_t raw[8192];
    size_t got = store_.read_audio_slice(notes::NoteState::Pending, name, off, raw, want);
    if (got == 0) got = store_.read_audio_slice(notes::NoteState::Sent, name, off, raw, want);
    if (got == 0) return "@error no bytes at that offset";
    static const char* kAlphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(got * 4 / 3 + 8);
    for (size_t i = 0; i < got; i += 3) {
      const uint32_t v = (static_cast<uint32_t>(raw[i]) << 16) |
                         (i + 1 < got ? static_cast<uint32_t>(raw[i + 1]) << 8 : 0) |
                         (i + 2 < got ? static_cast<uint32_t>(raw[i + 2]) : 0);
      out += kAlphabet[(v >> 18) & 63];
      out += kAlphabet[(v >> 12) & 63];
      out += i + 1 < got ? kAlphabet[(v >> 6) & 63] : '=';
      out += i + 2 < got ? kAlphabet[v & 63] : '=';
    }
    char head[64];
    std::snprintf(head, sizeof head, "@get %lu %u ", off, static_cast<unsigned>(got));
    return std::string(head) + out;
  }
  if (cmd == "retry") {
    // A note the uploader gave up on sits in failed/ and nothing in the queue
    // looks at that folder again. This puts it back in pending/, where the next
    // window tries it: the audio never left the card, so a retry costs a POST.
    uint32_t moved = 0;
    for (const auto& id : store_.ids_with_meta(notes::NoteState::Failed)) {
      if (!rest.empty() && rest != id) continue;
      if (store_.move(id, notes::NoteState::Failed, notes::NoteState::Pending)) ++moved;
    }
    // A human asked: a parked retry goes now, with a fresh strike budget.
    sync_fails_ = 0;
    retry_waiting_ = false;
    retry_at_ms_ = 0;
    refresh_counts();
    return "@ok retried " + std::to_string(moved);
  }
  if (cmd == "record" || cmd == "start") {
    if (mode_ == Mode::Recording) return "@ok already recording";
    if (pending_record_) return "@ok a recording is already queued for this upload";
    start_note(now);
    if (mode_ == Mode::Recording) return "@ok recording " + meta_.note_id;
    if (pending_record_) return "@ok recording queued: the upload in flight finishes first";
    return "@error " + (error_.empty() ? std::string("cannot record (see log)") : error_);
  }
  if (cmd == "stop") {
    if (pending_record_) {
      pending_record_ = false;
      ESP_LOGI(TAG, "queued recording cancelled before it started");
      notify_ui();
      return "@ok queued recording cancelled";
    }
    if (mode_ != Mode::Recording) return "@error not recording";
    const std::string id = meta_.note_id;
    finish_note(now, "console");
    if (stop_discarded_) return notes::discarded_answer(id);
    if (!stop_error_.empty()) return "@error the note was not saved: " + stop_error_;
    return "@ok stored " + id;
  }
  if (cmd == "sync") {
    sync_now(now);
    if (!clock_ok()) return "@error the clock is not set yet";
    if (notes_url().empty()) return "@error no notes endpoint (set server, or notes url)";
    if (pending_ == 0) return "@ok nothing pending";
    return "@ok window opened, " + std::to_string(pending_) + " pending";
  }
  if (cmd == "retry") {
    // Re-send one note that already went to failed/. failed/ is terminal by
    // design: nothing walks it again, so a note that died on a hub bug stays
    // dead on the card until someone says otherwise. This puts it back in
    // pending/ and opens a window, pinned to that one id so the rest of the
    // queue does not go out in the same pass.
    if (rest.empty()) return "@error usage: notes retry <note_id>";
    if (mode_ != Mode::Idle) return "@error busy: a note is recording or uploading";
    if (!ensure_sd()) return "@error " + (sd_error_.empty() ? std::string("no card") : sd_error_);
    if (notes_url().empty()) return "@error no notes endpoint (set server, or notes url)";
    if (!store_.move(rest, notes::NoteState::Failed, notes::NoteState::Pending))
      return notes::unknown_note_answer(rest);
    forced_id_ = rest;
    refresh_counts();
    sync_now(now);
    return "@ok requeued " + rest + ", window opened";
  }
  if (cmd == "url") {
    if (rest.empty()) return "@notes url " + (notes_url().empty() ? std::string("(none)") : notes_url());
    if (!io_.config->set(kNotesUrlKey, rest)) return "@error cannot store the url";
    return "@ok url " + rest;
  }
  if (cmd == "list") {
    // Each id carries its duration in seconds (`<id>=<seconds>`), so a note past
    // 100 minutes reads its real length instead of a clamped `99:59`: the number
    // is the contract's own `duration_seconds`, never a formatted one.
    std::string out = "@notes";
    for (notes::NoteState s : {notes::NoteState::Pending, notes::NoteState::Sent, notes::NoteState::Failed}) {
      out += std::string(" ") + notes::state_name(s) + "=";
      const auto ids = store_.list(s);
      out += std::to_string(ids.size());
      // The newest ids, not the first eight: the list is capped at 8 to keep the
      // line readable, and taking them from the front of an ascending queue hid
      // the note a person had just made - the one whose length they are asking
      // about. Counts above still say how many there are.
      const size_t shown = ids.size() < 8 ? ids.size() : 8;
      for (size_t i = ids.size(); i > ids.size() - shown; --i) {
        const std::string& id = ids[i - 1];
        notes::Meta meta;
        out += " " + id;
        if (store_.read_meta(id, meta)) out += "=" + std::to_string(meta.duration_s);
      }
    }
    return out;
  }
  if (cmd == "delete" || cmd == "rm") {
    if (rest.empty()) return "@error usage: notes delete <note_id> | notes delete --failed";
    if (mode_ == Mode::Wiping || mode_ == Mode::Formatting) return "@error busy: the card is being emptied";
    if (!ensure_sd()) return "@error " + (sd_error_.empty() ? std::string("no card") : sd_error_);
    if (rest == "--failed") {
      const uint32_t removed = store_.erase_failed();
      refresh_counts();
      return notes::deleted_failed_answer(removed);
    }
    if (mode_ == Mode::Recording && rest == meta_.note_id) return "@error the note is recording";
    if (!sync_id_.empty() && rest == sync_id_) return "@error the note is uploading";
    notes::NoteState from = notes::NoteState::Pending;
    if (!store_.erase(rest, &from)) return notes::unknown_note_answer(rest);
    refresh_counts();
    return notes::deleted_answer(rest);
  }
  if (cmd == "retention") {
    if (!ensure_sd()) return "@error " + (sd_error_.empty() ? std::string("no card") : sd_error_);
    if (mode_ != Mode::Idle) return "@error busy: a note is recording or uploading";
    run_retention(now, true);
    const auto& r = retention_last_;
    char buf[200];
    std::snprintf(buf, sizeof buf, "@ok retention deleted %u (%u age, %u space), %s freed | free %d%% | sent %u/pending %u/failed %u",
                  static_cast<unsigned>(r.deleted), static_cast<unsigned>(r.deleted_for_age),
                  static_cast<unsigned>(r.deleted_for_space), notes::human_bytes(r.deleted_bytes).c_str(),
                  r.free_pct_after, static_cast<unsigned>(sent_), static_cast<unsigned>(pending_),
                  static_cast<unsigned>(failed_));
    return buf;
  }
  if (cmd == "unmount") {
    // Release the card without powering off: the bench's way to weigh what a
    // mounted card costs, and the manual form of the idle release (2026-11-23).
    if (mode_ != Mode::Idle) return "@error busy: a note is recording or uploading";
    sd_mount::release();
    sd_ready_ = false;
    refresh_counts();
    return "@ok card released";
  }
  if (cmd == "mount") {
    if (mode_ == Mode::Wiping || mode_ == Mode::Formatting) return "@error busy: the card is being emptied";
    sd_ready_ = false;
    sd_probe_ms_ = 0;
    return ensure_sd() ? "@ok card mounted" : "@error " + sd_error_;
  }
  if (cmd == "prune") {
    if (mode_ == Mode::Recording) return "@error stop the recording first";
    const notes::Store::PruneCounts removed = store_.prune_notes();
    refresh_counts();
    return notes::pruned_answer(removed.sent, removed.pending, removed.failed);
  }
  if (cmd == "ble") {
    if (!io_.ble || !io_.ble->available()) return "@error this build has no Bluetooth note sync";
    const auto& p = ble_sync_.progress();
    char buf[240];
    if (p.active)
      std::snprintf(buf, sizeof buf, "@notes ble link %s mtu %u transfer %s %u%% (%u/%u B)",
                    io_.ble->connected() ? "up" : "down", static_cast<unsigned>(io_.ble->mtu()), p.id.c_str(),
                    static_cast<unsigned>(p.pct), static_cast<unsigned>(p.sent), static_cast<unsigned>(p.total));
    else
      std::snprintf(buf, sizeof buf, "@notes ble link %s mtu %u idle",
                    io_.ble->connected() ? "up" : "down", static_cast<unsigned>(io_.ble->mtu()));
    return buf;
  }
  if (cmd == "battery") {
    refresh_battery();
    char buf[110];
    std::snprintf(buf, sizeof buf, "@ok battery %d%% (%u mV), %s, %s", battery_pct_, static_cast<unsigned>(battery_mv_),
                  charging_known_ ? (charging_ ? "charging" : "not charging") : "charge signal not wired",
                  external_ ? "external power" : "on battery");
    return buf;
  }
  if (cmd == "wifi") {
    if (rest == "on" || rest == "off") {
      const bool on = rest == "on";
      set_wifi_stay(on);
      return std::string("@ok wifi ") + (on ? "on: the station stays associated" : "off: windows only");
    }
    if (!rest.empty()) return "@error usage: wifi [on | off]";
    char buf[220];
    std::snprintf(buf, sizeof buf,
                  "@wifi station %s, window %s (deadline in %d s), radio %s, setting %s (remembered)",
                  io_.wifi && !io_.wifi->current().empty() ? io_.wifi->current().c_str() : "off",
                  net_open(now) ? net_reason() : "closed",
                  net_open(now) ? static_cast<int>((net_until_ms_ - now) / 1000) : 0,
                  io_.wifi && io_.wifi->radio_running() ? "on" : "off", wifi_stay_ ? "on" : "off");
    return buf;
  }
  if (cmd == "clock") {
    const time_t now_s = std::time(nullptr);
    char stamp[32] = "1970-01-01T00:00:00Z";
    const std::string iso = notes::iso8601_utc(now_s);
    std::snprintf(stamp, sizeof stamp, "%s", iso.c_str());
    return std::string("@clock ") + (clock_ok() ? "set" : "not set") + ", " + stamp;
  }
  if (cmd == "abort") {
    // The escape hatch the stuck upload needed: `notes delete` refuses a note the
    // uploader holds, and nothing else could make it let go.
    if (sync_id_.empty()) return "@ok nothing is uploading";
    const std::string id = sync_id_;
    uploader_.cancel();
    sync_id_.clear();
    sync_part_ = 0;
    mode_ = Mode::Idle;
    retry_waiting_ = false;
    return "@ok stopped the upload of " + id;
  }
  if (cmd == "poweroff" || cmd == "off") {
    // The same path PWR's hold takes, so a host can prove the flush and the
    // latch release without a finger: it does not return on battery.
    shutdown();
    return ready_ ? "@ok still on USB: card remounted" : "@ok power off";
  }
  return "@error usage: notes [status | record | stop | sync | retry | url | list | delete | retention | mount | prune | ble | battery | wifi | clock | poweroff]";
}

}  // namespace hgn
