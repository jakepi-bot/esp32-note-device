// Serial console: every line goes to hg::App::console() on the app task, so the
// same commands work here, in the simulator and from `hermes-gadget provision`.
#include "port.hpp"  // first: pulls in FreeRTOS.h ahead of task.h/queue.h

#include <cstdio>
#include <cstring>
#include <string>

#include "esp_console.h"
#include "esp_log.h"
#include "freertos/task.h"
#include "hg/console_args.hpp"
#include "sdkconfig.h"
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
#include "driver/usb_serial_jtag.h"
#include "freertos/task.h"
#include "hal/usb_serial_jtag_ll.h"
#endif

namespace hgp::console {
namespace {

const char* TAG = "hg.console";

#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
// The REPL handle and whether it is running. A light-sleeping board on a cell has
// no host, so this lives here and the app loop asks; see begin() for why the wait
// is not a task of its own.
esp_console_repl_t* g_repl = nullptr;
bool g_repl_started = false;
#endif

int run(int argc, char** argv) {
  const bool is_diag = argc && std::strcmp(argv[0], "diag") == 0;
  // The log copy needs no app task: it answers even while that task is stuck.
  if (is_diag && argc == 2 && std::strcmp(argv[1], "log") == 0) {
    std::string out = diag::recent_log();
    if (!out.empty() && out.back() != '\n') out += '\n';
    std::printf("%s@log end\n", out.c_str());
    return 0;
  }
  // ESP-IDF has already split the line and removed its quotes. `wifi` takes several
  // values that may hold spaces, so its arguments are quoted again.
  const bool quote = argc && std::strcmp(argv[0], "wifi") == 0;
  std::string line;
  for (int i = 0; i < argc; ++i) {
    if (i) line.push_back(' ');
    line += quote && i ? hg::quote_arg(argv[i]) : std::string(argv[i]);
  }
  // The app task answers on its own time. The slot outlives this function
  // if that answer comes after the wait below gave up.
  ConsoleRequest* req = ConsoleRequest::create();
  // The queue drops an event when it is full, so try for a moment rather than
  // reporting a device that is merely busy drawing a panel or writing a card:
  // the app task is never blocked for long, but its queue can be full of
  // microphone chunks for a second.
  bool posted = false;
  for (int attempt = 0; attempt < 20 && !posted; ++attempt) {
    if (attempt) vTaskDelay(pdMS_TO_TICKS(100));
    posted = events::post(EventType::Console, line.data(), line.size(), 0, req);
  }
  if (!posted) req->release();  // nobody will answer: drop the app task's share too
  // A card write plus a full panel refresh can hold the app task for seconds
  // (the e-paper QA measured `notes stop` at 3.0 s on a bad SD write), so the
  // reply is waited for well past that: `@error device busy` means the device
  // really did not answer, not that it was drawing.
  if (posted && req->wait(10000)) {
    std::printf("%s\n", req->reply().c_str());
  } else if (is_diag && argc == 1) {
    // A stuck app task or a full event queue is what a hang report most needs to
    // show: the port answers for itself.
    std::printf("%s\n", diag::report_without_app().c_str());
  } else {
    std::printf("@error device busy\n");
  }
  req->release();
  return 0;
}

bool console_start_if_host() {
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
  if (g_repl_started) return true;
  if (g_repl == nullptr || !usb_serial_jtag_is_connected()) return false;
  if (esp_console_start_repl(g_repl) != ESP_OK) return false;
  g_repl_started = true;
  ESP_LOGI(TAG, "console ready (type: help)");
  return true;
#else
  return true;
#endif
}
}  // namespace

bool start_if_host() { return console_start_if_host(); }

void begin() {
  static const char* const kCommands[] = {"help",      "status", "diag",   "get",         "set",       "say",       "camera",
                                          "talk",      "release", "cancel", "new-session", "reconnect", "forget-key",
                                          "factory-reset", "settings", "wifi-setup", "wifi", "phone", "perf", "log", "face", "choose"};
#if CONFIG_HG_BOARD_WS_EPAPER_154
  // The offline notes' own command: App::console hands the line to the mode
  // (App::on_console), and esp_console has to know the name to pass it on.
  esp_console_cmd_t notes = {};
  notes.command = "notes";
  notes.help = "Offline voice notes (status | record | stop | sync | list | mount | format | prune)";
  notes.func = &run;
  esp_console_cmd_register(&notes);
  // The panel image as hex: what the e-paper is showing, without a camera.
  esp_console_cmd_t screen = {};
  screen.command = "screen";
  screen.help = "The 200x200 panel image, 1 bit per pixel, hex; `screen <first> <count>` for a slice";
  screen.func = &run;
  esp_console_cmd_register(&screen);
#if HG_NOTES_APP
  // The notes-only app has no App::console behind `run()`, but its own
  // console_line() (notes_app/main.cpp) answers these directly, and without a
  // registration esp_console answers "Unrecognized command" before the app ever
  // sees the line: the boot face's battery, clock and link could not be read
  // back from a host at all. `ui` is the screens' own report (`ui`, `ui home`).
  // `wifi-set <ssid> <password>` writes the same credentials the phone's setup
  // page does, so a device whose NVS was wiped can be put back on the network
  // from a host (2026-11-22). Without the registration esp_console answers
  // "Unrecognized command" and the handler is never reached.
  // `pmsleep` lives in the notes handler (notes_app/main.cpp) and was never
  // listed here, so esp_console answered "Unrecognized command" and the one
  // diagnostic that proves whether light sleep works was unreachable.
  for (const char* name : {"about", "battery", "clock", "power", "pm", "pmsleep", "radio", "sd", "keys", "ui",
                           "wifi-set", "epd", "powerlog", "timers", "wifideinit", "peek", "tasks", "phydown", "phyup", "cable", "abtest", "idle", "logpart", "sleephold", "deephole", "holdtest", "pins", "deeptest", "deepidle", "powerprobe", "lograte", "benchlog", "audio"}) {
    esp_console_cmd_t cmd = {};
    cmd.command = name;
    cmd.help = "Notes app status (see: notes status)";
    cmd.func = &run;
    esp_console_cmd_register(&cmd);
  }
  // A key the loop would see, for a bench with no finger on the board: the same
  // press, the same screen machine, the same runtime effect.
  esp_console_cmd_t key = {};
  key.command = "key";
  key.help = "Press a key: key boot|hold|pwr";
  key.func = &run;
  esp_console_cmd_register(&key);
#endif
#endif
  for (const char* name : kCommands) {
    esp_console_cmd_t cmd = {};
    cmd.command = name;
    cmd.help = "Hermes Gadget command (see: help)";
    cmd.func = &run;
    esp_console_cmd_register(&cmd);
  }
  esp_console_repl_t* repl = nullptr;
  esp_console_repl_config_t repl_cfg = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
  repl_cfg.prompt = "gadget>";
  repl_cfg.max_cmdline_length = 256;
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
  // The USB Serial/JTAG block keeps its interrupt enables and status through a software reset,
  // and the driver installed below adds its two (bytes received, send buffer empty) without
  // clearing the rest; its handler acknowledges only those two. An M5Stack StopWatch came up
  // with BUS_RESET enabled as well (int_ena 0x0204) after esptool had talked to it, and without
  // it after a power cycle (0x0004). Plugged into USB while it ran, it went silent within
  // seconds and then restarted every 3.8 s from the interrupt watchdog inside
  // usb_serial_jtag_driver_install, until a reset over USB. So only the driver's own
  // interrupts stay enabled, and whatever else is pending is acknowledged.
  constexpr uint32_t kDriverInterrupts = USB_SERIAL_JTAG_INTR_SERIAL_OUT_RECV_PKT | USB_SERIAL_JTAG_INTR_SERIAL_IN_EMPTY;
  const uint32_t enabled = usb_serial_jtag_ll_get_intr_ena_status();
  if (enabled & ~kDriverInterrupts)
    ESP_LOGW(TAG, "usb serial/jtag had interrupts enabled that nothing handles (int_ena 0x%04x); disabling them",
             static_cast<unsigned>(enabled));
  usb_serial_jtag_ll_disable_intr_mask(~kDriverInterrupts);
  usb_serial_jtag_ll_clr_intsts_mask(~kDriverInterrupts);
  esp_console_dev_usb_serial_jtag_config_t dev = ESP_CONSOLE_DEV_USB_SERIAL_JTAG_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_console_new_repl_usb_serial_jtag(&dev, &repl_cfg, &repl));
#elif CONFIG_ESP_CONSOLE_USB_CDC
  esp_console_dev_usb_cdc_config_t dev = ESP_CONSOLE_DEV_CDC_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_console_new_repl_usb_cdc(&dev, &repl_cfg, &repl));
#else
  esp_console_dev_uart_config_t dev = ESP_CONSOLE_DEV_UART_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_console_new_repl_uart(&dev, &repl_cfg, &repl));
#endif
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
  // With no USB host, ESP-IDF's read fails at once, and its console task then asks again every
  // 10 ms. A task that runs every tick leaves the idle task less than the three ticks tickless
  // idle wants, so a board started on battery never took light sleep while dozing: an M5Stack
  // StopWatch logged 0 s of it in 45 minutes of doze, and its usual share from the first plug-in
  // on, when the read blocks and stays blocked after the cable is gone. So the console starts
  // once a host is there.
  //
  // It used to wait for that host in its own task, on a 500 ms delay - and a task with any finite
  // wait is a deadline the idle task may not sleep past (IDF's vApplicationSleep sleeps for
  // MIN(next task unblock, next esp_timer alarm), esp_pm/pm_impl.c). So a device on a cell, where
  // no host ever appears, left light sleep twice a second for the whole life of the battery, and
  // every exit is a load step on the rails. The check now rides on the app loop, which already
  // runs to notice a cable: it costs no wake of its own, and at boot the cable (a bench) is
  // already there, so the prompt still comes up at once.
  g_repl = repl;
  if (!console_start_if_host()) ESP_LOGI(TAG, "console waits for a USB host (the app loop starts it)");
#else
  ESP_ERROR_CHECK(esp_console_start_repl(repl));
  ESP_LOGI(TAG, "console ready (type: help)");
#endif
}

}  // namespace hgp::console
