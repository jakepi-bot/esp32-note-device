// The offline notes' portable half: note ids and timestamps, note.json, the
// multipart request the uploader sends, the response rules, and the card tree
// (driven against a temp directory: same code the device runs on /sdcard).
// The device-only parts (esp_http_client, the SD mount, the microphone) are
// covered on the board; everything that decides *what* gets sent and *where* a
// note ends up is here.
#include "check.hpp"

#include <dirent.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "notes/notes_capture.hpp"
#include "notes/notes_queue.hpp"
#include "notes/notes_retention.hpp"
#include "notes/notes_store.hpp"
#include "notes/notes_uploader.hpp"

using namespace hgp::notes;

namespace {

// A fresh temp directory per case; removed on the way out.
struct TempDir {
  std::string path;
  TempDir() {
    char tmpl[] = "/tmp/hg-notes-XXXXXX";
    const char* made = mkdtemp(tmpl);
    path = made ? made : "/tmp/hg-notes-fallback";
  }
  ~TempDir() {
    std::string cmd = "rm -rf '" + path + "'";
    if (std::system(cmd.c_str()) != 0) {
      // nothing to do: the temp dir is best-effort
    }
  }
  std::string operator/(std::string_view leaf) const { return path + "/" + std::string(leaf); }
};

Meta sample_meta() {
  Meta m;
  m.note_id = "hg-0123456789abcdef-20261120T020512-0001";
  m.device_id = "hg-0123456789abcdef";
  m.device_name = "EPaper";
  m.firmware = "0.6.0";
  m.created_ms = 1795140312000;
  m.recorded_at = iso8601_utc(1795140312);
  m.duration_s = 8;
  m.idempotency_key = m.note_id;
  m.bytes = 394144;
  m.sha256 = "a3f1";
  m.battery_mv = 4012;
  return m;
}

std::string read_file(const std::string& path) {
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return {};
  std::string out;
  char buf[512];
  size_t n = 0;
  while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
  std::fclose(f);
  return out;
}

}  // namespace

TEST("the note id is device id, UTC stamp and a counter, and it sorts by time") {
  const std::string a = make_note_id("hg-0123456789abcdef", 1795140312, 1);
  CHECK_EQ(a, std::string("hg-0123456789abcdef-20261120T020512-0001"));
  const std::string b = make_note_id("hg-0123456789abcdef", 1795140313, 2);
  CHECK(a < b);  // directory order == recording order
  // The contract's idempotency-key charset, and within its 128-char cap.
  for (char c : a) CHECK((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '.');
  CHECK(a.size() <= 128);
  CHECK_EQ(iso8601_utc(1795140312), std::string("2026-11-20T02:05:12Z"));
}

TEST("the WAV header is the IMA ADPCM mono layout the contract sniffs for") {
  uint8_t h[kWavHeaderBytes];
  wav_header(h, 48000);
  CHECK(std::memcmp(h, "RIFF", 4) == 0);
  CHECK(std::memcmp(h + 8, "WAVE", 4) == 0);
  CHECK(std::memcmp(h + 12, "fmt ", 4) == 0);
  CHECK(std::memcmp(h + 40, "data", 4) == 0);
  const auto le32 = [](const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
  };
  const auto le16 = [](const uint8_t* p) { return uint16_t(p[0]) | (uint16_t(p[1]) << 8); };
  CHECK_EQ(le32(h + 4), 40u + 48000u);       // everything after this field
  CHECK_EQ(le32(h + 16), 20u);               // fmt chunk size, cbSize included
  CHECK_EQ(le16(h + 20), uint16_t(0x11));    // IMA ADPCM
  CHECK_EQ(le16(h + 22), uint16_t(1));       // mono
  CHECK_EQ(le32(h + 24), 24000u);            // sample rate
  CHECK_EQ(le32(h + 28), 12041u);            // 24000 * 1024 / 2041, rounded down
  CHECK_EQ(le16(h + 32), uint16_t(1024));    // block align
  CHECK_EQ(le16(h + 34), uint16_t(4));       // bits on the wire
  CHECK_EQ(le16(h + 36), uint16_t(2));       // cbSize
  CHECK_EQ(le16(h + 38), uint16_t(2041));    // samples a block
  CHECK_EQ(le32(h + 44), 48000u);            // data size
  // Twelve blocks is 24492 samples, a second of 24 kHz audio.
  CHECK_EQ(wav_seconds(12 * kAdpcmBlockAlign), 1u);
  CHECK_EQ(wav_seconds(120 * kAdpcmBlockAlign), 10u);
  CHECK_EQ(wav_seconds(0), 0u);
  CHECK_EQ(wav_seconds(kAdpcmBlockAlign), 1u);  // a short note still says one second
}

TEST("note.json round-trips every field the uploader resends") {
  const Meta m = sample_meta();
  Meta back;
  CHECK(Meta::parse(m.json(), back));
  CHECK_EQ(back.note_id, m.note_id);
  CHECK_EQ(back.device_id, m.device_id);
  CHECK_EQ(back.device_name, m.device_name);
  CHECK_EQ(back.firmware, m.firmware);
  CHECK_EQ(back.created_ms, m.created_ms);
  CHECK_EQ(back.recorded_at, m.recorded_at);
  CHECK_EQ(back.duration_s, m.duration_s);
  CHECK_EQ(back.idempotency_key, m.idempotency_key);
  CHECK_EQ(back.bytes, m.bytes);
  CHECK_EQ(back.sha256, m.sha256);
  CHECK_EQ(back.battery_mv, m.battery_mv);
  CHECK(m.json().find("\"schema_version\":1") != std::string::npos);
  // A torn file (no id, no timestamp) is not a note.
  Meta torn;
  CHECK(!Meta::parse("{\"bytes\":12}", torn));
  CHECK(!Meta::parse("", torn));
}

TEST("the upload classifies answers the contract's way") {
  CHECK(classify_response(202) == SyncResult::Accepted);
  CHECK(classify_response(200) == SyncResult::Duplicate);
  for (int s : {400, 401, 404, 405, 409, 413, 415, 422}) CHECK(classify_response(s) == SyncResult::Rejected);
  for (int s : {500, 503, 507, 408, 429}) CHECK(classify_response(s) == SyncResult::Retry);
  CHECK(classify_response(0) == SyncResult::Retry);  // timeout, reset, refused
}

TEST("the retry backoff doubles from 5 s and stops at 5 minutes") {
  CHECK_EQ(retry_delay_ms(0), 5000u);
  CHECK_EQ(retry_delay_ms(1), 10000u);
  CHECK_EQ(retry_delay_ms(2), 20000u);
  CHECK_EQ(retry_delay_ms(3), 40000u);
  CHECK_EQ(retry_delay_ms(6), 300000u);
  CHECK_EQ(retry_delay_ms(30), 300000u);
}

TEST("the MAC covers the field strings exactly as sent") {
  Meta m = sample_meta();
  const std::string c = canonical_string(m, 1795140312, m.sha256);
  CHECK_EQ(c, std::string("hermes-gadget/v1|note|hg-0123456789abcdef|1795140312|2026-11-20T02:05:12Z|8|a3f1|"
                          "hg-0123456789abcdef-20261120T020512-0001"));
  m.idempotency_key.clear();
  m.note_id.clear();
  CHECK_EQ(canonical_string(m, 1, "ab"),
           std::string("hermes-gadget/v1|note|hg-0123456789abcdef|1|2026-11-20T02:05:12Z|8|ab"));
}

TEST("the multipart body is audio first, then the wire fields, and its length is exact") {
  const Meta m = sample_meta();
  Request r;
  CHECK(build_request(m, "recording.wav", r));
  // The boundary is deterministic: a retry resends the very same bytes.
  Request again;
  CHECK(build_request(m, "recording.wav", again));
  CHECK_EQ(again.boundary, r.boundary);
  CHECK_EQ(again.head, r.head);

  CHECK_EQ(r.content_type(), std::string("multipart/form-data; boundary=") + r.boundary);
  CHECK_EQ(r.content_length(1000), r.head.size() + 1000 + r.tail.size());
  CHECK(r.head.substr(0, r.boundary.size() + 2) == "--" + r.boundary);
  // The head carries the audio part and nothing after its blank line: the
  // audio bytes follow immediately.
  CHECK(r.head.find("name=\"audio\"; filename=\"recording.wav\"") != std::string::npos);
  CHECK(r.head.substr(r.head.size() - 4) == "\r\n\r\n");
  // The audio part's content is closed by CRLF before the next boundary.
  CHECK(r.tail.rfind("\r\n--" + r.boundary, 0) == 0);
  CHECK(r.tail.find("name=\"device_id\"") != std::string::npos);
  CHECK(r.tail.find("name=\"recorded_at\"") != std::string::npos);
  CHECK(r.tail.find("name=\"duration_seconds\"") != std::string::npos);
  CHECK(r.tail.find("name=\"idempotency_key\"") != std::string::npos);
  CHECK(r.tail.find("name=\"checksum\"") != std::string::npos);
  // Field order is the contract's table order.
  CHECK(r.tail.find("device_id") < r.tail.find("recorded_at"));
  CHECK(r.tail.find("recorded_at") < r.tail.find("duration_seconds"));
  CHECK(r.tail.find("duration_seconds") < r.tail.find("idempotency_key"));
  // The values are the note.json strings, verbatim.
  CHECK(r.tail.find(m.device_id) != std::string::npos);
  CHECK(r.tail.find(m.recorded_at) != std::string::npos);
  // And the body closes with the closing boundary.
  CHECK(r.tail.substr(r.tail.size() - (r.boundary.size() + 6)) == "--" + r.boundary + "--\r\n");
  // Without a checksum the part is absent, not empty: the server treats an
  // empty checksum as a mismatch.
  Meta no_sha = m;
  no_sha.sha256.clear();
  Request bare;
  CHECK(build_request(no_sha, "recording.wav", bare));
  CHECK(bare.tail.find("checksum") == std::string::npos);
  // An uploadable note needs an id, a timestamp and a duration in range.
  Meta bad = m;
  bad.duration_s = 0;
  Request never;
  CHECK(!build_request(bad, "recording.wav", never));
}

TEST("the store keeps a note pending only once note.json is committed") {
  TempDir dir;
  Store store(dir.path);
  CHECK(store.ensure());
  CHECK(store.count(NoteState::Pending) == 0);

  const Meta m = sample_meta();
  std::string error;
  CHECK(store.create_note(m.note_id, error));
  // Audio written, metadata not: not a note yet.
  const std::string part = store.audio_path(NoteState::Pending, m.note_id) + ".part";
  FILE* f = std::fopen(part.c_str(), "wb");
  CHECK(f != nullptr);
  if (f) std::fclose(f);
  auto ids = store.pending_ids();
  CHECK(ids.empty());

  CHECK(store.write_meta(m.note_id, m, error));
  ids = store.pending_ids();
  CHECK_EQ(ids.size(), size_t(1));
  CHECK_EQ(ids[0], m.note_id);
  // The commit is a rename: no .part file is left behind.
  struct stat st{};
  CHECK(stat((store.meta_path(NoteState::Pending, m.note_id) + ".part").c_str(), &st) != 0);
  Meta back;
  CHECK(store.read_meta(m.note_id, back));
  CHECK_EQ(back.note_id, m.note_id);
  CHECK_EQ(store.pending_bytes(), uint32_t(0));  // only the .part exists
  CHECK(store.count(NoteState::Pending) == 1);
}

TEST("a note moves pending -> sent or failed, and sent/ is pruned oldest first") {
  TempDir dir;
  Store store(dir.path);
  CHECK(store.ensure());
  std::vector<std::string> ids;
  for (unsigned i = 1; i <= 4; ++i) {
    Meta m = sample_meta();
    m.note_id = make_note_id(m.device_id, 1795140312 + static_cast<int64_t>(i), i);
    std::string error;
    CHECK(store.create_note(m.note_id, error));
    CHECK(store.write_meta(m.note_id, m, error));
    ids.push_back(m.note_id);
  }
  CHECK(store.count(NoteState::Pending) == 4);
  CHECK(store.move(ids[0], NoteState::Pending, NoteState::Sent));
  CHECK(store.count(NoteState::Pending) == 3);
  CHECK(store.count(NoteState::Sent) == 1);
  CHECK(store.move(ids[1], NoteState::Pending, NoteState::Failed));
  CHECK(store.count(NoteState::Failed) == 1);
  // Moving again is a no-op, not a lost note.
  CHECK(store.move(ids[0], NoteState::Pending, NoteState::Sent));
  CHECK(store.count(NoteState::Sent) == 1);
  // The old id still reads wherever it lives now.
  Meta back;
  CHECK(store.read_meta(ids[1], back));

  // Prune keeps the newest entries (ids sort by time).
  for (unsigned i = 0; i < 3; ++i) {
    CHECK(store.move(ids[static_cast<size_t>(i == 0 ? 2 : i == 1 ? 3 : 0)], NoteState::Pending, NoteState::Sent));
  }
  CHECK_EQ(store.prune_sent(1), uint32_t(2));
  CHECK_EQ(store.count(NoteState::Sent), uint32_t(1));
  // The newest one survived.
  CHECK_EQ(store.list(NoteState::Sent)[0], ids[3]);
}

TEST("a note recorded before the clock was set is uploaded stamped with the time it is sent") {
  // The board has no RTC: this is a note from 1970-01-01T00:24:37Z, taken on a
  // card that had never synced time (hardware run, t_3d3c3f8d).
  Meta m = sample_meta();
  m.note_id = "hg-0123456789abcdef-19700101T002437-0002";
  m.idempotency_key = m.note_id;
  m.recorded_at = "1970-01-01T00:24:37Z";
  m.created_ms = 1477000;

  bool restamped = false;
  const Meta wire = stamped_for_upload(m, 1795140312, &restamped);  // 2026-11-20T02:05:12Z
  CHECK(restamped);
  CHECK_EQ(wire.recorded_at, std::string("2026-11-20T02:05:12Z"));
  // What dedupe rests on never moves: the key, the id, the audio's digest.
  CHECK_EQ(wire.note_id, m.note_id);
  CHECK_EQ(wire.idempotency_key, m.idempotency_key);
  CHECK_EQ(wire.sha256, m.sha256);
  CHECK_EQ(wire.duration_s, m.duration_s);
  CHECK_EQ(wire.bytes, m.bytes);
  // The vault's filename comes from recorded_at, so it stops saying 1970 ...
  CHECK(wire.recorded_at.find("1970") == std::string::npos);
  // ... and the request carries the new stamp: body and MAC alike.
  Request r;
  CHECK(build_request(wire, "recording.wav", r));
  CHECK(r.tail.find("2026-11-20T02:05:12Z") != std::string::npos);
  CHECK(r.tail.find("1970-01-01T00:24:37Z") == std::string::npos);
  // ... and the MAC covers the new stamp, not the old one (the note id in the
  // canonical string keeps its 1970 date on purpose: the id is the key).
  const std::string canonical = canonical_string(wire, 1795140312, wire.sha256);
  CHECK(canonical.find("2026-11-20T02:05:12Z") != std::string::npos);
  CHECK(canonical.find("1970-01-01T00:24:37Z") == std::string::npos);
}

TEST("a plausible stamp is never re-stamped, and an unset clock stamps nothing") {
  const Meta m = sample_meta();  // recorded 2026-11-20T02:05:12Z
  bool restamped = true;
  const Meta same = stamped_for_upload(m, 1795300000, &restamped);
  CHECK(!restamped);
  CHECK_EQ(same.recorded_at, m.recorded_at);  // byte-identical, as the retries need

  // The clock is still 1970: re-stamping would only write a second 1970 stamp.
  Meta old = m;
  old.recorded_at = "1970-01-01T00:24:37Z";
  restamped = true;
  const Meta kept = stamped_for_upload(old, 1477011, &restamped);
  CHECK(!restamped);
  CHECK_EQ(kept.recorded_at, old.recorded_at);

  // A stamp that is not ours at all (a torn or foreign string) is replaced too:
  // it would only be answered 422.
  Meta torn = m;
  torn.recorded_at = "20/11/2026 02:05";
  restamped = false;
  const Meta fixed = stamped_for_upload(torn, 1795140312, &restamped);
  CHECK(restamped);
  CHECK_EQ(fixed.recorded_at, std::string("2026-11-20T02:05:12Z"));
}

TEST("a timestamp counts as a time only when it is really one from 2024 on") {
  CHECK(stamp_plausible("2024-01-01T00:00:00Z"));  // the boundary is trusted
  CHECK(stamp_plausible("2026-11-20T02:05:12Z"));
  CHECK(!stamp_plausible("2023-12-31T23:59:59Z"));
  CHECK(!stamp_plausible("1970-01-01T00:24:37Z"));
  CHECK(!stamp_plausible(""));
  CHECK(!stamp_plausible("2026-11-20T02:05:12+00:00"));  // an offset is not this shape
  CHECK(!stamp_plausible("2026-11-20 02:05:12Z"));
  CHECK(!stamp_plausible("2026-11-20T02:05Z"));
  CHECK(!stamp_plausible("202_6-11-20T02:05:12Z"));
  // A shape with an impossible month is not a time the server would accept.
  CHECK(!stamp_plausible("2026-13-20T02:05:12Z"));
  CHECK(!stamp_plausible("2026-11-20T25:05:12Z"));

  // The id says the same thing without opening note.json.
  CHECK(note_id_undated("hg-0123456789abcdef-19700101T002437-0002"));
  CHECK(!note_id_undated("hg-0123456789abcdef-20261120T020512-0001"));
  CHECK(note_id_undated(make_note_id("hg-0123456789abcdef", 1477017, 3)));
  CHECK(!note_id_undated(make_note_id("hg-0123456789abcdef", 1795140312, 3)));
  CHECK(!note_id_undated("nonsense"));  // not an id: claims nothing
}

TEST("a recording becomes a WAV file plus note.json, and an abort leaves nothing") {
  TempDir dir;
  Store store(dir.path);
  CHECK(store.ensure());
  Meta m = sample_meta();
  m.note_id = make_note_id(m.device_id, 1795140312, 7);

  Capture capture;
  std::string error;
  CHECK(capture.start(store, m.note_id, 300, error));
  std::vector<int16_t> block(2400, 1000);  // 100 ms at 24 kHz
  for (int i = 0; i < 10; ++i) capture.feed(block.data(), block.size());
  // 24000 samples at 4 bits each: 11 whole blocks are on the card before the
  // tail block is flushed by finish().
  CHECK_EQ(capture.bytes(), uint32_t(11 * kAdpcmBlockAlign));
  CHECK_EQ(capture.seconds(), 1u);
  CHECK(capture.finish(m, error));

  const std::string wav = store.audio_path(NoteState::Pending, m.note_id);
  struct stat st{};
  CHECK(stat(wav.c_str(), &st) == 0);
  // 11 full blocks plus a short tail block: 4 header bytes + a nibble a sample.
  const uint32_t tail = 4u + (24000u - 11u * kAdpcmSamplesPerBlock - 1u) / 2u;
  CHECK_EQ(m.bytes, uint32_t(11 * kAdpcmBlockAlign + tail));
  CHECK_EQ(static_cast<uint32_t>(st.st_size), kWavHeaderBytes + m.bytes);
  CHECK(stat((wav + ".part").c_str(), &st) != 0);
  CHECK_EQ(m.duration_s, 1u);

  const std::string bytes = read_file(wav);
  CHECK(bytes.size() == kWavHeaderBytes + m.bytes);
  CHECK(bytes.compare(0, 4, "RIFF") == 0);
  // The header was patched at the end: the data size in it matches the file.
  const uint32_t data_size = uint32_t(uint8_t(bytes[44])) | (uint32_t(uint8_t(bytes[45])) << 8) |
                             (uint32_t(uint8_t(bytes[46])) << 16) | (uint32_t(uint8_t(bytes[47])) << 24);
  CHECK_EQ(data_size, m.bytes);

  // An aborted recording leaves no folder behind.
  Meta other = m;
  other.note_id = make_note_id(m.device_id, 1795140400, 8);
  Capture abandoned;
  CHECK(abandoned.start(store, other.note_id, 300, error));
  abandoned.feed(block.data(), block.size());
  abandoned.abort();
  CHECK(stat(store.note_dir(NoteState::Pending, other.note_id).c_str(), &st) != 0);
}

TEST("a recording stops at its cap, never past a whole block") {
  TempDir dir;
  Store store(dir.path);
  CHECK(store.ensure());
  Meta m = sample_meta();
  m.note_id = make_note_id(m.device_id, 1795140312, 9);
  Capture capture;
  std::string error;
  CHECK(capture.start(store, m.note_id, 10, error));  // 10 s cap = 120000 bytes
  std::vector<int16_t> block(24000, 5);               // one second
  for (int i = 0; i < 12; ++i) capture.feed(block.data(), block.size());
  CHECK(capture.full());
  // The cap lands on a block boundary: 117 blocks is the most that fits in
  // 120000 bytes, and the next block would overrun it.
  CHECK_EQ(capture.bytes(), uint32_t(117 * kAdpcmBlockAlign));
  CHECK(capture.finish(m, error));
  CHECK_EQ(m.duration_s, 10u);
  CHECK(store.discard(NoteState::Pending, m.note_id));
  CHECK_EQ(store.count(NoteState::Pending), 0u);
}

TEST("a note past the old 15 minute and 32 MiB caps keeps its real length") {
  // 1200 s at 24 kHz IMA ADPCM is 14.4 MB. It was 57.6 MB as PCM16: past the old
  // kMaxDurationS (900 s) and the old kMaxNoteBytes (32 MiB) both, which is why
  // this note used to be cut short twice over. A 24 h cap must pass it whole -
  // and ADPCM now keeps it well under the old size ceiling too.
  TempDir dir;
  Store store(dir.path);
  CHECK(store.ensure());
  Meta m = sample_meta();
  m.note_id = make_note_id(m.device_id, 1795140712, 12);
  Capture capture;
  std::string error;
  CHECK(capture.start(store, m.note_id, kMaxDurationS, error));  // 86400 s ceiling
  std::vector<int16_t> second(kSampleRate, 7);                  // one second at 24 kHz
  for (int i = 0; i < 1200; ++i) capture.feed(second.data(), second.size());
  CHECK(!capture.full());  // 20 min is nowhere near the byte ceiling
  CHECK(capture.finish(m, error));
  CHECK_EQ(m.duration_s, 1200u);  // not clamped to 900
  // Half a byte a sample, plus one short tail block.
  const uint32_t blocks = 1200u * kSampleRate / kAdpcmSamplesPerBlock;
  CHECK_EQ(m.bytes, uint32_t(blocks * kAdpcmBlockAlign +
                             (4u + (1200u * kSampleRate - blocks * kAdpcmSamplesPerBlock) / 2u)));
  CHECK(m.bytes < 32u * 1024u * 1024u);  // a quarter of what PCM16 cost
  CHECK_EQ(capture.seconds(), 1200u);  // the wav_seconds the screen reports
  CHECK(store.discard(NoteState::Pending, m.note_id));
}

TEST("the per-note ceiling and the duration ceiling are the hub's numbers too") {
  // plugin/protocol.py NOTE_MAX_BYTES / NOTE_DURATION_MAX. Both sides must carry
  // the same numbers: a device-accepted note has to be ingestible unchanged.
  CHECK_EQ(kMaxNoteBytes, size_t(2ull * 1024ull * 1024ull * 1024ull));
  CHECK_EQ(kMaxDurationS, 24u * 60u * 60u);
  CHECK_EQ(kMinDurationS, 1u);
  // The 24 h time cap never binds before the byte cap does (12.4 h at 48 KB/s),
  // so the ceiling a user meets is the file size, not a stopwatch.
  CHECK(uint64_t(kMaxDurationS) * kSampleRate * kChannels * 2u > uint64_t(kMaxNoteBytes));
  // A note's file stops short of the ceiling by the multipart head and tail: the
  // device HTTP stack declares the body length as a signed int, so a 2 GiB body
  // would go out as a negative Content-Length.
  CHECK(kMaxNoteFileBytes < kMaxNoteBytes);
  CHECK(kMaxNoteFileBytes + 64ull * 1024ull == kMaxNoteBytes);
  CHECK(kMaxNoteFileBytes < 2147483647ull);  // INT32_MAX, with room for the framing
}

TEST("a note's budget is the card's free space less the reserve, capped at the ceiling") {
  // 256 MB is the room a note may not spend: a card with that much free (or
  // less) has no room for a recording at all.
  CHECK_EQ(note_budget_bytes(0), uint64_t(0));
  CHECK_EQ(note_budget_bytes(kNoteReserveBytes), uint64_t(0));
  CHECK_EQ(note_budget_bytes(kNoteReserveBytes + 1), uint64_t(0));  // not a whole sample
  // 300 MB free is 44 MB of note: about fifteen minutes of 16-bit mono.
  CHECK_EQ(note_budget_bytes(300ull * 1024ull * 1024ull), uint64_t(44ull * 1024ull * 1024ull));
  // A roomy card is held to the per-note ceiling, and never past what one upload
  // can declare.
  CHECK_EQ(note_budget_bytes(64ull * 1024ull * 1024ull * 1024ull), kMaxNoteFileBytes);
  // The reserve is spent first: 2 GiB free is a 1.75 GiB note, and only a card
  // with the ceiling plus the reserve free is held to kMaxNoteFileBytes.
  CHECK_EQ(note_budget_bytes(kMaxNoteBytes), uint64_t(kMaxNoteBytes - kNoteReserveBytes));
  CHECK_EQ(note_budget_bytes(4ull * 1024ull * 1024ull * 1024ull), kMaxNoteFileBytes);
  // Always a whole ADPCM block, so the count describes a file that is blocks.
  CHECK_EQ(note_budget_bytes(300ull * 1024ull * 1024ull + 1) % kAdpcmBlockAlign, uint64_t(0));
}

TEST("a note started on a nearly full card is capped by the card, and commits what it holds") {
  // The card decision, without a card: 300 MB free is a 44 MB note, and the
  // capture says so before the first sample.
  TempDir dir;
  Store store(dir.path);
  CHECK(store.ensure());
  Meta m = sample_meta();
  m.note_id = make_note_id(m.device_id, 1795140312, 21);
  Capture capture;
  std::string error;
  CHECK(capture.start(store, m.note_id, kMaxDurationS, 300ull * 1024ull * 1024ull, error));
  CHECK_EQ(capture.budget_bytes(), uint64_t(44ull * 1024ull * 1024ull));
  // 44 MiB at 12 KB/s (4 bits a sample at 24 kHz) is just over an hour.
  CHECK_EQ(capture.cap_seconds(), 3832u);
  // Feed past the budget: the capture lands exactly on it and says it is full.
  // 4000 s of audio is 48 MB as PCM16 - past the 44 MiB cap - and 24 MB as
  // ADPCM, so the feeds go well past what the budget allows either way.
  std::vector<int16_t> second(kSampleRate, 300);  // one second at 24 kHz
  for (int i = 0; i < 4000; ++i) capture.feed(second.data(), second.size());
  CHECK(capture.full());
  CHECK_EQ(capture.budget_bytes(), uint64_t(44ull * 1024ull * 1024ull));
  CHECK_EQ(capture.bytes(), uint32_t(44ull * 1024ull * 1024ull));
  CHECK(capture.finish(m, error));
  CHECK_EQ(m.bytes, uint32_t(44ull * 1024ull * 1024ull));
  CHECK_EQ(m.duration_s, 3832u);  // the real length, not the setting's 24 h
  // The header agrees with the file: the note is whole, and playable.
  const std::string wav = read_file(store.audio_path(NoteState::Pending, m.note_id));
  CHECK_EQ(wav.size(), size_t(kWavHeaderBytes + 44ull * 1024ull * 1024ull));
  CHECK(wav.compare(0, 4, "RIFF") == 0);
  CHECK_EQ(uint32_t(uint8_t(wav[44])) | (uint32_t(uint8_t(wav[45])) << 8) |
               (uint32_t(uint8_t(wav[46])) << 16) | (uint32_t(uint8_t(wav[47])) << 24),
           uint32_t(44ull * 1024ull * 1024ull));
  struct stat st{};
  CHECK(stat((store.audio_path(NoteState::Pending, m.note_id) + ".part").c_str(), &st) != 0);
  CHECK(store.discard(NoteState::Pending, m.note_id));
}

TEST("a volume that will not answer is not read as a full card") {
  // The bug this pins: ESP-IDF's FAT VFS has no statvfs, so asking it returned
  // "0 bytes free" and a note on a card with 62 GB free was refused as full.
  // `free_bytes` now answers both "how much" and "did the volume say", and a
  // volume that says nothing must not be mistaken for a full one.
  TempDir dir;
  Store store(dir.path);
  CHECK(store.ensure());
  uint64_t free_now = 1;
  CHECK(store.free_bytes(free_now));
  CHECK(free_now > 0);

  Store no_root("");  // no tree, so nothing to ask
  free_now = 1;
  CHECK(!no_root.free_bytes(free_now));
  CHECK_EQ(free_now, uint64_t(0));

  Store unmounted("/nonexistent-volume-hg-test");
  CHECK(!unmounted.free_bytes(free_now));

  // A start whose volume cannot answer is not the reserve's refusal: it goes on
  // to create the note, and it is the card that has the last word.
  Meta m = sample_meta();
  m.note_id = make_note_id(m.device_id, 1795140312, 27);
  Capture capture;
  std::string error;
  CHECK(!capture.start(no_root, m.note_id, kMaxDurationS, 0, error));
  CHECK(error.find("almost full") == std::string::npos);
  CHECK_EQ(capture.budget_bytes(), uint64_t(0));
}

TEST("a card with no room past the reserve starts no note at all") {
  TempDir dir;
  Store store(dir.path);
  CHECK(store.ensure());
  Meta m = sample_meta();
  m.note_id = make_note_id(m.device_id, 1795140312, 22);
  Capture capture;
  std::string error;
  CHECK(!capture.start(store, m.note_id, kMaxDurationS, kNoteReserveBytes, error));
  CHECK(!error.empty());
  CHECK(!capture.active());
  // Nothing was created: a refused note leaves no folder to clean up.
  struct stat st{};
  CHECK(stat(store.note_dir(NoteState::Pending, m.note_id).c_str(), &st) != 0);
}

TEST("a card that fills mid-note commits what it holds instead of failing the note") {
  // The volume fills under the write: every byte past the limit is refused the
  // way FAT refuses one. RLIMIT_FSIZE is the host's equivalent of a volume
  // without space (EFBIG), and the capture must keep the audio it got.
  TempDir dir;
  Store store(dir.path);
  CHECK(store.ensure());
  Meta m = sample_meta();
  m.note_id = make_note_id(m.device_id, 1795140312, 23);
  Capture capture;
  std::string error;
  CHECK(capture.start(store, m.note_id, kMaxDurationS, 4ull * 1024ull * 1024ull * 1024ull, error));  // roomy

  struct rlimit old_limit{};
  CHECK(getrlimit(RLIMIT_FSIZE, &old_limit) == 0);
  struct sigaction old_action{};
  struct sigaction ignore{};
  ignore.sa_handler = SIG_IGN;
  sigemptyset(&ignore.sa_mask);
  CHECK(sigaction(SIGXFSZ, &ignore, &old_action) == 0);
  struct rlimit limit = old_limit;
  limit.rlim_cur = kWavHeaderBytes + 96000;  // the header and about eight seconds
  CHECK(setrlimit(RLIMIT_FSIZE, &limit) == 0);

  std::vector<int16_t> second(kSampleRate, 400);
  for (int i = 0; i < 30; ++i) capture.feed(second.data(), second.size());
  // The capture stopped on its own, and says why.
  CHECK(capture.full());
  CHECK(capture.space_out());
  const bool committed = capture.finish(m, error);
  const int saved_errno = errno;

  CHECK(setrlimit(RLIMIT_FSIZE, &old_limit) == 0);
  sigaction(SIGXFSZ, &old_action, nullptr);

  CHECK(committed);  // the note exists: the point of the card filling
  CHECK(error.empty());
  CHECK(m.bytes > 0);
  CHECK(m.bytes <= 96000 + 2);
  CHECK(m.bytes < uint32_t(30u * kSampleRate * 2u));  // short, and honest about it
  CHECK_EQ(m.duration_s, 8u);
  const std::string wav = read_file(store.audio_path(NoteState::Pending, m.note_id));
  CHECK_EQ(wav.size(), size_t(kWavHeaderBytes + m.bytes));
  // The header names the bytes the file really holds, so the note plays.
  CHECK_EQ(uint32_t(uint8_t(wav[44])) | (uint32_t(uint8_t(wav[45])) << 8) |
               (uint32_t(uint8_t(wav[46])) << 16) | (uint32_t(uint8_t(wav[47])) << 24),
           m.bytes);
  struct stat part{};
  CHECK(stat((store.audio_path(NoteState::Pending, m.note_id) + ".part").c_str(), &part) != 0);
  (void)saved_errno;
  CHECK(store.discard(NoteState::Pending, m.note_id));
}

namespace {

bool path_exists(const std::string& path) {
  struct stat st{};
  return stat(path.c_str(), &st) == 0;
}

void write_bytes(const std::string& path, const void* data, size_t len) {
  FILE* f = std::fopen(path.c_str(), "wb");
  CHECK(f != nullptr);
  if (!f) return;
  std::fwrite(data, 1, len, f);
  std::fclose(f);
}

void write_stub(const std::string& path, const char* text) { write_bytes(path, text, std::strlen(text)); }

// A note as a finished recording leaves it: a WAV header with one sample of
// audio beside the committed note.json, so the uploader would take it.
bool make_note(Store& store, const std::string& id) {
  std::string error;
  if (!store.create_note(id, error)) return false;
  uint8_t wav[45] = {};
  wav_header(wav, 1);
  wav[44] = 0x80;
  write_bytes(store.audio_path(NoteState::Pending, id), wav, sizeof(wav));
  Meta m = sample_meta();
  m.note_id = id;
  m.idempotency_key = id;
  return store.write_meta(id, m, error);
}

}  // namespace

TEST("a note whose recording is missing or empty is quarantined, not retried") {
  TempDir dir;
  Store store(dir.path);
  CHECK(store.ensure());
  const std::string id = make_note_id("hg-0123456789abcdef", 1795140312, 11);

  // A recording that never left its audio behind: note.json is committed and
  // there is no recording.wav. The board produced this from an interrupted
  // test recording (t_29cf3afb), and it used to be rescanned every pass.
  std::string error;
  CHECK(store.create_note(id, error));
  Meta m = sample_meta();
  m.note_id = id;
  m.idempotency_key = id;
  CHECK(store.write_meta(id, m, error));
  CHECK_EQ(store.pending_ids().size(), size_t(1));  // it *is* pending: that is the trap
  CHECK_EQ(store.audio_bytes(NoteState::Pending, id), uint64_t(0));
  CHECK_EQ(store.pending_bytes(), uint32_t(0));     // `notes status` printed "0 B queued"
  CHECK(plan_upload(store.audio_bytes(NoteState::Pending, id)) == QueueAction::Quarantine);

  // A bare 44-byte WAV header is no audio either: the uploader refuses it, so
  // the queue must not hand it over and then requeue it (t_69b49f34).
  uint8_t header[44] = {};
  wav_header(header, 0);
  write_bytes(store.audio_path(NoteState::Pending, id), header, sizeof(header));
  CHECK_EQ(store.audio_bytes(NoteState::Pending, id), uint64_t(44));
  CHECK(plan_upload(store.audio_bytes(NoteState::Pending, id)) == QueueAction::Quarantine);

  // The queue's answer is one move to failed/, which is terminal: the next
  // scan of pending/ no longer sees the note at all.
  CHECK(store.move(id, NoteState::Pending, NoteState::Failed));
  CHECK(store.pending_ids().empty());
  CHECK_EQ(store.count(NoteState::Pending), uint32_t(0));
  CHECK_EQ(store.count(NoteState::Failed), uint32_t(1));

  // One sample past the header is a note the uploader takes, and it stays
  // pending until the server answers.
  const std::string good = make_note_id("hg-0123456789abcdef", 1795140313, 12);
  CHECK(make_note(store, good));
  CHECK_EQ(store.audio_bytes(NoteState::Pending, good), uint64_t(45));
  CHECK(plan_upload(store.audio_bytes(NoteState::Pending, good)) == QueueAction::Upload);
  CHECK_EQ(store.pending_ids().size(), size_t(1));
}

TEST("a capture under a quarter second is discarded: no file, no note.json, no pending row") {
  TempDir dir;
  Store store(dir.path);
  CHECK(store.ensure());
  Meta m = sample_meta();
  m.note_id = make_note_id(m.device_id, 1795140312, 31);

  // A tap let go after one 100 ms block: 2400 samples, which is one whole ADPCM
  // block on the card and 359 samples still in hand - under the quarter second
  // the store keeps, so the note is discarded.
  Capture capture;
  std::string error;
  CHECK(capture.start(store, m.note_id, 300, error));
  std::vector<int16_t> block(2400, 900);  // 100 ms at 24 kHz
  capture.feed(block.data(), block.size());
  CHECK_EQ(capture.bytes(), uint32_t(kAdpcmBlockAlign));
  CHECK(!capture.finish(m, error));
  CHECK(capture.discarded());  // the object's answer: not a card fault
  CHECK_EQ(error, std::string("no audio"));
  struct stat st{};
  CHECK(stat(store.audio_path(NoteState::Pending, m.note_id).c_str(), &st) != 0);
  CHECK(stat((store.audio_path(NoteState::Pending, m.note_id) + ".part").c_str(), &st) != 0);
  CHECK(stat(store.meta_path(NoteState::Pending, m.note_id).c_str(), &st) != 0);
  CHECK(stat(store.note_dir(NoteState::Pending, m.note_id).c_str(), &st) != 0);
  CHECK_EQ(store.count(NoteState::Pending), uint32_t(0));  // nothing reached the card
  CHECK_EQ(store.pending_ids().size(), size_t(0));         // nothing reached the queue
  CHECK_EQ(store.pending_bytes(), uint32_t(0));

  // A capture with no samples at all takes the same path: a bare 44-byte header
  // is not a note, and the card is never blamed for it.
  Meta bare = m;
  bare.note_id = make_note_id(m.device_id, 1795140313, 32);
  Capture silent;
  CHECK(silent.start(store, bare.note_id, 300, error));
  CHECK(!silent.finish(bare, error));
  CHECK(silent.discarded());
  CHECK(stat(store.note_dir(NoteState::Pending, bare.note_id).c_str(), &st) != 0);
  CHECK_EQ(store.count(NoteState::Pending), uint32_t(0));

  // The flag belongs to the capture that set it: the next start is a fresh
  // recording, not a carried-over discard.
  CHECK(silent.start(store, bare.note_id, 300, error));
  CHECK(!silent.discarded());
  silent.abort();
}

TEST("a capture under the stop line is discarded, never committed") {
  // The rule is `data_bytes < kMinNoteDataBytes`, now 3000 bytes (0.25 s of 4-bit
  // audio at 24 kHz). Two whole blocks plus a short tail is 2,911: under the
  // line, so it is discarded. This side catches the line being lowered.
  TempDir dir;
  Store store(dir.path);
  CHECK(store.ensure());
  Meta m = sample_meta();
  m.note_id = make_note_id(m.device_id, 1795140312, 34);

  Capture capture;
  std::string error;
  CHECK(capture.start(store, m.note_id, 300, error));
  std::vector<int16_t> under(5800, 800);  // two blocks, 1,718 samples in hand
  capture.feed(under.data(), under.size());
  CHECK_EQ(capture.bytes(), uint32_t(2 * kAdpcmBlockAlign));
  CHECK(!capture.finish(m, error));
  CHECK(capture.discarded());
  CHECK_EQ(error, std::string("no audio"));
  CHECK_EQ(store.count(NoteState::Pending), uint32_t(0));
  CHECK_EQ(store.count(NoteState::Failed), uint32_t(0));
  CHECK_EQ(store.pending_ids().size(), size_t(0));
  struct stat st{};
  CHECK(stat(store.note_dir(NoteState::Pending, m.note_id).c_str(), &st) != 0);
}

TEST("the shortest note finish() keeps is past the uploader's no-audio line, so its sweep never fires") {
  // The two lines that meet here: a capture under kMinNoteDataBytes is discarded
  // at stop, and kMinAudioBytes is the uploader's own "no recording" line whose
  // quarantine sweep moves a pending note to failed/. As long as the stop line
  // is above the sweep line, a note that exists was never empty.
  CHECK_EQ(kMinNoteDataBytes, uint32_t(3000));  // 0.25 s of ADPCM at 24 kHz
  CHECK(kMinNoteDataBytes > kMinAudioBytes);
  CHECK(plan_upload(44 + kMinNoteDataBytes) == QueueAction::Upload);

  TempDir dir;
  Store store(dir.path);
  CHECK(store.ensure());
  Meta m = sample_meta();
  m.note_id = make_note_id(m.device_id, 1795140312, 33);
  Capture capture;
  std::string error;
  CHECK(capture.start(store, m.note_id, 300, error));
  std::vector<int16_t> block(7200, 700);  // 0.3 s: three whole blocks and a tail
  capture.feed(block.data(), block.size());
  CHECK_EQ(capture.bytes(), uint32_t(3 * kAdpcmBlockAlign));
  CHECK(capture.finish(m, error));  // past the line: kept
  CHECK(!capture.discarded());
  const uint32_t tail_samples = 7200u - 3u * kAdpcmSamplesPerBlock;
  CHECK_EQ(m.bytes, uint32_t(3 * kAdpcmBlockAlign + 4u + (tail_samples - 1u) / 2u));
  CHECK_EQ(m.duration_s, 1u);  // the contract's floor, never 0

  // note.json is the commit (the mode writes it after finish()), so a note that
  // exists is one the sweep takes.
  CHECK(store.write_meta(m.note_id, m, error));
  CHECK_EQ(store.pending_ids().size(), size_t(1));
  const uint64_t file = store.audio_bytes(NoteState::Pending, m.note_id);
  CHECK_EQ(file, uint64_t(kWavHeaderBytes + m.bytes));
  CHECK(plan_upload(file) == QueueAction::Upload);  // not Quarantine: no move to failed/
  CHECK_EQ(store.count(NoteState::Failed), uint32_t(0));
}

TEST("delete removes a note's audio, then its note.json, then the folder") {
  TempDir dir;
  Store store(dir.path);
  CHECK(store.ensure());
  const std::string id = make_note_id("hg-0123456789abcdef", 1795140312, 1);
  const std::string other = make_note_id("hg-0123456789abcdef", 1795140313, 2);
  CHECK(make_note(store, id));
  CHECK(make_note(store, other));
  CHECK_EQ(store.count(NoteState::Pending), uint32_t(2));

  NoteState from = NoteState::Sent;
  CHECK(store.erase(id, &from));
  CHECK(from == NoteState::Pending);
  CHECK(!path_exists(store.note_dir(NoteState::Pending, id)));
  CHECK(!path_exists(store.audio_path(NoteState::Pending, id)));
  // The neighbour is untouched, and so is its metadata.
  CHECK(path_exists(store.audio_path(NoteState::Pending, other)));
  const auto left = store.pending_ids();
  CHECK_EQ(left.size(), size_t(1));
  CHECK_EQ(left[0], other);
  // Deleting it again is "unknown", not a second removal or a crash.
  CHECK(!store.erase(id));
}

TEST("a failed note deletes one at a time, and --failed empties the folder") {
  TempDir dir;
  Store store(dir.path);
  CHECK(store.ensure());
  std::vector<std::string> failed;
  for (unsigned i = 1; i <= 3; ++i) {
    const std::string id = make_note_id("hg-0123456789abcdef", 1795140312 + static_cast<int64_t>(i), i);
    CHECK(make_note(store, id));
    CHECK(store.move(id, NoteState::Pending, NoteState::Failed));
    failed.push_back(id);
  }
  const std::string pending = make_note_id("hg-0123456789abcdef", 1795140400, 9);
  CHECK(make_note(store, pending));
  const std::string sent = make_note_id("hg-0123456789abcdef", 1795140401, 10);
  CHECK(make_note(store, sent));
  CHECK(store.move(sent, NoteState::Pending, NoteState::Sent));

  // One by hand: the store finds it in failed/ without being told where.
  NoteState from = NoteState::Pending;
  CHECK(store.erase(failed[0], &from));
  CHECK(from == NoteState::Failed);
  CHECK_EQ(store.count(NoteState::Failed), uint32_t(2));

  // The rest of the folder in one go.
  CHECK_EQ(store.erase_failed(), uint32_t(2));
  CHECK_EQ(store.count(NoteState::Failed), uint32_t(0));
  CHECK(!path_exists(store.note_dir(NoteState::Failed, failed[1])));
  CHECK(!path_exists(store.note_dir(NoteState::Failed, failed[2])));
  // pending/ and sent/ are not what --failed touches.
  CHECK_EQ(store.count(NoteState::Pending), uint32_t(1));
  CHECK_EQ(store.count(NoteState::Sent), uint32_t(1));
  CHECK_EQ(store.erase_failed(), uint32_t(0));  // already empty
}

TEST("notes prune deletes empty pending and failed rows, and keeps every note with audio") {
  TempDir dir;
  Store store(dir.path);
  CHECK(store.ensure());
  std::string error;

  // What the card held while this bug was live: a pending note with note.json
  // and no recording.wav (the "0 B queued" row, 00:00 OF 0:00 on the glass), one
  // with nothing but the 44-byte header, the same two under failed/, and a dead
  // folder that never got its note.json.
  const std::string empty_pending = make_note_id("hg-0123456789abcdef", 1795140312, 41);
  const std::string header_pending = make_note_id("hg-0123456789abcdef", 1795140313, 42);
  const std::string empty_failed = make_note_id("hg-0123456789abcdef", 1795140314, 43);
  const std::string header_failed = make_note_id("hg-0123456789abcdef", 1795140315, 44);
  const std::string half_pending = make_note_id("hg-0123456789abcdef", 1795140316, 45);
  const std::string good_pending = make_note_id("hg-0123456789abcdef", 1795140317, 46);
  for (const std::string* id : {&empty_pending, &header_pending, &empty_failed, &header_failed}) {
    CHECK(store.create_note(*id, error));
    Meta m = sample_meta();
    m.note_id = *id;
    m.idempotency_key = *id;
    CHECK(store.write_meta(*id, m, error));
  }
  uint8_t header[44] = {};
  wav_header(header, 0);
  CHECK(store.move(empty_failed, NoteState::Pending, NoteState::Failed));
  CHECK(store.move(header_failed, NoteState::Pending, NoteState::Failed));
  write_bytes(store.audio_path(NoteState::Pending, header_pending), header, sizeof(header));
  write_bytes(store.audio_path(NoteState::Failed, header_failed), header, sizeof(header));
  CHECK(store.create_note(half_pending, error));  // no audio, no note.json
  CHECK(make_note(store, good_pending));          // 45 bytes: audio the hub takes

  CHECK_EQ(store.count(NoteState::Pending), uint32_t(4));
  CHECK_EQ(store.count(NoteState::Failed), uint32_t(2));
  const Store::PruneCounts swept = store.prune_notes();
  CHECK_EQ(swept.pending, 3u);  // the two empty rows and the dead folder
  CHECK_EQ(swept.failed, 2u);   // the missing one and the header-only one
  CHECK_EQ(swept.sent, 0u);
  CHECK_EQ(swept.total(), 5u);
  CHECK_EQ(store.count(NoteState::Pending), uint32_t(1));  // only the note with audio
  CHECK_EQ(store.count(NoteState::Failed), uint32_t(0));
  CHECK_EQ(store.pending_ids().size(), size_t(1));
  CHECK_EQ(store.pending_ids()[0], good_pending);
  struct stat st{};
  CHECK(stat(store.note_dir(NoteState::Failed, header_failed).c_str(), &st) != 0);
  CHECK(stat(store.note_dir(NoteState::Pending, empty_pending).c_str(), &st) != 0);

  // A second run finds nothing: pruning is idempotent.
  CHECK_EQ(store.prune_notes().total(), 0u);
  CHECK_EQ(store.count(NoteState::Pending), uint32_t(1));

  // sent/ still keeps the newest `keep`, and the one answer carries all three
  // counts so one console line says what the whole sweep did.
  std::vector<std::string> sent_ids;
  for (unsigned i = 1; i <= 3; ++i) {
    const std::string id = make_note_id("hg-0123456789abcdef", 1795140400 + static_cast<int64_t>(i), 50 + i);
    CHECK(make_note(store, id));
    CHECK(store.move(id, NoteState::Pending, NoteState::Sent));
    sent_ids.push_back(id);
  }
  const Store::PruneCounts sent = store.prune_notes(1);
  CHECK_EQ(sent.sent, 2u);
  CHECK_EQ(sent.pending, 0u);
  CHECK_EQ(sent.failed, 0u);
  CHECK_EQ(store.count(NoteState::Sent), uint32_t(1));
  CHECK_EQ(store.list(NoteState::Sent)[0], sent_ids[2]);  // the newest survived
}

TEST("a half-written note folder deletes, and an id outside the tree does not") {
  TempDir dir;
  Store store(dir.path);
  CHECK(store.ensure());

  // A recording that died before the commit: audio (or its .part) and no
  // note.json. It is not a note anywhere else, but it must still be
  // removable, or the card keeps a folder forever.
  const std::string partial = make_note_id("hg-0123456789abcdef", 1795140312, 3);
  std::string error;
  CHECK(store.create_note(partial, error));
  write_stub(store.audio_path(NoteState::Pending, partial) + ".part", "half");
  CHECK(store.pending_ids().empty());  // not a note: no metadata
  // It is still a folder on the card, so locate() finds it and delete can go.
  NoteState where = NoteState::Sent;
  CHECK(store.locate(partial, where));
  CHECK(where == NoteState::Pending);
  CHECK(store.erase(partial));
  CHECK(!path_exists(store.note_dir(NoteState::Pending, partial)));
  CHECK(!store.locate(partial, where));

  // A note beside a stray file: the known files go in order, then the folder.
  const std::string junk = make_note_id("hg-0123456789abcdef", 1795140313, 4);
  CHECK(make_note(store, junk));
  write_stub(store.note_dir(NoteState::Pending, junk) + "/desktop.ini", "x");
  CHECK(store.erase(junk));
  CHECK(!path_exists(store.note_dir(NoteState::Pending, junk)));

  // An id that is not on the card, and ids that would walk out of the tree.
  CHECK(!store.erase(make_note_id("hg-0123456789abcdef", 1795140500, 5)));
  CHECK(!store.erase("../sent"));
  CHECK(!store.erase(".."));
  CHECK(!store.erase(".hidden"));
  CHECK(!store.erase(""));
  // Nothing outside was touched.
  CHECK(path_exists(store.state_dir(NoteState::Sent)));
  CHECK(path_exists(store.state_dir(NoteState::Failed)));
}

TEST("the delete answers are the exact strings the console prints") {
  CHECK_EQ(deleted_answer("hg-1"), std::string("@ok deleted hg-1"));
  CHECK_EQ(unknown_note_answer("hg-1"), std::string("@error unknown note hg-1"));
  CHECK_EQ(deleted_failed_answer(0), std::string("@ok deleted 0 failed"));
  CHECK_EQ(deleted_failed_answer(12), std::string("@ok deleted 12 failed"));
  CHECK_EQ(pruned_answer(2, 0, 9), std::string("@ok pruned 2 sent, 0 empty pending, 9 empty failed"));
  CHECK_EQ(discarded_answer("hg-1"), std::string("@ok discarded hg-1: no audio"));
}

TEST("a read that stops short of the card's size is a read failure, not the end of the file") {
  // The board logged a 2.8 MB note whose first attempt sent 393,216 body bytes
  // and then waited out the 20 s answer timeout: fread returned 0, the uploader
  // took it for EOF, and the server kept waiting for the rest of a body it had
  // been promised (t_76b2657a). Only a read that reaches the size stat() reports
  // may end the file.
  CHECK(!audio_read_short(2861484, 2861484));  // read to the end
  CHECK(audio_read_short(0, 2861484));         // nothing came back
  CHECK(audio_read_short(393216, 2861484));    // a prefix, exactly 6 chunks in
  CHECK(!audio_read_short(45, 45));            // the smallest note the uploader takes
}


// --- retention (notes_retention.hpp): the card's own rule -------------------

namespace {

// A note in `state` on the card, recorded at `unix_s`, with `audio_bytes` of
// audio. Returns its id, or "" when the tree would not take it.
std::string put_note(Store& store, NoteState state, int64_t unix_s, unsigned seq, size_t audio_bytes) {
  Meta m = sample_meta();
  m.note_id = make_note_id(m.device_id, unix_s, seq);
  m.idempotency_key = m.note_id;
  m.created_ms = unix_s * 1000;
  m.recorded_at = iso8601_utc(unix_s);
  std::string error;
  if (!store.create_note(m.note_id, error)) return {};
  if (audio_bytes) {
    FILE* f = std::fopen(store.audio_path(NoteState::Pending, m.note_id).c_str(), "wb");
    if (!f) return {};
    std::vector<char> zeros(audio_bytes, 0);
    std::fwrite(zeros.data(), 1, zeros.size(), f);
    std::fclose(f);
  }
  if (!store.write_meta(m.note_id, m, error)) return {};
  if (state != NoteState::Pending && !store.move(m.note_id, NoteState::Pending, state)) return {};
  return m.note_id;
}


// The same, with a sparse audio file of `bytes`: the retention rule reads the
// size stat() reports and nothing else, so a 1.5 GiB note costs one directory
// entry and no disk. (`put_note` writes its zeros, which is fine at 45 bytes and
// not at a gigabyte.)
std::string put_sparse_note(Store& store, NoteState state, int64_t unix_s, unsigned seq, uint64_t bytes) {
  Meta m = sample_meta();
  m.note_id = make_note_id(m.device_id, unix_s, seq);
  m.idempotency_key = m.note_id;
  m.created_ms = unix_s * 1000;
  m.recorded_at = iso8601_utc(unix_s);
  m.bytes = static_cast<uint32_t>(bytes);
  m.duration_s = static_cast<uint32_t>(bytes / (kSampleRate * kChannels * 2u));
  std::string error;
  if (!store.create_note(m.note_id, error)) return {};
  const std::string path = store.audio_path(NoteState::Pending, m.note_id);
  FILE* f = std::fopen(path.c_str(), "wb");  // create it, then give it a size
  if (!f) return {};
  std::fclose(f);
  if (::truncate(path.c_str(), static_cast<off_t>(bytes)) != 0) return {};
  if (!store.write_meta(m.note_id, m, error)) return {};
  if (state != NoteState::Pending && !store.move(m.note_id, NoteState::Pending, state)) return {};
  return m.note_id;
}

// 2027-01-15T08:00:00Z: the device's clock for these cases.
constexpr int64_t kNow = 1800000000;
constexpr int64_t kDays = 24 * 60 * 60;

}  // namespace

TEST("retention never prunes a 1.5 GiB note the hub has not got, however tight the card") {
  // The rule a person would write by hand - "the card is full, delete the biggest
  // thing" - reaches for the 1.5 GiB note first. It is the one thing that must
  // never go: it exists nowhere else. Sizes are real (the rule reads stat());
  // the files are sparse, so the case costs no disk.
  TempDir dir;
  Store store(dir.path);
  CHECK(store.ensure());
  const uint64_t kBig = 1536ull * 1024ull * 1024ull;  // 1.5 GiB, 9.3 h of audio
  // Recorded a month ago and still not synced: old *and* big, which is the pair
  // the two rules would each delete it for if `pending/` were a candidate.
  const std::string unsynced = put_sparse_note(store, NoteState::Pending, kNow - 30 * kDays, 31, kBig);
  CHECK(!unsynced.empty());
  // A small note the hub has, recorded after it: newest-first would keep it.
  const std::string synced = put_sparse_note(store, NoteState::Sent, kNow - 1 * kDays, 32, 96000);
  CHECK(!synced.empty());
  // A 32 GB card with 1 GiB free: under 10 %, so the space rule runs.
  const CardSpace tight{32ull * 1024ull * 1024ull * 1024ull, 1ull * 1024ull * 1024ull * 1024ull};
  const RetentionResult r = enforce(store, tight, kNow, RetentionPolicy{});

  CHECK_EQ(r.deleted, uint32_t(1));             // the synced note went
  CHECK_EQ(r.deleted_for_space, uint32_t(1));
  CHECK_EQ(r.deleted_bytes, uint64_t(96000));   // and only its bytes were freed
  CHECK_EQ(r.unsynced_left, uint32_t(1));
  // The 1.5 GiB note is still there, whole, in the folder the rule never reads.
  CHECK(path_exists(store.note_dir(NoteState::Pending, unsynced)));
  CHECK_EQ(store.audio_bytes(NoteState::Pending, unsynced), kBig);
  Meta kept;
  CHECK(store.read_meta(unsynced, kept));
  CHECK_EQ(kept.duration_s, uint32_t(33554));   // 1.5 GiB at 48 KB/s
  // And the card is still under the threshold: the rule says so rather than
  // pretending it freed what it could not.
  CHECK(r.low_space);
}

// --- the recording face's cap (t_5adbd726) ---------------------------------


TEST("an ISO-8601 stamp is a second, and only the shape this firmware writes is") {
  int64_t t = 0;
  CHECK(parse_iso8601("1970-01-01T00:00:00Z", t));
  CHECK_EQ(t, int64_t(0));
  CHECK(parse_iso8601("2024-02-29T12:00:00Z", t));  // a leap day is a day
  CHECK_EQ(t, int64_t(1709208000));
  CHECK(parse_iso8601("2026-11-20T02:05:12Z", t));
  CHECK_EQ(t, int64_t(1795140312));
  CHECK_EQ(iso8601_utc(t), std::string("2026-11-20T02:05:12Z"));
  // Not a time this firmware wrote, or not a time at all.
  CHECK(!parse_iso8601("2026-02-30T00:00:00Z", t));
  CHECK(!parse_iso8601("2026-13-01T00:00:00Z", t));
  CHECK(!parse_iso8601("2026-11-20T24:00:00Z", t));
  CHECK(!parse_iso8601("2026-11-20T02:05:12+00:00", t));
  CHECK(!parse_iso8601("2026-11-20 02:05:12Z", t));
  CHECK(!parse_iso8601("", t));

  // The id's own stamp reads the same time without opening the note.
  CHECK(note_id_stamp("hg-0123456789abcdef-20261120T020512-0001", t));
  CHECK_EQ(t, int64_t(1795140312));
  CHECK(note_id_stamp(make_note_id("hg-0123456789abcdef", 1795140312, 7), t));
  CHECK_EQ(t, int64_t(1795140312));
  CHECK(!note_id_stamp("nonsense", t));
  CHECK(!note_id_stamp("hg-0123456789abcdef-20261320T020512-0001", t));  // no such month
}

TEST("retention deletes the synced notes older than 14 days, and only those") {
  TempDir dir;
  Store store(dir.path);
  CHECK(store.ensure());
  const std::string old_sent = put_note(store, NoteState::Sent, kNow - 15 * kDays, 1, 8000);
  const std::string new_sent = put_note(store, NoteState::Sent, kNow - 13 * kDays, 2, 8000);
  const std::string old_pending = put_note(store, NoteState::Pending, kNow - 30 * kDays, 3, 8000);
  const std::string old_failed = put_note(store, NoteState::Failed, kNow - 40 * kDays, 4, 8000);
  CHECK(!old_sent.empty() && !new_sent.empty() && !old_pending.empty() && !old_failed.empty());

  // Half the card free: the age rule alone is what deletes.
  const RetentionResult r = enforce(store, CardSpace{1000000, 500000}, kNow, RetentionPolicy{});
  CHECK(r.evaluated);
  CHECK_EQ(r.deleted, uint32_t(1));
  CHECK_EQ(r.deleted_for_age, uint32_t(1));
  CHECK_EQ(r.deleted_for_space, uint32_t(0));
  CHECK_EQ(r.deleted_bytes, uint64_t(8000));
  CHECK(!r.low_space);
  CHECK_EQ(r.free_pct_before, 50);
  // The two unsynced notes are still there, whatever their age.
  CHECK_EQ(r.unsynced_left, uint32_t(2));
  CHECK_EQ(store.count(NoteState::Pending), uint32_t(1));
  CHECK_EQ(store.count(NoteState::Failed), uint32_t(1));
  CHECK_EQ(store.count(NoteState::Sent), uint32_t(1));
  CHECK_EQ(store.list(NoteState::Sent)[0], new_sent);
  // The delete left nothing behind: no folder, no half-written files.
  CHECK(!path_exists(store.note_dir(NoteState::Sent, old_sent)));
}

TEST("retention frees space oldest first, and stops once the card is above 10%") {
  TempDir dir;
  Store store(dir.path);
  CHECK(store.ensure());
  const std::string oldest = put_note(store, NoteState::Sent, kNow - 3 * 3600, 1, 30000);
  const std::string middle = put_note(store, NoteState::Sent, kNow - 2 * 3600, 2, 30000);
  const std::string newest = put_note(store, NoteState::Sent, kNow - 3600, 3, 30000);
  CHECK(!oldest.empty() && !middle.empty() && !newest.empty());
  // 5% free: one delete gets to 8%, the second to 11%, and then it stops.
  const RetentionResult r = enforce(store, CardSpace{1000000, 50000}, kNow, RetentionPolicy{});
  CHECK_EQ(r.free_pct_before, 5);
  CHECK_EQ(r.deleted, uint32_t(2));
  CHECK_EQ(r.deleted_for_space, uint32_t(2));
  CHECK_EQ(r.deleted_for_age, uint32_t(0));
  CHECK_EQ(r.deleted_bytes, uint64_t(60000));
  CHECK_EQ(r.free_pct_after, 11);
  CHECK(!r.low_space);
  // Oldest first: the newest note is the one still on the card.
  CHECK_EQ(store.count(NoteState::Sent), uint32_t(1));
  CHECK_EQ(store.list(NoteState::Sent)[0], newest);
}

TEST("retention never deletes an unsynced note, and says so when it cannot free space") {
  TempDir dir;
  Store store(dir.path);
  CHECK(store.ensure());
  const std::string pending = put_note(store, NoteState::Pending, kNow - 100 * kDays, 1, 40000);
  const std::string failed = put_note(store, NoteState::Failed, kNow - 100 * kDays, 2, 40000);
  CHECK(!pending.empty() && !failed.empty());

  // 2% free, nothing synced: the rule must not touch the queue, and the caller
  // has to show the error.
  const RetentionResult r = enforce(store, CardSpace{1000000, 20000}, kNow, RetentionPolicy{});
  CHECK_EQ(r.deleted, uint32_t(0));
  CHECK_EQ(r.deleted_bytes, uint64_t(0));
  CHECK(r.low_space);
  CHECK_EQ(r.free_pct_after, 2);
  CHECK_EQ(r.unsynced_left, uint32_t(2));
  CHECK_EQ(store.count(NoteState::Pending), uint32_t(1));
  CHECK_EQ(store.count(NoteState::Failed), uint32_t(1));
  CHECK(path_exists(store.note_dir(NoteState::Pending, pending)));
  CHECK(path_exists(store.note_dir(NoteState::Failed, failed)));
}

TEST("retention deletes every synced note and still reports the card as low") {
  TempDir dir;
  Store store(dir.path);
  CHECK(store.ensure());
  const std::string only = put_note(store, NoteState::Sent, kNow - 3600, 1, 1000);
  CHECK(!only.empty());
  const RetentionResult r = enforce(store, CardSpace{1000000, 1000}, kNow, RetentionPolicy{});
  CHECK_EQ(r.deleted, uint32_t(1));
  CHECK_EQ(r.deleted_for_space, uint32_t(1));
  CHECK(r.low_space);  // 0% free and nothing left to delete
  CHECK_EQ(store.count(NoteState::Sent), uint32_t(0));
}

TEST("retention leaves the note in use alone") {
  TempDir dir;
  Store store(dir.path);
  CHECK(store.ensure());
  const std::string old = put_note(store, NoteState::Sent, kNow - 20 * kDays, 1, 5000);
  const std::string older = put_note(store, NoteState::Sent, kNow - 30 * kDays, 2, 5000);
  CHECK(!old.empty() && !older.empty());

  const RetentionResult guarded =
      enforce(store, CardSpace{1000000, 500000}, kNow, RetentionPolicy{}, older);
  CHECK_EQ(guarded.deleted, uint32_t(1));  // the other one still ages out
  CHECK_EQ(store.count(NoteState::Sent), uint32_t(1));
  CHECK_EQ(store.list(NoteState::Sent)[0], older);  // the guarded one survived
  // The guard is only the note in use: a pass without it takes that one too.
  const RetentionResult again = enforce(store, CardSpace{1000000, 500000}, kNow, RetentionPolicy{});
  CHECK_EQ(again.deleted, uint32_t(1));
  CHECK_EQ(store.count(NoteState::Sent), uint32_t(0));
}

TEST("a synced note with no real id stamp is aged from note.json, and an unknown age is not old") {
  TempDir dir;
  Store store(dir.path);
  CHECK(store.ensure());
  // Recorded before the board had a clock (the id says 1970), re-stamped on the
  // wire at upload: note.json is the only thing that says how old it is.
  const std::string restamped = put_note(store, NoteState::Sent, kNow - 21 * kDays, 1, 5000);
  CHECK(!restamped.empty());
  {
    // Put the id back to its 1970 shape, and keep the record time in the meta.
    const std::string from = store.note_dir(NoteState::Sent, restamped);
    const std::string to = store.note_dir(NoteState::Sent, "hg-0123456789abcdef-19700101T002437-0001");
    CHECK(std::rename(from.c_str(), to.c_str()) == 0);
    CHECK_EQ(store.list(NoteState::Sent).size(), size_t(1));
    CHECK(note_id_undated(store.list(NoteState::Sent)[0]));
  }
  const RetentionResult r = enforce(store, CardSpace{1000000, 500000}, kNow, RetentionPolicy{});
  CHECK_EQ(r.deleted, uint32_t(1));  // note.json says three weeks old
  CHECK_EQ(r.deleted_for_age, uint32_t(1));
  CHECK_EQ(store.count(NoteState::Sent), uint32_t(0));
}

TEST("without a clock the age rule stands down, and the space rule still runs") {
  TempDir dir;
  Store store(dir.path);
  CHECK(store.ensure());
  const std::string sent = put_note(store, NoteState::Sent, kNow - 40 * kDays, 1, 60000);
  CHECK(!sent.empty());
  // now_s = 1970: nothing can be aged, so a roomy card deletes nothing.
  const RetentionResult quiet = enforce(store, CardSpace{1000000, 900000}, 0, RetentionPolicy{});
  CHECK(!quiet.clock_set);
  CHECK_EQ(quiet.deleted, uint32_t(0));
  CHECK_EQ(store.count(NoteState::Sent), uint32_t(1));
  // A tight card is a tight card whether or not the clock is set.
  const RetentionResult tight = enforce(store, CardSpace{1000000, 50000}, 0, RetentionPolicy{});
  CHECK_EQ(tight.deleted, uint32_t(1));
  CHECK_EQ(tight.deleted_for_space, uint32_t(1));
  CHECK_EQ(tight.free_pct_after, 11);  // 5% plus the 6% its audio took
  CHECK(!tight.low_space);
}

TEST("retention deletes a note whose audio is already gone, and one with no note.json") {
  TempDir dir;
  Store store(dir.path);
  CHECK(store.ensure());
  const std::string no_audio = put_note(store, NoteState::Sent, kNow - 20 * kDays, 1, 0);
  const std::string half = put_note(store, NoteState::Sent, kNow - 21 * kDays, 2, 4000);
  CHECK(!no_audio.empty() && !half.empty());
  // A folder with no metadata is what a power cut mid-delete leaves: it must not
  // block the rule forever.
  CHECK(std::remove(store.meta_path(NoteState::Sent, half).c_str()) == 0);

  const RetentionResult r = enforce(store, CardSpace{1000000, 500000}, kNow, RetentionPolicy{});
  CHECK_EQ(r.deleted, uint32_t(2));
  // The no-audio note frees nothing; the half-deleted one still had its WAV.
  CHECK_EQ(r.deleted_bytes, uint64_t(4000));
  CHECK_EQ(store.count(NoteState::Sent), uint32_t(0));
  CHECK(!path_exists(store.state_dir(NoteState::Sent) + "/" + no_audio));
}

TEST("retention on a card that will not report its size runs only the age rule") {
  TempDir dir;
  Store store(dir.path);
  CHECK(store.ensure());
  const std::string old = put_note(store, NoteState::Sent, kNow - 20 * kDays, 1, 5000);
  const std::string fresh = put_note(store, NoteState::Sent, kNow - 3600, 2, 5000);
  CHECK(!old.empty() && !fresh.empty());
  // total == 0: no percentage can be computed, so space deletes nothing.
  const RetentionResult r = enforce(store, CardSpace{}, kNow, RetentionPolicy{});
  CHECK_EQ(r.free_pct_before, -1);
  CHECK_EQ(r.free_pct_after, -1);
  CHECK(!r.low_space);
  CHECK_EQ(r.deleted, uint32_t(1));
  CHECK_EQ(r.deleted_for_age, uint32_t(1));
  CHECK_EQ(store.list(NoteState::Sent)[0], fresh);
}

TEST("retention's thresholds are exact: exactly 14 days and exactly 10% are still inside") {
  TempDir dir;
  Store store(dir.path);
  CHECK(store.ensure());
  // Fourteen days to the second is not "older than 14 days"; a second more is.
  const std::string exactly = put_note(store, NoteState::Sent, kNow - 14 * kDays, 1, 5000);
  const std::string past = put_note(store, NoteState::Sent, kNow - 14 * kDays - 1, 2, 5000);
  CHECK(!exactly.empty() && !past.empty());
  const RetentionResult age = enforce(store, CardSpace{1000000, 900000}, kNow, RetentionPolicy{});
  CHECK_EQ(age.deleted, uint32_t(1));
  CHECK_EQ(store.list(NoteState::Sent).size(), size_t(1));
  CHECK_EQ(store.list(NoteState::Sent)[0], exactly);

  // Exactly 10% free is not "under 10%": nothing is deleted for space.
  const RetentionResult at_ten = enforce(store, CardSpace{1000000, 100000}, kNow, RetentionPolicy{});
  CHECK_EQ(at_ten.free_pct_before, 10);
  CHECK_EQ(at_ten.deleted, uint32_t(0));
  CHECK(!at_ten.low_space);
  CHECK_EQ(store.count(NoteState::Sent), uint32_t(1));

  // A byte under, and the same note goes.
  const RetentionResult under = enforce(store, CardSpace{1000000, 99999}, kNow, RetentionPolicy{});
  CHECK_EQ(under.free_pct_before, 9);
  CHECK_EQ(under.deleted, uint32_t(1));
  CHECK_EQ(under.deleted_for_space, uint32_t(1));
}



// -- parts (§2.5) ------------------------------------------------------------------
//
// A note longer than five minutes is uploaded as several POSTs, each a complete
// WAV of at most 300 s with the note's id and its place in it. The device plans
// those parts; the hub only validates and reassembles (plugin/notes_parts.py
// pins the same numbers on the Python side).

namespace {

// A synthetic WAV header that describes `seconds` of IMA ADPCM mono, with only a
// few bytes behind it: the plan is made from the header, never from reading the
// whole recording, which is what lets these cases run on the host.
WavLayout header_for(uint32_t seconds, uint32_t rate = kSampleRate) {
  const uint32_t data = seconds * rate / 2;  // 4 bits a sample
  std::vector<uint8_t> buffer(44 + 64, 0);
  wav_header(buffer.data(), data, rate);
  WavLayout info;
  CHECK(probe_wav_header(buffer.data(), buffer.size(), info));
  return info;
}

}  // namespace

TEST("parts: a twelve-minute note is three parts of five, five and two") {
  const WavLayout info = header_for(12 * 60);
  const std::vector<Part> parts = plan_parts(info);
  CHECK_EQ(parts.size(), size_t(3));
  CHECK_EQ(parts[0].duration_s, uint32_t(300));
  CHECK_EQ(parts[1].duration_s, uint32_t(300));
  CHECK_EQ(parts[2].duration_s, uint32_t(120));
  CHECK_EQ(parts[0].offset_s, uint32_t(0));
  CHECK_EQ(parts[1].offset_s, uint32_t(300));
  CHECK_EQ(parts[2].offset_s, uint32_t(600));
  CHECK_EQ(parts[0].index, uint32_t(0));
  CHECK_EQ(parts[2].index, uint32_t(2));
  CHECK_EQ(parts[0].count, uint32_t(3));
  CHECK_EQ(parts[2].count, uint32_t(3));
  // The parts are the recording, end to end, with no gap and no overlap.
  CHECK_EQ(parts[0].audio_offset, info.data_offset);
  CHECK_EQ(parts[1].audio_offset, parts[0].audio_offset + parts[0].audio_bytes);
  CHECK_EQ(parts[2].audio_offset, parts[1].audio_offset + parts[1].audio_bytes);
  CHECK_EQ(parts[0].audio_bytes + parts[1].audio_bytes + parts[2].audio_bytes, info.data_bytes);
}

TEST("parts: a part's read stops at the part, not at the end of the recording") {
  // t_666a4273, from the unit: a 359 s note (17,247,360 B of PCM) planned part 0
  // at 14,400,000 B, then every attempt died with `cannot read recording.wav:
  // stopped at 17247360 of 14400000 bytes` before a request was opened — `fread`
  // ran from the part's offset to EOF. `part_read_len` is the clamp the device
  // read loop uses (both the hash and the send pass); hold the walk here.
  const WavLayout info = header_for(359);  // 17,232,000 B at 24 kHz mono 16-bit
  const std::vector<Part> parts = plan_parts(info);
  CHECK_EQ(parts.size(), size_t(2));
  // Five minutes of ADPCM is 3,600,000 bytes, but a part cannot cut a block in
  // half, so it lands on the last whole 1024-byte block under that: 3,599,360.
  CHECK_EQ(parts[0].audio_bytes,
           uint32_t((kPartSeconds * kSampleRate / 2) / kAdpcmBlockAlign * kAdpcmBlockAlign));
  CHECK(info.data_bytes > parts[0].audio_bytes);

  // The whole recording read in one go is what the unit did, and it is not this
  // part: the short-read rule fires on it.
  CHECK(audio_read_short(info.data_bytes, parts[0].audio_bytes));

  // One part at a time, one chunk per read, never past the part and never into
  // the next one.
  const std::vector<uint8_t> file(info.data_offset + info.data_bytes, 0x5a);
  for (const Part& part : parts) {
    size_t pos = part.audio_offset;
    size_t done = 0;
    size_t reads = 0;
    while (true) {
      const size_t want = part_read_len(part.audio_bytes, static_cast<uint32_t>(done), 65536);
      if (want == 0) break;
      CHECK(want <= 65536);
      CHECK(pos + want <= file.size());
      CHECK(pos + want <= size_t(part.audio_offset) + part.audio_bytes);
      pos += want;
      done += want;
      ++reads;
      CHECK(reads < 4096);
    }
    CHECK_EQ(done, size_t(part.audio_bytes));
    CHECK(!audio_read_short(static_cast<uint32_t>(done), part.audio_bytes));
    // The part ends where its bytes end, so the next part starts after it.
    CHECK_EQ(pos, size_t(part.audio_offset) + part.audio_bytes);
  }

  // A part shorter than one chunk is one read of exactly its bytes; a part that
  // is a whole number of chunks ends on a zero-length read, not a short one.
  CHECK_EQ(part_read_len(48000, 0, 65536), size_t(48000));  // one second of PCM
  CHECK_EQ(part_read_len(2 * 65536, 0, 65536), size_t(65536));
  CHECK_EQ(part_read_len(2 * 65536, 65536, 65536), size_t(65536));
  CHECK_EQ(part_read_len(2 * 65536, 2 * 65536, 65536), size_t(0));
  CHECK_EQ(part_read_len(45, 0, 65536), size_t(45));
  CHECK_EQ(part_read_len(45, 45, 65536), size_t(0));
  // A read already past the part asks for nothing: no overrun, no wrap.
  CHECK_EQ(part_read_len(100, 200, 65536), size_t(0));
}

TEST("parts: four fifty-nine and five minutes exactly are one part each") {
  for (const uint32_t seconds : {uint32_t(299), uint32_t(300)}) {
    const WavLayout info = header_for(seconds);
    const std::vector<Part> parts = plan_parts(info);
    CHECK_EQ(parts.size(), size_t(1));
    CHECK_EQ(parts[0].count, uint32_t(1));
    CHECK_EQ(parts[0].duration_s, seconds);
    CHECK_EQ(parts[0].audio_bytes, info.data_bytes);
    CHECK_EQ(parts[0].offset_s, uint32_t(0));
  }
}

TEST("parts: one second over five minutes is two parts, the second one second") {
  const WavLayout info = header_for(5 * 60 + 1);
  const std::vector<Part> parts = plan_parts(info);
  CHECK_EQ(parts.size(), size_t(2));
  CHECK_EQ(parts[0].duration_s, uint32_t(300));
  CHECK_EQ(parts[1].duration_s, uint32_t(1));
  CHECK_EQ(parts[1].offset_s, uint32_t(300));
  // 301 s of ADPCM is 3,612,000 bytes; the part boundary lands on a block, so
  // the second part carries the remaining 12,640 bytes (about a second).
  CHECK_EQ(parts[1].audio_bytes, uint32_t(5 * 60 * kSampleRate / 2 + kSampleRate / 2 -
                                         parts[0].audio_bytes));
}

TEST("parts: a part's own header is a complete WAV the hub accepts") {
  const WavLayout info = header_for(12 * 60);
  const std::vector<Part> parts = plan_parts(info);
  const std::string header = part_wav_header(info, parts[1].audio_bytes);
  CHECK_EQ(header.size(), size_t(kWavHeaderBytes));
  CHECK(std::memcmp(header.data(), "RIFF", 4) == 0);
  CHECK(std::memcmp(header.data() + 8, "WAVE", 4) == 0);
  CHECK(std::memcmp(header.data() + 40, "data", 4) == 0);
  WavLayout probed;
  CHECK(probe_wav_header(reinterpret_cast<const uint8_t*>(header.data()), header.size(), probed));
  CHECK_EQ(probed.data_bytes, parts[1].audio_bytes);
  CHECK_EQ(probed.duration_s, uint32_t(300));
  CHECK_EQ(probed.sample_rate, info.sample_rate);
}

TEST("parts: the request carries the note identity, where the part sits and its own key") {
  Meta wire = sample_meta();
  wire.duration_s = 120;
  wire.sha256 = std::string(64, 'b');
  wire.idempotency_key = part_idempotency_key(wire.note_id, 2);
  Part part;
  part.index = 2;
  part.count = 3;
  part.offset_s = 600;
  part.duration_s = 120;
  Request request;
  CHECK(build_request(wire, "recording.wav", request, &part));
  CHECK(request.tail.find("name=\"note_id\"\r\n\r\n" + wire.note_id) != std::string::npos);
  CHECK(request.tail.find("name=\"part_index\"\r\n\r\n2") != std::string::npos);
  CHECK(request.tail.find("name=\"part_count\"\r\n\r\n3") != std::string::npos);
  CHECK(request.tail.find("name=\"part_offset\"\r\n\r\n600") != std::string::npos);
  CHECK(request.tail.find("name=\"duration_seconds\"\r\n\r\n120") != std::string::npos);
  CHECK(request.tail.find("name=\"idempotency_key\"\r\n\r\n" + wire.note_id + ".2") !=
        std::string::npos);

  // The MAC covers the part: without the segment, the hub's canonical differs.
  const std::string signed_with = canonical_string(wire, 1000, wire.sha256, &part);
  const std::string signed_without = canonical_string(wire, 1000, wire.sha256, nullptr);
  CHECK(signed_with != signed_without);
  CHECK(signed_with.size() > signed_without.size());
  CHECK(signed_with.find("|parts=" + std::to_string(kPartsSchemaVersion) + "|" + wire.note_id +
                         "|2|3|600") != std::string::npos);
}

TEST("parts: a bare 202 on the final part is not a sent note") {
  // The stranded note of 2026-12-03: the hub's partial had been purged, so the
  // resumed final part drew a plain 202 ("stored this one") while the hub held
  // one of seven parts. The uploader must treat that as a retry, not a Done.
  CHECK(!hub_assembled(""));
  CHECK(!hub_assembled("{\"status\":\"accepted\",\"job_id\":\"a\",\"parts\":1,\"part_count\":7}"));
  CHECK(!hub_assembled("{\"status\":\"accepted\",\"assembled\":false}"));
  CHECK(hub_assembled("{\"status\":\"accepted\",\"job_id\":\"a\",\"assembled\":true,"
                      "\"part_count\":7,\"duration_seconds\":1889}"));
}

TEST("parts: a retry after part 1 failed starts at part 1, not at the note again") {
  // The device's half of "a failed part retries alone": `Runtime` remembers the
  // part that failed and calls `begin(..., start_part)`, which starts the plan
  // at that part. Parts 0 and 1 are already on the hub; sending them again
  // would cost the card a second full transfer for a `200 duplicate` each.
  const WavLayout info = header_for(12 * 60);
  const std::vector<Part> parts = plan_parts(info);
  CHECK_EQ(parts.size(), size_t(3));
  CHECK_EQ(resume_index(1, parts.size()), size_t(1));
  CHECK_EQ(parts[resume_index(1, parts.size())].index, uint32_t(1));
  CHECK_EQ(parts[resume_index(1, parts.size())].offset_s, uint32_t(300));
  CHECK_EQ(resume_index(2, parts.size()), size_t(2));
  // Nothing to resume, or a start this plan does not have (a different note, a
  // shorter recording): the note goes from the beginning rather than nowhere.
  CHECK_EQ(resume_index(0, parts.size()), size_t(0));
  CHECK_EQ(resume_index(3, parts.size()), size_t(0));
  CHECK_EQ(resume_index(99, parts.size()), size_t(0));
  // A single-part note has no part 1 to resume to.
  CHECK_EQ(resume_index(1, size_t(1)), size_t(0));
}

TEST("parts: a note at or under five minutes sends exactly the v1 request") {
  Meta wire = sample_meta();
  wire.sha256 = std::string(64, 'c');
  Request request;
  CHECK(build_request(wire, "recording.wav", request));
  CHECK(request.tail.find("part_index") == std::string::npos);
  CHECK(request.tail.find("note_id\"") == std::string::npos);
  const std::string canonical = canonical_string(wire, 1000, wire.sha256);
  CHECK(canonical.find("parts=") == std::string::npos);
  CHECK_EQ(canonical,
           "hermes-gadget/v1|note|" + wire.device_id + "|1000|" + wire.recorded_at +
               "|8|" + wire.sha256 + "|" + wire.note_id);
}

TEST("parts: the per-part key stays in the contract's idempotency-key charset") {
  const std::string key = part_idempotency_key("hg-0123456789abcdef-20261120T020512-0001", 12);
  CHECK_EQ(key, std::string("hg-0123456789abcdef-20261120T020512-0001.12"));
  for (const char c : key) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                    c == '.' || c == '_' || c == '-';
    CHECK(ok);
  }
}

TEST("parts: a WAV the contract would refuse makes no plan from its header") {
  // Format tag 3 (IEEE float) is not PCM16: the hub answers 415 and the
  // device must not slice it into parts either.
  std::vector<uint8_t> buffer(44 + 64, 0);
  wav_header(buffer.data(), 48000);
  buffer[20] = 3;  // the fmt chunk's format tag
  WavLayout info;
  CHECK(!probe_wav_header(buffer.data(), buffer.size(), info));
}
