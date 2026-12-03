// See notes_app/wav_player.hpp: the file half of playback.
#include "notes_app/wav_player.hpp"

#include "notes/adpcm.hpp"

#include <cstring>

namespace hgp::notes {
namespace {

uint32_t le32(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
uint16_t le16(const uint8_t* p) {
  return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

}  // namespace

WavReader::~WavReader() { close(); }

void WavReader::close() {
  if (file_ != nullptr) std::fclose(file_);
  file_ = nullptr;
  played_frames_ = 0;
}

bool WavReader::open(const std::string& path, WavInfo& out) {
  close();
  file_ = std::fopen(path.c_str(), "rb");
  if (file_ == nullptr) return false;

  uint8_t riff[12];
  if (std::fread(riff, 1, sizeof riff, file_) != sizeof riff ||
      std::memcmp(riff, "RIFF", 4) != 0 || std::memcmp(riff + 8, "WAVE", 4) != 0) {
    close();
    return false;
  }

  WavInfo info;
  bool have_format = false, have_data = false;
  // Chunk walk, so a file with a LIST or fact chunk still plays; ours writes fmt
  // then data and nothing else.
  for (;;) {
    uint8_t header[8];
    if (std::fread(header, 1, sizeof header, file_) != sizeof header) break;
    const uint32_t size = le32(header + 4);
    if (std::memcmp(header, "fmt ", 4) == 0) {
      // 20 bytes: IMA ADPCM carries cbSize and samples-per-block past the 16 a
      // PCM header stops at.
      uint8_t fmt[20] = {};
      const size_t want = size < sizeof fmt ? size : sizeof fmt;
      if (std::fread(fmt, 1, want, file_) != want) break;
      const uint16_t tag = le16(fmt);
      info.channels = le16(fmt + 2);
      info.sample_rate = le32(fmt + 4);
      info.bits_per_sample = le16(fmt + 14);
      if (tag == 0x11 && want >= 20) {
        info.block_align = le16(fmt + 12);
        info.samples_per_block = le16(fmt + 18);
        if (info.block_align < 8 || info.samples_per_block < 2) {
          close();
          return false;
        }
      }
      have_format = true;
      // Skip anything past the 16 bytes read.
      if (size > want && std::fseek(file_, static_cast<long>(size - want), SEEK_CUR) != 0) break;
      if (size & 1u) std::fseek(file_, 1, SEEK_CUR);  // chunks are word aligned
      continue;
    }
    if (std::memcmp(header, "data", 4) == 0) {
      info.data_bytes = size;
      info.data_offset = static_cast<uint32_t>(std::ftell(file_));
      have_data = true;
      break;  // the payload starts here; nothing after it matters to playback
    }
    // Unknown chunk: skip it whole, word-aligned.
    if (std::fseek(file_, static_cast<long>(size + (size & 1u)), SEEK_CUR) != 0) break;
  }

  if (!have_format || !have_data || info.sample_rate == 0 || info.channels == 0) {
    close();
    return false;
  }
  if (info.block_align != 0) {
    // Blocks, not bytes: every block but the last is a whole one.
    // By the block ratio, so the short final block counts: a 3 s note reads 2 s
    // if only whole blocks are counted.
    const uint64_t frames = static_cast<uint64_t>(info.data_bytes) * info.samples_per_block /
                            info.block_align;
    info.duration_s = static_cast<uint32_t>(frames / info.sample_rate);
  } else {
    const uint32_t frame_bytes = info.channels * (info.bits_per_sample / 8u);
    info.duration_s = frame_bytes == 0 ? 0 : info.data_bytes / (frame_bytes * info.sample_rate);
  }
  info_ = info;
  played_frames_ = 0;
  if (std::fseek(file_, static_cast<long>(info.data_offset), SEEK_SET) != 0) {
    close();
    return false;
  }
  out = info_;
  return true;
}

size_t WavReader::read(int16_t* samples, size_t max_frames) {
  if (file_ == nullptr || samples == nullptr || max_frames == 0) return 0;
  if (info_.block_align != 0) {
    // IMA ADPCM: a block at a time, decoded to the samples the encoder chose and
    // handed out in the caller's chunk size. The 4-byte header of each block is
    // the first sample and the step index the codes continue from.
    size_t produced = 0;
    while (produced < max_frames && !pcm_end_) {
      if (pcm_pos_ == pcm_have_) {
        uint8_t block[1024];
        const size_t want = info_.block_align < sizeof block ? info_.block_align : sizeof block;
        const size_t got = std::fread(block, 1, want, file_);
        if (got < 5) {
          pcm_end_ = true;
          break;
        }
        AdpcmState st{};
        st.prev = static_cast<int16_t>(static_cast<uint16_t>(block[0] | (block[1] << 8)));
        st.index = block[2] < 88 ? block[2] : 88;
        pcm_[0] = static_cast<int16_t>(st.prev);
        size_t n = 1;
        for (size_t i = 4; i < got && n < sizeof pcm_ / sizeof pcm_[0]; ++i) {
          pcm_[n++] = adpcm_decode(st, block[i] & 0x0f);
          if (n < sizeof pcm_ / sizeof pcm_[0]) pcm_[n++] = adpcm_decode(st, static_cast<uint8_t>(block[i] >> 4));
        }
        pcm_pos_ = 0;
        pcm_have_ = n;
      }
      const size_t take = std::min(max_frames - produced, pcm_have_ - pcm_pos_);
      std::memcpy(samples + produced, pcm_ + pcm_pos_, take * sizeof(int16_t));
      produced += take;
      pcm_pos_ += take;
    }
    played_frames_ += static_cast<uint32_t>(produced);
    return produced;
  }
  // Mono PCM16 is the only shape the notes store writes; a stereo file (never
  // produced here) would be read as its first channel's worth of bytes, which
  // is why the format check above refuses anything else at open() time.
  const size_t want = max_frames * sizeof(int16_t);
  const size_t got = std::fread(samples, 1, want, file_);
  const size_t frames = got / sizeof(int16_t);
  played_frames_ += static_cast<uint32_t>(frames);
  return frames;
}

uint32_t WavReader::position_s() const {
  return info_.sample_rate == 0 ? 0 : played_frames_ / info_.sample_rate;
}

}  // namespace hgp::notes
