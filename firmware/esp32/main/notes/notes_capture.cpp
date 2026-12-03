// See notes_capture.hpp.
#include "notes_capture.hpp"

#include "notes/adpcm.hpp"

#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <sys/stat.h>

namespace hgp::notes {
namespace {

// IMA ADPCM, mono, 4 bits a sample: half a byte per sample where PCM16 spends
// two, so a note is a quarter of the bytes it was and the 24 kHz capture is kept
// (2026-12-02: a 5:50 take was 16 MB and took minutes to upload).
constexpr uint32_t kAdpcmBytesPerSecond = kSampleRate / 2;



void put_le32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v & 0xff);
  p[1] = static_cast<uint8_t>((v >> 8) & 0xff);
  p[2] = static_cast<uint8_t>((v >> 16) & 0xff);
  p[3] = static_cast<uint8_t>((v >> 24) & 0xff);
}

void put_le16(uint8_t* p, uint16_t v) {
  p[0] = static_cast<uint8_t>(v & 0xff);
  p[1] = static_cast<uint8_t>((v >> 8) & 0xff);
}

// One block: the 4-byte header (first sample as the predictor, the step index,
// a reserved byte), then two samples a byte, low nibble first. Returns the bytes
// written, which is kAdpcmBlockAlign for a full block and shorter for the tail.
uint32_t adpcm_encode_block(AdpcmState& st, const int16_t* pcm, uint32_t n, uint8_t* out) {
  st.prev = pcm[0];
  put_le16(out, static_cast<uint16_t>(pcm[0]));
  out[2] = static_cast<uint8_t>(st.index);
  out[3] = 0;
  uint8_t* p = out + 4;
  uint32_t i = 1;
  while (i < n) {
    const uint8_t lo = adpcm_encode(st, pcm[i++]);
    const uint8_t hi = i < n ? adpcm_encode(st, pcm[i++]) : 0;
    *p++ = static_cast<uint8_t>(lo | (hi << 4));
  }
  return static_cast<uint32_t>(p - out);
}

}  // namespace

void wav_header(uint8_t out[kWavHeaderBytes], uint32_t data_bytes, uint32_t sample_rate) {
  std::memcpy(out + 0, "RIFF", 4);
  put_le32(out + 4, kWavHeaderBytes - 8 + data_bytes);  // the rest of the file after this field
  std::memcpy(out + 8, "WAVE", 4);
  std::memcpy(out + 12, "fmt ", 4);
  put_le32(out + 16, 20);                                // fmt chunk size
  put_le16(out + 20, 0x11);                              // IMA ADPCM
  put_le16(out + 22, static_cast<uint16_t>(kChannels));  // mono
  put_le32(out + 24, sample_rate);
  // The average a decoder needs to place a read: one block a 1024 bytes holds
  // 2041 samples, which is 12043 B/s at 24 kHz.
  put_le32(out + 28, static_cast<uint32_t>(static_cast<uint64_t>(sample_rate) * kAdpcmBlockAlign /
                                           kAdpcmSamplesPerBlock));
  put_le16(out + 32, static_cast<uint16_t>(kAdpcmBlockAlign));
  put_le16(out + 34, 4);  // bits per sample, on the wire
  put_le16(out + 36, 2);  // cbSize: the two bytes that follow
  put_le16(out + 38, static_cast<uint16_t>(kAdpcmSamplesPerBlock));
  std::memcpy(out + 40, "data", 4);
  put_le32(out + 44, data_bytes);
}

uint32_t wav_seconds(uint32_t data_bytes, uint32_t sample_rate) {
  if (data_bytes == 0) return 0;
  // Every block but the last holds kAdpcmSamplesPerBlock; the last may be short,
  // so count whole blocks and let the remainder round up to a second the way the
  // PCM version did.
  // Bytes to samples by the block ratio, so a short final block counts too, and
  // rounded to the nearest second: half a byte a sample is not exact, and a
  // ten-minute cap should read ten minutes, not nine.
  const uint64_t samples = static_cast<uint64_t>(data_bytes) * kAdpcmSamplesPerBlock /
                           kAdpcmBlockAlign;
  const uint32_t seconds =
      static_cast<uint32_t>((samples + sample_rate / 2) / sample_rate);
  return seconds == 0 ? 1 : seconds;  // a short note still says "1"
}

uint64_t note_budget_bytes(uint64_t free_bytes) {
  // The reserve is what a note may not spend: a card with less than that free
  // has no room for a recording, and one with more may use the difference.
  uint64_t budget = free_bytes > kNoteReserveBytes ? free_bytes - kNoteReserveBytes : 0;
  // Never past the per-note ceiling, and never past what the upload can declare
  // (see kMaxNoteFileBytes), and always a whole sample.
  if (budget > kMaxNoteFileBytes) budget = kMaxNoteFileBytes;
  if (budget < kAdpcmBlockAlign) return 0;  // no room for even one block
  return budget - (budget % kAdpcmBlockAlign);
}

Capture::~Capture() { close(); }

void Capture::close() {
  if (file_) {
    std::fclose(file_);
    file_ = nullptr;
  }
}

bool Capture::start(Store& store, std::string_view id, uint32_t max_seconds, std::string& error) {
  return start(store, id, max_seconds, 0, error);
}

bool Capture::start(Store& store, std::string_view id, uint32_t max_seconds, uint64_t free_bytes,
                    std::string& error) {
  abort();
  if (id.empty()) {
    error = "empty note id";
    return false;
  }
  // The card's room, before anything is created: a note the volume cannot hold
  // is refused here rather than written up to the point where it fails. A volume
  // that will not say (no card, or the tree unmounted mid-press) is not a full
  // one: the note starts on the per-note ceiling and `create_note` below is what
  // reports a card that really is not there.
  uint64_t free_now = 0;
  bool room_known = false;
  if (free_bytes != 0) {
    free_now = free_bytes;
    room_known = true;
  } else {
    room_known = store.free_bytes(free_now);
  }
  const uint64_t budget = room_known ? note_budget_bytes(free_now) : kMaxNoteFileBytes;
  if (budget == 0) {
    error = "SD almost full, no synced notes to delete";
    return false;
  }
  if (!store.create_note(id, error)) return false;
  store_ = &store;
  id_.assign(id);
  part_path_ = store.audio_path(NoteState::Pending, id_) + ".part";
  final_path_ = store.audio_path(NoteState::Pending, id_);
  file_ = std::fopen(part_path_.c_str(), "wb");
  if (!file_) {
    error = "cannot open recording.wav";
    store_ = nullptr;
    return false;
  }
  // The cap is the smaller of the setting's seconds and what the card can take.
  // The byte budget is computed in 64 bits: 24 h at 48 KB/s is 4.1 GB, past a
  // 32-bit product, and the result is then held to kMaxNoteFileBytes and to the
  // card's own free space less the reserve.
  const uint64_t capped_s = std::min<uint64_t>(max_seconds, kMaxDurationS);
  const uint64_t wanted = capped_s * kAdpcmBytesPerSecond;
  max_bytes_ = std::min<uint64_t>(wanted, budget);
  max_bytes_ -= max_bytes_ % kAdpcmBlockAlign;
  if (max_bytes_ < kAdpcmBlockAlign) max_bytes_ = kAdpcmBlockAlign;
  bytes_ = 0;
  block_n_ = 0;
  adpcm_ = AdpcmState{};
  full_ = false;
  space_out_ = false;
  failed_ = false;
  discarded_ = false;
  uint8_t header[kWavHeaderBytes];
  wav_header(header, 0);
  if (std::fwrite(header, 1, sizeof(header), file_) != sizeof(header)) {
    error = "cannot write to the card";
    abort();
    return false;
  }
  return true;
}

void Capture::feed(const int16_t* samples, size_t count) {
  if (!file_ || !samples || !count || full_ || failed_) return;
  // Samples arrive at 24 kHz and go to the card as IMA ADPCM blocks: the encoder
  // needs a whole block's worth before it can write one, so the tail of a feed
  // waits in block_ for the next call.
  for (size_t i = 0; i < count && !full_ && !failed_; ++i) {
    block_[block_n_++] = samples[i];
    if (block_n_ < kAdpcmSamplesPerBlock) continue;
    uint8_t out[kAdpcmBlockAlign];
    adpcm_encode_block(adpcm_, block_, block_n_, out);
    write_block(out, kAdpcmBlockAlign);
    block_n_ = 0;
  }
}

void Capture::write_block(const uint8_t* data, size_t count) {
  if (!file_ || !count || full_ || failed_) return;
  size_t want = count;
  if (bytes_ + want >= max_bytes_) {
    want = static_cast<size_t>(max_bytes_ - bytes_);  // land exactly on the cap
    full_ = true;
  }
  if (want == 0) {
    full_ = true;
    return;
  }
  const size_t wrote = std::fwrite(data, 1, want, file_);
  bytes_ += wrote;
  if (wrote == want) return;
  // A short write that is the card running out of room is not a failure: the
  // bytes it took are the note, and finish() commits them. ENOSPC is the volume,
  // EFBIG is what FAT32 answers at its own 4 GiB wall - both mean this file
  // cannot grow. Anything else (the card pulled, the mount gone) is a failure,
  // and finish() says so instead of committing a file whose tail nobody wrote.
  if (errno == ENOSPC || errno == EFBIG) {
    space_out_ = true;
    full_ = true;  // the caller's stop, through full()
    return;
  }
  failed_ = true;
}

uint32_t Capture::file_data_bytes() const {
  if (!file_) return static_cast<uint32_t>(bytes_);
  struct stat st{};
  if (fstat(fileno(file_), &st) != 0 || st.st_size < kWavHeaderBytes)
    return static_cast<uint32_t>(bytes_);
  return static_cast<uint32_t>(static_cast<uint64_t>(st.st_size) - kWavHeaderBytes);
}

bool Capture::finish(Meta& meta, std::string& error) {
  if (!file_) {
    error = "no recording";
    return false;
  }
  // What the card really holds, not what the buffer asked for: a card that
  // filled mid-note keeps whatever the last short write accepted, and that is
  // the note's length. The flush that fails on a full volume is expected here,
  // so the stream's error flag is cleared before the header is patched or it
  // would refuse the write that makes the file whole.
  const bool failed = failed_;
  // The tail: a partial block still ends the note, so it is encoded (short) and
  // written before the header is patched. A capture the card cut short is not
  // asked to write more.
  if (!failed_ && !full_ && block_n_ > 0) {
    uint8_t out[kAdpcmBlockAlign] = {};
    const uint32_t n = adpcm_encode_block(adpcm_, block_, block_n_, out);
    write_block(out, n);
    block_n_ = 0;
  }
  uint32_t data_bytes = static_cast<uint32_t>(bytes_);
  if (!failed) {
    std::fflush(file_);
    std::clearerr(file_);
    data_bytes = file_data_bytes();
  }
  // A capture with less than a quarter second in it is not a note: it is a tap
  // let go, or a microphone that never delivered. Nothing is committed - the
  // partial file and the folder go, and no note.json is ever written - so no
  // empty row can reach pending/, the queue's no-recording sweep never sees a
  // fresh one, and the counts on the glass stay honest. abort() closes the file
  // and clears the member state; the discard flag is set after it because that
  // is this object's answer to the caller, not the file tree's.
  if (data_bytes < kMinNoteDataBytes) {
    abort();
    discarded_ = true;
    error = "no audio";
    return false;
  }
  uint8_t header[kWavHeaderBytes];
  wav_header(header, data_bytes);
  // Patching the header overwrites bytes already on the card, so it costs no
  // space even on a full volume: the note a full card cut short still gets a
  // header that matches its bytes.
  bool patched = false;
  if (std::fseek(file_, 0, SEEK_SET) == 0 &&
      std::fwrite(header, 1, sizeof(header), file_) == sizeof(header) && std::fflush(file_) == 0) {
    patched = true;
  }
  close();
  if (failed || !patched) {
    error = "the card stopped accepting writes";
    abort();
    return false;
  }
  if (std::rename(part_path_.c_str(), final_path_.c_str()) != 0) {
    error = "cannot commit recording.wav";
    abort();
    return false;
  }
  meta.bytes = data_bytes;
  meta.duration_s = wav_seconds(data_bytes);
  // The contract's ceiling, in lockstep with kMaxDurationS: a note that ran to
  // the byte cap (12.4 h) or to the 24 h time cap still reports a storable
  // duration_seconds, and nothing here truncates it at 15 min any more.
  if (meta.duration_s > kMaxDurationS) meta.duration_s = kMaxDurationS;
  // The note is the card's now, not this object's. finish() used to leave the
  // committed paths behind, and start() opens with abort() - so the next
  // recording deleted the note recorded before it, which is a note already on
  // the card and, when a tap lands during a sync, the exact file the uploader is
  // reading. An abandoned capture still owns its files; a committed one does not.
  part_path_.clear();
  final_path_.clear();
  id_.clear();
  store_ = nullptr;
  bytes_ = data_bytes;
  return true;
}

void Capture::abort() {
  close();
  if (!part_path_.empty()) {
    std::remove(part_path_.c_str());
    std::remove(final_path_.c_str());
    if (store_) ::rmdir(store_->note_dir(NoteState::Pending, id_).c_str());
  }
  part_path_.clear();
  final_path_.clear();
  id_.clear();
  store_ = nullptr;
  bytes_ = 0;
  max_bytes_ = 0;
  block_n_ = 0;
  adpcm_ = AdpcmState{};
  full_ = false;
  space_out_ = false;
  failed_ = false;
  discarded_ = false;
}

}  // namespace hgp::notes
