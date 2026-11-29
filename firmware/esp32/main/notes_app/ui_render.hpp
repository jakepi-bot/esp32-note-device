// The nine screens, drawn. Layout only: every coordinate here is a row of
// docs/notes-ui-spec.md §3-§11, and every string comes from a view built by
// ui_view.cpp or from ui_keys.cpp. There is no state in this file, so it can be
// (and is) rendered into a framebuffer on the host.
//
// Two rules that are easy to break and expensive to debug:
//   * black ink on white paper only (§2.1) - the caller clears the framebuffer
//     to paper first; this file never paints a background;
//   * nothing is inked outside x 4..196 or below y 186 (§3.1). The host test
//     checks the ink bounding box of every screen.
#pragma once

#include <cstdint>

#include "hg/canvas.hpp"
#include "notes_app/ui_view.hpp"

namespace hgp::notesui {

constexpr uint16_t kPaper = hg::rgb565(255, 255, 255);
constexpr uint16_t kInk = hg::rgb565(0, 0, 0);

// The frame every screen shares (§3.1). One place, because "the same page"
// is the whole visual system.
namespace grid {
inline constexpr int kLeft = 12;         // left margin
inline constexpr int kRight = 188;       // right edge of content
inline constexpr int kWidth = kRight - kLeft;  // 176 px, 14 columns at scale 2
inline constexpr int kBandY = 8;         // zone A, glyph top
inline constexpr int kGlyphX = 136;      // the Wi-Fi / Bluetooth box (§3.2)
inline constexpr int kRuleY = 27;        // the rule under the band
inline constexpr int kRowTop = 32;       // zone B, first row
inline constexpr int kRowPitch = 18;
// The menu is nine rows now, and nine at kRowPitch would end at 176 - past the
// two-line footer's rule at 144 and the ink limit both. The design's own rule
// (§5.1: six rows at 18 px, the footer's two lines are the rail) leaves one way
// to keep the key legend: the labels drop to scale 1 and the rows to a 12 px
// pitch, which closes the column at 137 with the bar and keeps 6 px of paper
// under it. The menu is the one screen where a smaller label is still a choice
// between words a person reads; the footer's bindings are how they move.
// Nine rows at 6 px fitted one page and were unreadable (Jake, 2026-11-24). At the
// body size six fit between the band's rule and the footer's, so the menu pages.
inline constexpr int kMenuPitch = 18;
inline constexpr int kMenuPerPage = 6;
// The first row the page shows for a selection: the menu walks its rows and the
// window follows, so the ninth row is reachable without shrinking the type.
inline constexpr int menu_page_start(uint8_t selected) { return (selected / kMenuPerPage) * kMenuPerPage; }
inline constexpr int kMenuBar = 14;
inline constexpr int kMenuLabelScale = 2;
// A two-line footer at the hero size: 18 px lines leave 4 px between them and
// 8 px under the rule, and both Home strings fit the 200 px width at that size.
inline constexpr int kRuleTwoBig = 132;
inline constexpr int kFooterBigA = 136;
inline constexpr int kFooterBigB = 162;
inline constexpr int kRuleTwoLine = 144;  // rule above a two-line footer
inline constexpr int kRuleOneLine = 162;  // rule above a one-line footer
inline constexpr int kFooterTwoA = 152;
inline constexpr int kFooterTwoB = 170;
inline constexpr int kFooterOne = 172;
inline constexpr int kScale = 2;         // the floor and the body size
inline constexpr int kHero = 3;          // the only display size
}  // namespace grid

// Everything one frame needs. A caller fills only the member its screen names.
struct ScreenDraw {
  Screen screen = Screen::Home;
  HomeView home;
  MenuView menu;
  ListView list;
  NoteView note;
  ConfirmView confirm;
  BusyView busy;
  RecordingView recording;
  PlayingView playing;
  PairingView pairing;
  PhoneView phone;
  UnpairView unpair;
  AboutView about;
};

// Paper first, then the screen. The caller owns the framebuffer.
void draw(hg::Canvas& canvas, const ScreenDraw& draw);

// The pieces, exposed for the host test's per-screen checks.
// Zone A. `queue` and `time_msg` share the left slot at scale 1; the glyphs keep
// the slots §3.2 gives them, so a band with the warning looks like a band without
// one. `time_msg` is only ever "NO TIME" (the clock was never set); the clock
// itself is not drawn any more. The glyph box is Wi-Fi in its three states (up,
// on, off), never Bluetooth: the phone's window has its own screen (Jake,
// 2026-11-22).
void draw_band(hg::Canvas& canvas, const char* queue, const char* time_msg, bool wifi_on, bool wifi_up,
               int8_t battery_pct, bool external);
void draw_selection(hg::Canvas& canvas, int row_y);
void draw_panel_text_on(hg::Canvas& canvas, int x, int y, const char* text, bool on_bar);
void draw_progress(hg::Canvas& canvas, int y, uint8_t pct);
void draw_footer(hg::Canvas& c, const char* line1, const char* line2 = nullptr,
                 int scale = grid::kScale);
void draw_centred(hg::Canvas& canvas, int y, const char* text, int scale);

// The sleeping face: paper, a moon with 'zzz', and one line saying what the
// panel is. Not a screen - no key comes back from it, and the state machine
// never enters it - so it is drawn straight into the framebuffer by the caller.
// It clears to paper itself: it is painted over whatever the person was
// looking at, and a stale Home frame behind the moon would read as a device
// that is still on. Always a full refresh (ScreenApp::sleep_face()).
void draw_sleep(hg::Canvas& canvas, const char* line1 = nullptr, const char* line2 = nullptr);

}  // namespace hgp::notesui
